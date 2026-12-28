// Native C++ PTX/BC3 texture utilities: PS4 GNM untiling, BC3 decode/encode,
// premultiplied-alpha Lanczos-3 resampling, and transparent-pixel color bleeding.
#include "ps4/ptx.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace peggle2::ps4
{
namespace
{

constexpr float kPi = 3.14159265358979323846f;

inline uint8_t ClampU8(float v)
{
    int i = int(v + 0.5f);
    return uint8_t(i < 0 ? 0 : (i > 255 ? 255 : i));
}

inline void Unpack565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b)
{
    r = uint8_t((((c >> 11) & 31) * 255 + 15) / 31);
    g = uint8_t((((c >> 5) & 63) * 255 + 31) / 63);
    b = uint8_t(((c & 31) * 255 + 15) / 31);
}

inline uint16_t Pack565(int r, int g, int b)
{
    r = std::clamp(r, 0, 255);
    g = std::clamp(g, 0, 255);
    b = std::clamp(b, 0, 255);
    return uint16_t(((r * 31 + 127) / 255) << 11 | ((g * 63 + 127) / 255) << 5 | ((b * 31 + 127) / 255));
}

void EncodeBc3AlphaBlock(const uint8_t alpha[16], uint8_t out[8])
{
    uint8_t minA = 255, maxA = 0;
    uint8_t minMid = 255, maxMid = 0;
    bool hasExtreme = false;
    for (int i = 0; i < 16; ++i)
    {
        uint8_t a = alpha[i];
        if (a < minA) minA = a;
        if (a > maxA) maxA = a;
        if (a == 0 || a == 255) hasExtreme = true;
        else
        {
            if (a < minMid) minMid = a;
            if (a > maxMid) maxMid = a;
        }
    }
    if (minA == maxA)
    {
        out[0] = maxA; out[1] = minA;
        std::memset(out + 2, 0, 6);
        return;
    }

    // Fast O(1)-per-pixel direct quantization for 8-level ramp (a0 > a1).
    // Ramp step k in [0..7] maps: k=0 -> a1 (idx 1), k=7 -> a0 (idx 0), k=1..6 -> idx (8-k).
    static constexpr uint8_t kLut8[8] = { 1, 7, 6, 5, 4, 3, 2, 0 };
    auto eval8 = [&](uint8_t a0, uint8_t a1, uint64_t& bestBits) -> uint32_t {
        const int span = int(a0) - int(a1);
        const int half = span >> 1;
        uint32_t err = 0;
        uint64_t bits = 0;
        for (int i = 0; i < 16; ++i)
        {
            const int a = alpha[i];
            int k = ((a - int(a1)) * 7 + half) / span;
            if (k < 0) k = 0; else if (k > 7) k = 7;
            const int q = int(a1) + (k * span + 3) / 7;
            const int d = a - q;
            err += uint32_t(d * d);
            bits |= uint64_t(kLut8[k]) << (3 * i);
        }
        bestBits = bits;
        return err;
    };

    // Fast O(1)-per-pixel direct quantization for 6-level + 0/255 ramp (a0 <= a1).
    // Step k in [0..5]: k=0 -> a0 (idx 0), k=5 -> a1 (idx 1), k=1..4 -> idx (1+k).
    static constexpr uint8_t kLut6[6] = { 0, 2, 3, 4, 5, 1 };
    auto eval6 = [&](uint8_t a0, uint8_t a1, uint64_t& bestBits) -> uint32_t {
        const int span = int(a1) - int(a0);
        const int half = span >> 1;
        uint32_t err = 0;
        uint64_t bits = 0;
        for (int i = 0; i < 16; ++i)
        {
            const int a = alpha[i];
            int idx;
            int q;
            if (a == 0) { idx = 6; q = 0; }
            else if (a == 255) { idx = 7; q = 255; }
            else if (span == 0)
            {
                idx = 0; q = a0;
            }
            else
            {
                int k = ((a - int(a0)) * 5 + half) / span;
                if (k < 0) k = 0; else if (k > 5) k = 5;
                idx = kLut6[k];
                q = int(a0) + (k * span + 2) / 5;
                if (a < q && a < (q - a)) { idx = 6; q = 0; }
                else if ((255 - a) < std::abs(a - q)) { idx = 7; q = 255; }
            }
            const int d = a - q;
            err += uint32_t(d * d);
            bits |= uint64_t(idx) << (3 * i);
        }
        bestBits = bits;
        return err;
    };

    uint64_t bits8 = 0;
    uint32_t err8 = eval8(maxA, minA, bits8);
    uint8_t bestA0 = maxA, bestA1 = minA;
    uint64_t bestBits = bits8;
    if (hasExtreme && minMid <= maxMid)
    {
        uint64_t bits6 = 0;
        uint32_t err6 = eval6(minMid, maxMid, bits6);
        if (err6 < err8)
        {
            bestA0 = minMid; bestA1 = maxMid; bestBits = bits6;
        }
    }
    out[0] = bestA0;
    out[1] = bestA1;
    for (int i = 0; i < 6; ++i) out[2 + i] = uint8_t((bestBits >> (8 * i)) & 0xFFu);
}

inline uint16_t PackPixel565(uint32_t p)
{
    return Pack565(p & 255, (p >> 8) & 255, (p >> 16) & 255);
}

void EncodeBc3ColorBlock(const uint32_t (&pixels)[16], uint8_t out[8])
{
    // RGBA bytes are packed as 0xAABBGGRR on our little-endian targets.
    // Ignore near-transparent outliers when choosing endpoints. When a whole
    // block is transparent, preserve its border colors (including black).
    uint32_t alphaBits = 0;
    for (auto p : pixels) alphaBits |= p >> 24;
    const uint32_t cutoff = (alphaBits >= 8 ? 8u : alphaBits ? 1u : 0u) << 24;

    // Put each channel in the high byte as a sort key, keeping the complete
    // RGB value below it. The widest channel gives two real colors as seeds
    // without a per-block covariance matrix or power iteration.
    uint32_t loR = ~0u, loG = ~0u, loB = ~0u, hiR = 0, hiG = 0, hiB = 0;
    for (auto p : pixels)
    {
        const uint32_t rgb = p & 0xffffff;
        const uint32_t r = rgb | (p << 24);
        const uint32_t g = rgb | ((p & 0xff00) << 16);
        const uint32_t b = rgb | ((p & 0xff0000) << 8);
        loR = std::min(loR, p < cutoff ? ~0u : r);
        hiR = std::max(hiR, p < cutoff ? 0u : r);
        loG = std::min(loG, p < cutoff ? ~0u : g);
        hiG = std::max(hiG, p < cutoff ? 0u : g);
        loB = std::min(loB, p < cutoff ? ~0u : b);
        hiB = std::max(hiB, p < cutoff ? 0u : b);
    }
    auto span = [](uint32_t lo, uint32_t hi) { return (hi >> 24) - (lo >> 24); };
    uint32_t lo = loR, hi = hiR;
    if (span(loG, hiG) > span(lo, hi)) { lo = loG; hi = hiG; }
    if (span(loB, hiB) > span(lo, hi)) { lo = loB; hi = hiB; }
    uint16_t bestC0 = PackPixel565(hi), bestC1 = PackPixel565(lo);
    if (bestC0 < bestC1) std::swap(bestC0, bestC1);
    uint32_t bestMask = 0;
    auto evalPair = [&](uint16_t c0, uint16_t c1, uint32_t& outMask) -> int {
        uint8_t pr[4], pg[4], pb[4];
        Unpack565(c0, pr[0], pg[0], pb[0]);
        Unpack565(c1, pr[1], pg[1], pb[1]);
        pr[2] = uint8_t((2 * pr[0] + pr[1]) / 3);
        pg[2] = uint8_t((2 * pg[0] + pg[1]) / 3);
        pb[2] = uint8_t((2 * pb[0] + pb[1]) / 3);
        pr[3] = uint8_t((pr[0] + 2 * pr[1]) / 3);
        pg[3] = uint8_t((pg[0] + 2 * pg[1]) / 3);
        pb[3] = uint8_t((pb[0] + 2 * pb[1]) / 3);

        uint32_t mask = 0;
        // At most 16 * 3 * 255^3, within signed 32 bits.
        int err = 0;
        for (int i = 0; i < 16; ++i)
        {
            const uint32_t p = pixels[i];
            const int r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255;
            int dr0 = r - pr[0], dg0 = g - pg[0], db0 = b - pb[0];
            int d0 = dr0 * dr0 + dg0 * dg0 + db0 * db0;
            int dr1 = r - pr[1], dg1 = g - pg[1], db1 = b - pb[1];
            int d1 = dr1 * dr1 + dg1 * dg1 + db1 * db1;
            int dr2 = r - pr[2], dg2 = g - pg[2], db2 = b - pb[2];
            int d2 = dr2 * dr2 + dg2 * dg2 + db2 * db2;
            int dr3 = r - pr[3], dg3 = g - pg[3], db3 = b - pb[3];
            int d3 = dr3 * dr3 + dg3 * dg3 + db3 * db3;

            int bestIdx = 0, bestD = d0;
            if (d1 < bestD) { bestD = d1; bestIdx = 1; }
            if (d2 < bestD) { bestD = d2; bestIdx = 2; }
            if (d3 < bestD) { bestD = d3; bestIdx = 3; }
            mask |= uint32_t(bestIdx) << (2 * i);
            err += (alphaBits ? int(p >> 24) : 1) * bestD;
        }
        outMask = mask;
        return err;
    };

    // Alpha-weighted least squares. Scale interpolation weights by three
    // so all per-pixel sums are integer reductions the compiler can vectorize.
    int bestErr = bestC0 == bestC1 ? 0 : evalPair(bestC0, bestC1, bestMask);
    for (int pass = 0; pass < 2 && bestErr > 0; ++pass)
    {
        int aa = 0, ab = 0, bb = 0;
        int ar = 0, ag = 0, aBlue = 0, br = 0, bg = 0, bBlue = 0;
        for (int i = 0; i < 16; ++i)
        {
            const uint32_t p = pixels[i];
            const int r = p & 255, g = (p >> 8) & 255, b = (p >> 16) & 255;
            const int weight = alphaBits ? int(p >> 24) : 1;
            const int index = (bestMask >> (2 * i)) & 3;
            // BC3 indices 0, 1, 2, 3 use 0, 3, 1, 2 thirds of endpoint B.
            const int v = (index & 1) ? 3 - (index >> 1) : (index >> 1);
            const int u = 3 - v;
            const int wu = weight * u, wv = weight * v;
            aa += wu * u; ab += wu * v; bb += wv * v;
            ar += wu * r; ag += wu * g; aBlue += wu * b;
            br += wv * r; bg += wv * g; bBlue += wv * b;
        }
        const float det = float(aa) * bb - float(ab) * ab;
        if (det <= 0) break;
        const float scale = 3.0f / det;
        auto solve = [=](int diagonal, int x, int y) {
            return int((float(diagonal) * x - float(ab) * y) * scale + 0.5f);
        };
        auto c0 = Pack565(solve(bb, ar, br), solve(bb, ag, bg), solve(bb, aBlue, bBlue));
        auto c1 = Pack565(solve(aa, br, ar), solve(aa, bg, ag), solve(aa, bBlue, aBlue));
        if (c0 < c1) std::swap(c0, c1);
        if (c0 == bestC0 && c1 == bestC1) break;
        uint32_t mask;
        const int err = evalPair(c0, c1, mask);
        if (err >= bestErr) break;
        bestC0 = c0; bestC1 = c1; bestMask = mask; bestErr = err;
    }
    if (bestC0 == bestC1) bestMask = 0;
    out[0] = uint8_t(bestC0 & 0xFF); out[1] = uint8_t(bestC0 >> 8);
    out[2] = uint8_t(bestC1 & 0xFF); out[3] = uint8_t(bestC1 >> 8);
    out[4] = uint8_t(bestMask & 0xFF);
    out[5] = uint8_t((bestMask >> 8) & 0xFF);
    out[6] = uint8_t((bestMask >> 16) & 0xFF);
    out[7] = uint8_t((bestMask >> 24) & 0xFF);
}

inline float Sinc(float x)
{
    if (std::abs(x) < 1e-6f) return 1.0f;
    float px = kPi * x;
    return std::sin(px) / px;
}

inline float Lanczos3(float x)
{
    float ax = std::abs(x);
    if (ax >= 3.0f) return 0.0f;
    return Sinc(ax) * Sinc(ax / 3.0f);
}

} // namespace

bool UntilePs4Bc3(const uint8_t* src, size_t srcLen, uint32_t w, uint32_t h, std::vector<uint8_t>& outBlocks)
{
    if ((w & 3) || (h & 3)) return false;
    const uint32_t bw = w / 4, bh = h / 4;
    if ((bw & 7) || (bh & 7)) return false;
    const size_t totalBytes = size_t(bw) * bh * 16;
    if (srcLen < totalBytes) return false;
    outBlocks.resize(totalBytes);
    const uint32_t tilesX = bw / 8;
    for (uint32_t y = 0; y < bh; ++y)
    {
        const uint32_t ty = y >> 3;
        const uint32_t ly = y & 7;
        for (uint32_t x = 0; x < bw; ++x)
        {
            const uint32_t tx = x >> 3;
            const uint32_t lx = x & 7;
            // PS4 Morton bit order: x0, y0, x1, y1, x2, y2
            const uint32_t pix = (lx & 1u)
                               | ((ly & 1u) << 1)
                               | (((lx >> 1) & 1u) << 2)
                               | (((ly >> 1) & 1u) << 3)
                               | (((lx >> 2) & 1u) << 4)
                               | (((ly >> 2) & 1u) << 5);
            const size_t srcIdx = (size_t(ty * tilesX + tx) * 64 + pix) * 16;
            const size_t dstIdx = (size_t(y) * bw + x) * 16;
            std::memcpy(outBlocks.data() + dstIdx, src + srcIdx, 16);
        }
    }
    return true;
}

void DecodeBc3(const uint8_t* blocks, uint32_t w, uint32_t h, std::vector<uint8_t>& outRgba)
{
    const uint32_t bw = w / 4, bh = h / 4;
    outRgba.resize(size_t(w) * h * 4);
    for (uint32_t by = 0; by < bh; ++by)
    {
        for (uint32_t bx = 0; bx < bw; ++bx)
        {
            const uint8_t* b = blocks + (size_t(by) * bw + bx) * 16;
            uint8_t a0 = b[0], a1 = b[1];
            uint64_t abits = 0;
            for (int i = 0; i < 6; ++i) abits |= uint64_t(b[2 + i]) << (8 * i);
            uint8_t apal[8];
            apal[0] = a0; apal[1] = a1;
            if (a0 > a1)
            {
                for (int i = 1; i <= 6; ++i) apal[1 + i] = uint8_t(((7 - i) * a0 + i * a1) / 7);
            }
            else
            {
                for (int i = 1; i <= 4; ++i) apal[1 + i] = uint8_t(((5 - i) * a0 + i * a1) / 5);
                apal[6] = 0; apal[7] = 255;
            }

            uint16_t c0 = uint16_t(b[8]) | (uint16_t(b[9]) << 8);
            uint16_t c1 = uint16_t(b[10]) | (uint16_t(b[11]) << 8);
            uint32_t cbits = uint32_t(b[12]) | (uint32_t(b[13]) << 8) | (uint32_t(b[14]) << 16) | (uint32_t(b[15]) << 24);
            uint8_t pr[4], pg[4], pb[4];
            Unpack565(c0, pr[0], pg[0], pb[0]);
            Unpack565(c1, pr[1], pg[1], pb[1]);
            pr[2] = uint8_t((2 * pr[0] + pr[1]) / 3);
            pg[2] = uint8_t((2 * pg[0] + pg[1]) / 3);
            pb[2] = uint8_t((2 * pb[0] + pb[1]) / 3);
            pr[3] = uint8_t((pr[0] + 2 * pr[1]) / 3);
            pg[3] = uint8_t((pg[0] + 2 * pg[1]) / 3);
            pb[3] = uint8_t((pb[0] + 2 * pb[1]) / 3);

            for (int py = 0; py < 4; ++py)
            {
                uint8_t* row = outRgba.data() + (size_t(by * 4 + py) * w + bx * 4) * 4;
                for (int px = 0; px < 4; ++px)
                {
                    int k = py * 4 + px;
                    uint32_t ci = (cbits >> (2 * k)) & 3u;
                    uint32_t ai = uint32_t((abits >> (3 * k)) & 7ull);
                    row[px * 4 + 0] = pr[ci];
                    row[px * 4 + 1] = pg[ci];
                    row[px * 4 + 2] = pb[ci];
                    row[px * 4 + 3] = apal[ai];
                }
            }
        }
    }
}

void EncodeBc3(const uint8_t* rgba, uint32_t w, uint32_t h, std::vector<uint8_t>& outBlocks,
               const uint8_t* keepBlocks)
{
    const uint32_t bw = w / 4, bh = h / 4;
    outBlocks.resize(size_t(bw) * bh * 16);
    for (uint32_t by = 0; by < bh; ++by)
    {
        for (uint32_t bx = 0; bx < bw; ++bx)
        {
            if (keepBlocks && keepBlocks[size_t(by) * bw + bx]) continue;
            uint32_t pixels[16];
            for (int py = 0; py < 4; ++py)
                std::memcpy(pixels + py * 4, rgba + (size_t(by * 4 + py) * w + bx * 4) * 4, 16);
            uint8_t* dst = outBlocks.data() + (size_t(by) * bw + bx) * 16;
            // Most atlas backgrounds are flat. Skip both encoders in that case.
            uint32_t diff = 0;
            for (auto p : pixels) diff |= p ^ pixels[0];
            if (!diff)
            {
                const uint16_t c = PackPixel565(pixels[0]);
                std::memset(dst, 0, 16);
                dst[0] = dst[1] = uint8_t(pixels[0] >> 24);
                dst[8] = dst[10] = uint8_t(c);
                dst[9] = dst[11] = uint8_t(c >> 8);
                continue;
            }
            uint8_t blkA[16];
            for (int i = 0; i < 16; ++i) blkA[i] = uint8_t(pixels[i] >> 24);
            EncodeBc3AlphaBlock(blkA, dst);
            EncodeBc3ColorBlock(pixels, dst + 8);
        }
    }
}

void ResizePremulLanczos(const uint8_t* srcRgba, uint32_t sw, uint32_t sh,
                         uint32_t dw, uint32_t dh, std::vector<uint8_t>& outRgba)
{
    outRgba.resize(size_t(dw) * dh * 4);
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    if (sw == dw && sh == dh)
    {
        std::memcpy(outRgba.data(), srcRgba, outRgba.size());
        return;
    }

    // Horizontal pass into premultiplied float buffer (dw x sh x 4) using flat tap tables.
    std::vector<float> tmp(size_t(dw) * sh * 4);
    const float scaleX = float(sw) / float(dw);
    const float filterScaleX = std::max(1.0f, scaleX);
    const float supportX = 3.0f * filterScaleX;

    struct Tap { int idx; float w; };
    struct Span { uint32_t off, cnt; };
    std::vector<Tap> xTapPool;
    xTapPool.reserve(size_t(dw) * 8);
    std::vector<Span> xSpans(dw);
    for (uint32_t x = 0; x < dw; ++x)
    {
        float cx = (x + 0.5f) * scaleX - 0.5f;
        int lo = std::max(0, int(std::floor(cx - supportX)));
        int hi = std::min(int(sw) - 1, int(std::ceil(cx + supportX)));
        uint32_t off = uint32_t(xTapPool.size());
        float sum = 0.0f;
        for (int sx = lo; sx <= hi; ++sx)
        {
            float w = Lanczos3((sx - cx) / filterScaleX);
            if (std::abs(w) > 1e-6f) { xTapPool.push_back({ sx, w }); sum += w; }
        }
        uint32_t cnt = uint32_t(xTapPool.size()) - off;
        if (sum > 0.0f)
        {
            float invSum = 1.0f / sum;
            for (uint32_t i = 0; i < cnt; ++i) xTapPool[off + i].w *= invSum;
        }
        xSpans[x] = { off, cnt };
    }

    constexpr float kInv255 = 1.0f / 255.0f;
    for (uint32_t y = 0; y < sh; ++y)
    {
        const uint8_t* srow = srcRgba + size_t(y) * sw * 4;
        float* drow = tmp.data() + size_t(y) * dw * 4;
        for (uint32_t x = 0; x < dw; ++x)
        {
            const Span sp = xSpans[x];
            const Tap* taps = xTapPool.data() + sp.off;
            float r = 0, g = 0, b = 0, a = 0;
            for (uint32_t i = 0; i < sp.cnt; ++i)
            {
                const uint8_t* p = srow + size_t(taps[i].idx) * 4;
                float af = p[3] * kInv255;
                float wa = taps[i].w * af;
                r += (p[0] * kInv255) * wa;
                g += (p[1] * kInv255) * wa;
                b += (p[2] * kInv255) * wa;
                a += wa;
            }
            drow[x * 4 + 0] = r;
            drow[x * 4 + 1] = g;
            drow[x * 4 + 2] = b;
            drow[x * 4 + 3] = a;
        }
    }

    // Vertical pass + unpremultiply (reusing a single tap vector).
    const float scaleY = float(sh) / float(dh);
    const float filterScaleY = std::max(1.0f, scaleY);
    const float supportY = 3.0f * filterScaleY;
    std::vector<Tap> yTaps;
    yTaps.reserve(16);
    for (uint32_t y = 0; y < dh; ++y)
    {
        float cy = (y + 0.5f) * scaleY - 0.5f;
        int lo = std::max(0, int(std::floor(cy - supportY)));
        int hi = std::min(int(sh) - 1, int(std::ceil(cy + supportY)));
        yTaps.clear();
        float sum = 0.0f;
        for (int sy = lo; sy <= hi; ++sy)
        {
            float w = Lanczos3((sy - cy) / filterScaleY);
            if (std::abs(w) > 1e-6f) { yTaps.push_back({ sy, w }); sum += w; }
        }
        if (sum > 0.0f)
        {
            float invSum = 1.0f / sum;
            for (auto& t : yTaps) t.w *= invSum;
        }

        uint8_t* drow = outRgba.data() + size_t(y) * dw * 4;
        for (uint32_t x = 0; x < dw; ++x)
        {
            float r = 0, g = 0, b = 0, a = 0;
            for (const auto& t : yTaps)
            {
                const float* p = tmp.data() + (size_t(t.idx) * dw + x) * 4;
                r += p[0] * t.w;
                g += p[1] * t.w;
                b += p[2] * t.w;
                a += p[3] * t.w;
            }
            float ac = std::clamp(a, 0.0f, 1.0f);
            if (ac > 1e-4f)
            {
                float inv = 255.0f / ac;
                drow[x * 4 + 0] = ClampU8(r * inv);
                drow[x * 4 + 1] = ClampU8(g * inv);
                drow[x * 4 + 2] = ClampU8(b * inv);
            }
            else
            {
                drow[x * 4 + 0] = drow[x * 4 + 1] = drow[x * 4 + 2] = 0;
            }
            drow[x * 4 + 3] = ClampU8(ac * 255.0f);
        }
    }
}

void ResizeBilinear(const uint8_t* srcRgba, uint32_t sw, uint32_t sh,
                    uint32_t dw, uint32_t dh, std::vector<uint8_t>& outRgba)
{
    outRgba.resize(size_t(dw) * dh * 4);
    if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    if (sw == dw && sh == dh)
    {
        std::memcpy(outRgba.data(), srcRgba, outRgba.size());
        return;
    }

    const float scaleX = float(sw) / float(dw);
    const float scaleY = float(sh) / float(dh);
    std::vector<uint32_t> x0s(dw), x1s(dw);
    std::vector<uint16_t> wxs(dw);
    for (uint32_t x = 0; x < dw; ++x)
    {
        float fx = (x + 0.5f) * scaleX - 0.5f;
        if (fx < 0.0f) fx = 0.0f;
        uint32_t ix = uint32_t(fx);
        if (ix >= sw - 1) { x0s[x] = x1s[x] = sw - 1; wxs[x] = 0; }
        else { x0s[x] = ix; x1s[x] = ix + 1; wxs[x] = uint16_t((fx - float(ix)) * 256.0f + 0.5f); }
    }

    for (uint32_t y = 0; y < dh; ++y)
    {
        float fy = (y + 0.5f) * scaleY - 0.5f;
        if (fy < 0.0f) fy = 0.0f;
        uint32_t y0 = uint32_t(fy);
        uint32_t y1 = y0 + 1;
        uint32_t wy = 0;
        if (y0 >= sh - 1) { y0 = y1 = sh - 1; wy = 0; }
        else { wy = uint32_t((fy - float(y0)) * 256.0f + 0.5f); }
        const uint32_t iwy = 256 - wy;

        const uint8_t* row0 = srcRgba + size_t(y0) * sw * 4;
        const uint8_t* row1 = srcRgba + size_t(y1) * sw * 4;
        uint8_t* drow = outRgba.data() + size_t(y) * dw * 4;
        for (uint32_t x = 0; x < dw; ++x)
        {
            const uint32_t wx = wxs[x], iwx = 256 - wx;
            const uint8_t* p00 = row0 + size_t(x0s[x]) * 4;
            const uint8_t* p10 = row0 + size_t(x1s[x]) * 4;
            const uint8_t* p01 = row1 + size_t(x0s[x]) * 4;
            const uint8_t* p11 = row1 + size_t(x1s[x]) * 4;
            for (int c = 0; c < 4; ++c)
            {
                uint32_t top = p00[c] * iwx + p10[c] * wx;
                uint32_t bot = p01[c] * iwx + p11[c] * wx;
                drow[x * 4 + c] = uint8_t((top * iwy + bot * wy + 32768u) >> 16);
            }
        }
    }
}

void BleedTransparentRgb(uint8_t* rgba, uint32_t w, uint32_t h, uint8_t alphaThreshold, int passes)
{
    if (w < 2 || h < 2 || passes <= 0) return;
    const size_t total = size_t(w) * h;
    // 0 = unknown, 1 = known, 2 = queued in current frontier
    std::vector<uint8_t> state(total, 0);
    std::vector<uint32_t> frontier;
    frontier.reserve(std::min<size_t>(total / 8, 262144));

    for (size_t i = 0; i < total; ++i)
        if (rgba[i * 4 + 3] >= alphaThreshold) state[i] = 1;

    // Seed pass-0 frontier: only unknown pixels adjacent (8-connected) to an opaque pixel.
    for (uint32_t y = 0; y < h; ++y)
    {
        const size_t row = size_t(y) * w;
        for (uint32_t x = 0; x < w; ++x)
        {
            if (state[row + x] != 1) continue;
            const int y0 = y > 0 ? int(y) - 1 : 0;
            const int y1 = y + 1 < h ? int(y) + 1 : int(h) - 1;
            const int x0 = x > 0 ? int(x) - 1 : 0;
            const int x1 = x + 1 < w ? int(x) + 1 : int(w) - 1;
            for (int ny = y0; ny <= y1; ++ny)
            {
                const size_t nrow = size_t(ny) * w;
                for (int nx = x0; nx <= x1; ++nx)
                {
                    size_t nidx = nrow + size_t(nx);
                    if (state[nidx] == 0)
                    {
                        state[nidx] = 2;
                        frontier.push_back(uint32_t(nidx));
                    }
                }
            }
        }
    }

    struct Filled { uint32_t idx; uint8_t r, g, b; };
    std::vector<Filled> batch;
    std::vector<uint32_t> nextFrontier;

    for (int pass = 0; pass < passes && !frontier.empty(); ++pass)
    {
        batch.clear();
        batch.reserve(frontier.size());
        for (uint32_t idx : frontier)
        {
            const uint32_t y = idx / w;
            const uint32_t x = idx - y * w;
            const int y0 = y > 0 ? int(y) - 1 : 0;
            const int y1 = y + 1 < h ? int(y) + 1 : int(h) - 1;
            const int x0 = x > 0 ? int(x) - 1 : 0;
            const int x1 = x + 1 < w ? int(x) + 1 : int(w) - 1;
            int sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int ny = y0; ny <= y1; ++ny)
            {
                const size_t nrow = size_t(ny) * w;
                for (int nx = x0; nx <= x1; ++nx)
                {
                    size_t nidx = nrow + size_t(nx);
                    if (state[nidx] == 1)
                    {
                        sr += rgba[nidx * 4 + 0];
                        sg += rgba[nidx * 4 + 1];
                        sb += rgba[nidx * 4 + 2];
                        ++cnt;
                    }
                }
            }
            if (cnt > 0)
                batch.push_back({ idx, uint8_t(sr / cnt), uint8_t(sg / cnt), uint8_t(sb / cnt) });
        }

        nextFrontier.clear();
        for (const auto& f : batch)
        {
            rgba[size_t(f.idx) * 4 + 0] = f.r;
            rgba[size_t(f.idx) * 4 + 1] = f.g;
            rgba[size_t(f.idx) * 4 + 2] = f.b;
            state[f.idx] = 1;
        }
        if (pass + 1 < passes)
        {
            for (const auto& f : batch)
            {
                const uint32_t y = f.idx / w;
                const uint32_t x = f.idx - y * w;
                const int y0 = y > 0 ? int(y) - 1 : 0;
                const int y1 = y + 1 < h ? int(y) + 1 : int(h) - 1;
                const int x0 = x > 0 ? int(x) - 1 : 0;
                const int x1 = x + 1 < w ? int(x) + 1 : int(w) - 1;
                for (int ny = y0; ny <= y1; ++ny)
                {
                    const size_t nrow = size_t(ny) * w;
                    for (int nx = x0; nx <= x1; ++nx)
                    {
                        size_t nidx = nrow + size_t(nx);
                        if (state[nidx] == 0)
                        {
                            state[nidx] = 2;
                            nextFrontier.push_back(uint32_t(nidx));
                        }
                    }
                }
            }
        }
        frontier.swap(nextFrontier);
    }
}

float ComputePsnrRgba(const uint8_t* a, const uint8_t* b, uint32_t w, uint32_t h)
{
    const size_t n = size_t(w) * h * 4;
    if (n == 0) return 99.0f;
    double mse = 0.0;
    for (size_t i = 0; i < n; ++i)
    {
        double d = double(a[i]) - double(b[i]);
        mse += d * d;
    }
    mse /= double(n);
    if (mse < 1e-6) return 99.0f;
    return float(10.0 * std::log10((255.0 * 255.0) / mse));
}

} // namespace peggle2::ps4
