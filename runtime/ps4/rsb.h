// Native C++ PopCap RSB v4 reader & writer ("rsb1" big-endian X360 and "1bsr" little-endian PS4).
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/rsb.py (GPL-3.0).
#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace peggle2::ps4
{

struct RsgRecord
{
    uint32_t index = 0;
    std::string name;
    uint32_t offset = 0, length = 0, pool = 0, flags = 0, header_len = 0;
    uint32_t part0_off = 0, part0_zsize = 0, part0_size = 0, unk = 0;
    uint32_t part1_off = 0, part1_zsize = 0, part1_size = 0;
    uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0;
    uint32_t ptx_count = 0, ptx_before = 0;
};

struct CompositeSub
{
    uint32_t index = 0;
    uint32_t res = 0;
    std::string lang;
};

struct CompositeRecord
{
    uint32_t index = 0;
    std::string name;
    std::vector<CompositeSub> subs;
};

struct PoolRecord
{
    uint32_t index = 0;
    std::string name;
    uint32_t vals[6]{};
};

struct PtxRecord
{
    uint32_t width = 0, height = 0, pitch = 0, format = 0;
};

struct PacketFileEntry
{
    std::string path;
    uint32_t type = 0; // 0 = plain file, 1 = texture
    uint32_t offset = 0;
    uint32_t size = 0;
    uint32_t ptx = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

class RsbArchive
{
public:
    ~RsbArchive();

    bool Open(const std::filesystem::path& path, std::string& error);
    void Close();

    bool IsBigEndian() const { return bigEndian_; }
    const uint8_t* Magic() const { return magic_; }

    const RsgRecord* FindGroup(const std::string& name) const;
    const CompositeRecord* FindComposite(const std::string& name) const;

    // Thread-safe reads (guarded by internal mutex).
    bool ReadPacketFiles(const RsgRecord& g, std::vector<PacketFileEntry>& out) const;
    bool ReadPart(const RsgRecord& g, int which, std::vector<uint8_t>& out) const;
    bool ReadFile(const std::string& groupName, const std::string& filePath, std::vector<uint8_t>& out) const;
    bool ReadRawRange(uint64_t offset, uint8_t* dst, size_t len) const;

    uint32_t header[27]{};
    std::vector<uint8_t> headBytes;
    std::vector<std::pair<std::string, uint32_t>> fileList;
    std::vector<std::pair<std::string, uint32_t>> rsgList;
    std::vector<std::pair<std::string, uint32_t>> compList;
    std::vector<RsgRecord> rsgs;
    std::vector<CompositeRecord> composites;
    std::vector<PoolRecord> pools;
    std::vector<PtxRecord> ptx;
    std::unordered_map<std::string, uint32_t> byName;
    std::unordered_map<std::string, uint32_t> compByName;

private:
    mutable std::mutex ioLock_;
    std::FILE* fp_ = nullptr;
    bool bigEndian_ = false;
    uint8_t magic_[4]{};
};

class RsbWriter
{
public:
    explicit RsbWriter(const RsbArchive& base);

    struct TextureInput
    {
        std::string path;
        std::vector<uint8_t> data;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    bool ReplaceFiles(const std::string& groupName,
                      const std::unordered_map<std::string, std::vector<uint8_t>>& changes,
                      std::string& error);

    uint32_t AddPacket(const std::string& name,
                       const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files,
                       const std::vector<TextureInput>& textures,
                       uint32_t texFormat = 5);

    int FindCompositeIndex(const std::string& name) const;
    void AddComposite(const std::string& name, const std::vector<CompositeSub>& subs);
    std::vector<CompositeRecord>& Composites() { return composites_; }

    bool Write(const std::filesystem::path& outPath, std::string& error) const;

private:
    struct PacketSlot
    {
        std::string name;
        RsgRecord rec;
        bool hasNewData = false;
        std::vector<uint8_t> data;
        int baseIndex = -1;
    };

    bool GetTemplateHeader(int kind, uint8_t out[0x5C]) const;
    bool BuildPacket(const uint8_t tpl[0x5C],
                     const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files,
                     const std::vector<TextureInput>& textures,
                     std::vector<uint8_t>& outData,
                     RsgRecord& outRec) const;

    const RsbArchive& base_;
    bool be_ = false;
    std::vector<PacketSlot> packets_;
    std::unordered_map<std::string, uint32_t> files_;
    std::vector<CompositeRecord> composites_;
    std::vector<PtxRecord> ptx_;
};

} // namespace peggle2::ps4
