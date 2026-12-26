// Native C++ Peggle 2: Magical Masters DLC RSB overlay builder.
// Adapted from ChanseyIsTheBest/peggle2-nx tools/ps4_dlc/build_mod.py (GPL-3.0).
#include "ps4/dlc_builder.h"
#include "ps4/board_images.h"
#include "ps4/dlc_audio.h"
#include "ps4/dlc_convert.h"
#include "ps4/rsb.h"
#include "ps4/rton.h"
#include "runtime.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <regex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <json.hpp>

namespace peggle2::ps4
{
namespace
{

using OrderedJson = nlohmann::ordered_json;

std::string UpperAscii(std::string s)
{
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string StripUtf8Bom(const std::vector<uint8_t>& raw)
{
    size_t off = 0;
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) off = 3;
    return std::string(reinterpret_cast<const char*>(raw.data() + off), raw.size() - off);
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

std::string SanitizeResId(const std::string& path)
{
    std::string u = UpperAscii(path);
    if (auto dot = u.rfind('.'); dot != std::string::npos) u.resize(dot);
    std::string out = "RESFILE_";
    for (char c : u)
        out.push_back(((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) ? c : '_');
    return out;
}

struct MasterSpec
{
    const char* key;
    const char* displayNameId;
    const char* power;
    const char* group;
    std::vector<const char*> costumes;
    const char* music;
    const char* background;
    const char* backgroundResGroup;
    const char* soundResGroup;
    std::vector<const char*> shared;
    std::unordered_map<std::string, std::string> rename;
};

const MasterSpec kWindySpec = {
    "Fairy", "PEG_MASTER_FAIRY", "PurplePegs", "Masters_Wendy",
    { "Costumes_Default", "Costumes_Yellow", "Costumes_Aviator", "Costumes_Pug", "Costumes_Garden", "Costumes_Spooky" },
    "Play_Music_Set_F",
    "backgrounds_fairyarea_fairyarea_sides",
    "FairyareaBackground",
    "WendySounds",
    { "POPANIM_BOARD_BOARD_GUN_POWERS_BASE_PURPLEPOWER", "POPANIM_MASTERS_WENDY_BUTTER_FLY",
      "IMAGE_MASTERS_WENDY_ULTRAVIOLET_SCREEN", "PIEFFECT_PI_FAIRY_SPARKLES" },
    {}
};

const MasterSpec kJimmySpec = {
    "Jimmy", "PEG_MASTER_JIMMY", "MultiBall", "Masters_Jimmy",
    { "Costumes_Default", "Costumes_Jared", "Costumes_Clown", "Costumes_Capture", "Costumes_Garden", "Costumes_Spooky" },
    "Play_Music_Set_A",
    "backgrounds_desert_desert_sides",
    "DesertBackground",
#ifdef PEGGLE2_HAVE_FFMPEG
    "JimmySounds",
#else
    "WendySounds",
#endif
    { "PIEFFECT_PI_JIMMY_POWER", "IMAGE_LIGHTNING1", "IMAGE_LIGHTNING2", "IMAGE_LIGHTNING3", "IMAGE_LIGHTNING4" },
    {
        { "IMAGE_LIGHTNING1", "IMAGE_JIMMY_LIGHTNING1" },
        { "IMAGE_LIGHTNING2", "IMAGE_JIMMY_LIGHTNING2" },
        { "IMAGE_LIGHTNING3", "IMAGE_JIMMY_LIGHTNING3" },
        { "IMAGE_LIGHTNING4", "IMAGE_JIMMY_LIGHTNING4" },
    }
};

class ModContext
{
public:
    RsbArchive x360, ps4;
    std::unique_ptr<RsbWriter> writer;
    RtonValue manifest, ps4Manifest;
    uint32_t manifestVer = 1;
    std::unordered_map<std::string, const RtonValue*> ps4Groups;
    std::unordered_map<std::string, std::pair<std::string, const RtonValue*>> ps4Res;
    std::unordered_set<std::string> haveGroups;
    std::unordered_map<std::string, uint32_t> slots;
    uint32_t firstSlot = 0, nextSlot = 0;

    std::unordered_map<std::string, std::string> fileHome; // UPPER path -> x360 group name
    std::unordered_map<std::string, std::string> initFiles;
    std::unordered_map<std::string, std::vector<uint8_t>> initRaw;
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<uint8_t>>> groupFiles;

    bool Init(const std::filesystem::path& x360Path, const std::filesystem::path& ps4Path, std::string& error)
    {
        if (!x360.Open(x360Path, error)) { error = "Xbox 360 RSB: " + error; return false; }
        if (!ps4.Open(ps4Path, error)) { error = "PS4 RSB: " + error; return false; }
        if (!x360.IsBigEndian() || ps4.IsBigEndian())
        {
            error = "Expected big-endian Xbox 360 RSB and little-endian PS4 RSB.";
            return false;
        }

        std::vector<uint8_t> mxRaw, mpRaw;
        if (!x360.ReadFile("__MANIFESTGROUP__", "PROPERTIES\\RESOURCES.RTON", mxRaw) ||
            !ps4.ReadFile("__MANIFESTGROUP__", "PROPERTIES\\RESOURCES.RTON", mpRaw))
        {
            error = "Could not read RESOURCES.RTON from archives.";
            return false;
        }
        if (!DecodeRton(mxRaw.data(), mxRaw.size(), manifest, &manifestVer) ||
            !DecodeRton(mpRaw.data(), mpRaw.size(), ps4Manifest))
        {
            error = "Could not decode RESOURCES.RTON.";
            return false;
        }

        for (const auto& kv : x360.fileList)
            fileHome[UpperAscii(kv.first)] = x360.rsgs[kv.second].name;

        if (const RtonValue* gs = ps4Manifest.Get("groups"))
        {
            for (const auto& g : gs->arrItems)
            {
                std::string gid = g.Get("id") ? g.Get("id")->AsStr() : "";
                ps4Groups[gid] = &g;
                if (const RtonValue* rs = g.Get("resources"))
                    for (const auto& e : rs->arrItems)
                        if (e.Get("id")) ps4Res[e.Get("id")->AsStr()] = { gid, &e };
            }
        }
        if (const RtonValue* gs = manifest.Get("groups"))
        {
            for (const auto& g : gs->arrItems)
            {
                if (g.Get("id")) haveGroups.insert(g.Get("id")->AsStr());
                if (const RtonValue* rs = g.Get("resources"))
                    for (const auto& e : rs->arrItems)
                        if (e.Get("id") && e.Get("slot"))
                            slots[e.Get("id")->AsStr()] = uint32_t(e.Get("slot")->AsInt());
            }
        }
        firstSlot = nextSlot = uint32_t(manifest.Get("slot_count") ? manifest.Get("slot_count")->AsInt() : 0);
        writer = std::make_unique<RsbWriter>(x360);
        return true;
    }

    std::string HomeOf(const std::string& path) const
    {
        auto it = fileHome.find(UpperAscii(path));
        return it == fileHome.end() ? "Init_Common" : it->second;
    }

    std::string ReadX360Text(const std::string& path)
    {
        auto it = initFiles.find(path);
        if (it != initFiles.end()) return it->second;
        std::vector<uint8_t> raw;
        x360.ReadFile(HomeOf(path), path, raw);
        std::string txt = StripUtf8Bom(raw);
        initFiles[path] = txt;
        return txt;
    }

    void SetX360Text(const std::string& path, const std::string& txt)
    {
        initFiles[path] = txt;
    }

    OrderedJson ReadJson(const std::string& path, bool fromPs4 = false)
    {
        if (fromPs4)
        {
            for (const char* grp : { "Init_Common", "LoadingThread_Common" })
            {
                std::vector<uint8_t> raw;
                if (ps4.ReadFile(grp, path, raw))
                    return OrderedJson::parse(StripUtf8Bom(raw), nullptr, true, true);
            }
            return OrderedJson::object();
        }
        return OrderedJson::parse(ReadX360Text(path), nullptr, true, true);
    }

    bool HaveGroupCI(const std::string& name) const
    {
        std::string u = UpperAscii(name);
        for (const auto& h : haveGroups) if (UpperAscii(h) == u) return true;
        return false;
    }

    bool AddConverted(ConvertedComposite& c)
    {
        if (haveGroups.count(c.name)) return false;
        std::vector<CompositeSub> subs;
        for (const auto& p : c.packets)
        {
            uint32_t idx = writer->AddPacket(p.name, p.files, p.textures);
            subs.push_back({ idx, p.res, p.lang });
        }
        writer->AddComposite(c.name, subs);
        nextSlot = AssignSlots(c.groups, slots, nextSlot);
        RtonValue* gs = manifest.GetMut("groups");
        for (auto& g : c.groups)
        {
            if (g.Get("id")) haveGroups.insert(g.Get("id")->AsStr());
            gs->arrItems.push_back(std::move(g));
        }
        return true;
    }

    bool AddComposite(const std::string& name, std::string& error)
    {
        if (haveGroups.count(name) || !ps4.FindComposite(name)) return false;
        ConvertedComposite c;
        if (!ConvertComposite(ps4, ps4Groups, name, c, error)) return false;
        return AddConverted(c);
    }

    void CollectSelection(const std::vector<std::string>& ids,
                          std::unordered_map<std::string, std::vector<std::string>>& images,
                          std::unordered_map<std::string, std::vector<std::string>>& plain)
    {
        std::unordered_set<std::string> seen;
        std::vector<std::string> todo = ids;
        while (!todo.empty())
        {
            std::string rid = std::move(todo.back());
            todo.pop_back();
            if (!seen.insert(rid).second) continue;
            auto it = ps4Res.find(rid);
            if (it == ps4Res.end()) continue;
            const std::string& gname = it->second.first;
            const RtonValue& e = *it->second.second;
            std::string type = e.Get("type") ? e.Get("type")->AsStr() : "";
            if (type == "Image")
            {
                images[gname].push_back(rid);
                continue;
            }
            plain[gname].push_back(rid);
            if (type == "PopAnim" && e.Get("path"))
            {
                std::vector<uint8_t> data;
                if (ps4.ReadFile(gname, JoinBackslash(*e.Get("path")), data))
                {
                    for (const auto& imgId : ExtractPamImages(data))
                        if (ps4Res.count(imgId)) todo.push_back(imgId);
                }
            }
            else if (type == "PIEffect" && rid.rfind("PIEFFECT_", 0) == 0)
            {
                std::string pfx = "IMAGE_" + rid.substr(9) + "_";
                for (const auto& kv : ps4Res)
                {
                    if (kv.first.rfind(pfx, 0) == 0)
                    {
                        size_t k = pfx.size();
                        while (k < kv.first.size() && std::isdigit(static_cast<unsigned char>(kv.first[k]))) ++k;
                        if (k > pfx.size() && k < kv.first.size() && kv.first[k] == '_')
                            todo.push_back(kv.first);
                    }
                }
            }
        }
    }

    bool AddSelection(const std::string& name, const std::vector<std::string>& ids,
                      const std::unordered_map<std::string, std::string>& rename, std::string& error)
    {
        if (haveGroups.count(name)) return false;
        std::unordered_map<std::string, std::vector<std::string>> images, plain;
        CollectSelection(ids, images, plain);
        ConvertedComposite c;
        if (!ConvertSelection(ps4, ps4Groups, name, images, plain, nullptr, c, error)) return false;
        if (!rename.empty())
        {
            for (auto& g : c.groups)
            {
                if (RtonValue* rs = g.GetMut("resources"))
                    for (auto& e : rs->arrItems)
                        if (e.Get("id"))
                            if (auto rit = rename.find(e.Get("id")->AsStr()); rit != rename.end())
                                e.Set("id", RtonStr(rit->second));
            }
        }
        return AddConverted(c);
    }

    bool ExtendComposite(const std::string& composite, const std::vector<std::string>& rawIds,
                         const std::unordered_map<std::string, std::string>& rename,
                         const std::string& beforeSubgroup,
                         const std::unordered_map<std::string, std::pair<uint32_t, uint32_t>>* sizeOverrides,
                         std::string& error)
    {
        auto renamed = [&](const std::string& id) -> std::string {
            auto it = rename.find(id);
            return it == rename.end() ? id : it->second;
        };
        std::vector<std::string> ids;
        for (const auto& id : rawIds)
            if (!slots.count(renamed(id))) ids.push_back(id);
        if (ids.empty()) return true;

        std::unordered_map<std::string, std::vector<std::string>> images, plain;
        CollectSelection(ids, images, plain);
        auto prune = [&](std::unordered_map<std::string, std::vector<std::string>>& m) {
            for (auto it = m.begin(); it != m.end();)
            {
                auto& v = it->second;
                v.erase(std::remove_if(v.begin(), v.end(), [&](const std::string& id) {
                    return slots.count(renamed(id)) != 0;
                }), v.end());
                if (v.empty()) it = m.erase(it);
                else ++it;
            }
        };
        prune(images);
        prune(plain);
        if (images.empty() && plain.empty()) return true;

        std::string name = composite + "_Dlc";
        int suffix = 2;
        while (true)
        {
            std::string u = UpperAscii(name);
            bool clash = false;
            for (const auto& h : haveGroups)
            {
                std::string hu = UpperAscii(h);
                if (hu == u || hu.rfind(u + "_", 0) == 0) { clash = true; break; }
            }
            if (!clash) break;
            name = composite + "_Dlc" + std::to_string(suffix++);
        }

        ConvertedComposite c;
        if (!ConvertSelection(ps4, ps4Groups, name, images, plain, sizeOverrides, c, error)) return false;

        RtonValue* groupsArr = manifest.GetMut("groups");
        if (!groupsArr) { error = "Manifest missing groups array"; return false; }
        RtonValue* parentGrp = nullptr;
        std::string compU = UpperAscii(composite);
        for (auto& g : groupsArr->arrItems)
            if (g.Get("id") && UpperAscii(g.Get("id")->AsStr()) == compU) { parentGrp = &g; break; }
        if (!parentGrp) { error = "360 composite not found in manifest: " + composite; return false; }

        std::string parentId = parentGrp->Get("id")->AsStr();
        int compIdx = writer->FindCompositeIndex(parentId);
        if (compIdx < 0) { error = "360 composite not found in RSB: " + parentId; return false; }

        RtonValue* subArr = parentGrp->GetMut("subgroups");
        if (!subArr) { error = "360 composite missing subgroups array: " + parentId; return false; }
        int insertAt = -1;
        if (!beforeSubgroup.empty())
        {
            std::string bU = UpperAscii(beforeSubgroup);
            for (size_t i = 0; i < subArr->arrItems.size(); ++i)
                if (subArr->arrItems[i].Get("id") && UpperAscii(subArr->arrItems[i].Get("id")->AsStr()) == bU)
                { insertAt = int(i); break; }
        }

        std::vector<RtonValue> newSubGroups(c.groups.begin() + 1, c.groups.end());
        for (size_t i = 0; i < c.packets.size(); ++i)
        {
            const auto& pkt = c.packets[i];
            auto& grp = newSubGroups[i];
            uint32_t subIdx = writer->AddPacket(pkt.name, pkt.files, pkt.textures);
            grp.Set("parent", RtonStr(parentId));

            RtonValue ref = RtonValue::MakeObj();
            ref.Set("id", RtonStr(pkt.name));
            if (pkt.res) ref.Set("res", RtonStr(std::to_string(pkt.res)));

            auto& compSubs = writer->Composites()[compIdx].subs;
            if (insertAt < 0)
            {
                compSubs.push_back({ subIdx, pkt.res, pkt.lang });
                subArr->arrItems.push_back(std::move(ref));
            }
            else
            {
                compSubs.insert(compSubs.begin() + insertAt, { subIdx, pkt.res, pkt.lang });
                subArr->arrItems.insert(subArr->arrItems.begin() + insertAt, std::move(ref));
                ++insertAt;
            }

            if (!rename.empty())
            {
                if (RtonValue* rs = grp.GetMut("resources"))
                    for (auto& e : rs->arrItems)
                        if (e.Get("id"))
                            if (auto rit = rename.find(e.Get("id")->AsStr()); rit != rename.end())
                                e.Set("id", RtonStr(rit->second));
            }
        }
        nextSlot = AssignSlots(newSubGroups, slots, nextSlot);
        for (auto& g : newSubGroups)
        {
            if (g.Get("id")) haveGroups.insert(g.Get("id")->AsStr());
            groupsArr->arrItems.push_back(std::move(g));
        }
        return true;
    }

    bool AddPlainFiles(const std::string& group, const std::unordered_map<std::string, std::vector<uint8_t>>& files,
                       std::string& error)
    {
        RtonValue* groupsArr = manifest.GetMut("groups");
        if (!groupsArr) { error = "Manifest missing groups array"; return false; }
        RtonValue* mg = nullptr;
        for (auto& g : groupsArr->arrItems)
            if (g.Get("id") && g.Get("id")->AsStr() == group) { mg = &g; break; }
        if (!mg) { error = "Manifest group not found: " + group; return false; }

        RtonValue* resArr = mg->GetMut("resources");
        if (!resArr) { error = "Manifest group missing resources: " + group; return false; }
        std::unordered_set<std::string> havePaths;
        const RtonValue* tpl = nullptr;
        for (const auto& e : resArr->arrItems)
        {
            if (e.Get("path")) havePaths.insert(UpperAscii(JoinBackslash(*e.Get("path"))));
            if (!tpl && e.Get("type") && e.Get("type")->AsStr() == "File") tpl = &e;
        }
        if (!tpl) { error = "No File template in manifest group " + group; return false; }
        RtonValue tplCopy = *tpl; // copy by value before resArr->arrItems.push_back() reallocates

        for (const auto& kv : files)
        {
            std::string up = UpperAscii(kv.first);
            if (!havePaths.count(up))
            {
                RtonValue e = tplCopy;
                std::string rid = SanitizeResId(kv.first);
                e.Set("id", RtonStr(rid));
                RtonValue pArr = RtonValue::MakeArr();
                size_t pos = 0;
                while (pos < kv.first.size())
                {
                    size_t sl = kv.first.find('\\', pos);
                    std::string part = kv.first.substr(pos, sl == std::string::npos ? sl : sl - pos);
                    pArr.arrItems.push_back(RtonStr(part));
                    if (sl == std::string::npos) break;
                    pos = sl + 1;
                }
                e.Set("path", std::move(pArr));
                slots[rid] = nextSlot;
                e.Set("slot", RtonNum(nextSlot));
                ++nextSlot;
                resArr->arrItems.push_back(std::move(e));
                havePaths.insert(up);
            }
            groupFiles[group][kv.first] = kv.second;
        }
        return true;
    }

    // ---- Feature builders -------------------------------------------------------------------

    bool DoCostumes(std::string& error)
    {
        OrderedJson masters = ReadJson("PROPERTIES\\MASTERS.JSON");
        for (auto& [masterName, info] : masters.items())
        {
            std::string grp = info["group"].get<std::string>();
            for (const char* pack : { "Garden", "Spooky" })
            {
                std::string compName = grp + "_Costumes_" + pack;
                if (AddComposite(compName, error))
                {
                    std::string costName = std::string("Costumes_") + pack;
                    auto& arr = info["costumes"];
                    bool exists = false;
                    for (const auto& x : arr) if (x == costName) exists = true;
                    if (!exists) arr.push_back(costName);
                }
                else if (!error.empty()) return false;
            }
        }
        SetX360Text("PROPERTIES\\MASTERS.JSON", masters.dump(2));
        return true;
    }

    bool DoMaster(const MasterSpec& spec, std::string& error)
    {
        // Power package RTON
        std::string pkgPath = std::string("PACKAGES\\") + UpperAscii(spec.power) + ".RTON";
        std::vector<uint8_t> rawPkg;
        if (ps4.ReadFile("Init_Common", pkgPath, rawPkg))
        {
            RtonValue rtonRoot;
            uint32_t ver = 1;
            if (!DecodeRton(rawPkg.data(), rawPkg.size(), rtonRoot, &ver))
            {
                error = "Failed decoding " + pkgPath;
                return false;
            }
            if (std::strcmp(spec.power, "MultiBall") == 0)
            {
                static const std::unordered_set<std::string> drop = {
                    "m_FrenzyStyleName", "m_FeverStyleName", "m_SlowdownAudioEventName",
                    "m_cDimShade", "m_fSlowdownRange", "m_FrenzyStylePoints", "m_FeverStylePoints"
                };
                if (RtonValue* objs = rtonRoot.GetMut("objects"); objs && !objs->arrItems.empty())
                {
                    if (RtonValue* od = objs->arrItems[0].GetMut("objdata"))
                    {
                        od->objItems.erase(std::remove_if(od->objItems.begin(), od->objItems.end(),
                            [](const auto& kv) { return drop.count(kv.first.AsStr()) != 0; }),
                            od->objItems.end());
                    }
                }
            }
            initRaw[pkgPath] = EncodeRton(rtonRoot, ver);
        }

        for (const char* c : spec.costumes)
        {
            error.clear();
            AddComposite(std::string(spec.group) + "_" + c, error);
            if (!error.empty()) return false;
        }
        std::vector<std::string> sharedIds(spec.shared.begin(), spec.shared.end());
        if (!AddSelection(std::string(spec.group) + "_Shared", sharedIds, spec.rename, error))
        {
            if (!error.empty()) return false;
        }
        std::vector<std::string> bgIds = { std::string("POPANIM_") + UpperAscii(spec.background) };
        if (!AddSelection(spec.backgroundResGroup, bgIds, {}, error))
        {
            if (!error.empty()) return false;
        }

        OrderedJson masters = ReadJson("PROPERTIES\\MASTERS.JSON");
        if (!masters.contains(spec.key))
        {
            OrderedJson entry = OrderedJson::object();
            entry["displayNameId"] = spec.displayNameId;
            entry["power"] = spec.power;
            OrderedJson carr = OrderedJson::array();
            for (const char* c : spec.costumes) carr.push_back(c);
            entry["costumes"] = std::move(carr);
            entry["music"] = spec.music;
            entry["group"] = spec.group;
            entry["background"] = spec.background;
            entry["backgroundResGroup"] = spec.backgroundResGroup;
            entry["soundResGroup"] = spec.soundResGroup;
            entry["maxHeadTrackAngle"] = 20.0;
            entry["minHeadTrackAngle"] = -7.0;
            entry["maxFaceTrackAngle"] = 22.0;
            entry["minFaceTrackAngle"] = -9.0;
            masters[spec.key] = std::move(entry);
            SetX360Text("PROPERTIES\\MASTERS.JSON", masters.dump(2));
        }
        return true;
    }

    bool DoLevels(std::string& error)
    {
        const std::string levelsPath = "LEVELS\\LEVELS.JSON";
        OrderedJson ours = ReadJson(levelsPath, false);
        OrderedJson theirs = ReadJson(levelsPath, true);
        auto& story = ours["stories"]["STORY_NAME_ADVENTURE"];

        std::unordered_set<std::string> usedLevels, usedScripts;
        for (const auto& [ak, area] : story["areas"].items())
        {
            if (area.contains("script")) usedScripts.insert(UpperAscii(area["script"].get<std::string>()));
            for (const auto& [sk, st] : area["stages"].items())
            {
                usedLevels.insert(UpperAscii(st["level"]["filename"].get<std::string>()));
                if (st.contains("script")) usedScripts.insert(UpperAscii(st["script"].get<std::string>()));
            }
        }

        std::unordered_map<std::string, std::string> ps4LtFiles;
        if (const RsgRecord* lt = ps4.FindGroup("LoadingThread_Common"))
        {
            std::vector<PacketFileEntry> pfs;
            ps4.ReadPacketFiles(*lt, pfs);
            for (const auto& e : pfs) ps4LtFiles[UpperAscii(e.path)] = e.path;
        }

        std::unordered_map<std::string, std::vector<uint8_t>> filesToAdd;
        auto takeFile = [&](const std::string& relPath, bool shared) {
            std::string key = UpperAscii(relPath);
            if (shared) return;
            auto it = ps4LtFiles.find(key);
            if (it == ps4LtFiles.end()) return;
            std::vector<uint8_t> data;
            if (ps4.ReadFile("LoadingThread_Common", it->second, data))
                filesToAdd[key] = std::move(data);
        };

        std::set<std::string> backgrounds, challenges;
        std::vector<std::string> areaAnims, thumbs;
        std::unordered_map<std::string, std::string> thumbRename;
        std::unordered_set<std::string> newStageNames;

        for (const auto& [aname, rawArea] : theirs["stories"]["DLC001"]["areas"].items())
        {
            if (rawArea.contains("focusAction")) continue;
            OrderedJson area = rawArea;
#ifdef PEGGLE2_HAVE_FFMPEG
            std::string mp = area.contains("masterPower") ? area["masterPower"].get<std::string>() : "";
            if (mp == "PurplePegs") area["resGroup"] = "fairyarea_common";
            else if (mp == "MultiBall") area["resGroup"] = "desert_common";
            else area["resGroup"] = "pegglegrounds_common";
#else
            area["resGroup"] = "pegglegrounds_common";
#endif
            if (area.contains("selectorMasterAnim"))
                areaAnims.push_back(area["selectorMasterAnim"].get<std::string>());
            if (area.contains("script"))
            {
                std::string sc = area["script"].get<std::string>();
                takeFile("LEVELS\\SCRIPTS\\" + sc, usedScripts.count(UpperAscii(sc)) != 0);
            }
            for (auto& [sname, st] : area["stages"].items())
            {
                newStageNames.insert(sname);
                auto& lvl = st["level"];
                std::string thumb = lvl["thumbnail"].get<std::string>();
                std::string idL = "IMAGE_LEVEL_THUMBNAILS_LARGE_" + UpperAscii(thumb);
                std::string idS = "IMAGE_LEVEL_THUMBNAILS_SMALL_" + UpperAscii(thumb);
                thumbs.push_back(idL);
                thumbs.push_back(idS);
                if ((slots.count(idL) || slots.count(idS)) && ps4Res.count(idL) && ps4Res.count(idS))
                {
                    lvl["thumbnail"] = thumb + "_PS4";
                    thumbRename[idL] = idL + "_PS4";
                    thumbRename[idS] = idS + "_PS4";
                }
                std::string fn = lvl["filename"].get<std::string>();
                takeFile("LEVELS\\" + fn, usedLevels.count(UpperAscii(fn)) != 0);
                if (st.contains("script"))
                {
                    std::string sc = st["script"].get<std::string>();
                    takeFile("LEVELS\\SCRIPTS\\" + sc, usedScripts.count(UpperAscii(sc)) != 0);
                }
                if (lvl.contains("background")) backgrounds.insert(lvl["background"].get<std::string>());
                if (lvl.contains("challenge")) challenges.insert(lvl["challenge"].get<std::string>());
            }
            story["areas"][aname] = area;
            if (area.contains("challengesId")) challenges.insert(area["challengesId"].get<std::string>());
        }

        for (const auto& [pk, pv] : theirs["progression"].items())
        {
            if (!ours["progression"].contains(pk) && pv.contains("stage") &&
                newStageNames.count(pv["stage"].get<std::string>()))
            {
                ours["progression"][pk] = pv;
            }
        }
        SetX360Text(levelsPath, ours.dump(1));

        auto mergeJson = [&](const std::string& path, const std::set<std::string>& wanted) {
            OrderedJson a = ReadJson(path, false);
            OrderedJson b = ReadJson(path, true);
            for (const auto& [k, v] : b.items())
                if (wanted.count(k)) a[k] = v;
            SetX360Text(path, a.dump(1));
        };
        mergeJson("PROPERTIES\\BACKGROUNDS.JSON", backgrounds);
        mergeJson("PROPERTIES\\CHALLENGES.JSON", challenges);

        {
            OrderedJson a = ReadJson("PROPERTIES\\DIALOGS.JSON", false);
            OrderedJson b = ReadJson("PROPERTIES\\DIALOGS.JSON", true);
            for (const auto& [k, v] : b.items())
                if (!a.contains(k)) a[k] = v;
            SetX360Text("PROPERTIES\\DIALOGS.JSON", a.dump(1));
        }

        // Collision objects name their sprites directly in the binary level data.
        // They are not dependencies of the background PopAnims.
        std::set<std::string> boardImages;
        for (const auto& [path, bytes] : filesToAdd)
        {
            if (path.size() < 4 || UpperAscii(path.substr(path.size() - 4)) != ".LVL") continue;
            if (!CollectBoardImages(bytes, boardImages, error)) return false;
        }
        std::vector<std::string> missing;
        for (const auto& id : boardImages)
        {
            if (slots.count(id)) continue;
            if (!ps4Res.count(id))
            {
                error = "DLC level references a missing board image: " + id;
                return false;
            }
            missing.push_back(id);
        }
        if (!ExtendComposite("Board", missing, {}, "", nullptr, error)) return false;
        for (const auto& id : missing)
        {
            if (!slots.count(id))
            {
                error = "Board image was omitted from the DLC manifest: " + id;
                return false;
            }
        }

        if (!AddPlainFiles("LoadingThread", filesToAdd, error)) return false;
        if (!ExtendComposite("InterfaceAreaSelect", areaAnims, {}, "", nullptr, error)) return false;

        std::vector<std::string> validThumbs;
        for (const auto& t : thumbs) if (ps4Res.count(t)) validThumbs.push_back(t);
        if (!ExtendComposite("LevelThumbnails", validThumbs, thumbRename, "", nullptr, error)) return false;

        for (const auto& bg : backgrounds)
        {
            std::string cname = "BG_" + UpperAscii(bg);
            if (!HaveGroupCI(cname))
            {
                error.clear();
                AddComposite(cname, error);
                if (!error.empty()) return false;
            }
        }
        return true;
    }

    bool DoStrings(std::string& error)
    {
        std::regex rx(R"rx([ \t]*<string id="([^"]+)">([\s\S]*?)</string>[ \t]*\r?\n)rx");
        for (const auto& g : x360.rsgs)
        {
            std::vector<PacketFileEntry> pfs;
            if (!x360.ReadPacketFiles(g, pfs)) continue;
            for (const auto& e : pfs)
            {
                if (e.type != 0) continue;
                std::string up = UpperAscii(e.path);
                const std::string suf = "STRINGS\\STRINGS.XML";
                if (up.size() < suf.size() || up.compare(up.size() - suf.size(), suf.size(), suf) != 0) continue;
                if (!ps4.FindGroup(g.name)) continue;

                std::vector<uint8_t> rawOurs, rawTheirs;
                if (!x360.ReadFile(g.name, e.path, rawOurs) || !ps4.ReadFile(g.name, e.path, rawTheirs)) continue;
                std::string ours = StripUtf8Bom(rawOurs);
                std::string theirs = StripUtf8Bom(rawTheirs);

                std::unordered_map<std::string, std::string> have;
                for (auto it = std::sregex_iterator(ours.begin(), ours.end(), rx); it != std::sregex_iterator(); ++it)
                    have[(*it)[1].str()] = (*it)[2].str();

                auto isBlank = [](const std::string& s) {
                    for (unsigned char c : s) if (!std::isspace(c)) return false;
                    return true;
                };

                // PS4 speech-bubble strings are authored for 1080p auto-wrapping (up to ~46 chars/line)
                // and often end with trailing CR/LF. Xbox 360 renders each literal \n line verbatim
                // inside a ~32-char bubble, so strip trailing CR/LF and balanced-wrap long DLC lines.
                auto formatSpeechBubble = [](const std::string& raw) -> std::string {
                    std::string s = raw;
                    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
                        s.pop_back();
                    // Strip raw CR/LF inside XML text; literal \n sequences control line breaks.
                    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
                    std::replace(s.begin(), s.end(), '\n', ' ');

                    auto visibleLen = [](const std::string& str) -> size_t {
                        size_t n = 0;
                        for (size_t i = 0; i < str.size();)
                        {
                            if (str[i] == '^')
                            {
                                size_t close = str.find('^', i + 1);
                                if (close != std::string::npos && close - i <= 16) { i = close + 1; continue; }
                            }
                            unsigned char c = static_cast<unsigned char>(str[i++]);
                            if ((c & 0xC0u) != 0x80u) ++n; // count UTF-8 codepoints
                        }
                        return n;
                    };

                    std::vector<std::string> origLines;
                    for (size_t pos = 0;;)
                    {
                        size_t nl = s.find("\\n", pos);
                        if (nl == std::string::npos) { origLines.push_back(s.substr(pos)); break; }
                        origLines.push_back(s.substr(pos, nl - pos));
                        pos = nl + 2;
                    }

                    constexpr size_t kMaxChars = 34;
                    std::vector<std::string> outLines;
                    for (const auto& line : origLines)
                    {
                        size_t totalVis = visibleLen(line);
                        if (totalVis <= kMaxChars)
                        {
                            outLines.push_back(line);
                            continue;
                        }
                        // Split into space-delimited tokens (keeping ^tag^ attached to words).
                        std::vector<std::string> words;
                        std::vector<size_t> wlens;
                        size_t i = 0;
                        while (i < line.size())
                        {
                            while (i < line.size() && line[i] == ' ') ++i;
                            if (i >= line.size()) break;
                            size_t j = i;
                            while (j < line.size() && line[j] != ' ')
                            {
                                if (line[j] == '^')
                                {
                                    size_t close = line.find('^', j + 1);
                                    if (close != std::string::npos && close - j <= 16) { j = close + 1; continue; }
                                }
                                ++j;
                            }
                            std::string w = line.substr(i, j - i);
                            wlens.push_back(visibleLen(w));
                            words.push_back(std::move(w));
                            i = j;
                        }
                        if (words.size() <= 1) { outLines.push_back(line); continue; }

                        size_t numLines = (totalVis + kMaxChars - 1) / kMaxChars;
                        size_t target = (totalVis + numLines - 1) / numLines;
                        std::string cur = words[0];
                        size_t curLen = wlens[0];
                        for (size_t wi = 1; wi < words.size(); ++wi)
                        {
                            size_t nextLen = curLen + 1 + wlens[wi];
                            // Break when adding the next word would exceed max, or exceeds target
                            // more than breaking here would undershoot target (for balanced lines).
                            bool tooLong = nextLen > kMaxChars + 2;
                            bool betterBreak = curLen >= target ||
                                               (nextLen > target && (nextLen - target) > (target - curLen));
                            if (tooLong || betterBreak)
                            {
                                outLines.push_back(std::move(cur));
                                cur = words[wi];
                                curLen = wlens[wi];
                            }
                            else
                            {
                                cur.push_back(' ');
                                cur += words[wi];
                                curLen = nextLen;
                            }
                        }
                        if (!cur.empty()) outLines.push_back(std::move(cur));
                    }

                    std::string result;
                    for (size_t idx = 0; idx < outLines.size(); ++idx)
                    {
                        if (idx) result += "\\n";
                        result += outLines[idx];
                    }
                    return result;
                };

                std::string added;
                for (auto it = std::sregex_iterator(theirs.begin(), theirs.end(), rx); it != std::sregex_iterator(); ++it)
                {
                    std::string k = (*it)[1].str(), v = (*it)[2].str();
                    if (k.rfind("SpeechBubble", 0) == 0) v = formatSpeechBubble(v);
                    std::string ku = UpperAscii(k);
                    bool isDlcKey = (ku.find("_DLC2") != std::string::npos || ku.find("_DLC3") != std::string::npos);
                    auto hit = have.find(k);
                    if (hit == have.end())
                    {
                        added += "  <string id=\"" + k + "\">" + v + "</string>\r\n";
                    }
                    else if ((isBlank(hit->second) || (isDlcKey && hit->second != v)) && !isBlank(v))
                    {
                        std::string oldTag = "<string id=\"" + k + "\">" + hit->second + "</string>";
                        std::string newTag = "<string id=\"" + k + "\">" + v + "</string>";
                        if (auto pos = ours.find(oldTag); pos != std::string::npos)
                            ours.replace(pos, oldTag.size(), newTag);
                    }
                }
                if (auto endPos = ours.rfind("</strings>"); endPos != std::string::npos)
                    ours.insert(endPos, added);

                std::vector<uint8_t> bytes;
                bytes.insert(bytes.end(), { 0xEF, 0xBB, 0xBF });
                bytes.insert(bytes.end(), ours.begin(), ours.end());
                if (!writer->ReplaceFiles(g.name, { { e.path, std::move(bytes) } }, error)) return false;
            }
        }
        return true;
    }

    bool DoMultiplayer(std::string& error)
    {
        uint32_t cw = 270, ch = 282;
        if (const RtonValue* gs = manifest.Get("groups"))
        {
            for (const auto& g : gs->arrItems)
                if (const RtonValue* rs = g.Get("resources"))
                    for (const auto& e : rs->arrItems)
                        if (e.Get("id") && e.Get("id")->AsStr() == "IMAGE_MASTERS_BJORN_MULTIPLAYER_LOBBY_COSTUME1" &&
                            e.Get("aw") && e.Get("ah"))
                        {
                            cw = uint32_t(e.Get("aw")->AsInt());
                            ch = uint32_t(e.Get("ah")->AsInt());
                        }
        }
        std::regex lobbyPicRx("^IMAGE_MASTERS_(WENDY|JIMMY)_MULTIPLAYER_LOBBY_COSTUME[0-9]+$");
        for (auto [comp, word] : std::vector<std::pair<std::string, std::string>>{
                 { "Characters", "MULTIPLAYER_LOBBY" },
                 { "MultiplayerInGameCharacters", "MULTIPLAYER_PEGPARTY" } })
        {
            std::vector<std::string> ids;
            std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> sizes;
            for (const auto& kv : ps4Res)
            {
                std::string u = UpperAscii(kv.first);
                if (u.find(word) != std::string::npos &&
                    (u.find("_WENDY_") != std::string::npos || u.find("_JIMMY_") != std::string::npos))
                {
                    ids.push_back(kv.first);
                    if (std::regex_match(kv.first, lobbyPicRx)) sizes[kv.first] = { cw, ch };
                }
            }
            std::sort(ids.begin(), ids.end());
            if (!ExtendComposite(comp, ids, {}, "", sizes.empty() ? nullptr : &sizes, error)) return false;
        }

        // Restore the 5 base-game levels cut from Peg Party on Xbox 360 (Gimme, Clouds, Conveyor,
        // Tumble, Lagoon) and point Bodies to nightswamp_level06_mp to match PS4.
        const std::string mpPath = "LEVELS\\MULTIPLAYER.JSON";
        OrderedJson ours = ReadJson(mpPath, false);
        OrderedJson theirs = ReadJson(mpPath, true);
        if (ours.is_object() && theirs.is_object() &&
            ours.contains("levels") && theirs.contains("levels") &&
            ours.contains("party") && theirs.contains("party"))
        {
            static const std::unordered_set<std::string> kRestoredLevels = {
                "Gimme", "Clouds", "Conveyor", "Tumble", "Lagoon"
            };

            // Add missing level definitions (e.g. Gimme) from PS4.
            std::unordered_set<std::string> haveLvlLower;
            for (const auto& [k, _] : ours["levels"].items())
                haveLvlLower.insert(UpperAscii(k));
            for (const auto& k : kRestoredLevels)
            {
                if (!haveLvlLower.count(UpperAscii(k)) && theirs["levels"].contains(k))
                {
                    ours["levels"][k] = theirs["levels"][k];
                    haveLvlLower.insert(UpperAscii(k));
                }
            }

            // Match PS4: Bodies uses the lighter nightswamp_level06_mp background in multiplayer.
            if (ours["levels"].contains("Bodies") && theirs["levels"].contains("Bodies") &&
                theirs["levels"]["Bodies"].contains("background"))
            {
                ours["levels"]["Bodies"]["background"] = theirs["levels"]["Bodies"]["background"];
            }

            // Rebuild party list preserving PS4 ordering for base-game levels + any existing entries.
            std::unordered_set<std::string> havePartyLower;
            for (const auto& v : ours["party"])
                if (v.is_string()) havePartyLower.insert(UpperAscii(v.get<std::string>()));
            for (const auto& v : theirs["party"])
            {
                if (!v.is_string()) continue;
                std::string name = v.get<std::string>();
                if (kRestoredLevels.count(name) && !havePartyLower.count(UpperAscii(name)))
                {
                    ours["party"].push_back(name);
                    havePartyLower.insert(UpperAscii(name));
                }
            }

            SetX360Text(mpPath, ours.dump(1));
        }
        return true;
    }

    bool DoRestoredBackgrounds(std::string& error)
    {
        // Base-game level backgrounds whose PopAnim timelines or animated layers were cut/simplified
        // for the Xbox 360 port compared to PS4.
        static const char* kCutBackgrounds[] = {
            "BG_ARCTIC_LEVEL01",
            "BG_ARCTIC_LEVEL02",
            "BG_ARCTIC_LEVEL03",
            "BG_ARCTIC_LEVEL04",
            "BG_ARCTIC_LEVEL05",
            "BG_ARCTIC_LEVEL07",
            "BG_ARCTIC_LEVEL08",
            "BG_ARCTIC_LEVEL10",
            "BG_JUNKCAVES_LEVEL01",
            "BG_JUNKCAVES_LEVEL04",
            "BG_JUNKCAVES_LEVEL08",
            "BG_MOUNTAINPASS_LEVEL02",
            "BG_MOUNTAINPASS_LEVEL06",
            "BG_MOUNTAINPASS_LEVEL07",
            "BG_MOUNTAINPASS_LEVEL08",
            "BG_MOUNTAINPASS_LEVEL09",
            "BG_NIGHTSWAMP_LEVEL01",
            "BG_NIGHTSWAMP_LEVEL02",
            "BG_NIGHTSWAMP_LEVEL03",
            "BG_NIGHTSWAMP_LEVEL04",
            "BG_NIGHTSWAMP_LEVEL05",
            "BG_NIGHTSWAMP_LEVEL06",
            "BG_NIGHTSWAMP_LEVEL08",
            "BG_NIGHTSWAMP_LEVEL09",
            "BG_NIGHTSWAMP_LEVEL10",
        };

        std::unordered_map<std::string, std::pair<std::string, std::string>> x360Res;
        if (const RtonValue* gs = manifest.Get("groups"))
        {
            for (const auto& g : gs->arrItems)
            {
                std::string gid = g.Get("id") ? g.Get("id")->AsStr() : "";
                if (const RtonValue* rs = g.Get("resources"))
                    for (const auto& e : rs->arrItems)
                        if (e.Get("id") && e.Get("path"))
                            x360Res[e.Get("id")->AsStr()] = { gid, JoinBackslash(*e.Get("path")) };
            }
        }

        uint32_t restoredCount = 0;
        uint32_t addedSprites = 0;
        for (const char* compName : kCutBackgrounds)
        {
            std::string commonGrp = std::string(compName) + "_Common";
            const RsgRecord* xCommon = x360.FindGroup(commonGrp);
            const RsgRecord* pCommon = ps4.FindGroup(commonGrp);
            if (!xCommon || !pCommon) continue;

            // Find the PopAnim resource in this composite's _Common group.
            const RtonValue* pGrpRton = nullptr;
            auto pgit = ps4Groups.find(commonGrp);
            if (pgit != ps4Groups.end()) pGrpRton = pgit->second;
            if (!pGrpRton) continue;

            const RtonValue* prs = pGrpRton->Get("resources");
            if (!prs) continue;

            std::vector<std::string> missingImgs;
            bool replacedAny = false;
            for (const auto& e : prs->arrItems)
            {
                if (!e.Get("type") || e.Get("type")->AsStr() != "PopAnim") continue;
                if (!e.Get("id") || !e.Get("path")) continue;
                std::string rid = e.Get("id")->AsStr();
                auto xit = x360Res.find(rid);
                if (xit == x360Res.end()) continue;

                std::vector<uint8_t> ps4Pam;
                if (!ps4.ReadFile(commonGrp, JoinBackslash(*e.Get("path")), ps4Pam)) continue;

                groupFiles[xit->second.first][xit->second.second] = ps4Pam;
                replacedAny = true;

                for (const auto& img : ExtractPamImages(ps4Pam))
                    if (!slots.count(img) && ps4Res.count(img))
                        missingImgs.push_back(img);
            }

            if (!replacedAny) continue;
            ++restoredCount;

            if (!missingImgs.empty())
            {
                std::sort(missingImgs.begin(), missingImgs.end());
                missingImgs.erase(std::unique(missingImgs.begin(), missingImgs.end()), missingImgs.end());
                addedSprites += uint32_t(missingImgs.size());
                if (!ExtendComposite(compName, missingImgs, {}, commonGrp, nullptr, error))
                    return false;
            }
        }
        Log("[ps4] restored %u PS4 background animations (+%u missing sprites)", restoredCount, addedSprites);
        return true;
    }

    bool DoSelect(std::string& error)
    {
        std::regex newRx("^POPANIM_MASTERS_(WENDY|JIMMY)_MASTER_SELECT_(BUTTON|COSTUMES)$");
        std::vector<std::string> newIds;
        for (const auto& kv : ps4Res)
            if (std::regex_match(kv.first, newRx)) newIds.push_back(kv.first);
        std::sort(newIds.begin(), newIds.end());
        if (!ExtendComposite("Characters", newIds, {}, "", nullptr, error)) return false;

        std::unordered_map<std::string, std::pair<std::string, const RtonValue*>> x360Res;
        if (const RtonValue* gs = manifest.Get("groups"))
            for (const auto& g : gs->arrItems)
            {
                std::string gid = g.Get("id") ? g.Get("id")->AsStr() : "";
                if (const RtonValue* rs = g.Get("resources"))
                    for (const auto& e : rs->arrItems)
                        if (e.Get("id")) x360Res[e.Get("id")->AsStr()] = { gid, &e };
            }

        auto replaceFromPs4 = [&](const std::string& rid, std::vector<std::string>& outMissingImgs) {
            auto xit = x360Res.find(rid);
            auto pit = ps4Res.find(rid);
            if (xit == x360Res.end() || pit == ps4Res.end()) return;
            const RtonValue* pPath = pit->second.second->Get("path");
            const RtonValue* xPath = xit->second.second->Get("path");
            if (!pPath || !xPath) return;
            std::vector<uint8_t> data;
            if (!ps4.ReadFile(pit->second.first, JoinBackslash(*pPath), data)) return;
            groupFiles[xit->second.first][JoinBackslash(*xPath)] = data;
            for (const auto& img : ExtractPamImages(data))
                if (!slots.count(img)) outMissingImgs.push_back(img);
        };

        std::vector<std::string> charImgs;
        for (const char* m : { "BJORN", "JEFFREY", "BERG", "GNORMAN", "LUNA" })
            replaceFromPs4(std::string("POPANIM_MASTERS_") + m + "_MASTER_SELECT_COSTUMES", charImgs);
        std::sort(charImgs.begin(), charImgs.end());
        charImgs.erase(std::unique(charImgs.begin(), charImgs.end()), charImgs.end());
        if (!ExtendComposite("Characters", charImgs, {}, "Characters_Common", nullptr, error)) return false;

        std::vector<std::string> panelImgs;
        replaceFromPs4("POPANIM_FRONT_END_UI_LEVEL_MASTER_SELECT_SLIDERS_LEVEL_MASTER_SELECT_MAINFULE2_SLIDERS", panelImgs);
        std::sort(panelImgs.begin(), panelImgs.end());
        panelImgs.erase(std::unique(panelImgs.begin(), panelImgs.end()), panelImgs.end());
        if (!panelImgs.empty())
            if (!ExtendComposite("InterfaceMasterSelect", panelImgs, {}, "InterfaceMasterSelect_Common", nullptr, error))
                return false;
        return true;
    }

    bool DoVideos(std::string& error)
    {
        std::unordered_map<std::string, std::vector<uint8_t>> vids, subs;
        for (const char* name : { "WENDY_INTRO", "JIMMY_INTRO", "CHALLENGE_INTRO_WENDY", "CHALLENGE_INTRO_JIMMY" })
        {
            std::string vp = std::string("VIDEO\\") + name + ".BK2";
            std::vector<uint8_t> data;
            if (ps4.ReadFile("Videos", vp, data) && data.size() >= 44 &&
                std::memcmp(data.data(), "KB2", 3) == 0)
            {
                vids[vp] = std::move(data);
                std::string sp = std::string("SUBTITLES\\") + name + ".JSON";
                std::vector<uint8_t> sdata;
                if (ps4.ReadFile("Subtitles", sp, sdata))
                    subs[sp] = std::move(sdata);
            }
        }
        if (!vids.empty() && !AddPlainFiles("Videos", vids, error)) return false;
        if (!subs.empty() && !AddPlainFiles("Subtitles", subs, error)) return false;
        return true;
    }

    bool DoUnlocks()
    {
        const std::string path = "PROPERTIES\\UNLOCKS.JSON";
        OrderedJson ours = ReadJson(path, false);
        OrderedJson theirs = ReadJson(path, true);
        OrderedJson masters = ReadJson("PROPERTIES\\MASTERS.JSON", false);
        OrderedJson levels = ReadJson("LEVELS\\LEVELS.JSON", false);
        const auto& areas = levels["stories"]["STORY_NAME_ADVENTURE"]["areas"];

        std::unordered_set<std::string> stageSet, areaSet, chalSet, masterSet;
        for (const auto& [ak, av] : areas.items())
        {
            areaSet.insert(ak);
            if (av.contains("challengesId")) chalSet.insert(av["challengesId"].get<std::string>());
            for (const auto& [sk, _] : av["stages"].items()) stageSet.insert(sk);
        }
        for (const auto& [mk, _] : masters.items()) masterSet.insert(mk);

        auto keepCostume = [&](const std::string& k) {
            for (const auto& [_, info] : masters.items())
            {
                std::string pfx = info["group"].get<std::string>() + "_";
                if (k.rfind(pfx, 0) == 0)
                {
                    std::string rest = k.substr(pfx.size());
                    for (const auto& c : info["costumes"])
                        if (c == rest) return true;
                }
            }
            return false;
        };

        auto stripPurchase = [](const OrderedJson& rule) {
            OrderedJson out = OrderedJson::object();
            bool hasReq = false;
            for (const auto& [rk, rv] : rule.items())
            {
                if (rk.rfind("requiredPurchase", 0) == 0) continue;
                if (rk.rfind("required", 0) == 0) hasReq = true;
                out[rk] = rv;
            }
            return hasReq ? out : OrderedJson::object();
        };

        auto processSection = [&](const char* sec, auto keepFn) {
            if (!ours.contains(sec)) ours[sec] = OrderedJson::object();
            if (theirs.contains(sec))
            {
                for (const auto& [k, rule] : theirs[sec].items())
                    if (!ours[sec].contains(k) && keepFn(k))
                        ours[sec][k] = stripPurchase(rule);
            }
            for (auto& [k, rule] : ours[sec].items())
            {
                if (!keepFn(k) || !rule.is_object()) continue;
                bool hasPurch = false;
                for (const auto& [rk, _] : rule.items())
                    if (rk.rfind("requiredPurchase", 0) == 0) hasPurch = true;
                if (hasPurch) rule = stripPurchase(rule);
            }
        };

        processSection("levels", [&](const std::string& k) { return stageSet.count(k) != 0; });
        processSection("areas", [&](const std::string& k) { return areaSet.count(k) != 0; });
        processSection("challenges", [&](const std::string& k) { return chalSet.count(k) != 0; });
        processSection("masters", [&](const std::string& k) { return masterSet.count(k) != 0; });
        processSection("costumes", keepCostume);

        SetX360Text(path, ours.dump(1));
        return true;
    }

    bool WriteOut(const std::filesystem::path& outPath, DlcBuildStats* stats, std::string& error)
    {
        manifest.Set("slot_count", RtonNum(nextSlot));
        if (!writer->ReplaceFiles("__MANIFESTGROUP__",
                                  { { "PROPERTIES\\RESOURCES.RTON", EncodeRton(manifest, manifestVer) } }, error))
            return false;

        std::unordered_map<std::string, std::unordered_map<std::string, std::vector<uint8_t>>> changes;
        for (const auto& kv : initFiles)
            changes[HomeOf(kv.first)][kv.first] = std::vector<uint8_t>(kv.second.begin(), kv.second.end());
        for (const auto& kv : initRaw)
            changes["Init_Common"][kv.first] = kv.second;
        for (const auto& gkv : groupFiles)
            for (const auto& fkv : gkv.second)
                changes[gkv.first][fkv.first] = fkv.second;

        for (const auto& gkv : changes)
            if (!gkv.second.empty() && !writer->ReplaceFiles(gkv.first, gkv.second, error))
                return false;

        if (!writer->Write(outPath, error)) return false;

        if (stats)
        {
            std::error_code ec;
            stats->groupsTotal = uint32_t(manifest.Get("groups") ? manifest.Get("groups")->arrItems.size() : 0);
            stats->slotsAdded = nextSlot - firstSlot;
            stats->outputBytes = std::filesystem::file_size(outPath, ec);
        }
        return true;
    }
};

} // namespace

bool BuildMagicalMastersMod(const std::filesystem::path& x360RsbPath,
                            const std::filesystem::path& ps4RsbPath,
                            const std::filesystem::path& outRsbPath,
                            const DlcProgressCallback& progress,
                            const std::atomic<bool>* cancel,
                            DlcBuildStats* outStats,
                            std::string& error)
{
    constexpr uint32_t kTotalSteps = 12;
    std::string curStep;
    auto step = [&](uint32_t s, const char* msg) -> bool {
        curStep = msg;
        if (cancel && cancel->load(std::memory_order_relaxed)) { error = "Cancelled."; return false; }
        if (progress) progress(s, kTotalSteps, msg);
        return true;
    };

    try
    {
        ModContext mod;
        if (!step(0, "Opening RSB archives...")) return false;
        if (!mod.Init(x360RsbPath, ps4RsbPath, error)) return false;

        if (!step(1, "Converting Garden & Spooky costumes...")) return false;
        if (!mod.DoCostumes(error)) return false;

        if (!step(2, "Converting Windy the Fairy...")) return false;
        if (!mod.DoMaster(kWindySpec, error)) return false;

        if (!step(3, "Converting Jimmy Lightning...")) return false;
        if (!mod.DoMaster(kJimmySpec, error)) return false;

        if (!step(4, "Converting Areas 7 & 8 levels & backgrounds...")) return false;
        if (!mod.DoLevels(error)) return false;

        if (!step(5, "Restoring full PS4 background animations...")) return false;
        if (!mod.DoRestoredBackgrounds(error)) return false;

        if (!step(6, "Merging localized string tables...")) return false;
        if (!mod.DoStrings(error)) return false;

        if (!step(7, "Converting multiplayer lobby art & levels...")) return false;
        if (!mod.DoMultiplayer(error)) return false;

        if (!step(8, "Updating Select a Master screen...")) return false;
        if (!mod.DoSelect(error)) return false;

        if (!step(9, "Copying intro & trial videos...")) return false;
        if (!mod.DoVideos(error)) return false;

#ifdef PEGGLE2_HAVE_FFMPEG
        if (!step(10, "Decoding PS4 voices, SFX & music (ATRAC9 -> PCM)...")) return false;
        {
            AudioBuildCallbacks acb;
            acb.addPlainFiles = [&](const std::string& grp,
                                    const std::unordered_map<std::string, std::vector<uint8_t>>& files,
                                    std::string& err) {
                return mod.AddPlainFiles(grp, files, err);
            };
            acb.onStatus = [&](const std::string& s) {
                curStep = s;
                if (progress) progress(10, kTotalSteps, s);
            };
            acb.cancel = cancel;
            AudioBuildStats astats{};
            if (!AddPs4SoundAndMusic(mod.x360, mod.ps4, *mod.writer, mod.manifest,
                                     mod.slots, mod.nextSlot, mod.haveGroups, acb, &astats, error))
                return false;
        }
#endif

        if (!step(11, "Updating unlocks & writing modded main.rsb...")) return false;
        mod.DoUnlocks();
        if (!mod.WriteOut(outRsbPath, outStats, error)) return false;

        if (progress) progress(kTotalSteps, kTotalSteps, "Magical Masters DLC built");
        return true;
    }
    catch (const std::exception& ex)
    {
        error = curStep + ": " + ex.what();
        return false;
    }
}

} // namespace peggle2::ps4
