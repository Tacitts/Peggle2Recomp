// Native C++ PopCap RTON exact round-trip decoder & encoder.
#include "ps4/rton.h"

#include <cstring>
#include <unordered_map>

namespace peggle2::ps4
{
namespace
{

inline uint32_t U32LE(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

size_t Utf8CodepointCount(const std::string& s)
{
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++n;
    return n;
}

class RtonReader
{
public:
    RtonReader(const uint8_t* b, size_t n) : b_(b), n_(n) {}

    bool Decode(RtonValue& outRoot, uint32_t& ver)
    {
        if (n_ < 12 || std::memcmp(b_, "RTON", 4) != 0) return false;
        ver = U32LE(b_ + 4);
        p_ = 8;
        if (!ReadObj(outRoot)) return false;
        return p_ + 4 <= n_ && std::memcmp(b_ + p_, "DONE", 4) == 0;
    }

private:
    bool ReadU8(uint8_t& v)
    {
        if (p_ >= n_) return false;
        v = b_[p_++];
        return true;
    }

    bool ReadBytes(void* dst, size_t len)
    {
        if (len > n_ - p_) return false;
        std::memcpy(dst, b_ + p_, len);
        p_ += len;
        return true;
    }

    bool ReadVarint(uint64_t& out)
    {
        out = 0;
        unsigned shift = 0;
        while (true)
        {
            uint8_t c = 0;
            if (!ReadU8(c) || shift >= 64) return false;
            out |= uint64_t(c & 0x7Fu) << shift;
            shift += 7;
            if (!(c & 0x80u)) return true;
        }
    }

    bool ReadObj(RtonValue& out, int depth = 0)
    {
        if (depth > 64) return false;
        out = RtonValue::MakeObj();
        while (true)
        {
            uint8_t t = 0;
            if (!ReadU8(t)) return false;
            if (t == 0xFF) return true;
            RtonValue k, v;
            if (!ReadVal(t, k, depth + 1)) return false;
            uint8_t vt = 0;
            if (!ReadU8(vt) || !ReadVal(vt, v, depth + 1)) return false;
            out.objItems.emplace_back(std::move(k), std::move(v));
        }
    }

    bool ReadVal(uint8_t t, RtonValue& out, int depth = 0)
    {
        if (depth > 64) return false;
        out = RtonValue{};
        out.tag = t;
        switch (t)
        {
        case 0x00: case 0x01:
            out.kind = RtonValue::Kind::Bool;
            out.boolVal = (t == 0x01);
            return true;
        case 0x08: { int8_t v; if (!ReadBytes(&v, 1)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; return true; }
        case 0x0A: { uint8_t v; if (!ReadBytes(&v, 1)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; out.uintVal = v; return true; }
        case 0x10: { int16_t v; if (!ReadBytes(&v, 2)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; return true; }
        case 0x12: { uint16_t v; if (!ReadBytes(&v, 2)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; out.uintVal = v; return true; }
        case 0x20: { int32_t v; if (!ReadBytes(&v, 4)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; return true; }
        case 0x26: { uint32_t v; if (!ReadBytes(&v, 4)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; out.uintVal = v; return true; }
        case 0x40: { int64_t v; if (!ReadBytes(&v, 8)) return false; out.kind = RtonValue::Kind::Int; out.intVal = v; return true; }
        case 0x46: { uint64_t v; if (!ReadBytes(&v, 8)) return false; out.kind = RtonValue::Kind::Int; out.intVal = int64_t(v); out.uintVal = v; return true; }
        case 0x22: { float v; if (!ReadBytes(&v, 4)) return false; out.kind = RtonValue::Kind::Double; out.dblVal = v; return true; }
        case 0x42: { double v; if (!ReadBytes(&v, 8)) return false; out.kind = RtonValue::Kind::Double; out.dblVal = v; return true; }
        case 0x09: case 0x0B: case 0x11: case 0x13: case 0x21: case 0x27: case 0x41: case 0x47:
            out.kind = RtonValue::Kind::Int;
            out.intVal = 0; out.uintVal = 0;
            return true;
        case 0x23: case 0x43:
            out.kind = RtonValue::Kind::Double;
            out.dblVal = 0.0;
            return true;
        case 0x24: case 0x28: case 0x44: case 0x48: {
            uint64_t v = 0;
            if (!ReadVarint(v)) return false;
            out.kind = RtonValue::Kind::Int;
            out.intVal = int64_t(v);
            out.uintVal = v;
            return true;
        }
        case 0x25: case 0x29: case 0x45: case 0x49: {
            uint64_t v = 0;
            if (!ReadVarint(v)) return false;
            out.kind = RtonValue::Kind::Int;
            out.intVal = (v & 1) ? -int64_t(v >> 1) - 1 : int64_t(v >> 1);
            return true;
        }
        case 0x81: {
            uint64_t len = 0;
            if (!ReadVarint(len) || len > n_ - p_) return false;
            out.kind = RtonValue::Kind::Str;
            out.strVal.assign(reinterpret_cast<const char*>(b_ + p_), size_t(len));
            p_ += size_t(len);
            return true;
        }
        case 0x82: {
            uint64_t chars = 0, len = 0;
            if (!ReadVarint(chars) || !ReadVarint(len) || len > n_ - p_) return false;
            out.kind = RtonValue::Kind::Str;
            out.strVal.assign(reinterpret_cast<const char*>(b_ + p_), size_t(len));
            p_ += size_t(len);
            return true;
        }
        case 0x90: {
            uint64_t len = 0;
            if (!ReadVarint(len) || len > n_ - p_) return false;
            out.kind = RtonValue::Kind::Str;
            out.strVal.assign(reinterpret_cast<const char*>(b_ + p_), size_t(len));
            p_ += size_t(len);
            s90_.push_back(out.strVal);
            return true;
        }
        case 0x91: {
            uint64_t idx = 0;
            if (!ReadVarint(idx) || idx >= s90_.size()) return false;
            out.kind = RtonValue::Kind::Str;
            out.tag = 0x90;
            out.strVal = s90_[size_t(idx)];
            return true;
        }
        case 0x92: {
            uint64_t chars = 0, len = 0;
            if (!ReadVarint(chars) || !ReadVarint(len) || len > n_ - p_) return false;
            out.kind = RtonValue::Kind::Str;
            out.strVal.assign(reinterpret_cast<const char*>(b_ + p_), size_t(len));
            p_ += size_t(len);
            s92_.push_back(out.strVal);
            return true;
        }
        case 0x93: {
            uint64_t idx = 0;
            if (!ReadVarint(idx) || idx >= s92_.size()) return false;
            out.kind = RtonValue::Kind::Str;
            out.tag = 0x92;
            out.strVal = s92_[size_t(idx)];
            return true;
        }
        case 0x83: case 0x84: {
            size_t start = p_;
            if (t == 0x83)
            {
                uint8_t st = 0;
                if (!ReadU8(st)) return false;
                if (st == 0x02)
                {
                    uint64_t a = 0, b = 0, c = 0, d = 0;
                    if (!ReadVarint(a) || !ReadVarint(b) || b > n_ - p_) return false;
                    p_ += size_t(b);
                    if (!ReadVarint(c) || !ReadVarint(d) || 4 > n_ - p_) return false;
                    p_ += 4;
                }
                else if (st == 0x03)
                {
                    for (int i = 0; i < 2; ++i)
                    {
                        uint64_t a = 0, b = 0;
                        if (!ReadVarint(a) || !ReadVarint(b) || b > n_ - p_) return false;
                        p_ += size_t(b);
                    }
                }
                else if (st != 0x00)
                {
                    return false;
                }
            }
            out.kind = RtonValue::Kind::Raw;
            out.rawVal.assign(b_ + start, b_ + p_);
            return true;
        }
        case 0x85:
            return ReadObj(out, depth + 1);
        case 0x86: {
            uint8_t marker = 0;
            uint64_t count = 0;
            if (!ReadU8(marker) || marker != 0xFD || !ReadVarint(count) || count > n_ - p_) return false;
            out.kind = RtonValue::Kind::Arr;
            out.arrItems.reserve(size_t(count));
            for (uint64_t i = 0; i < count; ++i)
            {
                uint8_t et = 0;
                RtonValue elem;
                if (!ReadU8(et) || !ReadVal(et, elem, depth + 1)) return false;
                out.arrItems.push_back(std::move(elem));
            }
            uint8_t endM = 0;
            return ReadU8(endM) && endM == 0xFE;
        }
        default:
            return false;
        }
    }

    const uint8_t* b_;
    size_t n_;
    size_t p_ = 0;
    std::vector<std::string> s90_, s92_;
};

class RtonWriter
{
public:
    std::vector<uint8_t> out;

    void WriteObj(const RtonValue& obj)
    {
        for (const auto& kv : obj.objItems)
        {
            WriteVal(kv.first);
            WriteVal(kv.second);
        }
        out.push_back(0xFF);
    }

private:
    void PushVarint(uint64_t v)
    {
        while (true)
        {
            uint8_t c = uint8_t(v & 0x7Fu);
            v >>= 7;
            if (v) out.push_back(c | 0x80u);
            else { out.push_back(c); return; }
        }
    }

    template <typename T>
    void PushPod(T v)
    {
        uint8_t b[sizeof(T)];
        std::memcpy(b, &v, sizeof(T));
        out.insert(out.end(), b, b + sizeof(T));
    }

    void WriteVal(const RtonValue& v)
    {
        switch (v.kind)
        {
        case RtonValue::Kind::Bool:
            out.push_back(v.boolVal ? 0x01 : 0x00);
            return;
        case RtonValue::Kind::Int:
            out.push_back(v.tag);
            switch (v.tag)
            {
            case 0x08: PushPod(int8_t(v.intVal)); return;
            case 0x0A: PushPod(uint8_t(v.uintVal)); return;
            case 0x10: PushPod(int16_t(v.intVal)); return;
            case 0x12: PushPod(uint16_t(v.uintVal)); return;
            case 0x20: PushPod(int32_t(v.intVal)); return;
            case 0x26: PushPod(uint32_t(v.uintVal)); return;
            case 0x40: PushPod(int64_t(v.intVal)); return;
            case 0x46: PushPod(uint64_t(v.uintVal)); return;
            case 0x24: case 0x28: case 0x44: case 0x48: PushVarint(v.uintVal); return;
            case 0x25: case 0x29: case 0x45: case 0x49: {
                uint64_t zz = (v.intVal < 0) ? ((uint64_t(-v.intVal - 1) << 1) | 1ull) : (uint64_t(v.intVal) << 1);
                PushVarint(zz);
                return;
            }
            default: return; // ZERO tags carry no payload
            }
        case RtonValue::Kind::Double:
            out.push_back(v.tag);
            if (v.tag == 0x22) PushPod(float(v.dblVal));
            else if (v.tag == 0x42) PushPod(double(v.dblVal));
            return;
        case RtonValue::Kind::Str:
            if (v.tag == 0x81)
            {
                out.push_back(0x81);
                PushVarint(v.strVal.size());
                out.insert(out.end(), v.strVal.begin(), v.strVal.end());
            }
            else if (v.tag == 0x82)
            {
                out.push_back(0x82);
                PushVarint(Utf8CodepointCount(v.strVal));
                PushVarint(v.strVal.size());
                out.insert(out.end(), v.strVal.begin(), v.strVal.end());
            }
            else if (v.tag == 0x90)
            {
                auto it = s90_.find(v.strVal);
                if (it != s90_.end())
                {
                    out.push_back(0x91);
                    PushVarint(it->second);
                }
                else
                {
                    uint64_t id = s90_.size();
                    s90_[v.strVal] = id;
                    out.push_back(0x90);
                    PushVarint(v.strVal.size());
                    out.insert(out.end(), v.strVal.begin(), v.strVal.end());
                }
            }
            else
            {
                auto it = s92_.find(v.strVal);
                if (it != s92_.end())
                {
                    out.push_back(0x93);
                    PushVarint(it->second);
                }
                else
                {
                    uint64_t id = s92_.size();
                    s92_[v.strVal] = id;
                    out.push_back(0x92);
                    PushVarint(Utf8CodepointCount(v.strVal));
                    PushVarint(v.strVal.size());
                    out.insert(out.end(), v.strVal.begin(), v.strVal.end());
                }
            }
            return;
        case RtonValue::Kind::Raw:
            out.push_back(v.tag);
            out.insert(out.end(), v.rawVal.begin(), v.rawVal.end());
            return;
        case RtonValue::Kind::Obj:
            out.push_back(0x85);
            WriteObj(v);
            return;
        case RtonValue::Kind::Arr:
            out.push_back(0x86);
            out.push_back(0xFD);
            PushVarint(v.arrItems.size());
            for (const auto& e : v.arrItems) WriteVal(e);
            out.push_back(0xFE);
            return;
        }
    }

    std::unordered_map<std::string, uint64_t> s90_, s92_;
};

} // namespace

const RtonValue* RtonValue::Get(const std::string& key) const
{
    if (kind != Kind::Obj) return nullptr;
    for (const auto& kv : objItems)
        if (kv.first.kind == Kind::Str && kv.first.strVal == key) return &kv.second;
    return nullptr;
}

RtonValue* RtonValue::GetMut(const std::string& key)
{
    if (kind != Kind::Obj) return nullptr;
    for (auto& kv : objItems)
        if (kv.first.kind == Kind::Str && kv.first.strVal == key) return &kv.second;
    return nullptr;
}

void RtonValue::Set(const std::string& key, RtonValue val, uint8_t keyKind)
{
    for (auto& kv : objItems)
    {
        if (kv.first.kind == Kind::Str && kv.first.strVal == key)
        {
            kv.second = std::move(val);
            return;
        }
    }
    objItems.emplace_back(MakeStr(key, keyKind), std::move(val));
}

int64_t RtonValue::AsInt(int64_t def) const
{
    if (kind == Kind::Int) return intVal;
    if (kind == Kind::Double) return int64_t(dblVal);
    return def;
}

std::string RtonValue::AsStr(const std::string& def) const
{
    return kind == Kind::Str ? strVal : def;
}

bool DecodeRton(const uint8_t* data, size_t size, RtonValue& outRoot, uint32_t* outVersion)
{
    RtonReader r(data, size);
    uint32_t ver = 1;
    if (!r.Decode(outRoot, ver)) return false;
    if (outVersion) *outVersion = ver;
    return true;
}

std::vector<uint8_t> EncodeRton(const RtonValue& root, uint32_t version)
{
    RtonWriter w;
    w.out.insert(w.out.end(), { 'R', 'T', 'O', 'N' });
    uint8_t vb[4];
    std::memcpy(vb, &version, 4);
    w.out.insert(w.out.end(), vb, vb + 4);
    w.WriteObj(root);
    w.out.insert(w.out.end(), { 'D', 'O', 'N', 'E' });
    return w.out;
}

} // namespace peggle2::ps4
