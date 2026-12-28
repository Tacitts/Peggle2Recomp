// clang++ -std=c++20 -Iruntime tools/tests/hd_blocks_test.cpp runtime/ps4/ptx.cpp
#include "ps4/hd_blocks.h"
#include "ps4/hd_builder.h"
#include "ps4/ptx.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace peggle2::ps4;

static_assert(HdLimitsFor(12, 100, 0).workers == 9);
static_assert(HdLimitsFor(12, 100, 1ull << 30).workers == 1);
static_assert(HdLimitsFor(12, 100, 4ull << 30).workers == 2);
static_assert(HdLimitsFor(12, 100, 8ull << 30).workers == 5);
static_assert(HdLimitsFor(12, 100, 16ull << 30).workers == 9);
static_assert(HdLimitsFor(12, 2, 16ull << 30).workers == 2);
static_assert(HdLimitsFor(0, 100, 0).workers == 1);
static_assert(HdLimitsFor(12, 100, 8ull << 30).cacheBytesPerWorker == (96u << 20));
static_assert(HdLimitsFor(12, 100, (8ull << 30) + 1).cacheBytesPerWorker == (192u << 20));

static void TestEncodeBc3Quality()
{
    // Flat blocks bypass both fits. Keep their alpha and all RGB channels,
    // including the color under a completely transparent border.
    for (int a : {0, 1, 7, 8, 128, 255})
    {
        std::vector<uint8_t> rgba(16 * 4), bc3(16, 255), dec;
        for (int i = 0; i < 16; ++i)
        {
            rgba[4 * i] = 33;
            rgba[4 * i + 1] = 178;
            rgba[4 * i + 2] = 247;
            rgba[4 * i + 3] = uint8_t(a);
        }
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        assert(dec == rgba);
    }

    // Each channel can supply the widest range. All four palette entries
    // must be selected correctly, including for non-opaque blocks.
    for (int channel = 0; channel < 3; ++channel)
    {
        std::vector<uint8_t> rgba(16 * 4), bc3, dec;
        for (int i = 0; i < 16; ++i)
        {
            rgba[4 * i + channel] = uint8_t((i % 4) * 85);
            rgba[4 * i + 3] = 128;
        }
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        assert(dec == rgba);
    }

    // 1. Red (255,0,0) vs Cyan (0,255,255) — exercises the (+,-,-) RGB diagonal
    //    that the old if/else-if covariance code could never represent.
    {
        std::vector<uint8_t> rgba(4 * 4 * 4);
        for (int i = 0; i < 16; ++i)
        {
            const bool red = (i & 1) == 0;
            rgba[i * 4 + 0] = red ? 255 : 0;
            rgba[i * 4 + 1] = red ? 0 : 255;
            rgba[i * 4 + 2] = red ? 0 : 255;
            rgba[i * 4 + 3] = 255;
        }
        std::vector<uint8_t> bc3, dec;
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        for (int i = 0; i < 16; ++i)
        {
            for (int c = 0; c < 3; ++c)
                assert(std::abs(int(dec[i * 4 + c]) - int(rgba[i * 4 + c])) <= 4);
        }
    }

    // 2. Dark purple vs bright cyan (Bjorn hair/outline against background).
    {
        std::vector<uint8_t> rgba(4 * 4 * 4);
        for (int i = 0; i < 16; ++i)
        {
            const bool purple = i < 8;
            rgba[i * 4 + 0] = purple ? 96 : 0;
            rgba[i * 4 + 1] = purple ? 24 : 240;
            rgba[i * 4 + 2] = purple ? 136 : 240;
            rgba[i * 4 + 3] = 255;
        }
        std::vector<uint8_t> bc3, dec;
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        for (int i = 0; i < 16; ++i)
        {
            for (int c = 0; c < 3; ++c)
                assert(std::abs(int(dec[i * 4 + c]) - int(rgba[i * 4 + c])) <= 8);
        }
    }

    // 3. Low-alpha outlier must not distort opaque pixels in the same block.
    {
        std::vector<uint8_t> rgba(4 * 4 * 4);
        for (int i = 0; i < 16; ++i)
        {
            rgba[i * 4 + 0] = 0;
            rgba[i * 4 + 1] = 235;
            rgba[i * 4 + 2] = 235;
            rgba[i * 4 + 3] = 255;
        }
        rgba[0] = 255; rgba[1] = 0; rgba[2] = 0; rgba[3] = 1; // alpha=1 outlier
        rgba[4] = 0; rgba[5] = 0; rgba[6] = 0; rgba[7] = 0;   // transparent black
        std::vector<uint8_t> bc3, dec;
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        for (int i = 2; i < 16; ++i)
        {
            assert(dec[i * 4 + 0] <= 8);
            assert(std::abs(int(dec[i * 4 + 1]) - 235) <= 6);
            assert(std::abs(int(dec[i * 4 + 2]) - 235) <= 6);
        }
    }

    // 4. Fully transparent black block encodes to all-zero color bytes, whereas
    //    a fully transparent block with bled border RGB preserves the bled RGB.
    {
        std::vector<uint8_t> zeroRgba(4 * 4 * 4, 0);
        std::vector<uint8_t> bc3;
        EncodeBc3(zeroRgba.data(), 4, 4, bc3);
        for (int i = 8; i < 16; ++i) assert(bc3[i] == 0);

        std::vector<uint8_t> bledRgba(4 * 4 * 4, 0);
        for (int i = 0; i < 4; ++i)
        {
            bledRgba[i * 4 + 0] = 0;
            bledRgba[i * 4 + 1] = 220;
            bledRgba[i * 4 + 2] = 220;
            bledRgba[i * 4 + 3] = 0;
        }
        std::vector<uint8_t> dec;
        EncodeBc3(bledRgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        assert(dec[0] <= 8 && std::abs(int(dec[1]) - 220) <= 6 && std::abs(int(dec[2]) - 220) <= 6);
    }

    // Black and red can both be intentional bleed colors in a transparent block.
    {
        std::vector<uint8_t> rgba(16 * 4, 0), bc3, dec;
        for (int i = 0; i < 16; ++i)
            if (i % 4 >= 2) rgba[i * 4] = 255;
        EncodeBc3(rgba.data(), 4, 4, bc3);
        DecodeBc3(bc3.data(), 4, 4, dec);
        assert(dec == rgba);
    }
}

static void TestHdBlocksAlignmentAndPadding()
{
    // Distinct source blocks with unique byte patterns so any decode/encode
    // round-trip is distinguishable from a verbatim block copy.
    std::vector<uint8_t> src(256 * 256);
    for (size_t i = 0; i < src.size() / 16; ++i)
    {
        src[i * 16 + 12] = uint8_t((i + 1) & 0xFF);
        src[i * 16 + 13] = uint8_t(((i + 1) >> 8) & 0xFF);
    }

    // 1. Test all 16 (s.x % 4, d.x % 4) x (s.y % 4, d.y % 4) phase pairs:
    //    exact dimensions always avoid Lanczos with ZERO positional shift,
    //    and preserve native BC3 blocks if and only if both phases match.
    for (uint32_t sxm = 0; sxm < 4; ++sxm)
    {
        for (uint32_t dxm = 0; dxm < 4; ++dxm)
        {
            for (uint32_t sym = 0; sym < 4; ++sym)
            {
                for (uint32_t dym = 0; dym < 4; ++dym)
                {
                    HdBlocks atlas(256, 256);
                    std::vector<uint8_t> crop(20 * 20 * 4, 0), placed;
                    crop[(7 * 20 + 9) * 4 + 3] = 255;
                    SpriteRect s{16 + sxm, 16 + sym, 20, 20};
                    SpriteRect d{32 + dxm, 48 + dym, 20, 20};
                    assert(atlas.Place(src, 256, 256, s, d, crop, placed));
                    // Pixel stays at exact (9, 7) — never shifted.
                    assert(placed == crop);
                    const bool aligned = (sxm == dxm) && (sym == dym);
                    if (!aligned)
                    {
                        assert(atlas.Mask() == nullptr);
                    }
                    else
                    {
                        assert(atlas.Mask() != nullptr);
                        const uint32_t x0 = (d.x + 3u) & ~3u;
                        const uint32_t y0 = (d.y + 3u) & ~3u;
                        const uint32_t x1 = (d.x + d.w) & ~3u;
                        const uint32_t y1 = (d.y + d.h) & ~3u;
                        for (uint32_t by = 0; by < 64; ++by)
                        {
                            for (uint32_t bx = 0; bx < 64; ++bx)
                            {
                                const bool inside = (bx * 4 >= x0 && bx * 4 < x1 && by * 4 >= y0 && by * 4 < y1);
                                assert(bool(atlas.Mask()[by * 64 + bx]) == inside);
                                if (inside)
                                {
                                    const uint32_t sbx = (s.x + bx * 4 - d.x) / 4;
                                    const uint32_t sby = (s.y + by * 4 - d.y) / 4;
                                    assert(std::memcmp(atlas.bytes.data() + (by * 64 + bx) * 16,
                                                       src.data() + (sby * 64 + sbx) * 16, 16) == 0);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // 2. 1-pixel transparent padding (s.h == d.h - 1, like Bjorn 243x262 -> 243x263)
    //    and 1-pixel transparent cropping (s.w == d.w + 1).
    {
        HdBlocks atlas(256, 256);
        std::vector<uint8_t> crop(31 * 30 * 4, 0), placed;
        crop[(10 * 31 + 12) * 4 + 3] = 255;
        // Aligned (3 mod 4, 0 mod 4): skips Lanczos, keeps (12, 10) unshifted, AND copies interior blocks.
        SpriteRect s{3, 0, 31, 30}, d{7, 8, 31, 31};
        assert(atlas.Place(src, 256, 256, s, d, crop, placed));
        assert(placed.size() == 31 * 31 * 4);
        assert(placed[(10 * 31 + 12) * 4 + 3] == 255); // zero shift
        assert(placed[(30 * 31 + 12) * 4 + 3] == 0);   // transparent bottom pad
        assert(atlas.Mask() != nullptr);
        assert(!atlas.Mask()[2 * 64 + 1]); // x=4..7 is partial
        assert(atlas.Mask()[2 * 64 + 2]);  // x=8..11, y=8..11 is complete
        assert(!atlas.Mask()[9 * 64 + 2]); // y=36..39 includes padded row 38

        // Misaligned (3 mod 4 -> 2 mod 4): STILL avoids Lanczos with zero shift, does not copy blocks.
        HdBlocks atlas2(256, 256);
        assert(atlas2.Place(src, 256, 256, s, {6, 8, 31, 31}, crop, placed));
        assert(placed[(10 * 31 + 12) * 4 + 3] == 255);
        assert(atlas2.Mask() == nullptr);

        // 1-pixel transparent crop (s.w == d.w + 1) succeeds when right edge alpha < 8.
        assert(atlas2.Place(src, 256, 256, s, {6, 8, 30, 30}, crop, placed));
        assert(placed.size() == 30 * 30 * 4);
        assert(placed[(10 * 30 + 12) * 4 + 3] == 255);

        // Opaque trailing edge must reject 1-pixel pad or crop (avoids transparent seam or clipping).
        std::vector<uint8_t> opaqueEdge = crop;
        opaqueEdge[(29 * 31 + 12) * 4 + 3] = 255; // bottom row opaque
        assert(!atlas2.Place(src, 256, 256, s, {7, 8, 31, 31}, opaqueEdge, placed));
        assert(!atlas2.Place(src, 256, 256, s, {7, 8, 31, 29}, opaqueEdge, placed));
        // Exact match with opaque edges is always allowed.
        assert(atlas2.Place(src, 256, 256, s, {7, 8, 31, 30}, opaqueEdge, placed));

        // Dimension mismatch > 1 px must reject.
        assert(!atlas2.Place(src, 256, 256, s, {7, 8, 31, 32}, crop, placed));
        assert(!atlas2.Place(src, 256, 256, s, {7, 8, 29, 30}, crop, placed));
    }

    // 3. Invalidate overlap, extrusion borders, right/bottom edge, and overflow safety.
    {
        HdBlocks atlas(256, 256);
        std::vector<uint8_t> crop(24 * 24 * 4, 0), placed;
        assert(atlas.Place(src, 256, 256, {0, 0, 24, 24}, {8, 8, 24, 24}, crop, placed));
        assert(atlas.Mask()[2 * 64 + 2] == 1);
        assert(atlas.Mask()[2 * 64 + 7] == 1);

        // Adjacent sprite at x=32 has 1 px extrusion at x=31 -> invalidates block x=28..31 (bx=7).
        atlas.Invalidate({32, 8, 1, 1});
        assert(atlas.Mask()[2 * 64 + 7] == 0);
        assert(atlas.Mask()[2 * 64 + 6] == 1);

        // EncodeBc3 skips preserved blocks and re-encodes invalidated blocks.
        std::vector<uint8_t> canvas(256 * 256 * 4, 0);
        EncodeBc3(canvas.data(), 256, 256, atlas.bytes, atlas.Mask());
        assert(atlas.bytes[(2 * 64 + 7) * 16 + 12] == 0);
        assert(std::memcmp(atlas.bytes.data() + (2 * 64 + 2) * 16, src.data(), 16) == 0);

        // Edge at d.x == width (extrusion writes width - 1 -> invalidates last block column).
        HdBlocks edgeAtlas(256, 256);
        assert(edgeAtlas.Place(src, 256, 256, {0, 0, 24, 24}, {232, 0, 24, 24}, crop, placed));
        assert(edgeAtlas.Mask()[0 * 64 + 63] == 1);
        edgeAtlas.Invalidate({256, 0, 4, 4});
        assert(edgeAtlas.Mask()[0 * 64 + 63] == 0);

        // Malformed overflow rects must not crash or wrap.
        edgeAtlas.Invalidate({240, 0, 0xFFFFFFF0u, 0xFFFFFFF0u});
        assert(edgeAtlas.Mask()[0 * 64 + 60] == 0);
        assert(!edgeAtlas.Place(src, 256, 256, {0, 0, 24, 24}, {240, 0, 24, 24}, crop, placed));
        assert(!edgeAtlas.Place(src, 256, 256, {0, 0, 0, 24}, {0, 0, 0, 24}, crop, placed));
    }
}

int main()
{
    TestEncodeBc3Quality();
    TestHdBlocksAlignmentAndPadding();
    std::puts("hd_blocks_test: ALL PASS");
    return 0;
}
