// Guest address space and simple allocators.
#include "runtime.h"

#include <map>
#include <mutex>
#include <unordered_map>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

uint8_t* g_base = nullptr;

bool CommitGuest(uint32_t addr, uint32_t size)
{
    if (size == 0) return true;
    uint64_t start = addr & ~0xFFFull;
    uint64_t end = (uint64_t(addr) + size + 0xFFF) & ~0xFFFull;
    return VirtualAlloc(g_base + start, size_t(end - start), MEM_COMMIT, PAGE_READWRITE) != nullptr;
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

    // Next-fit coalescing free-list allocator for the 512 MB physical region (0xA0000000-0xC0000000).
    // Next-fit preserves bump-like temporal spacing so recently freed GPU buffers aren't immediately
    // overwritten while the render thread is still finishing a previous frame.
    struct PhysicalAllocator
    {
        static constexpr uint32_t kBase = 0xA0000000u;
        static constexpr uint32_t kLimit = 0xC0000000u;
        static constexpr uint32_t kSize = kLimit - kBase;

        std::mutex lock;
        std::map<uint32_t, uint32_t> freeBlocks{ { kBase, kSize } }; // start -> size (always coalesced)
        std::unordered_map<uint32_t, uint32_t> liveAllocs;           // start -> size
        uint32_t cursor = kBase;
        uint64_t liveBytes = 0;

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
            auto tryRange = [&](std::map<uint32_t, uint32_t>::iterator begin,
                                std::map<uint32_t, uint32_t>::iterator endIt,
                                uint64_t minAddr) -> uint32_t
            {
                for (auto it = begin; it != endIt; ++it)
                {
                    uint64_t blkStart = it->first;
                    uint64_t blkEnd = blkStart + it->second;
                    uint64_t startFrom = (minAddr > blkStart) ? minAddr : blkStart;
                    uint64_t a = (startFrom + align - 1) & ~uint64_t(align - 1);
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
                        cursor = (end < kLimit) ? uint32_t(end) : kBase;
                        memset(g_base + a, 0, size_t(allocSize));
                        return uint32_t(a);
                    }
                }
                return 0;
            };

            auto startIt = freeBlocks.upper_bound(cursor);
            if (startIt != freeBlocks.begin())
            {
                auto prev = std::prev(startIt);
                if (uint64_t(prev->first) + prev->second > cursor)
                    startIt = prev;
            }
            if (uint32_t a = tryRange(startIt, freeBlocks.end(), cursor))
                return a;
            if (uint32_t a = tryRange(freeBlocks.begin(), freeBlocks.end(), kBase))
                return a;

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
    };

    // 0x7FC80000-0x7FCFFFFF is the Xenos GPU register window (MMIO); keep allocators below it.
    BumpRegion g_virtual{ "virtual", 0x40000000, 0x7C000000 };
    // Physical memory: allocated through the 0xA0000000 view; the same bytes are visible at
    // 0xC0000000 and 0xE0000000 (see ReserveGuestSpace).
    PhysicalAllocator g_physical;
    // Runtime-owned kernel structures, in their own area so they never collide with title allocations.
    BumpRegion g_runtime{ "runtime", 0x7C000000, 0x7F000000 };
}

uint32_t AllocVirtual(uint32_t size, uint32_t align) { return g_virtual.Alloc(size, align); }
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
        { Log("[mem] physical view at 0x%llX failed (%lu)", at, GetLastError()); return false; }
    }
    Log("[mem] guest space at %p: physical RAM (512 MB) aliased at 0xA0000000, 0xC0000000, 0xE0000000", g_base);
    return true;
}
