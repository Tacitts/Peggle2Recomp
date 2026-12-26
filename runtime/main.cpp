// Peggle 2 recompilation runtime: entry point.
//
// Usage: Peggle2.exe [path\to\game]   (default: .\game next to the exe, then ..\game)
#include "runtime.h"
#include "platform.h"
#include "settings_overlay.h"
#include "settings.h"
#include "achievements.h"

#include <algorithm>
#include <cstdarg>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <vector>

#include <file.h>
#include <image.h>

#include <cstdlib>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <dbghelp.h>
#include <tlhelp32.h>
#include <timeapi.h>
#include <xmmintrin.h>
#else
#include <csignal>
#include <execinfo.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <malloc.h>
#include <ucontext.h>
#elif defined(__APPLE__)
#include <sys/ucontext.h>
#endif
#endif

PPC_EXTERN_FUNC(_xstart);

bool ReserveGuestSpace();
void PrepareUpdateData();   // updater.cpp
thread_local const char* g_lastImport = "(none)";

static FILE* g_logFile = nullptr;
static std::filesystem::path g_logPath;
#ifdef PEGGLE2_PGO_GENERATE
extern "C" int __llvm_profile_write_file();
#endif
static std::mutex g_logLock;

void Log(const char* fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    // Buffered: flushing every line (twice) on the calling thread blocked game threads while
    // loading. LogFlushThread flushes every 100 ms; crashes flush at once (CrashHandler).
    std::lock_guard<std::mutex> g(g_logLock);
    fprintf(stdout, "%s\n", buf);
    if (g_logFile) fprintf(g_logFile, "%s\n", buf);
}

void LogFlush()
{
    std::lock_guard<std::mutex> g(g_logLock);
    fflush(stdout);
    if (g_logFile) fflush(g_logFile);
}

static void LogFlushThread()
{
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        LogFlush();
    }
}

void CallGuest(PPCContext& ctx, uint32_t guestFunc)
{
    PPCFunc* fn = FuncSlot(guestFunc);
    if (!fn)
    {
        Log("[call] no recompiled function at 0x%08X", guestFunc);
        return;
    }
    fn(ctx, g_base);
}

// Reserve 64 KiB of synthetic guest code addresses (16,384 4-byte slots) right after the
// recompiled image code range for host C++ thunks placed into guest vtables (runtime/dlc/).
constexpr uint32_t kHostThunkReserve = 0x10000u;
static std::atomic<uint32_t> g_nextHostThunk{ uint32_t((PPC_CODE_BASE + PPC_CODE_SIZE + 15ull) & ~15ull) };

uint32_t AllocateHostThunk(PPCFunc* fn)
{
    constexpr uint32_t kLimit = uint32_t(PPC_CODE_BASE + PPC_CODE_SIZE + kHostThunkReserve);
    uint32_t addr = g_nextHostThunk.fetch_add(4, std::memory_order_relaxed);
    if (addr + 4 > kLimit)
    {
        Log("[thunk] host thunk table exhausted");
        return 0;
    }
    FuncSlot(addr) = fn;
    return addr;
}

// ---- Crash reporting: map a host RIP back to the guest function it belongs to ---------
static std::vector<std::pair<uintptr_t, uint32_t>> g_hostToGuest;

static void BuildHostToGuest()
{
    for (auto* m = PPCFuncMappings; m->host; m++)
        g_hostToGuest.push_back({ (uintptr_t)m->host, uint32_t(m->guest) });
    std::sort(g_hostToGuest.begin(), g_hostToGuest.end());
}

static uint32_t GuestFuncForHost(uintptr_t rip)
{
    auto it = std::upper_bound(g_hostToGuest.begin(), g_hostToGuest.end(), std::make_pair(rip, UINT32_MAX));
    if (it == g_hostToGuest.begin()) return 0;
    return std::prev(it)->second;
}

#ifdef _WIN32
// ---- Host address -> generated source line -> guest instruction (needs the PDB) ------------
// XenonRecomp writes "// XXXXXXXX mnemonic operands" above every translated instruction, so
// the nearest such comment at or above the line is the guest instruction being executed.
static std::mutex g_symLock;
static bool g_symReady = false;

static std::string GuestInsnForHost(uintptr_t rip)
{
    std::lock_guard<std::mutex> g(g_symLock);
    if (!g_symReady)
    {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
        g_symReady = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }
    if (!g_symReady) return {};
    IMAGEHLP_LINE64 line{};
    line.SizeOfStruct = sizeof(line);
    DWORD disp = 0;
    if (!SymGetLineFromAddr64(GetCurrentProcess(), rip, &disp, &line)) return {};
    std::string file = line.FileName;
    if (file.find("ppc_recomp") == std::string::npos) return {};
    FILE* f = fopen(file.c_str(), "rb");
    if (!f) return {};
    // Keep only the last matching "// XXXXXXXX ..." comment within 200 lines above line.LineNumber
    // so we never cache multi-megabyte generated C++ files in host RAM.
    std::string best;
    DWORD target = line.LineNumber;
    DWORD minLine = target > 200 ? target - 200 : 1;
    char buf[1024];
    DWORD curLine = 1;
    while (curLine <= target && fgets(buf, sizeof(buf), f))
    {
        if (curLine >= minLine)
        {
            if (const char* p = strstr(buf, "// "))
            {
                size_t len = strlen(p);
                while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r')) --len;
                if (len > 11 && isxdigit((unsigned char)p[3]) && p[11] == ' ')
                    best.assign(p + 3, len - 3);
            }
        }
        // Only advance line counter on full lines (long lines split across fgets stay on same line).
        size_t n = strlen(buf);
        if (n > 0 && buf[n - 1] == '\n') ++curLine;
    }
    fclose(f);
    return best;
}

// Log the guest call chain for a host CONTEXT (shared by the crash handler and hooks).
static void LogGuestChain(CONTEXT c)
{
    uint32_t prevGuest = 0;
    for (int depth = 0; depth < 32 && c.Rip; depth++)
    {
        uint32_t guest = GuestFuncForHost(c.Rip);
        HMODULE mod = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)c.Rip, &mod);
        bool inExe = mod == GetModuleHandleA(nullptr);
        // Depth 0 is the faulting instruction itself; deeper frames are return addresses, so
        // look one byte back to land inside the call.
        std::string insn = inExe ? GuestInsnForHost(depth == 0 ? c.Rip : c.Rip - 1) : std::string();
        if (inExe && !insn.empty()) Log("     #%-2d guest %s  (in function 0x%08X)", depth, insn.c_str(), guest);
        else if (inExe && guest && guest != prevGuest) Log("     #%-2d guest 0x%08X  (host %p)", depth, guest, (void*)c.Rip);
        else if (!inExe) Log("     #%-2d host  %p (outside the exe)", depth, (void*)c.Rip);
        prevGuest = guest;
        DWORD64 imageBase;
        auto* fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
        if (!fe) break;
        void* handlerData;
        DWORD64 establisher;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
    }
}

void LogGuestBacktrace()
{
    CONTEXT c;
    RtlCaptureContext(&c);
    LogGuestChain(c);
}

// Sample another thread's guest call chain (watchdog). While the thread is suspended only
// lock-free work is done (capture context, unwind to raw addresses); symbolisation happens
// after it resumes, so a lock it holds can't deadlock us.
void SampleThreadStack(void* hThread)
{
    uintptr_t rips[24];
    int n = 0;
    if (SuspendThread((HANDLE)hThread) == (DWORD)-1) return;
    CONTEXT c{};
    c.ContextFlags = CONTEXT_FULL;
    if (GetThreadContext((HANDLE)hThread, &c))
    {
        for (; n < 24 && c.Rip; n++)
        {
            rips[n] = c.Rip;
            DWORD64 imageBase;
            auto* fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
            if (!fe) { n++; break; }
            void* handlerData;
            DWORD64 establisher;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
        }
    }
    ResumeThread((HANDLE)hThread);
    uint32_t prev = 0;
    for (int i = 0; i < n && i < 12; i++)
    {
        std::string insn = GuestInsnForHost(i == 0 ? rips[i] : rips[i] - 1);
        uint32_t guest = GuestFuncForHost(rips[i]);
        if (!insn.empty()) Log("[watch]       #%-2d guest %s  (in function 0x%08X)", i, insn.c_str(), guest);
        else if (guest && guest != prev) Log("[watch]       #%-2d host %p (~guest 0x%08X)", i, (void*)rips[i], guest);
        prev = guest;
    }
}

// ---- Hardware write watchpoint (debugging aid) ---------------------------------------------
// WatchGuestWrite(addr) arms DR0 on the calling thread for 4-byte writes to guest `addr`;
// every write is logged with the new value and the guest call chain.
static std::atomic<uint32_t> g_watchAddr{ 0 };

#ifdef PEGGLE2_DEV_TOOLS
static void SetDr0(HANDLE thread, uintptr_t addr, bool enable)
{
    SuspendThread(thread);
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    GetThreadContext(thread, &c);
    c.Dr0 = addr;
    // L0 enable, RW0 = 01 (write), LEN0 = 11 (4 bytes)
    c.Dr7 = enable ? ((c.Dr7 & ~0xF0003ull) | 0x1 | (0x1 << 16) | (0x3 << 18)) : (c.Dr7 & ~0x3ull);
    SetThreadContext(thread, &c);
    ResumeThread(thread);
}

static void ArmWatch(uintptr_t hostAddr, bool enable)
{
    HANDLE self;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, 0, FALSE, DUPLICATE_SAME_ACCESS);
    std::thread([&] { SetDr0(self, hostAddr, enable); }).join();   // can't change our own context while running
    CloseHandle(self);
}

void WatchGuestWrite(uint32_t addr)
{
    g_watchAddr = addr;
    ArmWatch((uintptr_t)(g_base + addr), true);
    Log("[watch] armed write watchpoint on guest 0x%08X", addr);
}

void UnwatchGuestWrite()
{
    ArmWatch(0, false);
    g_watchAddr = 0;
}
#else
void WatchGuestWrite(uint32_t) {}
void UnwatchGuestWrite() {}
#endif

// crashes\crash-<time>.dmp (minidump with thread state) and crash-<time>.txt (the log so far)
// next to the executable, for bug reports.
static void WriteCrashFiles(PEXCEPTION_POINTERS ep)
{
    std::error_code ec;
    auto dir = PortDir() / "crashes";
    std::filesystem::create_directories(dir, ec);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[64];
    snprintf(stamp, sizeof(stamp), "crash-%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    HANDLE f = CreateFileW((dir / (std::string(stamp) + ".dmp")).wstring().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                          MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &mei, nullptr, nullptr);
        CloseHandle(f);
    }
    LogFlush();
    std::filesystem::copy_file("peggle2_runtime.log", dir / (std::string(stamp) + ".txt"), std::filesystem::copy_options::overwrite_existing, ec);
    Log("     crash report: %s", (dir / stamp).string().c_str());
}

static LONG CALLBACK CrashHandler(PEXCEPTION_POINTERS ep)
{
    auto* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode == EXCEPTION_SINGLE_STEP && (ep->ContextRecord->Dr6 & 1) && g_watchAddr)
    {
        uint32_t a = g_watchAddr;
        Log("[watch] write to guest 0x%08X, new value 0x%08X; guest call chain:", a, Load32(a));
        LogGuestChain(*ep->ContextRecord);
        ep->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // Ignore debugger/C++ exceptions; only report real faults (floating-point traps included).
    const DWORD code = rec->ExceptionCode;
    const bool fp = code == EXCEPTION_FLT_INEXACT_RESULT || code == EXCEPTION_FLT_INVALID_OPERATION ||
                    code == EXCEPTION_FLT_DIVIDE_BY_ZERO || code == EXCEPTION_FLT_OVERFLOW ||
                    code == EXCEPTION_FLT_UNDERFLOW || code == EXCEPTION_FLT_DENORMAL_OPERAND ||
                    code == STATUS_FLOAT_MULTIPLE_TRAPS || code == STATUS_FLOAT_MULTIPLE_FAULTS;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_BREAKPOINT &&
        code != EXCEPTION_STACK_OVERFLOW && !fp)
    {
        LogFlush();
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // The report formats numbers: mask FP exceptions first so it can't trap again itself.
    _mm_setcsr(_mm_getcsr() | 0x1F80);
    if (fp) Log("==== floating-point trap: MXCSR at the fault 0x%08X", ep->ContextRecord->MxCsr);

    uintptr_t rip = (uintptr_t)rec->ExceptionAddress;
    Log("==== CRASH: code 0x%08lX at host %p (inside guest function ~0x%08X)", rec->ExceptionCode, (void*)rip, GuestFuncForHost(rip));
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
    {
        uintptr_t addr = rec->ExceptionInformation[1];
        const char* kind = rec->ExceptionInformation[0] == 0 ? "read" : rec->ExceptionInformation[0] == 1 ? "write" : "execute";
        if (addr >= (uintptr_t)g_base && addr < (uintptr_t)g_base + kGuestSpace)
            Log("     %s of guest address 0x%08X (uncommitted page)", kind, uint32_t(addr - (uintptr_t)g_base));
        else
            Log("     %s of host address %p (outside guest memory)", kind, (void*)addr);
    }
    Log("     guest thread: KTHREAD 0x%08X id %u; last import called on this thread: %s", t_kthread,
        t_kthread ? Load32(t_kthread + 0x14C) : 0, g_lastImport);

    // Guest call chain: unwind the host stack and map each frame to its guest function.
    LogGuestChain(*ep->ContextRecord);
    WriteCrashFiles(ep);
    if (g_logFile) fflush(g_logFile);
    TerminateProcess(GetCurrentProcess(), 3);
    LogFlush();
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
void LogGuestBacktrace()
{
    void* frames[32];
    int n = backtrace(frames, 32);
    for (int i = 1; i < n; i++)
    {
        uint32_t g = GuestFuncForHost(uintptr_t(frames[i]));
        if (g) Log("     #%-2d guest 0x%08X  (host %p)", i - 1, g, frames[i]);
    }
}
void SampleThreadStack(void*) {}
void WatchGuestWrite(uint32_t) {}
void UnwatchGuestWrite() {}

static const char* SignalName(int sig)
{
    switch (sig)
    {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS:  return "SIGBUS";
    case SIGILL:  return "SIGILL";
    case SIGFPE:  return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    default:      return "SIG";
    }
}

static void PosixCrashHandler(int sig, siginfo_t* info, void* uctx)
{
    static std::atomic<bool> inCrash{ false };
    if (inCrash.exchange(true)) { _exit(128 + sig); }

    Log("==== CRASH: %s (%d, si_code=%d)", SignalName(sig), sig, info ? info->si_code : 0);
    if (uctx)
    {
        uintptr_t pc = 0;
        auto* uc = static_cast<const ucontext_t*>(uctx);
#if defined(__APPLE__) && defined(__aarch64__)
        if (uc->uc_mcontext) pc = uintptr_t(uc->uc_mcontext->__ss.__pc);
#elif defined(__APPLE__) && defined(__x86_64__)
        if (uc->uc_mcontext) pc = uintptr_t(uc->uc_mcontext->__ss.__rip);
#elif defined(__linux__) && defined(__x86_64__)
        pc = uintptr_t(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
        pc = uintptr_t(uc->uc_mcontext.pc);
#endif
        if (pc)
        {
            uint32_t g = GuestFuncForHost(pc);
            if (g) Log("     at host 0x%llX  in guest function 0x%08X", (unsigned long long)pc, g);
            else   Log("     at host 0x%llX", (unsigned long long)pc);
        }
    }
    if (info && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE))
    {
        uintptr_t addr = reinterpret_cast<uintptr_t>(info->si_addr);
        if (g_base && addr >= reinterpret_cast<uintptr_t>(g_base) && addr < reinterpret_cast<uintptr_t>(g_base) + kGuestSpace)
            Log("     fault at guest address 0x%08X", uint32_t(addr - reinterpret_cast<uintptr_t>(g_base)));
        else
            Log("     fault at host address %p", info->si_addr);
    }
    Log("     guest thread: KTHREAD 0x%08X id %u; last import: %s",
        t_kthread, t_kthread ? Load32(t_kthread + 0x14C) : 0, g_lastImport);
    LogGuestBacktrace();
    LogFlush();

    std::error_code ec;
    auto dir = PortDir() / "crashes";
    std::filesystem::create_directories(dir, ec);
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char stamp[64];
    strftime(stamp, sizeof(stamp), "crash-%Y%m%d-%H%M%S", &tm);
    auto outPath = dir / (std::string(stamp) + ".txt");
    if (!g_logPath.empty() && std::filesystem::exists(g_logPath, ec))
    {
        std::filesystem::copy_file(g_logPath, outPath, std::filesystem::copy_options::overwrite_existing, ec);
        Log("     crash report: %s", outPath.string().c_str());
        LogFlush();
    }
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
#endif

// Installed in every function-table slot that has no recompiled function.
static void MissingFunctionTrap(PPCContext& ctx, uint8_t* base)
{
    (void)base;
#ifdef PPC_CONFIG_CTR_AS_LOCAL
    // CTR lives in the calling function's locals: the target isn't recorded in the context.
    Log("==== indirect call to an address that is not a recompiled function start (lr 0x%08llX)",
        (unsigned long long)ctx.lr);
#else
    Log("==== indirect call to guest 0x%08X, which is not a recompiled function start (lr 0x%08llX)",
        ctx.ctr.u32, (unsigned long long)ctx.lr);
#endif
    Log("     add it as a function in config/peggle2.base.toml if it is real code");
    LogFlush();
#ifdef _WIN32
    __debugbreak(); // reported by CrashHandler with the guest call chain
#else
    __builtin_trap();
#endif
}

// ---- Startup ------------------------------------------------------------------------------

static std::filesystem::path FindGameDir(int argc, char** argv)
{
    std::vector<std::filesystem::path> candidates;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') { candidates.emplace_back(argv[i]); break; }
    candidates.push_back(PortDir() / "game");
    auto dir = peggle2::plat::ExecutableDir();
    candidates.push_back(dir / "game");
    for (auto d = dir; d.has_parent_path() && d != d.parent_path(); d = d.parent_path())
        candidates.push_back(d / "game");
    for (auto& c : candidates)
        if (std::filesystem::exists(c / "Default.xex")) return c;
    return {};
}

std::filesystem::path g_gameDir;

// Keep the previous run's log (crash reports!) in logs/<timestamp>.log; the 10 newest are kept.
static void RotateLogs()
{
    namespace fs = std::filesystem;
    std::error_code ec;
#ifdef _WIN32
    fs::path logFile = "peggle2_runtime.log";
    fs::path logsDir = "logs";
#else
    fs::path baseDir = peggle2::plat::DataDir();
    fs::path logFile = baseDir / "peggle2_runtime.log";
    fs::path logsDir = baseDir / "logs";
#endif
    if (!fs::exists(logFile, ec)) return;
    fs::create_directories(logsDir, ec);
    std::time_t t = std::time(nullptr);
#ifdef _WIN32
    auto written = fs::last_write_time(logFile, ec);
    if (!ec)
    {
        auto sys = std::chrono::clock_cast<std::chrono::system_clock>(written);
        t = std::chrono::system_clock::to_time_t(sys);
    }
    std::tm tm{};
    localtime_s(&tm, &t);
#else
    struct stat st{};
    if (stat(logFile.string().c_str(), &st) == 0) t = st.st_mtime;
    std::tm tm{};
    localtime_r(&t, &tm);
#endif
    char name[64];
    strftime(name, sizeof(name), "peggle2_%Y%m%d-%H%M%S.log", &tm);
    fs::rename(logFile, logsDir / name, ec);
    std::vector<fs::path> old;
    for (auto& e : fs::directory_iterator(logsDir, ec))
        if (e.path().extension() == ".log") old.push_back(e.path());
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + 10 < old.size(); i++) fs::remove(old[i], ec);
}

// ---- Thread names and the sampling profiler (PEGGLE2_PROFILE=start,seconds) ------------------
void NameHostThread(const char* fmt, ...)
{
    char buf[128];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
#ifdef _WIN32
    wchar_t w[128];
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, w, 128);
    SetThreadDescription(GetCurrentThread(), w);
#elif defined(__APPLE__)
    pthread_setname_np(buf);
#else
    buf[15] = '\0';
    pthread_setname_np(pthread_self(), buf);
#endif
}

#ifdef _WIN32

// Samples every thread of the process about once a millisecond (suspend, read RIP, resume) and
// logs, per thread, the share of samples per function: guest functions show as sub_XXXXXXXX,
// waits as the system call they sit in. The window title (with fps) is logged at both ends.
struct ProfThread { HANDLE h = nullptr; std::string name; std::unordered_map<uint64_t, uint32_t> rips; uint64_t samples = 0; };

static std::string OwnWindowTitle()
{
    struct P { DWORD pid; char title[256]; } p{ GetCurrentProcessId(), "" };
    EnumWindows([](HWND w, LPARAM l) -> BOOL {
        auto* p = (P*)l;
        DWORD wp = 0;
        GetWindowThreadProcessId(w, &wp);
        if (wp == p->pid && IsWindowVisible(w)) { GetWindowTextA(w, p->title, sizeof(p->title)); return FALSE; }
        return TRUE;
    }, (LPARAM)&p);
    return std::string(p.title);
}

static void ProfilerThread(double startSeconds, double seconds)
{
    NameHostThread("profiler");
    Sleep(DWORD(startSeconds * 1000));
    std::unordered_map<DWORD, ProfThread> threads;
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    auto refresh = [&] {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || threads.count(te.th32ThreadID)) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            ProfThread& t = threads[te.th32ThreadID];
            t.h = h;
            PWSTR d = nullptr;
            char name[128] = "";
            if (SUCCEEDED(GetThreadDescription(h, &d)) && d)
            {
                WideCharToMultiByte(CP_UTF8, 0, d, -1, name, sizeof(name), nullptr, nullptr);
                LocalFree(d);
            }
            t.name = name[0] ? name : ("host " + std::to_string(te.th32ThreadID));
        }
        CloseHandle(snap);
    };
    Log("[profile] start (%.0f s), window: %s", seconds, OwnWindowTitle().c_str());
    timeBeginPeriod(1);
    LARGE_INTEGER f, t0, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    uint64_t rounds = 0;
    std::vector<std::pair<ProfThread*, uint64_t>> got;
    got.reserve(256);
    do
    {
        if (rounds++ % 500 == 0) refresh();
        got.clear();
        for (auto& [id, t] : threads)
        {
            if (SuspendThread(t.h) == DWORD(-1)) continue;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            BOOL ok = GetThreadContext(t.h, &c);
            ResumeThread(t.h);
            if (ok) got.push_back({ &t, c.Rip });   // no allocation while a thread is suspended
        }
        for (auto& [t, rip] : got) { t->rips[rip]++; t->samples++; }
        Sleep(1);
        QueryPerformanceCounter(&now);
    } while (double(now.QuadPart - t0.QuadPart) / f.QuadPart < seconds);
    timeEndPeriod(1);
    Log("[profile] %llu rounds, window: %s", (unsigned long long)rounds, OwnWindowTitle().c_str());

    {
        std::lock_guard<std::mutex> g(g_symLock);
        if (!g_symReady)
        {
            SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
            g_symReady = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
        }
    }
    std::unordered_map<uint64_t, std::string> symCache;
    auto symName = [&](uint64_t rip) -> std::string {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* si = (SYMBOL_INFO*)buf;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::lock_guard<std::mutex> g(g_symLock);
        IMAGEHLP_MODULE64 mi{};
        mi.SizeOfStruct = sizeof(mi);
        std::string mod = SymGetModuleInfo64(GetCurrentProcess(), rip, &mi) ? std::string(mi.ModuleName) + "!" : "?!";
        if (SymFromAddr(GetCurrentProcess(), rip, &disp, si)) return mod + si->Name;
        char b[32];
        snprintf(b, sizeof(b), "%llX", (unsigned long long)rip);
        return mod + b;
    };
    std::vector<ProfThread*> order;
    for (auto& [id, t] : threads) order.push_back(&t);
    std::sort(order.begin(), order.end(), [](ProfThread* a, ProfThread* b) { return a->name < b->name; });
    for (ProfThread* t : order)
    {
        if (!t->samples) continue;
        std::unordered_map<std::string, uint64_t> byFunc;
        for (auto& [rip, n] : t->rips)
        {
            auto it = symCache.find(rip);
            if (it == symCache.end()) it = symCache.emplace(rip, symName(rip)).first;
            byFunc[it->second] += n;
        }
        std::vector<std::pair<uint64_t, std::string>> top;
        for (auto& [name, n] : byFunc) top.push_back({ n, name });
        std::sort(top.rbegin(), top.rend());
        std::string line;
        for (size_t i = 0; i < top.size() && i < 12; i++)
        {
            char b[320];
            snprintf(b, sizeof(b), "%s%.1f%% %s", i ? ", " : "", 100.0 * top[i].first / t->samples, top[i].second.c_str());
            line += b;
        }
        Log("[profile] %-26s %6llu: %s", t->name.c_str(), (unsigned long long)t->samples, line.c_str());
    }
}

// ---- Spike profiler (PEGGLE2_PROFILE=spikes) ------------------------------------------------------
// Samples every thread about once a millisecond into a ring. VdSwap reports game frames slower
// than 40 ms (ProfilerReportSpike); for each, the log gets the frame's length and, per thread that
// was busy in it, the functions its samples fell in.
namespace
{
    // stack: 1 + sequence number of its g_stackRing entry (0 = none); game threads get a call stack per sample
    // so a slow frame can be broken down inclusively (which caller the time was spent under).
    struct SpikeSample { int64_t qpc; DWORD tid; uint64_t rip; uint64_t stack; };
    constexpr size_t kSpikeRing = 1 << 20;
    constexpr size_t kStackDepth = 20, kStackRing = 1 << 17;
    struct SpikeStack { uint64_t rip[kStackDepth]; uint32_t n; };
    std::vector<SpikeStack> g_stackRing;
    uint64_t g_stackPos = 0;
    std::vector<SpikeSample> g_spikeRing;
    std::atomic<uint64_t> g_spikePos{ 0 };
    std::atomic<bool> g_spikeMode{ false };
    std::mutex g_spikeReqLock;
    struct SpikeRequest { int64_t start, end; DWORD thread; };
    std::vector<SpikeRequest> g_spikeReqs;
}

void ProfilerReportSpike(int64_t qpcStart, int64_t qpcEnd)
{
    if (!g_spikeMode.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(g_spikeReqLock);
    if (g_spikeReqs.size() < 64) g_spikeReqs.push_back({ qpcStart, qpcEnd, GetCurrentThreadId() });
}

static void SpikeProfilerThread()
{
    NameHostThread("profiler");
    g_spikeRing.resize(kSpikeRing);
    g_stackRing.resize(kStackRing);
    g_spikeMode = true;
    std::unordered_map<DWORD, ProfThread> threads;
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    auto refresh = [&] {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            auto it = threads.find(te.th32ThreadID);
            if (it != threads.end() && it->second.name.rfind("host ", 0) != 0) continue;   // named already
            HANDLE h = it != threads.end() ? it->second.h
                     : OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            ProfThread& t = threads[te.th32ThreadID];
            t.h = h;
            PWSTR d = nullptr;
            char name[128] = "";
            if (SUCCEEDED(GetThreadDescription(h, &d)) && d)
            {
                WideCharToMultiByte(CP_UTF8, 0, d, -1, name, sizeof(name), nullptr, nullptr);
                LocalFree(d);
            }
            t.name = name[0] ? name : ("host " + std::to_string(te.th32ThreadID));
        }
        CloseHandle(snap);
    };
    {
        std::lock_guard<std::mutex> g(g_symLock);
        if (!g_symReady)
        {
            SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
            g_symReady = SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
        }
    }
    std::unordered_map<uint64_t, std::string> symCache;
    auto symName = [&](uint64_t rip) -> const std::string& {
        auto it = symCache.find(rip);
        if (it != symCache.end()) return it->second;
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* si = (SYMBOL_INFO*)buf;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::string name;
        {
            std::lock_guard<std::mutex> g(g_symLock);
            IMAGEHLP_MODULE64 mi{};
            mi.SizeOfStruct = sizeof(mi);
            std::string mod = SymGetModuleInfo64(GetCurrentProcess(), rip, &mi) ? std::string(mi.ModuleName) + "!" : "?!";
            if (SymFromAddr(GetCurrentProcess(), rip, &disp, si)) name = mod + si->Name;
            else { char b[32]; snprintf(b, sizeof(b), "%llX", (unsigned long long)rip); name = mod + b; }
        }
        return symCache.emplace(rip, std::move(name)).first->second;
    };
    auto isWait = [](const std::string& n) {
        return n.find("ntdll!Zw") == 0 || n.find("ntdll!Nt") == 0 || n.find("SleepConditionVariable") != std::string::npos ||
               n.find("RtlDelayExecution") != std::string::npos || n.find("SwitchToThread") != std::string::npos ||
               n.find("WaitForVerticalBlank") != std::string::npos;
    };

    timeBeginPeriod(1);
    Log("[profile] spike mode: game frames over 40 ms are broken down per thread");
    struct Got { DWORD id; uint64_t rip; uint64_t stack; };
    std::vector<Got> got;
    got.reserve(256);
    for (uint64_t round = 0;; round++)
    {
        if (round % 500 == 0) refresh();
        got.clear();
        for (auto& [id, t] : threads)
        {
            // Game threads (guest threads and the unnamed main thread) get a call stack.
            bool wantStack = t.name.rfind("guest", 0) == 0 || t.name.rfind("host ", 0) == 0;
            if (SuspendThread(t.h) == DWORD(-1)) continue;
            CONTEXT c{};
            c.ContextFlags = wantStack ? (CONTEXT_CONTROL | CONTEXT_INTEGER) : CONTEXT_CONTROL;
            BOOL ok = GetThreadContext(t.h, &c);
            uint64_t rip = c.Rip;
            uint64_t stack = 0;
            if (ok && wantStack)
            {
                // Only lock-free unwinding while the thread is suspended (as SampleThreadStack).
                SpikeStack& st = g_stackRing[g_stackPos % kStackRing];
                st.n = 0;
                for (; st.n < kStackDepth && c.Rip; st.n++)
                {
                    st.rip[st.n] = st.n ? c.Rip - 1 : c.Rip;
                    DWORD64 imageBase;
                    auto* fe = RtlLookupFunctionEntry(c.Rip, &imageBase, nullptr);
                    if (!fe) { st.n++; break; }
                    void* handlerData;
                    DWORD64 establisher;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
                }
                stack = ++g_stackPos;   // 1 + the entry's sequence number
            }
            ResumeThread(t.h);
            if (ok) got.push_back({ id, rip, stack });
        }
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        for (auto& g : got) g_spikeRing[g_spikePos++ % kSpikeRing] = { now.QuadPart, g.id, g.rip, g.stack };

        // Reports whose frame ended at least 5 ms ago.
        std::vector<SpikeRequest> due;
        {
            std::lock_guard<std::mutex> g(g_spikeReqLock);
            for (size_t i = 0; i < g_spikeReqs.size();)
                if (now.QuadPart - g_spikeReqs[i].end > f.QuadPart / 200) { due.push_back(g_spikeReqs[i]); g_spikeReqs.erase(g_spikeReqs.begin() + i); }
                else i++;
        }
        for (auto [a, b, swapThread] : due)
        {
            std::unordered_map<std::string, uint32_t> waits;
            std::unordered_map<DWORD, std::unordered_map<std::string, uint32_t>> byThread, inclusive;
            std::unordered_map<DWORD, uint32_t> total;
            uint64_t end = g_spikePos.load();
            for (uint64_t k = end > kSpikeRing ? end - kSpikeRing : 0; k < end; k++)
            {
                const SpikeSample& s = g_spikeRing[k % kSpikeRing];
                if (s.qpc < a || s.qpc > b) continue;
                total[s.tid]++;
                const std::string& n = symName(s.rip);
                if (isWait(n))
                {
                    // Count blocked swap-thread stacks separately from busy samples.
                    if (s.tid == swapThread && s.stack && g_stackPos - (s.stack - 1) <= kStackRing)
                    {
                        const SpikeStack& st = g_stackRing[(s.stack - 1) % kStackRing];
                        std::string path;
                        for (uint32_t i = 0; i < st.n; ++i)
                        {
                            const auto& frame = symName(st.rip[i]);
                            if (frame.find("Peggle2!") != 0) continue;
                            if (!path.empty()) path += " <- ";
                            path += frame.substr(8);
                            if (frame.find("__imp__sub_") != std::string::npos) break;
                        }
                        if (!path.empty()) ++waits[path];
                    }
                    continue;
                }
                byThread[s.tid][n]++;
                // Inclusive: every guest function on the stack, once per sample. (A stack slot
                // overwritten since is skipped: the ring holds the last 131,072 stacks.)
                if (s.stack && g_stackPos - (s.stack - 1) <= kStackRing)
                {
                    const SpikeStack& st = g_stackRing[(s.stack - 1) % kStackRing];
                    std::vector<const std::string*> seen;
                    for (uint32_t i = 0; i < st.n; i++)
                    {
                        const std::string& f = symName(st.rip[i]);
                        if (f.find("__imp__sub_") == std::string::npos) continue;   // guest functions only
                        if (std::find(seen.begin(), seen.end(), &f) != seen.end()) continue;
                        seen.push_back(&f);
                        inclusive[s.tid][f]++;
                    }
                }
            }
            Log("[spike] game frame took %.1f ms", double(b - a) * 1000.0 / f.QuadPart);
            for (const auto& [path, count] : waits)
                if (count >= 2) Log("[spike] swap thread waiting %u/%u samples: %s", count, total[swapThread], path.c_str());
            for (auto& [tid, funcs] : byThread)
            {
                uint32_t busy = 0;
                for (auto& [n, c] : funcs) busy += c;
                if (busy * 10 < total[tid]) continue;   // under 10% busy: skip
                std::vector<std::pair<uint32_t, std::string>> top;
                for (auto& [n, c] : funcs) top.push_back({ c, n });
                std::sort(top.rbegin(), top.rend());
                std::string line;
                for (size_t i = 0; i < top.size() && i < 8; i++)
                {
                    char buf[300];
                    snprintf(buf, sizeof(buf), "%s%u %s", i ? ", " : "", top[i].first, top[i].second.c_str());
                    line += buf;
                }
                auto it = threads.find(tid);
                Log("[spike]   %-24s busy %u/%u samples: %s", it != threads.end() ? it->second.name.c_str() : "?", busy, total[tid], line.c_str());
                if (auto inc = inclusive.find(tid); inc != inclusive.end() && busy * 2 >= total[tid])
                {
                    std::vector<std::pair<uint32_t, std::string>> topInc;
                    for (auto& [n, c] : inc->second) topInc.push_back({ c, n });
                    std::sort(topInc.rbegin(), topInc.rend());
                    std::string incLine;
                    for (size_t i = 0; i < topInc.size() && i < 14; i++)
                    {
                        char buf[300];
                        std::string n = topInc[i].second.substr(topInc[i].second.find("__imp__sub_") + 11);
                        snprintf(buf, sizeof(buf), "%s%u %s", i ? ", " : "", topInc[i].first, n.c_str());
                        incLine += buf;
                    }
                    Log("[spike]     inclusive (samples under each guest function): %s", incLine.c_str());
                }
            }
        }
        Sleep(1);
    }
}
#else
void ProfilerReportSpike(int64_t, int64_t) {}
#endif

static int RunMain(int argc, char** argv)
{
#ifdef _WIN32
    // Built as a Windows program, so there is no console; PEGGLE2_CONSOLE=1 opens one and shows
    // the log there too (stdout redirected by a script, as tools/run.ps1 does, works either way).
    if (const char* c = getenv("PEGGLE2_CONSOLE"); c && *c && *c != '0' && AllocConsole())
    {
        FILE* f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
#endif
    // RecompLauncher's setup step (no window): --prepare [--game=<package or folder>], see install.cpp.
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--prepare") == 0)
        {
            std::filesystem::path game;
            for (int j = 1; j < argc; j++)
            {
                if (strncmp(argv[j], "--game=", 7) == 0) game = std::filesystem::u8path(argv[j] + 7);
                else if (strcmp(argv[j], "--game") == 0 && j + 1 < argc) game = std::filesystem::u8path(argv[++j]);
            }
            return PrepareInstall(game);
        }
        else if ((strcmp(argv[i], "--build-hd") == 0 || strcmp(argv[i], "--build-dlc") == 0 ||
                  strcmp(argv[i], "--build-hd-only") == 0) && i + 1 < argc)
        {
            extern bool InstallPs4ContentFrom(const std::filesystem::path&, const std::filesystem::path&, int, std::string&, std::string&);
            int mode = (strcmp(argv[i], "--build-dlc") == 0) ? 1 : (strcmp(argv[i], "--build-hd-only") == 0 ? 2 : 0);
            std::filesystem::path ps4In = std::filesystem::u8path(argv[i + 1]);
            std::filesystem::path gameDir = FindGameDir(argc, argv);
            if (gameDir.empty()) gameDir = PortDir() / "game";
            std::string summary, error;
            if (InstallPs4ContentFrom(ps4In, gameDir, mode, summary, error))
            {
                fprintf(stdout, "%s\n", summary.c_str());
                return 0;
            }
            fprintf(stderr, "ERROR: %s\n", error.c_str());
            return 1;
        }
    // Under RecompLauncher, keep the log, logs/ and crash reports in the game's folder whichever
    // folder it was started from (the hidden title-art run keeps its own folder).
    if (const char* rl = getenv("RECOMPLAUNCHER"); rl && strcmp(rl, "1") == 0 && !getenv("PEGGLE2_CAPTURE_TITLE"))
    {
        std::error_code ec;
        std::filesystem::current_path(peggle2::plat::DataDir(), ec);
    }
#ifdef _WIN32
    // 1 ms timer resolution for the whole run: the GPU thread's idle wait, the audio tick and
    // the guest's own Sleep()s otherwise last a 15.6 ms timer tick, which made frames late.
    timeBeginPeriod(1);
#endif
    const bool isCaptureChild = getenv("PEGGLE2_CAPTURE_TITLE") != nullptr;
    if (!isCaptureChild) RotateLogs();
#ifdef _WIN32
    g_logPath = "peggle2_runtime.log";
    g_logFile = fopen("peggle2_runtime.log", "w");
#else
    {
        if (const char* logDirEnv = getenv("PEGGLE2_LOG_DIR"); logDirEnv && *logDirEnv)
            g_logPath = std::filesystem::path(logDirEnv) / (isCaptureChild ? "peggle2_capture.log" : "peggle2_runtime.log");
        else if (isCaptureChild)
            g_logPath = peggle2::plat::DataDir() / "userdata" / "capture" / "peggle2_capture.log";
        else
            g_logPath = peggle2::plat::DataDir() / "peggle2_runtime.log";
        std::error_code ec;
        std::filesystem::create_directories(g_logPath.parent_path(), ec);
        g_logFile = fopen(g_logPath.string().c_str(), "w");
        if (!g_logFile)
        {
            g_logPath = "peggle2_runtime.log";
            g_logFile = fopen("peggle2_runtime.log", "w");
        }
    }
#endif
    if (g_logFile) setvbuf(g_logFile, nullptr, _IOFBF, 1 << 16);
    setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    std::thread(LogFlushThread).detach();
    atexit(LogFlush);
#ifdef _WIN32
#if !defined(__SANITIZE_ADDRESS__)
    AddVectoredExceptionHandler(1, CrashHandler);
#endif
#else
    {
        struct sigaction sa{};
        sa.sa_sigaction = PosixCrashHandler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGBUS,  &sa, nullptr);
        sigaction(SIGILL,  &sa, nullptr);
        sigaction(SIGFPE,  &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
    }
#endif

    if (!isCaptureChild) PrepareUpdateData();
    g_gameDir = FindGameDir(argc, argv);
    LoadPortSettings();
    // The start screen: the settings in the game window itself, before the game starts
    // (settings_overlay.cpp), which also installs the game from the player's package when it isn't
    // there yet. launcher.skip goes straight to an installed game (F1 opens the settings later);
    // automated runs (scripts, the title-art capture, PEGGLE2_NO_LAUNCHER) skip it too.
    bool forceLauncher = getenv("PEGGLE2_LAUNCHER") != nullptr;
#ifdef _WIN32
    forceLauncher = forceLauncher || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
#else
    extern bool HostShiftHeld();
    forceLauncher = forceLauncher || HostShiftHeld();
#endif
    for (int i = 1; i < argc; i++)
        if (strcmp(argv[i], "--launcher") == 0 || strcmp(argv[i], "--settings") == 0) forceLauncher = true;
    bool automated = (getenv("PEGGLE2_NO_LAUNCHER") || getenv("PEGGLE2_AUTOPRESS") || getenv("PEGGLE2_CAPTURE_TITLE")) && !forceLauncher;
    if (!automated && (g_gameDir.empty() || !GetSettings().skipLauncher || GetSettings().shortcuts[kShortcutSettings] == 0 || forceLauncher))
    {
        StartRenderer();
        if (!RunBootSettings(g_gameDir)) { Log("[boot] quit from the start screen"); LogFlush(); return 0; }
        if (g_gameDir.empty()) g_gameDir = FindGameDir(argc, argv);   // installed from the start screen
    }
    else if (!automated)
    {
        OverlaySetStartingGame();
        StartRenderer();
        StartBackgroundUpdateCheck();
    }
    ApplySettingsToEnvironment();
    if (g_gameDir.empty())
    {
        Log("Could not find game/Default.xex. Pass the extracted game folder as the first argument.");
        return 1;
    }
    Log("[boot] game folder: %s", g_gameDir.string().c_str());
    StartAudioOutput();   // open the endpoint while the game image is loading

    if (!ReserveGuestSpace())
    {
        Log("[boot] failed to reserve 4 GB of address space");
        return 1;
    }

    // Load and decrypt/decompress the XEX (XenonUtils); the import thunks come back
    // patched to `nop; nop; nop; blr`, matching what the recompiler saw.
    auto xex = LoadFile((g_gameDir / "Default.xex").string().c_str());
    if (xex.empty()) { Log("[boot] cannot read Default.xex"); return 1; }
    Image image = Image::ParseImage(xex.data(), xex.size());
    if (image.base != PPC_IMAGE_BASE || image.size != PPC_IMAGE_SIZE)
    {
        Log("[boot] XEX image (base 0x%zX size 0x%X) does not match the recompiled code (base 0x%llX size 0x%llX)",
            image.base, image.size, PPC_IMAGE_BASE, PPC_IMAGE_SIZE);
        return 1;
    }
    CommitGuest(uint32_t(image.base), image.size);
    memcpy(g_base + image.base, image.data.get(), image.size);
    Log("[boot] image mapped at guest 0x%08zX (0x%X bytes), entry 0x%08zX", image.base, image.size, image.entry_point);
    LoadAchievementsFromImage(xex.data(), xex.size(), image.data.get(), image.base, image.size, XboxLanguageId());

    // Indirect-call table: 8 bytes per guest instruction, right after the image, plus host thunks.
    uint64_t tableStart = PPC_IMAGE_BASE + PPC_IMAGE_SIZE;
    uint64_t tableSize = (PPC_CODE_SIZE + kHostThunkReserve) * 2;
    if (!CommitGuest(uint32_t(tableStart), uint32_t(tableSize)))
    {
        Log("[boot] cannot commit function table");
        return 1;
    }
    size_t mapped = 0;
    for (auto* m = PPCFuncMappings; m->host; m++, mapped++)
        FuncSlot(uint32_t(m->guest)) = m->host;
    // Every other code address gets a trap, so an indirect call to something that was not
    // recompiled reports its target (indirect calls load the target into CTR first).
    size_t traps = 0;
    for (uint64_t a = PPC_CODE_BASE; a < PPC_CODE_BASE + PPC_CODE_SIZE; a += 4)
        if (!FuncSlot(uint32_t(a))) { FuncSlot(uint32_t(a)) = MissingFunctionTrap; traps++; }
    Log("[boot] %zu recompiled functions registered (%zu other code addresses trap)", mapped, traps);
    BuildHostToGuest();
#ifdef PEGGLE2_PGO_GENERATE
    // Automated benchmarks and the game both terminate without running CRT exit handlers.
    std::thread([] {
        peggle2::plat::SleepMs(120000);
        Log("[pgo] profile write result %d", __llvm_profile_write_file());
        LogFlush();
    }).detach();
#endif
#ifdef _WIN32
    if (const char* p = getenv("PEGGLE2_PROFILE"); p && strcmp(p, "spikes") == 0)
        std::thread(SpikeProfilerThread).detach();
    else if (p)   // "start,seconds": sample all threads
    {
        double start = atof(p), secs = strchr(p, ',') ? atof(strchr(p, ',') + 1) : 20;
        std::thread(ProfilerThread, start, secs).detach();
    }
#endif

    // Hardware register windows (GPU at 0x7FC80000, XMA at 0x7FEA0000, ...). D3D and the
    // audio driver touch these directly. For now they are plain zeroed memory: no hardware
    // is emulated yet, so reads return whatever was last written.
    CommitGuest(kMmioBase, kMmioSize);
    Log("[boot] MMIO window 0x%08X-0x%08X backed by plain memory (no GPU/XMA emulation yet)", kMmioBase, kMmioBase + kMmioSize - 1);

    InitImports(xex.data(), xex.size());
    // Release boot-only XEX and parsed image buffers (~18 MB) before entering the title loop.
    uint32_t entryPoint = uint32_t(image.entry_point);
    xex.clear();
    xex.shrink_to_fit();
    image = {};
    peggle2::plat::TrimHeap();

    // Watchdog samples running threads with dbghelp (loading the 96 MB PDB); opt-in only.
    if (const char* w = getenv("PEGGLE2_WATCHDOG"); w && *w && *w != '0')
    {
        int period = atoi(w);
        StartWatchdog(period > 0 ? period : 10);
    }
    StartRenderer();

    PPCContext ctx{};
    InitGuestThread(ctx, 1024 * 1024, 1);
    Log("[boot] calling _xstart (0x%08X)", entryPoint);
    _xstart(ctx, g_base);
    Log("[boot] _xstart returned (r3 = 0x%08X)", ctx.r3.u32);
    return 0;
}

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
    return RunMain(__argc, __argv);
}
#else
extern bool InitHostSdl();
extern int RunRendererMainLoop();
extern void StopRendererMainLoop(int exitCode);

int main(int argc, char** argv)
{
#if defined(__linux__)
    // Cap glibc per-thread malloc arenas and mmap threshold so freed decode/staging buffers
    // return directly to the OS instead of staying pinned in thread-local heap arenas.
    mallopt(M_ARENA_MAX, 4);
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
#endif
    // CLI-only setup commands run synchronously without opening a window.
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--prepare") == 0 || strcmp(argv[i], "--build-hd") == 0 ||
            strcmp(argv[i], "--build-dlc") == 0 || strcmp(argv[i], "--build-hd-only") == 0)
            return RunMain(argc, argv);
    }
    // Initialize SDL2 once on the main thread before spawning any worker threads (macOS Cocoa
    // and Linux Wayland/X11 require SDL_Init + window/event pumping on the main thread).
    InitHostSdl();
    std::thread guestThread([argc, argv] {
        NameHostThread("guest-main");
        int rc = RunMain(argc, argv);
        StopRendererMainLoop(rc);
    });
    int rc = RunRendererMainLoop();
    if (guestThread.joinable()) guestThread.detach();
    LogFlush();
    return rc;
}
#endif
