// Install the game from the player's own Xbox Live Arcade package (STFS "LIVE"/"CON"/"PIRS"):
// checks the title ID, extracts every file into game\ next to the executable (the same block
// layout as tools/stfs_extract.py: interleaved level 0/1/2 hash tables, one or two table copies),
// then checks that Default.xex arrived. Used by the launcher's Install button.
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "achievements.h"
#include "hd_pack.h"
#include "ps4/fpkg.h"
#include "ps4/hd_builder.h"
#include "ps4/hd_source.h"
#include "ps4/dlc_builder.h"

#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <commdlg.h>
#endif

namespace
{
    constexpr uint32_t kTitleId = 0x58411436, kContentArcade = 0x000D0000;
    constexpr uint32_t kBlock = 0x1000, kL0 = 0xAA, kL1 = 0xAA * 0xAA;

    uint32_t BE32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
    uint32_t U24LE(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16; }

    struct Entry { std::string name; bool dir, consecutive; uint32_t blocks, start, size; int parent; };

    class Stfs
    {
    public:
        bool Open(const std::filesystem::path& path, std::string& error)
        {
            f.open(path, std::ios::binary);
            uint8_t hdr[0x971A] = {};
            if (!f.read((char*)hdr, sizeof(hdr))) { error = "The file is too small to be an Xbox 360 package."; return false; }
            if (memcmp(hdr, "LIVE", 4) && memcmp(hdr, "CON ", 4) && memcmp(hdr, "PIRS", 4))
            { error = "This is not an Xbox 360 package (LIVE/CON/PIRS)."; return false; }
            headerSize = BE32(hdr + 0x340);
            contentType = BE32(hdr + 0x344);
            titleId = BE32(hdr + 0x360);
            const uint8_t* vd = hdr + 0x379;
            blockSep = vd[2];
            ftBlockCount = uint32_t(vd[3]) | uint32_t(vd[4]) << 8;
            ftBlock = U24LE(vd + 5);
            totalBlocks = BE32(vd + 0x1C);
            sex = (~blockSep) & 1;
            step0 = sex == 0 ? 0xAB : 0xAC;
            step1 = sex == 0 ? 0x718F : 0x723A;
            first = (headerSize + 0xFFF) & 0xFFFFF000u;
            top = totalBlocks <= kL0 ? 0 : totalBlocks <= kL1 ? 1 : 2;
            return true;
        }

        uint32_t titleId = 0, contentType = 0;

        bool Entries(std::vector<Entry>& out)
        {
            std::vector<uint8_t> raw;
            uint32_t b = ftBlock;
            for (uint32_t i = 0; i < ftBlockCount; i++)
            {
                std::vector<uint8_t> blk(kBlock);
                if (!ReadBlock(b, blk.data())) return false;
                raw.insert(raw.end(), blk.begin(), blk.end());
                b = Next(b);
            }
            for (size_t i = 0; i + 0x40 <= raw.size(); i += 0x40)
            {
                const uint8_t* e = raw.data() + i;
                uint8_t flags = e[0x28];
                uint32_t nlen = flags & 0x3F;
                if (!nlen) break;
                Entry en;
                en.name.assign((const char*)e, nlen);
                en.dir = flags & 0x80;
                en.consecutive = flags & 0x40;
                en.blocks = U24LE(e + 0x29);
                en.start = U24LE(e + 0x2F);
                en.parent = int16_t(uint16_t(e[0x32] << 8 | e[0x33]));
                en.size = BE32(e + 0x34);
                out.push_back(en);
            }
            return true;
        }

        bool ReadBlock(uint32_t b, uint8_t* dst)
        {
            f.clear();
            f.seekg(std::streamoff(BlockAddr(b)));
            return bool(f.read((char*)dst, kBlock));
        }

        uint32_t Next(uint32_t b)
        {
            uint32_t active = (blockSep >> 1) & 1;
            for (int level = top; level > 0; level--)
            {
                const uint8_t* t = Table(b, level, active);
                uint32_t div = level == 1 ? kL0 : kL1;
                uint32_t idx = (b / div) % kL0;
                active = (t[idx * 0x18 + 0x14] >> 6) & 1;
            }
            const uint8_t* t = Table(b, 0, active);
            const uint8_t* e = t + (b % kL0) * 0x18;
            return uint32_t(e[0x15]) << 16 | uint32_t(e[0x16]) << 8 | e[0x17];
        }

    private:
        std::ifstream f;
        uint32_t headerSize = 0, ftBlockCount = 0, ftBlock = 0, totalBlocks = 0, first = 0, step0 = 0, step1 = 0;
        uint8_t blockSep = 0;
        int sex = 0, top = 0;
        std::map<uint64_t, std::vector<uint8_t>> cache;

        uint64_t DataBacking(uint64_t b) const
        {
            uint64_t r = (((b + kL0) / kL0) << sex) + b;
            if (b < kL0) return r;
            if (b < kL1) return r + (((b + kL1) / kL1) << sex);
            return (uint64_t(1) << sex) + r + (((b + kL1) / kL1) << sex);
        }
        uint64_t BlockAddr(uint64_t b) const { return (DataBacking(b) << 12) + first; }
        uint64_t HashBacking(uint64_t b, int level) const
        {
            if (level == 0)
            {
                uint64_t n = (b / kL0) * step0;
                if (b >= kL0)
                {
                    n += ((b / kL1) + 1) << sex;
                    if (b >= kL1) n += uint64_t(1) << sex;
                }
                return n;
            }
            if (level == 1) return b < kL1 ? step0 : (b / kL1) * step1 + (uint64_t(1) << sex);
            return step1;
        }
        const uint8_t* Table(uint64_t b, int level, uint32_t active)
        {
            uint64_t addr = (HashBacking(b, level) << 12) + first;
            if (sex == 1 && active) addr += kBlock;
            auto it = cache.find(addr);
            if (it != cache.end()) return it->second.data();
            if (cache.size() > 64) cache.clear();
            std::vector<uint8_t> t(kBlock);
            f.clear();
            f.seekg(std::streamoff(addr));
            f.read((char*)t.data(), kBlock);
            return cache.emplace(addr, std::move(t)).first->second.data();
        }
    };

    std::atomic<uint64_t> g_done{ 0 }, g_total{ 1 };
    std::atomic<bool> g_finished{ false };
    std::string g_error;

    void Extract(std::filesystem::path package, std::filesystem::path out)
    {
        Stfs s;
        std::string err;
        std::vector<Entry> ents;
        if (!s.Open(package, err)) { g_error = err; g_finished = true; return; }
        if (s.titleId != kTitleId || s.contentType != kContentArcade)
        {
            char buf[200];
            snprintf(buf, sizeof(buf), "This package is not Peggle 2 for Xbox Live Arcade (title %08X, content type %08X; expected %08X, %08X).",
                     s.titleId, s.contentType, kTitleId, kContentArcade);
            g_error = buf;
            g_finished = true;
            return;
        }
        if (!s.Entries(ents)) { g_error = "Could not read the package's file table."; g_finished = true; return; }
        uint64_t total = 0;
        for (auto& e : ents) if (!e.dir) total += e.size;
        g_total = total ? total : 1;
        std::vector<uint8_t> blk(kBlock);
        for (auto& e : ents)
        {
            std::filesystem::path rel;
            std::vector<std::string> parts{ e.name };
            for (int p = e.parent; p >= 0 && p < int(ents.size()); p = ents[size_t(p)].parent) parts.push_back(ents[size_t(p)].name);
            for (auto it = parts.rbegin(); it != parts.rend(); ++it) rel /= *it;
            std::filesystem::path dst = out / rel;
            std::error_code ec;
            if (e.dir) { std::filesystem::create_directories(dst, ec); continue; }
            std::filesystem::create_directories(dst.parent_path(), ec);
            std::ofstream o(dst, std::ios::binary | std::ios::trunc);
            if (!o) { g_error = "Cannot write " + dst.string(); g_finished = true; return; }
            uint32_t remaining = e.size, b = e.start;
            for (uint32_t i = 0; i < e.blocks && remaining; i++)
            {
                if (!s.ReadBlock(b, blk.data())) { g_error = "The package is truncated or damaged (" + rel.string() + ")."; g_finished = true; return; }
                uint32_t n = std::min(remaining, kBlock);
                o.write((const char*)blk.data(), n);
                remaining -= n;
                g_done += n;
                if (remaining) b = e.consecutive ? b + 1 : s.Next(b);
            }
        }
        if (!std::filesystem::exists(out / "Default.xex")) g_error = "The package did not contain Default.xex.";
        g_finished = true;
    }
}

// Ask for the package file (the system's file picker). The settings overlay then installs it
// with InstallGamePackageFrom and shows InstallProgress.
bool PickGamePackage(void* owner, std::filesystem::path& chosen)
{
#ifdef _WIN32
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{ sizeof(ofn) };
    ofn.hwndOwner = static_cast<HWND>(owner);
    ofn.lpstrTitle = L"Choose your Peggle 2 package (Xbox 360 content folder 58411436\\000D0000)";
    ofn.lpstrFilter = L"Xbox 360 package (all files)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    chosen = file;
    return true;
#else
    (void)owner;
    return peggle2::plat::PickFilePosix("Choose your Peggle 2 Xbox 360 package", chosen);
#endif
}

// RecompLauncher's setup step: `Peggle2.exe --prepare --game=<package or folder>`. No window and
// no questions: installs the player's copy into game\ (the same extraction as the Install button,
// or a copy of an extracted folder with Default.xex) and prints `progress <0..1> <text>` lines.
// Without --game, or when game\ already holds the install from that same package, it reports
// "Already installed". Exit code 0 when the game is installed, 1 when it failed (reason last).
namespace
{
    void PrintProgress(double f, const char* text)
    {
        printf("progress %.3f %s\n", f, text);
        fflush(stdout);
    }

    int FailPrepare(const std::string& why)
    {
        printf("%s\n", why.c_str());
        fflush(stdout);
        return 1;
    }

    std::string SourceStamp(const std::filesystem::path& p)
    {
        std::error_code ec;
        auto size = std::filesystem::file_size(p, ec);
        auto time = static_cast<long long>(std::filesystem::last_write_time(p, ec).time_since_epoch().count());
        return std::to_string(size) + " " + std::to_string(time);
    }
}

int PrepareInstall(const std::filesystem::path& input)
{
    namespace fs = std::filesystem;
    fs::path out = PortDir() / "game", marker = out / ".installed_from";
    std::error_code ec;
    bool installed = fs::exists(out / "Default.xex", ec);
    if (input.empty())
    {
        if (installed) { PrintProgress(1, "Already installed"); return 0; }
        return FailPrepare("No copy of Peggle 2 was given: pick your Xbox Live Arcade package and set up again.");
    }
    if (!fs::exists(input, ec)) return FailPrepare("Your copy was not found: " + input.string());
    std::string stamp = fs::is_directory(input, ec) ? "folder " + fs::absolute(input, ec).string() : SourceStamp(input);
    if (installed)
    {
        std::ifstream m(marker);
        std::string have;
        std::getline(m, have);
        if (have == stamp) { PrintProgress(1, "Already installed"); return 0; }
    }
    fs::remove(marker, ec);   // written again only once this install has finished

    if (fs::is_directory(input, ec))
    {
        // An extracted copy: copy its files into game\ (unless it is that folder already).
        if (!fs::exists(input / "Default.xex", ec)) return FailPrepare("That folder has no Default.xex: pick your Peggle 2 package or its extracted folder.");
        if (fs::equivalent(input, out, ec)) { PrintProgress(1, "Already installed"); return 0; }
        uint64_t total = 0, done = 0;
        for (auto& e : fs::recursive_directory_iterator(input, ec)) if (e.is_regular_file(ec)) total += e.file_size(ec);
        PrintProgress(0, "Copying the game files");
        auto last = peggle2::plat::TickMs();
        for (auto& e : fs::recursive_directory_iterator(input, ec))
        {
            fs::path dst = out / fs::relative(e.path(), input, ec);
            if (e.is_directory(ec)) { fs::create_directories(dst, ec); continue; }
            fs::create_directories(dst.parent_path(), ec);
            if (!fs::copy_file(e.path(), dst, fs::copy_options::overwrite_existing, ec))
                return FailPrepare("Could not copy " + e.path().filename().string() + " into the game folder (" + ec.message() + ").");
            done += e.file_size(ec);
            if (peggle2::plat::TickMs() - last > 500) { PrintProgress(double(done) / std::max<uint64_t>(total, 1), "Copying the game files"); last = peggle2::plat::TickMs(); }
        }
    }
    else
    {
        g_done = 0;
        g_total = 1;
        g_finished = false;
        g_error.clear();
        PrintProgress(0, "Installing the game from your package");
        std::thread worker(Extract, input, out);
        while (!g_finished)
        {
            peggle2::plat::SleepMs(500);
            PrintProgress(double(g_done.load()) / double(std::max<uint64_t>(g_total.load(), 1)), "Installing the game from your package");
        }
        worker.join();
        if (!g_error.empty()) return FailPrepare(g_error);
    }
    if (!fs::exists(out / "Default.xex", ec)) return FailPrepare("The install did not produce Default.xex.");
    std::ofstream(marker) << stamp << "\n";
    PrintProgress(1, "Installed");
    return 0;
}

// Extract a package file (picked, or dropped onto the start screen) into game\: blocks until done
// (the overlay calls it from a worker thread and shows InstallProgress meanwhile).
namespace { std::atomic<bool> g_installing{ false }; }

double InstallProgress()
{
    if (!g_installing.load()) return -1;
    return double(g_done.load()) / double(std::max<uint64_t>(g_total.load(), 1));
}

bool InstallGamePackageFrom(const std::filesystem::path& file, std::string& error)
{
    std::filesystem::path out = PortDir() / "game";
    g_done = 0;
    g_total = 1;
    g_finished = false;
    g_error.clear();
    g_installing = true;
    std::thread worker(Extract, std::filesystem::path(file), out);
    worker.join();
    g_installing = false;
    if (!g_error.empty())
    {
        Log("[install] failed: %s", g_error.c_str());
        error = g_error;
        return false;
    }
    InvalidateMagicalMastersCache();
    peggle2::hd::Reset();
    peggle2::plat::TrimHeap();
    Log("[install] installed %.1f MB into %s", g_done.load() / 1048576.0, out.string().c_str());
    return true;
}

// ---- Native C++ PS4 fPKG -> 1080p HD Pack installer (zero Python) ---------------------------
namespace
{
    std::atomic<bool> g_ps4Installing{ false };
    std::atomic<bool> g_ps4Cancel{ false };
    std::atomic<int> g_ps4ProgressPermille{ -1 };
    std::mutex g_ps4StatusLock;
    std::string g_ps4StatusText;

    void SetPs4Status(double frac, const std::string& text)
    {
        g_ps4ProgressPermille.store(std::clamp(int(frac * 1000.0), 0, 1000), std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(g_ps4StatusLock);
        g_ps4StatusText = text;
    }
}

void CancelPs4Install()
{
    g_ps4Cancel.store(true, std::memory_order_relaxed);
}

bool IsPs4InstallRunning()
{
    return g_ps4Installing.load(std::memory_order_acquire);
}

bool PickPs4Package(void* owner, std::filesystem::path& file)
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(owner);
    ofn.lpstrFilter = L"PS4 fPKG or main.rsb (*.pkg;*.rsb)\0*.pkg;*.rsb\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select PS4 Peggle 2: Magical Masters Edition (CUSA00743) fPKG or main.rsb";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return false;
    file = buf;
    return true;
#else
    (void)owner;
    return peggle2::plat::PickFilePosix("Select PS4 Peggle 2 fPKG or main.rsb", file, "PS4 fPKG or main.rsb", "*.pkg *.rsb");
#endif
}

double Ps4InstallProgress(std::string* outStatus)
{
    if (!g_ps4Installing.load(std::memory_order_relaxed)) return -1.0;
    if (outStatus)
    {
        std::lock_guard<std::mutex> g(g_ps4StatusLock);
        *outStatus = g_ps4StatusText;
    }
    return double(g_ps4ProgressPermille.load(std::memory_order_relaxed)) / 1000.0;
}

bool IsPs4PkgFile(const std::filesystem::path& file)
{
    std::FILE* fp = peggle2::plat::Fopen(file, "rb");
    if (!fp) return false;
    uint8_t magic[4]{};
    bool ok = std::fread(magic, 1, 4, fp) == 4 &&
              magic[0] == 0x7F && magic[1] == 'C' && magic[2] == 'N' && magic[3] == 'T';
    std::fclose(fp);
    return ok;
}

// Mode: 0 = DLC + 1080p HD (both), 1 = Magical Masters DLC only, 2 = 1080p HD textures only.
bool InstallPs4ContentFrom(const std::filesystem::path& ps4Input, const std::filesystem::path& gameDir,
                           int mode, std::string& summary, std::string& error)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path x360Rsb = gameDir / "main.rsb";
    if (!fs::is_regular_file(x360Rsb, ec))
    {
        error = "Base Xbox 360 game is not installed yet (missing game\\main.rsb).";
        return false;
    }

    const bool wantDlc = (mode == 0 || mode == 1);
    const bool wantHd  = (mode == 0 || mode == 2);

    g_ps4Cancel.store(false, std::memory_order_relaxed);
    g_ps4Installing.store(true, std::memory_order_release);
#ifdef _WIN32
    const int prevPrio = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    struct PrioGuard { int prev; ~PrioGuard() { SetThreadPriority(GetCurrentThread(), prev); } } prioGuard{ prevPrio };
#else
    peggle2::plat::SetCurrentThreadBelowNormal();
#endif
    SetPs4Status(0.0, "Inspecting PS4 source...");

    const uint64_t tStart = peggle2::plat::TickMs();
    fs::path ps4Rsb;
    bool extractedTemp = false;
    fs::path tempRsb = gameDir / "hd_textures" / "_ps4_main_tmp.rsb";

    if (fs::is_directory(ps4Input, ec))
    {
        if (fs::is_regular_file(ps4Input / "game_data" / "main.rsb", ec)) ps4Rsb = ps4Input / "game_data" / "main.rsb";
        else if (fs::is_regular_file(ps4Input / "main.rsb", ec)) ps4Rsb = ps4Input / "main.rsb";
        else { g_ps4Installing.store(false, std::memory_order_release); error = "Selected folder does not contain game_data\\main.rsb or main.rsb."; return false; }
    }
    else if (IsPs4PkgFile(ps4Input))
    {
        uint64_t bytes = 0;
        const double pkgWeight = (wantDlc && wantHd) ? 0.20 : 0.30;
        bool ok = peggle2::ps4::ExtractMainRsbFromFpkg(
            ps4Input, tempRsb,
            [pkgWeight](uint64_t done, uint64_t total) {
                double f = total ? (pkgWeight * double(done) / double(total)) : 0.0;
                char buf[96];
                snprintf(buf, sizeof(buf), "Decrypting PS4 fPKG... %llu / %llu MB",
                         (unsigned long long)(done >> 20), (unsigned long long)(total >> 20));
                SetPs4Status(f, buf);
            },
            &g_ps4Cancel, &bytes, error);
        if (!ok) { fs::remove(tempRsb, ec); g_ps4Installing.store(false, std::memory_order_release); return false; }
        ps4Rsb = tempRsb;
        extractedTemp = true;
        if (wantDlc)
        {
            int nIcons = peggle2::ps4::ExtractDlcTrophyIconsFromPkg(
                ps4Input, gameDir / "mods" / "magical_masters" / "achievements");
            if (nIcons > 0)
                Log("[ps4] Extracted %d official Magical Masters achievement icons from TROPHY00.TRP", nIcons);
        }
    }
    else
    {
        ps4Rsb = ps4Input;
    }
    const uint64_t tExtracted = peggle2::plat::TickMs();

    // 1. Optional Magical Masters DLC overlay (mods/magical_masters/main.rsb)
    fs::path modRsb = gameDir / "mods" / "magical_masters" / "main.rsb";
    peggle2::ps4::DlcBuildStats dlcStats{};
    if (wantDlc)
    {
        const double baseF = wantHd ? 0.20 : 0.30;
        const double spanF = wantHd ? 0.35 : 0.70;
        bool ok = peggle2::ps4::BuildMagicalMastersMod(
            x360Rsb, ps4Rsb, modRsb,
            [baseF, spanF](uint32_t step, uint32_t total, const std::string& msg) {
                double f = baseF + spanF * (total ? double(step) / double(total) : 1.0);
                SetPs4Status(f, msg);
            },
            &g_ps4Cancel, &dlcStats, error);
        if (!ok)
        {
            if (extractedTemp) fs::remove(tempRsb, ec);
            g_ps4Installing.store(false, std::memory_order_release);
            return false;
        }
        {
            std::ofstream vf(modRsb.parent_path() / "dlc_version.txt", std::ios::trunc);
            if (vf) vf << kMagicalMastersDlcVersion << "\n";
        }
        InvalidateMagicalMastersCache();
        // Record immediately, even if a following HD build fails or is cancelled.
        ok = peggle2::ps4::RecordDlcBuild(modRsb, error);
        peggle2::hd::Reset();
        if (!ok)
        {
            if (extractedTemp) fs::remove(tempRsb, ec);
            g_ps4Installing.store(false, std::memory_order_release);
            return false;
        }
    }
    const uint64_t tDlcDone = peggle2::plat::TickMs();

    // 2. Optional 1080p HD texture pack (builds against modded RSB if installed, else stock 360 RSB)
    peggle2::ps4::HdBuildStats hdStats{};
    if (wantHd)
    {
        peggle2::hd::Reset();   // close any open handle to peggle2_hd.pack before replacing it on Windows
        const bool useDlc = fs::is_regular_file(modRsb, ec);
        const fs::path& targetRsb = useDlc ? modRsb : x360Rsb;
        fs::path outPack = gameDir / "hd_textures" / "peggle2_hd.pack";
        const double baseF = wantDlc ? 0.55 : 0.30;
        const double spanF = 1.0 - baseF;
        bool ok = peggle2::ps4::BuildHdPack(
            targetRsb, ps4Rsb, outPack,
            [baseF, spanF](uint32_t done, uint32_t total, const std::string& grp) {
                double f = baseF + spanF * (total ? double(done) / double(total) : 1.0);
                char buf[128];
                snprintf(buf, sizeof(buf), "Building 1080p HD atlases (%u/%u): %s", done, total, grp.c_str());
                SetPs4Status(f, buf);
            },
            &g_ps4Cancel, &hdStats, error);
        if (ok) ok = peggle2::ps4::RecordHdSource(outPack, useDlc ? modRsb : fs::path{}, error);
        peggle2::hd::Reset();
        if (!ok)
        {
            if (extractedTemp) fs::remove(tempRsb, ec);
            g_ps4Installing.store(false, std::memory_order_release);
            return false;
        }
    }

    if (extractedTemp) fs::remove(tempRsb, ec);
    g_ps4Installing.store(false, std::memory_order_release);
    peggle2::plat::TrimHeap();
    const uint64_t tDone = peggle2::plat::TickMs();

    char msg[384];
    if (wantDlc && wantHd)
    {
        snprintf(msg, sizeof(msg),
                 "Installed Magical Masters DLC (%.1f MB, +%u slots) and 1080p HD pack (%u atlases, %u HD sprites, %.1f MB) in %.1fs (fPKG %.1fs, DLC %.1fs, HD %.1fs).",
                 double(dlcStats.outputBytes) / 1048576.0, dlcStats.slotsAdded,
                 hdStats.atlasesBuilt, hdStats.spritesReplaced, double(hdStats.packBytes) / 1048576.0,
                 double(tDone - tStart) / 1000.0, double(tExtracted - tStart) / 1000.0,
                 double(tDlcDone - tExtracted) / 1000.0, double(tDone - tDlcDone) / 1000.0);
    }
    else if (wantDlc)
    {
        snprintf(msg, sizeof(msg),
                 "Installed Magical Masters DLC (%.1f MB, +%u slots) in %.1fs (fPKG %.1fs, DLC %.1fs).",
                 double(dlcStats.outputBytes) / 1048576.0, dlcStats.slotsAdded,
                 double(tDone - tStart) / 1000.0, double(tExtracted - tStart) / 1000.0,
                 double(tDlcDone - tExtracted) / 1000.0);
    }
    else
    {
        snprintf(msg, sizeof(msg),
                 "Installed 1080p HD pack (%u atlases, %u HD sprites, %.1f MB) in %.1fs (fPKG %.1fs, HD %.1fs).",
                 hdStats.atlasesBuilt, hdStats.spritesReplaced, double(hdStats.packBytes) / 1048576.0,
                 double(tDone - tStart) / 1000.0, double(tExtracted - tStart) / 1000.0,
                 double(tDone - tDlcDone) / 1000.0);
    }
    summary = msg;
    Log("[ps4] %s", summary.c_str());
    return true;
}

bool InstallPs4HdPackFrom(const std::filesystem::path& ps4Input, const std::filesystem::path& gameDir,
                          std::string& summary, std::string& error)
{
    return InstallPs4ContentFrom(ps4Input, gameDir, 0, summary, error);
}
