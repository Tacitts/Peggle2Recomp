// Audio driver imports (XAudio render driver, XMA contexts).
//
// The console's audio driver calls every registered render-driver client once per
// 256-sample frame (48 kHz -> every 5.33 ms) from its own thread; the client mixes and
// hands back a frame with XAudioSubmitRenderDriverFrame. Here a dedicated guest thread does
// the calling; the frames of all clients for one tick are summed, downmixed to stereo and
// played through WASAPI (shared mode, Windows converts the rate if the device isn't 48 kHz).
#include "runtime.h"
#include "platform.h"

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

#ifdef _WIN32
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>
#else
#include <SDL.h>
#endif

// ---- Host output (WASAPI) ------------------------------------------------------------------------
namespace
{
    constexpr uint32_t kRate = 48000, kFrameSamples = 256, kGuestChannels = 6;
    std::mutex g_outLock;
    std::condition_variable_any g_outReady;
    constexpr size_t kMaxQueuedFrames = kRate / 5;  // 200 ms: beyond this, drop the oldest frames
    constexpr size_t kRingCapFrames = 16384;        // power-of-2 circular buffer (> kMaxQueuedFrames)
    constexpr size_t kRingMask = kRingCapFrames - 1;
    struct StereoRing
    {
        std::vector<float> data = std::vector<float>(kRingCapFrames * 2, 0.0f);
        size_t head = 0, count = 0;                 // in stereo frames
        size_t Frames() const { return count; }
        bool Empty() const { return count == 0; }
        size_t Push(const float* lr, size_t frames)
        {
            size_t dropped = 0;
            if (frames > kMaxQueuedFrames)
            {
                dropped += frames - kMaxQueuedFrames;
                lr += (frames - kMaxQueuedFrames) * 2;
                frames = kMaxQueuedFrames;
            }
            if (count + frames > kMaxQueuedFrames)
            {
                size_t drop = count + frames - kMaxQueuedFrames;
                head = (head + drop) & kRingMask;
                count -= drop;
                dropped += drop;
            }
            size_t tail = (head + count) & kRingMask;
            size_t first = std::min(frames, kRingCapFrames - tail);
            memcpy(data.data() + tail * 2, lr, first * 2 * sizeof(float));
            if (frames > first)
                memcpy(data.data(), lr + first * 2, (frames - first) * 2 * sizeof(float));
            count += frames;
            return dropped;
        }
        size_t Pop(float* dst, size_t maxFrames)
        {
            size_t n = std::min(count, maxFrames);
            if (!n) return 0;
            size_t first = std::min(n, kRingCapFrames - head);
            if (dst)
            {
                memcpy(dst, data.data() + head * 2, first * 2 * sizeof(float));
                if (n > first)
                    memcpy(dst + first * 2, data.data(), (n - first) * 2 * sizeof(float));
            }
            head = (head + n) & kRingMask;
            count -= n;
            return n;
        }
        void KeepNewest(size_t keepFrames)
        {
            if (count > keepFrames)
            {
                size_t drop = count - keepFrames;
                head = (head + drop) & kRingMask;
                count -= drop;
            }
        }
    } g_out;
    constexpr size_t kMaxQueued = kMaxQueuedFrames * 2;
    constexpr size_t kStartupFrames = kRate / 10; // allow up to 100 ms of pre-roll during the first open
    bool g_startupPending = false;              // guarded by g_outLock
    std::atomic<float> g_peak{ 0 };
    // Diagnostics for the 10 s log line: each client's per-channel peak, and output samples clipped.
    float g_clientPeak[4][6] = {};
    uint64_t g_clipped = 0, g_samplesOut = 0;
    std::atomic<uint64_t> g_underrunFrames{ 0 }, g_droppedFrames{ 0 }, g_underrunEvents{ 0 };
    std::atomic<uint64_t> g_outputFramesWritten{ 0 };
    std::atomic<bool> g_wasapiRunning{ false };   // pacing by the device only once it plays
#ifdef _WIN32
    std::jthread g_wasapiThread;
#else
    // Avoid std::jthread / std::stop_token on POSIX: Apple Clang libc++ (Xcode 14-16.2)
    // gates jthread behind -fexperimental-library.
    std::thread g_wasapiThread;
    std::atomic<bool> g_audioStop{ false };
#endif

    size_t QueuedFrames()
    {
        std::lock_guard<std::mutex> lock(g_outLock);
        return g_out.Frames();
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
        if (!g_startupPending || g_out.Frames() < kStartupFrames) return false;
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
            size_t dropped = g_out.Push(lr, frames);
            if (dropped) g_droppedFrames.fetch_add(dropped, std::memory_order_relaxed);
        }
        if (!g_wasapiRunning) g_outReady.notify_one();
    }

    // 16-tap Blackman-windowed sinc resampler (48 kHz -> device native rate, e.g. 44.1 kHz)
    // using a precomputed 64-phase polyphase table (zero per-sample trig calls).
    struct Resampler
    {
        static constexpr int kHalf = 8;
        static constexpr int kTaps = kHalf * 2;
        static constexpr int kPhases = 64;
        uint32_t outRate = kRate;
        double step = 1.0, cutoff = 1.0, phase = 0.0;
        std::vector<float> buf;   // interleaved stereo: kHalf lookbehind + pending input frames
        float table[kPhases + 1][kTaps]{};

        void Init(uint32_t targetRate)
        {
            outRate = (targetRate >= 8000 && targetRate <= 384000) ? targetRate : kRate;
            step = double(kRate) / double(outRate);
            cutoff = std::min(1.0, double(outRate) / double(kRate)) * 0.92;
            phase = 0.0;
            buf.assign(size_t(kHalf) * 2, 0.0f);
            if (outRate != kRate)
            {
                constexpr double kPi = 3.14159265358979323846;
                for (int p = 0; p <= kPhases; p++)
                {
                    double frac = double(p) / double(kPhases);
                    double wSum = 0.0, raw[kTaps];
                    for (int t = 0; t < kTaps; t++)
                    {
                        int j = t - kHalf + 1;
                        double x = double(j) - frac;
                        double u = (x + kHalf) / double(kTaps);
                        double win = 0.42 - 0.5 * std::cos(2.0 * kPi * u) + 0.08 * std::cos(4.0 * kPi * u);
                        double arg = kPi * cutoff * x;
                        double sinc = std::fabs(arg) < 1e-9 ? cutoff : std::sin(arg) / (kPi * x);
                        raw[t] = sinc * win;
                        wSum += raw[t];
                    }
                    double inv = wSum > 1e-9 ? 1.0 / wSum : 1.0;
                    for (int t = 0; t < kTaps; t++) table[p][t] = float(raw[t] * inv);
                }
            }
        }

        size_t AvailableOut(size_t queuedInFrames) const
        {
            if (outRate == kRate) return queuedInFrames;
            size_t totalFrames = buf.size() / 2 + queuedInFrames;
            if (totalFrames <= size_t(kHalf * 2)) return 0;
            double maxPos = double(totalFrames - kHalf - 1) - double(kHalf);
            if (maxPos < phase) return 0;
            return size_t(std::floor((maxPos - phase) / step)) + 1;
        }

        uint32_t Process(float* dst, uint32_t maxOut, bool muted)
        {
            if (outRate == kRate)
            {
                std::lock_guard<std::mutex> g(g_outLock);
                return static_cast<uint32_t>(g_out.Pop(muted ? nullptr : dst, maxOut));
            }
            size_t needTotal = size_t(std::ceil(phase + double(maxOut) * step)) + size_t(kHalf * 2) + 2;
            {
                std::lock_guard<std::mutex> g(g_outLock);
                size_t cur = buf.size() / 2;
                if (needTotal > cur)
                {
                    size_t take = std::min<size_t>(g_out.Frames(), needTotal - cur);
                    if (take)
                    {
                        buf.resize((cur + take) * 2);
                        g_out.Pop(buf.data() + cur * 2, take);
                    }
                }
            }
            size_t totalFrames = buf.size() / 2;
            uint32_t produced = 0;
            while (produced < maxOut)
            {
                int iPhase = int(std::floor(phase));
                int center = kHalf + iPhase;
                if (center + kHalf >= int(totalFrames)) break;
                if (!muted)
                {
                    double frac = phase - double(iPhase);
                    double scaled = frac * double(kPhases);
                    int p0 = std::clamp(int(scaled), 0, kPhases - 1);
                    float alpha = std::clamp(float(scaled - double(p0)), 0.0f, 1.0f);
                    const float* w0 = table[p0];
                    const float* w1 = table[p0 + 1];
                    const float* s = &buf[size_t(center - kHalf + 1) * 2];
                    float sumL = 0.0f, sumR = 0.0f;
                    for (int t = 0; t < kTaps; t++)
                    {
                        float w = w0[t] + (w1[t] - w0[t]) * alpha;
                        sumL += w * s[t * 2];
                        sumR += w * s[t * 2 + 1];
                    }
                    dst[produced * 2] = std::clamp(sumL, -1.0f, 1.0f);
                    dst[produced * 2 + 1] = std::clamp(sumR, -1.0f, 1.0f);
                }
                phase += step;
                produced++;
            }
            int drop = int(std::floor(phase));
            if (drop > 0)
            {
                buf.erase(buf.begin(), buf.begin() + size_t(drop) * 2);
                phase -= double(drop);
            }
            return produced;
        }
    };

#ifdef _WIN32
    HRESULT WriteOutput(IAudioRenderClient* render, Resampler& resamp, UINT32 frames, UINT32& mixedFrames, bool muted)
    {
        BYTE* data = nullptr;
        const HRESULT result = render->GetBuffer(frames, &data);
        if (FAILED(result)) return result;

        auto* out = reinterpret_cast<float*>(data);
        mixedFrames = resamp.Process(out, frames, muted);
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
        UINT32 bufferFrames = 0;
        HRESULT result;
        if (FAILED(result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.GetAddressOf()))) ||
            FAILED(result = en->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf())) ||
            FAILED(result = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()))))
            return result;
        uint32_t outRate = kRate;
        {
            WAVEFORMATEX* mixFmt = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt)
            {
                Log("[audio] WASAPI device mix format: %lu Hz, %u ch, %u-bit", (unsigned long)mixFmt->nSamplesPerSec, mixFmt->nChannels, mixFmt->wBitsPerSample);
                if (mixFmt->nSamplesPerSec >= 8000 && mixFmt->nSamplesPerSec <= 384000) outRate = mixFmt->nSamplesPerSec;
                CoTaskMemFree(mixFmt);
            }
        }
        Resampler resamp;
        resamp.Init(outRate);
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        wf.nChannels = 2;
        wf.nSamplesPerSec = outRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = outRate * 8;
        if (FAILED(result = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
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
            ? UINT32((devicePeriod * outRate + 9'999'999) / 10'000'000) : outRate / 100;
        const size_t reserveIn = std::max<size_t>(kRate / 100, kRate * 30 / 1000);
        const size_t bufIn = size_t(std::ceil(double(bufferFrames) * double(kRate) / double(outRate)));
        {
            std::unique_lock<std::mutex> lock(g_outLock);
            if (!g_outReady.wait(lock, stop, [] { return !g_out.Empty(); })) return S_OK;
            const size_t target = std::min(kMaxQueued / 2, bufIn + reserveIn);
            g_outReady.wait_for(lock, stop, std::chrono::milliseconds(250), [target] { return g_out.Frames() >= target; });
            // Resume with recent audio after an outage instead of replaying the whole backlog.
            if (!g_startupPending && g_out.Frames() > target + kFrameSamples)
                g_out.KeepNewest(target);
        }
        if (stop.stop_requested()) return S_OK;
        // If the guest is still loading, prime with what's ready and cover only the
        // first engine period with any extra silence, just like the regular refill.
        const UINT32 primeFrames = std::min(bufferFrames, std::max(periodFrames, static_cast<UINT32>(resamp.AvailableOut(QueuedFrames()))));
        UINT32 primedFrames = 0;
        result = WriteOutput(render.Get(), resamp, primeFrames, primedFrames, muted);
        if (SUCCEEDED(result)) result = client->Start();
        if (FAILED(result)) return result;
        g_wasapiRunning = true;
        EndStartupWait();
        Log("[audio] WASAPI output started (%u Hz stereo%s, %u-frame buffer, %u mixed frames preloaded%s)",
            outRate, outRate != kRate ? ", sinc resampled from 48 kHz" : "", bufferFrames, primedFrames, muted ? ", muted for playtest" : "");
        while (!stop.stop_requested())
        {
            if (WaitForSingleObject(ev, 100) == WAIT_FAILED) return HRESULT_FROM_WIN32(GetLastError());
            UINT32 padding = 0;
            result = client->GetCurrentPadding(&padding);
            if (FAILED(result)) return result;
            if (padding >= bufferFrames) continue;
            const UINT32 free = bufferFrames - padding;
            const auto queued = static_cast<UINT32>(resamp.AvailableOut(QueuedFrames()));
            // Fill with available audio. If the producer is late, insert only enough
            // silence to cover the next engine period rather than the entire free space.
            const UINT32 missing = periodFrames > padding ? periodFrames - padding : 0;
            const UINT32 frames = std::min(free, std::max(queued, missing));
            if (frames == 0) continue;
            UINT32 mixedFrames = 0;
            result = WriteOutput(render.Get(), resamp, frames, mixedFrames, muted);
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
#else
    // POSIX (Linux PipeWire/PulseAudio/ALSA & macOS CoreAudio) output via SDL2 audio.
    struct SfxMix
    {
        std::mutex lock;
        std::vector<float> samples; // interleaved stereo at device rate
        size_t pos = 0;
        uint32_t deviceRate = kRate;
    } g_sfx;

    struct SdlAudioCtx
    {
        Resampler resamp;
        bool muted = false;
    };

    void SdlAudioCallback(void* userdata, Uint8* stream, int len)
    {
        auto* ctx = static_cast<SdlAudioCtx*>(userdata);
        auto* out = reinterpret_cast<float*>(stream);
        const uint32_t frames = uint32_t(len) / (2 * sizeof(float));
        const uint32_t mixed = ctx->resamp.Process(out, frames, ctx->muted);
        if (ctx->muted || mixed == 0)
        {
            std::fill(out, out + frames * 2, 0.0f);
        }
        else if (mixed < frames)
        {
            std::fill(out + mixed * 2, out + frames * 2, 0.0f);
            g_underrunFrames += frames - mixed;
            g_underrunEvents++;
        }
        if (mixed) g_outputFramesWritten.fetch_add(mixed, std::memory_order_relaxed);
        // Mix any active achievement popup WAV on top.
        std::lock_guard<std::mutex> sl(g_sfx.lock);
        if (g_sfx.pos < g_sfx.samples.size() / 2)
        {
            const size_t avail = g_sfx.samples.size() / 2 - g_sfx.pos;
            const size_t n = std::min<size_t>(frames, avail);
            for (size_t i = 0; i < n * 2; ++i)
                out[i] = std::clamp(out[i] + g_sfx.samples[g_sfx.pos * 2 + i], -1.0f, 1.0f);
            g_sfx.pos += n;
        }
    }

    void WasapiThread()
    {
        NameHostThread("sdl-audio");
        if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO))
        {
            EndStartupWait();
            Log("[audio] SDL2 audio subsystem not available (continuing muted)");
            return;
        }
        SdlAudioCtx ctx;
        ctx.muted = getenv("PEGGLE2_TEST_MUTE") != nullptr;
        SDL_AudioSpec want{}, have{};
        want.freq = kRate;
        want.format = AUDIO_F32SYS;
        want.channels = 2;
        want.samples = 512;
        want.callback = SdlAudioCallback;
        want.userdata = &ctx;
        SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
        if (dev == 0)
        {
            EndStartupWait();
            Log("[audio] SDL_OpenAudioDevice failed: %s (continuing muted)", SDL_GetError());
            return;
        }
        ctx.resamp.Init(have.freq > 0 ? uint32_t(have.freq) : kRate);
        {
            std::lock_guard<std::mutex> sl(g_sfx.lock);
            g_sfx.deviceRate = have.freq > 0 ? uint32_t(have.freq) : kRate;
        }
        // Wait briefly for initial guest audio frames so playback starts smoothly.
        {
            std::unique_lock<std::mutex> lock(g_outLock);
            g_outReady.wait_for(lock, std::chrono::milliseconds(250), [] {
                return g_audioStop.load(std::memory_order_acquire) || g_out.Frames() >= kFrameSamples * 4;
            });
        }
        if (!g_audioStop.load(std::memory_order_acquire))
        {
            SDL_PauseAudioDevice(dev, 0);
            g_wasapiRunning = true;
            EndStartupWait();
            Log("[audio] SDL2 audio output started (%d Hz stereo, %u-sample buffer, driver %s)",
                have.freq, unsigned(have.samples), SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "unknown");
            std::unique_lock<std::mutex> lock(g_outLock);
            g_outReady.wait(lock, [] { return g_audioStop.load(std::memory_order_acquire); });
        }
        g_wasapiRunning = false;
        EndStartupWait();
        SDL_CloseAudioDevice(dev);
    }
#endif
}

#ifndef _WIN32
// Decode a standard PCM / IEEE-float WAV (8/16/24-bit PCM or 32-bit float, mono/stereo)
// for async achievement popup playback (works both during gameplay and on the start screen).
void PlayWavMemoryAsync(const uint8_t* wav, size_t len, float gain)
{
    if (!wav || len < 44 || memcmp(wav, "RIFF", 4) != 0 || memcmp(wav + 8, "WAVE", 4) != 0) return;
    uint16_t audioFmt = 0, channels = 0, bitsPerSample = 0;
    uint32_t sampleRate = 0;
    const uint8_t* dataPtr = nullptr;
    uint32_t dataSize = 0;
    size_t pos = 12;
    while (pos + 8 <= len)
    {
        uint32_t chunkSize = uint32_t(wav[pos + 4]) | (uint32_t(wav[pos + 5]) << 8) |
                             (uint32_t(wav[pos + 6]) << 16) | (uint32_t(wav[pos + 7]) << 24);
        if (pos + 8 + chunkSize > len) break;
        if (memcmp(wav + pos, "fmt ", 4) == 0 && chunkSize >= 16)
        {
            const uint8_t* f = wav + pos + 8;
            audioFmt = uint16_t(f[0] | (f[1] << 8));
            channels = uint16_t(f[2] | (f[3] << 8));
            sampleRate = uint32_t(f[4]) | (uint32_t(f[5]) << 8) | (uint32_t(f[6]) << 16) | (uint32_t(f[7]) << 24);
            bitsPerSample = uint16_t(f[14] | (f[15] << 8));
        }
        else if (memcmp(wav + pos, "data", 4) == 0)
        {
            dataPtr = wav + pos + 8;
            dataSize = chunkSize;
        }
        pos += 8 + chunkSize + (chunkSize & 1);
    }
    const bool validPcm = (audioFmt == 1) && (bitsPerSample == 8 || bitsPerSample == 16 || bitsPerSample == 24);
    const bool validFlt = (audioFmt == 3) && (bitsPerSample == 32);
    if (!dataPtr || (!validPcm && !validFlt) || (channels != 1 && channels != 2) || sampleRate == 0) return;

    const size_t bytesPerSample = bitsPerSample / 8;
    const size_t frameBytes = channels * bytesPerSample;
    const size_t srcFrames = dataSize / frameBytes;
    if (!srcFrames) return;

    auto readSample = [&](const uint8_t* p) -> float {
        if (audioFmt == 3)
        {
            float f = 0.0f;
            memcpy(&f, p, 4);
            return std::clamp(f, -1.0f, 1.0f);
        }
        if (bitsPerSample == 8) return (int(p[0]) - 128) / 128.0f;
        if (bitsPerSample == 16)
        {
            int16_t s = 0;
            memcpy(&s, p, 2);
            return s / 32768.0f;
        }
        int32_t s = int32_t(p[0]) | (int32_t(p[1]) << 8) | (int32_t(int8_t(p[2])) << 16);
        return s / 8388608.0f;
    };

    const uint32_t dstRate = g_wasapiRunning.load(std::memory_order_acquire)
        ? (g_sfx.deviceRate ? g_sfx.deviceRate : kRate)
        : kRate;
    const size_t dstFrames = size_t(double(srcFrames) * double(dstRate) / double(sampleRate));
    if (!dstFrames) return;

    std::vector<float> pcm(dstFrames * 2);
    for (size_t i = 0; i < dstFrames; ++i)
    {
        size_t si = std::min<size_t>(srcFrames - 1, size_t(double(i) * double(sampleRate) / double(dstRate)));
        const uint8_t* f = dataPtr + si * frameBytes;
        float l = readSample(f) * gain;
        float r = (channels == 2 ? readSample(f + bytesPerSample) * gain : l);
        pcm[i * 2 + 0] = std::clamp(l, -1.0f, 1.0f);
        pcm[i * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
    }

    if (g_wasapiRunning.load(std::memory_order_acquire))
    {
        std::lock_guard<std::mutex> sl(g_sfx.lock);
        g_sfx.samples = std::move(pcm);
        g_sfx.pos = 0;
        return;
    }

    // Start screen (main audio stream hasn't started yet): play directly on a short-lived SDL2 device.
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO)) return;
    static std::atomic<uint64_t> s_previewGen{ 0 };
    uint64_t myGen = ++s_previewGen;
    std::thread([buf = std::move(pcm), dstRate, myGen]() {
        SDL_AudioSpec want{}, have{};
        want.freq = int(dstRate);
        want.format = AUDIO_F32SYS;
        want.channels = 2;
        want.samples = 512;
        SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (!dev) return;
        if (SDL_QueueAudio(dev, buf.data(), Uint32(buf.size() * sizeof(float))) == 0)
        {
            SDL_PauseAudioDevice(dev, 0);
            while (SDL_GetQueuedAudioSize(dev) > 0 && s_previewGen.load(std::memory_order_acquire) == myGen)
                peggle2::plat::SleepMs(15);
        }
        SDL_CloseAudioDevice(dev);
    }).detach();
}
#endif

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
                // Normalize the 5.1 -> stereo sum so Wwise's 0.80 per-channel ceiling stays linear
                // even during dense peg flurries (0.80 + 0.7071*(0.80 + 0.33) ~= 1.60 -> 1.00).
                constexpr float kDownmixGain = 0.625f;
                float l = (fl + 0.7071f * (fc + bl)) * kDownmixGain;
                float r = (fr + 0.7071f * (fc + br)) * kDownmixGain;
                g_clipped += (std::fabs(l) > 1.0f) + (std::fabs(r) > 1.0f);
                g_samplesOut += 2;
                // Safety soft-clip above 0.95 (transparent in normal play; prevents hard clipping on extreme sums).
                auto softClip = [](float x) {
                    float ax = std::fabs(x);
                    if (ax <= 0.95f) return x;
                    float y = 0.95f + 0.05f * std::tanh((ax - 0.95f) / 0.05f);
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
#ifdef _WIN32
    g_wasapiThread = std::jthread(WasapiThread);
    std::atexit([] {
        g_wasapiThread.request_stop();
        g_wasapiThread.join();
    });
#else
    g_audioStop.store(false, std::memory_order_release);
    g_wasapiThread = std::thread(WasapiThread);
    std::atexit([] {
        {
            std::lock_guard<std::mutex> lock(g_outLock);
            g_audioStop.store(true, std::memory_order_release);
        }
        g_outReady.notify_all();
        if (g_wasapiThread.joinable()) g_wasapiThread.join();
    });
#endif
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
    g_framesSubmitted.fetch_add(1, std::memory_order_relaxed);
    if (uint32_t p = ctx.r4.u32)
    {
        const uint8_t* src = GuestPtr(p);
        const uint32_t client = ctx.r3.u32 & 0xFFFF;
        std::lock_guard<std::mutex> g(g_mixLock);
        g_mixHasData = true;
        for (uint32_t ch = 0; ch < kGuestChannels; ch++)
        {
            const uint8_t* cs = src + size_t(ch) * kFrameSamples * 4;
            float* dst = g_mix + ch * kFrameSamples;
            float chPeak = client < 4 ? g_clientPeak[client][ch] : 0.0f;
            for (uint32_t i = 0; i < kFrameSamples; i++)
            {
                uint32_t raw;
                memcpy(&raw, cs + size_t(i) * 4, 4);
                uint32_t bits = __builtin_bswap32(raw);
                if ((bits & 0x7F800000u) == 0x7F800000u) continue;   // skip NaN/Inf
                float f;
                memcpy(&f, &bits, 4);
                dst[i] += f;
                float af = std::fabs(f);
                if (af > chPeak) chPeak = af;
            }
            if (client < 4) g_clientPeak[client][ch] = chPeak;
        }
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
