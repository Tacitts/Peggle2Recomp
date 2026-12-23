// Guest address space and simple allocators.
#include "runtime.h"
#include "platform.h"
#include "xenos.h"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>
#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#endif

uint8_t* g_base = nullptr;

#ifndef _WIN32
namespace
{
    constexpr uint32_t kLowGuestPages = 0xA0000000u / 0x1000u; // 655360 4 KB pages
    std::mutex g_commitLock;
    std::atomic<uint64_t> g_commitBits[kLowGuestPages / 64]{};
    uint64_t g_everCommittedBits[kLowGuestPages / 64]{};
}
#endif

bool IsGuestPageCommitted(uint32_t addr)
{
    if (!g_base) return false;
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery(g_base + addr, &m, sizeof(m)) || m.State != MEM_COMMIT || m.Protect == 0 ||
        (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return true;
#else
    if (addr >= 0xA0000000u) return true;
    uint32_t p = addr >> 12;
    return (g_commitBits[p >> 6].load(std::memory_order_acquire) & (1ull << (p & 63))) != 0;
#endif
}

bool CommitGuest(uint32_t addr, uint32_t size)
{
    if (size == 0) return true;
#ifdef _WIN32
    uint64_t start = addr & ~0xFFFull;
    uint64_t end = (uint64_t(addr) + size + 0xFFF) & ~0xFFFull;
    return VirtualAlloc(g_base + start, size_t(end - start), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    std::lock_guard<std::mutex> lk(g_commitLock);
    const uint64_t ps = peggle2::plat::HostPageSize();
    uint64_t guestStart = uint64_t(addr) & ~0xFFFull;
    uint64_t guestEnd = std::min<uint64_t>((uint64_t(addr) + size + 0xFFFull) & ~0xFFFull, kGuestSpace);
    if (guestEnd <= guestStart) return true;
    uint64_t hostStart = guestStart & ~(ps - 1);
    uint64_t hostEnd = std::min<uint64_t>((guestEnd + ps - 1) & ~(ps - 1), kGuestSpace);
    if (mprotect(g_base + hostStart, size_t(hostEnd - hostStart), PROT_READ | PROT_WRITE) != 0)
        return false;
    // Track exact 4 KB guest commit state: never clobber already-committed pages, never fault
    // fresh never-used pages (OS demand-zero), and always zero pages transitioning from
    // previously-decommitted -> committed on macOS (MADV_FREE does not zero immediately) and
    // on >4 KB host pages (Apple Silicon 16 KB boundary pages).
    uint64_t lowEnd = std::min<uint64_t>(guestEnd, 0xA0000000ull);
    for (uint64_t p = guestStart >> 12, pe = lowEnd >> 12; p < pe; ++p)
    {
        const uint64_t mask = 1ull << (p & 63);
        const bool wasCommitted = (g_commitBits[p >> 6].load(std::memory_order_relaxed) & mask) != 0;
        if (!wasCommitted)
        {
            const bool wasEverUsed = (g_everCommittedBits[p >> 6] & mask) != 0;
#if defined(__APPLE__)
            const bool needZero = wasEverUsed;
#else
            const bool needZero = wasEverUsed && (ps > 0x1000);
#endif
            if (needZero) memset(g_base + (p << 12), 0, 0x1000);
            g_everCommittedBits[p >> 6] |= mask;
            g_commitBits[p >> 6].fetch_or(mask, std::memory_order_release);
        }
    }
    return true;
#endif
}

void DecommitGuest(uint32_t addr, uint32_t size)
{
    if (size == 0 || !g_base) return;
#ifdef _WIN32
    uint64_t start = addr & ~0xFFFull;
    uint64_t end = (uint64_t(addr) + size + 0xFFF) & ~0xFFFull;
    if (end > start) VirtualFree(g_base + start, size_t(end - start), MEM_DECOMMIT);
#else
    std::lock_guard<std::mutex> lk(g_commitLock);
    const uint64_t ps = peggle2::plat::HostPageSize();
    uint64_t rawStart = uint64_t(addr) & ~0xFFFull;
    uint64_t rawEnd = std::min<uint64_t>((uint64_t(addr) + size + 0xFFFull) & ~0xFFFull, 0xA0000000ull);
    if (rawEnd <= rawStart) return;
    for (uint64_t p = rawStart >> 12, pe = rawEnd >> 12; p < pe; ++p)
        g_commitBits[p >> 6].fetch_and(~(1ull << (p & 63)), std::memory_order_release);

    // Reclaim every host page overlapping [rawStart, rawEnd) that now has zero live 4 KB guest pages.
    uint64_t hStart = rawStart & ~(ps - 1);
    uint64_t hEnd = std::min<uint64_t>((rawEnd + ps - 1) & ~(ps - 1), 0xA0000000ull);
    const uint64_t guestPerHost = ps >> 12;
    bool inRun = false;
    uint64_t runStart = 0;
    auto flushRun = [&](uint64_t runEnd) {
        if (inRun && runEnd > runStart)
        {
#if defined(__APPLE__)
            madvise(g_base + runStart, size_t(runEnd - runStart), MADV_FREE);
#else
            madvise(g_base + runStart, size_t(runEnd - runStart), MADV_DONTNEED);
#endif
            mprotect(g_base + runStart, size_t(runEnd - runStart), PROT_NONE);
        }
        inRun = false;
    };
    for (uint64_t h = hStart; h < hEnd; h += ps)
    {
        bool anyLive = false;
        uint64_t gp0 = h >> 12;
        for (uint64_t k = 0; k < guestPerHost; ++k)
        {
            uint64_t p = gp0 + k;
            if (g_commitBits[p >> 6].load(std::memory_order_relaxed) & (1ull << (p & 63)))
            {
                anyLive = true;
                break;
            }
        }
        if (!anyLive) { if (!inRun) { runStart = h; inRun = true; } }
        else flushRun(h);
    }
    flushRun(hEnd);
#endif
}

namespace
{
    struct BumpRegion
    {
        const char* name;
        uint32_t next, limit;
        bool commit = true;   // false for the physical region: it is a mapped view, already committed
        std::mutex lock;

        uint32_t Alloc(uint32_t size, uint32_t align)
        {
            if (align < 16) align = 16;
            std::lock_guard<std::mutex> g(lock);
            uint64_t a = (uint64_t(next) + align - 1) & ~uint64_t(align - 1);
            uint64_t end = a + ((uint64_t(size) + 0xFFF) & ~0xFFFull);
            if (end > limit)
            {
                Log("[mem] %s region exhausted (size 0x%X)", name, size);
                return 0;
            }
            next = uint32_t(end);
            if (commit && !CommitGuest(uint32_t(a), uint32_t(end - a)))
            {
                Log("[mem] commit failed at 0x%08X size 0x%X", uint32_t(a), size);
                return 0;
            }
            memset(g_base + a, 0, size_t(end - a));
            return uint32_t(a);
        }
    };

    // First-fit coalescing free-list allocator for guest virtual memory (0x40000000-0x7C000000).
    // All ranges in freeBlocks are guaranteed uncommitted (MEM_RESERVE), so committing on Alloc
    // yields OS-zeroed demand-zero pages without faulting untouched pages into physical RAM.
    struct VirtualAllocator
    {
        static constexpr uint32_t kBase = 0x40000000u;
        static constexpr uint32_t kLimit = 0x7C000000u;
        static constexpr uint32_t kSize = kLimit - kBase;

        std::mutex lock;
        std::map<uint32_t, uint32_t> freeBlocks{ { kBase, kSize } };

        void InsertFreeLocked(uint32_t base, uint32_t size)
        {
            auto next = freeBlocks.lower_bound(base);
            if (next != freeBlocks.end() && uint64_t(base) + size == next->first)
            {
                size += next->second;
                next = freeBlocks.erase(next);
            }
            if (next != freeBlocks.begin())
            {
                auto prev = std::prev(next);
                if (uint64_t(prev->first) + prev->second == base)
                {
                    prev->second += size;
                    return;
                }
            }
            freeBlocks.emplace(base, size);
        }

        uint32_t Alloc(uint32_t size, uint32_t align, bool commit)
        {
            if (align < 0x1000) align = 0x1000;
            if ((align & (align - 1)) != 0)
            {
                uint32_t p = 0x1000;
                while (p < align && p < 0x10000000u) p <<= 1;
                align = p;
            }
            uint64_t allocSize = (uint64_t(size) + 0xFFFull) & ~0xFFFull;
            if (allocSize == 0) allocSize = 0x1000;
            if (allocSize > kSize)
            {
                Log("[mem] virtual allocation too large (size 0x%X)", size);
                return 0;
            }

            std::lock_guard<std::mutex> g(lock);
            for (auto it = freeBlocks.begin(); it != freeBlocks.end(); ++it)
            {
                uint64_t blkStart = it->first;
                uint64_t blkEnd = blkStart + it->second;
                uint64_t a = (blkStart + align - 1) & ~uint64_t(align - 1);
                uint64_t end = a + allocSize;
                if (end <= blkEnd)
                {
                    freeBlocks.erase(it);
                    if (a > blkStart)
                        freeBlocks.emplace(uint32_t(blkStart), uint32_t(a - blkStart));
                    if (end < blkEnd)
                        freeBlocks.emplace(uint32_t(end), uint32_t(blkEnd - end));
                    if (commit && !CommitGuest(uint32_t(a), uint32_t(allocSize)))
                    {
                        Log("[mem] commit failed at 0x%08X size 0x%X", uint32_t(a), size);
                        InsertFreeLocked(uint32_t(a), uint32_t(allocSize));
                        return 0;
                    }
                    return uint32_t(a);
                }
            }
            Log("[mem] virtual region exhausted (size 0x%X, align 0x%X, freeBlocks %zu)", size, align, freeBlocks.size());
            return 0;
        }

        void Free(uint32_t addr, uint32_t size)
        {
            if (addr < kBase || addr >= kLimit || size == 0) return;
            uint32_t base = addr & ~0xFFFu;
            uint64_t end = std::min<uint64_t>((uint64_t(addr) + size + 0xFFFull) & ~0xFFFull, kLimit);
            if (end <= base) return;
            uint32_t freeSize = uint32_t(end - base);

            std::lock_guard<std::mutex> g(lock);
            // Ignore overlapping / duplicate frees safely.
            auto next = freeBlocks.lower_bound(base);
            if (next != freeBlocks.end() && next->first < end) return;
            if (next != freeBlocks.begin())
            {
                auto prev = std::prev(next);
                if (uint64_t(prev->first) + prev->second > base) return;
            }
            DecommitGuest(base, freeSize);
            InsertFreeLocked(base, freeSize);
        }
    };

    // Quarantined first-fit coalescing allocator for the 512 MB physical region (0xA0000000-0xC0000000).
    // Recently freed GPU buffers sit in a 16 MB FIFO quarantine before reuse so the render thread
    // can finish reading prior frames, while first-fit packs live allocations low in the section so
    // untouched upper pages are never faulted into physical RAM.
    struct PhysicalAllocator
    {
        static constexpr uint32_t kBase = 0xA0000000u;
        static constexpr uint32_t kLimit = 0xC0000000u;
        static constexpr uint32_t kSize = kLimit - kBase;
        static constexpr uint64_t kQuarantineLimit = 16ull << 20;

        struct Quarantined { uint32_t base, size; };

        std::mutex lock;
        std::map<uint32_t, uint32_t> freeBlocks{ { kBase, kSize } }; // start -> size (always coalesced)
        std::unordered_map<uint32_t, uint32_t> liveAllocs;           // start -> size
        std::deque<Quarantined> quarantine;
        uint64_t quarantineBytes = 0;
        uint64_t liveBytes = 0;
        uint64_t highWater = kBase;  // highest guest address ever returned (bytes >= highWater are zero)

        void InsertFreeLocked(uint32_t base, uint32_t size)
        {
            auto next = freeBlocks.lower_bound(base);
            if (next != freeBlocks.end() && uint64_t(base) + size == next->first)
            {
                size += next->second;
                next = freeBlocks.erase(next);
            }
            if (next != freeBlocks.begin())
            {
                auto prev = std::prev(next);
                if (uint64_t(prev->first) + prev->second == base)
                {
                    prev->second += size;
                    return;
                }
            }
            freeBlocks.emplace(base, size);
        }

        uint32_t TryFirstFitLocked(uint64_t allocSize, uint32_t align)
        {
            for (auto it = freeBlocks.begin(); it != freeBlocks.end(); ++it)
            {
                uint64_t blkStart = it->first;
                uint64_t blkEnd = blkStart + it->second;
                uint64_t a = (blkStart + align - 1) & ~uint64_t(align - 1);
                uint64_t end = a + allocSize;
                if (end <= blkEnd)
                {
                    freeBlocks.erase(it);
                    if (a > blkStart)
                        freeBlocks.emplace(uint32_t(blkStart), uint32_t(a - blkStart));
                    if (end < blkEnd)
                        freeBlocks.emplace(uint32_t(end), uint32_t(blkEnd - end));
                    liveAllocs.emplace(uint32_t(a), uint32_t(allocSize));
                    liveBytes += allocSize;
                    bool reused = a < highWater;
                    if (reused)
                    {
                        uint64_t dirtyEnd = std::min<uint64_t>(end, highWater);
                        memset(g_base + a, 0, size_t(dirtyEnd - a));
                    }
                    if (end > highWater) highWater = end;
                    if (reused)
                    {
                        uint32_t physBase = uint32_t(a - kBase);
                        GpuInvalidatePhysical(physBase, uint32_t(allocSize));
                        DrawInvalidatePhysical(physBase, uint32_t(allocSize));
                    }
                    return uint32_t(a);
                }
            }
            return 0;
        }

        uint32_t Alloc(uint32_t size, uint32_t align)
        {
            if (align < 0x1000) align = 0x1000;
            if ((align & (align - 1)) != 0)
            {
                uint32_t p = 0x1000;
                while (p < align && p < 0x10000000u) p <<= 1;
                align = p;
            }
            uint64_t allocSize = (uint64_t(size) + 0xFFFull) & ~0xFFFull;
            if (allocSize == 0) allocSize = 0x1000;
            if (allocSize > kSize)
            {
                Log("[mem] physical allocation too large (size 0x%X)", size);
                return 0;
            }

            std::lock_guard<std::mutex> g(lock);
            if (uint32_t a = TryFirstFitLocked(allocSize, align))
                return a;
            // Drain quarantined blocks oldest-first if needed to satisfy the allocation.
            while (!quarantine.empty())
            {
                auto q = quarantine.front();
                quarantine.pop_front();
                quarantineBytes -= q.size;
                InsertFreeLocked(q.base, q.size);
                if (uint32_t a = TryFirstFitLocked(allocSize, align))
                    return a;
            }

            Log("[mem] physical region exhausted (size 0x%X, align 0x%X, live 0x%llX, freeBlocks %zu)",
                size, align, (unsigned long long)liveBytes, freeBlocks.size());
            return 0;
        }

        void Free(uint32_t addr)
        {
            if (addr < kBase) return;
            uint32_t base = kBase | (addr & 0x1FFFFFFFu);

            std::lock_guard<std::mutex> g(lock);
            auto it = liveAllocs.find(base);
            if (it == liveAllocs.end()) return;
            uint32_t size = it->second;
            liveAllocs.erase(it);
            liveBytes -= size;

            // Invalidate on free as well as reuse: the quarantine can keep this
            // address idle indefinitely. The render thread owns D3D resource lifetime.
            GpuInvalidatePhysical(base - kBase, size);
            DrawInvalidatePhysical(base - kBase, size);
            quarantine.push_back({ base, size });
            quarantineBytes += size;
            while (quarantineBytes > kQuarantineLimit && !quarantine.empty())
            {
                auto q = quarantine.front();
                quarantine.pop_front();
                quarantineBytes -= q.size;
                InsertFreeLocked(q.base, q.size);
            }
        }
    };

    // 0x7FC80000-0x7FCFFFFF is the Xenos GPU register window (MMIO); keep allocators below it.
    VirtualAllocator g_virtual;
    // Physical memory: allocated through the 0xA0000000 view; the same bytes are visible at
    // 0xC0000000 and 0xE0000000 (see ReserveGuestSpace).
    PhysicalAllocator g_physical;
    // Runtime-owned kernel structures, in their own area so they never collide with title allocations.
    BumpRegion g_runtime{ "runtime", 0x7C000000, 0x7F000000 };
}

uint32_t AllocVirtual(uint32_t size, uint32_t align, bool commit) { return g_virtual.Alloc(size, align, commit); }
void FreeVirtual(uint32_t addr, uint32_t size) { g_virtual.Free(addr, size); }
uint32_t AllocPhysical(uint32_t size, uint32_t align) { return g_physical.Alloc(size, align); }
void FreePhysical(uint32_t addr) { g_physical.Free(addr); }
uint32_t AllocRuntime(uint32_t size, uint32_t align) { return g_runtime.Alloc(size, align); }

std::string LoadCString(uint32_t addr, size_t max)
{
    std::string s;
    if (!addr) return s;
    for (size_t i = 0; i < max; i++)
    {
        char c = (char)Load8(addr + uint32_t(i));
        if (!c) break;
        s.push_back(c);
    }
    return s;
}

// Guest address space layout:
//   0x00000000-0x9FFFFFFF  ordinary reservation (image, function table, virtual heap, MMIO)
//   0xA0000000-0xBFFFFFFF  \
//   0xC0000000-0xDFFFFFFF   > three views of ONE 512 MB section: the console's physical RAM,
//   0xE0000000-0xFFFFFFFF  /  aliased with 64 KB, 16 MB and 4 KB pages (phys = addr & 0x1FFFFFFF)
// Mapping views inside one reservation needs placeholders (VirtualAlloc2 / MapViewOfFile3,
// Windows 10 1803+), resolved at runtime from kernelbase.dll.
#ifdef _WIN32
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);

bool ReserveGuestSpace()
{
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    auto pVirtualAlloc2 = kb ? (VirtualAlloc2Fn)GetProcAddress(kb, "VirtualAlloc2") : nullptr;
    auto pMapViewOfFile3 = kb ? (MapViewOfFile3Fn)GetProcAddress(kb, "MapViewOfFile3") : nullptr;
    if (!pVirtualAlloc2 || !pMapViewOfFile3)
    {
        Log("[mem] VirtualAlloc2/MapViewOfFile3 unavailable (Windows 10 1803+ required)");
        return false;
    }
    constexpr uint64_t kPhysStart = 0xA0000000ull, kPhysSize = 0x20000000ull;

    g_base = (uint8_t*)pVirtualAlloc2(nullptr, nullptr, kGuestSpace, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    if (!g_base) { Log("[mem] placeholder reservation failed (%lu)", GetLastError()); return false; }

    // Split the placeholder: [0, 0xA0000000) and three 512 MB alias slots. Each split carves
    // the range out of a larger placeholder; the last slot (0xE0000000) is what remains after
    // splitting the previous one, and splitting a placeholder into itself fails (487).
    for (uint64_t at = kPhysStart; at + kPhysSize < kGuestSpace; at += kPhysSize)
        if (!VirtualFree(g_base + at, kPhysSize, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
        { Log("[mem] placeholder split at 0x%llX failed (%lu)", at, GetLastError()); return false; }

    // Low part becomes an ordinary reservation (commit/decommit on demand).
    if (!pVirtualAlloc2(nullptr, g_base, kPhysStart, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0))
    { Log("[mem] low reservation failed (%lu)", GetLastError()); return false; }

    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                        DWORD(kPhysSize >> 32), DWORD(kPhysSize), nullptr);
    if (!section) { Log("[mem] physical section failed (%lu)", GetLastError()); return false; }
    for (uint64_t at = kPhysStart; at < kGuestSpace; at += kPhysSize)
    {
        if (!pMapViewOfFile3(section, GetCurrentProcess(), g_base + at, 0, kPhysSize, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0))
        { Log("[mem] physical view at 0x%llX failed (%lu)", at, GetLastError()); ::CloseHandle(section); return false; }
    }
    ::CloseHandle(section);
    Log("[mem] guest space at %p: physical RAM (512 MB) aliased at 0xA0000000, 0xC0000000, 0xE0000000", g_base);
    return true;
}
#elif defined(__APPLE__)
bool ReserveGuestSpace()
{
    constexpr uint64_t kPhysStart = 0xA0000000ull, kPhysSize = 0x20000000ull;
    // Reserve one contiguous 4 GB virtual region via Mach VM.
    mach_vm_address_t base = 0;
    kern_return_t kr = mach_vm_allocate(mach_task_self(), &base, kGuestSpace, VM_FLAGS_ANYWHERE);
    if (kr != KERN_SUCCESS)
    {
        Log("[mem] mach_vm_allocate(4GB) failed (%d)", int(kr));
        return false;
    }
    g_base = reinterpret_cast<uint8_t*>(base);
    // Guard the low 2.5 GB as PROT_NONE; CommitGuest enables PROT_READ|PROT_WRITE on demand.
    if (mprotect(g_base, kPhysStart, PROT_NONE) != 0)
    {
        Log("[mem] mprotect low guest region failed (%d)", errno);
        return false;
    }
    // 0xA0000000..0xBFFFFFFF is already RW anonymous memory; alias 0xC0000000 and 0xE0000000 to it.
    for (uint64_t at = kPhysStart + kPhysSize; at < kGuestSpace; at += kPhysSize)
    {
        mach_vm_address_t dst = base + at;
        vm_prot_t curProt = VM_PROT_NONE, maxProt = VM_PROT_NONE;
        kr = mach_vm_remap(mach_task_self(), &dst, kPhysSize, 0,
                           VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                           mach_task_self(), base + kPhysStart, FALSE,
                           &curProt, &maxProt, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS)
        {
            Log("[mem] mach_vm_remap at 0x%llX failed (%d)", (unsigned long long)at, int(kr));
            return false;
        }
    }
    // Sanity-check that 0xA0000000, 0xC0000000, and 0xE0000000 truly alias the same physical RAM.
    {
        volatile uint32_t* pA = reinterpret_cast<volatile uint32_t*>(g_base + 0xA0000000ull);
        volatile uint32_t* pC = reinterpret_cast<volatile uint32_t*>(g_base + 0xC0000000ull);
        volatile uint32_t* pE = reinterpret_cast<volatile uint32_t*>(g_base + 0xE0000000ull);
        *pA = 0x50454732u;
        bool ok = (*pC == 0x50454732u) && (*pE == 0x50454732u);
        *pA = 0u;
        if (!ok)
        {
            Log("[mem] macOS Mach VM physical alias verification FAILED (0xA/0xC/0xE not shared)");
            return false;
        }
    }
    Log("[mem] guest space at %p (macOS Mach VM, page %zu B): physical RAM aliased at 0xA0000000, 0xC0000000, 0xE0000000",
        g_base, peggle2::plat::HostPageSize());
    return true;
}
#else
bool ReserveGuestSpace()
{
    constexpr uint64_t kPhysStart = 0xA0000000ull, kPhysSize = 0x20000000ull;
    void* base = mmap(nullptr, kGuestSpace, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED)
    {
        Log("[mem] mmap(4GB) failed (%d)", errno);
        return false;
    }
    g_base = static_cast<uint8_t*>(base);
    int fd = memfd_create("peggle2_phys", MFD_CLOEXEC);
    if (fd < 0)
    {
        Log("[mem] memfd_create failed (%d)", errno);
        return false;
    }
    if (ftruncate(fd, off_t(kPhysSize)) != 0)
    {
        Log("[mem] ftruncate(512MB) failed (%d)", errno);
        close(fd);
        return false;
    }
    for (uint64_t at = kPhysStart; at < kGuestSpace; at += kPhysSize)
    {
        void* p = mmap(g_base + at, kPhysSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
        if (p == MAP_FAILED)
        {
            Log("[mem] mmap physical alias at 0x%llX failed (%d)", (unsigned long long)at, errno);
            close(fd);
            return false;
        }
    }
    close(fd);
    Log("[mem] guest space at %p (Linux memfd, page %zu B): physical RAM aliased at 0xA0000000, 0xC0000000, 0xE0000000",
        g_base, peggle2::plat::HostPageSize());
    return true;
}
#endif
