// Cross-platform OS helpers for Peggle 2 Recompiled (Windows, Linux, macOS).
// On Windows this header maps straight onto Win32 with zero runtime overhead.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <intrin.h>
#else
#include <strings.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <malloc/malloc.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <malloc.h>
#endif
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <immintrin.h>
#endif
#endif

namespace peggle2::plat
{
    inline uint64_t TotalPhysicalMemoryBytes()
    {
#ifdef _WIN32
        MEMORYSTATUSEX status{};
        status.dwLength = sizeof(status);
        return GlobalMemoryStatusEx(&status) ? status.ullTotalPhys : 0;
#elif defined(__APPLE__)
        uint64_t bytes = 0;
        size_t size = sizeof(bytes);
        return sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0 && size == sizeof(bytes) ? bytes : 0;
#elif defined(__linux__)
        const long pages = sysconf(_SC_PHYS_PAGES);
        const long pageSize = sysconf(_SC_PAGESIZE);
        if (pages <= 0 || pageSize <= 0 || uint64_t(pages) > UINT64_MAX / uint64_t(pageSize)) return 0;
        return uint64_t(pages) * uint64_t(pageSize);
#else
        return 0;
#endif
    }

    inline uint64_t TickMs()
    {
#ifdef _WIN32
        return GetTickCount64();
#else
        using namespace std::chrono;
        return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
#endif
    }

    // Windows FILETIME: 100 ns intervals since 1601-01-01 UTC.
    inline uint64_t HostFileTime100ns()
    {
#ifdef _WIN32
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        return (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
#else
        using namespace std::chrono;
        auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
        constexpr uint64_t kEpochDiff100ns = 116444736000000000ull;
        return uint64_t(ns / 100) + kEpochDiff100ns;
#endif
    }

    inline int64_t QpcNow()
    {
#ifdef _WIN32
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        return q.QuadPart;
#else
        using namespace std::chrono;
        return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#endif
    }

    inline int64_t QpcFreq()
    {
#ifdef _WIN32
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
#else
        return 1000000000ll;
#endif
    }

    inline void CpuPause()
    {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
        __asm__ __volatile__("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }

    inline void SleepMs(uint32_t ms)
    {
#ifdef _WIN32
        Sleep(ms);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
#endif
    }

    inline void SetCurrentThreadBelowNormal()
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    }

    inline void SetEnvIfUnset(const char* name, const char* value)
    {
        if (std::getenv(name)) return;
#ifdef _WIN32
        _putenv_s(name, value);
#else
        setenv(name, value, 0);
#endif
    }

    inline int Fseek64(std::FILE* fp, int64_t offset, int origin)
    {
#ifdef _WIN32
        return _fseeki64(fp, offset, origin);
#else
        return fseeko(fp, off_t(offset), origin);
#endif
    }

    inline int64_t Ftell64(std::FILE* fp)
    {
#ifdef _WIN32
        return _ftelli64(fp);
#else
        return int64_t(ftello(fp));
#endif
    }

    inline void LocalTimeSafe(std::time_t t, std::tm& out)
    {
#ifdef _WIN32
        localtime_s(&out, &t);
#else
        localtime_r(&t, &out);
#endif
    }

    inline std::FILE* Fopen(const std::filesystem::path& path, const char* mode)
    {
#ifdef _WIN32
        std::wstring wmode;
        for (const char* p = mode; *p; ++p) wmode.push_back(wchar_t(*p));
        return _wfopen(path.wstring().c_str(), wmode.c_str());
#else
        return std::fopen(path.string().c_str(), mode);
#endif
    }

    inline bool StrCaseEq(const char* a, const char* b)
    {
#ifdef _WIN32
        return _stricmp(a, b) == 0;
#else
        return strcasecmp(a, b) == 0;
#endif
    }

    inline std::filesystem::path ExecutablePath()
    {
#ifdef _WIN32
        wchar_t buf[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
        return std::filesystem::path(std::wstring(buf, n));
#elif defined(__APPLE__)
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0)
        {
            std::error_code ec;
            auto canon = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
            if (!ec) return canon;
            return std::filesystem::path(buf.c_str());
        }
        return std::filesystem::current_path() / "Peggle2";
#else
        std::error_code ec;
        auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (!ec && !p.empty()) return p;
        return std::filesystem::current_path() / "Peggle2";
#endif
    }

    inline std::filesystem::path ExecutableDir()
    {
        return ExecutablePath().parent_path();
    }

    // Writable directory for game/, userdata/, screenshots/, crashes/, logs/ and peggle2_settings.ini.
    // On Windows/Linux (and bare macOS CLI binaries) this is next to the executable.
    // Inside a macOS .app bundle, default to ~/Library/Application Support/Peggle2Recomp so game
    // files, DLC, saves, and settings stay intact across /Applications moves, Downloads/Desktop
    // launches, USB runs, and ad-hoc auto-updates (immune to macOS TCC revocation). Opt-in portable
    // mode is used only when a peggle2_portable.txt marker sits next to Peggle2.app.
    inline std::filesystem::path DataDir()
    {
#if defined(__APPLE__)
        std::filesystem::path exe = ExecutablePath();
        std::filesystem::path bundle;
        for (auto p = exe; p.has_parent_path() && p != p.parent_path(); p = p.parent_path())
            if (p.extension() == ".app") { bundle = p; break; }
        if (!bundle.empty())
        {
            std::filesystem::path parent = bundle.parent_path();
            std::error_code ec;
            if (std::filesystem::exists(parent / "peggle2_portable.txt", ec) &&
                ::access(parent.string().c_str(), W_OK) == 0)
                return parent;
            if (const char* home = getenv("HOME"); home && *home)
            {
                std::filesystem::path appSup = std::filesystem::path(home) / "Library" / "Application Support" / "Peggle2Recomp";
                std::filesystem::create_directories(appSup, ec);
                return appSup;
            }
            return parent;
        }
#endif
        return ExecutableDir();
    }

    inline void TrimHeap()
    {
#if defined(__APPLE__)
        malloc_zone_pressure_relief(nullptr, 0);
#elif defined(__linux__)
        malloc_trim(0);
#endif
    }

    inline size_t HostPageSize()
    {
#ifdef _WIN32
        return 4096;
#else
        static const size_t ps = [] {
            long v = sysconf(_SC_PAGESIZE);
            return v > 0 ? size_t(v) : size_t(4096);
        }();
        return ps;
#endif
    }

#ifndef _WIN32
    inline std::string ShellSingleQuote(const std::string& s)
    {
        std::string out = "'";
        for (char c : s)
        {
            if (c == '\'') out += "'\\''";
            else out.push_back(c);
        }
        out.push_back('\'');
        return out;
    }
#endif

    // Open a file or URL with the OS default application (settings.ini editor, release page, etc.).
    inline void OpenExternal(const std::filesystem::path& path)
    {
#ifdef _WIN32
        ShellExecuteW(nullptr, L"open", path.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
        std::string cmd = "open " + ShellSingleQuote(path.string()) + " >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
#else
        std::string cmd = "xdg-open " + ShellSingleQuote(path.string()) + " >/dev/null 2>&1 &";
        (void)std::system(cmd.c_str());
#endif
    }

#ifndef _WIN32
    // Run an OS native file chooser on macOS (osascript) or Linux (zenity / kdialog / yad).
    // filterPatterns: space-separated globs like "*.pkg *.rsb" or "*.wav" (optional).
    inline bool PickFilePosix(const char* title, std::filesystem::path& chosen,
                              const char* filterLabel = nullptr, const char* filterPatterns = nullptr)
    {
        std::string safeTitle = title ? title : "Select file";
        for (char& c : safeTitle) if (c == '"' || c == '\'' || c == '\\' || c == '$' || c == '`') c = ' ';
        std::string cmd;
#if defined(__APPLE__)
        // Only pass `of type` for standard macOS audio/media extensions (e.g. wav).
        // Non-standard / installer extensions like .pkg and .rsb (and extensionless Xbox 360
        // packages) can be greyed out by macOS UTI filtering with no "Show All Files" toggle.
        std::string typeClause;
        if (filterPatterns && *filterPatterns)
        {
            std::string list;
            bool onlyStandard = true;
            const char* p = filterPatterns;
            while (*p)
            {
                while (*p == ' ' || *p == ';' || *p == ',') ++p;
                const char* s = p;
                while (*p && *p != ' ' && *p != ';' && *p != ',') ++p;
                std::string tok(s, size_t(p - s));
                if (tok.size() > 2 && tok[0] == '*' && tok[1] == '.') tok = tok.substr(2);
                else if (tok.size() > 1 && tok[0] == '.') tok = tok.substr(1);
                if (!tok.empty() && tok != "*")
                {
                    if (tok == "wav" || tok == "png" || tok == "jpg" || tok == "jpeg")
                    {
                        if (!list.empty()) list += ", ";
                        list += "\"" + tok + "\"";
                    }
                    else
                    {
                        onlyStandard = false;
                    }
                }
            }
            if (onlyStandard && !list.empty()) typeClause = " of type {" + list + "}";
        }
        cmd = "osascript -e 'activate' -e 'POSIX path of (choose file with prompt \"" + safeTitle + "\"" + typeClause + ")' 2>/dev/null";
#else
        std::string zFilter, kFilter;
        if (filterPatterns && *filterPatterns)
        {
            std::string lbl = (filterLabel && *filterLabel) ? std::string(filterLabel) : std::string("Supported files");
            for (char& c : lbl) if (c == '"' || c == '\'' || c == '|' || c == '$' || c == '`') c = ' ';
            zFilter = " --file-filter=" + ShellSingleQuote(lbl + " | " + std::string(filterPatterns)) +
                      " --file-filter='All files | *'";
            kFilter = " " + ShellSingleQuote(std::string(filterPatterns) + "|" + lbl + "\n*|All files");
        }
        std::string qTitle = ShellSingleQuote(safeTitle);
        cmd = "(command -v zenity >/dev/null && zenity --file-selection --title=" + qTitle + zFilter + " 2>/dev/null) || "
              "(command -v kdialog >/dev/null && kdialog --getopenfilename . --title " + qTitle + kFilter + " 2>/dev/null) || "
              "(command -v yad >/dev/null && yad --file --title=" + qTitle + zFilter + " 2>/dev/null)";
#endif
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) return false;
        char buf[4096];
        std::string out;
        while (fgets(buf, sizeof(buf), pipe)) out += buf;
        int rc = pclose(pipe);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
        if (rc != 0 || out.empty()) return false;
        chosen = std::filesystem::path(out);
        return true;
    }
#endif
}

// Portable Xbox 360 / XInput gamepad struct & Windows VK_* key codes on non-Windows so
// settings.ini, key bindings, and controller remaps remain 100% identical across OSes.
#ifndef _WIN32
#ifndef WHEEL_DELTA
#define WHEEL_DELTA 120
#endif

typedef struct _XINPUT_GAMEPAD
{
    uint16_t wButtons;
    uint8_t  bLeftTrigger;
    uint8_t  bRightTrigger;
    int16_t  sThumbLX;
    int16_t  sThumbLY;
    int16_t  sThumbRX;
    int16_t  sThumbRY;
} XINPUT_GAMEPAD;

#ifndef XINPUT_GAMEPAD_DPAD_UP
#define XINPUT_GAMEPAD_DPAD_UP        0x0001
#define XINPUT_GAMEPAD_DPAD_DOWN      0x0002
#define XINPUT_GAMEPAD_DPAD_LEFT      0x0004
#define XINPUT_GAMEPAD_DPAD_RIGHT     0x0008
#define XINPUT_GAMEPAD_START          0x0010
#define XINPUT_GAMEPAD_BACK           0x0020
#define XINPUT_GAMEPAD_LEFT_THUMB     0x0040
#define XINPUT_GAMEPAD_RIGHT_THUMB    0x0080
#define XINPUT_GAMEPAD_LEFT_SHOULDER  0x0100
#define XINPUT_GAMEPAD_RIGHT_SHOULDER 0x0200
#define XINPUT_GAMEPAD_A              0x1000
#define XINPUT_GAMEPAD_B              0x2000
#define XINPUT_GAMEPAD_X              0x4000
#define XINPUT_GAMEPAD_Y              0x8000
#endif

#ifndef VK_BACK
#define VK_BACK       0x08
#define VK_TAB        0x09
#define VK_RETURN     0x0D
#define VK_SHIFT      0x10
#define VK_CONTROL    0x11
#define VK_MENU       0x12
#define VK_PAUSE      0x13
#define VK_CAPITAL    0x14
#define VK_ESCAPE     0x1B
#define VK_SPACE      0x20
#define VK_PRIOR      0x21
#define VK_NEXT       0x22
#define VK_END        0x23
#define VK_HOME       0x24
#define VK_LEFT       0x25
#define VK_UP         0x26
#define VK_RIGHT      0x27
#define VK_DOWN       0x28
#define VK_SNAPSHOT   0x2C
#define VK_INSERT     0x2D
#define VK_DELETE     0x2E
#define VK_NUMPAD0    0x60
#define VK_NUMPAD1    0x61
#define VK_NUMPAD2    0x62
#define VK_NUMPAD3    0x63
#define VK_NUMPAD4    0x64
#define VK_NUMPAD5    0x65
#define VK_NUMPAD6    0x66
#define VK_NUMPAD7    0x67
#define VK_NUMPAD8    0x68
#define VK_NUMPAD9    0x69
#define VK_MULTIPLY   0x6A
#define VK_ADD        0x6B
#define VK_SUBTRACT   0x6D
#define VK_DECIMAL    0x6E
#define VK_DIVIDE     0x6F
#define VK_F1         0x70
#define VK_F2         0x71
#define VK_F3         0x72
#define VK_F4         0x73
#define VK_F5         0x74
#define VK_F6         0x75
#define VK_F7         0x76
#define VK_F8         0x77
#define VK_F9         0x78
#define VK_F10        0x79
#define VK_F11        0x7A
#define VK_F12        0x7B
#define VK_F24        0x87
#define VK_LSHIFT     0xA0
#define VK_RSHIFT     0xA1
#define VK_LCONTROL   0xA2
#define VK_RCONTROL   0xA3
#define VK_LMENU      0xA4
#define VK_RMENU      0xA5
#define VK_OEM_1      0xBA
#define VK_OEM_PLUS   0xBB
#define VK_OEM_COMMA  0xBC
#define VK_OEM_MINUS  0xBD
#define VK_OEM_PERIOD 0xBE
#define VK_OEM_2      0xBF
#define VK_OEM_3      0xC0
#define VK_OEM_4      0xDB
#define VK_OEM_5      0xDC
#define VK_OEM_6      0xDD
#define VK_OEM_7      0xDE
#endif
#endif
