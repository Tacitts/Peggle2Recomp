// Peggle 2: HD atlas pack reader ('P2HD' v1 format, adapted from ChanseyIsTheBest/peggle2-nx, GPL-3.0).
//
// Each entry maps the XXH3-64 hash of an Xbox 360 720p DXT5 atlas to a 1.5x BC3 atlas with the
// identical sprite UV layout, stored in LZ4-compressed chunks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct GuestTextureInfo;

namespace peggle2::hd
{

struct Entry
{
    uint64_t key;      // XXH3-64 of the raw Xbox 360 guest texture bytes
    uint64_t offset;   // offset of its chunk size table in the pack file
    uint64_t hash;     // XXH3-64 of the uncompressed HD BC3 bytes
    uint32_t raw_bytes;
    uint32_t chunks;
    uint16_t guest_width, guest_height, hd_width, hd_height;
};
static_assert(sizeof(Entry) == 40);

struct AsyncResult
{
    uint64_t token = 0;
    uint32_t hdWidth = 0, hdHeight = 0;
    std::shared_ptr<const std::vector<uint8_t>> bc3; // null/empty if no HD match in pack
};

// True when HD textures are enabled in settings and a valid peggle2_hd.pack is open.
bool Wanted();

// Look up the HD atlas matching a guest texture's raw XXH3-64 hash and dimensions.
const Entry* Find(uint64_t key, uint32_t guestWidth, uint32_t guestHeight);

// Compute the XXH3-64 key of raw guest texture bytes.
uint64_t HashBytes(const uint8_t* data, size_t bytes);

// Read and decompress an HD BC3 atlas into `out` (`bytes` must equal `entry.raw_bytes`).
bool Read(const Entry& entry, uint8_t* out, size_t bytes);

// Queue a zero-copy background HD hash + LZ4 decode (owner keeps rawPtr alive).
bool RequestAsync(uint64_t token, uint32_t guestWidth, uint32_t guestHeight,
                  std::shared_ptr<const void> owner, const uint8_t* rawPtr, size_t rawBytes);

// Queue a background HD untile + hash + LZ4 decode from a raw guest texture snapshot
// (avoids allocating and untiling multi-MB atlases on the render thread).
bool RequestAsyncGuest(uint64_t token, const GuestTextureInfo& info,
                       std::shared_ptr<const void> owner, const uint8_t* snapPtr, size_t snapBytes);

// Queue a background HD hash + LZ4 decode with an owned linear BC3 buffer.
bool RequestAsyncOwned(uint64_t token, uint32_t guestWidth, uint32_t guestHeight,
                       std::vector<uint8_t>&& linearBc3);

// Non-blocking poll for one completed background HD result.
bool PollAsync(AsyncResult& out);

// Cancel all pending/ready background requests (e.g., on reset).
void CancelAllAsync();

// Re-scan disk for peggle2_hd.pack (called after the in-app installer creates one).
void Reset();

// True if peggle2_hd.pack currently exists on disk.
bool PackExists();

// Installed HD pack was built against a different DLC installation.
bool SourceMismatch();

} // namespace peggle2::hd
