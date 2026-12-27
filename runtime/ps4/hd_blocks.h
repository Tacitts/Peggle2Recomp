// Reuse native PS4 BC3 blocks and avoid unnecessary 1 px resizes when assembling
// the HD atlas in Xbox UV order (zero positional shift).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace peggle2::ps4
{
struct SpriteRect
{
    uint32_t x, y, w, h;
};

class HdBlocks
{
    uint32_t width, height;
    std::vector<uint8_t> keep;

public:
    std::vector<uint8_t> bytes;

    HdBlocks(uint32_t w, uint32_t h) : width(w), height(h) {}
    const uint8_t* Mask() const { return keep.empty() ? nullptr : keep.data(); }

    // Later blits (including the one-pixel extrusion ring) win on shared blocks.
    void Invalidate(SpriteRect d)
    {
        if (keep.empty() || d.w == 0 || d.h == 0 || d.x > width || d.y > height) return;
        const uint32_t x0 = d.x ? (d.x - 1) / 4 : 0;
        const uint32_t y0 = d.y ? (d.y - 1) / 4 : 0;
        const uint64_t rx = std::min<uint64_t>(width, uint64_t(d.x) + uint64_t(d.w) + 4ull);
        const uint64_t ry = std::min<uint64_t>(height, uint64_t(d.y) + uint64_t(d.h) + 4ull);
        const uint32_t x1 = uint32_t(rx / 4);
        const uint32_t y1 = uint32_t(ry / 4);
        if (x0 >= x1 || y0 >= y1) return;
        const uint32_t bw = width / 4;
        for (uint32_t y = y0; y < y1; ++y)
            std::memset(keep.data() + size_t(y) * bw + x0, 0, x1 - x0);
    }

    // Place a PS4 sprite into its destination slot at exact (0, 0) offset without
    // Lanczos resampling whenever dimensions match or differ by at most 1 px along
    // a transparent trailing edge (alpha < 8). Also preserves complete native BC3
    // blocks directly whenever source and destination 4x4 block grids align.
    // Returns true if `placed` was populated (caller skips Lanczos), false otherwise.
    bool Place(const std::vector<uint8_t>& src, uint32_t sw, uint32_t sh,
               SpriteRect s, SpriteRect d,
               const std::vector<uint8_t>& crop, std::vector<uint8_t>& placed)
    {
        if (((sw | sh | width | height) & 3) ||
            sw == 0 || sh == 0 || width == 0 || height == 0 ||
            s.w == 0 || s.h == 0 || d.w == 0 || d.h == 0 ||
            s.x >= sw || s.y >= sh || s.w > sw - s.x || s.h > sh - s.y ||
            d.x >= width || d.y >= height || d.w > width - d.x || d.h > height - d.y ||
            src.size() < size_t(sw) * sh || crop.size() < size_t(s.w) * s.h * 4)
            return false;

        const bool exactDim = (s.w == d.w && s.h == d.h);
        if (!exactDim)
        {
            const bool nearW = (s.w <= d.w + 1u) && (d.w <= s.w + 1u);
            const bool nearH = (s.h <= d.h + 1u) && (d.h <= s.h + 1u);
            if (!nearW || !nearH) return false;

            // Only pad/crop a 1 px dimension mismatch when the trailing edge is
            // transparent (< 8, matching BleedTransparentRgb), so opaque tiles/panels
            // never get a 1 px transparent gap or lose visible edge pixels.
            if (s.w != d.w)
            {
                const uint32_t edgeX = s.w - 1;
                for (uint32_t y = 0; y < s.h; ++y)
                    if (crop[(size_t(y) * s.w + edgeX) * 4 + 3] >= 8) return false;
            }
            if (s.h != d.h)
            {
                const uint32_t edgeY = s.h - 1;
                const uint8_t* row = crop.data() + size_t(edgeY) * s.w * 4;
                for (uint32_t x = 0; x < s.w; ++x)
                    if (row[size_t(x) * 4 + 3] >= 8) return false;
            }
        }

        const uint32_t copyW = std::min(s.w, d.w);
        const uint32_t copyH = std::min(s.h, d.h);
        if (exactDim)
        {
            placed = crop;
        }
        else
        {
            placed.assign(size_t(d.w) * d.h * 4, 0);
            for (uint32_t y = 0; y < copyH; ++y)
                std::memcpy(placed.data() + size_t(y) * d.w * 4,
                            crop.data() + size_t(y) * s.w * 4,
                            size_t(copyW) * 4);
        }

        // Preserve complete interior native BC3 blocks when 4x4 grids align exactly.
        if ((((s.x ^ d.x) | (s.y ^ d.y)) & 3u) == 0)
        {
            const uint32_t x0 = (d.x + 3u) & ~3u;
            const uint32_t y0 = (d.y + 3u) & ~3u;
            const uint32_t x1 = (d.x + copyW) & ~3u;
            const uint32_t y1 = (d.y + copyH) & ~3u;
            if (x0 < x1 && y0 < y1)
            {
                if (keep.empty())
                {
                    bytes.resize(size_t(width) * height);
                    keep.resize(bytes.size() / 16);
                }
                const uint32_t sbw = sw / 4;
                const uint32_t dbw = width / 4;
                const uint32_t sx = s.x + (x0 - d.x);
                const size_t count = (x1 - x0) / 4;
                for (uint32_t y = y0; y < y1; y += 4)
                {
                    const uint32_t sy = s.y + (y - d.y);
                    const size_t from = size_t(sy / 4) * sbw + sx / 4;
                    const size_t to = size_t(y / 4) * dbw + x0 / 4;
                    std::memcpy(bytes.data() + to * 16, src.data() + from * 16, count * 16);
                    std::memset(keep.data() + to, 1, count);
                }
            }
        }
        return true;
    }
};
} // namespace peggle2::ps4
