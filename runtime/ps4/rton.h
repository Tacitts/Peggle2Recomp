// Native C++ PopCap RTON exact round-trip decoder & encoder.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/rton.py (GPL-3.0).
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace peggle2::ps4
{

struct RtonValue
{
    enum class Kind { Bool, Int, Double, Str, Raw, Obj, Arr };

    Kind kind = Kind::Bool;
    uint8_t tag = 0;           // original RTON type byte (for exact round-trip)
    bool boolVal = false;
    int64_t intVal = 0;
    uint64_t uintVal = 0;
    double dblVal = 0.0;
    std::string strVal;
    std::vector<uint8_t> rawVal;
    std::vector<std::pair<RtonValue, RtonValue>> objItems;
    std::vector<RtonValue> arrItems;

    static RtonValue MakeBool(bool v) { RtonValue r; r.kind = Kind::Bool; r.tag = v ? 1 : 0; r.boolVal = v; return r; }
    static RtonValue MakeStr(std::string s, uint8_t kindTag = 0x90) { RtonValue r; r.kind = Kind::Str; r.tag = kindTag; r.strVal = std::move(s); return r; }
    static RtonValue MakeInt(int64_t v, uint8_t tagByte = 0x20) { RtonValue r; r.kind = Kind::Int; r.tag = tagByte; r.intVal = v; r.uintVal = uint64_t(v); return r; }
    static RtonValue MakeObj() { RtonValue r; r.kind = Kind::Obj; r.tag = 0x85; return r; }
    static RtonValue MakeArr() { RtonValue r; r.kind = Kind::Arr; r.tag = 0x86; return r; }

    const RtonValue* Get(const std::string& key) const;
    RtonValue* GetMut(const std::string& key);
    void Set(const std::string& key, RtonValue val, uint8_t keyKind = 0x90);
    int64_t AsInt(int64_t def = 0) const;
    std::string AsStr(const std::string& def = {}) const;
};

bool DecodeRton(const uint8_t* data, size_t size, RtonValue& outRoot, uint32_t* outVersion = nullptr);
std::vector<uint8_t> EncodeRton(const RtonValue& root, uint32_t version = 1);

} // namespace peggle2::ps4
