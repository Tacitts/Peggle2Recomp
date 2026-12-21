// Native C++ PS4 -> Xbox 360 resource group / sprite / atlas converter.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/convert.py (GPL-3.0).
#include "ps4/dlc_convert.h"
#include "ps4/ptx.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <numeric>
#include <set>
#include <thread>
#include <unordered_set>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace peggle2::ps4
{
namespace
{

constexpr double kScale = 2.0 / 3.0; // 1080p -> 720p
constexpr uint32_t kGap = 2;
constexpr uint32_t kMaxSide = 4096;

unsigned PoliteWorkerCount(size_t itemCount)
{
    if (itemCount <= 1) return 1;
    unsigned hc = std::thread::hardware_concurrency();
    unsigned maxPolite = hc >= 4 ? std::min(hc - 2u, std::max(1u, (hc * 3u) / 4u))
                                 : std::max(1u, hc > 1u ? hc - 1u : 1u);
    return std::max(1u, std::min<unsigned>(maxPolite, uint32_t(itemCount)));
}

template <typename Fn>
void ParallelForPolite(size_t count, Fn&& fn)
{
    if (count == 0) return;
    unsigned nThreads = PoliteWorkerCount(count);
    if (nThreads <= 1)
    {
        for (size_t i = 0; i < count; ++i) fn(i);
        return;
    }
    std::atomic<size_t> next{ 0 };
    std::vector<std::thread> threads;
    threads.reserve(nThreads);
    for (unsigned t = 0; t < nThreads; ++t)
    {
        threads.emplace_back([&]() {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            while (true)
            {
                size_t i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= count) break;
                fn(i);
            }
        });
    }
    for (auto& th : threads) th.join();
}

std::string UpperAscii(std::string s)
{
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string JoinBackslash(const RtonValue& pathArr)
{
    std::string out;
    for (size_t i = 0; i < pathArr.arrItems.size(); ++i)
    {
        if (i) out.push_back('\\');
        out += pathArr.arrItems[i].AsStr();
    }
    return out;
}

RtonValue RenameResPath(const RtonValue& pathArr)
{
    RtonValue out = RtonValue::MakeArr();
    for (const auto& p : pathArr.arrItems)
    {
        if (p.AsStr() == "1080") out.arrItems.push_back(RtonStr("720"));
        else out.arrItems.push_back(p);
    }
    return out;
}

std::string ReplaceAll(std::string s, const std::string& from, const std::string& to)
{
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos)
    {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

// ---- Bottom-left skyline 2D bin packer (ports convert.py:Skyline + pack) --------------------

struct SkySeg { uint32_t x, y, w; };

class Skyline
{
public:
    Skyline(uint32_t w, uint32_t h) : w_(w), h_(h) { line_.push_back({ 0, 0, w }); }

    bool Add(uint32_t rw, uint32_t rh, uint32_t& outX, uint32_t& outY)
    {
        bool found = false;
        uint32_t bestTop = UINT32_MAX, bestSegW = UINT32_MAX, bestY = 0;
        size_t bestI = 0;

        for (size_t i = 0; i < line_.size(); ++i)
        {
            uint32_t x = line_[i].x;
            if (x + rw > w_) continue;
            int64_t left = int64_t(rw);
            uint32_t y = 0;
            size_t k = i;
            bool ok = true;
            while (left > 0)
            {
                if (k >= line_.size()) { ok = false; break; }
                y = std::max(y, line_[k].y);
                if (y + rh > h_) { ok = false; break; }
                left -= int64_t(line_[k].w);
                ++k;
            }
            if (!ok) continue;
            uint32_t top = y + rh;
            if (!found || top < bestTop || (top == bestTop && line_[i].w < bestSegW))
            {
                found = true;
                bestTop = top;
                bestSegW = line_[i].w;
                bestI = i;
                bestY = y;
            }
        }
        if (!found) return false;

        uint32_t x = line_[bestI].x;
        uint32_t end = x + rw;
        size_t k = bestI;
        std::vector<SkySeg> rest;
        while (k < line_.size() && line_[k].x < end)
        {
            if (line_[k].x + line_[k].w > end)
                rest.push_back({ end, line_[k].y, line_[k].x + line_[k].w - end });
            ++k;
        }
        line_.erase(line_.begin() + bestI, line_.begin() + k);
        line_.insert(line_.begin() + bestI, { x, bestY + rh, rw });
        line_.insert(line_.begin() + bestI + 1, rest.begin(), rest.end());

        // Merge adjacent segments of equal height
        for (size_t j = 0; j + 1 < line_.size();)
        {
            if (line_[j].y == line_[j + 1].y)
            {
                line_[j].w += line_[j + 1].w;
                line_.erase(line_.begin() + j + 1);
            }
            else ++j;
        }
        outX = x;
        outY = bestY;
        return true;
    }

private:
    uint32_t w_, h_;
    std::vector<SkySeg> line_;
};

struct Placement { uint32_t atlas = 0, x = 0, y = 0; };

bool PackRectangles(const std::vector<std::pair<uint32_t, uint32_t>>& sizes,
                    std::vector<Placement>& outPlaced,
                    std::vector<std::pair<uint32_t, uint32_t>>& outShapes)
{
    std::vector<size_t> order(sizes.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        uint32_t ma = std::max(sizes[a].first, sizes[a].second);
        uint32_t mb = std::max(sizes[b].first, sizes[b].second);
        if (ma != mb) return ma > mb;
        return uint64_t(sizes[a].first) * sizes[a].second > uint64_t(sizes[b].first) * sizes[b].second;
    });

    std::vector<std::pair<uint32_t, uint32_t>> shapes;
    for (int a = 6; a <= 12; ++a)
        for (int b = 6; b <= 12; ++b)
            if (std::abs(a - b) <= 1 && (1u << a) <= kMaxSide && (1u << b) <= kMaxSide)
                shapes.emplace_back(1u << a, 1u << b);
    std::sort(shapes.begin(), shapes.end(), [](auto a, auto b) {
        uint64_t aa = uint64_t(a.first) * a.second, bb = uint64_t(b.first) * b.second;
        return aa != bb ? aa < bb : a.first < b.first;
    });

    struct BinResult
    {
        std::pair<uint32_t, uint32_t> shape;
        std::vector<std::tuple<size_t, uint32_t, uint32_t>> pos;
    };

    auto fill = [&](std::pair<uint32_t, uint32_t> sh, const std::vector<size_t>& items,
                    std::vector<std::tuple<size_t, uint32_t, uint32_t>>& pos,
                    std::vector<size_t>& rest) {
        Skyline sky(sh.first, sh.second);
        pos.clear();
        rest.clear();
        for (size_t idx : items)
        {
            uint32_t x = 0, y = 0;
            if (sky.Add(sizes[idx].first + kGap, sizes[idx].second + kGap, x, y))
                pos.emplace_back(idx, x, y);
            else
                rest.push_back(idx);
        }
    };

    std::function<bool(const std::vector<size_t>&, int, std::vector<BinResult>&, uint64_t&)> solve =
        [&](const std::vector<size_t>& items, int depth, std::vector<BinResult>& best, uint64_t& bestArea) -> bool {
        uint64_t minArea = 0;
        for (size_t idx : items)
            minArea += uint64_t(sizes[idx].first + kGap) * (sizes[idx].second + kGap);

        bool hasBest = false;
        best.clear();
        bestArea = UINT64_MAX;

        for (auto sh : shapes)
        {
            uint64_t area = uint64_t(sh.first) * sh.second;
            if (area < minArea) continue;
            std::vector<std::tuple<size_t, uint32_t, uint32_t>> pos;
            std::vector<size_t> rest;
            fill(sh, items, pos, rest);
            if (rest.empty())
            {
                best = { { sh, std::move(pos) } };
                bestArea = area;
                hasBest = true;
                break;
            }
        }

        if (depth < 3)
        {
            for (auto it = shapes.rbegin(); it != shapes.rend(); ++it)
            {
                auto sh = *it;
                uint64_t area = uint64_t(sh.first) * sh.second;
                if (hasBest && area >= bestArea) continue;
                if (hasBest && area < 1024ull * 1024ull) break;
                std::vector<std::tuple<size_t, uint32_t, uint32_t>> pos;
                std::vector<size_t> rest;
                fill(sh, items, pos, rest);
                if (pos.empty() || rest.empty()) continue;
                std::vector<BinResult> more;
                uint64_t moreArea = 0;
                if (!solve(rest, depth + 1, more, moreArea)) continue;
                if (area + moreArea < bestArea)
                {
                    bestArea = area + moreArea;
                    best.clear();
                    best.push_back({ sh, std::move(pos) });
                    best.insert(best.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
                    hasBest = true;
                }
            }
        }
        return hasBest;
    };

    std::vector<BinResult> bins;
    uint64_t totalArea = 0;
    if (!solve(order, 0, bins, totalArea)) return false;

    outPlaced.assign(sizes.size(), {});
    outShapes.clear();
    for (const auto& b : bins)
    {
        uint32_t ai = uint32_t(outShapes.size());
        for (const auto& [idx, x, y] : b.pos)
            outPlaced[idx] = { ai, x + kGap / 2, y + kGap / 2 };
        outShapes.push_back(b.shape);
    }
    return true;
}

struct RgbaImg
{
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> data;
};

bool ReadPs4Atlases(const RsbArchive& ps4, const RsgRecord& packet,
                    std::unordered_map<std::string, RgbaImg>& out)
{
    std::vector<PacketFileEntry> files;
    std::vector<uint8_t> part1;
    if (!ps4.ReadPacketFiles(packet, files) || !ps4.ReadPart(packet, 1, part1)) return false;

    struct TexJob { std::string key; const PacketFileEntry* e; RgbaImg img; bool ok = false; };
    std::vector<TexJob> jobs;
    for (const auto& e : files)
    {
        if (e.type != 1 || e.offset + e.size > part1.size()) continue;
        std::string u = UpperAscii(e.path);
        size_t sl = u.find_last_of("\\/");
        std::string key = (sl == std::string::npos) ? u : u.substr(sl + 1);
        if (auto dot = key.rfind('.'); dot != std::string::npos) key.resize(dot);
        jobs.push_back({ std::move(key), &e, {}, false });
    }

    ParallelForPolite(jobs.size(), [&](size_t i) {
        const auto& e = *jobs[i].e;
        std::vector<uint8_t> untiled;
        if (!UntilePs4Bc3(part1.data() + e.offset, e.size, e.width, e.height, untiled)) return;
        jobs[i].img.w = e.width;
        jobs[i].img.h = e.height;
        DecodeBc3(untiled.data(), e.width, e.height, jobs[i].img.data);
        jobs[i].ok = true;
    });

    for (auto& j : jobs)
    {
        if (!j.ok) return false;
        out[j.key] = std::move(j.img);
    }
    return true;
}

bool PackSprites(const std::vector<const RtonValue*>& resources,
                 const std::unordered_map<std::string, RgbaImg>& atlases,
                 const std::string& newName,
                 const std::unordered_map<std::string, std::pair<uint32_t, uint32_t>>* sizeOverrides,
                 std::vector<RsbWriter::TextureInput>& outTextures,
                 RtonValue& outResArr,
                 std::string& error)
{
    struct SpriteItem
    {
        const RtonValue* entry;
        RgbaImg img;
    };
    struct SpriteJob
    {
        const RtonValue* entry;
        const RgbaImg* src;
        uint32_t ax, ay, aw, ah, dw, dh;
    };
    std::vector<SpriteJob> spriteJobs;
    spriteJobs.reserve(resources.size());
    const RtonValue* firstAtlasEntry = nullptr;

    for (const RtonValue* e : resources)
    {
        const RtonValue* isAtlas = e->Get("atlas");
        if (isAtlas && isAtlas->kind == RtonValue::Kind::Bool && isAtlas->boolVal)
        {
            if (!firstAtlasEntry) firstAtlasEntry = e;
            continue;
        }
        const RtonValue* parent = e->Get("parent");
        if (!parent) continue;
        std::string pkey = UpperAscii(parent->AsStr());
        const std::string pfx = "ATLASIMAGE_ATLAS_";
        if (pkey.rfind(pfx, 0) == 0) pkey = pkey.substr(pfx.size());
        auto ait = atlases.find(pkey);
        if (ait == atlases.end()) { error = "Missing PS4 atlas: " + pkey; return false; }

        uint32_t ax = uint32_t(e->Get("ax") ? e->Get("ax")->AsInt() : 0);
        uint32_t ay = uint32_t(e->Get("ay") ? e->Get("ay")->AsInt() : 0);
        uint32_t aw = uint32_t(e->Get("aw") ? e->Get("aw")->AsInt() : 0);
        uint32_t ah = uint32_t(e->Get("ah") ? e->Get("ah")->AsInt() : 0);
        uint32_t cols = uint32_t(e->Get("cols") ? std::max<int64_t>(1, e->Get("cols")->AsInt()) : 1);
        uint32_t rows = uint32_t(e->Get("rows") ? std::max<int64_t>(1, e->Get("rows")->AsInt()) : 1);
        uint32_t dw = std::max(1u, uint32_t(std::llround(double(aw) / cols * kScale))) * cols;
        uint32_t dh = std::max(1u, uint32_t(std::llround(double(ah) / rows * kScale))) * rows;
        std::string sid = e->Get("id") ? e->Get("id")->AsStr() : "";
        if (sizeOverrides)
        {
            if (auto oit = sizeOverrides->find(sid); oit != sizeOverrides->end())
            {
                dw = oit->second.first;
                dh = oit->second.second;
            }
        }
        spriteJobs.push_back({ e, &ait->second, ax, ay, aw, ah, dw, dh });
    }

    std::vector<SpriteItem> sprites(spriteJobs.size());
    auto resizeOne = [&](size_t i) {
        const auto& sj = spriteJobs[i];
        const RgbaImg& src = *sj.src;
        SpriteItem& si = sprites[i];
        si.entry = sj.entry;
        si.img.w = sj.dw;
        si.img.h = sj.dh;
        if (sj.aw > 0 && sj.ah > 0)
        {
            std::vector<uint8_t> crop(size_t(sj.aw) * sj.ah * 4, 0);
            for (uint32_t r = 0; r < sj.ah && (sj.ay + r) < src.h; ++r)
            {
                uint32_t cw = std::min(sj.aw, src.w > sj.ax ? src.w - sj.ax : 0u);
                if (cw > 0)
                    std::memcpy(crop.data() + size_t(r) * sj.aw * 4,
                                src.data.data() + (size_t(sj.ay + r) * src.w + sj.ax) * 4,
                                size_t(cw) * 4);
            }
            ResizePremulLanczos(crop.data(), sj.aw, sj.ah, sj.dw, sj.dh, si.img.data);
        }
        else
        {
            si.img.data.assign(size_t(sj.dw) * sj.dh * 4, 0);
        }
    };
    if (spriteJobs.size() >= 8)
        ParallelForPolite(spriteJobs.size(), resizeOne);
    else
        for (size_t i = 0; i < spriteJobs.size(); ++i) resizeOne(i);

    std::vector<std::pair<uint32_t, uint32_t>> sizes;
    sizes.reserve(sprites.size());
    for (const auto& sp : sprites) sizes.emplace_back(sp.img.w, sp.img.h);

    std::vector<Placement> placed;
    std::vector<std::pair<uint32_t, uint32_t>> shapes;
    if (!PackRectangles(sizes, placed, shapes))
    {
        error = "Sprite packing failed for " + newName;
        return false;
    }

    std::vector<RgbaImg> canvases(shapes.size());
    for (size_t a = 0; a < shapes.size(); ++a)
    {
        canvases[a].w = shapes[a].first;
        canvases[a].h = shapes[a].second;
        canvases[a].data.assign(size_t(shapes[a].first) * shapes[a].second * 4, 0);
    }

    for (size_t i = 0; i < sprites.size(); ++i)
    {
        const auto& im = sprites[i].img;
        const auto& pl = placed[i];
        auto& cv = canvases[pl.atlas];
        // Blit sprite with 1px clamped border extrusion (matches convert.py np.pad edge)
        int y0 = std::max(0, int(pl.y) - 1);
        int x0 = std::max(0, int(pl.x) - 1);
        int y1 = std::min(int(cv.h), int(pl.y + im.h) + 1);
        int x1 = std::min(int(cv.w), int(pl.x + im.w) + 1);
        for (int ty = y0; ty < y1; ++ty)
        {
            int sy = std::clamp(ty - int(pl.y), 0, int(im.h) - 1);
            for (int tx = x0; tx < x1; ++tx)
            {
                int sx = std::clamp(tx - int(pl.x), 0, int(im.w) - 1);
                std::memcpy(cv.data.data() + (size_t(ty) * cv.w + tx) * 4,
                            im.data.data() + (size_t(sy) * im.w + sx) * 4, 4);
            }
        }
    }

    outTextures.clear();
    outResArr = RtonValue::MakeArr();
    RtonValue timeVal = (firstAtlasEntry && firstAtlasEntry->Get("time"))
        ? *firstAtlasEntry->Get("time")
        : RtonStr("0");

    std::vector<std::vector<uint8_t>> encodedBc3(shapes.size());
    ParallelForPolite(shapes.size(), [&](size_t a) {
        BleedTransparentRgb(canvases[a].data.data(), canvases[a].w, canvases[a].h, 8, 2);
        EncodeBc3(canvases[a].data.data(), canvases[a].w, canvases[a].h, encodedBc3[a]);
    });

    std::vector<std::string> atlasIds;
    for (size_t a = 0; a < shapes.size(); ++a)
    {
        char suffix[16];
        snprintf(suffix, sizeof(suffix), "_%02zu", a);
        std::string texName = newName + suffix;
        std::string atlasId = "ATLASIMAGE_ATLAS_" + UpperAscii(texName);
        atlasIds.push_back(atlasId);

        outTextures.push_back({ "ATLASES\\" + UpperAscii(texName) + ".PTX", std::move(encodedBc3[a]), canvases[a].w, canvases[a].h });

        RtonValue obj = RtonValue::MakeObj();
        obj.Set("type", RtonStr("Image"));
        obj.Set("slot", RtonNum(0));
        obj.Set("id", RtonStr(atlasId));
        RtonValue pArr = RtonValue::MakeArr();
        pArr.arrItems.push_back(RtonStr("atlases"));
        pArr.arrItems.push_back(RtonStr(texName));
        obj.Set("path", std::move(pArr));
        obj.Set("atlas", RtonValue::MakeBool(true));
        obj.Set("runtime", RtonValue::MakeBool(true));
        obj.Set("width", RtonNum(shapes[a].first));
        obj.Set("height", RtonNum(shapes[a].second));
        obj.Set("time", timeVal);
        outResArr.arrItems.push_back(std::move(obj));
    }

    for (size_t i = 0; i < sprites.size(); ++i)
    {
        RtonValue n = *sprites[i].entry;
        n.Set("slot", RtonNum(0));
        if (const RtonValue* p = n.Get("path")) n.Set("path", RenameResPath(*p));
        n.Set("parent", RtonStr(atlasIds[placed[i].atlas]));
        n.Set("ax", RtonNum(placed[i].x));
        n.Set("ay", RtonNum(placed[i].y));
        n.Set("aw", RtonNum(sprites[i].img.w));
        n.Set("ah", RtonNum(sprites[i].img.h));
        for (const char* k : { "x", "y" })
        {
            if (const RtonValue* kv = n.Get(k))
                n.Set(k, RtonNum(std::llround(double(kv->AsInt()) * kScale)));
        }
        outResArr.arrItems.push_back(std::move(n));
    }
    return true;
}

bool ConvertPlain(const RsbArchive& ps4, const RsgRecord& packet, const RtonValue& group,
                  const std::unordered_set<std::string>* onlyIds,
                  std::vector<std::pair<std::string, std::vector<uint8_t>>>& outFiles,
                  RtonValue& outResArr)
{
    std::vector<PacketFileEntry> pfiles;
    std::vector<uint8_t> part0;
    if (!ps4.ReadPacketFiles(packet, pfiles) || !ps4.ReadPart(packet, 0, part0)) return false;
    std::sort(pfiles.begin(), pfiles.end(), [](const PacketFileEntry& a, const PacketFileEntry& b) {
        return a.offset < b.offset;
    });

    std::unordered_set<std::string> wantedPaths;
    const RtonValue* resources = group.Get("resources");
    if (onlyIds && resources)
    {
        for (const auto& e : resources->arrItems)
        {
            std::string id = e.Get("id") ? e.Get("id")->AsStr() : "";
            if (onlyIds->count(id) && e.Get("path"))
                wantedPaths.insert(UpperAscii(JoinBackslash(*e.Get("path"))));
        }
    }

    outFiles.clear();
    for (const auto& e : pfiles)
    {
        if (onlyIds && !wantedPaths.count(UpperAscii(e.path))) continue;
        if (e.type != 0 || e.offset + e.size > part0.size()) continue;
        std::string newPath = ReplaceAll(e.path, "\\1080\\", "\\720\\");
        outFiles.emplace_back(std::move(newPath),
                              std::vector<uint8_t>(part0.begin() + e.offset, part0.begin() + e.offset + e.size));
    }

    outResArr = RtonValue::MakeArr();
    if (resources)
    {
        for (const auto& e : resources->arrItems)
        {
            std::string id = e.Get("id") ? e.Get("id")->AsStr() : "";
            if (onlyIds && !onlyIds->count(id)) continue;
            RtonValue n = e;
            n.Set("slot", RtonNum(0));
            if (const RtonValue* p = n.Get("path")) n.Set("path", RenameResPath(*p));
            outResArr.arrItems.push_back(std::move(n));
        }
    }
    return true;
}

} // namespace

RtonValue RtonNum(int64_t v)
{
    if (v == 0) return RtonValue::MakeInt(0, 0x21);
    if (v > 0) return RtonValue::MakeInt(v, 0x24);
    return RtonValue::MakeInt(v, 0x25);
}

RtonValue RtonStr(const std::string& s)
{
    return RtonValue::MakeStr(s, 0x90);
}

std::vector<std::string> ExtractPamImages(const std::vector<uint8_t>& data)
{
    std::set<std::string> found;
    const size_t n = data.size();
    const char* pfx = "|IMAGE_";
    for (size_t pos = 0; pos + 8 <= n; ++pos)
    {
        if (std::memcmp(data.data() + pos, pfx, 7) != 0) continue;
        size_t endMatch = pos + 7;
        while (endMatch < n)
        {
            unsigned char c = data[endMatch];
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') ++endMatch;
            else break;
        }
        size_t s = pos;
        while (s > 2 && data[s - 1] >= 32 && data[s - 1] < 127 && (pos - s) < 200)
        {
            --s;
            uint16_t slen = uint16_t(data[s - 2]) | (uint16_t(data[s - 1]) << 8);
            size_t end = s + slen;
            if (end > pos + 7 && end <= endMatch)
            {
                found.emplace(reinterpret_cast<const char*>(data.data() + pos + 1), end - (pos + 1));
                break;
            }
        }
    }
    return std::vector<std::string>(found.begin(), found.end());
}

bool ConvertComposite(const RsbArchive& ps4,
                      const std::unordered_map<std::string, const RtonValue*>& ps4Groups,
                      const std::string& name,
                      ConvertedComposite& out,
                      std::string& error)
{
    const CompositeRecord* comp = ps4.FindComposite(name);
    if (!comp) { error = "PS4 composite not found: " + name; return false; }

    out = ConvertedComposite{};
    out.name = comp->name;

    RtonValue subrefs = RtonValue::MakeArr();
    std::vector<RtonValue> subGroups;

    for (const auto& sub : comp->subs)
    {
        if (sub.index >= ps4.rsgs.size()) { error = "PS4 sub-packet index out of range in " + name; return false; }
        const RsgRecord& g = ps4.rsgs[sub.index];
        auto git = ps4Groups.find(g.name);
        if (git == ps4Groups.end()) { error = "Missing PS4 manifest group: " + g.name; return false; }
        const RtonValue& mg = *git->second;

        ConvertedPacket pkt{};
        RtonValue resources = RtonValue::MakeArr();
        if (sub.res == 1080)
        {
            pkt.name = ReplaceAll(g.name, "_1080", "_720");
            pkt.res = 720;
            pkt.lang = sub.lang;
            std::unordered_map<std::string, RgbaImg> atlases;
            if (!ReadPs4Atlases(ps4, g, atlases)) { error = "Failed reading PS4 atlases for " + g.name; return false; }
            std::vector<const RtonValue*> resPtrs;
            if (const RtonValue* rarr = mg.Get("resources"))
                for (const auto& e : rarr->arrItems) resPtrs.push_back(&e);
            if (!PackSprites(resPtrs, atlases, pkt.name, nullptr, pkt.textures, resources, error)) return false;
        }
        else
        {
            pkt.name = g.name;
            pkt.res = 0;
            pkt.lang = sub.lang;
            if (!ConvertPlain(ps4, g, mg, nullptr, pkt.files, resources))
            {
                error = "Failed converting plain group " + g.name;
                return false;
            }
        }

        RtonValue grp = RtonValue::MakeObj();
        grp.Set("type", RtonStr("simple"));
        grp.Set("id", RtonStr(pkt.name));
        RtonValue ref = RtonValue::MakeObj();
        ref.Set("id", RtonStr(pkt.name));
        if (sub.res == 1080)
        {
            grp.Set("res", RtonStr("720"));
            ref.Set("res", RtonStr("720"));
        }
        if (const RtonValue* loc = mg.Get("loc"))
        {
            grp.Set("loc", *loc);
            ref.Set("loc", *loc);
        }
        grp.Set("parent", RtonStr(comp->name));
        grp.Set("resources", std::move(resources));

        subGroups.push_back(std::move(grp));
        subrefs.arrItems.push_back(std::move(ref));
        out.packets.push_back(std::move(pkt));
    }

    RtonValue compGrp = RtonValue::MakeObj();
    compGrp.Set("type", RtonStr("composite"));
    compGrp.Set("id", RtonStr(comp->name));
    compGrp.Set("subgroups", std::move(subrefs));
    out.groups.push_back(std::move(compGrp));
    for (auto& sg : subGroups) out.groups.push_back(std::move(sg));
    return true;
}

bool ConvertSelection(const RsbArchive& ps4,
                      const std::unordered_map<std::string, const RtonValue*>& ps4Groups,
                      const std::string& name,
                      const std::unordered_map<std::string, std::vector<std::string>>& imagesByGroup,
                      const std::unordered_map<std::string, std::vector<std::string>>& plainByGroup,
                      const std::unordered_map<std::string, std::pair<uint32_t, uint32_t>>* sizeOverrides,
                      ConvertedComposite& out,
                      std::string& error)
{
    out = ConvertedComposite{};
    out.name = name;

    RtonValue subrefs = RtonValue::MakeArr();
    std::vector<RtonValue> subGroups;

    if (!imagesByGroup.empty())
    {
        std::string newName = name + "_720";
        std::vector<const RtonValue*> chosen;
        std::unordered_map<std::string, RgbaImg> sheets;
        for (const auto& kv : imagesByGroup)
        {
            auto git = ps4Groups.find(kv.first);
            const RsgRecord* pkt = ps4.FindGroup(kv.first);
            if (git == ps4Groups.end() || !pkt) { error = "Missing PS4 image group: " + kv.first; return false; }
            if (!ReadPs4Atlases(ps4, *pkt, sheets)) { error = "Failed reading PS4 atlases for " + kv.first; return false; }
            std::unordered_set<std::string> want(kv.second.begin(), kv.second.end());
            if (const RtonValue* rarr = git->second->Get("resources"))
            {
                for (const auto& e : rarr->arrItems)
                {
                    if (e.Get("parent") && e.Get("id") && want.count(e.Get("id")->AsStr()))
                        chosen.push_back(&e);
                }
            }
        }
        ConvertedPacket cp{};
        cp.name = newName;
        cp.res = 720;
        RtonValue resources = RtonValue::MakeArr();
        if (!PackSprites(chosen, sheets, newName, sizeOverrides, cp.textures, resources, error)) return false;

        RtonValue grp = RtonValue::MakeObj();
        grp.Set("type", RtonStr("simple"));
        grp.Set("id", RtonStr(newName));
        grp.Set("res", RtonStr("720"));
        grp.Set("parent", RtonStr(name));
        grp.Set("resources", std::move(resources));
        subGroups.push_back(std::move(grp));

        RtonValue ref = RtonValue::MakeObj();
        ref.Set("id", RtonStr(newName));
        ref.Set("res", RtonStr("720"));
        subrefs.arrItems.push_back(std::move(ref));
        out.packets.push_back(std::move(cp));
    }

    if (!plainByGroup.empty())
    {
        std::string newName = name + "_Common";
        ConvertedPacket cp{};
        cp.name = newName;
        cp.res = 0;
        RtonValue allRes = RtonValue::MakeArr();
        for (const auto& kv : plainByGroup)
        {
            auto git = ps4Groups.find(kv.first);
            const RsgRecord* pkt = ps4.FindGroup(kv.first);
            if (git == ps4Groups.end() || !pkt) { error = "Missing PS4 plain group: " + kv.first; return false; }
            std::unordered_set<std::string> want(kv.second.begin(), kv.second.end());
            std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
            RtonValue resArr;
            if (!ConvertPlain(ps4, *pkt, *git->second, &want, files, resArr))
            {
                error = "Failed converting plain selection from " + kv.first;
                return false;
            }
            for (auto& f : files) cp.files.push_back(std::move(f));
            for (auto& r : resArr.arrItems) allRes.arrItems.push_back(std::move(r));
        }
        RtonValue grp = RtonValue::MakeObj();
        grp.Set("type", RtonStr("simple"));
        grp.Set("id", RtonStr(newName));
        grp.Set("parent", RtonStr(name));
        grp.Set("resources", std::move(allRes));
        subGroups.push_back(std::move(grp));

        RtonValue ref = RtonValue::MakeObj();
        ref.Set("id", RtonStr(newName));
        subrefs.arrItems.push_back(std::move(ref));
        out.packets.push_back(std::move(cp));
    }

    RtonValue compGrp = RtonValue::MakeObj();
    compGrp.Set("type", RtonStr("composite"));
    compGrp.Set("id", RtonStr(name));
    compGrp.Set("subgroups", std::move(subrefs));
    out.groups.push_back(std::move(compGrp));
    for (auto& sg : subGroups) out.groups.push_back(std::move(sg));
    return true;
}

uint32_t AssignSlots(std::vector<RtonValue>& groups,
                     std::unordered_map<std::string, uint32_t>& slots,
                     uint32_t nextSlot)
{
    for (auto& g : groups)
    {
        RtonValue* res = g.GetMut("resources");
        if (!res || res->kind != RtonValue::Kind::Arr) continue;
        for (auto& e : res->arrItems)
        {
            std::string rid = e.Get("id") ? e.Get("id")->AsStr() : "";
            auto it = slots.find(rid);
            if (it == slots.end())
            {
                slots[rid] = nextSlot;
                e.Set("slot", RtonNum(nextSlot));
                ++nextSlot;
            }
            else
            {
                e.Set("slot", RtonNum(it->second));
            }
        }
    }
    return nextSlot;
}

} // namespace peggle2::ps4
