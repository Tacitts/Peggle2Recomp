// Native C++ PTX/BC3 texture utilities: PS4 GNM untiling, BC3 decode/encode,
// premultiplied-alpha Lanczos-3 resampling, and transparent-pixel color bleeding.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace peggle2::ps4
{

// Untile PS4 GNM 8x8-block Morton BC3 texture into linear row-major BC3 blocks.
bool UntilePs4Bc3(const uint8_t* src, size_t srcLen, uint32_t w, uint32_t h, std::vector<uint8_t>& outBlocks);

// Decode linear row-major BC3 blocks ((w/4)*(h/4)*16 bytes) to RGBA8 (w*h*4 bytes).
void DecodeBc3(const uint8_t* blocks, uint32_t w, uint32_t h, std::vector<uint8_t>& outRgba);

// Encode RGBA8 (w*h*4 bytes, w and h multiples of 4) to linear row-major BC3 blocks.
// Optional mask has one byte per block. Nonzero entries keep the corresponding
// already populated 16 bytes in outBlocks, without another lossy encode.
void EncodeBc3(const uint8_t* rgba, uint32_t w, uint32_t h, std::vector<uint8_t>& outBlocks,
               const uint8_t* keepBlocks = nullptr);

// Premultiplied-alpha separable Lanczos-3 resize from (sw, sh) to (dw, dh).
void ResizePremulLanczos(const uint8_t* srcRgba, uint32_t sw, uint32_t sh,
                         uint32_t dw, uint32_t dh, std::vector<uint8_t>& outRgba);

// Fast bilinear RGBA8 resize (used for PSNR twin matching).
void ResizeBilinear(const uint8_t* srcRgba, uint32_t sw, uint32_t sh,
                    uint32_t dw, uint32_t dh, std::vector<uint8_t>& outRgba);

// Propagate RGB from nearby opaque pixels into transparent pixels (alpha < threshold)
// to prevent dark/colored fringes during GPU bilinear filtering.
void BleedTransparentRgb(uint8_t* rgba, uint32_t w, uint32_t h, uint8_t alphaThreshold = 8, int passes = 4);

// Compute PSNR (dB) between two RGBA8 images of identical dimensions (w x h).
float ComputePsnrRgba(const uint8_t* a, const uint8_t* b, uint32_t w, uint32_t h);

} // namespace peggle2::ps4
