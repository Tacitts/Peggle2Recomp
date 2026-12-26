// Native C++ PS4 ATRAC9 -> Xbox 360 PCM16 Wwise audio & music merger.
// Uses the already-linked libavcodec (AV_CODEC_ID_ATRAC9) in-process — zero external tools.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/{at9,wwise,wwise_merge,sound,music}.py (GPL-3.0).
#include "ps4/dlc_audio.h"
#include "ps4/dlc_convert.h"
#include "runtime.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "platform.h"

#ifdef PEGGLE2_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}
#endif

namespace peggle2::ps4
{
namespace
{

constexpr uint32_t kCodecXma   = 0x00030001u;
constexpr uint32_t kCodecPcm   = 0x00010001u;
constexpr uint32_t kSfxRate    = 24000u;
constexpr uint32_t kMusicRate  = 32000u;
constexpr uint32_t kLookAhead  = 300u;
constexpr size_t   kStreamOver = 400u * 1024u;
constexpr size_t   kBankAlign  = 16u;

std::string UpperAscii(std::string s)
{
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

inline uint16_t U16LE(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
inline uint32_t U32LE(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint32_t U32BE(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
inline uint32_t ReadU32(const uint8_t* p, bool be) { return be ? U32BE(p) : U32LE(p); }
inline void WriteU32BE(uint8_t* p, uint32_t v)
{
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
inline void PushU16BE(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v));
}
inline void PushU32BE(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(uint8_t(v >> 24)); out.push_back(uint8_t(v >> 16));
    out.push_back(uint8_t(v >> 8)); out.push_back(uint8_t(v));
}

// ---- In-process ATRAC9 decoder (libavcodec) + linear resampler + RIFX PCM16 packer ----------

struct WemAt9Info
{
    uint16_t tag = 0;
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint16_t blockAlign = 0;
    uint16_t samplesPerBlock = 0;
    uint32_t channelMask = 0;
    uint8_t config[4]{};
    uint32_t totalSamples = 0;
    uint16_t delay = 0;
    size_t dataOff = 0;
    size_t dataSize = 0;
};

bool ParseWemAt9(const uint8_t* wem, size_t len, WemAt9Info& info)
{
    if (len < 12 || std::memcmp(wem, "RIFF", 4) != 0 || std::memcmp(wem + 8, "WAVE", 4) != 0)
        return false;
    bool hasFmt = false, hasData = false;
    size_t p = 12;
    while (p + 8 <= len)
    {
        uint32_t sz = U32LE(wem + p + 4);
        if (p + 8 + sz > len) break;
        if (!hasFmt && std::memcmp(wem + p, "fmt ", 4) == 0 && sz >= 34)
        {
            const uint8_t* f = wem + p + 8;
            info.tag = U16LE(f + 0);
            info.channels = U16LE(f + 2);
            info.rate = U32LE(f + 4);
            info.blockAlign = U16LE(f + 12);
            if (info.tag == 0xFFFC)
            {
                info.samplesPerBlock = U16LE(f + 18);
                info.channelMask = U32LE(f + 20);
                std::memcpy(info.config, f + 24, 4);
                info.totalSamples = U32LE(f + 28);
                info.delay = U16LE(f + 32);
                hasFmt = true;
            }
        }
        else if (!hasData && std::memcmp(wem + p, "data", 4) == 0)
        {
            info.dataOff = p + 8;
            info.dataSize = sz;
            hasData = true;
        }
        p += 8 + sz + (sz & 1u);
    }
    return hasFmt && hasData && info.channels > 0 && info.blockAlign > 0 && info.config[0] == 0xFE;
}

std::vector<uint8_t> PackBigEndianPcmWem(uint16_t channels, uint32_t rate, const std::vector<int16_t>& pcm)
{
    uint32_t mask = 0x3u;
    switch (channels)
    {
    case 1: mask = 0x4u; break;
    case 2: mask = 0x3u; break;
    case 4: mask = 0x33u; break;
    case 6: mask = 0x3Fu; break;
    default: mask = 0x3u; break;
    }
    const size_t usable = (pcm.size() / channels) * channels;
    const uint32_t dataBytes = uint32_t(usable * 2);
    const uint32_t bodyBytes = 4 + (8 + 24) + (8 + 4) + (8 + dataBytes);

    std::vector<uint8_t> out;
    out.reserve(8 + bodyBytes);
    out.insert(out.end(), { 'R', 'I', 'F', 'X' });
    PushU32BE(out, bodyBytes);
    out.insert(out.end(), { 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ' });
    PushU32BE(out, 24);
    PushU16BE(out, 0xFFFE);
    PushU16BE(out, channels);
    PushU32BE(out, rate);
    PushU32BE(out, rate * channels * 2);
    PushU16BE(out, uint16_t(channels * 2));
    PushU16BE(out, 16);
    PushU16BE(out, 6);
    PushU16BE(out, 0);
    PushU32BE(out, mask);
    out.insert(out.end(), { 'J', 'U', 'N', 'K' });
    PushU32BE(out, 4);
    PushU32BE(out, 0);
    out.insert(out.end(), { 'd', 'a', 't', 'a' });
    PushU32BE(out, dataBytes);

    size_t base = out.size();
    out.resize(base + dataBytes);
    uint8_t* dst = out.data() + base;
    for (size_t i = 0; i < usable; ++i)
    {
        uint16_t v = uint16_t(pcm[i]);
        dst[i * 2 + 0] = uint8_t(v >> 8);
        dst[i * 2 + 1] = uint8_t(v & 0xFF);
    }
    return out;
}

bool DecodeAt9ToPcmWem(const uint8_t* wem, size_t len, uint32_t targetRate, std::vector<uint8_t>& outWem)
{
#ifndef PEGGLE2_HAVE_FFMPEG
    return false;
#else
    WemAt9Info info{};
    if (!ParseWemAt9(wem, len, info)) return false;

    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_ATRAC9);
    if (!codec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;

    ctx->sample_rate = int(info.rate);
    ctx->block_align = int(info.blockAlign);
    av_channel_layout_default(&ctx->ch_layout, int(info.channels));
    ctx->extradata_size = 12;
    ctx->extradata = static_cast<uint8_t*>(av_mallocz(12 + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!ctx->extradata) { avcodec_free_context(&ctx); return false; }
    ctx->extradata[0] = 1; // version = 1 (LE)
    std::memcpy(ctx->extradata + 4, info.config, 4);

    if (avcodec_open2(ctx, codec, nullptr) < 0)
    {
        avcodec_free_context(&ctx);
        return false;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!pkt || !frame)
    {
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        return false;
    }
    std::vector<float> decoded;
    decoded.reserve(size_t(info.totalSamples + info.delay + info.samplesPerBlock) * info.channels);

    auto drain = [&]() {
        while (avcodec_receive_frame(ctx, frame) == 0)
        {
            const int ch = frame->ch_layout.nb_channels;
            const int ns = frame->nb_samples;
            const size_t base = decoded.size();
            decoded.resize(base + size_t(ns) * ch);
            if (frame->format == AV_SAMPLE_FMT_FLTP)
            {
                for (int c = 0; c < ch; ++c)
                {
                    const float* src = reinterpret_cast<const float*>(frame->extended_data[c]);
                    for (int i = 0; i < ns; ++i) decoded[base + size_t(i) * ch + c] = src[i];
                }
            }
            else if (frame->format == AV_SAMPLE_FMT_FLT)
            {
                std::memcpy(decoded.data() + base, frame->data[0], size_t(ns) * ch * sizeof(float));
            }
            else if (frame->format == AV_SAMPLE_FMT_S16)
            {
                const int16_t* src = reinterpret_cast<const int16_t*>(frame->data[0]);
                for (int i = 0; i < ns * ch; ++i) decoded[base + i] = src[i] * (1.0f / 32768.0f);
            }
            av_frame_unref(frame);
        }
    };

    const uint8_t* dataPtr = wem + info.dataOff;
    for (size_t off = 0; off + info.blockAlign <= info.dataSize; off += info.blockAlign)
    {
        pkt->data = const_cast<uint8_t*>(dataPtr + off);
        pkt->size = int(info.blockAlign);
        if (avcodec_send_packet(ctx, pkt) == 0) drain();
    }
    avcodec_send_packet(ctx, nullptr);
    drain();

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);

    const uint32_t ch = info.channels;
    const size_t totalFrames = decoded.size() / ch;
    const size_t startFrame = std::min<size_t>(info.delay, totalFrames);
    const size_t endFrame = std::min<size_t>(startFrame + info.totalSamples, totalFrames);
    const size_t trimmedFrames = endFrame > startFrame ? (endFrame - startFrame) : 0;

    uint32_t outRate = (targetRate > 0) ? targetRate : info.rate;
    std::vector<int16_t> pcm;
    auto toS16 = [](float v) -> int16_t {
        float c = std::clamp(v, -1.0f, 1.0f) * 32767.0f;
        return int16_t(c >= 0.0f ? c + 0.5f : c - 0.5f);
    };

    if (outRate == info.rate || trimmedFrames <= 1)
    {
        pcm.resize(trimmedFrames * ch);
        for (size_t i = 0; i < trimmedFrames * ch; ++i)
            pcm[i] = toS16(decoded[startFrame * ch + i]);
    }
    else
    {
        const double ratio = double(info.rate) / double(outRate);
        const size_t outFrames = std::max<size_t>(1, size_t(std::llround(double(trimmedFrames) / ratio)));
        pcm.resize(outFrames * ch);
        for (size_t i = 0; i < outFrames; ++i)
        {
            double pos = double(i) * ratio;
            size_t i0 = std::min<size_t>(size_t(pos), trimmedFrames - 1);
            size_t i1 = std::min<size_t>(i0 + 1, trimmedFrames - 1);
            float t = float(pos - double(i0));
            const float* s0 = decoded.data() + (startFrame + i0) * ch;
            const float* s1 = decoded.data() + (startFrame + i1) * ch;
            for (uint32_t c = 0; c < ch; ++c)
                pcm[i * ch + c] = toS16(s0[c] + (s1[c] - s0[c]) * t);
        }
    }

    outWem = PackBigEndianPcmWem(uint16_t(ch), outRate, pcm);
    return true;
#endif
}

// ---- Wwise v88 bank & HIRC walker (ports wwise.py) ------------------------------------------

struct BankChunk
{
    char name[5]{};
    size_t offset = 0; // of chunk payload
    size_t size = 0;
};

struct HircObj
{
    uint8_t type = 0;
    uint32_t id = 0;
    std::vector<uint8_t> body;
};

bool DetectBankEndian(const uint8_t* data, size_t len, bool& outBe)
{
    if (len < 12) return false;
    for (bool be : { false, true })
    {
        if (ReadU32(data + 4, be) < 0x10000u && ReadU32(data + 8, be) < 0x1000u)
        {
            outBe = be;
            return true;
        }
    }
    return false;
}

bool ParseBankChunks(const uint8_t* data, size_t len, bool& outBe, std::vector<BankChunk>& out)
{
    out.clear();
    if (!DetectBankEndian(data, len, outBe)) return false;
    size_t p = 0;
    while (p + 8 <= len)
    {
        uint32_t sz = ReadU32(data + p + 4, outBe);
        if (p + 8 + sz > len) break;
        BankChunk c{};
        std::memcpy(c.name, data + p, 4);
        c.offset = p + 8;
        c.size = sz;
        out.push_back(c);
        p += 8 + sz;
    }
    return !out.empty();
}

bool ParseBankObjects(const std::vector<uint8_t>& data, bool& outBe, std::vector<HircObj>& out)
{
    out.clear();
    std::vector<BankChunk> chs;
    if (!ParseBankChunks(data.data(), data.size(), outBe, chs)) return false;
    for (const auto& c : chs)
    {
        if (std::strcmp(c.name, "HIRC") != 0 || c.size < 4) continue;
        uint32_t count = ReadU32(data.data() + c.offset, outBe);
        size_t q = c.offset + 4;
        for (uint32_t i = 0; i < count && q + 9 <= c.offset + c.size; ++i)
        {
            uint8_t t = data[q];
            uint32_t sz = ReadU32(data.data() + q + 1, outBe);
            uint32_t oid = ReadU32(data.data() + q + 5, outBe);
            if (sz < 4 || q + 5 + sz > c.offset + c.size) return false;
            HircObj obj;
            obj.type = t;
            obj.id = oid;
            obj.body.assign(data.begin() + q + 9, data.begin() + q + 5 + sz);
            out.push_back(std::move(obj));
            q += 5 + sz;
        }
    }
    return true;
}

struct SourceRecRef
{
    size_t at = 0;
    uint32_t plugin = 0, stream = 0, sid = 0, fid = 0;
    size_t length = 0;
};

struct Walker
{
    const uint8_t* d = nullptr;
    size_t n = 0, p = 0;
    bool be = false;
    std::vector<uint8_t> out;
    std::vector<SourceRecRef> sources;
    std::vector<uint32_t> refs;
    uint32_t parent = 0;
    int parentAt = -1;
    std::vector<std::pair<size_t, uint32_t>> bus, aux, fx;
    std::vector<uint32_t> kids;
    std::vector<uint32_t> dlcLeaves;
    bool hasDlcSwitchKey = false;

    Walker(const std::vector<uint8_t>& body, bool bigEndian) : d(body.data()), n(body.size()), be(bigEndian)
    {
        out.reserve(n);
    }

    uint64_t ReadSwap(size_t w)
    {
        if (p + w > n) throw std::runtime_error("Wwise object truncated");
        uint64_t v = 0;
        if (be)
        {
            for (size_t i = 0; i < w; ++i) v = (v << 8) | d[p + i];
        }
        else
        {
            for (size_t i = 0; i < w; ++i) v |= uint64_t(d[p + i]) << (8 * i);
        }
        for (size_t i = 0; i < w; ++i) out.push_back(d[p + w - 1 - i]);
        p += w;
        return v;
    }

    uint8_t  u8()  { return uint8_t(ReadSwap(1)); }
    uint16_t u16() { return uint16_t(ReadSwap(2)); }
    uint32_t u32() { return uint32_t(ReadSwap(4)); }
    void     f32() { ReadSwap(4); }
    void     f64() { ReadSwap(8); }
    void     raw(size_t len)
    {
        if (p + len > n) throw std::runtime_error("Wwise raw truncated");
        out.insert(out.end(), d + p, d + p + len);
        p += len;
    }
    size_t left() const { return n - p; }
};

void WalkPluginParams(Walker& w, uint32_t plugin, uint32_t size)
{
    if (size == 0) return;
    static const std::map<std::pair<uint32_t, uint32_t>, std::vector<uint8_t>> kFields = {
        { { 0x00650002u, 12u }, { 4, 4, 4 } },
        { { 0x00690003u, 56u }, { 4, 4, 4, 4, 1, 4, 4, 4, 4, 1, 4, 4, 4, 4, 1, 4, 1 } },
        { { 0x006E0003u, 22u }, { 4, 4, 4, 4, 4, 1, 1 } },
        { { 0x007D0003u, 59u }, { 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 1, 2 } },
        { { 0x00880003u, 38u }, { 4, 4, 4, 4, 1, 1, 4, 4, 4, 4, 4 } },
        { { 0x008A0003u, 68u }, { 1, 4, 4, 4, 4, 4, 4, 1, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 1, 1 } },
    };
    auto it = kFields.find({ plugin, size });
    if (it == kFields.end()) throw std::runtime_error("Unknown Wwise plugin parameter layout");
    for (uint8_t width : it->second) w.ReadSwap(width);
}

void WalkSource(Walker& w)
{
    size_t at = w.out.size();
    uint32_t plugin = w.u32();
    uint32_t stream = w.u32();
    uint32_t sid = w.u32();
    uint32_t fid = w.u32();
    if (stream != 1) { w.u32(); w.u32(); }
    w.u8();
    if ((plugin & 0xFu) == 2)
    {
        uint32_t sz = w.u32();
        WalkPluginParams(w, plugin, sz);
    }
    w.sources.push_back({ at, plugin, stream, sid, fid, w.out.size() - at });
}

void WalkRtpcs(Walker& w)
{
    uint16_t cnt = w.u16();
    for (uint16_t i = 0; i < cnt; ++i)
    {
        w.u32(); w.u32(); w.u32(); w.u8();
        uint16_t pts = w.u16();
        for (uint16_t j = 0; j < pts; ++j) { w.f32(); w.f32(); w.u32(); }
    }
}

void WalkProps(Walker& w)
{
    uint8_t n = w.u8();
    for (uint8_t i = 0; i < n; ++i) w.u8();
    for (uint8_t i = 0; i < n; ++i) w.u32();
    uint8_t rn = w.u8();
    for (uint8_t i = 0; i < rn; ++i) w.u8();
    for (uint8_t i = 0; i < rn; ++i) { w.u32(); w.u32(); }
}

void WalkNodeBase(Walker& w)
{
    w.u8();
    uint8_t fxn = w.u8();
    if (fxn)
    {
        w.u8();
        for (uint8_t i = 0; i < fxn; ++i)
        {
            w.u8();
            size_t fxAt = w.out.size();
            uint32_t fxId = w.u32();
            w.fx.emplace_back(fxAt, fxId);
            w.refs.push_back(fxId);
            w.u8(); w.u8();
        }
    }
    size_t busAt = w.out.size();
    w.bus.emplace_back(busAt, w.u32());
    w.parentAt = int(w.out.size());
    w.parent = w.u32();
    w.u8(); w.u8();
    WalkProps(w);
    if (w.u8())
    {
        uint8_t has2d = w.u8(), has3d = w.u8();
        if (has2d) w.u8();
        if (has3d)
        {
            uint32_t kind = w.u32();
            w.u32(); w.u8();
            if (kind != 0)
            {
                w.u8();
            }
            else
            {
                w.u32(); w.u8(); w.u32(); w.u8();
                uint32_t verts = w.u32();
                for (uint32_t i = 0; i < verts; ++i) { w.f32(); w.f32(); w.f32(); w.u32(); }
                uint32_t items = w.u32();
                for (uint32_t i = 0; i < items; ++i) { w.u32(); w.u32(); }
                for (uint32_t i = 0; i < items; ++i) { w.f32(); w.f32(); }
            }
        }
    }
    w.u8(); w.u8(); w.u8();
    if (w.u8())
    {
        for (int i = 0; i < 4; ++i)
        {
            size_t auxAt = w.out.size();
            w.aux.emplace_back(auxAt, w.u32());
        }
    }
    w.u8(); w.u8(); w.u8();
    w.u16();
    w.u8(); w.u8(); w.u8(); w.u8(); w.u8(); w.u8(); w.u8(); w.u8();
    uint32_t sg = w.u32();
    for (uint32_t i = 0; i < sg; ++i)
    {
        w.u32(); w.u8();
        uint16_t sc = w.u16();
        for (uint16_t j = 0; j < sc; ++j)
        {
            w.u32();
            w.refs.push_back(w.u32());
        }
    }
    WalkRtpcs(w);
}

void WalkChildren(Walker& w)
{
    uint32_t n = w.u32();
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t id = w.u32();
        w.kids.push_back(id);
        w.refs.push_back(id);
    }
}

void WalkMusicNode(Walker& w)
{
    WalkNodeBase(w);
    WalkChildren(w);
    w.f64(); w.f64(); w.f32();
    w.u8(); w.u8(); w.u8();
    uint32_t st = w.u32();
    for (uint32_t i = 0; i < st; ++i) { w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); }
}

void WalkMusicTransNode(Walker& w)
{
    WalkMusicNode(w);
    uint32_t rc = w.u32();
    for (uint32_t i = 0; i < rc; ++i)
    {
        uint32_t sc = w.u32(); for (uint32_t j = 0; j < sc; ++j) w.u32();
        uint32_t dc = w.u32(); for (uint32_t j = 0; j < dc; ++j) w.u32();
        w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u8();
        w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u16(); w.u8(); w.u8();
        if (w.u8())
        {
            w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u32(); w.u8(); w.u8();
        }
    }
}

void WalkExceptions(Walker& w)
{
    uint32_t n = w.u32();
    for (uint32_t i = 0; i < n; ++i) { w.u32(); w.u8(); }
}

Walker WalkObject(uint8_t kind, const std::vector<uint8_t>& body, bool be)
{
    Walker w(body, be);
    switch (kind)
    {
    case 1: {
        uint8_t n = w.u8();
        for (uint8_t i = 0; i < n; ++i) w.u8();
        for (uint8_t i = 0; i < n; ++i) w.u32();
        break;
    }
    case 2:
        WalkSource(w);
        WalkNodeBase(w);
        break;
    case 3: {
        uint16_t act = w.u16();
        w.refs.push_back(w.u32());
        w.u8();
        WalkProps(w);
        uint8_t grp = uint8_t(act >> 8);
        if (grp == 0x01 || grp == 0x02 || grp == 0x03)
        {
            w.u8();
            if (grp == 0x02 || grp == 0x03) w.u8();
            WalkExceptions(w);
        }
        else if (grp == 0x04) { w.u8(); w.u32(); }
        else if (grp == 0x12 || grp == 0x19) { w.u32(); w.u32(); }
        else if ((grp >= 0x06 && grp <= 0x0F) || grp == 0x20 || grp == 0x30)
        {
            w.u8();
            if (grp != 0x06 && grp != 0x07) { w.u8(); w.f32(); w.f32(); w.f32(); }
            WalkExceptions(w);
        }
        else if (grp == 0x13 || grp == 0x14) { w.u8(); w.u8(); w.f32(); w.f32(); w.f32(); WalkExceptions(w); }
        else if (grp == 0x10 || grp == 0x11 || grp == 0x1C || grp == 0x1D || grp == 0x21) {}
        else if (grp == 0x1A || grp == 0x1B) { w.u8(); w.u8(); WalkExceptions(w); }
        else if (grp == 0x1E) { w.u8(); w.f32(); w.f32(); w.f32(); w.u8(); WalkExceptions(w); }
        else throw std::runtime_error("Unknown Wwise action type");
        break;
    }
    case 4: {
        uint32_t n = w.u32();
        for (uint32_t i = 0; i < n; ++i) w.refs.push_back(w.u32());
        break;
    }
    case 5: {
        WalkNodeBase(w);
        w.u16(); w.u16(); w.u16();
        w.f32(); w.f32(); w.f32();
        w.u16();
        for (int i = 0; i < 8; ++i) w.u8();
        WalkChildren(w);
        uint16_t pl = w.u16();
        for (uint16_t i = 0; i < pl; ++i) { w.u32(); w.u32(); }
        break;
    }
    case 6: {
        WalkNodeBase(w);
        w.u32(); w.u32(); w.u32(); w.u8();
        WalkChildren(w);
        uint32_t sg = w.u32();
        for (uint32_t i = 0; i < sg; ++i)
        {
            w.u32();
            uint32_t ic = w.u32();
            for (uint32_t j = 0; j < ic; ++j) w.u32();
        }
        uint32_t sp = w.u32();
        for (uint32_t i = 0; i < sp; ++i) { w.u32(); w.u8(); w.u8(); w.u32(); w.u32(); w.u32(); }
        break;
    }
    case 7:
        WalkNodeBase(w);
        WalkChildren(w);
        break;
    case 9: {
        WalkNodeBase(w);
        WalkChildren(w);
        uint32_t lc = w.u32();
        for (uint32_t i = 0; i < lc; ++i)
        {
            w.u32();
            WalkRtpcs(w);
            w.u32(); w.f32();
            uint32_t cc = w.u32();
            for (uint32_t j = 0; j < cc; ++j)
            {
                w.u32();
                uint32_t pts = w.u32();
                for (uint32_t k = 0; k < pts; ++k) { w.f32(); w.f32(); w.u32(); }
            }
        }
        break;
    }
    case 10: {
        WalkMusicNode(w);
        w.f64();
        uint32_t mc = w.u32();
        for (uint32_t i = 0; i < mc; ++i)
        {
            w.u32(); w.f64();
            uint32_t sl = w.u32();
            w.raw(sl);
        }
        break;
    }
    case 11: {
        uint32_t sc = w.u32();
        for (uint32_t i = 0; i < sc; ++i) WalkSource(w);
        uint32_t pl = w.u32();
        for (uint32_t i = 0; i < pl; ++i) { w.u32(); w.u32(); w.f64(); w.f64(); w.f64(); w.f64(); }
        if (pl) w.u32();
        uint32_t ac = w.u32();
        for (uint32_t i = 0; i < ac; ++i)
        {
            w.u32(); w.u32();
            uint32_t pts = w.u32();
            for (uint32_t j = 0; j < pts; ++j) { w.f32(); w.f32(); w.u32(); }
        }
        WalkNodeBase(w);
        w.u32(); w.u32();
        break;
    }
    case 12: {
        WalkMusicTransNode(w);
        w.u8();
        uint32_t depth = w.u32();
        for (uint32_t i = 0; i < depth; ++i) w.u32();
        for (uint32_t i = 0; i < depth; ++i) w.u8();
        uint32_t sz = w.u32();
        w.u8();
        size_t end = w.p + sz;
        constexpr uint32_t kSwitchHashFairy = 0x93367FACu; // FNV-1("fairy")
        constexpr uint32_t kSwitchHashJimmy = 0xA91822D9u; // FNV-1("jimmy")
        std::unordered_map<uint32_t, std::pair<uint32_t, bool>> levels;
        levels[0] = { 0u, false };
        for (uint32_t idx = 0; idx < sz / 12; ++idx)
        {
            auto [lvl, inDlc] = levels.at(idx);
            uint32_t key = w.u32();
            bool isDlcKey = (key == kSwitchHashFairy || key == kSwitchHashJimmy);
            bool nowDlc = inDlc || isDlcKey;
            if (isDlcKey) w.hasDlcSwitchKey = true;
            uint16_t first = 0, count = 0;
            if (lvl == depth)
            {
                uint32_t leaf = w.u32();
                w.refs.push_back(leaf);
                if (nowDlc) w.dlcLeaves.push_back(leaf);
            }
            else
            {
                first = w.u16();
                count = w.u16();
            }
            w.u16(); w.u16();
            for (uint32_t c = first; c < uint32_t(first) + count; ++c)
                levels[c] = { lvl + 1, nowDlc };
        }
        if (w.p != end) throw std::runtime_error("Wwise music switch tree size mismatch");
        break;
    }
    case 13: {
        WalkMusicTransNode(w);
        uint32_t pc = w.u32();
        for (uint32_t i = 0; i < pc; ++i)
        {
            w.u32(); w.u32(); w.u32(); w.u32();
            w.u16(); w.u32(); w.u16(); w.u8(); w.u8();
        }
        break;
    }
    case 14:
        w.raw(w.left());
        break;
    case 18:
    case 19: {
        uint32_t plugin = w.u32();
        uint32_t sz = w.u32();
        WalkPluginParams(w, plugin, sz);
        uint8_t mc = w.u8();
        for (uint8_t i = 0; i < mc; ++i) { w.u8(); w.u32(); }
        WalkRtpcs(w);
        break;
    }
    default:
        throw std::runtime_error("Unsupported Wwise HIRC object type");
    }
    if (w.left() != 0) throw std::runtime_error("Wwise object had trailing bytes");
    return w;
}

// ---- Wwise bank merger (ports wwise_merge.py) -----------------------------------------------

std::vector<uint8_t> MakeSourceRecordBE(uint32_t plugin, uint32_t stream, uint32_t sid, uint32_t fid,
                                        uint32_t offset = 0, uint32_t size = 0, uint8_t bits = 0)
{
    std::vector<uint8_t> out;
    PushU32BE(out, plugin);
    PushU32BE(out, stream);
    PushU32BE(out, sid);
    PushU32BE(out, fid);
    if (stream != 1)
    {
        PushU32BE(out, offset);
        PushU32BE(out, size);
    }
    out.push_back(bits);
    return out;
}

void ComputeBusFallbacks(const std::vector<uint8_t>& xInit, const std::vector<uint8_t>& pInit,
                         std::unordered_map<uint32_t, uint32_t>& outBusses,
                         std::unordered_set<uint32_t>& outInitIds)
{
    bool xBe = true, pBe = false;
    std::vector<HircObj> xo, po;
    ParseBankObjects(xInit, xBe, xo);
    ParseBankObjects(pInit, pBe, po);
    std::unordered_set<uint32_t> have;
    for (const auto& o : xo)
    {
        outInitIds.insert(o.id);
        if (o.type == 8 || o.type == 20) have.insert(o.id);
    }
    std::unordered_map<uint32_t, uint32_t> parent;
    for (const auto& o : po)
        if ((o.type == 8 || o.type == 20) && o.body.size() >= 4)
            parent[o.id] = ReadU32(o.body.data(), pBe);

    for (const auto& [oid, par] : parent)
    {
        if (have.count(oid)) continue;
        uint32_t a = par;
        int guard = 0;
        while (a && !have.count(a) && ++guard < 64)
        {
            auto it = parent.find(a);
            a = (it == parent.end()) ? 0 : it->second;
        }
        outBusses[oid] = a;
    }
}

using ObjKey = uint64_t;
inline ObjKey MakeObjKey(uint8_t t, uint32_t id) { return (uint64_t(t) << 32) | id; }
inline uint8_t KeyType(ObjKey k) { return uint8_t(k >> 32); }
inline uint32_t KeyId(ObjKey k) { return uint32_t(k & 0xFFFFFFFFu); }

inline bool IsMusic(uint8_t t) { return t >= 10 && t <= 13; }
inline bool IsContainer(uint8_t t) { return t == 5 || t == 6 || t == 7 || t == 9; }
inline bool IsOther(uint8_t t) { return t == 1 || t == 14 || t == 18 || t == 19; }

std::vector<uint8_t> MergeGlobalDataBank(
    const std::vector<uint8_t>& xdata,
    const std::vector<uint8_t>& pdata,
    const std::function<std::vector<uint8_t>(uint32_t sid, uint32_t stream, uint8_t bits, uint8_t kind)>& mediaCb,
    const std::unordered_map<uint32_t, uint32_t>& relocate,
    const std::unordered_map<uint32_t, uint32_t>& busses,
    const std::unordered_set<uint32_t>& initIds,
    bool mergeSounds,
    const std::function<bool(uint32_t sid)>& musicFilter,
    uint32_t lookAhead)
{
    bool xBe = true, pBe = false;
    std::vector<HircObj> xo, po;
    if (!ParseBankObjects(xdata, xBe, xo) || !ParseBankObjects(pdata, pBe, po) || !xBe || pBe)
        throw std::runtime_error("Invalid GLOBAL_DATA.BNK headers");

    if (!relocate.empty())
    {
        for (auto& o : xo)
        {
            if (o.type != 2 && o.type != 11) continue;
            Walker w = WalkObject(o.type, o.body, true);
            for (const auto& s : w.sources)
            {
                if ((s.plugin & 0xFu) == 1 && s.stream == 0)
                {
                    if (auto it = relocate.find(s.fid); it != relocate.end())
                    {
                        uint32_t curOff = U32BE(o.body.data() + s.at + 16);
                        WriteU32BE(o.body.data() + s.at + 16, curOff + it->second);
                    }
                }
            }
        }
    }

    std::unordered_map<ObjKey, const HircObj*> xByKey, pByKey;
    std::unordered_map<uint32_t, std::vector<uint8_t>> xSources;
    std::unordered_set<uint32_t> effects;

    for (const auto& o : xo)
    {
        xByKey[MakeObjKey(o.type, o.id)] = &o;
        if (o.type == 18 || o.type == 19) effects.insert(o.id);
        if (o.type == 2 || o.type == 11)
        {
            Walker w = WalkObject(o.type, o.body, true);
            for (const auto& s : w.sources)
                xSources.emplace(s.sid, std::vector<uint8_t>(o.body.begin() + s.at, o.body.begin() + s.at + s.length));
        }
    }
    for (const auto& o : po)
    {
        pByKey[MakeObjKey(o.type, o.id)] = &o;
        if (o.type == 18 || o.type == 19) effects.insert(o.id);
    }

    auto convertObj = [&](uint8_t t, const Walker& w) -> std::vector<uint8_t> {
        std::vector<uint8_t> out = w.out;
        for (const auto& [at, bid] : w.bus)
            if (auto it = busses.find(bid); it != busses.end()) WriteU32BE(out.data() + at, it->second);
        for (const auto& [at, bid] : w.aux)
            if (busses.count(bid)) WriteU32BE(out.data() + at, 0);
        for (const auto& [at, fid] : w.fx)
            if (fid && !effects.count(fid) && !initIds.count(fid)) WriteU32BE(out.data() + at, 0);

        for (auto it = w.sources.rbegin(); it != w.sources.rend(); ++it)
        {
            const auto& s = *it;
            if ((s.plugin & 0xFu) == 2 || s.plugin == 0) continue;
            uint8_t bits = out[s.at + s.length - 1];
            std::vector<uint8_t> rec;
            if (auto sit = xSources.find(s.sid); sit != xSources.end()) rec = sit->second;
            if (rec.empty() && mediaCb) rec = mediaCb(s.sid, s.stream, bits, t);
            if (rec.empty()) rec = MakeSourceRecordBE(kCodecXma, 0, s.sid, s.fid, 0, 0, bits);
            out.erase(out.begin() + s.at, out.begin() + s.at + s.length);
            out.insert(out.begin() + s.at, rec.begin(), rec.end());
            if (t == 11 && lookAhead && rec.size() >= 8 && U32BE(rec.data() + 4) == 1 && out.size() >= 4)
            {
                if (U32BE(out.data() + out.size() - 4) < lookAhead)
                    WriteU32BE(out.data() + out.size() - 4, lookAhead);
            }
        }
        return out;
    };

    struct Chosen { std::vector<uint8_t> body; std::vector<uint32_t> refs; };
    std::unordered_map<ObjKey, Chosen> chosen;
    std::vector<ObjKey> order;

    if (mergeSounds)
    {
        for (const auto& o : po)
        {
            if (IsMusic(o.type)) continue;
            ObjKey k = MakeObjKey(o.type, o.id);
            Walker pw = WalkObject(o.type, o.body, false);
            auto xit = xByKey.find(k);
            if (xit != xByKey.end())
            {
                Walker xw = WalkObject(o.type, xit->second->body, true);
                if (o.type == 2)
                {
                    std::vector<uint8_t> b = xit->second->body;
                    if (xw.parent != pw.parent) WriteU32BE(b.data() + xw.parentAt, pw.parent);
                    chosen[k] = { std::move(b), std::move(xw.refs) };
                    order.push_back(k);
                    continue;
                }
                if ((IsContainer(o.type) || IsOther(o.type)) &&
                    xit->second->body.size() == o.body.size() && xw.kids == pw.kids && xw.parent == pw.parent)
                {
                    chosen[k] = { xit->second->body, std::move(xw.refs) };
                    order.push_back(k);
                    continue;
                }
            }
            chosen[k] = { convertObj(o.type, pw), std::move(pw.refs) };
            order.push_back(k);
        }
    }

    for (const auto& o : xo)
    {
        if (IsMusic(o.type) && musicFilter) continue;
        ObjKey k = MakeObjKey(o.type, o.id);
        if (IsMusic(o.type) || !mergeSounds || (IsOther(o.type) && !pByKey.count(k)))
        {
            Walker xw = WalkObject(o.type, o.body, true);
            chosen[k] = { o.body, std::move(xw.refs) };
            order.push_back(k);
        }
    }

    if (musicFilter)
    {
        struct MusInfo { uint8_t type; const std::vector<uint8_t>* body; Walker w; };
        std::unordered_map<uint32_t, MusInfo> pm, xm;
        for (const auto& o : po)
            if (IsMusic(o.type)) pm.emplace(o.id, MusInfo{ o.type, &o.body, WalkObject(o.type, o.body, false) });
        for (const auto& o : xo)
            if (IsMusic(o.type)) xm.emplace(o.id, MusInfo{ o.type, &o.body, WalkObject(o.type, o.body, true) });

        // Include PS4 music branches belonging to Windy ("Fairy") or Jimmy even when their
        // ATRAC9 media lives in GLOBAL.BNK (e.g. Music_Trials 0x32ff8572, Ambient 0x359e4b91,
        // and Area Select 0x37512189), while leaving base-game masters on native Xbox 360 XMA.
        std::unordered_set<uint32_t> dlcBranchObjs;
        std::unordered_set<uint32_t> above;
        for (const auto& [oid, mi] : pm)
        {
            if (mi.type != 12 || !mi.w.hasDlcSwitchKey) continue;
            auto xit = xm.find(oid);
            if (xit == xm.end() ||
                xit->second.w.kids != mi.w.kids ||
                xit->second.body->size() != mi.body->size())
            {
                uint32_t a = oid;
                while (pm.count(a) && above.insert(a).second) a = pm.at(a).w.parent;
            }
            std::vector<uint32_t> stack = mi.w.dlcLeaves;
            while (!stack.empty())
            {
                uint32_t cur = stack.back();
                stack.pop_back();
                if (!dlcBranchObjs.insert(cur).second) continue;
                if (auto pit = pm.find(cur); pit != pm.end())
                    for (uint32_t k : pit->second.w.kids) stack.push_back(k);
            }
        }
        for (const auto& [oid, mi] : pm)
        {
            if (mi.type == 11 && !xm.count(oid))
            {
                bool hasWanted = (dlcBranchObjs.count(oid) != 0);
                if (!hasWanted)
                {
                    for (const auto& s : mi.w.sources)
                        if (s.plugin && (s.plugin & 0xFu) != 2 && musicFilter(s.sid)) { hasWanted = true; break; }
                }
                if (hasWanted)
                {
                    uint32_t a = mi.w.parent;
                    while (pm.count(a) && above.insert(a).second) a = pm.at(a).w.parent;
                }
            }
        }

        std::vector<std::pair<uint32_t, uint32_t>> todo; // (oid, parentOr0)
        for (const auto& [oid, mi] : pm) if (!pm.count(mi.w.parent)) todo.emplace_back(oid, 0u);
        for (const auto& [oid, mi] : xm) if (!xm.count(mi.w.parent) && !pm.count(oid)) todo.emplace_back(oid, 0u);
        std::reverse(todo.begin(), todo.end());

        std::unordered_set<uint32_t> taken;
        while (!todo.empty())
        {
            auto [oid, par] = todo.back();
            todo.pop_back();
            if (!taken.insert(oid).second) continue;

            auto xit = xm.find(oid), pit = pm.find(oid);
            if (xit != xm.end() && (pit == pm.end() || !above.count(oid) ||
                                    (xit->second.w.kids == pit->second.w.kids &&
                                     xit->second.body->size() == pit->second.body->size())))
            {
                auto& mi = xit->second;
                std::vector<uint8_t> b = *mi.body;
                if (par && mi.w.parent != par) WriteU32BE(b.data() + mi.w.parentAt, par);
                ObjKey k = MakeObjKey(mi.type, oid);
                chosen[k] = { std::move(b), mi.w.refs };
                order.push_back(k);
                for (auto kit = mi.w.kids.rbegin(); kit != mi.w.kids.rend(); ++kit) todo.emplace_back(*kit, oid);
            }
            else if (pit != pm.end())
            {
                auto& mi = pit->second;
                ObjKey k = MakeObjKey(mi.type, oid);
                chosen[k] = { convertObj(mi.type, mi.w), mi.w.refs };
                for (uint32_t ref : mi.w.refs)
                {
                    for (uint8_t kind : { uint8_t(1), uint8_t(14), uint8_t(18), uint8_t(19) })
                    {
                        ObjKey rk = MakeObjKey(kind, ref);
                        if (pByKey.count(rk) && !chosen.count(rk))
                        {
                            Walker w2 = WalkObject(kind, pByKey[rk]->body, false);
                            chosen[rk] = { convertObj(kind, w2), std::move(w2.refs) };
                            order.push_back(rk);
                        }
                    }
                }
                order.push_back(k);
                for (auto kit = mi.w.kids.rbegin(); kit != mi.w.kids.rend(); ++kit) todo.emplace_back(*kit, oid);
            }
        }
    }

    // Topological sort: held objects come before their holder.
    std::unordered_map<uint32_t, std::vector<ObjKey>> byId;
    for (ObjKey k : order) byId[KeyId(k)].push_back(k);

    std::unordered_set<ObjKey> emitted;
    std::vector<ObjKey> finalOrder;
    finalOrder.reserve(order.size());

    struct Frame { ObjKey key; size_t idx; };
    for (ObjKey root : order)
    {
        if (!emitted.insert(root).second) continue;
        std::vector<Frame> stack;
        stack.push_back({ root, 0 });
        while (!stack.empty())
        {
            auto& top = stack.back();
            const auto& refs = chosen[top.key].refs;
            bool pushed = false;
            if (KeyType(top.key) != 3)
            {
                while (top.idx < refs.size())
                {
                    uint32_t refId = refs[top.idx++];
                    auto bit = byId.find(refId);
                    if (bit == byId.end()) continue;
                    for (ObjKey cand : bit->second)
                    {
                        if (emitted.insert(cand).second)
                        {
                            stack.push_back({ cand, 0 });
                            pushed = true;
                            break;
                        }
                    }
                    if (pushed) break;
                }
            }
            if (!pushed)
            {
                finalOrder.push_back(top.key);
                stack.pop_back();
            }
        }
    }

    std::vector<uint8_t> hirc;
    PushU32BE(hirc, uint32_t(finalOrder.size()));
    for (ObjKey k : finalOrder)
    {
        const auto& body = chosen[k].body;
        hirc.push_back(KeyType(k));
        PushU32BE(hirc, uint32_t(body.size() + 4));
        PushU32BE(hirc, KeyId(k));
        hirc.insert(hirc.end(), body.begin(), body.end());
    }

    std::vector<BankChunk> xChs;
    ParseBankChunks(xdata.data(), xdata.size(), xBe, xChs);
    std::vector<uint8_t> out;
    out.reserve(xdata.size() + hirc.size());
    for (const auto& c : xChs)
    {
        if (std::strcmp(c.name, "HIRC") == 0)
        {
            out.insert(out.end(), { 'H', 'I', 'R', 'C' });
            PushU32BE(out, uint32_t(hirc.size()));
            out.insert(out.end(), hirc.begin(), hirc.end());
        }
        else
        {
            out.insert(out.end(), xdata.begin() + c.offset - 8, xdata.begin() + c.offset + c.size);
        }
    }
    return out;
}

// Append PCM .wem items to a big-endian media bank (ports sound.py:with_media).
void AppendMediaToBank(const std::vector<uint8_t>& base,
                       const std::vector<std::pair<uint32_t, std::vector<uint8_t>>>& items,
                       std::vector<uint8_t>& outBank,
                       std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>>& outPlaced,
                       uint32_t& outShift)
{
    bool be = true;
    std::vector<BankChunk> chs;
    ParseBankChunks(base.data(), base.size(), be, chs);
    const uint8_t* bkhd = nullptr; size_t bkhdSz = 0;
    const uint8_t* didx = nullptr; size_t didxSz = 0;
    const uint8_t* dataPtr = nullptr; size_t dataSz = 0;
    size_t oldDataStart = 0;
    bool hasOldData = false;
    for (const auto& c : chs)
    {
        if (std::strcmp(c.name, "BKHD") == 0) { bkhd = base.data() + c.offset; bkhdSz = c.size; }
        else if (std::strcmp(c.name, "DIDX") == 0) { didx = base.data() + c.offset; didxSz = c.size; }
        else if (std::strcmp(c.name, "DATA") == 0) { dataPtr = base.data() + c.offset; dataSz = c.size; oldDataStart = c.offset; hasOldData = true; }
    }

    if (!bkhd || bkhdSz < 16)
        throw std::runtime_error("Base Wwise bank missing BKHD chunk");

    struct DidxEntry { uint32_t sid, off, sz; };
    std::vector<DidxEntry> index;
    if (didx)
        for (size_t i = 0; i + 12 <= didxSz; i += 12)
            index.push_back({ U32BE(didx + i), U32BE(didx + i + 4), U32BE(didx + i + 8) });

    std::vector<uint8_t> data;
    if (dataPtr && dataSz) data.assign(dataPtr, dataPtr + dataSz);
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> relPlaced;
    for (const auto& [sid, wem] : items)
    {
        size_t pad = (kBankAlign - (data.size() % kBankAlign)) % kBankAlign;
        data.resize(data.size() + pad, 0);
        uint32_t off = uint32_t(data.size());
        relPlaced[sid] = { off, uint32_t(wem.size()) };
        index.push_back({ sid, off, uint32_t(wem.size()) });
        data.insert(data.end(), wem.begin(), wem.end());
    }

    std::vector<uint8_t> newDidx;
    newDidx.reserve(index.size() * 12);
    for (const auto& e : index) { PushU32BE(newDidx, e.sid); PushU32BE(newDidx, e.off); PushU32BE(newDidx, e.sz); }

    std::vector<uint8_t> hdr(bkhd, bkhd + std::min<size_t>(20, bkhdSz));
    size_t start = 8 + hdr.size() + 8 + newDidx.size() + 8;
    size_t want = (2048 - (start % 2048)) % 2048;
    if (hasOldData) while (start + want < oldDataStart) want += 2048;
    hdr.resize(hdr.size() + want, 0);
    start += want;

    outBank.clear();
    outBank.reserve(start + data.size());
    outBank.insert(outBank.end(), { 'B', 'K', 'H', 'D' });
    PushU32BE(outBank, uint32_t(hdr.size()));
    outBank.insert(outBank.end(), hdr.begin(), hdr.end());
    outBank.insert(outBank.end(), { 'D', 'I', 'D', 'X' });
    PushU32BE(outBank, uint32_t(newDidx.size()));
    outBank.insert(outBank.end(), newDidx.begin(), newDidx.end());
    outBank.insert(outBank.end(), { 'D', 'A', 'T', 'A' });
    PushU32BE(outBank, uint32_t(data.size()));
    outBank.insert(outBank.end(), data.begin(), data.end());

    outPlaced.clear();
    for (const auto& [sid, pr] : relPlaced) outPlaced[sid] = { uint32_t(start) + pr.first, pr.second };
    outShift = hasOldData ? uint32_t(start - oldDataStart) : 0u;
}

// Index all PS4 ATRAC9 media across all RSB packets (embedded in .bnk + streamed .wem).
struct Ps4MediaRow
{
    uint32_t sid = 0;
    bool isStream = false;
    std::string group;
    std::string bankBase; // uppercase basename e.g. "FAERIE.BNK" or "12345.WEM"
    size_t partOff = 0;
    size_t size = 0;
};

void IndexPs4Media(const RsbArchive& ps4, std::vector<Ps4MediaRow>& out)
{
    out.clear();
    for (const auto& g : ps4.rsgs)
    {
        if (g.part0_size == 0) continue;
        std::vector<PacketFileEntry> pfs;
        if (!ps4.ReadPacketFiles(g, pfs)) continue;
        bool hasAudio = false;
        for (const auto& e : pfs)
        {
            if (e.type != 0) continue;
            std::string u = UpperAscii(e.path);
            if ((u.size() > 4 && u.compare(u.size() - 4, 4, ".BNK") == 0) ||
                (u.size() > 4 && u.compare(u.size() - 4, 4, ".WEM") == 0))
            { hasAudio = true; break; }
        }
        if (!hasAudio) continue;

        std::vector<uint8_t> part0;
        if (!ps4.ReadPart(g, 0, part0)) continue;
        for (const auto& e : pfs)
        {
            if (e.type != 0 || e.offset + e.size > part0.size()) continue;
            std::string u = UpperAscii(e.path);
            size_t sl = u.find_last_of("\\/");
            std::string base = (sl == std::string::npos) ? u : u.substr(sl + 1);
            if (base.size() > 4 && base.compare(base.size() - 4, 4, ".WEM") == 0)
            {
                WemAt9Info wi{};
                if (ParseWemAt9(part0.data() + e.offset, e.size, wi))
                {
                    uint32_t sid = uint32_t(std::strtoul(base.c_str(), nullptr, 10));
                    out.push_back({ sid, true, g.name, base, e.offset, e.size });
                }
            }
            else if (base.size() > 4 && base.compare(base.size() - 4, 4, ".BNK") == 0)
            {
                bool be = false;
                std::vector<BankChunk> chs;
                if (!ParseBankChunks(part0.data() + e.offset, e.size, be, chs) || be) continue;
                size_t didxOff = 0, didxSz = 0, dataOff = 0;
                for (const auto& c : chs)
                {
                    if (std::strcmp(c.name, "DIDX") == 0) { didxOff = c.offset; didxSz = c.size; }
                    else if (std::strcmp(c.name, "DATA") == 0) { dataOff = c.offset; }
                }
                if (didxSz == 0 || dataOff == 0) continue;
                for (size_t i = 0; i + 12 <= didxSz; i += 12)
                {
                    uint32_t sid = U32LE(part0.data() + e.offset + didxOff + i);
                    uint32_t moff = U32LE(part0.data() + e.offset + didxOff + i + 4);
                    uint32_t msz = U32LE(part0.data() + e.offset + didxOff + i + 8);
                    size_t absOff = e.offset + dataOff + moff;
                    WemAt9Info wi{};
                    if (absOff + msz <= part0.size() && ParseWemAt9(part0.data() + absOff, msz, wi))
                        out.push_back({ sid, false, g.name, base, absOff, msz });
                }
            }
        }
    }
}

struct BankTarget
{
    const char* group;
    bool isNew;
    const char* resId;
    const char* fileName;
    uint32_t bankId;
};

const std::unordered_map<std::string, BankTarget> kBankTargets = {
    { "FAERIE.BNK",    { "WendySounds",      false, nullptr,              nullptr,         0 } },
    { "FIREFIELD.BNK", { "FAIRYAREA_COMMON", true,  "SOUNDBANK_FAIRYAREA","FairyArea.bnk", 1647262551u } },
    { "GLOBAL.BNK",    { "GlobalSoundBank",  false, nullptr,              nullptr,         0 } },
    { "BERG.BNK",      { "BergSounds",       false, nullptr,              nullptr,         0 } },
    { "BJORN.BNK",     { "BjornSounds",      false, nullptr,              nullptr,         0 } },
    { "GNOME.BNK",     { "GnormanSounds",    false, nullptr,              nullptr,         0 } },
    { "LORT.BNK",      { "JeffSounds",       false, nullptr,              nullptr,         0 } },
    { "ULNA.BNK",      { "LunaSounds",       false, nullptr,              nullptr,         0 } },
    { "JIMMY.BNK",     { "JimmySounds",      true,  "SOUNDBANK_JIMMY",    "Jimmy.bnk",     2836931289u } },
    { "DESERT.BNK",    { "DESERT_COMMON",    true,  "SOUNDBANK_DESERT",   "Desert.bnk",    1850388778u } },
};

} // namespace

bool AddPs4SoundAndMusic(const RsbArchive& x360,
                         const RsbArchive& ps4,
                         RsbWriter& writer,
                         RtonValue& manifest,
                         std::unordered_map<std::string, uint32_t>& slots,
                         uint32_t& nextSlot,
                         std::unordered_set<std::string>& haveGroups,
                         const AudioBuildCallbacks& cb,
                         AudioBuildStats* outStats,
                         std::string& error)
{
#ifndef PEGGLE2_HAVE_FFMPEG
    error = "FFmpeg libavcodec is not enabled in this build.";
    return false;
#else
    try
    {
        if (cb.onStatus) cb.onStatus("Indexing PS4 ATRAC9 audio banks...");
        std::vector<uint8_t> xgd, pgd, xInit, pInit;
        if (!x360.ReadFile("GlobalDataSoundBank", "SOUNDBANKS\\GLOBAL_DATA.BNK", xgd) ||
            !ps4.ReadFile("LoadingThread_Common", "SOUNDBANKS\\GLOBAL_DATA.BNK", pgd) ||
            !x360.ReadFile("Init_Common", "SOUNDBANKS\\INIT.BNK", xInit) ||
            !ps4.ReadFile("Init_Common", "SOUNDBANKS\\INIT.BNK", pInit))
        {
            error = "Could not read Wwise INIT.BNK / GLOBAL_DATA.BNK.";
            return false;
        }

        std::unordered_map<uint32_t, uint32_t> busses;
        std::unordered_set<uint32_t> initIds;
        ComputeBusFallbacks(xInit, pInit, busses, initIds);

        std::vector<Ps4MediaRow> allRows;
        IndexPs4Media(ps4, allRows);

        // ---- 1. Sound effects, voices, ambience (24 kHz PCM) ----
        std::unordered_map<uint32_t, std::pair<uint32_t, uint8_t>> sfxWanted;
        MergeGlobalDataBank(
            xgd, pgd,
            [&](uint32_t sid, uint32_t stream, uint8_t bits, uint8_t kind) -> std::vector<uint8_t> {
                if (kind == 2) sfxWanted.emplace(sid, std::make_pair(stream, bits));
                return {};
            },
            {}, busses, initIds, true, nullptr, 0);

        std::unordered_map<uint32_t, const Ps4MediaRow*> sfxWhere;
        for (const auto& r : allRows)
        {
            auto it = sfxWanted.find(r.sid);
            if (it == sfxWanted.end()) continue;
            bool wantStream = it->second.first != 0;
            if (!sfxWhere.count(r.sid) || (r.isStream == wantStream)) sfxWhere[r.sid] = &r;
        }

        // Decode SFX media in parallel grouped by PS4 RSB packet
        if (cb.onStatus) cb.onStatus("Decoding PS4 voices & SFX (ATRAC9 -> PCM)...");
        std::unordered_map<std::string, std::vector<const Ps4MediaRow*>> byGroup;
        for (const auto& [sid, row] : sfxWhere) byGroup[row->group].push_back(row);

        std::unordered_map<uint32_t, std::vector<uint8_t>> sfxWems;
        std::mutex wemLock;
        for (const auto& kv : byGroup)
        {
            const auto& grp = kv.first;
            const auto& rows = kv.second;
            if (cb.cancel && cb.cancel->load(std::memory_order_relaxed)) { error = "Cancelled."; return false; }
            const RsgRecord* g = ps4.FindGroup(grp);
            std::vector<uint8_t> part0;
            if (!g || !ps4.ReadPart(*g, 0, part0)) continue;

            std::atomic<size_t> next{ 0 };
            unsigned hc = std::thread::hardware_concurrency();
            unsigned maxPolite = hc >= 4 ? std::min(hc - 2u, std::max(1u, (hc * 3u) / 4u))
                                         : std::max(1u, hc > 1u ? hc - 1u : 1u);
            unsigned nThreads = std::max(1u, std::min<unsigned>(maxPolite, uint32_t(rows.size())));
            std::vector<std::thread> threads;
            for (unsigned t = 0; t < nThreads; ++t)
            {
                threads.emplace_back([&]() {
                    peggle2::plat::SetCurrentThreadBelowNormal();
                    while (true)
                    {
                        if (cb.cancel && cb.cancel->load(std::memory_order_relaxed)) return;
                        size_t i = next.fetch_add(1, std::memory_order_relaxed);
                        if (i >= rows.size()) break;
                        const Ps4MediaRow* r = rows[i];
                        std::vector<uint8_t> pcmWem;
                        if (DecodeAt9ToPcmWem(part0.data() + r->partOff, r->size, kSfxRate, pcmWem))
                        {
                            std::lock_guard<std::mutex> lk(wemLock);
                            sfxWems[r->sid] = std::move(pcmWem);
                        }
                    }
                });
            }
            for (auto& th : threads) th.join();
        }

        // Partition into embedded bank items vs StreamingWaves
        std::map<std::string, std::vector<std::pair<uint32_t, std::vector<uint8_t>>>> perBank;
        std::unordered_map<std::string, std::vector<uint8_t>> streamFiles;
        std::unordered_map<uint32_t, std::vector<uint8_t>> sfxRecords;

        for (const auto& [sid, row] : sfxWhere)
        {
            auto wit = sfxWems.find(sid);
            if (wit == sfxWems.end()) continue;
            auto [streamFlag, bits] = sfxWanted[sid];
            if (streamFlag != 0 || wit->second.size() > kStreamOver || !kBankTargets.count(row->bankBase))
            {
                streamFiles["streamingwaves\\" + std::to_string(sid) + ".wem"] = wit->second;
                sfxRecords[sid] = MakeSourceRecordBE(kCodecPcm, 1, sid, sid, 0, 0, bits);
            }
            else
            {
                perBank[row->bankBase].emplace_back(sid, wit->second);
            }
        }

        // Build/update media banks
        std::vector<uint8_t> faerieTemplate;
        x360.ReadFile("WendySounds", "SOUNDBANKS\\FAERIE.BNK", faerieTemplate);
        const RtonValue* wendyGrpPtr = nullptr;
        if (const RtonValue* gs = manifest.Get("groups"))
            for (const auto& g : gs->arrItems)
                if (g.Get("id") && g.Get("id")->AsStr() == "WendySounds") { wendyGrpPtr = &g; break; }
        RtonValue wendyTpl = wendyGrpPtr ? *wendyGrpPtr : RtonValue::MakeObj();

        std::unordered_map<uint32_t, uint32_t> relocate;
        for (auto& [bankName, items] : perBank)
        {
            std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            const BankTarget& bt = kBankTargets.at(bankName);
            std::string path = std::string("SOUNDBANKS\\") + (bt.isNew ? UpperAscii(bt.fileName) : bankName);
            std::vector<uint8_t> baseBank;
            if (!bt.isNew)
            {
                x360.ReadFile(bt.group, path, baseBank);
            }
            else
            {
                baseBank = faerieTemplate;
                if (baseBank.size() >= 16) WriteU32BE(baseBank.data() + 12, bt.bankId);
            }
            uint32_t bankId = baseBank.size() >= 16 ? U32BE(baseBank.data() + 12) : bt.bankId;
            std::vector<uint8_t> newBank;
            std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> placed;
            uint32_t shift = 0;
            AppendMediaToBank(baseBank, items, newBank, placed, shift);
            if (shift) relocate[bankId] = shift;
            for (const auto& [sid, pr] : placed)
                sfxRecords[sid] = MakeSourceRecordBE(kCodecPcm, 0, sid, bankId, pr.first, pr.second, sfxWanted[sid].second);

            if (!bt.isNew)
            {
                if (!writer.ReplaceFiles(bt.group, { { path, std::move(newBank) } }, error)) return false;
            }
            else
            {
                uint32_t pktIdx = writer.AddPacket(bt.group, { { path, std::move(newBank) } }, {});
                writer.AddComposite(std::string(bt.group) + "_CompositeShell", { { pktIdx, 0, "" } });
                RtonValue g = wendyTpl;
                g.Set("id", RtonStr(bt.group));
                if (RtonValue* rs = g.GetMut("resources"); rs && !rs->arrItems.empty())
                {
                    rs->arrItems[0].Set("id", RtonStr(bt.resId));
                    RtonValue pArr = RtonValue::MakeArr();
                    pArr.arrItems.push_back(RtonStr("soundbanks"));
                    pArr.arrItems.push_back(RtonStr(bt.fileName));
                    rs->arrItems[0].Set("path", std::move(pArr));
                    slots[bt.resId] = nextSlot;
                    rs->arrItems[0].Set("slot", RtonNum(nextSlot));
                    ++nextSlot;
                }
                manifest.GetMut("groups")->arrItems.push_back(std::move(g));
                haveGroups.insert(bt.group);
            }
        }

        std::vector<uint8_t> soundMerged = MergeGlobalDataBank(
            xgd, pgd,
            [&](uint32_t sid, uint32_t, uint8_t, uint8_t) -> std::vector<uint8_t> {
                auto it = sfxRecords.find(sid);
                return it == sfxRecords.end() ? std::vector<uint8_t>{} : it->second;
            },
            relocate, busses, initIds, true, nullptr, 0);

        // ---- 2. Windy & Jimmy music (32 kHz streamed PCM) ----
        if (cb.onStatus) cb.onStatus("Decoding Windy & Jimmy music (ATRAC9 -> PCM)...");
        std::unordered_map<uint32_t, const Ps4MediaRow*> musRowBySid;
        std::unordered_map<uint32_t, std::unordered_set<std::string>> places;
        for (const auto& r : allRows)
        {
            musRowBySid.emplace(r.sid, &r);
            places[r.sid].insert(r.bankBase);
        }
        std::unordered_set<uint32_t> ownMusicSids;
        for (const auto& [sid, pl] : places)
        {
            bool onlyTarget = !pl.empty();
            for (const auto& bn : pl)
                if (bn != "FAERIE.BNK" && bn != "JIMMY.BNK") { onlyTarget = false; break; }
            if (onlyTarget) ownMusicSids.insert(sid);
        }

        std::unordered_map<uint32_t, uint8_t> musWanted;
        MergeGlobalDataBank(
            soundMerged, pgd,
            [&](uint32_t sid, uint32_t, uint8_t bits, uint8_t kind) -> std::vector<uint8_t> {
                if (kind == 11 && musRowBySid.count(sid)) musWanted[sid] = bits;
                return {};
            },
            {}, busses, initIds, false,
            [&](uint32_t sid) { return ownMusicSids.count(sid) != 0; }, 0);

        std::unordered_map<std::string, std::vector<const Ps4MediaRow*>> musByGroup;
        for (const auto& [sid, _] : musWanted) musByGroup[musRowBySid[sid]->group].push_back(musRowBySid[sid]);

        std::unordered_map<uint32_t, std::vector<uint8_t>> musRecords;
        for (const auto& kv : musByGroup)
        {
            const auto& grp = kv.first;
            const auto& rows = kv.second;
            if (cb.cancel && cb.cancel->load(std::memory_order_relaxed)) { error = "Cancelled."; return false; }
            const RsgRecord* g = ps4.FindGroup(grp);
            std::vector<uint8_t> part0;
            if (!g || !ps4.ReadPart(*g, 0, part0)) continue;

            std::atomic<size_t> next{ 0 };
            unsigned hc = std::thread::hardware_concurrency();
            unsigned maxPolite = hc >= 4 ? std::min(hc - 2u, std::max(1u, (hc * 3u) / 4u))
                                         : std::max(1u, hc > 1u ? hc - 1u : 1u);
            unsigned nThreads = std::max(1u, std::min<unsigned>(maxPolite, uint32_t(rows.size())));
            std::vector<std::thread> threads;
            for (unsigned t = 0; t < nThreads; ++t)
            {
                threads.emplace_back([&]() {
                    peggle2::plat::SetCurrentThreadBelowNormal();
                    while (true)
                    {
                        if (cb.cancel && cb.cancel->load(std::memory_order_relaxed)) return;
                        size_t i = next.fetch_add(1, std::memory_order_relaxed);
                        if (i >= rows.size()) break;
                        const Ps4MediaRow* r = rows[i];
                        std::vector<uint8_t> pcmWem;
                        if (DecodeAt9ToPcmWem(part0.data() + r->partOff, r->size, kMusicRate, pcmWem))
                        {
                            std::lock_guard<std::mutex> lk(wemLock);
                            streamFiles["streamingwaves\\" + std::to_string(r->sid) + ".wem"] = std::move(pcmWem);
                            musRecords[r->sid] = MakeSourceRecordBE(kCodecPcm, 1, r->sid, r->sid, 0, 0, musWanted[r->sid]);
                        }
                    }
                });
            }
            for (auto& th : threads) th.join();
        }

        if (!streamFiles.empty() && !cb.addPlainFiles("StreamingWaves", streamFiles, error))
            return false;

        std::vector<uint8_t> finalMerged = MergeGlobalDataBank(
            soundMerged, pgd,
            [&](uint32_t sid, uint32_t, uint8_t, uint8_t) -> std::vector<uint8_t> {
                auto it = musRecords.find(sid);
                return it == musRecords.end() ? std::vector<uint8_t>{} : it->second;
            },
            {}, busses, initIds, false,
            [&](uint32_t sid) { return ownMusicSids.count(sid) != 0; }, kLookAhead);

        if (!writer.ReplaceFiles("GlobalDataSoundBank", { { "SOUNDBANKS\\GLOBAL_DATA.BNK", std::move(finalMerged) } }, error))
            return false;

        if (outStats)
        {
            outStats->sfxMedia = uint32_t(sfxRecords.size());
            outStats->musicMedia = uint32_t(musRecords.size());
            outStats->streamedFiles = uint32_t(streamFiles.size());
        }
        Log("[ps4] audio merged: %zu SFX/voice media, %zu music tracks, %zu streamed PCM files",
            sfxRecords.size(), musRecords.size(), streamFiles.size());
        return true;
    }
    catch (const std::exception& ex)
    {
        error = std::string("PS4 audio/music conversion failed: ") + ex.what();
        return false;
    }
#endif
}

} // namespace peggle2::ps4
