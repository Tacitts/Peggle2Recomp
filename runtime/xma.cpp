// XMA decoder emulation (the console's hardware XMA2 decoder) on FFmpeg's xma2 decoder.
//
// The title fills 64-byte XMA contexts (XMACreateContext) with input buffers of 2 KB XMA2
// packets and an output ring of 256-byte blocks, and reads 16-bit big-endian PCM from the ring.
// Each audio tick, before the render-driver clients mix, every live context with a valid output
// buffer and a valid input buffer is decoded until its output ring is full.
//
// Context layout (dwords, big-endian; bitfields LSB first), as documented by Xenia:
//   d0: in0 packet count:12, loop count:8, in0 valid:1 @20, in1 valid:1 @21,
//       output block count:5 @22, output write offset:5 @27
//   d1: in1 packet count:12, loop subframe start:2, end:3, skip:3, subframe decode count:4 @20,
//       output padding:3 @24, sample rate:2 @27 (24/32/44.1/48 kHz), stereo:1 @29, -, output valid:1 @31
//   d2: input read offset:26 (bits from the current buffer's start)
//   d3: loop start:26, d4: loop end:26, packet metadata:5 @26, current buffer:1 @31
//   d5/d6: input buffer 0/1 (physical), d7: output buffer (physical), d8: work buffer,
//   d9: output read offset:5
#include "runtime.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <algorithm>
#include <vector>

#ifdef PEGGLE2_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/log.h>
}
#endif

namespace
{
    constexpr uint32_t kPacketBytes = 2048, kPacketBits = kPacketBytes * 8, kBlockBytes = 256;
    constexpr uint32_t kSampleRates[4] = { 24000, 32000, 44100, 48000 };

    uint32_t Bits(uint32_t v, int at, int n) { return (v >> at) & ((1u << n) - 1); }
    uint32_t SetBits(uint32_t v, int at, int n, uint32_t x)
    {
        uint32_t m = ((1u << n) - 1) << at;
        return (v & ~m) | ((x << at) & m);
    }

#ifdef PEGGLE2_HAVE_FFMPEG
    // ---- XMA2 frame map --------------------------------------------------------------------
    // A buffer is a run of 2 KB packets. Packet header (32 bits, big-endian): frame count:6 @26
    // (frames starting in this packet), first frame offset:15 @11 (bits after the header),
    // metadata:3 @8, packet skip:8. Frames are packed back to back across packets (headers
    // skipped); each starts with a 15-bit length in bits (0x7FFF = padding to the next packet)
    // and decodes to 512 samples per channel. Positions are buffer bit offsets including the
    // headers - the coordinates of the context's read offset and loop points.
    constexpr uint32_t kSamplesPerFrame = 512;
    struct FrameMap
    {
        uint32_t ptr = 0, count = 0;
        std::vector<std::pair<uint32_t, uint32_t>> frames;   // [start, end)
        std::vector<uint32_t> firstStart;                     // per packet, ~0u = no frame starts
        std::vector<uint16_t> endingIn;                       // per packet: frames ending in it
        uint32_t resyncs = 0;
    };

    uint32_t Advance(uint32_t b, uint32_t n)
    {
        while (n)
        {
            uint32_t end = (b / kPacketBits + 1) * kPacketBits;
            if (b + n < end) return b + n;
            n -= end - b;
            b = end + 32;   // skip the next packet's header
        }
        return b;
    }

    void BuildFrameMap(FrameMap& m, uint32_t ptr, uint32_t count)
    {
        m = FrameMap{};
        m.ptr = ptr;
        m.count = count;
        const uint8_t* buf = GuestPtr(0xA0000000u | ptr);
        uint32_t total = count * kPacketBits;
        m.firstStart.assign(count, ~0u);
        m.endingIn.assign(count, 0);
        for (uint32_t p = 0; p < count; p++)
        {
            uint32_t h = (uint32_t(buf[p * kPacketBytes]) << 24) | (buf[p * kPacketBytes + 1] << 16) | (buf[p * kPacketBytes + 2] << 8) | buf[p * kPacketBytes + 3];
            if (h >> 26) m.firstStart[p] = p * kPacketBits + 32 + ((h >> 11) & 0x7FFF);
        }
        auto bit = [&](uint32_t b) { return (buf[b >> 3] >> (7 - (b & 7))) & 1; };
        auto nextFirst = [&](uint32_t fromPacket) {
            for (uint32_t p = fromPacket; p < count; p++) if (m.firstStart[p] != ~0u) return m.firstStart[p];
            return total;
        };
        uint32_t cur = nextFirst(0);
        while (cur + 15 < total)
        {
            uint32_t len = 0, b = cur;
            for (int i = 0; i < 15 && b < total; i++) { len = (len << 1) | bit(b); b = Advance(b, 1); }
            if (len == 0x7FFF || len < 15) { cur = nextFirst(cur / kPacketBits + 1); continue; }   // padding
            uint32_t end = Advance(cur, len);
            if (end > total) break;
            m.frames.push_back({ cur, end });
            uint32_t ep = (end - 1) / kPacketBits;
            if (ep < count) m.endingIn[ep]++;
            // A frame ending in a later packet: the next frame must be where that packet's header says.
            uint32_t sp = cur / kPacketBits;
            cur = end;
            if (ep > sp && ep < count && m.firstStart[ep] != ~0u && cur != m.firstStart[ep]) { m.resyncs++; cur = m.firstStart[ep]; }
        }
    }

    struct HostContext
    {
        AVCodecContext* codec = nullptr;
        AVPacket* packet = nullptr;
        AVFrame* frame = nullptr;
        uint32_t rate = 0, channels = 0, inputPtr = 0;
        uint32_t expectedReadOffset = 0xFFFFFFFF;   // where we left off (to notice seeks)
        std::vector<uint8_t> pending;                // decoded PCM (16-bit BE, interleaved) not yet written
        size_t pendingHead = 0;                      // read cursor into `pending` (avoids per-block memmove)
        size_t PendingSize() const { return pending.size() - pendingHead; }
        bool PendingEmpty() const { return pendingHead >= pending.size(); }
        const uint8_t* PendingData() const { return pending.data() + pendingHead; }
        void ClearPending() { pending.clear(); pendingHead = 0; }
        void ConsumePending(size_t n)
        {
            pendingHead += n;
            if (pendingHead >= pending.size()) ClearPending();
            else if (pendingHead >= 4096)
            {
                pending.erase(pending.begin(), pending.begin() + pendingHead);
                pendingHead = 0;
            }
        }
        std::vector<uint8_t> packetData;
        uint64_t packets = 0;
        float peak = 0;                              // decoded peak since the last log (debugging)
        uint32_t switches = 0, seeks = 0, reopens = 0, restarts = 0, loopsTaken = 0;
        uint32_t lastWrite = 0xFFFFFFFF;             // output write offset we last left
        bool loggedBadOffset = false;                // diagnostic: out-of-range ring offsets seen
        std::chrono::steady_clock::time_point badIdleRingSince{};
        uint32_t outputRevoked = 0;                  // output buffer invalidated by the title mid-tick
        uint32_t finished = 0;                       // times the voice finished (output valid cleared)
        bool ended = false;                          // input ran out (next valid input = new sound)
        uint32_t lastLoop[3] = {};                   // loop count, start, end seen (debugging)
        // Frame-accurate position since the decoder (re)started at startBit: samples to drop
        // (frames ahead of startBit in its packet), samples decoded since.
        FrameMap map;
        bool needBegin = true;
        uint32_t startBit = 0;
        uint32_t feedBit = 0;      // next packet to feed the decoder (internal)
        uint64_t skip = 0, sinceStart = 0;
        uint64_t passSkip = 0;   // leading samples of this pass dropped by a subframe skip (see BeginAt)
        uint32_t checkMismatches = 0, checkedPackets = 0;
        bool loopLogged = false;
        // PEGGLE2_XMA_DUMP=1 (debugging): the output of a looping voice, as written to the title's
        // ring, goes to xmadump/<context>_<n>_<rate>_<channels>.pcm (16-bit little-endian), and
        // its loop jumps, seeks and restarts are logged at their sample position in that file.
        FILE* dump = nullptr;
        uint64_t dumped = 0;     // samples (per channel) written to the dump
        uint32_t dumpAddr = 0;
        // With PEGGLE2_XMA_DUMP: every voice start is logged ([xmavoice]), with its peak when it
        // finishes; packets FFmpeg rejects are counted; a voice that decodes to pure silence has
        // its compressed input saved once (xmadump/raw_<context>_<n>.xma).
        float voicePeak = 0;
        uint64_t voicePackets = 0;
        uint32_t sendErrors = 0;
        int lastSendError = 0;
        bool rawSaved = false;
        ~HostContext()
        {
            if (dump) fclose(dump);
            av_frame_free(&frame);
            av_packet_free(&packet);
            avcodec_free_context(&codec);
        }
    };
    std::mutex g_lock;
    std::unordered_map<uint32_t, std::unique_ptr<HostContext>> g_host;   // guest context -> decoder
    std::atomic<uint64_t> g_totalPackets{ 0 };

    bool OpenDecoder(HostContext& h, uint32_t rate, uint32_t channels)
    {
        static bool logMuted = [] { av_log_set_level(AV_LOG_ERROR); return true; }();
        (void)logMuted;
        avcodec_free_context(&h.codec);
        static bool logged = false;
        const AVCodec* dec = avcodec_find_decoder(AV_CODEC_ID_XMA2);
        if (!dec)
        {
            if (!logged) { logged = true; Log("[xma] FFmpeg has no XMA2 decoder"); }
            return false;
        }
        h.codec = avcodec_alloc_context3(dec);
        h.codec->sample_rate = int(rate);
        av_channel_layout_default(&h.codec->ch_layout, int(channels));
        // What a container would give FFmpeg: the packet size, and XMA2WAVEFORMATEX (34 bytes,
        // little-endian): stream count 1, channel mask (FC for mono, FL|FR for stereo).
        h.codec->block_align = int(kPacketBytes);
        h.codec->extradata = (uint8_t*)av_mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE);
        h.codec->extradata_size = 34;
        h.codec->extradata[0] = 1;
        h.codec->extradata[2] = channels == 2 ? 0x03 : 0x04;
        if (int err = avcodec_open2(h.codec, dec, nullptr); err < 0)
        {
            if (!logged) { logged = true; Log("[xma] avcodec_open2(xma2, %u Hz, %u ch) failed: %d", rate, channels, err); }
            avcodec_free_context(&h.codec);
            return false;
        }
        if (!h.packet) h.packet = av_packet_alloc();
        if (!h.frame) h.frame = av_frame_alloc();
        h.rate = rate;
        h.channels = channels;
        h.ClearPending();
        return true;
    }

    // Decode one 2 KB packet into h.pending (16-bit big-endian, interleaved).
    void DecodePacket(HostContext& h, const uint8_t* data, uint32_t packetIndex)
    {
        uint64_t decoded = 0;
        if (data)
        {
            h.packetData.assign(data, data + kPacketBytes);
            h.packetData.resize(kPacketBytes + AV_INPUT_BUFFER_PADDING_SIZE, 0);
            h.packet->data = h.packetData.data();
            h.packet->size = int(kPacketBytes);
            int err = avcodec_send_packet(h.codec, h.packet);
            if (err < 0) { h.sendErrors++; h.lastSendError = err; return; }
            h.voicePackets++;
        }
        else if (avcodec_send_packet(h.codec, nullptr) < 0) return;   // drain
        while (avcodec_receive_frame(h.codec, h.frame) == 0)
        {
            int n = h.frame->nb_samples, ch = std::min<int>(h.frame->ch_layout.nb_channels, int(h.channels));
            if (n <= 0) continue;
            bool planar = av_sample_fmt_is_planar(AVSampleFormat(h.frame->format));
            decoded += uint64_t(n);
            static const bool testTone = getenv("PEGGLE2_XMA_TEST") != nullptr;   // debugging: square wave
            if (h.skip >= uint64_t(n)) { h.skip -= uint64_t(n); continue; }
            int startI = int(h.skip);
            h.skip = 0;
            h.sinceStart += uint64_t(n - startI);
            size_t addBytes = size_t(n - startI) * size_t(h.channels) * 2;
            size_t oldSize = h.pending.size();
            h.pending.resize(oldSize + addBytes);
            uint8_t* outP = h.pending.data() + oldSize;
            for (int i = startI; i < n; i++)
            {
                for (int c = 0; c < int(h.channels); c++)
                {
                    float v = 0;
                    if (c < ch)
                        v = planar ? ((const float*)h.frame->extended_data[c])[i] : ((const float*)h.frame->extended_data[0])[i * ch + c];
                    if (testTone) v = ((i / 64) & 1) ? 0.5f : -0.5f;
                    if (!std::isfinite(v)) v = 0.0f;
                    float av = std::fabs(v);
                    if (av > h.peak) h.peak = av;
                    if (av > h.voicePeak) h.voicePeak = av;
                    // Smooth C1 soft-clip above 0.92 so lossy XMA2 overshoots (up to ~1.25) don't hard-clip to static.
                    float sv = v;
                    if (av > 0.92f)
                    {
                        float y = 0.92f + 0.08f * std::tanh((av - 0.92f) / 0.08f);
                        sv = v < 0.0f ? -y : y;
                    }
                    float scaled = std::clamp(sv, -1.0f, 1.0f) * 32767.0f;
                    int s = int(scaled + (scaled >= 0.0f ? 0.5f : -0.5f));
                    *outP++ = uint8_t(uint16_t(s) >> 8);
                    *outP++ = uint8_t(s);
                }
            }
        }
        // Self-check: the frame map and the decoder must agree on the frames ending here
        // (frame-accurate loops depend on it). Packets right after a (re)start are skipped.
        if (!data) return;
        if (packetIndex < h.map.endingIn.size() && !h.needBegin)
        {
            h.checkedPackets++;
            if (decoded != uint64_t(h.map.endingIn[packetIndex]) * kSamplesPerFrame)
            {
                h.checkMismatches++;
                static int logged = 0;
                if (logged++ < 10)
                    Log("[xma] frame map check: packet %u decoded %llu samples, map says %u frames", packetIndex,
                        (unsigned long long)decoded, h.map.endingIn[packetIndex]);
            }
        }
        h.packets++;
        g_totalPackets++;
    }

    // Start a sound over: the title re-armed the context (reset the output ring, moved the read
    // position, or gave new input after the previous sound ran out).
    void DumpEvent(HostContext& h, const char* what, uint64_t a = 0, uint64_t b = 0)
    {
        // Every looping voice's events (also before its first block reaches the dump file).
        static const bool dumpOn = getenv("PEGGLE2_XMA_DUMP") != nullptr;
        if (dumpOn && (h.dump || h.lastLoop[0]))
            Log("[xmadump] t=%llu %08X at sample %llu (+%zu pending): %s %llu %llu", (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), h.dumpAddr,
                (unsigned long long)h.dumped, h.PendingSize() / (2 * std::max<uint32_t>(h.channels, 1)), what,
                (unsigned long long)a, (unsigned long long)b);
    }

    // A voice (re)starts on this context: log it (PEGGLE2_XMA_DUMP) and reset its per-voice counters.
    void VoiceStart(HostContext& h, uint32_t addr, const uint32_t* d, const char* why)
    {
        static const bool dumpOn = getenv("PEGGLE2_XMA_DUMP") != nullptr;
        if (dumpOn)
            Log("[xmavoice] t=%llu %08X start (%s): %u Hz %u ch, input %u+%u packets, loop count %u %u..%u, previous voice peak %.3f, %llu packets, %u rejected (last error %d)",
                (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                addr, why, h.rate, h.channels, Bits(d[0], 0, 12), Bits(d[1], 0, 12), Bits(d[0], 12, 8), Bits(d[3], 0, 26), Bits(d[4], 0, 26),
                h.voicePeak, (unsigned long long)h.voicePackets, h.sendErrors, h.lastSendError);
        h.voicePeak = 0;
        h.voicePackets = 0;
        h.sendErrors = 0;
        h.lastSendError = 0;
        h.rawSaved = false;
    }

    void Restart(HostContext& h)
    {
        DumpEvent(h, "restart (pending output dropped)");
        avcodec_flush_buffers(h.codec);
        h.ClearPending();
        h.needBegin = true;
    }

    // (Re)start position R: the decoder resumes at the first frame starting in R's packet, so
    // drop the frames between that and R.
    // Output in the hardware's subframes: 256-byte blocks, 128 samples per channel.
    constexpr uint32_t kSamplesPerSubframe = 128;

    // (Re)start decoding at bit offset r. subframeSkip: leading subframes of the first frame the
    // hardware leaves out (loop_subframe_skip after a loop jump, output_buffer_padding at a decode
    // position the title set; as in xenia-canary's XmaContextNew).
    void BeginAt(HostContext& h, uint32_t r, uint32_t subframeSkip = 0)
    {
        h.startBit = r;
        h.feedBit = r;
        h.sinceStart = 0;
        h.skip = uint64_t(subframeSkip) * kSamplesPerSubframe;
        h.passSkip = h.skip;
        h.needBegin = false;
        h.codec->flags2 &= ~AV_CODEC_FLAG2_SKIP_MANUAL;
        uint32_t p = r / kPacketBits;
        if (p >= h.map.firstStart.size()) return;
        uint32_t first = h.map.firstStart[p];
        for (auto& [fs, fe] : h.map.frames)
            if (fs >= first && fs < r) h.skip += kSamplesPerFrame;
        // Keep FFmpeg's 64 startup samples in the preroll that we discard ourselves.
        // Otherwise the frame-based seek skips those samples a second time.
        if (h.skip > h.passSkip) h.codec->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
    }

    void ProcessContext(uint32_t addr, HostContext& h)
    {
        uint32_t d[10], o[10];
        for (int i = 0; i < 10; i++) o[i] = d[i] = Load32(addr + i * 4);
        uint32_t blocks = Bits(d[0], 22, 5);
        uint32_t outPtr = d[7];
        if (!Bits(d[1], 31, 1) || !blocks || !outPtr)
        {
            h.badIdleRingSince = {};
            return;
        }
        uint32_t write = Bits(d[0], 27, 5), read = Bits(d[9], 0, 5);
        // The title owns these offsets. Give it a chance to update them before using
        // them in the block address or the free-space calculation.
        if (write >= blocks || read >= blocks)
        {
            if (!h.loggedBadOffset)
                Log("[xma] context 0x%08X: offsets out of range (write %u, read %u, ring %u blocks at phys 0x%08X)",
                    addr, write, read, blocks, outPtr);
            h.loggedBadOffset = true;
            if (Bits(d[0], 20, 2))
            {
                h.badIdleRingSince = {};
                return;
            }

            // An idle voice with a persistently invalid ring can never drain. Mark it
            // finished without touching the ring, unless the title has changed its state.
            const auto now = std::chrono::steady_clock::now();
            if (h.badIdleRingSince == std::chrono::steady_clock::time_point{}) h.badIdleRingSince = now;
            if (now - h.badIdleRingSince >= std::chrono::milliseconds(100) &&
                Load32(addr) == d[0] && Load32(addr + 28) == outPtr && Load32(addr + 36) == d[9] &&
                __sync_bool_compare_and_swap(reinterpret_cast<uint32_t*>(GuestPtr(addr + 4)),
                    __builtin_bswap32(d[1]), __builtin_bswap32(SetBits(d[1], 31, 1, 0))))
            {
                h.ClearPending();
                h.ended = true;
                h.finished++;
                h.badIdleRingSince = {};
                Log("[xma] context 0x%08X: stopped idle voice with invalid ring offsets", addr);
            }
            return;
        }
        h.badIdleRingSince = {};
        uint32_t rate = kSampleRates[Bits(d[1], 27, 2)], channels = Bits(d[1], 29, 1) ? 2 : 1;
        // The decoder keeps its state across input buffers (frames span packets and buffers);
        // it is only rebuilt when the format changes.
        if (!h.codec || h.rate != rate || h.channels != channels)
        {
            if (!OpenDecoder(h, rate, channels)) return;
            h.reopens++;
            VoiceStart(h, addr, d, "decoder opened");
            h.needBegin = true;
            h.expectedReadOffset = 0xFFFFFFFF;
            h.lastWrite = 0xFFFFFFFF;
        }
        uint32_t current = Bits(d[4], 31, 1);
        if (h.lastWrite != 0xFFFFFFFF && write != h.lastWrite) { Restart(h); h.restarts++; }   // ring reset by the title
        if (h.ended && Bits(d[0], current ? 21 : 20, 1)) { VoiceStart(h, addr, d, "new input after the end"); Restart(h); h.ended = false; }      // new input after the end
        h.lastLoop[0] = Bits(d[0], 12, 8);
        h.dumpAddr = addr;
        h.lastLoop[1] = Bits(d[3], 0, 26);
        h.lastLoop[2] = Bits(d[4], 0, 26);
        bool changed = false;
        const uint32_t revokedBefore = h.outputRevoked;
        for (;;)
        {
            // Free blocks in the ring (write == read means empty).
            uint32_t used = (write + blocks - read) % blocks;
            uint32_t freeBlocks = blocks - 1 - used;
            while (freeBlocks && h.PendingSize() >= kBlockBytes)
            {
                // The title may invalidate the output buffer (and free it) at any time from its
                // own threads: re-check right before every write instead of trusting the snapshot.
                uint32_t live1 = Load32(addr + 4), live7 = Load32(addr + 28);
                if (!Bits(live1, 31, 1) || live7 != outPtr || Bits(Load32(addr), 22, 5) != blocks)
                {
                    h.outputRevoked++;
                    freeBlocks = 0;
                    changed = false;
                    break;
                }
                const uint8_t* pData = h.PendingData();
                memcpy(GuestPtr(0xA0000000u | (outPtr + write * kBlockBytes)), pData, kBlockBytes);
                static const bool dumpOn = getenv("PEGGLE2_XMA_DUMP") != nullptr;
                if (dumpOn && !h.dump && h.lastLoop[0])
                {
                    static std::atomic<int> serial{ 0 };
                    std::filesystem::create_directories("xmadump");
                    char name[96];
                    snprintf(name, sizeof(name), "xmadump/%08X_%03d_%u_%u.pcm", addr, serial++, h.rate, h.channels);
                    h.dump = fopen(name, "wb");
                    h.dumpAddr = addr;
                    h.dumped = 0;
                    if (h.dump) Log("[xmadump] t=%llu %08X -> %s (loop %u..%u, count %u)", (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), addr, name, h.lastLoop[1], h.lastLoop[2], h.lastLoop[0]);
                }
                if (h.dump)
                {
                    uint8_t le[kBlockBytes];
                    for (uint32_t i = 0; i < kBlockBytes; i += 2) { le[i] = pData[i + 1]; le[i + 1] = pData[i]; }
                    fwrite(le, 1, kBlockBytes, h.dump);
                    fflush(h.dump);
                    h.dumped += kBlockBytes / (2 * h.channels);
                }
                h.ConsumePending(kBlockBytes);
                write = (write + 1) % blocks;
                freeBlocks--;
                changed = true;
            }
            if (!freeBlocks) break;

            uint32_t validBit = current ? 21 : 20;
            if (!Bits(d[0], validBit, 1))
            {
                // FFmpeg holds back decoded XMA samples until it sees the end of the stream.
                // Drain once after both inputs are consumed, before padding the last block.
                if (!h.ended && !Bits(d[0], 20, 2) && h.voicePackets)
                    DecodePacket(h, nullptr, 0);
                h.ended = true;   // starved or finished: the next valid input starts fresh
                // Write the drained samples as well as any partial final block. The title waits
                // for the ring to empty before recycling the voice (see finishIfDone below).
                if (!h.PendingEmpty())
                {
                    if (h.PendingSize() < kBlockBytes) h.pending.resize(h.pendingHead + kBlockBytes, 0);
                    continue;
                }
                break;
            }
            uint32_t count = current ? Bits(d[1], 0, 12) : Bits(d[0], 0, 12);
            uint32_t readOffset = Bits(d[2], 0, 26);
            if (h.expectedReadOffset != 0xFFFFFFFF && readOffset != h.expectedReadOffset)
            {
                h.seeks++;
                DumpEvent(h, "seek: title moved the read offset from/to", h.expectedReadOffset, readOffset);
                Restart(h);       // the title moved the read position
            }
            uint32_t inPtr = current ? d[6] : d[5];
            if (h.map.ptr != inPtr || h.map.count != count) BuildFrameMap(h.map, inPtr, count);
            if (h.needBegin)
            {
                // A decode position the title set: skip output_buffer_padding (d1 bits 24-26)
                // leading subframes, then clear the field, as the hardware does.
                uint32_t padding = Bits(d[1], 24, 3);
                BeginAt(h, readOffset, padding);
                if (padding) { d[1] = SetBits(d[1], 24, 3, 0); changed = true; }
            }
            uint32_t packet = h.feedBit / kPacketBits;
            if (packet >= count)
            {
                // Buffer finished: hand it back and continue with the other one (same stream:
                // the decoder carries on, positions restart at the new buffer's start).
                d[0] = SetBits(d[0], validBit, 1, 0);
                current ^= 1;
                d[4] = SetBits(d[4], 31, 1, current);
                d[2] = SetBits(d[2], 0, 26, 32);
                h.expectedReadOffset = 32;
                h.switches++;
                DumpEvent(h, "input buffer switch to", current);
                h.startBit = 0;
                h.feedBit = 32;
                h.sinceStart = 0;
                changed = true;
                continue;
            }
            DecodePacket(h, GuestPtr(0xA0000000u | (inPtr + packet * kPacketBytes)), packet);
            h.feedBit = (packet + 1) * kPacketBits + 32;
            {   // a voice decoding to pure silence: keep its compressed input once, to tell real silence from a decoder failure
                static const bool dumpOn = getenv("PEGGLE2_XMA_DUMP") != nullptr;
                if (dumpOn && !h.rawSaved && h.voicePackets >= 8 && h.voicePeak == 0.0f)
                {
                    h.rawSaved = true;
                    static std::atomic<int> rawSerial{ 0 };
                    std::filesystem::create_directories("xmadump");
                    char name[96];
                    snprintf(name, sizeof(name), "xmadump/raw_%08X_%03d.xma", addr, rawSerial++);
                    const uint8_t* src = GuestPtr(0xA0000000u | inPtr);
                    size_t bytes = size_t(count) * kPacketBytes, nonzero = 0;
                    for (size_t i = 0; i < bytes; i++) nonzero += src[i] != 0;
                    if (FILE* f = fopen(name, "wb")) { fwrite(src, 1, bytes, f); fclose(f); }
                    Log("[xmavoice] %08X decodes to silence after %llu packets (%u rejected, last error %d): %zu of %zu input bytes non-zero, saved to %s; context %08X %08X %08X %08X %08X",
                        addr, (unsigned long long)h.voicePackets, h.sendErrors, h.lastSendError, nonzero, bytes, name, d[0], d[1], d[2], d[3], d[4]);
                }
            }
            // Read offset as the hardware reports it: the next frame to be decoded, i.e. the first
            // frame starting in the next packet to feed (frame-accurate, ahead of the output, like
            // Xenia). Reporting the output's position instead (behind the input) crashed the
            // sound engine at the main menu.
            uint32_t nextPacket = h.feedBit / kPacketBits;
            uint32_t next = nextPacket < count && h.map.firstStart[nextPacket] != ~0u ? h.map.firstStart[nextPacket] : h.feedBit;
            // Hardware loop: loop count (d0 bits 12-19, 255 = forever), loop start/end (d3/d4) and
            // their subframes (d1: loop_subframe_end bits 12-13, loop_subframe_skip bits 17-19).
            // loop_end is the bit offset where the loop's last frame starts: that frame is decoded
            // and only its first loop_subframe_end + 1 subframes are output; the pass then
            // continues at loop_start, leaving out loop_subframe_skip subframes of its first
            // frame (xenia-canary's XmaContextNew). Sample-accurate: once the frames up to there
            // have been decoded, the output is cut exactly. (Playing past the loop end
            // desynchronised the sound engine and crashed it at the main menu.)
            uint32_t loops = Bits(d[0], 12, 8), loopStart = Bits(d[3], 0, 26), loopEnd = Bits(d[4], 0, 26);
            uint32_t loopSubframeEnd = Bits(d[1], 12, 2), loopSubframeSkip = Bits(d[1], 17, 3);
            if (loops && loopEnd > loopStart && h.startBit < loopEnd)
            {
                uint64_t target = 0;
                uint32_t lastPacket = 0;
                bool endFrameFound = false;
                for (auto& [fs, fe] : h.map.frames)
                {
                    if (fs < h.startBit || fs > loopEnd) continue;
                    lastPacket = std::max(lastPacket, (fe - 1) / kPacketBits);
                    if (fs < loopEnd) target += kSamplesPerFrame;
                    else { target += uint64_t(loopSubframeEnd + 1) * kSamplesPerSubframe; endFrameFound = true; }
                }
                if (!endFrameFound)   // no frame starts at loop_end: up to the frames ending there
                {
                    target = 0;
                    lastPacket = 0;
                    for (auto& [fs, fe] : h.map.frames)
                        if (fs >= h.startBit && fe <= loopEnd) { target += kSamplesPerFrame; lastPacket = std::max(lastPacket, (fe - 1) / kPacketBits); }
                }
                target = target > h.passSkip ? target - h.passSkip : 0;   // the pass's skipped leading subframes
                uint32_t nextPassSkip = loopSubframeSkip;
                // The decoder holds back the last samples it decoded: once the packet with the
                // loop's last frame is in, drain it so the whole loop has come out.
                if (target && h.sinceStart < target && packet >= lastPacket)
                {
                    DecodePacket(h, nullptr, packet);
                    // When a loop spans the buffer's first and last frames, FFmpeg can
                    // already account for the final subframe and the encoder padding.
                    // Applying the hardware's repeat skip again chops off the start.
                    const uint64_t skipSamples = uint64_t(loopSubframeSkip) * kSamplesPerSubframe;
                    const bool fullBufferLoop = endFrameFound && h.startBit == loopStart &&
                        loopStart == h.map.frames.front().first && loopEnd == h.map.frames.back().first && packet + 1 == count;
                    if (fullBufferLoop && h.sinceStart && h.sinceStart + skipSamples == target)
                    {
                        target = h.sinceStart;
                        nextPassSkip = 0;
                    }
                    else if (h.sinceStart < target)
                    {
                        static int logged = 0;
                        if (logged++ < 5) Log("[xma] loop short: %llu of %llu samples after draining", (unsigned long long)h.sinceStart, (unsigned long long)target);
                        h.sinceStart = target;   // jump anyway
                    }
                }
                if (!h.loopLogged)   // debugging: one line per looping sound
                {
                    h.loopLogged = true;
                    Log("[xma] loop: %u packets, loop %u..%u, start %u, %zu frames mapped, target %llu samples, feeding packet %u, output %llu",
                        count, loopStart, loopEnd, h.startBit, h.map.frames.size(), (unsigned long long)target, packet, (unsigned long long)h.sinceStart);
                }
                if (target && h.sinceStart >= target)
                {
                    uint64_t excess = h.sinceStart - target;
                    size_t bytes = size_t(excess) * h.channels * 2;
                    if (bytes <= h.PendingSize())
                    {
                        h.pending.resize(h.pending.size() - bytes);
                        if (h.PendingEmpty()) h.ClearPending();
                    }
                    else
                    {
                        static int logged = 0;
                        if (logged++ < 5) Log("[xma] loop end overshoot already written (%llu samples)", (unsigned long long)excess);
                        h.ClearPending();
                    }
                    if (loops != 255) d[0] = SetBits(d[0], 12, 8, loops - 1);
                    DumpEvent(h, "loop jump: pass samples / excess trimmed", target, excess);
                    avcodec_flush_buffers(h.codec);   // bitstream discontinuity; queued output is kept
                    BeginAt(h, loopStart, nextPassSkip);
                    next = loopStart;
                    static int loggedJumps = 0;
                    if (loggedJumps++ < 20)
                        Log("[xma] loop taken: %llu samples per pass (%u frames), %llu excess trimmed, %u loops left",
                            (unsigned long long)target, uint32_t(target / kSamplesPerFrame), (unsigned long long)excess, loops == 255 ? 255u : loops - 1);
                    h.loopsTaken++;
                }
            }
            d[2] = SetBits(d[2], 0, 26, next);
            h.expectedReadOffset = next;
            changed = true;
        }
        h.lastWrite = write;
        if (h.outputRevoked != revokedBefore) { Restart(h); return; }   // title took the buffer away: write nothing back

        // A finished voice: both input buffers consumed, nothing left to write, and the title has
        // read every block (read offset == write offset). The hardware then stops and clears the
        // output buffer's valid bit, and that is how the title's sound engine learns the voice is
        // done. Without it every sound effect looked like it was still playing: its voices were
        // never freed (live contexts climbed to ~150-170 in a level) and once the pool was used up
        // new sound effects stopped playing while the music went on. Checked against live memory,
        // so a context the title has just refilled is left alone.
        auto finishIfDone = [&] {
            if (!h.ended || !h.PendingEmpty()) return;
            uint32_t c0 = Load32(addr), c1 = Load32(addr + 4), c9 = Load32(addr + 36);
            if (!Bits(c1, 31, 1) || Bits(c0, 20, 1) || Bits(c0, 21, 1)) return;   // already stopped, or refilled
            if (Bits(c0, 27, 5) != Bits(c9, 0, 5)) return;                          // the title is still reading
            Store32(addr + 4, SetBits(c1, 31, 1, 0));
            h.finished++;
            static const bool dumpOn = getenv("PEGGLE2_XMA_DUMP") != nullptr;
            if (dumpOn)
                Log("[xmavoice] t=%llu %08X finished: peak %.3f, %llu packets, %u rejected (last error %d)",
                    (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(),
                    addr, h.voicePeak, (unsigned long long)h.voicePackets, h.sendErrors, h.lastSendError);
        };
        if (!changed) { finishIfDone(); return; }

        // Write back only what the decoder changed, and only where the title hasn't written since
        // the context was read (it refills buffers and resets offsets from its own threads).
        uint32_t c0 = Load32(addr), c2 = Load32(addr + 8), c4 = Load32(addr + 16);
        uint32_t c5 = Load32(addr + 20), c6 = Load32(addr + 24);
        if (Bits(c0, 27, 5) == Bits(o[0], 27, 5)) c0 = SetBits(c0, 27, 5, write);
        else h.lastWrite = Bits(c0, 27, 5);
        // Clear a finished buffer's valid bit unless the title has already refilled it.
        if (Bits(o[0], 20, 1) && !Bits(d[0], 20, 1) && c5 == o[5]) c0 = SetBits(c0, 20, 1, 0);
        if (Bits(o[0], 21, 1) && !Bits(d[0], 21, 1) && c6 == o[6]) c0 = SetBits(c0, 21, 1, 0);
        if (Bits(c0, 12, 8) == Bits(o[0], 12, 8)) c0 = SetBits(c0, 12, 8, Bits(d[0], 12, 8));   // loop count
        if (Bits(c2, 0, 26) == Bits(o[2], 0, 26)) c2 = SetBits(c2, 0, 26, Bits(d[2], 0, 26));
        else h.expectedReadOffset = 0xFFFFFFFF;   // the title moved it meanwhile: follow it next tick
        if (Bits(c4, 31, 1) == Bits(o[4], 31, 1)) c4 = SetBits(c4, 31, 1, Bits(d[4], 31, 1));
        Store32(addr, c0);
        Store32(addr + 8, c2);
        Store32(addr + 16, c4);
        // output_buffer_padding (d1 bits 24-26) consumed at a decode position: clear it, unless
        // the title has written the field meanwhile.
        if (Bits(d[1], 24, 3) != Bits(o[1], 24, 3))
        {
            uint32_t c1 = Load32(addr + 4);
            if (Bits(c1, 24, 3) == Bits(o[1], 24, 3)) Store32(addr + 4, SetBits(c1, 24, 3, Bits(d[1], 24, 3)));
        }
        finishIfDone();
    }
#endif
}

// Called by the audio driver thread once per tick with the live contexts.
// The decoder lock is held for the whole tick, and the live list is taken under it, so a
// context that XMAReleaseContext removed (holding this lock too) is never touched again: the
// title frees its buffers right after releasing it.
std::mutex& XmaDecoderLock()
{
#ifdef PEGGLE2_HAVE_FFMPEG
    return g_lock;
#else
    static std::mutex m;   // no decoder: nothing to wait for
    return m;
#endif
}

void ForgetXmaContext(uint32_t addr)
{
#ifdef PEGGLE2_HAVE_FFMPEG
    g_host.erase(addr);
#endif
}

void XmaTick()
{
#ifdef PEGGLE2_HAVE_FFMPEG
    std::lock_guard<std::mutex> g(g_lock);
    const std::vector<uint32_t> contexts = LiveXmaContexts();
    for (uint32_t c : contexts)
    {
        auto& h = g_host[c];
        if (!h) h = std::make_unique<HostContext>();
        ProcessContext(c, *h);
    }
    static auto nextLog = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() >= nextLog)
    {
        nextLog += std::chrono::seconds(10);
        for (auto& [c, h] : g_host)
            if (h->packets)
                Log("[xma] ctx %08X: %u Hz %u ch, %llu packets, peak %.3f, %u switches, %u seeks, %u restarts, %u reopens, %u loops taken, %u revoked, %u finished, map check %u/%u bad, loop count %u start %u end %u",
                    c, h->rate, h->channels, (unsigned long long)h->packets, h->peak, h->switches, h->seeks, h->restarts, h->reopens, h->loopsTaken, h->outputRevoked, h->finished, h->checkMismatches, h->checkedPackets,
                    h->lastLoop[0], h->lastLoop[1], h->lastLoop[2]), h->peak = 0;
        // Voice states (finished-voice diagnosis): output valid / inputs valid / drained, and the
        // decoder's own view, with raw dwords for a few contexts that look idle but still "playing".
        uint32_t outOff = 0, playing = 0, idleValid = 0, idleNotDrained = 0, idleNotEnded = 0, idlePending = 0;
        int shown = 0;
        for (uint32_t c : contexts)
        {
            uint32_t d0 = Load32(c), d1 = Load32(c + 4), d9 = Load32(c + 36);
            if (!Bits(d1, 31, 1)) { outOff++; continue; }
            if (Bits(d0, 20, 1) || Bits(d0, 21, 1)) { playing++; continue; }
            idleValid++;
            auto it = g_host.find(c);
            bool drained = Bits(d0, 27, 5) == Bits(d9, 0, 5);
            if (!drained) idleNotDrained++;
            if (it != g_host.end() && !it->second->ended) idleNotEnded++;
            if (it != g_host.end() && !it->second->PendingEmpty()) idlePending++;
            if (contexts.size() > 80 && shown++ < 3)   // only when voices pile up again
                Log("[xma] idle-but-valid ctx %08X: %08X %08X %08X %08X %08X in0 %08X in1 %08X out %08X d8 %08X d9 %08X (host: %s, %zu pending bytes, %llu packets)",
                    c, d0, d1, Load32(c + 8), Load32(c + 12), Load32(c + 16), Load32(c + 20), Load32(c + 24), Load32(c + 28), Load32(c + 32), d9,
                    it == g_host.end() ? "none" : it->second->ended ? "ended" : "not ended", it == g_host.end() ? size_t(0) : it->second->PendingSize(),
                    it == g_host.end() ? 0ull : (unsigned long long)it->second->packets);
        }
        Log("[xma] voices: %zu live, %u output off, %u with input, %u idle with output on (%u not drained, %u decoder not ended, %u with pending output)",
            contexts.size(), outOff, playing, idleValid, idleNotDrained, idleNotEnded, idlePending);
    }
#endif
}

uint64_t XmaPacketsDecoded()
{
#ifdef PEGGLE2_HAVE_FFMPEG
    return g_totalPackets.load();
#else
    return 0;
#endif
}
