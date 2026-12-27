// Native C++ PopCap RSB v4 reader & writer ("rsb1" big-endian X360 and "1bsr" little-endian PS4).
#include "ps4/rsb.h"
#include "platform.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <map>
#include <stdexcept>

#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

namespace peggle2::ps4
{
namespace
{

constexpr uint32_t kPage = 0x1000u;
inline uint32_t PadPage(uint32_t n) { return (n + kPage - 1u) & ~(kPage - 1u); }

std::string UpperAscii(std::string s)
{
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

inline uint32_t ReadU32(const uint8_t* p, bool be)
{
    if (be) return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline void WriteU32(uint8_t* p, uint32_t v, bool be)
{
    if (be)
    {
        p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
    }
    else
    {
        std::memcpy(p, &v, 4);
    }
}

inline void PushU32(std::vector<uint8_t>& out, uint32_t v, bool be)
{
    uint8_t b[4];
    WriteU32(b, v, be);
    out.insert(out.end(), b, b + 4);
}

std::string ReadCStringFixed(const uint8_t* p, size_t maxLen)
{
    size_t n = 0;
    while (n < maxLen && p[n] != 0) ++n;
    return std::string(reinterpret_cast<const char*>(p), n);
}

template <typename Fn>
void ParseTrie(const uint8_t* buf, size_t begin, size_t len, bool be, Fn&& onValue)
{
    std::unordered_map<size_t, std::string> forks;
    size_t pos = begin, end = begin + len;
    while (pos < end)
    {
        std::string key;
        if (auto it = forks.find(pos); it != forks.end())
        {
            key = std::move(it->second);
            forks.erase(it);
        }
        while (pos + 4 <= end)
        {
            uint32_t v = ReadU32(buf + pos, be);
            pos += 4;
            uint8_t c = uint8_t(v & 0xFFu);
            uint32_t o = v >> 8;
            if (o) forks[begin + size_t(o) * 4] = key;
            if (c == 0) break;
            key.push_back(char(c));
        }
        onValue(key, pos);
    }
}

struct TrieItem
{
    std::string key;
    std::vector<uint8_t> valBytes;
};

std::vector<uint8_t> BuildTrie(std::vector<TrieItem> items, bool be)
{
    std::sort(items.begin(), items.end(), [](const TrieItem& a, const TrieItem& b) { return a.key < b.key; });
    struct Cell
    {
        bool isRaw = false;
        uint32_t u32 = 0;
        uint8_t raw[4]{};
    };
    std::vector<Cell> cells;

    std::function<void(size_t, size_t, size_t)> emit = [&](size_t lo, size_t hi, size_t p) {
        const auto& first = items[lo];
        size_t start = cells.size();
        for (size_t i = p; i < first.key.size(); ++i)
            cells.push_back({ false, uint8_t(first.key[i]), {} });
        cells.push_back({ false, 0, {} });
        for (size_t i = 0; i < first.valBytes.size(); i += 4)
        {
            Cell c;
            c.isRaw = true;
            std::memcpy(c.raw, first.valBytes.data() + i, 4);
            cells.push_back(c);
        }
        if (lo + 1 >= hi) return;

        // Group items[lo+1..hi) by split index relative to first.key.
        // Because items are sorted, items sharing the same split index are contiguous!
        struct Group { size_t split; size_t glo; size_t ghi; };
        std::vector<Group> groups;
        size_t idx = lo + 1;
        while (idx < hi)
        {
            const std::string& k = items[idx].key;
            size_t n = std::min(k.size(), first.key.size());
            size_t s = p;
            while (s < n && k[s] == first.key[s]) ++s;
            size_t gstart = idx++;
            while (idx < hi)
            {
                const std::string& k2 = items[idx].key;
                size_t n2 = std::min(k2.size(), first.key.size());
                size_t s2 = p;
                while (s2 < n2 && k2[s2] == first.key[s2]) ++s2;
                if (s2 != s) break;
                ++idx;
            }
            groups.push_back({ s, gstart, idx });
        }
        // Emit longest shared prefix first (descending split index), matching rsb.py.
        std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.split > b.split; });
        for (const auto& g : groups)
        {
            uint32_t target = uint32_t(cells.size());
            cells[start + (g.split - p)].u32 |= (target << 8);
            emit(g.glo, g.ghi, g.split);
        }
    };

    if (!items.empty()) emit(0, items.size(), 0);
    std::vector<uint8_t> out;
    out.reserve(cells.size() * 4);
    for (const auto& c : cells)
    {
        if (c.isRaw) out.insert(out.end(), c.raw, c.raw + 4);
        else PushU32(out, c.u32, be);
    }
    return out;
}

bool ZlibDecompress(const uint8_t* src, size_t srcLen, size_t expectedOut, std::vector<uint8_t>& out)
{
#ifdef PEGGLE2_HAVE_ZLIB
    out.resize(expectedOut);
    uLongf dstLen = uLongf(expectedOut);
    if (uncompress(out.data(), &dstLen, src, uLong(srcLen)) == Z_OK)
    {
        out.resize(size_t(dstLen));
        return true;
    }
    // Streaming fallback if expectedOut was slightly undersized
    z_stream zs{};
    zs.next_in = const_cast<Bytef*>(src);
    zs.avail_in = uInt(srcLen);
    if (inflateInit(&zs) != Z_OK) return false;
    out.clear();
    uint8_t tmp[65536];
    int rc = Z_OK;
    while (rc == Z_OK)
    {
        zs.next_out = tmp;
        zs.avail_out = sizeof(tmp);
        rc = inflate(&zs, Z_NO_FLUSH);
        size_t have = sizeof(tmp) - zs.avail_out;
        out.insert(out.end(), tmp, tmp + have);
    }
    inflateEnd(&zs);
    return rc == Z_STREAM_END;
#else
    return false;
#endif
}

bool ZlibCompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, int level = 6)
{
#ifdef PEGGLE2_HAVE_ZLIB
    uLongf cap = compressBound(uLong(srcLen));
    out.resize(size_t(cap));
    if (compress2(out.data(), &cap, src, uLong(srcLen), level) != Z_OK) return false;
    out.resize(size_t(cap));
    return true;
#else
    return false;
#endif
}

// Header field indices matching rsb.py HEADER_FIELDS
enum HIdx
{
    H_VERSION = 0, H_Z = 1, H_FILE_OFFSET = 2, H_FILE_LIST_LEN = 3, H_FILE_LIST_BEGIN = 4,
    H_A = 5, H_B = 6, H_RSG_LIST_LEN = 7, H_RSG_LIST_BEGIN = 8, H_RSG_COUNT = 9,
    H_RSG_INFO_BEGIN = 10, H_RSG_INFO_SIZE = 11, H_COMP_COUNT = 12, H_COMP_INFO_BEGIN = 13,
    H_COMP_INFO_SIZE = 14, H_COMP_LIST_LEN = 15, H_COMP_LIST_BEGIN = 16, H_POOL_COUNT = 17,
    H_POOL_INFO_BEGIN = 18, H_POOL_INFO_SIZE = 19, H_PTX_COUNT = 20, H_PTX_INFO_BEGIN = 21,
    H_PTX_INFO_SIZE = 22, H_PART1_BEGIN = 23, H_PART2_BEGIN = 24, H_PART3_BEGIN = 25,
    H_HEADER_END = 26
};

} // namespace

RsbArchive::~RsbArchive() { Close(); }

void RsbArchive::Close()
{
    std::lock_guard<std::mutex> g(ioLock_);
    if (fp_) { std::fclose(fp_); fp_ = nullptr; }
}

bool RsbArchive::Open(const std::filesystem::path& path, std::string& error)
{
    Close();
    fp_ = peggle2::plat::Fopen(path, "rb");
    if (!fp_) { error = "Could not open RSB archive."; return false; }

    uint8_t h[0x70];
    if (std::fread(h, 1, sizeof(h), fp_) != sizeof(h))
    {
        error = "Truncated RSB header.";
        Close();
        return false;
    }
    std::memcpy(magic_, h, 4);
    if (std::memcmp(magic_, "rsb1", 4) == 0) bigEndian_ = true;
    else if (std::memcmp(magic_, "1bsr", 4) == 0) bigEndian_ = false;
    else { error = "Unrecognized RSB magic (expected rsb1 or 1bsr)."; Close(); return false; }

    for (int i = 0; i < 27; ++i) header[i] = ReadU32(h + 4 + i * 4, bigEndian_);

    uint32_t fileOff = header[H_FILE_OFFSET];
    if (fileOff < 0x70 || fileOff > (256u << 20))
    {
        error = "Invalid RSB file_offset.";
        Close();
        return false;
    }
    headBytes.resize(fileOff);
    peggle2::plat::Fseek64(fp_, 0, SEEK_SET);
    if (std::fread(headBytes.data(), 1, fileOff, fp_) != fileOff)
    {
        error = "Truncated RSB header tables.";
        Close();
        return false;
    }

    const uint8_t* hd = headBytes.data();
    fileList.clear();
    ParseTrie(hd, header[H_FILE_LIST_BEGIN], header[H_FILE_LIST_LEN], bigEndian_,
              [&](const std::string& k, size_t& pos) {
                  fileList.emplace_back(k, ReadU32(hd + pos, bigEndian_));
                  pos += 4;
              });
    rsgList.clear();
    ParseTrie(hd, header[H_RSG_LIST_BEGIN], header[H_RSG_LIST_LEN], bigEndian_,
              [&](const std::string& k, size_t& pos) {
                  rsgList.emplace_back(k, ReadU32(hd + pos, bigEndian_));
                  pos += 4;
              });
    compList.clear();
    ParseTrie(hd, header[H_COMP_LIST_BEGIN], header[H_COMP_LIST_LEN], bigEndian_,
              [&](const std::string& k, size_t& pos) {
                  compList.emplace_back(k, ReadU32(hd + pos, bigEndian_));
                  pos += 4;
              });

    rsgs.clear();
    byName.clear();
    for (uint32_t i = 0; i < header[H_RSG_COUNT]; ++i)
    {
        size_t o = header[H_RSG_INFO_BEGIN] + size_t(i) * header[H_RSG_INFO_SIZE];
        RsgRecord g{};
        g.index = i;
        g.name = ReadCStringFixed(hd + o, 128);
        const uint8_t* f = hd + o + 128;
        g.offset = ReadU32(f + 0 * 4, bigEndian_);
        g.length = ReadU32(f + 1 * 4, bigEndian_);
        g.pool = ReadU32(f + 2 * 4, bigEndian_);
        g.flags = ReadU32(f + 3 * 4, bigEndian_);
        g.header_len = ReadU32(f + 4 * 4, bigEndian_);
        g.part0_off = ReadU32(f + 5 * 4, bigEndian_);
        g.part0_zsize = ReadU32(f + 6 * 4, bigEndian_);
        g.part0_size = ReadU32(f + 7 * 4, bigEndian_);
        g.unk = ReadU32(f + 8 * 4, bigEndian_);
        g.part1_off = ReadU32(f + 9 * 4, bigEndian_);
        g.part1_zsize = ReadU32(f + 10 * 4, bigEndian_);
        g.part1_size = ReadU32(f + 11 * 4, bigEndian_);
        g.r0 = ReadU32(f + 12 * 4, bigEndian_);
        g.r1 = ReadU32(f + 13 * 4, bigEndian_);
        g.r2 = ReadU32(f + 14 * 4, bigEndian_);
        g.r3 = ReadU32(f + 15 * 4, bigEndian_);
        g.r4 = ReadU32(f + 16 * 4, bigEndian_);
        g.ptx_count = ReadU32(f + 17 * 4, bigEndian_);
        g.ptx_before = ReadU32(f + 18 * 4, bigEndian_);
        byName[UpperAscii(g.name)] = i;
        rsgs.push_back(std::move(g));
    }

    composites.clear();
    compByName.clear();
    for (uint32_t i = 0; i < header[H_COMP_COUNT]; ++i)
    {
        size_t o = header[H_COMP_INFO_BEGIN] + size_t(i) * header[H_COMP_INFO_SIZE];
        CompositeRecord c{};
        c.index = i;
        c.name = ReadCStringFixed(hd + o, 128);
        uint32_t n = ReadU32(hd + o + 128 + 1024, bigEndian_);
        for (uint32_t k = 0; k < n && k < 64; ++k)
        {
            const uint8_t* sp = hd + o + 128 + size_t(k) * 16;
            CompositeSub s{};
            s.index = ReadU32(sp + 0, bigEndian_);
            s.res = ReadU32(sp + 4, bigEndian_);
            char lb[4];
            if (!bigEndian_) { lb[0] = char(sp[11]); lb[1] = char(sp[10]); lb[2] = char(sp[9]); lb[3] = char(sp[8]); }
            else { std::memcpy(lb, sp + 8, 4); }
            for (int j = 0; j < 4; ++j) if (lb[j]) s.lang.push_back(lb[j]);
            c.subs.push_back(std::move(s));
        }
        compByName[UpperAscii(c.name)] = i;
        composites.push_back(std::move(c));
    }

    pools.clear();
    for (uint32_t i = 0; i < header[H_POOL_COUNT]; ++i)
    {
        size_t o = header[H_POOL_INFO_BEGIN] + size_t(i) * header[H_POOL_INFO_SIZE];
        PoolRecord p{};
        p.index = i;
        p.name = ReadCStringFixed(hd + o, 128);
        for (int k = 0; k < 6; ++k) p.vals[k] = ReadU32(hd + o + 128 + k * 4, bigEndian_);
        pools.push_back(std::move(p));
    }

    ptx.clear();
    for (uint32_t i = 0; i < header[H_PTX_COUNT]; ++i)
    {
        size_t o = header[H_PTX_INFO_BEGIN] + size_t(i) * header[H_PTX_INFO_SIZE];
        PtxRecord t{};
        t.width = ReadU32(hd + o + 0, bigEndian_);
        t.height = ReadU32(hd + o + 4, bigEndian_);
        t.pitch = ReadU32(hd + o + 8, bigEndian_);
        t.format = ReadU32(hd + o + 12, bigEndian_);
        ptx.push_back(t);
    }
    return true;
}

const RsgRecord* RsbArchive::FindGroup(const std::string& name) const
{
    auto it = byName.find(UpperAscii(name));
    return it == byName.end() ? nullptr : &rsgs[it->second];
}

const CompositeRecord* RsbArchive::FindComposite(const std::string& name) const
{
    auto it = compByName.find(UpperAscii(name));
    return it == compByName.end() ? nullptr : &composites[it->second];
}

bool RsbArchive::ReadRawRange(uint64_t offset, uint8_t* dst, size_t len) const
{
    std::lock_guard<std::mutex> g(ioLock_);
    if (!fp_) return false;
    if (peggle2::plat::Fseek64(fp_, int64_t(offset), SEEK_SET) != 0) return false;
    return std::fread(dst, 1, len, fp_) == len;
}

bool RsbArchive::ReadPacketFiles(const RsgRecord& g, std::vector<PacketFileEntry>& out) const
{
    out.clear();
    if (g.header_len < 0x5C) return false;
    std::vector<uint8_t> data(g.header_len);
    if (!ReadRawRange(g.offset, data.data(), data.size())) return false;
    uint32_t listLen = ReadU32(data.data() + 4 + 17 * 4, bigEndian_);
    uint32_t listBegin = ReadU32(data.data() + 4 + 18 * 4, bigEndian_);
    if (size_t(listBegin) + listLen > data.size()) return false;

    ParseTrie(data.data(), listBegin, listLen, bigEndian_, [&](const std::string& path, size_t& pos) {
        if (pos + 12 > data.size()) return;
        PacketFileEntry e{};
        e.path = path;
        e.type = ReadU32(data.data() + pos + 0, bigEndian_);
        e.offset = ReadU32(data.data() + pos + 4, bigEndian_);
        e.size = ReadU32(data.data() + pos + 8, bigEndian_);
        pos += 12;
        if (e.type == 1)
        {
            if (pos + 20 > data.size()) return;
            e.ptx = ReadU32(data.data() + pos + 0, bigEndian_);
            e.width = ReadU32(data.data() + pos + 12, bigEndian_);
            e.height = ReadU32(data.data() + pos + 16, bigEndian_);
            pos += 20;
        }
        out.push_back(std::move(e));
    });
    return true;
}

bool RsbArchive::ReadPart(const RsgRecord& g, int which, std::vector<uint8_t>& out) const
{
    uint32_t off = which == 0 ? g.part0_off : g.part1_off;
    uint32_t zs = which == 0 ? g.part0_zsize : g.part1_zsize;
    uint32_t sz = which == 0 ? g.part0_size : g.part1_size;
    out.clear();
    if (sz == 0) return true;
    std::vector<uint8_t> raw(zs);
    if (!ReadRawRange(uint64_t(g.offset) + off, raw.data(), raw.size())) return false;
    if (zs != sz || (!raw.empty() && raw[0] == 0x78))
    {
        if (ZlibDecompress(raw.data(), raw.size(), sz, out)) return true;
        if (zs != sz) return false;
    }
    out = std::move(raw);
    return true;
}

bool RsbArchive::ReadFile(const std::string& groupName, const std::string& filePath, std::vector<uint8_t>& out) const
{
    const RsgRecord* g = FindGroup(groupName);
    if (!g) return false;
    std::vector<PacketFileEntry> files;
    if (!ReadPacketFiles(*g, files)) return false;
    std::string want = UpperAscii(filePath);
    for (const auto& e : files)
    {
        if (UpperAscii(e.path) == want)
        {
            std::vector<uint8_t> part;
            if (!ReadPart(*g, int(e.type), part)) return false;
            if (size_t(e.offset) + e.size > part.size()) return false;
            out.assign(part.begin() + e.offset, part.begin() + e.offset + e.size);
            return true;
        }
    }
    return false;
}

// ---- RsbWriter ------------------------------------------------------------------------------

RsbWriter::RsbWriter(const RsbArchive& base) : base_(base), be_(base.IsBigEndian())
{
    packets_.reserve(base.rsgs.size() + 64);
    for (const auto& g : base.rsgs)
    {
        PacketSlot s{};
        s.name = g.name;
        s.rec = g;
        s.baseIndex = int(g.index);
        packets_.push_back(std::move(s));
    }
    for (const auto& kv : base.fileList) files_[kv.first] = kv.second;
    composites_ = base.composites;
    ptx_ = base.ptx;
}

bool RsbWriter::GetTemplateHeader(int kind, uint8_t out[0x5C]) const
{
    for (const auto& g : base_.rsgs)
    {
        if ((kind == 0 && g.part1_size == 0 && g.part0_size > 0) ||
            (kind == 1 && g.part0_size == 0 && g.part1_size > 0))
            return base_.ReadRawRange(g.offset, out, 0x5C);
    }
    return false;
}

bool RsbWriter::BuildPacket(const uint8_t tpl[0x5C],
                            const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files,
                            const std::vector<TextureInput>& textures,
                            std::vector<uint8_t>& outData,
                            RsgRecord& outRec) const
{
    std::vector<TrieItem> entries;
    std::vector<uint8_t> part0;
    for (const auto& kv : files)
    {
        TrieItem ti;
        ti.key = UpperAscii(kv.first);
        PushU32(ti.valBytes, 0, be_);
        PushU32(ti.valBytes, uint32_t(part0.size()), be_);
        PushU32(ti.valBytes, uint32_t(kv.second.size()), be_);
        entries.push_back(std::move(ti));
        part0.insert(part0.end(), kv.second.begin(), kv.second.end());
        part0.resize(PadPage(uint32_t(part0.size())), 0);
    }
    std::vector<uint8_t> part1;
    for (uint32_t i = 0; i < textures.size(); ++i)
    {
        const auto& t = textures[i];
        TrieItem ti;
        ti.key = UpperAscii(t.path);
        PushU32(ti.valBytes, 1, be_);
        PushU32(ti.valBytes, uint32_t(part1.size()), be_);
        PushU32(ti.valBytes, uint32_t(t.data.size()), be_);
        PushU32(ti.valBytes, i, be_);
        PushU32(ti.valBytes, 0, be_);
        PushU32(ti.valBytes, 0, be_);
        PushU32(ti.valBytes, t.width, be_);
        PushU32(ti.valBytes, t.height, be_);
        entries.push_back(std::move(ti));
        part1.insert(part1.end(), t.data.begin(), t.data.end());
        part1.resize(PadPage(uint32_t(part1.size())), 0);
    }

    auto trie = BuildTrie(std::move(entries), be_);
    uint32_t headerLen = PadPage(uint32_t(0x5C + trie.size()));
    std::vector<uint8_t> z1;
    if (!part1.empty())
    {
        if (!ZlibCompress(part1.data(), part1.size(), z1, 1)) return false;
        z1.resize(PadPage(uint32_t(z1.size())), 0);
    }

    uint32_t v[22];
    for (int i = 0; i < 22; ++i) v[i] = ReadU32(tpl + 4 + i * 4, be_);
    v[4] = headerLen;
    v[5] = headerLen;
    v[6] = uint32_t(part0.size());
    v[7] = uint32_t(part0.size());
    v[8] = 0;
    v[9] = headerLen + uint32_t(part0.size());
    v[10] = uint32_t(z1.size());
    v[11] = uint32_t(part1.size());
    v[17] = uint32_t(trie.size());
    v[18] = 0x5C;

    outData.clear();
    outData.reserve(headerLen + part0.size() + z1.size());
    outData.insert(outData.end(), tpl, tpl + 4);
    for (int i = 0; i < 22; ++i) PushU32(outData, v[i], be_);
    outData.insert(outData.end(), trie.begin(), trie.end());
    outData.resize(headerLen, 0);
    outData.insert(outData.end(), part0.begin(), part0.end());
    outData.insert(outData.end(), z1.begin(), z1.end());

    outRec.length = uint32_t(outData.size());
    outRec.flags = v[3];
    outRec.header_len = headerLen;
    outRec.part0_off = v[5];
    outRec.part0_zsize = v[6];
    outRec.part0_size = v[7];
    outRec.unk = uint32_t(part0.size());
    outRec.part1_off = v[9];
    outRec.part1_zsize = v[10];
    outRec.part1_size = v[11];
    outRec.r0 = outRec.r1 = outRec.r2 = outRec.r3 = outRec.r4 = 0;
    outRec.ptx_count = uint32_t(textures.size());
    return true;
}

bool RsbWriter::ReplaceFiles(const std::string& groupName,
                             const std::unordered_map<std::string, std::vector<uint8_t>>& changes,
                             std::string& error)
{
    const RsgRecord* g = base_.FindGroup(groupName);
    if (!g) { error = "RSB group not found: " + groupName; return false; }
    if (g->part1_size != 0) { error = "Cannot replace files in a texture packet: " + groupName; return false; }

    std::vector<PacketFileEntry> old;
    std::vector<uint8_t> part0;
    if (!base_.ReadPacketFiles(*g, old) || !base_.ReadPart(*g, 0, part0))
    {
        error = "Failed reading existing packet: " + groupName;
        return false;
    }
    std::sort(old.begin(), old.end(), [](const PacketFileEntry& a, const PacketFileEntry& b) {
        return a.offset < b.offset;
    });
    std::unordered_map<std::string, const std::vector<uint8_t>*> up;
    for (const auto& kv : changes) up[UpperAscii(kv.first)] = &kv.second;

    std::vector<std::pair<std::string, std::vector<uint8_t>>> files;
    std::unordered_map<std::string, bool> seen;
    for (const auto& e : old)
    {
        std::string key = UpperAscii(e.path);
        seen[key] = true;
        if (auto it = up.find(key); it != up.end())
            files.emplace_back(e.path, *it->second);
        else
        {
            if (size_t(e.offset) + e.size > part0.size())
            {
                error = "Corrupt packet entry bounds in: " + groupName;
                return false;
            }
            files.emplace_back(e.path, std::vector<uint8_t>(part0.begin() + e.offset, part0.begin() + e.offset + e.size));
        }
    }
    for (const auto& kv : up)
    {
        if (!seen.count(kv.first))
        {
            files.emplace_back(kv.first, *kv.second);
            files_[kv.first] = g->index;
        }
    }

    uint8_t tpl[0x5C];
    if (!base_.ReadRawRange(g->offset, tpl, 0x5C)) { error = "Failed reading packet header."; return false; }
    auto& slot = packets_[g->index];
    RsgRecord newRec = slot.rec;
    if (!BuildPacket(tpl, files, {}, slot.data, newRec)) { error = "Failed building packet."; return false; }
    newRec.pool = g->pool;
    newRec.ptx_before = g->ptx_before;
    newRec.ptx_count = 0;
    slot.rec = newRec;
    slot.hasNewData = true;
    return true;
}

uint32_t RsbWriter::AddPacket(const std::string& name,
                              const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files,
                              const std::vector<TextureInput>& textures,
                              uint32_t texFormat)
{
    uint32_t index = uint32_t(packets_.size());
    uint32_t ptxBefore = uint32_t(ptx_.size());
    uint8_t tpl[0x5C]{};
    if (!GetTemplateHeader(textures.empty() ? 0 : 1, tpl))
        throw std::runtime_error("RSB template packet header missing");

    PacketSlot slot{};
    slot.name = name;
    slot.hasNewData = true;
    slot.baseIndex = -1;
    if (!BuildPacket(tpl, files, textures, slot.data, slot.rec))
        throw std::runtime_error("Failed building RSB packet: " + name);
    slot.rec.index = index;
    slot.rec.name = name;
    slot.rec.pool = index;
    slot.rec.ptx_before = ptxBefore;

    for (const auto& t : textures) ptx_.push_back({ t.width, t.height, t.width, texFormat });
    for (const auto& kv : files) files_[UpperAscii(kv.first)] = index;
    for (const auto& t : textures) files_[UpperAscii(t.path)] = index;
    packets_.push_back(std::move(slot));
    return index;
}

int RsbWriter::FindCompositeIndex(const std::string& name) const
{
    std::string u = UpperAscii(name);
    for (size_t i = 0; i < composites_.size(); ++i)
        if (UpperAscii(composites_[i].name) == u) return int(i);
    return -1;
}

void RsbWriter::AddComposite(const std::string& name, const std::vector<CompositeSub>& subs)
{
    CompositeRecord c{};
    c.index = uint32_t(composites_.size());
    c.name = name;
    c.subs = subs;
    composites_.push_back(std::move(c));
}

bool RsbWriter::Write(const std::filesystem::path& outPath, std::string& error) const
{
    uint32_t H[27];
    std::memcpy(H, base_.header, sizeof(H));

    auto makeU32Trie = [&](const std::vector<std::pair<std::string, uint32_t>>& pairs) {
        std::vector<TrieItem> items;
        items.reserve(pairs.size());
        for (const auto& kv : pairs)
        {
            TrieItem ti;
            ti.key = kv.first;
            PushU32(ti.valBytes, kv.second, be_);
            items.push_back(std::move(ti));
        }
        return BuildTrie(std::move(items), be_);
    };

    std::vector<std::pair<std::string, uint32_t>> filePairs(files_.begin(), files_.end());
    auto fileMap = makeU32Trie(filePairs);

    std::vector<std::pair<std::string, uint32_t>> rsgPairs;
    for (uint32_t i = 0; i < packets_.size(); ++i) rsgPairs.emplace_back(UpperAscii(packets_[i].name), i);
    auto rsgMap = makeU32Trie(rsgPairs);

    std::vector<std::pair<std::string, uint32_t>> compPairs;
    for (uint32_t i = 0; i < composites_.size(); ++i) compPairs.emplace_back(UpperAscii(composites_[i].name), i);
    auto compMap = makeU32Trie(compPairs);

    std::vector<uint8_t> compInfo;
    compInfo.reserve(composites_.size() * H[H_COMP_INFO_SIZE]);
    for (const auto& c : composites_)
    {
        std::vector<uint8_t> rec(H[H_COMP_INFO_SIZE], 0);
        std::memcpy(rec.data(), c.name.data(), std::min<size_t>(c.name.size(), 127));
        for (size_t k = 0; k < c.subs.size() && k < 64; ++k)
        {
            uint8_t* sp = rec.data() + 128 + k * 16;
            WriteU32(sp + 0, c.subs[k].index, be_);
            WriteU32(sp + 4, c.subs[k].res, be_);
            uint8_t lb[4]{};
            for (size_t j = 0; j < c.subs[k].lang.size() && j < 4; ++j) lb[j] = uint8_t(c.subs[k].lang[j]);
            if (!be_) { sp[8] = lb[3]; sp[9] = lb[2]; sp[10] = lb[1]; sp[11] = lb[0]; }
            else { std::memcpy(sp + 8, lb, 4); }
        }
        WriteU32(rec.data() + 128 + 1024, uint32_t(c.subs.size()), be_);
        compInfo.insert(compInfo.end(), rec.begin(), rec.end());
    }

    std::vector<uint8_t> ptxInfo;
    ptxInfo.reserve(ptx_.size() * 16);
    for (const auto& t : ptx_)
    {
        PushU32(ptxInfo, t.width, be_);
        PushU32(ptxInfo, t.height, be_);
        PushU32(ptxInfo, t.pitch, be_);
        PushU32(ptxInfo, t.format, be_);
    }

    uint32_t n = uint32_t(packets_.size());
    uint32_t pos = 0x70;
    uint32_t fileListBegin = pos; pos += uint32_t(fileMap.size());
    uint32_t rsgListBegin = pos; pos += uint32_t(rsgMap.size());
    uint32_t compInfoBegin = pos; pos += uint32_t(compInfo.size());
    uint32_t compListBegin = pos; pos += uint32_t(compMap.size());
    uint32_t rsgInfoBegin = pos; pos += n * H[H_RSG_INFO_SIZE];
    uint32_t poolInfoBegin = pos; pos += n * H[H_POOL_INFO_SIZE];
    uint32_t ptxInfoBegin = pos; pos += uint32_t(ptxInfo.size());
    uint32_t tablesEnd = PadPage(pos);

    size_t descOff = base_.header[H_HEADER_END];
    size_t descLen = base_.header[H_FILE_OFFSET] - descOff;
    uint32_t shift = tablesEnd - base_.header[H_HEADER_END];
    uint32_t fileOffset = PadPage(tablesEnd + uint32_t(descLen));

    uint32_t offset = fileOffset;
    std::vector<uint8_t> rsgInfo, poolInfo;
    rsgInfo.reserve(n * H[H_RSG_INFO_SIZE]);
    poolInfo.reserve(n * H[H_POOL_INFO_SIZE]);
    for (uint32_t i = 0; i < n; ++i)
    {
        const auto& p = packets_[i];
        RsgRecord rec = p.rec;
        rec.offset = offset;
        offset += rec.length;

        std::vector<uint8_t> r(H[H_RSG_INFO_SIZE], 0);
        std::memcpy(r.data(), p.name.data(), std::min<size_t>(p.name.size(), 127));
        uint8_t* f = r.data() + 128;
        uint32_t fields[19] = {
            rec.offset, rec.length, rec.pool, rec.flags, rec.header_len,
            rec.part0_off, rec.part0_zsize, rec.part0_size, rec.unk,
            rec.part1_off, rec.part1_zsize, rec.part1_size,
            rec.r0, rec.r1, rec.r2, rec.r3, rec.r4, rec.ptx_count, rec.ptx_before
        };
        for (int k = 0; k < 19; ++k) WriteU32(f + k * 4, fields[k], be_);
        rsgInfo.insert(rsgInfo.end(), r.begin(), r.end());

        std::vector<uint8_t> pr(H[H_POOL_INFO_SIZE], 0);
        std::string pn = p.name + "_AutoPool";
        std::memcpy(pr.data(), pn.data(), std::min<size_t>(pn.size(), 127));
        uint32_t vals[6] = { rec.part1_off, rec.part1_size, 1, 0, 0, 0 };
        if (p.baseIndex >= 0 && !p.hasNewData)
            std::memcpy(vals, base_.pools[p.baseIndex].vals, sizeof(vals));
        for (int k = 0; k < 6; ++k) WriteU32(pr.data() + 128 + k * 4, vals[k], be_);
        poolInfo.insert(poolInfo.end(), pr.begin(), pr.end());
    }

    H[H_FILE_OFFSET] = fileOffset;
    H[H_FILE_LIST_LEN] = uint32_t(fileMap.size());
    H[H_FILE_LIST_BEGIN] = fileListBegin;
    H[H_RSG_LIST_LEN] = uint32_t(rsgMap.size());
    H[H_RSG_LIST_BEGIN] = rsgListBegin;
    H[H_RSG_COUNT] = n;
    H[H_RSG_INFO_BEGIN] = rsgInfoBegin;
    H[H_COMP_COUNT] = uint32_t(composites_.size());
    H[H_COMP_INFO_BEGIN] = compInfoBegin;
    H[H_COMP_LIST_LEN] = uint32_t(compMap.size());
    H[H_COMP_LIST_BEGIN] = compListBegin;
    H[H_POOL_COUNT] = n;
    H[H_POOL_INFO_BEGIN] = poolInfoBegin;
    H[H_PTX_COUNT] = uint32_t(ptx_.size());
    H[H_PTX_INFO_BEGIN] = ptxInfoBegin;
    H[H_HEADER_END] = tablesEnd;
    H[H_PART1_BEGIN] = base_.header[H_PART1_BEGIN] + shift;
    H[H_PART2_BEGIN] = base_.header[H_PART2_BEGIN] + shift;
    H[H_PART3_BEGIN] = base_.header[H_PART3_BEGIN] + shift;

    std::vector<uint8_t> head;
    head.reserve(fileOffset);
    head.insert(head.end(), base_.Magic(), base_.Magic() + 4);
    for (int i = 0; i < 27; ++i) PushU32(head, H[i], be_);
    head.insert(head.end(), fileMap.begin(), fileMap.end());
    head.insert(head.end(), rsgMap.begin(), rsgMap.end());
    head.insert(head.end(), compInfo.begin(), compInfo.end());
    head.insert(head.end(), compMap.begin(), compMap.end());
    head.insert(head.end(), rsgInfo.begin(), rsgInfo.end());
    head.insert(head.end(), poolInfo.begin(), poolInfo.end());
    head.insert(head.end(), ptxInfo.begin(), ptxInfo.end());
    head.resize(tablesEnd, 0);
    head.insert(head.end(), base_.headBytes.begin() + descOff, base_.headBytes.begin() + descOff + descLen);
    head.resize(fileOffset, 0);

    std::error_code ec;
    std::filesystem::create_directories(outPath.parent_path(), ec);
    auto tmpPath = outPath;
    tmpPath += L".tmp";
    std::FILE* out = peggle2::plat::Fopen(tmpPath, "wb");
    if (!out) { error = "Could not create output RSB file."; return false; }

    bool ok = (std::fwrite(head.data(), 1, head.size(), out) == head.size());
    std::vector<uint8_t> copyBuf(4u << 20);
    for (uint32_t i = 0; ok && i < n; ++i)
    {
        const auto& p = packets_[i];
        if (p.hasNewData)
        {
            ok = (std::fwrite(p.data.data(), 1, p.data.size(), out) == p.data.size());
        }
        else
        {
            const auto& g = base_.rsgs[p.baseIndex];
            uint64_t left = g.length, off = g.offset;
            while (ok && left > 0)
            {
                size_t take = size_t(std::min<uint64_t>(left, copyBuf.size()));
                if (!base_.ReadRawRange(off, copyBuf.data(), take) ||
                    std::fwrite(copyBuf.data(), 1, take, out) != take)
                {
                    ok = false;
                    break;
                }
                off += take;
                left -= take;
            }
        }
    }
    if (std::fclose(out) != 0) ok = false;
    if (!ok)
    {
        std::filesystem::remove(tmpPath, ec);
        error = "Write error while writing modded main.rsb.";
        return false;
    }
    // Replace in one same-directory rename so failure leaves the old DLC intact.
    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec)
    {
        error = "Could not finalize output RSB file: " + ec.message();
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

} // namespace peggle2::ps4
