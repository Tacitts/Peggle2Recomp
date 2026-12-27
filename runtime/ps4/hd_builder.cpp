// Native multi-threaded C++ 1080p HD atlas pack builder ('P2HD' v1 format).
// Adapted in part from ChanseyIsTheBest/peggle2-nx tools/hd/build_hd_pack.py (GPL-3.0).
#include "ps4/hd_builder.h"
#include "ps4/hd_blocks.h"
#include "ps4/ptx.h"
#include "ps4/rsb.h"
#include "ps4/rton.h"
#include "hd_pack.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "platform.h"

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace peggle2::ps4
{
namespace
{

constexpr uint32_t kPackMagic = 0x44483250u; // 'P2HD'
constexpr uint32_t kPackVersion = 1;
constexpr uint32_t kChunkSize = 256u * 1024u;

std::string UpperAscii(std::string s)
{
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string AtlasNameFromParent(const std::string& parent)
{
    std::string u = UpperAscii(parent);
    const std::string prefix = "ATLASIMAGE_ATLAS_";
    if (u.rfind(prefix, 0) == 0) return u.substr(prefix.size());
    return u;
}

// Fast raw LZ4 block compressor with L1-resident hash table, 8-byte match extension,
// and standard skip-step acceleration (compatible with hd_pack.cpp's Lz4Decode).
// Returns compressed size, or 0 if incompressible (caller stores raw chunk).
size_t Lz4CompressBlock(const uint8_t* src, size_t srcSize, std::vector<uint8_t>& dst)
{
    if (srcSize < 16) return 0;
    if (dst.size() < srcSize + 64) dst.resize(srcSize + 64);

    constexpr int kHashBits = 12; // 4096 x 4B = 16 KiB — fits in L1 cache and supports 256 KiB chunks
    constexpr int kHashSize = 1 << kHashBits;
    uint32_t table[kHashSize];
    std::memset(table, 0xFF, sizeof(table));

    auto readU32 = [](const uint8_t* p) -> uint32_t {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    };

    uint8_t* const obase = dst.data();
    uint8_t* op = obase;
    uint8_t* const oend = obase + srcSize;

    auto writeLen = [&](size_t len) -> bool {
        while (len >= 255)
        {
            if (op >= oend) return false;
            *op++ = 255;
            len -= 255;
        }
        if (op >= oend) return false;
        *op++ = uint8_t(len);
        return true;
    };

    size_t anchor = 0;
    size_t ip = 0;
    const size_t limit = srcSize - 12;
    const size_t matchLimit = srcSize - 5;
    size_t searchMatchNb = 1u << 6;

    while (ip < limit)
    {
        const uint32_t cur4 = readU32(src + ip);
        const uint32_t h = (cur4 * 2654435761u) >> (32 - kHashBits);
        const uint32_t ref = table[h];
        table[h] = uint32_t(ip);

        if (ref != 0xFFFFFFFFu && ip > ref && (ip - ref) <= 65535 && readU32(src + ref) == cur4)
        {
            size_t matchLen = 4;
            while (ip + matchLen + 8 <= matchLimit)
            {
                uint64_t a, b;
                std::memcpy(&a, src + ref + matchLen, 8);
                std::memcpy(&b, src + ip + matchLen, 8);
                if (a != b) break;
                matchLen += 8;
            }
            while (ip + matchLen < matchLimit && src[ref + matchLen] == src[ip + matchLen])
                ++matchLen;

            const size_t litLen = ip - anchor;
            const size_t mlCode = matchLen - 4;
            if (op + 1 + litLen + 2 + (litLen / 255) + (mlCode / 255) + 4 >= oend)
                return 0;

            *op++ = uint8_t((std::min<size_t>(litLen, 15) << 4) | std::min<size_t>(mlCode, 15));
            if (litLen >= 15 && !writeLen(litLen - 15)) return 0;
            if (litLen)
            {
                std::memcpy(op, src + anchor, litLen);
                op += litLen;
            }

            const uint16_t off = uint16_t(ip - ref);
            op[0] = uint8_t(off & 0xFF);
            op[1] = uint8_t(off >> 8);
            op += 2;
            if (mlCode >= 15 && !writeLen(mlCode - 15)) return 0;

            ip += matchLen;
            anchor = ip;
            searchMatchNb = 1u << 6;
            continue;
        }
        ip += (searchMatchNb++ >> 6);
    }

    // Last literals
    const size_t litLen = srcSize - anchor;
    if (op + 1 + litLen + (litLen / 255) + 2 >= oend) return 0;
    *op++ = uint8_t(std::min<size_t>(litLen, 15) << 4);
    if (litLen >= 15 && !writeLen(litLen - 15)) return 0;
    if (litLen)
    {
        std::memcpy(op, src + anchor, litLen);
        op += litLen;
    }
    const size_t outSize = size_t(op - obase);
    return outSize < srcSize ? outSize : 0;
}

struct Ps4SpriteRef
{
    std::string group;
    std::string atlas;
    uint32_t ax = 0, ay = 0, aw = 0, ah = 0;
};

struct X360SpriteJob
{
    std::string id;
    uint32_t ax = 0, ay = 0, aw = 0, ah = 0;
    std::vector<Ps4SpriteRef> twins;
};

struct GroupJob
{
    std::string groupName;
    std::unordered_map<std::string, std::vector<X360SpriteJob>> spritesByAtlas;
};

void CropRgba(const uint8_t* src, uint32_t sw, uint32_t sh,
              uint32_t x, uint32_t y, uint32_t w, uint32_t h,
              std::vector<uint8_t>& out)
{
    out.assign(size_t(w) * h * 4, 0);
    for (uint32_t r = 0; r < h && (y + r) < sh; ++r)
    {
        uint32_t copyW = std::min(w, sw > x ? sw - x : 0u);
        if (copyW > 0)
            std::memcpy(out.data() + size_t(r) * w * 4,
                        src + (size_t(y + r) * sw + x) * 4,
                        size_t(copyW) * 4);
    }
}

void BlitWithExtrusion(uint8_t* dst, uint32_t dw, uint32_t dh,
                       const uint8_t* src, uint32_t sw, uint32_t sh,
                       int dx, int dy)
{
    // Main sprite rectangle
    for (uint32_t r = 0; r < sh; ++r)
    {
        int ty = dy + int(r);
        if (ty < 0 || ty >= int(dh)) continue;
        for (uint32_t c = 0; c < sw; ++c)
        {
            int tx = dx + int(c);
            if (tx < 0 || tx >= int(dw)) continue;
            std::memcpy(dst + (size_t(ty) * dw + tx) * 4, src + (size_t(r) * sw + c) * 4, 4);
        }
    }
    // 1-pixel edge extrusion ring (prevents atlas UV seam bleeding)
    auto setClamp = [&](int tx, int ty, int sx, int sy) {
        if (tx < 0 || tx >= int(dw) || ty < 0 || ty >= int(dh)) return;
        sx = std::clamp(sx, 0, int(sw) - 1);
        sy = std::clamp(sy, 0, int(sh) - 1);
        std::memcpy(dst + (size_t(ty) * dw + tx) * 4, src + (size_t(sy) * sw + sx) * 4, 4);
    };
    for (int c = -1; c <= int(sw); ++c)
    {
        setClamp(dx + c, dy - 1, c, 0);
        setClamp(dx + c, dy + int(sh), c, int(sh) - 1);
    }
    for (int r = 0; r < int(sh); ++r)
    {
        setClamp(dx - 1, dy + r, 0, r);
        setClamp(dx + int(sw), dy + r, int(sw) - 1, r);
    }
}

struct DecodedAtlas
{
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba, bc3;
    size_t Bytes() const { return rgba.size() + bc3.size(); }
};

bool LoadRsbTextures(const RsbArchive& rsb, const std::string& groupName,
                     std::unordered_map<std::string, std::tuple<std::vector<uint8_t>, uint32_t, uint32_t>>& out)
{
    const RsgRecord* g = rsb.FindGroup(groupName);
    if (!g || g->part1_size == 0) return false;
    std::vector<PacketFileEntry> files;
    std::vector<uint8_t> part1;
    if (!rsb.ReadPacketFiles(*g, files) || !rsb.ReadPart(*g, 1, part1)) return false;
    for (const auto& e : files)
    {
        if (e.type != 1 || e.offset + e.size > part1.size()) continue;
        // Extract atlas name from path (e.g. "ATLASSES\FOO.PTX" -> "FOO")
        std::string u = UpperAscii(e.path);
        size_t slash = u.find_last_of("\\/");
        std::string base = (slash == std::string::npos) ? u : u.substr(slash + 1);
        if (auto dot = base.rfind('.'); dot != std::string::npos) base.resize(dot);
        std::vector<uint8_t> raw(part1.begin() + e.offset, part1.begin() + e.offset + e.size);
        out[base] = { std::move(raw), e.width, e.height };
    }
    return !out.empty();
}

} // namespace

bool BuildHdPack(const std::filesystem::path& x360RsbPath,
                 const std::filesystem::path& ps4RsbPath,
                 const std::filesystem::path& outPackPath,
                 const HdProgressCallback& progress,
                 const std::atomic<bool>* cancel,
                 HdBuildStats* outStats,
                 std::string& error)
{
    RsbArchive x360, ps4;
    if (!x360.Open(x360RsbPath, error)) { error = "Xbox 360 RSB: " + error; return false; }
    if (!ps4.Open(ps4RsbPath, error)) { error = "PS4 RSB: " + error; return false; }

    std::vector<uint8_t> mxRaw, mpRaw;
    if (!x360.ReadFile("__MANIFESTGROUP__", "PROPERTIES\\RESOURCES.RTON", mxRaw) ||
        !ps4.ReadFile("__MANIFESTGROUP__", "PROPERTIES\\RESOURCES.RTON", mpRaw))
    {
        error = "Could not read RESOURCES.RTON manifest from RSB archive.";
        return false;
    }

    RtonValue mx, mp;
    if (!DecodeRton(mxRaw.data(), mxRaw.size(), mx) || !DecodeRton(mpRaw.data(), mpRaw.size(), mp))
    {
        error = "Could not decode RESOURCES.RTON manifest.";
        return false;
    }

    // 1. Index all PS4 1080p sprites by sprite ID.
    std::unordered_map<std::string, std::vector<Ps4SpriteRef>> ps4Twins;
    if (const RtonValue* groups = mp.Get("groups"); groups && groups->kind == RtonValue::Kind::Arr)
    {
        for (const auto& g : groups->arrItems)
        {
            const RtonValue* res = g.Get("res");
            if (!res || res->AsStr() != "1080") continue;
            std::string gid = g.Get("id") ? g.Get("id")->AsStr() : "";
            const RtonValue* resources = g.Get("resources");
            if (!resources || resources->kind != RtonValue::Kind::Arr) continue;
            for (const auto& e : resources->arrItems)
            {
                const RtonValue* parent = e.Get("parent");
                const RtonValue* id = e.Get("id");
                if (!parent || !id) continue;
                Ps4SpriteRef ref;
                ref.group = gid;
                ref.atlas = AtlasNameFromParent(parent->AsStr());
                ref.ax = uint32_t(e.Get("ax") ? e.Get("ax")->AsInt() : 0);
                ref.ay = uint32_t(e.Get("ay") ? e.Get("ay")->AsInt() : 0);
                ref.aw = uint32_t(e.Get("aw") ? e.Get("aw")->AsInt() : 0);
                ref.ah = uint32_t(e.Get("ah") ? e.Get("ah")->AsInt() : 0);
                if (ref.aw > 0 && ref.ah > 0)
                    ps4Twins[id->AsStr()].push_back(std::move(ref));
            }
        }
    }

    // 2. Build one job per Xbox 360 720p group.
    std::vector<GroupJob> jobs;
    if (const RtonValue* groups = mx.Get("groups"); groups && groups->kind == RtonValue::Kind::Arr)
    {
        for (const auto& g : groups->arrItems)
        {
            const RtonValue* res = g.Get("res");
            if (!res || res->AsStr() != "720") continue;
            std::string gid = g.Get("id") ? g.Get("id")->AsStr() : "";
            if (gid.empty() || !x360.FindGroup(gid)) continue;
            GroupJob job;
            job.groupName = gid;
            if (const RtonValue* resources = g.Get("resources"); resources && resources->kind == RtonValue::Kind::Arr)
            {
                for (const auto& e : resources->arrItems)
                {
                    const RtonValue* parent = e.Get("parent");
                    const RtonValue* id = e.Get("id");
                    if (!parent || !id) continue;
                    X360SpriteJob sj;
                    sj.id = id->AsStr();
                    sj.ax = uint32_t(e.Get("ax") ? e.Get("ax")->AsInt() : 0);
                    sj.ay = uint32_t(e.Get("ay") ? e.Get("ay")->AsInt() : 0);
                    sj.aw = uint32_t(e.Get("aw") ? e.Get("aw")->AsInt() : 0);
                    sj.ah = uint32_t(e.Get("ah") ? e.Get("ah")->AsInt() : 0);
                    if (auto it = ps4Twins.find(sj.id); it != ps4Twins.end())
                        sj.twins = it->second;
                    if (sj.aw > 0 && sj.ah > 0)
                        job.spritesByAtlas[AtlasNameFromParent(parent->AsStr())].push_back(std::move(sj));
                }
            }
            jobs.push_back(std::move(job));
        }
    }

    if (jobs.empty())
    {
        error = "No 720p texture groups found in Xbox 360 main.rsb.";
        return false;
    }

    // 3. Open output P2HD temp file up front and stream compressed atlases directly to disk
    //    (saves ~1 GB of peak RAM compared to buffering every atlas in memory).
    uint32_t maxAtlases = 64;
    for (const auto& job : jobs)
        if (const RsgRecord* g = x360.FindGroup(job.groupName))
            maxAtlases += std::max<uint32_t>(1u, g->ptx_count);

    std::error_code ec;
    std::filesystem::create_directories(outPackPath.parent_path(), ec);
    auto tmpPath = outPackPath;
    tmpPath += L".tmp";
    std::FILE* out = peggle2::plat::Fopen(tmpPath, "wb");
    if (!out) { error = "Could not create peggle2_hd.pack."; return false; }

    const uint64_t dataStart = 16ull + uint64_t(maxAtlases) * sizeof(peggle2::hd::Entry);
    {
        std::vector<uint8_t> zeros(size_t(dataStart), 0);
        if (std::fwrite(zeros.data(), 1, zeros.size(), out) != zeros.size())
        {
            std::fclose(out);
            std::filesystem::remove(tmpPath, ec);
            error = "Write error while initializing peggle2_hd.pack.";
            return false;
        }
    }

    std::atomic<uint32_t> nextJob{ 0 };
    std::atomic<uint32_t> doneJobs{ 0 };
    std::atomic<bool> writeFailed{ false };
    std::mutex resultsLock;
    std::vector<peggle2::hd::Entry> index;
    index.reserve(maxAtlases);
    std::unordered_set<uint64_t> seenKeys;
    uint64_t curOff = dataStart;
    HdBuildStats stats{};

    const unsigned hc = std::thread::hardware_concurrency();
    const unsigned maxPolite = hc >= 4 ? std::min(hc - 2u, std::max(1u, (hc * 3u) / 4u))
                                       : std::max(1u, hc > 1u ? hc - 1u : 1u);
    const unsigned numThreads = std::max(1u, std::min<unsigned>(maxPolite, uint32_t(jobs.size())));

    auto worker = [&]() {
        peggle2::plat::SetCurrentThreadBelowNormal();

        // Two-level per-thread cache:
        // 1) rawGroupCache holds the last 2 loaded PS4 RSG groups' raw BC3 buffers (avoids re-inflating zlib!).
        // 2) LRU cache accounts for both decoded pixels and original linear blocks.
        using RawTexMap = std::unordered_map<std::string, std::tuple<std::vector<uint8_t>, uint32_t, uint32_t>>;
        struct RawGroupEntry { std::string grp; RawTexMap texs; uint64_t stamp = 0; };
        std::vector<RawGroupEntry> rawGroupCache;

        struct DecodedEntry { DecodedAtlas da; uint64_t stamp = 0; };
        constexpr size_t kMaxCacheBytes = 192u << 20;
        std::unordered_map<std::string, DecodedEntry> ps4Cache;
        size_t ps4CacheBytes = 0;
        uint64_t lruClock = 0;

        auto getRawGroup = [&](const std::string& grp) -> const RawTexMap* {
            for (auto& e : rawGroupCache)
            {
                if (e.grp == grp) { e.stamp = ++lruClock; return &e.texs; }
            }
            RawTexMap texs;
            if (!LoadRsbTextures(ps4, grp, texs)) return nullptr;
            if (rawGroupCache.size() >= 2)
            {
                auto oldest = std::min_element(rawGroupCache.begin(), rawGroupCache.end(),
                    [](const RawGroupEntry& a, const RawGroupEntry& b) { return a.stamp < b.stamp; });
                *oldest = { grp, std::move(texs), ++lruClock };
                return &oldest->texs;
            }
            rawGroupCache.push_back({ grp, std::move(texs), ++lruClock });
            return &rawGroupCache.back().texs;
        };

        auto getPs4Atlas = [&](const std::string& grp, const std::string& atlas) -> const DecodedAtlas* {
            std::string cacheKey = grp + "/" + atlas;
            if (auto it = ps4Cache.find(cacheKey); it != ps4Cache.end())
            {
                it->second.stamp = ++lruClock;
                return it->second.da.w ? &it->second.da : nullptr;
            }

            DecodedAtlas da;
            if (const RawTexMap* texs = getRawGroup(grp))
            {
                if (auto tit = texs->find(atlas); tit != texs->end())
                {
                    const auto& raw = std::get<0>(tit->second);
                    uint32_t w = std::get<1>(tit->second), h = std::get<2>(tit->second);
                    if (UntilePs4Bc3(raw.data(), raw.size(), w, h, da.bc3))
                    {
                        da.w = w; da.h = h;
                        DecodeBc3(da.bc3.data(), w, h, da.rgba);
                    }
                }
            }

            const size_t needed = da.Bytes();
            while (ps4CacheBytes + needed > kMaxCacheBytes && !ps4Cache.empty())
            {
                auto oldest = ps4Cache.begin();
                for (auto it = ps4Cache.begin(); it != ps4Cache.end(); ++it)
                    if (it->second.stamp < oldest->second.stamp) oldest = it;
                ps4CacheBytes -= oldest->second.da.Bytes();
                ps4Cache.erase(oldest);
            }
            ps4CacheBytes += needed;
            auto [ins, _] = ps4Cache.emplace(cacheKey, DecodedEntry{ std::move(da), ++lruClock });
            return ins->second.da.w ? &ins->second.da : nullptr;
        };

        while (true)
        {
            if (cancel && cancel->load(std::memory_order_relaxed)) return;
            uint32_t ji = nextJob.fetch_add(1, std::memory_order_relaxed);
            if (ji >= jobs.size()) break;
            const auto& job = jobs[ji];

            std::unordered_map<std::string, std::tuple<std::vector<uint8_t>, uint32_t, uint32_t>> xTexs;
            if (LoadRsbTextures(x360, job.groupName, xTexs))
            {
                for (const auto& kv : xTexs)
                {
                    if (cancel && cancel->load(std::memory_order_relaxed)) return;
                    const std::string& atlasName = kv.first;
                    const auto& raw = std::get<0>(kv.second);
                    const uint32_t w = std::get<1>(kv.second), h = std::get<2>(kv.second);
                    const size_t rawSize = size_t(w / 4) * (h / 4) * 16;
                    if (w == 0 || h == 0 || (w & 7) || (h & 7) || raw.size() < rawSize) continue;

                    const uint64_t key = XXH3_64bits(raw.data(), rawSize);
                    {
                        std::lock_guard<std::mutex> g(resultsLock);
                        if (!seenKeys.insert(key).second) continue;
                    }

                    std::vector<uint8_t> xRgba;
                    DecodeBc3(raw.data(), w, h, xRgba);

                    const uint32_t hw = (w * 3) / 2, hh = (h * 3) / 2;
                    HdBlocks native(hw, hh);
                    std::vector<uint8_t> hdRgba;
                    auto sit = job.spritesByAtlas.find(atlasName);
                    const bool hasSprites = (sit != job.spritesByAtlas.end() && !sit->second.empty());
                    // Fast bilinear fallback canvas when sprites will overwrite the atlas;
                    // full Lanczos-3 when no sprite table exists (or per-sprite for unmatched sprites).
                    if (hasSprites)
                        ResizeBilinear(xRgba.data(), w, h, hw, hh, hdRgba);
                    else
                        ResizePremulLanczos(xRgba.data(), w, h, hw, hh, hdRgba);

                    uint32_t replaced = 0, kept = 0;
                    if (hasSprites)
                    {
                        std::vector<uint8_t> xCrop, pCrop, pDown, pResized;
                        for (const auto& sp : sit->second)
                        {
                            const Ps4SpriteRef* bestRef = nullptr;
                            float bestPsnr = 18.0f;
                            const bool hasTwins = !sp.twins.empty();
                            if (hasTwins)
                            {
                                CropRgba(xRgba.data(), w, h, sp.ax, sp.ay, sp.aw, sp.ah, xCrop);
                                for (const auto& tw : sp.twins)
                                {
                                    const DecodedAtlas* pa = getPs4Atlas(tw.group, tw.atlas);
                                    if (!pa) continue;
                                    CropRgba(pa->rgba.data(), pa->w, pa->h, tw.ax, tw.ay, tw.aw, tw.ah, pCrop);
                                    ResizeBilinear(pCrop.data(), tw.aw, tw.ah, sp.aw, sp.ah, pDown);
                                    float psnr = ComputePsnrRgba(xCrop.data(), pDown.data(), sp.aw, sp.ah);
                                    if (psnr > bestPsnr)
                                    {
                                        bestPsnr = psnr;
                                        bestRef = &tw;
                                    }
                                }
                            }
                            uint32_t dx = (sp.ax * 3 + 1) / 2;
                            uint32_t dy = (sp.ay * 3 + 1) / 2;
                            uint32_t dw = std::max(1u, (sp.aw * 3 + 1) / 2);
                            uint32_t dh = std::max(1u, (sp.ah * 3 + 1) / 2);
                            const SpriteRect dest{dx, dy, dw, dh};
                            native.Invalidate(dest);
                            const DecodedAtlas* pa = bestRef ? getPs4Atlas(bestRef->group, bestRef->atlas) : nullptr;
                            if (pa)
                            {
                                CropRgba(pa->rgba.data(), pa->w, pa->h, bestRef->ax, bestRef->ay, bestRef->aw, bestRef->ah, pCrop);
                                const SpriteRect source{bestRef->ax, bestRef->ay, bestRef->aw, bestRef->ah};
                                if (!native.Place(pa->bc3, pa->w, pa->h, source, dest, pCrop, pResized))
                                    ResizePremulLanczos(pCrop.data(), source.w, source.h, dw, dh, pResized);
                                BlitWithExtrusion(hdRgba.data(), hw, hh, pResized.data(), dw, dh, int(dx), int(dy));
                                ++replaced;
                            }
                            else
                            {
                                if (!hasTwins)
                                    CropRgba(xRgba.data(), w, h, sp.ax, sp.ay, sp.aw, sp.ah, xCrop);
                                ResizePremulLanczos(xCrop.data(), sp.aw, sp.ah, dw, dh, pResized);
                                BlitWithExtrusion(hdRgba.data(), hw, hh, pResized.data(), dw, dh, int(dx), int(dy));
                                ++kept;
                            }
                        }
                    }

                    BleedTransparentRgb(hdRgba.data(), hw, hh, 8, 4);

                    auto& bc3 = native.bytes;
                    EncodeBc3(hdRgba.data(), hw, hh, bc3, native.Mask());

                    std::vector<uint32_t> chunkSizes;
                    std::vector<uint8_t> compressedChunks;
                    chunkSizes.reserve((bc3.size() + kChunkSize - 1) / kChunkSize);
                    compressedChunks.reserve(bc3.size());
                    std::vector<uint8_t> ztmp;
                    for (size_t off = 0; off < bc3.size(); off += kChunkSize)
                    {
                        size_t len = std::min<size_t>(kChunkSize, bc3.size() - off);
                        size_t zlen = Lz4CompressBlock(bc3.data() + off, len, ztmp);
                        if (zlen > 0 && zlen < len)
                        {
                            chunkSizes.push_back(uint32_t(zlen));
                            compressedChunks.insert(compressedChunks.end(), ztmp.begin(), ztmp.begin() + zlen);
                        }
                        else
                        {
                            chunkSizes.push_back(uint32_t(len));
                            compressedChunks.insert(compressedChunks.end(), bc3.data() + off, bc3.data() + off + len);
                        }
                    }

                    peggle2::hd::Entry e{};
                    e.key = key;
                    e.hash = XXH3_64bits(bc3.data(), bc3.size());
                    e.raw_bytes = uint32_t(bc3.size());
                    e.chunks = uint32_t(chunkSizes.size());
                    e.guest_width = uint16_t(w);
                    e.guest_height = uint16_t(h);
                    e.hd_width = uint16_t(hw);
                    e.hd_height = uint16_t(hh);

                    std::lock_guard<std::mutex> g(resultsLock);
                    if (writeFailed.load(std::memory_order_relaxed)) return;
                    if (index.size() >= maxAtlases) { writeFailed.store(true); return; }
                    e.offset = curOff;
                    if (std::fwrite(chunkSizes.data(), 4, chunkSizes.size(), out) != chunkSizes.size() ||
                        std::fwrite(compressedChunks.data(), 1, compressedChunks.size(), out) != compressedChunks.size())
                    {
                        writeFailed.store(true);
                        return;
                    }
                    curOff += uint64_t(chunkSizes.size()) * 4 + compressedChunks.size();
                    index.push_back(e);
                    stats.spritesReplaced += replaced;
                    stats.spritesKept += kept;
                }
            }

            uint32_t d = doneJobs.fetch_add(1, std::memory_order_relaxed) + 1;
            if (progress) progress(d, uint32_t(jobs.size()), job.groupName);
        }
    };

    std::vector<std::thread> threads;
    for (unsigned i = 0; i < numThreads; ++i) threads.emplace_back(worker);
    for (auto& t : threads) t.join();

    if (cancel && cancel->load(std::memory_order_relaxed))
    {
        std::fclose(out);
        std::filesystem::remove(tmpPath, ec);
        error = "Cancelled.";
        return false;
    }
    if (writeFailed.load())
    {
        std::fclose(out);
        std::filesystem::remove(tmpPath, ec);
        error = "Write error while streaming peggle2_hd.pack.";
        return false;
    }
    if (index.empty())
    {
        std::fclose(out);
        std::filesystem::remove(tmpPath, ec);
        error = "No HD atlases were produced.";
        return false;
    }

    // 4. Sort index by key and patch header + index at offset 0.
    std::sort(index.begin(), index.end(), [](const peggle2::hd::Entry& a, const peggle2::hd::Entry& b) {
        return a.key < b.key;
    });

    const uint32_t count = uint32_t(index.size());
    stats.atlasesBuilt = count;
    stats.packBytes = curOff;

    uint32_t hdr[4] = { kPackMagic, kPackVersion, count, kChunkSize };
    bool ok = (peggle2::plat::Fseek64(out, 0, SEEK_SET) == 0) &&
              std::fwrite(hdr, sizeof(hdr), 1, out) == 1 &&
              std::fwrite(index.data(), sizeof(peggle2::hd::Entry), index.size(), out) == index.size();
    std::fclose(out);
    if (!ok)
    {
        std::filesystem::remove(tmpPath, ec);
        error = "Write error creating peggle2_hd.pack.";
        return false;
    }
    std::filesystem::remove(outPackPath, ec);
    std::filesystem::rename(tmpPath, outPackPath, ec);
    if (ec) { error = "Could not move peggle2_hd.pack into place."; return false; }
    if (outStats) *outStats = stats;
    return true;
}

} // namespace peggle2::ps4
