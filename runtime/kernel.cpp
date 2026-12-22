// Kernel (xboxkrnl.exe) and XAM imports: the first, minimal set.
// Everything not implemented here gets a logging stub from tools/gen_imports.py.
#include "runtime.h"
#include "platform.h"
#include "achievements.h"
#include "settings.h"

#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <xex.h>

// Allocation logging is chatty while loading (about 1,800 lines per level load): log the first
// 40 calls of each kind, then every 500th.
#define LogSome() ([] { static std::atomic<uint32_t> n{ 0 }; uint32_t k = n++; return k < 40 || k % 500 == 0; }())

// ---- Watchdog ------------------------------------------------------------------------------
struct GuestThreadInfo
{
    uint32_t id;
    const char* const* lastImport;           // address of that thread's g_lastImport
    const std::atomic<uint32_t>* waitingOn;   // address of that thread's t_waitingOn
    void* host;                               // for stack sampling (HANDLE on Windows)
};
static std::mutex g_threadInfoLock;
static std::vector<GuestThreadInfo> g_threadInfo;
static thread_local uint32_t t_stackRegion = 0;
static thread_local uint32_t t_stackTotal = 0;

void StartWatchdog(int periodSeconds)
{
    std::thread([periodSeconds] {
        for (int t = periodSeconds;; t += periodSeconds)
        {
            std::this_thread::sleep_for(std::chrono::seconds(periodSeconds));
            std::lock_guard<std::mutex> g(g_threadInfoLock);
            Log("[watch] t=%ds, %zu guest threads", t, g_threadInfo.size());
            for (auto& ti : g_threadInfo)
            {
                uint32_t w = ti.waitingOn->load();
                if (w) Log("[watch]   thread %-6u last import %-34s WAITING on 0x%08X (type %u, state %d)", ti.id, *ti.lastImport, w, Load8(w), int32_t(Load32(w + 4)));
                else
                {
                    // Not blocked in a kernel wait: show where it is running.
                    Log("[watch]   thread %-6u last import %s  -- running, sampled stack:", ti.id, *ti.lastImport);
                    SampleThreadStack(ti.host);
                }
            }
        }
    }).detach();
}

// Called when a guest thread ends: its thread_local state (last import, wait marker) is about
// to be destroyed, so the watchdog must stop reading it.
void UnregisterGuestThread()
{
    {
        std::lock_guard<std::mutex> g(g_threadInfoLock);
        for (auto it = g_threadInfo.begin(); it != g_threadInfo.end(); ++it)
        {
            if (it->lastImport == &g_lastImport)
            {
#ifdef _WIN32
                if (it->host) ::CloseHandle(it->host);
#endif
                g_threadInfo.erase(it);
                break;
            }
        }
    }
    if (t_stackRegion && t_stackTotal)
    {
        FreeVirtual(t_stackRegion, t_stackTotal);
        t_stackRegion = 0;
        t_stackTotal = 0;
    }
}

// ---- Guest thread setup ------------------------------------------------------------------
// KPCR / KTHREAD offsets follow Xenia's X_KPCR / X_KTHREAD layout (verify as needed):
//   KPCR+0x000 tls_ptr, +0x030 pcr_ptr (self), +0x070 stack_base, +0x074 stack_limit,
//   KPCR+0x100 current_thread, +0x10C current_cpu
//   KTHREAD+0x05C stack_base, +0x060 stack_limit, +0x14C thread_id
void InitGuestThread(PPCContext& ctx, uint32_t stackSize, uint32_t threadId, uint32_t kthread)
{
    // 64 KB guard below every stack: left uncommitted, so an overflow faults right away instead
    // of silently corrupting whatever was allocated before it.
    constexpr uint32_t kGuard = 0x10000;
    uint32_t total = ((stackSize + 0xFFFu) & ~0xFFFu) + kGuard;
    uint32_t region = AllocVirtual(total, 0x10000, false);
    uint32_t stack = region + kGuard;
    CommitGuest(stack, total - kGuard);
    t_stackRegion = region;
    t_stackTotal = total;
    uint32_t stackTop = stack + stackSize;
    uint32_t pcr = AllocRuntime(0x2D8, 0x1000);
    uint32_t tls = AllocRuntime(0x1000, 0x10);
    uint32_t thread = kthread ? kthread : AllocKThread(threadId);
    t_kthread = thread;
    {
        std::lock_guard<std::mutex> g(g_threadInfoLock);
        void* self = nullptr;
#ifdef _WIN32
        HANDLE h = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
        self = h;
#endif
        g_threadInfo.push_back({ threadId, &g_lastImport, &t_waitingOn, self });
    }

    Store32(pcr + 0x000, tls);
    Store32(pcr + 0x030, pcr);
    Store32(pcr + 0x070, stackTop);
    Store32(pcr + 0x074, stack);
    Store32(pcr + 0x100, thread);
    Store8(pcr + 0x10C, 0);
    Store32(thread + 0x05C, stackTop);
    Store32(thread + 0x060, stack);
    Store32(thread + 0x14C, threadId);

    ctx.r1.u64 = stackTop - 0x100;   // leave a small back-chain area
    ctx.r13.u64 = pcr;
    // PPCFPSCRRegister caches MXCSR in `csr` and writes the whole value back on every FPSCR
    // change. Seed it from the host (exceptions masked, 0x1F80) or the first write unmasks
    // every SSE exception and an inexact result kills the process (0xC000008F).
    ctx.fpscr.loadFromHost();
    Log("[thread %u] stack 0x%08X-0x%08X pcr 0x%08X", threadId, stack, stackTop, pcr);
}

// ---- Import table setup --------------------------------------------------------------------
struct FuncSlotEntry { uint32_t slot, thunk; const char* name; };
struct VarSlotEntry { uint32_t slot; const char* name; };
#define IMPORT_FUNC_SLOT(slot, thunk, name) { slot, thunk, #name },
static const FuncSlotEntry kFuncSlots[] = {
#include "generated/import_func_slots.inc"
};
#undef IMPORT_FUNC_SLOT
#define IMPORT_VAR(slot, name) { slot, #name },
static const VarSlotEntry kVarSlots[] = {
#include "generated/import_vars.inc"
};
#undef IMPORT_VAR

static uint32_t g_xexHeader = 0;      // guest copy of the XEX header
static uint32_t g_moduleEntry = 0;    // LDR_DATA_TABLE_ENTRY for the title
static uint32_t g_timeStampBundle = 0;

static uint64_t HostFileTime()
{
    return peggle2::plat::HostFileTime100ns();
}

static uint32_t AllocVariable(const char* name)
{
    std::string n = name;
    if (n == "XboxHardwareInfo")
    {
        uint32_t a = AllocRuntime(0x10);
        Store32(a + 0, 0x00000000);   // flags
        Store8(a + 4, 6);             // number of hardware threads
        return a;
    }
    if (n == "XboxKrnlVersion")
    {
        uint32_t a = AllocRuntime(0x10);
        Store16(a + 0, 2); Store16(a + 2, 0); Store16(a + 4, 17559); Store16(a + 6, 0);
        return a;
    }
    if (n == "KeTimeStampBundle")
    {
        // { u64 interrupt_time; u64 system_time; u32 tick_count; } kept current by a host thread
        g_timeStampBundle = AllocRuntime(0x18);
        return g_timeStampBundle;
    }
    if (n == "ExLoadedCommandLine")
    {
        uint32_t a = AllocRuntime(0x100);
        const char* cmd = "\"default.xex\"";
        memcpy(GuestPtr(a), cmd, strlen(cmd) + 1);
        return a;
    }
    if (n == "XexExecutableModuleHandle")
    {
        // The variable holds a pointer to the title's LDR_DATA_TABLE_ENTRY.
        uint32_t a = AllocRuntime(4);
        Store32(a, g_moduleEntry);
        return a;
    }
    if (n == "VdGpuClockInMHz")
    {
        uint32_t a = AllocRuntime(4);
        Store32(a, 500);
        return a;
    }
    // ExThreadObjectType, KeDebugMonitorData, KeCertMonitorData, VdGlobalDevice,
    // VdGlobalXamDevice, VdHSIOCalibrationLock: zeroed storage for now.
    return AllocRuntime(0x100);
}

void InitImports(const uint8_t* xexFile, size_t xexSize)
{
    // Guest copy of the XEX header (RtlImageXexHeaderField walks it).
    const auto* hdr = reinterpret_cast<const Xex2Header*>(xexFile);
    uint32_t headerSize = hdr->headerSize;
    g_xexHeader = AllocRuntime(headerSize);
    memcpy(GuestPtr(g_xexHeader), xexFile, headerSize);

    // LDR_DATA_TABLE_ENTRY (Xenia layout): +0x18 dll_base, +0x1C image_base,
    // +0x20 image_size, +0x3C entry_point, +0x58 xex_header_base.
    g_moduleEntry = AllocRuntime(0x100);
    Store32(g_moduleEntry + 0x18, uint32_t(PPC_IMAGE_BASE));
    Store32(g_moduleEntry + 0x1C, uint32_t(PPC_IMAGE_BASE));
    Store32(g_moduleEntry + 0x20, uint32_t(PPC_IMAGE_SIZE));
    Store32(g_moduleEntry + 0x58, g_xexHeader);

    for (auto& f : kFuncSlots)
        Store32(f.slot, f.thunk);
    for (auto& v : kVarSlots)
    {
        uint32_t a = AllocVariable(v.name);
        Store32(v.slot, a);
        Log("[imports] variable %-28s -> 0x%08X", v.name, a);
    }
    Log("[imports] %zu function slots, %zu variables", std::size(kFuncSlots), std::size(kVarSlots));

    if (g_timeStampBundle)
    {
        std::thread([] {
            NameHostThread("timestamp");
            auto start = std::chrono::steady_clock::now();
            for (;;)
            {
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
                Store64(g_timeStampBundle + 0x0, uint64_t(ms) * 10000);
                Store64(g_timeStampBundle + 0x8, HostFileTime());
                Store32(g_timeStampBundle + 0x10, uint32_t(ms));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }).detach();
    }
}

// ---- System settings (XConfig) ---------------------------------------------------------------
// ExGetXConfigSetting(u16 category, u16 setting, void* buffer, u16 size, u16* requiredSize).
// User category (3): language from the launcher (or Windows), plus the usual defaults.
namespace
{
    // Xbox 360 language ids: 1 en, 2 ja, 3 de, 4 fr, 5 es, 6 it, 7 ko, 8 zh (traditional),
    // 9 pt, 10 zh (simplified), 11 pl, 12 ru.
    uint32_t XboxLanguage()
    {
        static const struct { const char* code; uint32_t id; } table[] = {
            { "en", 1 }, { "ja", 2 }, { "de", 3 }, { "fr", 4 }, { "es", 5 }, { "it", 6 }, { "ko", 7 },
            { "zh", 8 }, { "pt", 9 }, { "pl", 11 }, { "ru", 12 },
        };
        std::string want = GetSettings().language;
        if (want.empty() || want == "auto")
        {
            want.clear();
#ifdef _WIN32
            wchar_t name[LOCALE_NAME_MAX_LENGTH] = L"";
            GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH);
            for (int i = 0; i < 2 && name[i]; i++) want += char(name[i]);
#else
            const char* loc = getenv("LC_ALL");
            if (!loc || !*loc) loc = getenv("LANG");
            if (loc)
                for (int i = 0; i < 2 && loc[i] && loc[i] != '_' && loc[i] != '.'; i++)
                    want += char(std::tolower(static_cast<unsigned char>(loc[i])));
#endif
        }
        for (auto& t : table) if (want == t.code) return t.id;
        return 1;
    }
}

uint32_t XboxLanguageId() { return XboxLanguage(); }   // achievements.h

IMPORT(ExGetXConfigSetting)
{
    uint16_t category = uint16_t(ctx.r3.u32), setting = uint16_t(ctx.r4.u32);
    uint32_t buffer = ctx.r5.u32, size = ctx.r6.u32 & 0xFFFF, required = ctx.r7.u32;
    uint32_t value = 0, length = 4;
    bool known = true;
    if (category == 3)   // XCONFIG_USER_CATEGORY
    {
        switch (setting)
        {
        case 0x0009: value = XboxLanguage(); break;   // language
        case 0x000A: value = 0x00000007; break;       // video flags: widescreen, 720p, 1080i
        case 0x000C: value = 0x00000040; break;       // retail flags
        case 0x000E: value = 0x00000067; length = 1; break;   // country: United States
        default: known = false;
        }
    }
    else if (category == 2 && setting == 0x0002)      // XCONFIG_SECURED: AV region (NTSC-M)
        value = 0x00001000;
    else
        known = false;
    static std::atomic<int> logged{ 0 };
    if (logged++ < 8) Log("[xconfig] ExGetXConfigSetting(category %u, setting 0x%X)%s", category, setting, known ? "" : ": not provided");
    if (!known) { ctx.r3.u64 = 0xC00000F0; return; }   // STATUS_INVALID_PARAMETER_2
    if (required) Store16(required, uint16_t(length));
    if (buffer && size >= length)
    {
        if (length == 1) Store8(buffer, uint8_t(value));
        else Store32(buffer, value);
    }
    ctx.r3.u64 = 0;
}

// ---- Debug / misc ----------------------------------------------------------------------------
IMPORT(DbgPrint)
{
    Log("[DbgPrint] %s", LoadCString(ctx.r3.u32).c_str());
    ctx.r3.u64 = 0;
}

IMPORT(DbgBreakPoint) { Log("[DbgBreakPoint]"); }
IMPORT(KeEnableFpuExceptions) {}
IMPORT(KeEnterCriticalRegion) {}
IMPORT(KeLeaveCriticalRegion) {}
IMPORT(KeGetCurrentProcessType) { ctx.r3.u64 = 1; }   // title process
IMPORT(KeSetCurrentProcessType) {}

IMPORT(KeBugCheck)
{
    Log("[KeBugCheck] code 0x%08X", ctx.r3.u32);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 4);
#else
    LogFlush();
    _exit(4);
#endif
}
IMPORT(KeBugCheckEx)
{
    Log("[KeBugCheckEx] code 0x%08X (0x%08X 0x%08X 0x%08X 0x%08X)", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 4);
#else
    LogFlush();
    _exit(4);
#endif
}

// ---- Time ------------------------------------------------------------------------------------
IMPORT(KeQueryPerformanceFrequency) { ctx.r3.u64 = 50000000; }
IMPORT(KeQuerySystemTime)
{
    if (ctx.r3.u32) Store64(ctx.r3.u32, HostFileTime());
}

// ---- Memory ----------------------------------------------------------------------------------
// Reservations made through NtAllocateVirtualMemory: base -> {size, protect}.
struct Reservation { uint32_t size, protect; };
static std::mutex g_reservationLock;
static std::map<uint32_t, Reservation> g_reservations;

// NTSTATUS NtQueryVirtualMemory(u32 address, MEMORY_BASIC_INFORMATION* out, u32 debug)
// MBI (32-bit): BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
IMPORT(NtQueryVirtualMemory)
{
    uint32_t addr = ctx.r3.u32, out = ctx.r4.u32;
    uint32_t page = addr & ~0xFFFu;
    uint32_t allocBase = 0, allocSize = 0, protect = 4;
    {
        std::lock_guard<std::mutex> g(g_reservationLock);
        auto it = g_reservations.upper_bound(addr);
        if (it != g_reservations.begin())
        {
            --it;
            if (addr < it->first + it->second.size) { allocBase = it->first; allocSize = it->second.size; protect = it->second.protect; }
        }
    }
    if (!allocBase)
    {
        Store32(out + 0x00, page);
        Store32(out + 0x04, 0);
        Store32(out + 0x08, 0);
        Store32(out + 0x0C, 0x1000);
        Store32(out + 0x10, 0x10000);   // MEM_FREE
        Store32(out + 0x14, 1);         // PAGE_NOACCESS
        Store32(out + 0x18, 0);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(GuestPtr(page), &mbi, sizeof(mbi));
    uint32_t regionEnd = std::min<uint64_t>(uint64_t(GuestAddr(mbi.BaseAddress)) + mbi.RegionSize, uint64_t(allocBase) + allocSize);
    bool committed = mbi.State == MEM_COMMIT;
#else
    bool committed = IsGuestPageCommitted(page);
    uint64_t limit = uint64_t(allocBase) + allocSize;
    uint64_t scan = page;
    while (scan < limit && IsGuestPageCommitted(uint32_t(scan)) == committed)
        scan += 0x1000;
    uint32_t regionEnd = uint32_t(std::min<uint64_t>(scan, limit));
#endif
    Store32(out + 0x00, page);
    Store32(out + 0x04, allocBase);
    Store32(out + 0x08, protect);
    Store32(out + 0x0C, regionEnd - page);
    Store32(out + 0x10, committed ? 0x1000 : 0x2000);   // MEM_COMMIT / MEM_RESERVE
    Store32(out + 0x14, committed ? protect : 0);
    Store32(out + 0x18, 0x20000);                         // MEM_PRIVATE
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NTSTATUS NtAllocateVirtualMemory(u32* base, u32* size, u32 type, u32 protect, u32 debug)
IMPORT(NtAllocateVirtualMemory)
{
    uint32_t basePtr = ctx.r3.u32, sizePtr = ctx.r4.u32, type = ctx.r5.u32;
    uint32_t want = Load32(basePtr), size = Load32(sizePtr);
    constexpr uint32_t MEM_RESERVE_ = 0x2000;
    // Page size: MEM_LARGE_PAGES (0x20000000) = 64 KB pages, otherwise 4 KB.
    uint32_t page = (type & 0x20000000) ? 0x10000 : 0x1000;
    if (want != 0 && !(type & MEM_RESERVE_))
    {
        // Committing inside an existing reservation; write back page-rounded base/size.
        uint32_t start = want & ~(page - 1), end = (want + size + page - 1) & ~(page - 1);
        CommitGuest(start, end - start);
        Store32(basePtr, start);
        Store32(sizePtr, end - start);
        if (LogSome()) Log("[mem] NtAllocateVirtualMemory commit 0x%08X size 0x%X (type 0x%X)", start, end - start, type);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
    uint32_t aligned = (size + 0xFFFF) & ~0xFFFFu;
    if (aligned == 0) aligned = 0x10000;
    bool commitNow = (type & 0x1000) != 0;
    uint32_t a = AllocVirtual(aligned, 0x10000, commitNow);
    if (LogSome()) Log("[mem] NtAllocateVirtualMemory(want 0x%08X, size 0x%X, type 0x%X, protect 0x%X) -> 0x%08X", want, size, type, ctx.r6.u32, a);
    if (!a) { ctx.r3.u64 = STATUS_NO_MEMORY; return; }
    {
        std::lock_guard<std::mutex> g(g_reservationLock);
        g_reservations[a] = { aligned, ctx.r6.u32 };
    }
    Store32(basePtr, a);
    Store32(sizePtr, aligned);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtFreeVirtualMemory(u32* base, u32* size, u32 type, u32 debug)
// MEM_DECOMMIT (0x4000): pages are decommitted so a later commit sees zeroed memory.
// MEM_RELEASE (0x8000): with size == 0 (standard NT/Xbox convention) or full reservation size,
// decommits and returns the whole reservation to the virtual free list.
IMPORT(NtFreeVirtualMemory)
{
    uint32_t addr = Load32(ctx.r3.u32), size = Load32(ctx.r4.u32), type = ctx.r5.u32;
    uint32_t start = addr & ~0xFFFu;
    uint32_t freedSize = 0;
    if (type & 0x8000)
    {
        uint32_t resBase = 0, resSize = 0;
        {
            std::lock_guard<std::mutex> g(g_reservationLock);
            auto it = g_reservations.upper_bound(addr);
            if (it != g_reservations.begin())
            {
                --it;
                if (addr >= it->first && addr < it->first + it->second.size)
                {
                    uint64_t rounded = (uint64_t(size) + 0xFFFFull) & ~0xFFFFull;
                    if (size == 0 || (addr == it->first && rounded >= it->second.size))
                    {
                        resBase = it->first;
                        resSize = it->second.size;
                        g_reservations.erase(it);
                    }
                }
            }
        }
        if (resBase && resSize)
        {
            FreeVirtual(resBase, resSize);
            start = resBase;
            freedSize = resSize;
        }
        else if (size > 0)
        {
            uint64_t end = (uint64_t(addr) + size + 0xFFFull) & ~0xFFFull;
            if (end > start) { DecommitGuest(start, uint32_t(end - start)); freedSize = uint32_t(end - start); }
        }
    }
    else if (type & 0x4000)
    {
        uint32_t decommitSize = size;
        uint64_t rawBase = addr;
        if (decommitSize == 0)
        {
            std::lock_guard<std::mutex> g(g_reservationLock);
            auto it = g_reservations.upper_bound(addr);
            if (it != g_reservations.begin())
            {
                --it;
                if (addr >= it->first && addr < it->first + it->second.size)
                {
                    start = it->first;
                    rawBase = it->first;
                    decommitSize = it->second.size;
                }
            }
        }
        uint64_t end = (rawBase + decommitSize + 0xFFFull) & ~0xFFFull;
        if (end > start) { DecommitGuest(start, uint32_t(end - start)); freedSize = uint32_t(end - start); }
    }
    if (LogSome()) Log("[mem] NtFreeVirtualMemory(0x%08X, size 0x%X, type 0x%X)", start, freedSize, type);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// u32 MmAllocatePhysicalMemoryEx(u32 flags, u32 size, u32 protect, u32 min, u32 max, u32 align)
IMPORT(MmAllocatePhysicalMemoryEx)
{
    uint32_t size = ctx.r4.u32, align = ctx.r8.u32;
    if (align < 0x1000) align = 0x1000;
    uint32_t a = AllocPhysical(size, align);
    if (LogSome()) Log("[mem] MmAllocatePhysicalMemoryEx(flags 0x%X, size 0x%X, protect 0x%X, align 0x%X) -> 0x%08X", ctx.r3.u32, size, ctx.r5.u32, align, a);
    ctx.r3.u64 = a;
}
IMPORT(MmFreePhysicalMemory)
{
    uint32_t addr = ctx.r4.u32;
    if (LogSome()) Log("[mem] MmFreePhysicalMemory(type 0x%X, addr 0x%08X)", ctx.r3.u32, addr);
    FreePhysical(addr);
}
IMPORT(MmGetPhysicalAddress) { ctx.r3.u64 = ctx.r3.u32 & 0x1FFFFFFF; }
IMPORT(MmQueryAddressProtect) { ctx.r3.u64 = 0x04; } // PAGE_READWRITE

// u32 XamAlloc(u32 flags, u32 size, u32* out)
static std::mutex g_xamAllocLock;
static std::unordered_map<uint32_t, uint32_t> g_xamAllocs;

IMPORT(XamAlloc)
{
    uint32_t size = ctx.r4.u32;
    uint32_t a = AllocVirtual(size, 0x1000, true);
    if (a)
    {
        std::lock_guard<std::mutex> g(g_xamAllocLock);
        g_xamAllocs[a] = (size + 0xFFFu) & ~0xFFFu;
    }
    Log("[mem] XamAlloc(flags 0x%X, size 0x%X) -> 0x%08X", ctx.r3.u32, size, a);
    if (ctx.r5.u32) Store32(ctx.r5.u32, a);
    ctx.r3.u64 = a ? 0 : 0x8007000E; // E_OUTOFMEMORY
}
IMPORT(XamFree)
{
    uint32_t addr = ctx.r3.u32;
    uint32_t size = 0;
    {
        std::lock_guard<std::mutex> g(g_xamAllocLock);
        if (auto it = g_xamAllocs.find(addr); it != g_xamAllocs.end())
        {
            size = it->second;
            g_xamAllocs.erase(it);
        }
    }
    if (size) FreeVirtual(addr, size);
    ctx.r3.u64 = 0;
}

IMPORT(RtlFillMemoryUlong)
{
    uint32_t dst = ctx.r3.u32, len = ctx.r4.u32, pattern = ctx.r5.u32;
    for (uint32_t i = 0; i + 4 <= len; i += 4) Store32(dst + i, pattern);
}
IMPORT(RtlCompareMemoryUlong)
{
    uint32_t src = ctx.r3.u32, len = ctx.r4.u32, pattern = ctx.r5.u32, n = 0;
    while (n + 4 <= len && Load32(src + n) == pattern) n += 4;
    ctx.r3.u64 = n;
}

// ---- Critical sections ---------------------------------------------------------------------
// Guest RTL_CRITICAL_SECTION is backed by a host recursive mutex keyed by guest address.
// Guest fields are kept faithful (titles may inspect them directly):
//   +0x10 LockCount (-1 = free, n = owned with n waiters), +0x14 RecursionCount,
//   +0x18 OwningThread (guest KTHREAD).
static std::mutex g_csMapLock;
static std::unordered_map<uint32_t, std::recursive_mutex*> g_csMap;

static std::recursive_mutex& HostCs(uint32_t cs)
{
    // Entries in g_csMap are never destroyed, so a tiny thread-local direct-mapped cache
    // avoids global lock contention and hash lookups on the hot path.
    struct CacheSlot { uint32_t addr = 0; std::recursive_mutex* mtx = nullptr; };
    static thread_local CacheSlot t_cache[32];
    CacheSlot& slot = t_cache[(cs >> 4) & 31];
    if (slot.addr == cs && slot.mtx) return *slot.mtx;
    std::recursive_mutex* m;
    {
        std::lock_guard<std::mutex> g(g_csMapLock);
        auto& entry = g_csMap[cs];
        if (!entry) entry = new std::recursive_mutex();
        m = entry;
    }
    slot = { cs, m };
    return *m;
}

static void InitCs(uint32_t cs)
{
    Store32(cs + 0x10, 0xFFFFFFFF);
    Store32(cs + 0x14, 0);
    Store32(cs + 0x18, 0);
    HostCs(cs);
}

IMPORT(RtlInitializeCriticalSection) { InitCs(ctx.r3.u32); }
IMPORT(RtlInitializeCriticalSectionAndSpinCount) { InitCs(ctx.r3.u32); ctx.r3.u64 = STATUS_SUCCESS; }
static void CsAcquired(uint32_t cs)
{
    Store32(cs + 0x14, Load32(cs + 0x14) + 1);
    Store32(cs + 0x18, t_kthread);
    Store32(cs + 0x10, 0);
}

IMPORT(RtlEnterCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    HostCs(cs).lock();
    CsAcquired(cs);
}
IMPORT(RtlLeaveCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    uint32_t rec = Load32(cs + 0x14) - 1;
    Store32(cs + 0x14, rec);
    if (rec == 0)
    {
        Store32(cs + 0x18, 0);
        Store32(cs + 0x10, 0xFFFFFFFF);
    }
    HostCs(cs).unlock();
}
IMPORT(RtlTryEnterCriticalSection)
{
    uint32_t cs = ctx.r3.u32;
    bool ok = HostCs(cs).try_lock();
    if (ok) CsAcquired(cs);
    ctx.r3.u64 = ok ? 1 : 0;
}

// ---- TLS ---------------------------------------------------------------------------------------
static std::atomic<uint32_t> g_nextTls{ 0 };
static thread_local uint32_t t_tls[64];

IMPORT(KeTlsAlloc)
{
    uint32_t i = g_nextTls++;
    ctx.r3.u64 = i < 64 ? i : 0xFFFFFFFF;
}
IMPORT(KeTlsFree) { ctx.r3.u64 = 1; }
IMPORT(KeTlsGetValue) { ctx.r3.u64 = ctx.r3.u32 < 64 ? t_tls[ctx.r3.u32] : 0; }
IMPORT(KeTlsSetValue)
{
    if (ctx.r3.u32 < 64) { t_tls[ctx.r3.u32] = ctx.r4.u32; ctx.r3.u64 = 1; }
    else ctx.r3.u64 = 0;
}

// ---- Strings -----------------------------------------------------------------------------------
// ANSI_STRING / UNICODE_STRING: { u16 Length; u16 MaximumLength; u32 Buffer; }
IMPORT(RtlInitAnsiString)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t len = src ? uint16_t(LoadCString(src, 0xFFFE).size()) : 0;
    Store16(dst, len);
    Store16(dst + 2, src ? len + 1 : 0);
    Store32(dst + 4, src);
}
IMPORT(RtlInitUnicodeString)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t len = 0;
    if (src) while (Load16(src + len) != 0 && len < 0xFFFC) len += 2;
    Store16(dst, len);
    Store16(dst + 2, src ? len + 2 : 0);
    Store32(dst + 4, src);
}
IMPORT(RtlFreeAnsiString) {}

// ---- XEX header / modules ----------------------------------------------------------------
// u32 RtlImageXexHeaderField(u32 xexHeaderBase, u32 key): value for keys with size 0,
// otherwise a guest pointer to the field's data; 0 if absent.
IMPORT(RtlImageXexHeaderField)
{
    uint32_t key = ctx.r4.u32;
    const uint8_t* host = GuestPtr(g_xexHeader);
    const auto* hdr = reinterpret_cast<const Xex2Header*>(host);
    uint32_t result = 0;
    for (uint32_t i = 0; i < hdr->headerCount; i++)
    {
        const auto& opt = reinterpret_cast<const Xex2OptHeader*>(hdr + 1)[i];
        if (opt.key != key) continue;
        if ((key & 0xFF) == 0) result = opt.value;
        else result = g_xexHeader + opt.offset;
        break;
    }
    ctx.r3.u64 = result;
}

// Export ordinal -> name tables from XenonUtils (xex.cpp).
extern std::unordered_map<size_t, const char*> XamExports;
extern std::unordered_map<size_t, const char*> XboxKernelExports;

// Module handles: one LDR_DATA_TABLE_ENTRY per system module the title asks for.
// The title module itself is g_moduleEntry.
static std::mutex g_moduleLock;
static std::unordered_map<std::string, uint32_t> g_modules;   // lower-case name -> entry
static std::unordered_map<uint32_t, std::string> g_moduleNames;

static std::string Lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

static uint32_t ModuleHandle(const std::string& rawName)
{
    std::string name = Lower(rawName);
    if (name != "xam.xex" && name != "xboxkrnl.exe") return 0;
    std::lock_guard<std::mutex> g(g_moduleLock);
    auto& h = g_modules[name];
    if (!h)
    {
        h = AllocRuntime(0x100);
        g_moduleNames[h] = name;
    }
    return h;
}

// NTSTATUS XexLoadImage(const char* name, u32 flags, u32 minVersion, u32* handle)
IMPORT(XexLoadImage)
{
    std::string name = LoadCString(ctx.r3.u32);
    uint32_t h = ModuleHandle(name);
    Log("[XexLoadImage] %s -> 0x%08X", name.c_str(), h);
    if (ctx.r6.u32) Store32(ctx.r6.u32, h);
    ctx.r3.u64 = h ? STATUS_SUCCESS : 0xC0000135; // STATUS_DLL_NOT_FOUND
}

// NTSTATUS XexGetModuleHandle(const char* name, u32* handle); name == NULL means the title.
IMPORT(XexGetModuleHandle)
{
    uint32_t h = ctx.r3.u32 ? ModuleHandle(LoadCString(ctx.r3.u32)) : g_moduleEntry;
    if (ctx.r4.u32) Store32(ctx.r4.u32, h);
    ctx.r3.u64 = h ? STATUS_SUCCESS : 0xC0000135;
}

IMPORT(XexUnloadImage) { ctx.r3.u64 = STATUS_SUCCESS; }

// NTSTATUS XexGetProcedureAddress(u32 handle, u32 ordinal, u32* out)
// Resolves to the import thunk the title already links against; otherwise reports
// STATUS_PROCEDURE_NOT_FOUND, which titles treat as "not on this system version".
IMPORT(XexGetProcedureAddress)
{
    uint32_t handle = ctx.r3.u32, ordinal = ctx.r4.u32, out = ctx.r5.u32;
    std::string module;
    {
        std::lock_guard<std::mutex> g(g_moduleLock);
        auto it = g_moduleNames.find(handle);
        if (it != g_moduleNames.end()) module = it->second;
    }
    const auto& table = module == "xboxkrnl.exe" ? XboxKernelExports : XamExports;
    const char* exportName = nullptr;
    if (!module.empty())
        if (auto it = table.find(ordinal); it != table.end()) exportName = it->second;

    uint32_t thunk = 0;
    if (exportName)
    {
        std::string want = std::string("__imp__") + exportName;
        for (auto& f : kFuncSlots)
            if (want == std::string("__imp__") + f.name) { thunk = f.thunk; break; }
    }
    Log("[XexGetProcedureAddress] %s ordinal 0x%X (%s) -> %s", module.empty() ? "?" : module.c_str(), ordinal,
        exportName ? exportName : "unknown", thunk ? "linked thunk" : "not found");
    if (out) Store32(out, thunk);
    ctx.r3.u64 = thunk ? STATUS_SUCCESS : 0xC000007A; // STATUS_PROCEDURE_NOT_FOUND
}

IMPORT(XexCheckExecutablePrivilege) { ctx.r3.u64 = 0; }

IMPORT(XGetGameRegion) { ctx.r3.u64 = 0xFFFF; }
IMPORT(XGetAVPack) { ctx.r3.u64 = 6; }        // HDMI
IMPORT(XGetVideoMode)
{
    // XVIDEO_MODE: width, height, interlaced, widescreen, hi-def, refresh, ...
    uint32_t p = ctx.r3.u32;
    memset(GuestPtr(p), 0, 0x30);
    Store32(p + 0x00, 1280);
    Store32(p + 0x04, 720);
    Store32(p + 0x08, 0);
    Store32(p + 0x0C, 1);
    Store32(p + 0x10, 1);
    Store32(p + 0x14, 0x42700000); // 60.0f
}
IMPORT(XamGetSystemVersion) { ctx.r3.u64 = 0x20000000 | (17559 << 8); }
IMPORT(XamGetExecutionId) { if (ctx.r3.u32) Store32(ctx.r3.u32, 0); ctx.r3.u64 = 0x80004005; }
IMPORT(XamLoaderTerminateTitle)
{
    Log("[XamLoaderTerminateTitle] title asked to exit");
    AchievementsShutdown();
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 0);
#else
    LogFlush();
    _exit(0);
#endif
}
