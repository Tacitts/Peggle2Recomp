// File system imports: Nt*File on top of the host file system, plus the handle table.
//
// Guest path mapping (case-insensitive, backslash separators):
//   game:  d:  \Device\Cdrom0  \Device\Harddisk0\Partition1   -> <game dir>  (read-only)
//   any other drive (cache:, update:, content drives, ...)     -> <exe dir>\userdata\<drive>
// (No comment line may end in a backslash: it would continue onto the next line.)
#include "runtime.h"
#include "platform.h"
#include "settings.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <unordered_map>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

// ---- Handle table ---------------------------------------------------------------------------
static std::mutex g_handleLock;
static std::unordered_map<uint32_t, std::shared_ptr<KernelObject>> g_handles;
static uint32_t g_nextHandle = 0x00100000;

uint32_t CreateHandle(std::shared_ptr<KernelObject> obj)
{
    std::lock_guard<std::mutex> g(g_handleLock);
    uint32_t h = g_nextHandle;
    g_nextHandle += 4;
    g_handles[h] = std::move(obj);
    return h;
}

std::shared_ptr<KernelObject> LookupHandle(uint32_t handle)
{
    std::lock_guard<std::mutex> g(g_handleLock);
    auto it = g_handles.find(handle);
    return it == g_handles.end() ? nullptr : it->second;
}

bool CloseHandle(uint32_t handle)
{
    std::lock_guard<std::mutex> g(g_handleLock);
    return g_handles.erase(handle) != 0;
}

IMPORT(NtClose)
{
    // Unknown handles still report success: other object types are not tracked yet.
    CloseHandle(ctx.r3.u32);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---- Files ------------------------------------------------------------------------------------
constexpr uint32_t kIoDeviceError = 0xC0000185u; // STATUS_IO_DEVICE_ERROR

struct FileObject : KernelObject
{
    const char* TypeName() const override { return "File"; }
#ifdef _WIN32
    HANDLE host = INVALID_HANDLE_VALUE;
#else
    int host = -1;
#endif
    fs::path path;
    std::string guestPath;
    bool directory = false;
    std::atomic<uint64_t> position{ 0 };
    // Directory enumeration state for NtQueryDirectoryFile.
    std::vector<fs::directory_entry> entries;
    size_t nextEntry = 0;
    bool enumerated = false;
    std::shared_ptr<const uint8_t> view;
    uint64_t viewSize = 0;

    bool IsOpen() const
    {
#ifdef _WIN32
        return host != INVALID_HANDLE_VALUE;
#else
        return host >= 0;
#endif
    }

#ifdef _WIN32
    void MapArchive()
    {
        // The title opens main.rsb on several handles. Share one view while
        // any remain open, matching file identity even if the path was replaced.
        static std::mutex lock;
        static std::weak_ptr<const uint8_t> lastView;
        static BY_HANDLE_FILE_INFORMATION last{};
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(host, &info)) return;
        viewSize = (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (!viewSize) return;
        std::lock_guard<std::mutex> guard(lock);
        if (auto existing = lastView.lock(); existing &&
            info.dwVolumeSerialNumber == last.dwVolumeSerialNumber &&
            info.nFileIndexHigh == last.nFileIndexHigh && info.nFileIndexLow == last.nFileIndexLow &&
            info.nFileSizeHigh == last.nFileSizeHigh && info.nFileSizeLow == last.nFileSizeLow)
        {
            view = std::move(existing);
            return;
        }
        HANDLE mapping = CreateFileMappingW(host, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping) return;
        auto data = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, viewSize));
        ::CloseHandle(mapping); // the view retains the section
        if (!data) return;
        view.reset(data, UnmapViewOfFile);
        last = info;
        lastView = view;
    }

    static bool CopyPages(void* dst, const uint8_t* src, size_t bytes)
    {
        // Retry through ReadFile if storage fails while paging in the mapping.
        __try
        {
            memcpy(dst, src, bytes);
            return true;
        }
        __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ?
                  EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
        {
            return false;
        }
    }

    static bool CopyArchive(void* dst, const uint8_t* src, DWORD bytes)
    {
        // Split the frequent 2-8 MiB reads into smaller jobs. Keep larger
        // chunks for bulk transfers to limit scheduling and page-fault overhead.
        if (bytes < (2u << 20)) return CopyPages(dst, src, bytes);
        const size_t chunkBytes = bytes < (8u << 20) ? (512u << 10) : (2u << 20);
        struct Transfer
        {
            uint8_t* dst;
            const uint8_t* src;
            size_t size, chunk;
            std::atomic<size_t> next{0};
            std::atomic<bool> failed{false};
            void Run()
            {
                for (;;)
                {
                    if (failed.load(std::memory_order_relaxed)) return;
                    size_t pos = next.fetch_add(chunk, std::memory_order_relaxed);
                    if (pos >= size) return;
                    if (!CopyPages(dst + pos, src + pos, std::min(chunk, size - pos)))
                    {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        } transfer{ static_cast<uint8_t*>(dst), src, bytes, chunkBytes };
        auto work = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
            static_cast<Transfer*>(context)->Run();
        }, &transfer, nullptr);
        if (!work) return CopyPages(dst, src, bytes);
        for (unsigned i = 0; i < 3; ++i) SubmitThreadpoolWork(work);
        transfer.Run();
        WaitForThreadpoolWorkCallbacks(work, TRUE);
        CloseThreadpoolWork(work);
        return !transfer.failed;
    }

    bool ReadAt(uint64_t offset, void* dst, uint32_t length, uint32_t& got, bool& eof) const
    {
        eof = false;
        if (view)
        {
            got = offset < viewSize ? uint32_t(std::min<uint64_t>(length, viewSize - offset)) : 0;
            if (!got || CopyArchive(dst, view.get() + offset, got)) return true;
            got = 0;
        }
        OVERLAPPED ov{};
        ov.Offset = DWORD(offset);
        ov.OffsetHigh = DWORD(offset >> 32);
        DWORD dwGot = 0;
        BOOL ok = ReadFile(host, dst, length, &dwGot, &ov);
        got = dwGot;
        if (!ok && GetLastError() == ERROR_HANDLE_EOF) { eof = true; return true; }
        return ok != FALSE;
    }

    ~FileObject() override
    {
        if (host != INVALID_HANDLE_VALUE) ::CloseHandle(host);
    }
#else
    void MapArchive()
    {
        static std::mutex lock;
        static std::weak_ptr<const uint8_t> lastView;
        static dev_t lastDev = 0;
        static ino_t lastIno = 0;
        static uint64_t lastSize = 0;
        struct stat st{};
        if (host < 0 || fstat(host, &st) != 0 || st.st_size <= 0) return;
        viewSize = uint64_t(st.st_size);
        std::lock_guard<std::mutex> guard(lock);
        if (auto existing = lastView.lock(); existing &&
            st.st_dev == lastDev && st.st_ino == lastIno && viewSize == lastSize)
        {
            view = std::move(existing);
            return;
        }
        void* data = mmap(nullptr, size_t(viewSize), PROT_READ, MAP_PRIVATE, host, 0);
        if (data == MAP_FAILED) return;
        const size_t sz = size_t(viewSize);
        view.reset(static_cast<const uint8_t*>(data), [sz](const uint8_t* p) {
            munmap(const_cast<uint8_t*>(p), sz);
        });
        lastDev = st.st_dev;
        lastIno = st.st_ino;
        lastSize = viewSize;
        lastView = view;
    }

    bool ReadAt(uint64_t offset, void* dst, uint32_t length, uint32_t& got, bool& eof) const
    {
        eof = false;
        if (view)
        {
            got = offset < viewSize ? uint32_t(std::min<uint64_t>(length, viewSize - offset)) : 0;
            if (got) memcpy(dst, view.get() + offset, got);
            if (!got && length) eof = true;
            return true;
        }
        uint32_t total = 0;
        while (total < length)
        {
            ssize_t r = pread(host, static_cast<uint8_t*>(dst) + total, length - total, off_t(offset + total));
            if (r < 0)
            {
                if (errno == EINTR) continue;
                got = total;
                return false;
            }
            if (r == 0) { eof = true; break; }
            total += uint32_t(r);
        }
        got = total;
        return true;
    }

    ~FileObject() override
    {
        if (host >= 0) ::close(host);
    }
#endif
};

fs::path UserDataDir()
{
    return peggle2::plat::ExecutableDir() / "userdata";
}

static std::string LowerStr(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// Content roots opened by XamContentCreateEx ("save:" -> userdata/content/...). Checked
// before the default <drive> -> userdata/<drive> mapping.
static std::mutex g_mountLock;
static std::unordered_map<std::string, fs::path> g_mounts;   // lower-case root name -> host dir

void MountContentRoot(const std::string& root, const fs::path& dir)
{
    std::lock_guard<std::mutex> g(g_mountLock);
    g_mounts[LowerStr(root)] = dir;
}

bool UnmountContentRoot(const std::string& root)
{
    std::lock_guard<std::mutex> g(g_mountLock);
    return g_mounts.erase(LowerStr(root)) != 0;
}

static bool LookupMount(const std::string& lowerRoot, fs::path* dir)
{
    std::lock_guard<std::mutex> g(g_mountLock);
    auto it = g_mounts.find(lowerRoot);
    if (it == g_mounts.end()) return false;
    *dir = it->second;
    return true;
}

namespace
{
    std::mutex g_dlcCacheLock;
    bool g_dlcCacheValid = false;
    bool g_dlcCacheInstalled = false;
    uint32_t g_dlcCacheVersion = 0;
    fs::path g_dlcCacheHint;
    std::atomic<int> g_dlcSessionState{ -1 };   // -1 = unlatched, 0 = vanilla, 1 = Magical Masters DLC
    fs::path FindMagicalMastersModPath(const fs::path& hintDir)
    {
        std::error_code ec;
        const fs::path base = !hintDir.empty() ? hintDir : (!g_gameDir.empty() ? g_gameDir : (PortDir() / "game"));
        fs::path p = base / "mods" / "magical_masters" / "main.rsb";
        if (fs::is_regular_file(p, ec)) return p;
        return {};
    }
    uint32_t ReadDlcVersionFile(const fs::path& modRsb)
    {
        std::ifstream f(modRsb.parent_path() / "dlc_version.txt");
        uint32_t v = 0;
        if (f && (f >> v) && v >= 1) return v;
        return 1;   // pre-versioning install (e.g. v0.5.0)
    }
    void EnsureDlcCacheLocked(const fs::path& effDir)
    {
        if (g_dlcCacheValid && g_dlcCacheHint == effDir) return;
        const fs::path modRsb = FindMagicalMastersModPath(effDir);
        g_dlcCacheHint = effDir;
        g_dlcCacheInstalled = !modRsb.empty();
        g_dlcCacheVersion = g_dlcCacheInstalled ? ReadDlcVersionFile(modRsb) : 0;
        g_dlcCacheValid = true;
    }
}

void InvalidateMagicalMastersCache()
{
    std::lock_guard<std::mutex> g(g_dlcCacheLock);
    g_dlcCacheValid = false;
}

uint32_t MagicalMastersDlcVersion(const std::filesystem::path& hintDir)
{
    const fs::path effDir = !hintDir.empty() ? hintDir : (!g_gameDir.empty() ? g_gameDir : (PortDir() / "game"));
    std::lock_guard<std::mutex> g(g_dlcCacheLock);
    EnsureDlcCacheLocked(effDir);
    return g_dlcCacheVersion;
}

bool MagicalMastersInstalled(const std::filesystem::path& hintDir)
{
    return MagicalMastersDlcVersion(hintDir) > 0;
}

bool MagicalMastersDlcNeedsUpdate(const std::filesystem::path& hintDir)
{
    uint32_t v = MagicalMastersDlcVersion(hintDir);
    return v > 0 && v < kMagicalMastersDlcVersion;
}

bool MagicalMastersDlcIncompatible(const std::filesystem::path& hintDir)
{
    uint32_t v = MagicalMastersDlcVersion(hintDir);
    return v > 0 && v < kMinMagicalMastersDlcVersion;
}

bool MagicalMastersActive(const std::filesystem::path& hintDir)
{
    return GetSettings().magicalMastersDlc && MagicalMastersInstalled(hintDir) && !MagicalMastersDlcIncompatible(hintDir);
}

bool MagicalMastersSessionActive()
{
    int state = g_dlcSessionState.load(std::memory_order_acquire);
    if (state >= 0) return state != 0;
    const uint32_t ver = MagicalMastersDlcVersion();
    bool active = false;
    if (GetSettings().magicalMastersDlc && ver > 0)
    {
        if (ver < kMinMagicalMastersDlcVersion)
        {
            Log("[fs] Magical Masters DLC v%u is incompatible (minimum v%u); falling back to base Xbox 360 game until reinstalled",
                ver, kMinMagicalMastersDlcVersion);
        }
        else
        {
            active = true;
            if (ver < kMagicalMastersDlcVersion)
                Log("[fs] Magical Masters DLC v%u is older than current v%u (reinstall DLC recommended for restored PS4 animations, Peg Party levels & fixed talkbox text)",
                    ver, kMagicalMastersDlcVersion);
        }
    }
    int expected = -1;
    if (g_dlcSessionState.compare_exchange_strong(expected, active ? 1 : 0, std::memory_order_acq_rel))
        return active;
    return expected != 0;
}

#ifndef _WIN32
// Resolve backslash-separated guest subpath case-insensitively under `root` on POSIX filesystems.
static fs::path ResolveGuestSubpath(const fs::path& root, const std::string& guestRel)
{
    if (guestRel.empty()) return root;
    fs::path cur = root;
    size_t pos = 0;
    std::error_code ec;
    while (pos < guestRel.size())
    {
        size_t sep = guestRel.find('\\', pos);
        std::string comp = (sep == std::string::npos) ? guestRel.substr(pos) : guestRel.substr(pos, sep - pos);
        pos = (sep == std::string::npos) ? guestRel.size() : sep + 1;
        if (comp.empty() || comp == ".") continue;
        fs::path direct = cur / comp;
        if (fs::exists(direct, ec)) { cur = std::move(direct); continue; }
        std::string want = LowerStr(comp);
        bool matched = false;
        if (fs::is_directory(cur, ec))
        {
            for (const auto& entry : fs::directory_iterator(cur, ec))
            {
                if (LowerStr(entry.path().filename().string()) == want)
                {
                    cur = entry.path();
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) cur = std::move(direct);
    }
    return cur;
}
#endif

// Translate a guest path to a host path. Returns empty on unknown device.
static fs::path MapGuestPath(const std::string& guest, bool* readOnly)
{
    std::string p = guest;
    for (auto& c : p) if (c == '/') c = '\\';
    std::string lower = LowerStr(p);
    *readOnly = false;

    static const char* gamePrefixes[] = { "game:", "d:", "\\device\\cdrom0", "\\device\\harddisk0\\partition1" };
    for (const char* pre : gamePrefixes)
    {
        size_t n = strlen(pre);
        if (lower.compare(0, n, pre) == 0)
        {
            *readOnly = true;
            std::string rest = p.substr(n);
            while (!rest.empty() && rest[0] == '\\') rest.erase(0, 1);
            if (!rest.empty() && LowerStr(rest) == "main.rsb" && MagicalMastersSessionActive())
            {
                fs::path modRsb = FindMagicalMastersModPath({});
                if (!modRsb.empty())
                {
                    static std::atomic<bool> logged{ false };
                    if (!logged.exchange(true))
                        Log("[fs] using Magical Masters DLC overlay: %s", modRsb.string().c_str());
                    return modRsb;
                }
            }
#ifdef _WIN32
            return rest.empty() ? g_gameDir : g_gameDir / rest;
#else
            return ResolveGuestSubpath(g_gameDir, rest);
#endif
        }
    }
    size_t colon = p.find(':');
    if (colon != std::string::npos && colon < 32)
    {
        std::string drive = LowerStr(p.substr(0, colon));
        std::string rest = p.substr(colon + 1);
        while (!rest.empty() && rest[0] == '\\') rest.erase(0, 1);
        fs::path dir;
        if (!LookupMount(drive, &dir))
            dir = UserDataDir() / drive;
        std::error_code ec;
        fs::create_directories(dir, ec);
#ifdef _WIN32
        return rest.empty() ? dir : dir / rest;
#else
        return ResolveGuestSubpath(dir, rest);
#endif
    }
    return {};
}

// OBJECT_ATTRIBUTES { u32 RootDirectory; u32 ObjectName (ANSI_STRING*); u32 Attributes; }
static std::string ObjectAttributesPath(uint32_t oa)
{
    if (!oa) return {};
    uint32_t root = Load32(oa + 0);
    uint32_t name = Load32(oa + 4);
    std::string path;
    if (name)
    {
        uint16_t len = Load16(name);
        uint32_t buf = Load32(name + 4);
        path.assign((const char*)GuestPtr(buf), len);
    }
    if (root)
    {
        if (auto dir = LookupHandleAs<FileObject>(root))
            path = dir->guestPath + (dir->guestPath.empty() || dir->guestPath.back() == '\\' ? "" : "\\") + path;
    }
    return path;
}

#ifdef _WIN32
static uint64_t ToU64(FILETIME ft) { return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime; }
#else
static uint64_t UnixTimeToFileTime(time_t sec)
{
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ull;
    return uint64_t(sec) * 10000000ull + kEpochDiff100ns;
}
#endif

static void SetIosb(uint32_t iosb, uint32_t status, uint32_t info)
{
    if (!iosb) return;
    Store32(iosb + 0, status);
    Store32(iosb + 4, info);
}

// FILE_NETWORK_OPEN_INFORMATION: 4 x u64 times, u64 alloc, u64 eof, u32 attributes, u32 pad
static bool WriteNetworkOpenInfo(const fs::path& p, uint32_t out)
{
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.wstring().c_str(), GetFileExInfoStandard, &d)) return false;
    uint64_t size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    bool dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    Store64(out + 0x00, ToU64(d.ftCreationTime));
    Store64(out + 0x08, ToU64(d.ftLastAccessTime));
    Store64(out + 0x10, ToU64(d.ftLastWriteTime));
    Store64(out + 0x18, ToU64(d.ftLastWriteTime));
#else
    struct stat st{};
    if (stat(p.string().c_str(), &st) != 0) return false;
    uint64_t size = S_ISDIR(st.st_mode) ? 0 : uint64_t(st.st_size);
    bool dir = S_ISDIR(st.st_mode);
    Store64(out + 0x00, UnixTimeToFileTime(st.st_ctime));
    Store64(out + 0x08, UnixTimeToFileTime(st.st_atime));
    Store64(out + 0x10, UnixTimeToFileTime(st.st_mtime));
    Store64(out + 0x18, UnixTimeToFileTime(st.st_mtime));
#endif
    Store64(out + 0x20, (size + 0xFFF) & ~0xFFFull);
    Store64(out + 0x28, size);
    Store32(out + 0x30, dir ? 0x10 : 0x80);
    Store32(out + 0x34, 0);
    return true;
}

// NTSTATUS NtQueryFullAttributesFile(OBJECT_ATTRIBUTES* oa, FILE_NETWORK_OPEN_INFORMATION* out)
IMPORT(NtQueryFullAttributesFile)
{
    std::string guest = ObjectAttributesPath(ctx.r3.u32);
    bool ro;
    fs::path host = MapGuestPath(guest, &ro);
    bool ok = !host.empty() && WriteNetworkOpenInfo(host, ctx.r4.u32);
    Log("[fs] query %s -> %s", guest.c_str(), ok ? "found" : "not found");
    ctx.r3.u64 = ok ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
}

static uint32_t OpenFile(uint32_t handleOut, uint32_t access, uint32_t oa, uint32_t iosb, uint32_t disposition, const char* api)
{
    std::string guest = ObjectAttributesPath(oa);
    bool readOnly;
    fs::path host = MapGuestPath(guest, &readOnly);
    if (host.empty())
    {
        Log("[fs] %s %s -> unknown device", api, guest.c_str());
        SetIosb(iosb, STATUS_OBJECT_PATH_NOT_FOUND, 0);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    auto obj = std::make_shared<FileObject>();
    obj->path = host;
    obj->guestPath = guest;
    std::error_code ec;
    bool exists = fs::exists(host, ec);
    obj->directory = exists && fs::is_directory(host, ec);

    constexpr uint32_t GENERIC_WRITE_ = 0x40000000, FILE_WRITE_DATA_ = 0x2, FILE_APPEND_DATA_ = 0x4;
    bool wantWrite = (access & (GENERIC_WRITE_ | FILE_WRITE_DATA_ | FILE_APPEND_DATA_)) != 0;
    // Dispositions: 0 supersede, 1 open, 2 create, 3 open_if, 4 overwrite, 5 overwrite_if
    if (!obj->directory)
    {
        if (readOnly && (wantWrite || disposition == 0 || disposition == 2 || disposition >= 4))
        {
            if (!exists || wantWrite)
            {
                Log("[fs] %s %s -> denied (read-only game data)", api, guest.c_str());
                SetIosb(iosb, STATUS_ACCESS_DENIED, 0);
                return STATUS_ACCESS_DENIED;
            }
        }
#ifdef _WIN32
        DWORD hostDisp;
        switch (disposition)
        {
        case 0: hostDisp = CREATE_ALWAYS; break;
        case 1: hostDisp = OPEN_EXISTING; break;
        case 2: hostDisp = CREATE_NEW; break;
        case 3: hostDisp = OPEN_ALWAYS; break;
        case 4: hostDisp = TRUNCATE_EXISTING; break;
        default: hostDisp = CREATE_ALWAYS; break;
        }
        if (readOnly) hostDisp = OPEN_EXISTING;
        if (!exists && (hostDisp == OPEN_EXISTING || hostDisp == TRUNCATE_EXISTING))
        {
            Log("[fs] %s %s -> not found", api, guest.c_str());
            SetIosb(iosb, STATUS_OBJECT_NAME_NOT_FOUND, 0);
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (!readOnly) fs::create_directories(host.parent_path(), ec);
        obj->host = CreateFileW(host.wstring().c_str(), readOnly || !wantWrite ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, hostDisp, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (obj->host == INVALID_HANDLE_VALUE)
        {
            DWORD err = GetLastError();
            uint32_t st = err == ERROR_FILE_EXISTS ? STATUS_OBJECT_NAME_COLLISION :
                          err == ERROR_PATH_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
            Log("[fs] %s %s -> host error %lu", api, guest.c_str(), err);
            SetIosb(iosb, st, 0);
            return st;
        }
#else
        int flags = (readOnly || !wantWrite) ? O_RDONLY : O_RDWR;
        if (!readOnly)
        {
            switch (disposition)
            {
            case 0: flags |= O_CREAT | O_TRUNC; break;
            case 1: break;
            case 2: flags |= O_CREAT | O_EXCL; break;
            case 3: flags |= O_CREAT; break;
            case 4: flags |= O_TRUNC; break;
            default: flags |= O_CREAT | O_TRUNC; break;
            }
        }
        if (!exists && !(flags & O_CREAT))
        {
            Log("[fs] %s %s -> not found", api, guest.c_str());
            SetIosb(iosb, STATUS_OBJECT_NAME_NOT_FOUND, 0);
            return STATUS_OBJECT_NAME_NOT_FOUND;
        }
        if (!readOnly) fs::create_directories(host.parent_path(), ec);
        obj->host = ::open(host.string().c_str(), flags, 0644);
        if (obj->host < 0)
        {
            int err = errno;
            uint32_t st = err == EEXIST ? STATUS_OBJECT_NAME_COLLISION :
                          err == ENOTDIR ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
            Log("[fs] %s %s -> host error %d", api, guest.c_str(), err);
            SetIosb(iosb, st, 0);
            return st;
        }
#endif
        if (readOnly && peggle2::plat::StrCaseEq(host.filename().string().c_str(), "main.rsb"))
        {
            obj->MapArchive();
            Log("[fs] main.rsb: %s", obj->view ? "mapped" : "using ReadFile");
        }
    }
    else if (!exists)
    {
        SetIosb(iosb, STATUS_OBJECT_NAME_NOT_FOUND, 0);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    uint32_t h = CreateHandle(obj);
    Store32(handleOut, h);
    SetIosb(iosb, STATUS_SUCCESS, exists ? 1 : 2); // FILE_OPENED / FILE_CREATED
    Log("[fs] %s %s -> handle 0x%08X%s", api, guest.c_str(), h, obj->directory ? " (directory)" : "");
    return STATUS_SUCCESS;
}

// NtCreateFile(u32* handle, u32 access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, u64* allocSize,
//              u32 attributes, u32 share, u32 disposition, u32 options)
IMPORT(NtCreateFile)
{
    ctx.r3.u64 = OpenFile(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32, "create");
}

// NtOpenFile(u32* handle, u32 access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, u32 share, u32 options)
IMPORT(NtOpenFile)
{
    ctx.r3.u64 = OpenFile(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, 1, "open");
}

// PEGGLE2_IO_LOG=1: one line per slow (>2 ms) operation and the first operation to each file.
static void IoTiming(const char* op, const FileObject& f, uint32_t bytes, std::chrono::steady_clock::time_point t0)
{
    static const bool on = getenv("PEGGLE2_IO_LOG") != nullptr;
    if (!on) return;
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    static std::mutex m;
    static std::unordered_map<std::string, uint32_t> seen;
    std::lock_guard<std::mutex> g(m);
    uint32_t& n = seen[f.guestPath + op];
    if (++n == 1 || ms > 2.0)
        Log("[io] %s %s %u bytes: %.2f ms (call #%u)", op, f.guestPath.c_str(), bytes, ms, n);
}

// The kernel sets the caller's event when an I/O request completes, even one that completes
// synchronously (as all of ours do). Callers that wait on it (Bink's movie reader) otherwise
// sat out their wait timeout on every read.
static void CompleteIo(uint32_t event, uint32_t apc, const char* what)
{
    if (event) SignalHandle(event);
    static std::atomic<uint32_t> loggedEvent{ 0 }, loggedApc{ 0 };
    if (event && loggedEvent++ == 0) Log("[fs] %s with a completion event: signalling it", what);
    if (apc && loggedApc++ == 0) Log("[fs] %s with a completion APC routine 0x%08X (not delivered)", what, apc);
}

// NtReadFile(handle, event, apcRoutine, apcContext, IO_STATUS_BLOCK*, buffer, length, u64* offset)
IMPORT(NtReadFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32, offsetPtr = ctx.r10.u32;
    if (!f || !f->IsOpen())
    {
        SetIosb(iosb, STATUS_INVALID_HANDLE, 0);
        ctx.r3.u64 = STATUS_INVALID_HANDLE;
        return;
    }
    uint64_t offset = f->position;
    if (offsetPtr)
    {
        uint64_t o = Load64(offsetPtr);
        if (o != 0xFFFFFFFFFFFFFFFEull) offset = o; // FILE_USE_FILE_POINTER_POSITION
    }
    uint32_t got = 0;
    bool eof = false;
    static const bool trace = getenv("PEGGLE2_IO_LOG") != nullptr;
    const auto start = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    bool ok = f->ReadAt(offset, GuestPtr(buffer), length, got, eof);
    if (trace) IoTiming("read", *f, got, start);
    uint32_t status = STATUS_SUCCESS;
    if (!ok)
    {
        status = kIoDeviceError;
        got = 0;
    }
    else
    {
        f->position = offset + got;
        if (!got && length) status = STATUS_END_OF_FILE;
    }
    SetIosb(iosb, status, got);
    CompleteIo(ctx.r4.u32, ctx.r5.u32, "NtReadFile");
    ctx.r3.u64 = status;
}

// NtReadFileScatter(handle, event, apc, apcCtx, IO_STATUS_BLOCK*, FILE_SEGMENT_ELEMENT* segs, length, u64* offset)
// Each segment element is a u64 whose low 32 bits are a page-sized guest buffer.
IMPORT(NtReadFileScatter)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r7.u32, segs = ctx.r8.u32, length = ctx.r9.u32, offsetPtr = ctx.r10.u32;
    if (!f || !f->IsOpen()) { SetIosb(iosb, STATUS_INVALID_HANDLE, 0); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint64_t offset = offsetPtr ? Load64(offsetPtr) : f->position.load();
    if (offset == 0xFFFFFFFFFFFFFFFEull) offset = f->position.load();
    static const bool trace = getenv("PEGGLE2_IO_LOG") != nullptr;
    const auto start = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint32_t status = STATUS_SUCCESS;
    uint32_t total = 0;
    for (uint32_t i = 0; total < length; i++)
    {
        uint32_t page = uint32_t(Load64(segs + i * 8));
        uint32_t chunk = std::min<uint32_t>(0x1000, length - total);
        uint32_t got = 0;
        bool eof = false;
        if (!f->ReadAt(offset + total, GuestPtr(page), chunk, got, eof))
        {
            status = kIoDeviceError;
            break;
        }
        total += got;
        if (got < chunk || eof) break;
    }
    if (trace) IoTiming("scatter", *f, total, start);
    if (total || status == STATUS_SUCCESS) f->position = offset + total;
    SetIosb(iosb, status, total);
    CompleteIo(ctx.r4.u32, ctx.r5.u32, "NtReadFileScatter");
    ctx.r3.u64 = status;
}

// NtWriteFile(handle, event, apcRoutine, apcContext, IO_STATUS_BLOCK*, buffer, length, u64* offset)
IMPORT(NtWriteFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r7.u32, buffer = ctx.r8.u32, length = ctx.r9.u32, offsetPtr = ctx.r10.u32;
    if (!f || !f->IsOpen()) { SetIosb(iosb, STATUS_INVALID_HANDLE, 0); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint64_t offset = f->position;
    if (offsetPtr)
    {
        uint64_t o = Load64(offsetPtr);
        if (o != 0xFFFFFFFFFFFFFFFEull) offset = o;
    }
    uint32_t wrote = 0;
    auto t0 = std::chrono::steady_clock::now();
#ifdef _WIN32
    OVERLAPPED ov{};
    ov.Offset = DWORD(offset);
    ov.OffsetHigh = DWORD(offset >> 32);
    DWORD dwWrote = 0;
    bool ok = WriteFile(f->host, GuestPtr(buffer), length, &dwWrote, &ov) != FALSE;
    wrote = dwWrote;
#else
    bool ok = true;
    while (wrote < length)
    {
        ssize_t w = pwrite(f->host, GuestPtr(buffer) + wrote, length - wrote, off_t(offset + wrote));
        if (w < 0)
        {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        wrote += uint32_t(w);
    }
#endif
    IoTiming("write", *f, length, t0);
    f->position = offset + wrote;
    SetIosb(iosb, ok ? STATUS_SUCCESS : STATUS_ACCESS_DENIED, wrote);
    CompleteIo(ctx.r4.u32, ctx.r5.u32, "NtWriteFile");
    ctx.r3.u64 = ok ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
}

IMPORT(NtFlushBuffersFile)
{
    if (auto f = LookupHandleAs<FileObject>(ctx.r3.u32); f && f->IsOpen())
    {
        auto t0 = std::chrono::steady_clock::now();
#ifdef _WIN32
        FlushFileBuffers(f->host);
#else
        fsync(f->host);
#endif
        IoTiming("flush", *f, 0, t0);
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}

static uint64_t HostFileSize(const FileObject& f)
{
#ifdef _WIN32
    LARGE_INTEGER sz{};
    if (f.host != INVALID_HANDLE_VALUE) GetFileSizeEx(f.host, &sz);
    return uint64_t(sz.QuadPart);
#else
    struct stat st{};
    if (f.host >= 0 && fstat(f.host, &st) == 0) return uint64_t(st.st_size);
    return 0;
#endif
}

// NtQueryInformationFile(handle, IO_STATUS_BLOCK*, buffer, length, class)
IMPORT(NtQueryInformationFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, length = ctx.r6.u32, cls = ctx.r7.u32;
    if (!f) { SetIosb(iosb, STATUS_INVALID_HANDLE, 0); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    uint64_t size = HostFileSize(*f);
    uint32_t written = 0;
    switch (cls)
    {
    case 5: // FileStandardInformation
        Store64(out + 0x00, (size + 0xFFF) & ~0xFFFull);
        Store64(out + 0x08, size);
        Store32(out + 0x10, 1);
        Store8(out + 0x14, 0);
        Store8(out + 0x15, f->directory ? 1 : 0);
        written = 0x18;
        break;
    case 14: // FilePositionInformation
        Store64(out, f->position);
        written = 8;
        break;
    case 6: // FileInternalInformation
        Store64(out, std::hash<std::string>{}(f->path.string()));
        written = 8;
        break;
    case 34: // FileNetworkOpenInformation
        WriteNetworkOpenInfo(f->path, out);
        written = 0x38;
        break;
    case 4: // FileBasicInformation: 4 x u64 times, u32 attributes
    {
        uint8_t tmp[0x38];
        uint32_t scratch = AllocRuntime(0x40);
        WriteNetworkOpenInfo(f->path, scratch);
        memcpy(tmp, GuestPtr(scratch), 0x38);
        memcpy(GuestPtr(out), tmp, 0x20);
        Store32(out + 0x20, Load32(scratch + 0x30));
        written = 0x28;
        break;
    }
    default:
        Log("[fs] NtQueryInformationFile: unhandled class %u (length 0x%X) on %s", cls, length, f->guestPath.c_str());
        SetIosb(iosb, STATUS_INVALID_PARAMETER, 0);
        ctx.r3.u64 = STATUS_INVALID_PARAMETER;
        return;
    }
    SetIosb(iosb, STATUS_SUCCESS, written);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtSetInformationFile(handle, IO_STATUS_BLOCK*, buffer, length, class)
IMPORT(NtSetInformationFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r4.u32, in = ctx.r5.u32, cls = ctx.r7.u32;
    if (!f) { SetIosb(iosb, STATUS_INVALID_HANDLE, 0); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    switch (cls)
    {
    case 14: // FilePositionInformation
        f->position = Load64(in);
        break;
    case 20: // FileEndOfFileInformation
    case 19: // FileAllocationInformation
        if (f->IsOpen())
        {
#ifdef _WIN32
            LARGE_INTEGER li;
            li.QuadPart = LONGLONG(Load64(in));
            SetFilePointerEx(f->host, li, nullptr, FILE_BEGIN);
            SetEndOfFile(f->host);
#else
            (void)ftruncate(f->host, off_t(Load64(in)));
#endif
        }
        break;
    case 13: // FileDispositionInformation (delete on close): ignored for now
        break;
    default:
        Log("[fs] NtSetInformationFile: unhandled class %u on %s", cls, f->guestPath.c_str());
        break;
    }
    SetIosb(iosb, STATUS_SUCCESS, 0);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryVolumeInformationFile(handle, IO_STATUS_BLOCK*, buffer, length, class)
IMPORT(NtQueryVolumeInformationFile)
{
    uint32_t iosb = ctx.r4.u32, out = ctx.r5.u32, cls = ctx.r7.u32;
    switch (cls)
    {
    case 3: // FileFsSizeInformation: u64 total units, u64 free units, u32 sectors/unit, u32 bytes/sector
        Store64(out + 0x00, 0x100000);
        Store64(out + 0x08, 0x80000);
        Store32(out + 0x10, 8);
        Store32(out + 0x14, 512);
        SetIosb(iosb, STATUS_SUCCESS, 0x18);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    case 5: // FileFsAttributeInformation: u32 attrs, u32 max name len, u32 name len, wchar name[]
        Store32(out + 0x00, 0);
        Store32(out + 0x04, 255);
        Store32(out + 0x08, 8);
        Store16(out + 0x0C, 'F'); Store16(out + 0x0E, 'A'); Store16(out + 0x10, 'T'); Store16(out + 0x12, 'X');
        SetIosb(iosb, STATUS_SUCCESS, 0x14);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
    Log("[fs] NtQueryVolumeInformationFile: unhandled class %u", cls);
    SetIosb(iosb, STATUS_INVALID_PARAMETER, 0);
    ctx.r3.u64 = STATUS_INVALID_PARAMETER;
}

// NtQueryDirectoryFile(handle, event, apc, apcCtx, IO_STATUS_BLOCK*, buffer, length, ANSI_STRING* mask)
// Returns one FILE_DIRECTORY_INFORMATION per call:
//   u32 next, u32 index, 4 x u64 times, u64 eof, u64 alloc, u32 attributes, u32 nameLength, char name[]
IMPORT(NtQueryDirectoryFile)
{
    auto f = LookupHandleAs<FileObject>(ctx.r3.u32);
    uint32_t iosb = ctx.r7.u32, out = ctx.r8.u32, length = ctx.r9.u32, mask = ctx.r10.u32;
    if (!f || !f->directory) { SetIosb(iosb, STATUS_INVALID_HANDLE, 0); ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    if (!f->enumerated)
    {
        std::string pattern = "*";
        if (mask)
        {
            uint16_t len = Load16(mask);
            if (len) pattern.assign((const char*)GuestPtr(Load32(mask + 4)), len);
        }
        std::error_code ec;
        for (auto& e : fs::directory_iterator(f->path, ec))
        {
            std::string name = e.path().filename().string();
            if (pattern == "*" || pattern == "*.*" || LowerStr(name) == LowerStr(pattern) ||
                (pattern.size() > 1 && pattern[0] == '*' && LowerStr(name).ends_with(LowerStr(pattern.substr(1)))))
                f->entries.push_back(e);
        }
        f->enumerated = true;
    }
    if (f->nextEntry >= f->entries.size())
    {
        SetIosb(iosb, STATUS_NO_MORE_FILES, 0);
        ctx.r3.u64 = STATUS_NO_MORE_FILES;
        return;
    }
    auto& e = f->entries[f->nextEntry];
    std::string name = e.path().filename().string();
    uint32_t need = 0x40 + uint32_t(name.size());
    if (need > length) { SetIosb(iosb, 0x80000005, 0); ctx.r3.u64 = 0x80000005; return; } // BUFFER_OVERFLOW
    uint32_t info = AllocRuntime(0x40);
    WriteNetworkOpenInfo(e.path(), info);
    memset(GuestPtr(out), 0, need);
    Store32(out + 0x00, 0);
    Store32(out + 0x04, uint32_t(f->nextEntry));
    memcpy(GuestPtr(out + 0x08), GuestPtr(info), 0x20);     // times
    Store64(out + 0x28, Load64(info + 0x28));                // eof
    Store64(out + 0x30, Load64(info + 0x20));                // alloc
    Store32(out + 0x38, Load32(info + 0x30));                // attributes
    Store32(out + 0x3C, uint32_t(name.size()));
    memcpy(GuestPtr(out + 0x40), name.data(), name.size());
    f->nextEntry++;
    SetIosb(iosb, STATUS_SUCCESS, need);
    ctx.r3.u64 = STATUS_SUCCESS;
}
