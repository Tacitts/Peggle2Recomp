// Clean-room native C++ PS4 fPKG (PFS0 / PFSC) reader and game_data/main.rsb extractor.
// Uses Windows CNG (bcrypt.lib) + zlib; zero Python or external binaries.
#include "ps4/fpkg.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>

#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif

namespace peggle2::ps4
{
namespace
{

constexpr uint32_t kPkgMagicBe = 0x7F434E54u; // "\x7fCNT"
constexpr int64_t kPfsMagic = 20130315;
constexpr uint32_t kPfscMagic = 0x43534650u; // 'PFSC'
constexpr uint32_t kEntryIdEntryKeys = 0x00000010u;
constexpr uint16_t kPfsModeSigned = 0x1;
constexpr uint16_t kPfsMode64Bit = 0x2;
constexpr uint16_t kPfsModeEncrypted = 0x4;
constexpr uint64_t kPkgPfsFlagNewCrypto = 0x2000000000000000ull;
constexpr uint32_t kDirentFile = 2;
constexpr uint32_t kDirentDir = 3;
constexpr uint32_t kXtsSectorSize = 0x1000u;

inline uint16_t U16LE(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
inline uint32_t U32LE(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline int32_t  I32LE(const uint8_t* p) { int32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t U64LE(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline int64_t  I64LE(const uint8_t* p) { int64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t U32BE(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
inline uint64_t U64BE(const uint8_t* p) { return (uint64_t(U32BE(p)) << 32) | U32BE(p + 4); }

std::string LowerAscii(std::string s)
{
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// ---- Windows CNG crypto helpers -------------------------------------------------------------

bool Sha256(const uint8_t* data, size_t len, uint8_t out[32])
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
    {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0)
        {
            if (BCryptHashData(hash, const_cast<PUCHAR>(data), ULONG(len), 0) == 0 &&
                BCryptFinishHash(hash, out, 32, 0) == 0)
                ok = true;
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

bool HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* data, size_t dataLen, uint8_t out[32])
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0)
    {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, const_cast<PUCHAR>(key), ULONG(keyLen), 0) == 0)
        {
            if (BCryptHashData(hash, const_cast<PUCHAR>(data), ULONG(dataLen), 0) == 0 &&
                BCryptFinishHash(hash, out, 32, 0) == 0)
                ok = true;
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

bool ComputePkgKey(const char cid[36], uint32_t index, uint8_t out[32])
{
    uint8_t idxBe[4] = { uint8_t(index >> 24), uint8_t(index >> 16), uint8_t(index >> 8), uint8_t(index) };
    uint8_t cidPad[48]{};
    std::memcpy(cidPad, cid, 36);
    uint8_t hIdx[32], hCid[32];
    if (!Sha256(idxBe, 4, hIdx) || !Sha256(cidPad, 48, hCid)) return false;
    uint8_t buf[96];
    std::memcpy(buf, hIdx, 32);
    std::memcpy(buf + 32, hCid, 32);
    std::memset(buf + 64, '0', 32); // public all-zero fPKG passcode
    return Sha256(buf, 96, out);
}

bool PfsGenEncKey(const uint8_t ekpfs[32], const uint8_t seed[16], bool newCrypto,
                  uint8_t tweakKey[16], uint8_t dataKey[16])
{
    uint8_t hmacKey[32];
    if (newCrypto)
    {
        if (!HmacSha256(ekpfs, 32, seed, 16, hmacKey)) return false;
    }
    else
    {
        std::memcpy(hmacKey, ekpfs, 32);
    }
    uint8_t msg[20]{};
    msg[0] = 1; // little-endian uint32(1)
    std::memcpy(msg + 4, seed, 16);
    uint8_t encKey[32];
    if (!HmacSha256(hmacKey, 32, msg, 20, encKey)) return false;
    std::memcpy(tweakKey, encKey, 16);
    std::memcpy(dataKey, encKey + 16, 16);
    return true;
}

class Aes128Xts
{
public:
    ~Aes128Xts() { Close(); }

    bool Init(const uint8_t tweakKey[16], const uint8_t dataKey[16])
    {
        Close();
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
        const wchar_t mode[] = BCRYPT_CHAIN_MODE_ECB;
        if (BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE, (PUCHAR)mode, sizeof(mode), 0) != 0) { Close(); return false; }
        if (BCryptGenerateSymmetricKey(alg_, &hTweak_, nullptr, 0, const_cast<PUCHAR>(tweakKey), 16, 0) != 0) { Close(); return false; }
        if (BCryptGenerateSymmetricKey(alg_, &hData_, nullptr, 0, const_cast<PUCHAR>(dataKey), 16, 0) != 0) { Close(); return false; }
        return true;
    }

    bool DecryptSector(uint64_t sectorNum, const uint8_t* in, uint8_t* out, size_t len) const
    {
        if ((len & 15) != 0 || len == 0) return false;
        uint8_t iv[16]{};
        std::memcpy(iv, &sectorNum, 8);
        uint8_t t[16]{};
        ULONG cb = 0;
        if (BCryptEncrypt(hTweak_, iv, 16, nullptr, nullptr, 0, t, 16, &cb, 0) != 0) return false;

        // Precompute tweaks and XOR input in-place into `out`, then one ECB call for the whole sector.
        uint64_t tLo = U64LE(t), tHi = U64LE(t + 8);
        const size_t nBlocks = len / 16;
        uint64_t tweaks[kXtsSectorSize / 16 * 2];
        const bool useStack = nBlocks <= (kXtsSectorSize / 16);
        std::vector<uint64_t> heapTweaks;
        uint64_t* tw = useStack ? tweaks : (heapTweaks.resize(nBlocks * 2), heapTweaks.data());

        for (size_t i = 0; i < nBlocks; ++i)
        {
            tw[i * 2] = tLo;
            tw[i * 2 + 1] = tHi;
            uint64_t a = U64LE(in + i * 16) ^ tLo;
            uint64_t b = U64LE(in + i * 16 + 8) ^ tHi;
            std::memcpy(out + i * 16, &a, 8);
            std::memcpy(out + i * 16 + 8, &b, 8);
            // Multiply tweak by x in GF(2^128) mod x^128 + x^7 + x^2 + x + 1
            uint64_t carry = tHi >> 63;
            tHi = (tHi << 1) | (tLo >> 63);
            tLo = (tLo << 1) ^ (carry ? 0x87ull : 0ull);
        }

        if (BCryptDecrypt(hData_, out, ULONG(len), nullptr, nullptr, 0, out, ULONG(len), &cb, 0) != 0)
            return false;

        for (size_t i = 0; i < nBlocks; ++i)
        {
            uint64_t a = U64LE(out + i * 16) ^ tw[i * 2];
            uint64_t b = U64LE(out + i * 16 + 8) ^ tw[i * 2 + 1];
            std::memcpy(out + i * 16, &a, 8);
            std::memcpy(out + i * 16 + 8, &b, 8);
        }
        return true;
    }

private:
    void Close()
    {
        if (hData_) { BCryptDestroyKey(hData_); hData_ = nullptr; }
        if (hTweak_) { BCryptDestroyKey(hTweak_); hTweak_ = nullptr; }
        if (alg_) { BCryptCloseAlgorithmProvider(alg_, 0); alg_ = nullptr; }
    }
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE hTweak_ = nullptr;
    BCRYPT_KEY_HANDLE hData_ = nullptr;
};

// ---- Abstract random-access readers ---------------------------------------------------------

struct IReader
{
    virtual ~IReader() = default;
    virtual uint64_t Size() const = 0;
    virtual bool Read(uint64_t offset, uint8_t* dst, size_t len) = 0;
};

class FileSliceReader final : public IReader
{
public:
    FileSliceReader(std::FILE* fp, uint64_t base, uint64_t size) : fp_(fp), base_(base), size_(size) {}
    uint64_t Size() const override { return size_; }
    bool Read(uint64_t offset, uint8_t* dst, size_t len) override
    {
        if (offset > size_ || len > size_ - offset) return false;
        if (_fseeki64(fp_, int64_t(base_ + offset), SEEK_SET) != 0) return false;
        return std::fread(dst, 1, len, fp_) == len;
    }
private:
    std::FILE* fp_;
    uint64_t base_, size_;
};

class OffsetReader final : public IReader
{
public:
    OffsetReader(std::shared_ptr<IReader> back, uint64_t base, uint64_t size)
        : back_(std::move(back)), base_(base), size_(size) {}
    uint64_t Size() const override { return size_; }
    bool Read(uint64_t offset, uint8_t* dst, size_t len) override
    {
        if (offset > size_ || len > size_ - offset) return false;
        return back_->Read(base_ + offset, dst, len);
    }
private:
    std::shared_ptr<IReader> back_;
    uint64_t base_, size_;
};

class XtsDecryptReader final : public IReader
{
public:
    XtsDecryptReader(std::shared_ptr<IReader> back, std::unique_ptr<Aes128Xts> xts, uint64_t startSector)
        : back_(std::move(back)), xts_(std::move(xts)), startSector_(startSector) {}
    uint64_t Size() const override { return back_->Size(); }
    bool Read(uint64_t offset, uint8_t* dst, size_t len) override
    {
        if (len == 0) return true;
        if (offset > back_->Size() || len > back_->Size() - offset) return false;
        uint64_t firstSec = offset / kXtsSectorSize;
        uint64_t lastSec = (offset + len - 1) / kXtsSectorSize;
        uint8_t raw[kXtsSectorSize];
        uint8_t dec[kXtsSectorSize];
        size_t written = 0;
        for (uint64_t sec = firstSec; sec <= lastSec; ++sec)
        {
            uint64_t secOff = sec * kXtsSectorSize;
            size_t avail = size_t(std::min<uint64_t>(kXtsSectorSize, back_->Size() - secOff));
            std::memset(raw, 0, kXtsSectorSize);
            if (!back_->Read(secOff, raw, avail)) return false;
            const uint8_t* src = raw;
            if (sec >= startSector_)
            {
                if (!xts_->DecryptSector(sec, raw, dec, kXtsSectorSize)) return false;
                src = dec;
            }
            size_t inSecStart = (sec == firstSec) ? size_t(offset % kXtsSectorSize) : 0;
            size_t take = std::min(kXtsSectorSize - inSecStart, len - written);
            std::memcpy(dst + written, src + inSecStart, take);
            written += take;
        }
        return true;
    }
private:
    std::shared_ptr<IReader> back_;
    std::unique_ptr<Aes128Xts> xts_;
    uint64_t startSector_;
};

class ChunkedReader final : public IReader
{
public:
    ChunkedReader(std::shared_ptr<IReader> back, uint32_t blockSize, std::vector<int64_t> blocks, uint64_t size)
        : back_(std::move(back)), blockSize_(blockSize), blocks_(std::move(blocks)), size_(size) {}
    uint64_t Size() const override { return size_; }
    bool Read(uint64_t offset, uint8_t* dst, size_t len) override
    {
        if (offset > size_ || len > size_ - offset) return false;
        size_t done = 0;
        while (done < len)
        {
            uint64_t pos = offset + done;
            uint64_t bidx = pos / blockSize_;
            uint64_t boff = pos % blockSize_;
            size_t take = size_t(std::min<uint64_t>(len - done, blockSize_ - boff));
            if (bidx >= blocks_.size() || blocks_[bidx] < 0) return false;
            uint64_t phys = uint64_t(blocks_[bidx]) * blockSize_ + boff;
            if (!back_->Read(phys, dst + done, take)) return false;
            done += take;
        }
        return true;
    }
private:
    std::shared_ptr<IReader> back_;
    uint32_t blockSize_;
    std::vector<int64_t> blocks_;
    uint64_t size_;
};

#ifdef PEGGLE2_HAVE_ZLIB
bool InflatePfscSector(const uint8_t* in, size_t inLen, uint8_t* out, size_t outCap, size_t& outLen)
{
    auto tryInflate = [&](const uint8_t* src, size_t srcLen, int wbits) -> bool {
        z_stream zs{};
        zs.next_in = const_cast<Bytef*>(src);
        zs.avail_in = uInt(srcLen);
        zs.next_out = out;
        zs.avail_out = uInt(outCap);
        if (inflateInit2(&zs, wbits) != Z_OK) return false;
        int rc = inflate(&zs, Z_FINISH);
        outLen = size_t(zs.total_out);
        inflateEnd(&zs);
        return rc == Z_STREAM_END || (rc == Z_OK && outLen == outCap);
    };
    if (tryInflate(in, inLen, MAX_WBITS)) return true;
    if (inLen > 2 && tryInflate(in + 2, inLen - 2, -MAX_WBITS)) return true;
    return false;
}
#endif

class PfscReader final : public IReader
{
public:
    bool Init(std::shared_ptr<IReader> back, std::string& err)
    {
        back_ = std::move(back);
        uint8_t hdr[0x30];
        if (!back_->Read(0, hdr, sizeof(hdr))) { err = "Truncated PFSC header"; return false; }
        uint32_t magic = U32LE(hdr + 0);
        uint32_t unk4 = U32LE(hdr + 4);
        uint32_t blkSz = U32LE(hdr + 12);
        uint32_t blkSz2 = U32LE(hdr + 16);
        uint64_t blockOffsets = U64LE(hdr + 24);
        uint64_t dataLen = U64LE(hdr + 40);
        if (magic != kPfscMagic || unk4 != 0 || blkSz == 0 || blkSz != blkSz2)
        {
            err = "Invalid PFSC header";
            return false;
        }
        blockSize_ = blkSz;
        size_ = dataLen;
        uint64_t numBlocks = (dataLen + blkSz2 - 1) / blkSz2;
        if (numBlocks > (1ull << 24)) { err = "PFSC block count out of range"; return false; }
        sectorMap_.resize(size_t(numBlocks + 1));
        if (!back_->Read(blockOffsets, reinterpret_cast<uint8_t*>(sectorMap_.data()),
                         sectorMap_.size() * sizeof(int64_t)))
        {
            err = "Truncated PFSC sector map";
            return false;
        }
        cacheBuf_.resize(blockSize_);
        return true;
    }

    uint64_t Size() const override { return size_; }

    bool Read(uint64_t offset, uint8_t* dst, size_t len) override
    {
        if (offset > size_ || len > size_ - offset) return false;
        size_t done = 0;
        while (done < len)
        {
            uint64_t pos = offset + done;
            uint64_t sec = pos / blockSize_;
            size_t secOff = size_t(pos % blockSize_);
            size_t take = std::min(len - done, size_t(blockSize_) - secOff);
            if (!LoadSector(sec)) return false;
            std::memcpy(dst + done, cacheBuf_.data() + secOff, take);
            done += take;
        }
        return true;
    }

private:
    bool LoadSector(uint64_t idx)
    {
        if (cachedSec_ == idx) return true;
        if (idx + 1 >= sectorMap_.size()) return false;
        int64_t start = sectorMap_[idx];
        if (start < 0) return false;
        int64_t compLen = sectorMap_[idx + 1] - start;
        if (compLen == int64_t(blockSize_))
        {
            if (!back_->Read(uint64_t(start), cacheBuf_.data(), blockSize_)) return false;
        }
        else if (compLen > int64_t(blockSize_) || compLen <= 2)
        {
            std::memset(cacheBuf_.data(), 0, blockSize_);
        }
        else
        {
#ifdef PEGGLE2_HAVE_ZLIB
            compBuf_.resize(size_t(compLen));
            if (!back_->Read(uint64_t(start), compBuf_.data(), size_t(compLen))) return false;
            size_t outLen = 0;
            if (!InflatePfscSector(compBuf_.data(), compBuf_.size(), cacheBuf_.data(), blockSize_, outLen))
                return false;
            if (outLen < blockSize_)
                std::memset(cacheBuf_.data() + outLen, 0, blockSize_ - outLen);
#else
            return false;
#endif
        }
        cachedSec_ = idx;
        return true;
    }

    std::shared_ptr<IReader> back_;
    uint32_t blockSize_ = 0;
    uint64_t size_ = 0;
    std::vector<int64_t> sectorMap_;
    std::vector<uint8_t> compBuf_;
    std::vector<uint8_t> cacheBuf_;
    uint64_t cachedSec_ = UINT64_MAX;
};

// ---- PFS filesystem parser ------------------------------------------------------------------

struct Dinode
{
    uint32_t flags = 0;
    int64_t size = 0;
    int64_t sizeCompressed = 0;
    uint32_t blocks = 0;
    int64_t db[12]{};
    int64_t ib[5]{};
};

struct FsNode
{
    bool isDir = false;
    uint32_t ino = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t sizeCompressed = 0;
    std::vector<int64_t> blocks; // empty if contiguous
    std::unordered_map<std::string, FsNode> children;
};

class PfsImage
{
public:
    bool Init(std::shared_ptr<IReader> reader, uint64_t pfsFlags, const uint8_t* ekpfs, std::string& err)
    {
        reader_ = std::move(reader);
        uint8_t hdr[0x400];
        if (!reader_->Read(0, hdr, sizeof(hdr))) { err = "Truncated PFS superblock"; return false; }
        int64_t version = I64LE(hdr + 0);
        int64_t magic = I64LE(hdr + 8);
        uint16_t mode = U16LE(hdr + 28);
        uint32_t blockSz = U32LE(hdr + 32);
        int64_t dinodeCnt = I64LE(hdr + 48);
        int64_t dinodeBlocks = I64LE(hdr + 64);
        if (version != 1 || magic != kPfsMagic)
        {
            err = "Invalid PFS superblock magic/version";
            return false;
        }
        if (blockSz < kXtsSectorSize || (blockSz & (blockSz - 1)) != 0)
        {
            err = "Unsupported PFS block size";
            return false;
        }
        mode_ = mode;
        blockSize_ = blockSz;

        if (mode_ & kPfsModeEncrypted)
        {
            if (!ekpfs) { err = "Encrypted PFS without EKPFS"; return false; }
            uint8_t tweakKey[16], dataKey[16];
            if (!PfsGenEncKey(ekpfs, hdr + 0x370, (pfsFlags & kPkgPfsFlagNewCrypto) != 0, tweakKey, dataKey))
            {
                err = "Failed to derive PFS encryption keys";
                return false;
            }
            auto xts = std::make_unique<Aes128Xts>();
            if (!xts->Init(tweakKey, dataKey)) { err = "Failed to initialize AES-128-XTS"; return false; }
            reader_ = std::make_shared<XtsDecryptReader>(reader_, std::move(xts), blockSize_ / kXtsSectorSize);
        }

        const bool is64 = (mode_ & kPfsMode64Bit) != 0;
        const bool isSigned = (mode_ & kPfsModeSigned) != 0;
        const size_t dinoSize = (isSigned && is64) ? 0x310 : (isSigned ? 0x2C8 : 0xA8);
        const size_t maxPerSec = blockSize_ / dinoSize;
        if (dinodeCnt <= 0 || dinodeCnt > 1'000'000 || dinodeBlocks <= 0 || maxPerSec == 0)
        {
            err = "Invalid PFS dinode counts";
            return false;
        }
        dinodes_.reserve(size_t(dinodeCnt));
        std::vector<uint8_t> sec(blockSize_);
        for (int64_t blk = 0; blk < dinodeBlocks && int64_t(dinodes_.size()) < dinodeCnt; ++blk)
        {
            if (!reader_->Read(uint64_t(blockSize_) + uint64_t(blk) * blockSize_, sec.data(), blockSize_))
            {
                err = "Truncated PFS dinode table";
                return false;
            }
            for (size_t j = 0; j < maxPerSec && int64_t(dinodes_.size()) < dinodeCnt; ++j)
            {
                const uint8_t* p = sec.data() + j * dinoSize;
                Dinode d{};
                d.flags = U32LE(p + 4);
                d.size = I64LE(p + 8);
                d.sizeCompressed = I64LE(p + 16);
                if (isSigned && is64)
                {
                    d.blocks = uint32_t(U64LE(p + 0x60) & 0xFFFFFFFFull);
                    for (int i = 0; i < 12; ++i) d.db[i] = I64LE(p + 0x68 + i * 40 + 32);
                    for (int i = 0; i < 5; ++i) d.ib[i] = I64LE(p + 0x68 + 12 * 40 + i * 40 + 32);
                }
                else if (isSigned)
                {
                    d.blocks = U32LE(p + 0x60);
                    for (int i = 0; i < 12; ++i) d.db[i] = I32LE(p + 0x64 + i * 36 + 32);
                    for (int i = 0; i < 5; ++i) d.ib[i] = I32LE(p + 0x64 + 12 * 36 + i * 36 + 32);
                }
                else
                {
                    d.blocks = U32LE(p + 0x60);
                    for (int i = 0; i < 12; ++i) d.db[i] = I32LE(p + 0x64 + i * 4);
                    for (int i = 0; i < 5; ++i) d.ib[i] = I32LE(p + 0x94 + i * 4);
                }
                dinodes_.push_back(d);
            }
        }

        if (!LoadDir(0, root_, err)) return false;
        auto it = root_.children.find("uroot");
        if (it == root_.children.end() || !it->second.isDir)
        {
            err = "Invalid PFS image: missing /uroot";
            return false;
        }
        uroot_ = &it->second;
        return true;
    }

    const FsNode* FindFile(const std::string& relPath) const
    {
        const FsNode* cur = uroot_;
        size_t pos = 0;
        while (pos < relPath.size() && cur && cur->isDir)
        {
            while (pos < relPath.size() && (relPath[pos] == '/' || relPath[pos] == '\\')) ++pos;
            if (pos >= relPath.size()) break;
            size_t end = relPath.find_first_of("/\\", pos);
            std::string part = LowerAscii(relPath.substr(pos, end == std::string::npos ? end : end - pos));
            const FsNode* next = nullptr;
            for (const auto& kv : cur->children)
            {
                if (LowerAscii(kv.first) == part) { next = &kv.second; break; }
            }
            cur = next;
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        return (cur && !cur->isDir) ? cur : nullptr;
    }

    std::shared_ptr<IReader> OpenFile(const FsNode& node, bool decompress, std::string& err)
    {
        std::shared_ptr<IReader> view;
        if (!node.blocks.empty())
        {
            view = std::make_shared<ChunkedReader>(reader_, blockSize_, node.blocks,
                                                   uint64_t(node.blocks.size()) * blockSize_);
        }
        else
        {
            uint64_t sz = (decompress && node.size != node.sizeCompressed) ? node.sizeCompressed : node.size;
            view = std::make_shared<OffsetReader>(reader_, node.offset, sz);
        }
        if (decompress && node.size != node.sizeCompressed)
        {
            auto pfsc = std::make_shared<PfscReader>();
            if (!pfsc->Init(view, err)) return nullptr;
            return pfsc;
        }
        return view;
    }

private:
    std::vector<int64_t> FileBlocks(const Dinode& ino)
    {
        uint32_t count = ino.blocks;
        if (count <= 1 || count > (1u << 22) || ino.db[1] == -1) return {};
        std::vector<int64_t> blocks(count, 0);
        uint32_t takeDirect = std::min<uint32_t>(12, count);
        for (uint32_t i = 0; i < takeDirect; ++i) blocks[i] = ino.db[i];
        uint32_t idx = 12;
        const bool is64 = (mode_ & kPfsMode64Bit) != 0;
        const uint32_t entrySz = is64 ? 40 : 36;
        const uint32_t sigsPerBlk = blockSize_ / entrySz;
        std::vector<uint8_t> blkBuf(blockSize_);

        if (idx < count && ino.ib[0] >= 0)
        {
            if (reader_->Read(uint64_t(ino.ib[0]) * blockSize_, blkBuf.data(), blockSize_))
            {
                uint32_t take = std::min(count - idx, sigsPerBlk);
                for (uint32_t i = 0; i < take; ++i)
                    blocks[idx + i] = is64 ? I64LE(blkBuf.data() + i * entrySz + 32)
                                           : I32LE(blkBuf.data() + i * entrySz + 32);
                idx += take;
            }
        }
        if (idx < count && ino.ib[1] >= 0)
        {
            std::vector<uint8_t> lvl1(blockSize_);
            if (reader_->Read(uint64_t(ino.ib[1]) * blockSize_, lvl1.data(), blockSize_))
            {
                for (uint32_t j = 0; idx < count && j < sigsPerBlk; ++j)
                {
                    int64_t subBlk = is64 ? I64LE(lvl1.data() + j * entrySz + 32)
                                          : I32LE(lvl1.data() + j * entrySz + 32);
                    if (subBlk < 0 || !reader_->Read(uint64_t(subBlk) * blockSize_, blkBuf.data(), blockSize_)) break;
                    uint32_t take = std::min(count - idx, sigsPerBlk);
                    for (uint32_t i = 0; i < take; ++i)
                        blocks[idx + i] = is64 ? I64LE(blkBuf.data() + i * entrySz + 32)
                                               : I32LE(blkBuf.data() + i * entrySz + 32);
                    idx += take;
                }
            }
        }
        bool contiguous = true;
        for (size_t i = 1; i < blocks.size(); ++i)
        {
            if (blocks[i - 1] + 1 != blocks[i]) { contiguous = false; break; }
        }
        if (contiguous) return {};
        return blocks;
    }

    bool LoadDir(uint32_t dinodeIdx, FsNode& out, std::string& err, int depth = 0)
    {
        if (depth > 32) { err = "PFS directory nesting too deep"; return false; }
        if (dinodeIdx >= dinodes_.size()) { err = "Dinode index out of range"; return false; }
        const Dinode& ino = dinodes_[dinodeIdx];
        if (ino.blocks < 1 || ino.db[0] < 1) { err = "Corrupt PFS directory dinode"; return false; }
        out.isDir = true;
        out.ino = dinodeIdx;

        std::vector<int64_t> blkList = FileBlocks(ino);
        if (blkList.empty())
        {
            for (uint32_t i = 0; i < ino.blocks; ++i) blkList.push_back(ino.db[0] + i);
        }
        std::vector<uint8_t> buf(blockSize_);
        for (int64_t blk : blkList)
        {
            if (!reader_->Read(uint64_t(blk) * blockSize_, buf.data(), blockSize_))
            {
                err = "Failed reading PFS directory block";
                return false;
            }
            size_t pos = 0;
            while (pos + 16 <= blockSize_)
            {
                uint32_t inoNum = U32LE(buf.data() + pos);
                int32_t dtype = I32LE(buf.data() + pos + 4);
                uint32_t namelen = U32LE(buf.data() + pos + 8);
                uint32_t entsize = U32LE(buf.data() + pos + 12);
                if (entsize == 0 || pos + entsize > blockSize_) break;
                size_t actualLen = std::min<size_t>(namelen, blockSize_ - pos - 16);
                std::string name(reinterpret_cast<const char*>(buf.data() + pos + 16), actualLen);
                if (auto z = name.find('\0'); z != std::string::npos) name.resize(z);
                if (dtype == int32_t(kDirentFile) && inoNum < dinodes_.size())
                {
                    const Dinode& fino = dinodes_[inoNum];
                    FsNode fn;
                    fn.isDir = false;
                    fn.ino = inoNum;
                    fn.offset = uint64_t(fino.db[0]) * blockSize_;
                    fn.size = uint64_t(fino.size);
                    fn.sizeCompressed = uint64_t(fino.sizeCompressed);
                    fn.blocks = FileBlocks(fino);
                    out.children[name] = std::move(fn);
                }
                else if (dtype == int32_t(kDirentDir) && name != "." && name != "..")
                {
                    FsNode sub;
                    if (!LoadDir(inoNum, sub, err, depth + 1)) return false;
                    out.children[name] = std::move(sub);
                }
                pos += entsize;
            }
        }
        return true;
    }

    std::shared_ptr<IReader> reader_;
    uint16_t mode_ = 0;
    uint32_t blockSize_ = 0;
    std::vector<Dinode> dinodes_;
    FsNode root_;
    FsNode* uroot_ = nullptr;
};

} // namespace

constexpr uint32_t kEntryIdParamSfo = 0x00001000u;

void ParseParamSfo(const uint8_t* data, size_t size, PkgInfo& info)
{
    if (size < 0x14 || std::memcmp(data, "\0PSF", 4) != 0) return;
    const uint32_t keyOff = U32LE(data + 0x08);
    const uint32_t dataOff = U32LE(data + 0x0C);
    const uint32_t count = U32LE(data + 0x10);
    if (keyOff >= size || dataOff >= size || count > 256) return;
    if (0x14ull + uint64_t(count) * 16 > size) return;

    for (uint32_t i = 0; i < count; ++i)
    {
        const uint8_t* e = data + 0x14 + size_t(i) * 16;
        const uint16_t kRel = U16LE(e + 0);
        const uint16_t fmt = U16LE(e + 2);
        const uint32_t dLen = U32LE(e + 4);
        const uint32_t dRel = U32LE(e + 12);
        const size_t kPos = size_t(keyOff) + kRel;
        const size_t dPos = size_t(dataOff) + dRel;
        if (kPos >= size || dPos >= size || dLen > size - dPos) continue;
        if (fmt != 0x0204 && fmt != 0x0004) continue; // UTF-8 string entries only

        size_t kEnd = kPos;
        while (kEnd < size && data[kEnd] != 0) ++kEnd;
        std::string key(reinterpret_cast<const char*>(data + kPos), kEnd - kPos);

        std::string val(reinterpret_cast<const char*>(data + dPos), dLen);
        if (auto z = val.find('\0'); z != std::string::npos) val.resize(z);

        if (key == "CATEGORY") info.category = LowerAscii(val);
        else if (key == "TITLE") info.title = val;
        else if (key == "TITLE_ID" && info.titleId.empty()) info.titleId = val;
        else if (key == "APP_VER") info.appVer = val;
    }
}

PkgInfo InspectPkg(const std::filesystem::path& pkgPath)
{
    PkgInfo info;
    std::error_code ec;
    info.fileSize = std::filesystem::file_size(pkgPath, ec);
    if (ec || info.fileSize < 0x420)
    {
        info.message = "File is missing or too small to be a PS4 .pkg.";
        return info;
    }
    std::FILE* fp = _wfopen(pkgPath.c_str(), L"rb");
    if (!fp)
    {
        info.message = "Could not open .pkg file.";
        return info;
    }
    uint8_t head[0x4A0]{};
    size_t got = std::fread(head, 1, sizeof(head), fp);
    if (got < 0x420 || U32BE(head) != kPkgMagicBe)
    {
        std::fclose(fp);
        info.message = "Not a PS4 PKG file (missing \\x7fCNT magic).";
        return info;
    }
    info.isPkg = true;
    uint32_t entryCount = U32BE(head + 0x10);
    uint32_t entryTableOff = U32BE(head + 0x18);
    char cidBuf[37]{};
    std::memcpy(cidBuf, head + 0x40, 36);
    info.contentId = cidBuf;
    if (info.contentId.size() >= 16) info.titleId = info.contentId.substr(7, 9);
    info.pfsFlags = U64BE(head + 0x408);
    info.pfsOffset = U64BE(head + 0x410);
    info.pfsSize = U64BE(head + 0x418);

    bool keyMatched = false;
    if (entryCount <= 4096 && entryTableOff >= 0x400 && info.contentId.size() == 36)
    {
        std::vector<uint8_t> table(size_t(entryCount) * 0x20);
        if (_fseeki64(fp, entryTableOff, SEEK_SET) == 0 &&
            std::fread(table.data(), 1, table.size(), fp) == table.size())
        {
            for (uint32_t i = 0; i < entryCount; ++i)
            {
                const uint8_t* e = table.data() + size_t(i) * 0x20;
                uint32_t eid = U32BE(e + 0);
                uint32_t flags1 = U32BE(e + 8);
                uint32_t dataOff = U32BE(e + 16);
                uint32_t dataSz = U32BE(e + 20);
                if (eid == kEntryIdParamSfo && flags1 == 0 && dataSz >= 0x14 && dataSz <= (1u << 20))
                {
                    std::vector<uint8_t> sfo(dataSz);
                    if (_fseeki64(fp, dataOff, SEEK_SET) == 0 &&
                        std::fread(sfo.data(), 1, sfo.size(), fp) == sfo.size())
                        ParseParamSfo(sfo.data(), sfo.size(), info);
                }
                else if (eid == kEntryIdEntryKeys && dataSz >= 0x100)
                {
                    uint8_t keysBlob[64]{};
                    if (_fseeki64(fp, dataOff, SEEK_SET) == 0 &&
                        std::fread(keysBlob, 1, 64, fp) == 64)
                    {
                        uint8_t dk0[32], hDk0[32], xored[32];
                        if (ComputePkgKey(info.contentId.c_str(), 0, dk0) && Sha256(dk0, 32, hDk0))
                        {
                            for (int k = 0; k < 32; ++k) xored[k] = hDk0[k] ^ dk0[k];
                            if (std::memcmp(xored, keysBlob + 32, 32) == 0)
                            {
                                keyMatched = true;
                                ComputePkgKey(info.contentId.c_str(), 1, info.ekpfs);
                            }
                        }
                    }
                }
            }
        }
    }
    std::fclose(fp);

    info.isPatch = (info.category == "gp");
    info.isEntitlementDlc = (info.category == "ac") || (!info.isPatch && info.fileSize < 50ull * 1024 * 1024);

    std::string tidLower = LowerAscii(info.titleId);
    std::string titleLower = LowerAscii(info.title);
    std::string cidLower = LowerAscii(info.contentId);
    const bool looksLikePeggle2 = (tidLower == "cusa00743" || tidLower == "cusa00718" ||
                                   titleLower.find("peggle 2") != std::string::npos ||
                                   cidLower.find("peggle") != std::string::npos);
    info.isWrongGame = !looksLikePeggle2 && (!info.titleId.empty() || !info.title.empty());
    info.isFpkg = keyMatched && !info.isEntitlementDlc && !info.isWrongGame;

    if (info.isWrongGame)
    {
        std::string detected = !info.title.empty() ? (info.title + " / " + info.titleId) : info.titleId;
        info.message = "This PS4 .pkg is not Peggle 2 (detected: " + detected +
                       "). Please select your PS4 Peggle 2 (CUSA00718 / CUSA00743) fPKG.";
    }
    else if (info.isEntitlementDlc)
    {
        info.message = "This is a small DLC unlock/entitlement .pkg (" + info.contentId +
                       "), not the full game. Select the full PS4 Peggle 2 base fPKG (~2 GB) instead.";
    }
    else if (!keyMatched)
    {
        if (info.isPatch)
        {
            std::string ver = info.appVer.empty() ? "" : (", v" + info.appVer);
            info.message = "This is a retail-encrypted PS4 update/patch .pkg (" + info.contentId + ver +
                           "). Retail PSN packages and delta patches cannot be decrypted - select a fake-signed (fPKG, 0000...0000 passcode) full PS4 Peggle 2 package or extracted game folder.";
        }
        else
        {
            info.message = "Retail-encrypted PS4 .pkg detected (" + info.contentId +
                           "). Provide a fake-signed fPKG (0000...0000 passcode) or extracted PS4 Peggle 2 folder.";
        }
    }
    else
    {
        info.message = "PS4 fPKG ready (" + info.contentId + ").";
    }
    return info;
}

bool ExtractMainRsbFromFpkg(const std::filesystem::path& pkgPath,
                            const std::filesystem::path& destPath,
                            const ProgressCallback& progress,
                            const std::atomic<bool>* cancel,
                            uint64_t* outBytes,
                            std::string& error)
{
    PkgInfo info = InspectPkg(pkgPath);
    if (info.isWrongGame || info.isEntitlementDlc || !info.isFpkg || info.pfsSize == 0)
    {
        error = info.message.empty() ? "Not a valid PS4 fPKG." : info.message;
        return false;
    }

    auto patchFallbackError = [&]() {
        if (info.isPatch)
        {
            std::string ver = info.appVer.empty() ? "" : (", v" + info.appVer);
            error = "This is a PS4 update/patch .pkg (" + info.contentId + ver +
                    ") without a standalone game_data/main.rsb (delta patch). Please select the full PS4 Peggle 2 base fPKG (~2 GB) instead.";
        }
    };

    std::FILE* fp = _wfopen(pkgPath.c_str(), L"rb");
    if (!fp) { error = "Could not open PS4 fPKG."; return false; }

    auto closeFp = [&]() { if (fp) { std::fclose(fp); fp = nullptr; } };

    auto outerSlice = std::make_shared<FileSliceReader>(fp, info.pfsOffset, info.pfsSize);
    PfsImage outerPfs;
    if (!outerPfs.Init(outerSlice, info.pfsFlags, info.ekpfs, error))
    {
        patchFallbackError();
        closeFp();
        return false;
    }

    std::shared_ptr<IReader> targetReader;
    uint64_t targetSize = 0;

    auto tryFind = [&](PfsImage& img, const char* const* cands, size_t n) -> bool {
        for (size_t i = 0; i < n; ++i)
        {
            if (const FsNode* fn = img.FindFile(cands[i]))
            {
                targetSize = fn->size;
                targetReader = img.OpenFile(*fn, true, error);
                return targetReader != nullptr;
            }
        }
        return false;
    };

    const char* outerCands[] = { "game_data/main.rsb", "main.rsb", "Image0/game_data/main.rsb" };
    PfsImage innerPfs;
    if (!tryFind(outerPfs, outerCands, 3))
    {
        const FsNode* innerFile = outerPfs.FindFile("pfs_image.dat");
        if (!innerFile)
        {
            error = "No game_data/main.rsb or pfs_image.dat found inside PS4 fPKG.";
            patchFallbackError();
            closeFp();
            return false;
        }
        auto innerView = outerPfs.OpenFile(*innerFile, true, error);
        if (!innerView) { patchFallbackError(); closeFp(); return false; }
        if (!innerPfs.Init(innerView, 0, nullptr, error)) { patchFallbackError(); closeFp(); return false; }
        const char* innerCands[] = { "game_data/main.rsb", "main.rsb" };
        if (!tryFind(innerPfs, innerCands, 2))
        {
            if (error.empty()) error = "No game_data/main.rsb found inside inner PFS image.";
            patchFallbackError();
            closeFp();
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(destPath.parent_path(), ec);
    auto tmpPath = destPath;
    tmpPath += L".tmp";
    std::FILE* out = _wfopen(tmpPath.c_str(), L"wb");
    if (!out) { error = "Could not create temporary main.rsb output file."; closeFp(); return false; }

    constexpr size_t kChunk = 4u << 20; // 4 MiB
    std::vector<uint8_t> buf(kChunk);
    uint64_t pos = 0;
    while (pos < targetSize)
    {
        if (cancel && cancel->load(std::memory_order_relaxed))
        {
            std::fclose(out);
            std::filesystem::remove(tmpPath, ec);
            closeFp();
            error = "Cancelled.";
            return false;
        }
        size_t toRead = size_t(std::min<uint64_t>(kChunk, targetSize - pos));
        if (!targetReader->Read(pos, buf.data(), toRead))
        {
            std::fclose(out);
            std::filesystem::remove(tmpPath, ec);
            closeFp();
            error = "Read error while extracting game_data/main.rsb from fPKG.";
            return false;
        }
        if (std::fwrite(buf.data(), 1, toRead, out) != toRead)
        {
            std::fclose(out);
            std::filesystem::remove(tmpPath, ec);
            closeFp();
            error = "Write error while extracting game_data/main.rsb.";
            return false;
        }
        pos += toRead;
        if (progress) progress(pos, targetSize);
    }
    std::fclose(out);
    closeFp();

    std::filesystem::rename(tmpPath, destPath, ec);
    if (ec)
    {
        std::filesystem::remove(destPath, ec);
        std::filesystem::rename(tmpPath, destPath, ec);
        if (ec) { error = "Could not move extracted main.rsb into place."; return false; }
    }
    if (outBytes) *outBytes = targetSize;
    return true;
}

int ExtractDlcTrophyIconsFromPkg(const std::filesystem::path& pkgPath,
                                 const std::filesystem::path& outDir)
{
    std::FILE* fp = _wfopen(pkgPath.c_str(), L"rb");
    if (!fp) return 0;

    uint8_t hdr[0x400]{};
    if (std::fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || U32BE(hdr) != kPkgMagicBe)
    {
        std::fclose(fp);
        return 0;
    }
    const uint32_t entryCount = U32BE(hdr + 0x10);
    const uint32_t tableOff = U32BE(hdr + 0x18);
    if (entryCount == 0 || entryCount > 4096) { std::fclose(fp); return 0; }

    std::vector<uint8_t> tbl(size_t(entryCount) * 32);
    if (_fseeki64(fp, tableOff, SEEK_SET) != 0 || std::fread(tbl.data(), 1, tbl.size(), fp) != tbl.size())
    {
        std::fclose(fp);
        return 0;
    }

    uint64_t trpOff = 0, trpSize = 0;
    for (uint32_t i = 0; i < entryCount; ++i)
    {
        const uint8_t* e = tbl.data() + size_t(i) * 32;
        const uint32_t id = U32BE(e);
        const uint32_t flags1 = U32BE(e + 8);
        if (id == 0x00001400u && flags1 == 0) // unencrypted TROPHY00.TRP
        {
            trpOff = U32BE(e + 16);
            trpSize = U32BE(e + 20);
            break;
        }
    }
    if (!trpOff || trpSize < 0x80 || trpSize > (64u << 20)) { std::fclose(fp); return 0; }

    std::vector<uint8_t> trp(static_cast<size_t>(trpSize));
    if (_fseeki64(fp, int64_t(trpOff), SEEK_SET) != 0 || std::fread(trp.data(), 1, trp.size(), fp) != trp.size())
    {
        std::fclose(fp);
        return 0;
    }
    std::fclose(fp);

    if (U32BE(trp.data()) != 0xDCA24D00u) return 0;
    const uint32_t count = U32BE(trp.data() + 16);
    const uint32_t entrySize = U32BE(trp.data() + 20);
    if (entrySize < 48 || 0x60ull + uint64_t(count) * entrySize > trp.size()) return 0;

    struct MapEntry { const char* trpName; const char* outName; };
    static constexpr MapEntry kMap[] = {
        { "TROP029.PNG", "101.png" }, // Fairily Complete
        { "TROP030.PNG", "102.png" }, // Viva the Violet
        { "TROP031.PNG", "104.png" }, // Multiballular Madness!
        { "TROP032.PNG", "105.png" }, // Jump That Shark!
    };

    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    int written = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint8_t* e = trp.data() + 0x60 + size_t(i) * entrySize;
        char name[33]{};
        std::memcpy(name, e, 32);
        const uint64_t off = U64BE(e + 32);
        const uint64_t sz = U64BE(e + 40);
        if (off > trp.size() || sz < 8 || sz > trp.size() - off) continue;
        if (std::memcmp(trp.data() + off, "\x89PNG", 4) != 0) continue;

        for (const auto& m : kMap)
        {
            if (std::strcmp(name, m.trpName) == 0)
            {
                std::FILE* out = _wfopen((outDir / m.outName).c_str(), L"wb");
                if (out)
                {
                    if (std::fwrite(trp.data() + off, 1, size_t(sz), out) == size_t(sz))
                        ++written;
                    std::fclose(out);
                }
                break;
            }
        }
    }
    return written;
}

} // namespace peggle2::ps4
