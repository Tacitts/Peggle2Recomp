// Audio driver imports (XAudio render driver, XMA contexts).
//
// The console's audio driver calls every registered render-driver client once per
// 256-sample frame (48 kHz -> every 5.33 ms) from its own thread; the client mixes and
// hands back a frame with XAudioSubmitRenderDriverFrame. Here a dedicated guest thread does
// the calling; the frames of all clients for one tick are summed, downmixed to stereo and
// played through WASAPI (shared mode, Windows converts the rate if the device isn't 48 kHz).
#include "runtime.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>

// ---- Host output (WASAPI) ------------------------------------------------------------------------
namespace
{
    constexpr uint32_t kRate = 48000, kFrameSamples = 256, kGuestChannels = 6;
    std::mutex g_outLock;
    std::condition_variable_any g_outReady;
    std::deque<float> g_out;                     // interleaved stereo, waiting for the device
    constexpr size_t kMaxQueued = kRate / 5 * 2; // 200 ms: beyond this, drop the oldest samples
    constexpr size_t kStartupFrames = kRate / 10; // allow up to 100 ms of pre-roll during the first open
    bool g_startupPending = false;              // guarded by g_outLock
    std::atomic<float> g_peak{ 0 };
    // Diagnostics for the 10 s log line: each client's per-channel peak, and output samples clipped.
    float g_clientPeak[4][6] = {};
    uint64_t g_clipped = 0, g_samplesOut = 0;
    std::atomic<uint64_t> g_underrunFrames{ 0 }, g_droppedFrames{ 0 }, g_underrunEvents{ 0 };
    std::atomic<uint64_t> g_outputFramesWritten{ 0 };
    std::atomic<bool> g_wasapiRunning{ false };   // pacing by the device only once it plays
    std::jthread g_wasapiThread;

    size_t QueuedFrames()
    {
        std::lock_guard<std::mutex> lock(g_outLock);
        return g_out.size() / 2;
    }

    void EndStartupWait()
    {
        {
            std::lock_guard<std::mutex> lock(g_outLock);
            if (!g_startupPending) return;
            g_startupPending = false;
        }
        g_outReady.notify_all();
    }

    bool WaitForInitialOutput()
    {
        std::unique_lock<std::mutex> lock(g_outLock);
        if (!g_startupPending || g_out.size() / 2 < kStartupFrames) return false;
        // Pause the producer once at startup. If Windows has no working device, the game
        // must still be able to advance while the endpoint thread tries to reconnect.
        if (!g_outReady.wait_for(lock, std::chrono::milliseconds(750), [] { return !g_startupPending; }))
            g_startupPending = false;
        return true;
    }

    void PushStereo(const float* lr, size_t frames)
    {
        static const bool muted = getenv("PEGGLE2_CAPTURE_TITLE") != nullptr;
        if (muted) return;
        {
            std::lock_guard<std::mutex> g(g_outLock);
            g_out.insert(g_out.end(), lr, lr + frames * 2);
            while (g_out.size() > kMaxQueued) { g_out.pop_front(); g_out.pop_front(); g_droppedFrames++; }
        }
        if (!g_wasapiRunning) g_outReady.notify_one();
    }

    HRESULT WriteOutput(IAudioRenderClient* render, UINT32 frames, UINT32& mixedFrames, bool muted)
    {
        BYTE* data = nullptr;
        const HRESULT result = render->GetBuffer(frames, &data);
        if (FAILED(result)) return result;

        auto* out = reinterpret_cast<float*>(data);
        {
            std::lock_guard<std::mutex> g(g_outLock);
            mixedFrames = static_cast<UINT32>(std::min<size_t>(g_out.size() / 2, frames));
            const auto end = g_out.begin() + mixedFrames * 2;
            if (!muted) std::copy(g_out.begin(), end, out);
            g_out.erase(g_out.begin(), end);
        }
        // Consume the mix at the device's normal rate during muted playtests.
        const bool silent = muted || mixedFrames == 0;
        if (!silent) std::fill(out + mixedFrames * 2, out + frames * 2, 0.0f);
        const HRESULT written = render->ReleaseBuffer(frames, silent ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
        if (SUCCEEDED(written) && mixedFrames) g_outputFramesWritten.fetch_add(mixedFrames, std::memory_order_relaxed);
        return written;
    }

    HRESULT PlayOnDefaultEndpoint(HANDLE ev, std::stop_token stop)
    {
        const bool muted = getenv("PEGGLE2_TEST_MUTE") != nullptr;
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = kRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = kRate * 8;
        UINT32 bufferFrames = 0;
        HRESULT result;
        if (FAILED(result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.GetAddressOf()))) ||
            FAILED(result = en->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf())) ||
            FAILED(result = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))) ||
            FAILED(result = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                      400000 /* 40 ms */, 0, &wf, nullptr)) ||
            FAILED(result = client->SetEventHandle(ev)) ||
            FAILED(result = client->GetBufferSize(&bufferFrames)) ||
            FAILED(result = client->GetService(IID_PPV_ARGS(render.GetAddressOf()))))
            return result;
        // Prime the endpoint with mixed frames before its clock starts. Leave some
        // audio in the software queue to absorb scheduling delays during game startup.
        REFERENCE_TIME devicePeriod = 0;
        const UINT32 periodFrames = SUCCEEDED(client->GetDevicePeriod(&devicePeriod, nullptr))
            ? UINT32((devicePeriod * kRate + 9'999'999) / 10'000'000) : kRate / 100;
        const size_t reserve = std::max<UINT32>(periodFrames, kRate * 30 / 1000);
        {
            std::unique_lock<std::mutex> lock(g_outLock);
            if (!g_outReady.wait(lock, stop, [] { return !g_out.empty(); })) return S_OK;
            const size_t target = std::min(kMaxQueued / 2, bufferFrames + reserve);
            g_outReady.wait_for(lock, stop, std::chrono::milliseconds(250), [target] { return g_out.size() / 2 >= target; });
            // Resume with recent audio after an outage instead of replaying the whole backlog.
            if (!g_startupPending && g_out.size() / 2 > target + kFrameSamples)
                g_out.erase(g_out.begin(), g_out.end() - target * 2);
        }
        if (stop.stop_requested()) return S_OK;
        // If the guest is still loading, prime with what's ready and cover only the
        // first engine period with any extra silence, just like the regular refill.
        const UINT32 primeFrames = std::min(bufferFrames, std::max(periodFrames, static_cast<UINT32>(QueuedFrames())));
        UINT32 primedFrames = 0;
        result = WriteOutput(render.Get(), primeFrames, primedFrames, muted);
        if (SUCCEEDED(result)) result = client->Start();
        if (FAILED(result)) return result;
        g_wasapiRunning = true;
        EndStartupWait();
        Log("[audio] WASAPI output started (48 kHz stereo, %u-frame buffer, %u mixed frames preloaded%s)",
            bufferFrames, primedFrames, muted ? ", muted for playtest" : "");
        while (!stop.stop_requested())
        {
            if (WaitForSingleObject(ev, 100) == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
            UINT32 padding = 0;
            result = client->GetCurrentPadding(&padding);
            if (FAILED(result)) return result;
            if (padding >= bufferFrames) continue;
            const UINT32 free = bufferFrames - padding;
            const auto queued = static_cast<UINT32>(QueuedFrames());
            // Fill with available audio. If the producer is late, insert only enough
            // silence to cover the next engine period rather than the entire free space.
            const UINT32 missing = periodFrames > padding ? periodFrames - padding : 0;
            const UINT32 frames = std::min(free, std::max(queued, missing));
            if (frames == 0) continue;
            UINT32 mixedFrames = 0;
            result = WriteOutput(render.Get(), frames, mixedFrames, muted);
            if (FAILED(result)) return result;
            if (mixedFrames < frames)
            {
                g_underrunFrames += frames - mixedFrames;
                g_underrunEvents++;
            }
        }
        return client->Stop();
    }

    void WasapiThread(std::stop_token stop)
    {
        NameHostThread("wasapi");
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(result))
        {
            EndStartupWait();
            Log("[audio] WASAPI COM initialization failed (0x%08lX)", static_cast<unsigned long>(result));
            return;
        }
        if (HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr))
        {
            HRESULT lastError = S_OK;
            while (!stop.stop_requested())
            {
                ResetEvent(ev);
                result = PlayOnDefaultEndpoint(ev, stop);
                const bool wasRunning = g_wasapiRunning.exchange(false);
                EndStartupWait();
                if (stop.stop_requested()) break;
                if (wasRunning || result != lastError)
                    Log("[audio] WASAPI output unavailable (0x%08lX); retrying the default endpoint", static_cast<unsigned long>(result));
                lastError = result;
                std::unique_lock<std::mutex> lock(g_outLock);
                g_outReady.wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
            }
            CloseHandle(ev);
        }
        else
        {
            const DWORD error = GetLastError();
            EndStartupWait();
            Log("[audio] WASAPI event creation failed (%lu)", error);
        }
        CoUninitialize();
    }
}

namespace
{
    // The driver calls callback(argCell), where argCell is a guest pointer to a u32 holding
    // the registered argument (not the argument itself).
    struct Client { uint32_t callback, arg, argCell; bool active; };
    std::mutex g_lock;
    std::condition_variable g_callbackDone;
    std::vector<Client> g_clients;
    std::optional<size_t> g_callbackClient;   // at most one callback runs on the driver thread
    thread_local bool t_inRenderCallback = false;
    std::once_flag g_threadOnce;
    std::atomic<uint64_t> g_framesRequested{ 0 }, g_framesSubmitted{ 0 };
    // Sum of the frames the clients submitted during the current tick (planar, 6 x 256).
    std::mutex g_mixLock;
    float g_mix[kGuestChannels * kFrameSamples];
    bool g_mixHasData = false;

    // Flush one tick: 6 channels (FL FR FC LFE BL BR) -> stereo, to the WASAPI queue.
    void FlushTick()
    {
        float lr[kFrameSamples * 2];
        float peak = 0;
        {
            std::lock_guard<std::mutex> g(g_mixLock);
            for (uint32_t i = 0; i < kFrameSamples; i++)
            {
                const float* c = g_mix;
                float fl = c[0 * kFrameSamples + i], fr = c[1 * kFrameSamples + i], fc = c[2 * kFrameSamples + i];
                float bl = c[4 * kFrameSamples + i], br = c[5 * kFrameSamples + i];
                float l = fl + 0.7071f * (fc + bl), r = fr + 0.7071f * (fc + br);
                g_clipped += (std::fabs(l) > 1.0f) + (std::fabs(r) > 1.0f);
                g_samplesOut += 2;
                // Smooth C1 soft-clip above 0.90 instead of an instant-attack gain step: the title
                // mixes 5.1 (centre up to 0.8, rears up to ~0.5) so the stereo downmix can pass
                // full scale on loud moments; soft-clipping rounds peaks cleanly without clicks.
                auto softClip = [](float x) {
                    float ax = std::fabs(x);
                    if (ax <= 0.90f) return x;
                    float y = 0.90f + 0.10f * std::tanh((ax - 0.90f) / 0.10f);
                    return x < 0.0f ? -y : y;
                };
                lr[i * 2] = std::clamp(softClip(l), -1.0f, 1.0f);
                lr[i * 2 + 1] = std::clamp(softClip(r), -1.0f, 1.0f);
                peak = std::max({ peak, std::fabs(l), std::fabs(r) });
            }
            std::fill(std::begin(g_mix), std::end(g_mix), 0.0f);
            g_mixHasData = false;
        }
        if (peak > g_peak.load()) g_peak = peak;
        PushStereo(lr, kFrameSamples);
    }

    constexpr uint32_t kDriverMagic = 0x41550000;
    constexpr auto kFramePeriod = std::chrono::nanoseconds(1'000'000'000ll * 256 / 48000);
    constexpr size_t kTargetQueued = kRate * 50 / 1000;

    bool WaitForOutputQueue(std::optional<uint64_t>& stalledAt)
    {
        if (!g_wasapiRunning || QueuedFrames() <= kTargetQueued) return false;
        if (stalledAt == g_outputFramesWritten.load(std::memory_order_relaxed)) return false;

        // Some endpoints stop draining without reporting an error. Keep the guest on
        // its timer after a timeout until WASAPI accepts more frames from the queue.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        do
        {
            std::this_thread::sleep_for(kFramePeriod);
            if (!g_wasapiRunning || QueuedFrames() <= kTargetQueued) return true;
        } while (std::chrono::steady_clock::now() < deadline);

        stalledAt = g_outputFramesWritten.load(std::memory_order_relaxed);
        Log("[audio] WASAPI queue stayed full for 200 ms; using timer pacing until output resumes");
        return true;
    }

    void LogXmaContexts();
    std::vector<uint32_t> LiveXmaContexts();

    size_t RenderClients(const PPCContext& ctx)
    {
        size_t clientCount;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            clientCount = g_clients.size();
        }
        for (size_t index = 0; index < clientCount; ++index)
        {
            Client client;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                if (!g_clients[index].active) continue;
                client = g_clients[index];
                g_callbackClient = index;
            }
            PPCContext call = ctx;
            call.r3.u64 = client.argCell;
            t_inRenderCallback = true;
            CallGuest(call, client.callback);
            t_inRenderCallback = false;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                g_callbackClient.reset();
            }
            g_callbackDone.notify_all();
            g_framesRequested++;
        }
        return clientCount;
    }

    void AudioThread()
    {
        NameHostThread("audio");
        PPCContext ctx{};
        InitGuestThread(ctx, 0x10000, 0xA0D10);   // runtime-owned "audio driver" thread
        Log("[audio] driver thread started (frame every %.2f ms)", kFramePeriod.count() / 1e6);
        auto next = std::chrono::steady_clock::now();
        std::optional<uint64_t> stalledAt;
        auto nextPeakLog = next + std::chrono::seconds(10);
        for (;;)
        {
            next += kFramePeriod;
            XmaTick();   // hardware XMA decoding, before the clients mix
            const size_t clientCount = RenderClients(ctx);
            FlushTick();
            if (std::chrono::steady_clock::now() >= nextPeakLog)
            {
                nextPeakLog += std::chrono::seconds(10);
                Log("[audio] peak level over the last 10 s: %.3f, XMA packets decoded: %llu", g_peak.exchange(0.0f),
                    (unsigned long long)XmaPacketsDecoded());
                {
                    std::lock_guard<std::mutex> g(g_mixLock);
                    Log("[audio] output: %llu underruns (%llu frames of silence inserted), %llu frames dropped (queue over 200 ms), %zu frames queued",
                        (unsigned long long)g_underrunEvents.exchange(0), (unsigned long long)g_underrunFrames.exchange(0),
                        (unsigned long long)g_droppedFrames.exchange(0), QueuedFrames());
                    Log("[audio] clipped %llu of %llu output samples; per client, channel peaks FL FR C LFE BL BR: "
                        "0: %.2f %.2f %.2f %.2f %.2f %.2f | 1: %.2f %.2f %.2f %.2f %.2f %.2f | 2: %.2f %.2f %.2f %.2f %.2f %.2f",
                        (unsigned long long)g_clipped, (unsigned long long)g_samplesOut,
                        g_clientPeak[0][0], g_clientPeak[0][1], g_clientPeak[0][2], g_clientPeak[0][3], g_clientPeak[0][4], g_clientPeak[0][5],
                        g_clientPeak[1][0], g_clientPeak[1][1], g_clientPeak[1][2], g_clientPeak[1][3], g_clientPeak[1][4], g_clientPeak[1][5],
                        g_clientPeak[2][0], g_clientPeak[2][1], g_clientPeak[2][2], g_clientPeak[2][3], g_clientPeak[2][4], g_clientPeak[2][5]);
                    memset(g_clientPeak, 0, sizeof(g_clientPeak));
                    g_clipped = g_samplesOut = 0;
                }
                LogXmaContexts();
            }
            // Log on crossing thresholds (several clients advance the counter per tick).
            static uint64_t lastBucket = 0;
            uint64_t n = g_framesRequested.load();
            uint64_t bucket = n < 1000 ? (n ? 1 : 0) : 2 + n / 60000;
            if (bucket != lastBucket)
            {
                lastBucket = bucket;
                Log("[audio] %llu frames requested, %llu submitted (%zu clients)", (unsigned long long)n,
                    (unsigned long long)g_framesSubmitted.load(), clientCount);
            }
            // Paced by the sound card, as the console's driver is paced by its output: the timer
            // gives the 5.33 ms rhythm, and the queue for the device decides whether a frame is
            // due. Our timer and the device's 48 kHz clock differ slightly; without this the
            // queue crept up (9 to 64 ms over 90 s) toward its 200 ms cap, where audio is dropped.
            auto now = std::chrono::steady_clock::now();
            if (WaitForInitialOutput() || WaitForOutputQueue(stalledAt)) next = std::chrono::steady_clock::now();
            else if (next > now) std::this_thread::sleep_until(next);
            else if (now - next > std::chrono::milliseconds(100)) next = now;   // fell behind: resync
        }
    }
}

void StartAudioOutput()
{
    if (getenv("PEGGLE2_CAPTURE_TITLE")) return;   // art capture runs muted
    {
        std::lock_guard<std::mutex> lock(g_outLock);
        g_startupPending = true;
    }
    g_wasapiThread = std::jthread(WasapiThread);
    std::atexit([] {
        g_wasapiThread.request_stop();
        g_wasapiThread.join();
    });
}

// XAudioRegisterRenderDriverClient(u32* callback /* {u32 fn, u32 arg} */, u32* driverOut)
IMPORT(XAudioRegisterRenderDriverClient)
{
    uint32_t cb = ctx.r3.u32, out = ctx.r4.u32;
    Client c{ Load32(cb), Load32(cb + 4), AllocRuntime(4), true };
    Store32(c.argCell, c.arg);
    uint32_t index;
    {
        std::lock_guard<std::mutex> g(g_lock);
        index = uint32_t(g_clients.size());
        g_clients.push_back(c);
    }
    Log("[audio] render driver client %u: callback 0x%08X(0x%08X)", index, c.callback, c.arg);
    if (out) Store32(out, kDriverMagic | index);
    std::call_once(g_threadOnce, [] { std::thread(AudioThread).detach(); });
    ctx.r3.u64 = 0;
}

// XAudioUnregisterRenderDriverClient(u32 driver)
IMPORT(XAudioUnregisterRenderDriverClient)
{
    uint32_t index = ctx.r3.u32 & 0xFFFF;
    std::unique_lock<std::mutex> lock(g_lock);
    if (index < g_clients.size())
    {
        g_clients[index].active = false;
        // The title signals the callback's shutdown event at 0x82344044 before it
        // unregisters. The callback waits on that event and takes no sound-engine lock.
        // Wait out an in-flight call before the title frees its state. The callback
        // thread itself can unregister without waiting because it owns its execution.
        if (!t_inRenderCallback)
            g_callbackDone.wait(lock, [index] { return g_callbackClient != index; });
    }
    ctx.r3.u64 = 0;
}

// XAudioSubmitRenderDriverFrame(u32 driver, f32* samples /* 6 channels x 256, planar, big-endian */)
IMPORT(XAudioSubmitRenderDriverFrame)
{
    g_framesSubmitted++;
    if (uint32_t p = ctx.r4.u32)
    {
        std::lock_guard<std::mutex> g(g_mixLock);
        for (uint32_t i = 0; i < kGuestChannels * kFrameSamples; i++)
        {
            uint32_t bits = Load32(p + i * 4);
            float f;
            memcpy(&f, &bits, 4);
            if (std::isfinite(f))
            {
                g_mix[i] += f;
                uint32_t client = ctx.r3.u32 & 0xFFFF;
                if (client < 4) g_clientPeak[client][i / kFrameSamples] = std::max(g_clientPeak[client][i / kFrameSamples], std::fabs(f));
            }
        }
        g_mixHasData = true;
    }
    ctx.r3.u64 = 0;
}

// XAudioGetSpeakerConfig(u32* config): stereo
IMPORT(XAudioGetSpeakerConfig)
{
    if (ctx.r3.u32) Store32(ctx.r3.u32, 0x00010001);
    ctx.r3.u64 = 0;
}

// XAudioGetVoiceCategoryVolume(u32 category, f32* volume): full volume
IMPORT(XAudioGetVoiceCategoryVolume)
{
    if (ctx.r4.u32) Store32(ctx.r4.u32, 0x3F800000);
    ctx.r3.u64 = 0;
}

IMPORT(XAudioEnableDucker) { ctx.r3.u64 = 0; }
IMPORT(XAudioGetDuckerLevel) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0x3F800000); ctx.r3.u64 = 0; }
IMPORT(XAudioGetDuckerThreshold) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0); ctx.r3.u64 = 0; }
IMPORT(XAudioGetDuckerAttackTime) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0); ctx.r3.u64 = 0; }
IMPORT(XAudioGetDuckerReleaseTime) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0); ctx.r3.u64 = 0; }
IMPORT(XAudioGetDuckerHoldTime) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0); ctx.r3.u64 = 0; }

// ---- XMA ------------------------------------------------------------------------------------
// XMACreateContext(u32* contextOut): a 64-byte hardware context the title fills in and the
// XMA decoder consumes.
namespace
{
    constexpr uint32_t kXmaContextSize = 0x40;
    constexpr uint32_t kXmaContextPage = 0x1000;
    std::mutex g_xmaLock;
    std::vector<uint32_t> g_xmaContexts;   // guest addresses of live contexts
    std::vector<uint32_t> g_freeXmaContexts;
    uint64_t g_xmaContextCreates = 0, g_xmaContextReleases = 0;
    uint32_t g_xmaContextPages = 0, g_xmaContextFailures = 0;

    // Debugging aid: the live contexts' 10 dwords (Xenia's XMA_CONTEXT_DATA layout).
    void LogXmaContexts()
    {
        std::lock_guard<std::mutex> g(g_xmaLock);
        int shown = 0;
        for (uint32_t c : g_xmaContexts)
        {
            uint32_t d[10];
            bool any = false;
            for (int i = 0; i < 10; i++) { d[i] = Load32(c + i * 4); any |= d[i] != 0; }
            if (!any || shown++ >= 6) continue;
            Log("[xma] ctx %08X: %08X %08X %08X %08X %08X in0 %08X in1 %08X out %08X work %08X d9 %08X",
                c, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9]);
        }
        Log("[xma] %zu live contexts (%llu created, %llu released, %u context pages, %u allocation failures)",
            g_xmaContexts.size(), static_cast<unsigned long long>(g_xmaContextCreates),
            static_cast<unsigned long long>(g_xmaContextReleases), g_xmaContextPages, g_xmaContextFailures);
    }
}

std::vector<uint32_t> LiveXmaContexts()
{
    std::lock_guard<std::mutex> g(g_xmaLock);
    return g_xmaContexts;
}

IMPORT(XMACreateContext)
{
    uint32_t c = 0;
    {
        std::lock_guard<std::mutex> g(g_xmaLock);
        if (g_freeXmaContexts.empty())
        {
            if (const uint32_t page = AllocPhysical(kXmaContextPage, kXmaContextPage))
            {
                ++g_xmaContextPages;
                for (uint32_t offset = kXmaContextPage; offset != 0; offset -= kXmaContextSize)
                    g_freeXmaContexts.push_back(page + offset - kXmaContextSize);
            }
        }
        if (!g_freeXmaContexts.empty())
        {
            c = g_freeXmaContexts.back();
            g_freeXmaContexts.pop_back();
            memset(GuestPtr(c), 0, kXmaContextSize);
            g_xmaContexts.push_back(c);
            ++g_xmaContextCreates;
        }
        else ++g_xmaContextFailures;
    }
    if (ctx.r3.u32) Store32(ctx.r3.u32, c);
    ctx.r3.u64 = c ? 0 : 0x8007000E;
}
IMPORT(XMAReleaseContext)
{
    std::lock_guard<std::mutex> d(XmaDecoderLock());   // wait out a tick that may be writing to it
    std::lock_guard<std::mutex> g(g_xmaLock);
    const uint32_t c = ctx.r3.u32;
    if (auto it = std::find(g_xmaContexts.begin(), g_xmaContexts.end(), c); it != g_xmaContexts.end())
    {
        // The next voice can get this address before the next decoder tick.
        ForgetXmaContext(c);
        g_xmaContexts.erase(it);
        g_freeXmaContexts.push_back(c);
        ++g_xmaContextReleases;
    }
    ctx.r3.u64 = 0;
}
