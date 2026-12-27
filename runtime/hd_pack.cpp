// Peggle 2: HD atlas pack reader ('P2HD' v1 format, adapted from ChanseyIsTheBest/peggle2-nx, GPL-3.0).
#include "hd_pack.h"
#include "ps4/hd_source.h"
#include "runtime.h"
#include "settings.h"
#include "xenos.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "platform.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace peggle2::hd
{
namespace
{

constexpr uint32_t kMagic = 0x44483250u; // 'P2HD'
constexpr uint32_t kVersion = 1;

std::mutex g_lock;
std::FILE* g_file = nullptr;
bool g_tried = false;
std::atomic<bool> g_openTried{ false };
std::atomic<bool> g_packAvailable{ false };
enum class PackStatus { Unknown, Missing, Installed, Mismatch };
std::atomic<PackStatus> g_packStatus{ PackStatus::Unknown };
uint32_t g_chunk = 0;
std::vector<Entry> g_entries;
std::vector<uint32_t> g_sizes;
std::vector<uint8_t> g_packed;
uint64_t g_reads = 0, g_bytes = 0, g_ns = 0;
uint64_t g_ramHits = 0, g_misses = 0;

struct AsyncJob
{
    uint64_t token = 0;
    uint64_t generation = 0;
    uint32_t guestWidth = 0, guestHeight = 0;
    bool needUntile = false;
    GuestTextureInfo guestInfo{};
    std::shared_ptr<const void> owner;
    const uint8_t* rawPtr = nullptr;
    size_t rawBytes = 0;
    std::vector<uint8_t> owned;
};

struct RamCacheEntry
{
    uint32_t hdWidth = 0, hdHeight = 0;
    std::shared_ptr<const std::vector<uint8_t>> bc3;
    uint64_t stamp = 0;
};

#if defined(__APPLE__)
// Apple Silicon Unified Memory shares CPU RAM and GPU VRAM; keep the CPU LRU modest.
constexpr size_t kMaxRamCacheBytes = 32u << 20;  // 32 MiB decoded BC3 LRU cache
#else
constexpr size_t kMaxRamCacheBytes = 64u << 20;  // 64 MiB decoded BC3 LRU cache
#endif
std::mutex g_asyncLock;
std::condition_variable g_asyncCv;
std::deque<AsyncJob> g_pending;
std::deque<AsyncResult> g_ready;
uint64_t g_generation = 1;
bool g_workerStarted = false;
bool g_workerStop = false;
std::thread g_worker;

std::unordered_map<uint64_t, RamCacheEntry> g_ramCache;
size_t g_ramCacheBytes = 0;
uint64_t g_ramClock = 0;

struct WorkerGuard
{
    ~WorkerGuard()
    {
        {
            std::lock_guard<std::mutex> lk(g_asyncLock);
            g_workerStop = true;
        }
        g_asyncCv.notify_all();
        if (g_worker.joinable()) g_worker.join();
    }
} g_workerGuard;

std::filesystem::path FindPackPath()
{
    if (const char* env = std::getenv("PEGGLE2_HD_PACK"); env && env[0])
    {
        std::filesystem::path p(env);
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    const std::filesystem::path candidates[] = {
        (g_gameDir.empty() ? PortDir() / "game" : g_gameDir) / "hd_textures" / "peggle2_hd.pack",
        PortDir() / "hd_textures" / "peggle2_hd.pack",
        PortDir() / "peggle2_hd.pack",
    };
    for (const auto& p : candidates)
    {
        if (p.empty()) continue;
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    return {};
}

// The launcher queries this every frame. Reset invalidates it after either build.
PackStatus InstalledPackStatus()
{
    const auto cached = g_packStatus.load();
    if (cached != PackStatus::Unknown) return cached;
    std::lock_guard<std::mutex> lock(g_lock);
    const auto pack = FindPackPath();
    const auto game = g_gameDir.empty() ? PortDir() / "game" : g_gameDir;
    const auto mod = game / "mods" / "magical_masters" / "main.rsb";
    const auto status = pack.empty() ? PackStatus::Missing :
        (peggle2::ps4::HdSourceMismatch(pack, mod) ? PackStatus::Mismatch : PackStatus::Installed);
    g_packStatus.store(status);
    return status;
}

void CloseLocked(const char* why)
{
    if (g_file) std::fclose(g_file);
    g_file = nullptr;
    g_packAvailable.store(false, std::memory_order_release);
    g_entries.clear();
    if (why) Log("[hd] HD atlas pack closed for this session: %s", why);
}

void OpenLocked()
{
    g_tried = true;
    auto path = FindPackPath();
    if (path.empty())
    {
        g_packAvailable.store(false, std::memory_order_release);
        g_openTried.store(true, std::memory_order_release);
        return;
    }
    g_file = peggle2::plat::Fopen(path, "rb");
    if (!g_file)
    {
        g_packAvailable.store(false, std::memory_order_release);
        g_openTried.store(true, std::memory_order_release);
        return;
    }
    uint32_t header[4] = {};
    if (std::fread(header, sizeof(header), 1, g_file) != 1 || header[0] != kMagic || header[1] != kVersion ||
        header[2] == 0 || header[2] > 65536 || header[3] < 4096 || header[3] > (16u << 20))
    {
        CloseLocked("not a valid P2HD v1 pack");
        g_openTried.store(true, std::memory_order_release);
        return;
    }
    g_chunk = header[3];
    g_entries.resize(header[2]);
    if (std::fread(g_entries.data(), sizeof(Entry), g_entries.size(), g_file) != g_entries.size())
    {
        CloseLocked("truncated index");
        g_openTried.store(true, std::memory_order_release);
        return;
    }
    uint64_t rawTotal = 0;
    for (size_t i = 0; i < g_entries.size(); ++i)
    {
        const Entry& e = g_entries[i];
        if ((i && g_entries[i - 1].key >= e.key) ||
            e.hd_width == 0 || e.hd_height == 0 || e.hd_width > 16384 || e.hd_height > 16384 ||
            e.guest_width == 0 || e.guest_height == 0 ||
            e.raw_bytes != uint32_t(e.hd_width / 4) * (e.hd_height / 4) * 16 ||
            e.chunks != (e.raw_bytes + g_chunk - 1) / g_chunk ||
            (e.hd_width & 3) || (e.hd_height & 3))
        {
            CloseLocked("invalid index entry");
            g_openTried.store(true, std::memory_order_release);
            return;
        }
        rawTotal += e.raw_bytes;
    }
    g_packAvailable.store(true, std::memory_order_release);
    g_openTried.store(true, std::memory_order_release);
    Log("[hd] loaded %s (%zu atlases, %.0f MB BC3)", path.string().c_str(), g_entries.size(),
        double(rawTotal) / 1048576.0);
}

// Bounds-checked LZ4 raw block decoder. Returns bytes written or -1.
int64_t Lz4Decode(const uint8_t* in, size_t inSize, uint8_t* out, size_t outSize)
{
    const uint8_t* ip = in;
    const uint8_t* const iend = in + inSize;
    uint8_t* op = out;
    uint8_t* const oend = out + outSize;
    while (ip < iend)
    {
        const uint32_t token = *ip++;
        size_t literals = token >> 4;
        if (literals == 15)
        {
            uint8_t b;
            do
            {
                if (ip >= iend) return -1;
                b = *ip++;
                literals += b;
            } while (b == 255);
        }
        if (literals > size_t(iend - ip) || literals > size_t(oend - op)) return -1;
        std::memcpy(op, ip, literals);
        ip += literals;
        op += literals;
        if (ip >= iend) break;
        if (iend - ip < 2) return -1;
        const size_t offset = size_t(ip[0]) | (size_t(ip[1]) << 8);
        ip += 2;
        if (offset == 0 || offset > size_t(op - out)) return -1;
        size_t match = token & 15;
        if (match == 15)
        {
            uint8_t b;
            do
            {
                if (ip >= iend) return -1;
                b = *ip++;
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (match > size_t(oend - op)) return -1;
        const uint8_t* const from = op - offset;
        while (match)
        {
            const size_t run = std::min(match, size_t(op - from));
            std::memcpy(op, from, run);
            op += run;
            match -= run;
        }
    }
    return op - out;
}

} // namespace

uint64_t HashBytes(const uint8_t* data, size_t bytes)
{
    return XXH3_64bits(data, bytes);
}

bool PackExists()
{
    return InstalledPackStatus() != PackStatus::Missing;
}

bool SourceMismatch()
{
    return InstalledPackStatus() == PackStatus::Mismatch;
}

void Reset()
{
    CancelAllAsync();
    std::lock_guard<std::mutex> g(g_lock);
    CloseLocked(nullptr);
    g_tried = false;
    g_openTried.store(false, std::memory_order_release);
    g_packStatus.store(PackStatus::Unknown);
    g_ramCache.clear();
    g_ramCacheBytes = 0;
}

bool ReadLocked(const Entry& entry, uint8_t* out, size_t bytes)
{
    if (!g_file || bytes != entry.raw_bytes) return false;
    auto started = std::chrono::steady_clock::now();
    g_sizes.resize(entry.chunks);
    if (peggle2::plat::Fseek64(g_file, int64_t(entry.offset), SEEK_SET) != 0 ||
        std::fread(g_sizes.data(), 4, entry.chunks, g_file) != entry.chunks)
    {
        CloseLocked("failed reading chunk table");
        return false;
    }
    uint64_t packed = 0;
    for (uint32_t i = 0; i < entry.chunks; ++i)
    {
        const uint32_t want = std::min<uint32_t>(g_chunk, entry.raw_bytes - i * g_chunk);
        if (g_sizes[i] == 0 || g_sizes[i] > want)
        {
            CloseLocked("invalid chunk size");
            return false;
        }
        packed += g_sizes[i];
    }
    g_packed.resize(size_t(packed));
    if (std::fread(g_packed.data(), 1, g_packed.size(), g_file) != g_packed.size())
    {
        CloseLocked("truncated chunk data");
        return false;
    }
    const uint8_t* in = g_packed.data();
    for (uint32_t i = 0; i < entry.chunks; ++i)
    {
        const uint32_t want = std::min<uint32_t>(g_chunk, entry.raw_bytes - i * g_chunk);
        uint8_t* const to = out + size_t(i) * g_chunk;
        if (g_sizes[i] == want)
            std::memcpy(to, in, want);
        else if (Lz4Decode(in, g_sizes[i], to, want) != int64_t(want))
        {
            CloseLocked("LZ4 decode failed");
            return false;
        }
        in += g_sizes[i];
    }
    const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - started).count());
    ++g_reads;
    g_bytes += bytes;
    g_ns += ns;
    if (g_reads <= 8 || (g_reads & 31) == 0)
    {
        Log("[hd] swapped %ux%u -> %ux%u (%.1f ms bg; %llu disk, %llu ram, %llu miss; %.0f MB)",
            entry.guest_width, entry.guest_height, entry.hd_width, entry.hd_height,
            double(ns) / 1e6, (unsigned long long)g_reads, (unsigned long long)g_ramHits,
            (unsigned long long)g_misses, double(g_bytes) / 1048576.0);
    }
    return true;
}

void WorkerLoop()
{
    peggle2::plat::SetCurrentThreadBelowNormal();
    std::vector<uint8_t> untileScratch;
    while (true)
    {
        AsyncJob job;
        {
            std::unique_lock<std::mutex> lk(g_asyncLock);
            if (g_pending.empty() && !untileScratch.empty())
                std::vector<uint8_t>().swap(untileScratch);
            g_asyncCv.wait(lk, [] { return g_workerStop || !g_pending.empty(); });
            if (g_workerStop) return;
            job = std::move(g_pending.front());
            g_pending.pop_front();
        }

        uint64_t key = 0;
        bool haveKey = false;
        if (job.needUntile)
        {
            const uint32_t rowBytes = (job.guestInfo.width / 4) * 16;
            const size_t rawBytes = size_t(rowBytes) * (job.guestInfo.height / 4);
            if (rawBytes > 0 && job.rawPtr && job.rawBytes > 0)
            {
                if (untileScratch.size() < rawBytes) untileScratch.resize(rawBytes);
                if (CopyGuestDxtBlocks(job.guestInfo, untileScratch.data(), rowBytes, job.rawPtr, job.rawBytes))
                {
                    key = XXH3_64bits(untileScratch.data(), rawBytes);
                    haveKey = true;
                }
            }
        }
        else
        {
            const uint8_t* ptr = job.owned.empty() ? job.rawPtr : job.owned.data();
            const size_t bytes = job.owned.empty() ? job.rawBytes : job.owned.size();
            if (ptr && bytes > 0)
            {
                key = XXH3_64bits(ptr, bytes);
                haveKey = true;
            }
        }
        // Release guest memory reference immediately after hashing.
        job.owner.reset();
        job.owned.clear();
        job.owned.shrink_to_fit();

        AsyncResult res;
        res.token = job.token;

        if (haveKey)
        {
            std::lock_guard<std::mutex> g(g_lock);
            if (g_file)
            {
                auto it = std::lower_bound(g_entries.begin(), g_entries.end(), key,
                                           [](const Entry& e, uint64_t k) { return e.key < k; });
                if (it != g_entries.end() && it->key == key &&
                    it->guest_width == job.guestWidth && it->guest_height == job.guestHeight)
                {
                    if (auto rit = g_ramCache.find(key); rit != g_ramCache.end())
                    {
                        rit->second.stamp = ++g_ramClock;
                        res.hdWidth = rit->second.hdWidth;
                        res.hdHeight = rit->second.hdHeight;
                        res.bc3 = rit->second.bc3; // zero-copy shared_ptr ref bump
                        ++g_ramHits;
                    }
                    else
                    {
                        auto buf = std::make_shared<std::vector<uint8_t>>(it->raw_bytes);
                        if (ReadLocked(*it, buf->data(), buf->size()))
                        {
                            res.hdWidth = it->hd_width;
                            res.hdHeight = it->hd_height;
                            res.bc3 = buf;

                            const size_t need = buf->size();
                            if (need <= kMaxRamCacheBytes)
                            {
                                while (g_ramCacheBytes + need > kMaxRamCacheBytes && !g_ramCache.empty())
                                {
                                    auto oldest = g_ramCache.begin();
                                    for (auto ci = g_ramCache.begin(); ci != g_ramCache.end(); ++ci)
                                        if (ci->second.stamp < oldest->second.stamp) oldest = ci;
                                    g_ramCacheBytes -= oldest->second.bc3 ? oldest->second.bc3->size() : 0;
                                    g_ramCache.erase(oldest);
                                }
                                g_ramCache[key] = RamCacheEntry{ it->hd_width, it->hd_height, std::move(buf), ++g_ramClock };
                                g_ramCacheBytes += need;
                            }
                        }
                    }
                }
                else
                {
                    ++g_misses;
                }
            }
        }

        // Always deliver a result (empty bc3 on miss) so the caller releases its pending token entry.
        {
            std::lock_guard<std::mutex> lk(g_asyncLock);
            if (!g_workerStop && job.generation == g_generation)
                g_ready.push_back(std::move(res));
        }
    }
}

void EnsureWorkerLocked()
{
    if (!g_workerStarted)
    {
        g_workerStarted = true;
        g_worker = std::thread(WorkerLoop);
    }
}

bool RequestAsync(uint64_t token, uint32_t guestWidth, uint32_t guestHeight,
                  std::shared_ptr<const void> owner, const uint8_t* rawPtr, size_t rawBytes)
{
    if (!rawPtr || !rawBytes) return false;
    {
        std::lock_guard<std::mutex> lk(g_asyncLock);
        if (g_workerStop) return false;
        EnsureWorkerLocked();
        if (g_pending.size() >= 512) return false;
        g_pending.push_back({ token, g_generation, guestWidth, guestHeight, false, {}, std::move(owner), rawPtr, rawBytes, {} });
    }
    g_asyncCv.notify_one();
    return true;
}

bool RequestAsyncGuest(uint64_t token, const GuestTextureInfo& info,
                       std::shared_ptr<const void> owner, const uint8_t* snapPtr, size_t snapBytes)
{
    if (!snapPtr || !snapBytes) return false;
    {
        std::lock_guard<std::mutex> lk(g_asyncLock);
        if (g_workerStop) return false;
        EnsureWorkerLocked();
        if (g_pending.size() >= 512) return false;
        g_pending.push_back({ token, g_generation, info.width, info.height, true, info, std::move(owner), snapPtr, snapBytes, {} });
    }
    g_asyncCv.notify_one();
    return true;
}

bool RequestAsyncOwned(uint64_t token, uint32_t guestWidth, uint32_t guestHeight,
                       std::vector<uint8_t>&& linearBc3)
{
    if (linearBc3.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(g_asyncLock);
        if (g_workerStop) return false;
        EnsureWorkerLocked();
        if (g_pending.size() >= 512) return false;
        g_pending.push_back({ token, g_generation, guestWidth, guestHeight, false, {}, {}, nullptr, 0, std::move(linearBc3) });
    }
    g_asyncCv.notify_one();
    return true;
}

bool PollAsync(AsyncResult& out)
{
    std::lock_guard<std::mutex> lk(g_asyncLock);
    if (g_ready.empty()) return false;
    out = std::move(g_ready.front());
    g_ready.pop_front();
    return true;
}

void CancelAllAsync()
{
    std::lock_guard<std::mutex> lk(g_asyncLock);
    ++g_generation;
    g_pending.clear();
    g_ready.clear();
}

bool Wanted()
{
    if (!GetSettings().hdTextures) return false;
    // Lock-free fast path so the render thread never stalls behind WorkerLoop's disk/LZ4 I/O.
    if (g_openTried.load(std::memory_order_acquire))
        return g_packAvailable.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_tried) OpenLocked();
    return g_packAvailable.load(std::memory_order_relaxed);
}

const Entry* Find(uint64_t key, uint32_t guestWidth, uint32_t guestHeight)
{
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_file) return nullptr;
    auto it = std::lower_bound(g_entries.begin(), g_entries.end(), key,
                               [](const Entry& e, uint64_t k) { return e.key < k; });
    if (it == g_entries.end() || it->key != key ||
        it->guest_width != guestWidth || it->guest_height != guestHeight)
        return nullptr;
    return &*it;
}

bool Read(const Entry& entry, uint8_t* out, size_t bytes)
{
    std::lock_guard<std::mutex> g(g_lock);
    return ReadLocked(entry, out, bytes);
}

} // namespace peggle2::hd
