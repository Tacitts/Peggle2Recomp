// Guest function hooks (XenonRecomp's override mechanism).
//
// Every recompiled function sub_X is a weak alias of __imp__sub_X. Defining a strong sub_X
// here replaces it everywhere; calling __imp__sub_X runs the original code.
//
// Debugging recipe (see docs/DEVELOPMENT.md "Debugging aids"):
//   TRACE_FUNC(addr, "label")      log arguments and return value of a guest function
//   WatchGuestWrite(addr)          hardware write watchpoint (logs value + guest call chain)
//   LogGuestBacktrace()            guest call chain from inside a hook
// Crash reports name the exact guest instruction per frame (PDB line -> "// XXXXXXXX insn").
// Note: a hooked function's original body (__imp__sub_X) may be attributed in call chains
// to the guest function that precedes it, because the function table points at the hook.
#include "runtime.h"
#include "platform.h"
#include "xenos.h"
#include "mouse_aim.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

#define TRACE_FUNC(addr, label)                                                              \
    PPC_FUNC_IMPL(__imp__sub_##addr);                                                         \
    PPC_FUNC(sub_##addr)                                                                      \
    {                                                                                         \
        uint32_t a3 = ctx.r3.u32, a4 = ctx.r4.u32, a5 = ctx.r5.u32, a6 = ctx.r6.u32;          \
        __imp__sub_##addr(ctx, base);                                                         \
        Log("[trace] %s sub_%s(0x%08X, 0x%08X, 0x%08X, 0x%08X) -> 0x%08X", label, #addr,     \
            a3, a4, a5, a6, ctx.r3.u32);                                                      \
    }

// Shader capture: functions that check the container magic 0x102A11xx (found with
// tools/analysis/find_lis.py). Before each runs, any pointer argument that points at a
// container is saved to build/runtime/shaders/.
#define CAPTURE_SHADER_ARGS(addr)                                                             \
    PPC_FUNC_IMPL(__imp__sub_##addr);                                                         \
    PPC_FUNC(sub_##addr)                                                                      \
    {                                                                                         \
        SaveShaderContainer(ctx.r3.u32, "sub_" #addr " r3") ||                                \
        SaveShaderContainer(ctx.r4.u32, "sub_" #addr " r4") ||                                \
        SaveShaderContainer(ctx.r5.u32, "sub_" #addr " r5") ||                                \
        SaveShaderContainer(ctx.r6.u32, "sub_" #addr " r6");                                  \
        __imp__sub_##addr(ctx, base);                                                         \
    }

CAPTURE_SHADER_ARGS(82615118)
CAPTURE_SHADER_ARGS(82635B48)
CAPTURE_SHADER_ARGS(82636C60)
CAPTURE_SHADER_ARGS(82660780)
CAPTURE_SHADER_ARGS(82673CB0)
CAPTURE_SHADER_ARGS(826F2AE8)
CAPTURE_SHADER_ARGS(8272EB90)
CAPTURE_SHADER_ARGS(827CBBC0)

// The game's format-into-string helper (r3 = destination std::string, r4 = format, r5.. = args).
// Calls whose format is a printable string in the image are mirrored into our log as [game]
// lines (this is how "Startup failed. Reason=10" was found).
PPC_FUNC_IMPL(__imp__sub_82453B78);
PPC_FUNC(sub_82453B78)
{
    bool inImage = ctx.r4.u32 >= 0x82000000 && ctx.r4.u32 < 0x82DF0000;
    std::string fmt = inImage ? LoadCString(ctx.r4.u32, 512) : std::string();
    bool printable = fmt.size() >= 4;
    for (char ch : fmt)
        if (((unsigned char)ch < 0x20 && ch != '\n' && ch != '\t') || (unsigned char)ch >= 0x7F) printable = false;
    if (printable)
    {
        uint32_t args[4] = { ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32 };
        std::string out;
        int ai = 0;
        for (size_t i = 0; i < fmt.size(); i++)
        {
            if (fmt[i] != '%' || i + 1 >= fmt.size()) { out.push_back(fmt[i]); continue; }
            char c = fmt[++i];
            if (c == '%') { out.push_back('%'); continue; }
            uint32_t a = ai < 4 ? args[ai++] : 0;
            char buf[64];
            if (c == 's') out += LoadCString(a, 256);
            else if (c == 'x' || c == 'X') { snprintf(buf, sizeof(buf), "%x", a); out += buf; }
            else { snprintf(buf, sizeof(buf), "%d", int32_t(a)); out += buf; }
        }
        // Suppress flooding from hot per-frame format strings (e.g. thousands of "Object_Pan_Warp").
        static std::mutex gameLogLock;
        static std::string lastGameLog;
        static uint32_t repeatCount = 0;
        bool emit = false;
        uint32_t flushedRepeats = 0;
        std::string prevMsg;
        {
            std::lock_guard<std::mutex> lk(gameLogLock);
            if (out == lastGameLog)
            {
                ++repeatCount;
            }
            else
            {
                if (repeatCount > 0) { flushedRepeats = repeatCount; prevMsg = lastGameLog; repeatCount = 0; }
                lastGameLog = out;
                emit = true;
            }
        }
        if (flushedRepeats > 0) Log("[game] (previous line repeated %u more times)", flushedRepeats);
        if (emit) Log("[game] %s", out.c_str());
    }
    __imp__sub_82453B78(ctx, base);
}

// ---- Flip pacing ---------------------------------------------------------------------------
// The title's D3D counts flips at device+16976: its vblank handler (0x8261EF88, r3 = device)
// flips queued frames whose target vblank has come, and the flip-request handler (0x8261F0B8,
// GPU interrupt) flips at once when a frame is due now. Each increase is one frame flipped,
// in order; the renderer then presents the next submitted frame (render.cpp).
static std::atomic<uint32_t> g_d3dDevice{ 0 };
static uint32_t g_flipCount = 0;   // GPU thread only (both handlers run on it)
static int64_t g_vblankQpc = 0;    // when the title's vblank handler last ran (PEGGLE2_FLIP_LOG)
static const bool g_flipLog = getenv("PEGGLE2_FLIP_LOG") != nullptr;
static void NoteFlips()
{
    uint32_t dev = g_d3dDevice.load(std::memory_order_relaxed);
    if (!dev) return;
    uint32_t n = Load32(dev + 16976);
    for (uint32_t i = g_flipCount; i != n && n - i < 8; i++) RendererGuestFlip();
    g_flipCount = n;
}
PPC_FUNC_IMPL(__imp__sub_8261EF88);
PPC_FUNC(sub_8261EF88)
{
    if (!g_d3dDevice.load(std::memory_order_relaxed))
    {
        g_d3dDevice = ctx.r3.u32;
        g_flipCount = Load32(ctx.r3.u32 + 16976);
    }
    if (g_flipLog)
    {
        g_vblankQpc = peggle2::plat::QpcNow();
    }
    __imp__sub_8261EF88(ctx, base);
    NoteFlips();
}

// D3D ring-buffer kickoff (writes CP_RB_WPTR after VdSwap and command flushes): wake the GPU
// thread immediately instead of waiting for its 1 ms poll.
PPC_FUNC_IMPL(__imp__sub_82624250);
PPC_FUNC(sub_82624250)
{
    __imp__sub_82624250(ctx, base);
    GpuWake();
}

// BinkDoFrameAsync: drain kicked-off GPU ring packets before BinkAsy3 overwrites the double-
// buffered YUV(A) movie planes that the previous frame's draw still references.
PPC_FUNC_IMPL(__imp__sub_8288B1C8);
PPC_FUNC(sub_8288B1C8)
{
    GpuDrainRing();
    __imp__sub_8288B1C8(ctx, base);
}

// Draw_Bink_textures (d3dDevice, bink, textures, width=r6, height=r7, x=f1, y=f2, sx=f3, sy=f4, alpha=f5):
// PopCap's Xbox 360 movie player passes the Bink video's native width/height directly in 1280x720
// screen coordinates with scale=1.0. For 1920x1080 videos (Windy & Jimmy Magical Masters intro/trial
// cutscenes), that zooms 1.5x into the top-left corner and crops off the right and bottom thirds.
// Scale oversized movies cleanly into 1280x720 while preserving native 1080p YUV plane detail.
PPC_FUNC_IMPL(__imp__sub_8248DD48);
PPC_FUNC(sub_8248DD48)
{
    const float w = float(ctx.r6.s32);
    const float h = float(ctx.r7.s32);
    const float ox = float(ctx.f1.f64);
    const float oy = float(ctx.f2.f64);
    const float sx = float(ctx.f3.f64);
    const float sy = float(ctx.f4.f64);
    const float totalW = w * sx + 2.0f * std::max(0.0f, ox);
    const float totalH = h * sy + 2.0f * std::max(0.0f, oy);
    if (totalW > 1280.5f || totalH > 720.5f)
    {
        const float fit = std::min(1280.0f / totalW, 720.0f / totalH);
        ctx.f1.f64 = double(ox * fit);
        ctx.f2.f64 = double(oy * fit);
        ctx.f3.f64 = double(sx * fit);
        ctx.f4.f64 = double(sy * fit);
    }
    __imp__sub_8248DD48(ctx, base);
}

// D3D GPU wait helpers (called by BlockOnFence, flip queue limit, ring space wait, and query waits):
// the title's spin-wait step (sub_8261D378) originally relied on Xenon db16cyc instructions that
// recompile to no-ops, causing the main thread to busy-spin at ~80-100% of a CPU core waiting for
// vblank/fences. Sleep on GPU progress notifications after a couple of quick checks.
static thread_local uint64_t t_d3dWaitSeq = 0;
static thread_local uint32_t t_d3dWaitSpins = 0;
PPC_FUNC_IMPL(__imp__sub_8261D280);
PPC_FUNC(sub_8261D280)
{
    t_d3dWaitSeq = GpuProgressSeq();
    t_d3dWaitSpins = 0;
    __imp__sub_8261D280(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_8261D378);
PPC_FUNC(sub_8261D378)
{
    __imp__sub_8261D378(ctx, base);
    if (ctx.r3.u32 != 0)
    {
        if (t_d3dWaitSpins < 2)
        {
            if (t_d3dWaitSpins == 0) t_d3dWaitSeq = GpuProgressSeq();
            ++t_d3dWaitSpins;
            peggle2::plat::CpuPause();
        }
        else
        {
            GpuWaitForProgress(t_d3dWaitSeq);
        }
    }
}

// ---- Optional 60 fps: PEGGLE2_60FPS=1 -----------------------------------------------------------
// The title runs its logic at a fixed 60 updates per second and draws every second update: the
// frame step (0x8242F8A8, loop mode byte 0x828CE748 = 1) calls the update (0x8242F2C8) and the
// per-update tick (0x8243CE30, fixed step in f31) twice, then draws, and every flip request is
// 0x205 (swap interval 2: bits 8-11; tear threshold 5% in the low byte), so 30 fps on a 60 Hz
// display. With PEGGLE2_60FPS set, the second update pair is skipped and the flip handler
// (0x8261F0B8, called from the GPU interrupt) sees interval 1: one update per drawn frame, the
// same 60 updates per second, drawn at 60 fps. If a frame takes longer than a vblank the game
// slows down (as a 60 fps console game would) instead of skipping.
static bool Sixty()
{
    static const bool on = getenv("PEGGLE2_60FPS") && atoi(getenv("PEGGLE2_60FPS")) != 0;
    return on;
}
PPC_FUNC_IMPL(__imp__sub_8261F0B8);
PPC_FUNC(sub_8261F0B8)
{
    if (Sixty() && ((ctx.r3.u32 >> 8) & 0xF) > 1)
        ctx.r3.u64 = (ctx.r3.u32 & ~0xF00u) | 0x100u;
    // Tear window (low byte, percent of a vblank): a frame that is due but arrives more than 5%
    // into the current vblank waits for the next one, to avoid tearing on the console. Our
    // presentation is always vsynced (no tearing possible) and adds its own vblank of latency,
    // so that wait only made late movie frames later and pushed the following flips back.
    // 100% flips a late frame at once. PEGGLE2_TEAR_WINDOW=<percent> overrides (5 = console).
    static const uint32_t tearWindow = [] {
        const char* v = getenv("PEGGLE2_TEAR_WINDOW");
        return v ? uint32_t(std::clamp(atoi(v), 0, 100)) : 100u;
    }();
    ctx.r3.u64 = (ctx.r3.u32 & ~0xFFu) | tearWindow;
    // PEGGLE2_FLIP_LOG: one line per flip request (movie cadence work): the vblank count, the
    // previous flip's target, the new target, how far into the current vblank the request came,
    // and whether it was late (due at or before this vblank).
    uint32_t dev = g_d3dDevice.load(std::memory_order_relaxed);
    uint32_t vb = 0, lastTarget = 0, flipsBefore = 0, interval = (ctx.r3.u32 >> 8) & 0xF;
    if (g_flipLog && dev) { vb = Load32(dev + 16952); lastTarget = Load32(dev + 16960); flipsBefore = Load32(dev + 16976); }
    __imp__sub_8261F0B8(ctx, base);
    if (g_flipLog && dev)
    {
        static int n = 0;
        int64_t q = peggle2::plat::QpcNow(), f = peggle2::plat::QpcFreq();
        double into = g_vblankQpc ? double(q - g_vblankQpc) * 1000.0 / double(f) : -1;
        uint32_t target = Load32(dev + 16960), flips = Load32(dev + 16976);
        if (n++ < 600)
            Log("[flip] req %d: vblank %u, last target %u, interval %u -> target %u (%+d), %.1f ms into the vblank, %s%s", n, vb, lastTarget,
                interval, target, int(target - vb), into, flips != flipsBefore ? "flipped now" : "queued",
                lastTarget + interval <= vb ? ", LATE" : "");
    }
    NoteFlips();   // an immediate flip
}
PPC_FUNC_IMPL(__imp__sub_8242F2C8);
PPC_FUNC(sub_8242F2C8)
{
    if (Sixty() && uint32_t(ctx.lr) == 0x8242FA0C) return;   // second update of the frame step
    MouseMenuUpdate(ctx, base);   // pointer events for the menus (mouse_aim.cpp)
    __imp__sub_8242F2C8(ctx, base);
}
PPC_FUNC_IMPL(__imp__sub_8243CE30);
PPC_FUNC(sub_8243CE30)
{
    if (Sixty() && uint32_t(ctx.lr) == 0x8242FA34) return;   // its per-update tick
    __imp__sub_8243CE30(ctx, base);
}

// The bank loader repeatedly acquires a reference by ID. Keep the guest table and
// critical section authoritative: inserts and releases still run in guest code.
PPC_EXTERN_FUNC(__imp__RtlEnterCriticalSection);
PPC_EXTERN_FUNC(__imp__RtlLeaveCriticalSection);
PPC_FUNC(sub_825441C0)
{
    const uint32_t table = ctx.r3.u32, id = ctx.r4.u32;
    __imp__RtlEnterCriticalSection(ctx, base);
    uint32_t node = Load32(table + 28 + 4 * (id % 193));
    while (node && Load32(node + 8) != id) node = Load32(node + 4);
    if (node) Store32(node + 12, Load32(node + 12) + 1);
    ctx.r3.u64 = table;
    __imp__RtlLeaveCriticalSection(ctx, base);
    ctx.r3.u64 = node;
}

// The resource parser compares names byte by byte. Its comparator normalizes
// the result to -1/0/1, unlike the host memcmp.
PPC_FUNC(sub_821443E8)
{
    const uint32_t length = ctx.r5.u32;
    const int result = length ? memcmp(GuestPtr(ctx.r3.u32), GuestPtr(ctx.r4.u32), length) : 0;
    ctx.r3.s64 = (result > 0) - (result < 0);
}

// PopAnim's signed frame-index lookup. Follow the guest tree directly and
// return its sentinel for a miss. Equal keys must return the leftmost match.
PPC_FUNC(sub_823F91A0)
{
    const uint32_t head = Load32(ctx.r4.u32 + 4);
    uint32_t node = Load32(head + 4), match = head;
    if (!Load8(node + 73))
    {
        const int32_t key = int32_t(Load32(ctx.r5.u32));
        do
        {
            const int32_t value = int32_t(Load32(node + 12));
            if (value == key) match = node;
            node = Load32(node + (value < key ? 8 : 0));
        } while (!Load8(node + 73));
    }
    Store32(ctx.r3.u32, match);
}

// ---- Native memcpy ----------------------------------------------------------------------------
// 0x825F0AE0 is the title's memcpy (r3 dest, r4 src, r5 length; returns dest): 290 PowerPC
// instructions with 8/32-byte paths and dcbt hints, called from 1,083 places, and the hottest
// function in loading spikes. Guest memory is one flat block, so a host copy does the same job.
// memmove keeps overlapping copies well-defined (the title's routine copies forward in chunks).
PPC_FUNC_IMPL(__imp__sub_825F0AE0);
PPC_FUNC(sub_825F0AE0)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
    // r3 (the return value) is already the destination.
}

// ---- Native memmove ---------------------------------------------------------------------------
// 0x825EEB90 is the title's memmove (r3 dest, r4 src, r5 length; returns dest), called from 291
// places: forward moves already went to the memcpy above, backward ones (shifting a list's tail,
// e.g. the resource loader erasing finished entries every frame while loading) copied a word at
// a time in recompiled code.
PPC_FUNC_IMPL(__imp__sub_825EEB90);
PPC_FUNC(sub_825EEB90)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
    // r3 (the return value) is already the destination.
}

// ---- Native XMemCpy / XMemCpyStreaming --------------------------------------------------------
// 0x8260C230 (XMemCpy), 0x8260C180 (cached VMX128 copy), 0x8260C0D0 (streaming VMX128 copy):
// for copies >= 256 bytes they dispatched to 0x8260E9C0/0x8260E630, running emulated SIMDe
// vperm128 + byte-by-byte stvlx128 loops (35-60% of 60-167 ms loading/gameplay spikes).
PPC_FUNC_IMPL(__imp__sub_8260C0D0);
PPC_FUNC(sub_8260C0D0)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
}
PPC_FUNC_IMPL(__imp__sub_8260C180);
PPC_FUNC(sub_8260C180)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
}
PPC_FUNC_IMPL(__imp__sub_8260C230);
PPC_FUNC(sub_8260C230)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
}
PPC_FUNC_IMPL(__imp__sub_8260C2B8);
PPC_FUNC(sub_8260C2B8)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
}
PPC_FUNC_IMPL(__imp__sub_825F0F68);
PPC_FUNC(sub_825F0F68)
{
    uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
    if (len && dst != src) memmove(GuestPtr(dst), GuestPtr(src), len);
}

// ---- Native CRT memset / memcmp / memchr / string routines ------------------------------------
PPC_FUNC_IMPL(__imp__sub_825F10B0);
PPC_FUNC(sub_825F10B0)   // memset(dst, c, len) -> dst
{
    uint32_t dst = ctx.r3.u32, len = ctx.r5.u32;
    if (len) memset(GuestPtr(dst), int(ctx.r4.u8), len);
}
PPC_FUNC_IMPL(__imp__sub_825F1C50);
PPC_FUNC(sub_825F1C50)   // memcmp(a, b, len)
{
    uint32_t len = ctx.r5.u32;
    ctx.r3.s64 = len ? memcmp(GuestPtr(ctx.r3.u32), GuestPtr(ctx.r4.u32), len) : 0;
}
PPC_FUNC_IMPL(__imp__sub_825EEDC0);
PPC_FUNC(sub_825EEDC0)   // memchr(s, c, len)
{
    uint32_t s = ctx.r3.u32, len = ctx.r5.u32;
    if (!len) { ctx.r3.u64 = 0; return; }
    const void* p = memchr(GuestPtr(s), int(ctx.r4.u8), len);
    ctx.r3.u64 = p ? uint32_t(s + (static_cast<const uint8_t*>(p) - GuestPtr(s))) : 0;
}
PPC_FUNC_IMPL(__imp__sub_825F0850);
PPC_FUNC(sub_825F0850)   // strchr(s, c)
{
    uint32_t s = ctx.r3.u32;
    const char* base_s = reinterpret_cast<const char*>(GuestPtr(s));
    const char* p = strchr(base_s, int(ctx.r4.u8));
    ctx.r3.u64 = p ? uint32_t(s + (p - base_s)) : 0;
}
PPC_FUNC_IMPL(__imp__sub_825F1BF0);
PPC_FUNC(sub_825F1BF0)   // strrchr(s, c)
{
    uint32_t s = ctx.r3.u32;
    const char* base_s = reinterpret_cast<const char*>(GuestPtr(s));
    const char* p = strrchr(base_s, int(ctx.r4.u8));
    ctx.r3.u64 = p ? uint32_t(s + (p - base_s)) : 0;
}
PPC_FUNC_IMPL(__imp__sub_825EF500);
PPC_FUNC(sub_825EF500)   // _stricmp(a, b) (ASCII A-Z -> a-z)
{
    const uint8_t* a = GuestPtr(ctx.r3.u32);
    const uint8_t* b = GuestPtr(ctx.r4.u32);
    for (;;)
    {
        uint8_t ca = *a++, cb = *b++;
        if (ca != cb)
        {
            if (ca >= 'A' && ca <= 'Z') ca |= 32;
            if (cb >= 'A' && cb <= 'Z') cb |= 32;
            if (ca != cb) { ctx.r3.s64 = int32_t(ca) - int32_t(cb); return; }
        }
        if (cb == 0) { ctx.r3.s64 = 0; return; }
    }
}
PPC_FUNC_IMPL(__imp__sub_825EED88);
PPC_FUNC(sub_825EED88)   // wcslen(s) (16-bit big-endian units; 0 is 0x0000 in either endian)
{
    const uint16_t* p = reinterpret_cast<const uint16_t*>(GuestPtr(ctx.r3.u32));
    uint32_t n = 0;
    while (p[n] != 0) n++;
    ctx.r3.u64 = n;
}

// ---- Native Sexy::Buffer readers --------------------------------------------------------------
// 0x82427508 (ReadByte), 0x824275A0 (ReadBoolean), 0x824275D0 (ReadShort), 0x82427620 (ReadLong):
// called millions of times while deserializing PopCap resource/animation data during level loads
// (40-50% of 70-200 ms loading spikes). Layout: +4 data, +8 end, +24 readBitPos (int32).
// PopAnim's frame parser (82404ED8) reads length-prefixed strings byte by
// byte. Construct inline strings directly, leaving allocation, truncated input
// and unaligned bit streams to the original reader.
PPC_FUNC_IMPL(__imp__sub_82428428);
PPC_FUNC(sub_82428428)
{
    const uint32_t out = ctx.r3.u32, self = ctx.r4.u32;
    const uint32_t bits = Load32(self + 24), data = Load32(self + 4), end = Load32(self + 8);
    const uint64_t pos = uint64_t(data) + bits / 8;
    if (!(bits & 0x80000007u) && pos + 2 <= end)
    {
        const uint8_t* src = base + pos;
        const uint32_t len = src[0] | (uint32_t(src[1]) << 8);
        if (len < 16 && pos + 2 + len <= end)
        {
            memcpy(base + out, src + 2, len);
            Store8(out + len, 0);
            Store32(out + 16, len);
            Store32(out + 20, 15);
            Store32(self + 24, bits + (len + 2) * 8);
            return; // r3 already points to the result
        }
    }
    __imp__sub_82428428(ctx, base);
}

static inline uint8_t BufferReadByte(uint32_t self, uint8_t* base)
{
    int32_t bitPos = int32_t(Load32(self + 24));
    uint32_t data = Load32(self + 4), end = Load32(self + 8);
    int32_t size = int32_t(end - data);
    if ((bitPos + 7) / 8 >= size) return 0;
    int32_t bytePos = bitPos / 8;
    int32_t bitOff = bitPos - bytePos * 8;
    Store32(self + 24, uint32_t(bitPos + 8));
    if (bitOff == 0) return base[data + uint32_t(bytePos)];
    uint8_t b0 = base[data + uint32_t(bytePos)];
    uint8_t b1 = base[data + uint32_t(bytePos) + 1];
    return uint8_t((b0 >> uint8_t(bitOff)) | (b1 << (8 - bitOff)));
}
PPC_FUNC_IMPL(__imp__sub_82427508);
PPC_FUNC(sub_82427508)
{
    ctx.r3.u64 = BufferReadByte(ctx.r3.u32, base);
}
PPC_FUNC_IMPL(__imp__sub_824275A0);
PPC_FUNC(sub_824275A0)
{
    ctx.r3.u64 = BufferReadByte(ctx.r3.u32, base) != 0 ? 1 : 0;
}
PPC_FUNC_IMPL(__imp__sub_824275D0);
PPC_FUNC(sub_824275D0)
{
    uint32_t self = ctx.r3.u32;
    int32_t bitPos = int32_t(Load32(self + 24));
    uint32_t data = Load32(self + 4), end = Load32(self + 8);
    int32_t size = int32_t(end - data);
    if (bitPos >= 0 && (bitPos & 7) == 0 && (bitPos >> 3) + 2 <= size)
    {
        const uint8_t* p = base + data + uint32_t(bitPos >> 3);
        Store32(self + 24, uint32_t(bitPos + 16));
        ctx.r3.s64 = int16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
        return;
    }
    uint16_t lo = BufferReadByte(self, base);
    uint16_t hi = BufferReadByte(self, base);
    ctx.r3.s64 = int16_t(lo | (hi << 8));
}
PPC_FUNC_IMPL(__imp__sub_82427620);
PPC_FUNC(sub_82427620)
{
    uint32_t self = ctx.r3.u32;
    int32_t bitPos = int32_t(Load32(self + 24));
    uint32_t data = Load32(self + 4), end = Load32(self + 8);
    int32_t size = int32_t(end - data);
    if (bitPos >= 0 && (bitPos & 7) == 0 && (bitPos >> 3) + 4 <= size)
    {
        uint32_t v;
        memcpy(&v, base + data + uint32_t(bitPos >> 3), 4);   // little-endian host matches LE buffer
        Store32(self + 24, uint32_t(bitPos + 32));
        ctx.r3.u64 = v;
        return;
    }
    uint32_t b0 = BufferReadByte(self, base);
    uint32_t b1 = BufferReadByte(self, base);
    uint32_t b2 = BufferReadByte(self, base);
    uint32_t b3 = BufferReadByte(self, base);
    ctx.r3.u64 = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
}

// ---- PEGGLE2_XMA_DUMP: the sound engine's named commands (debugging) ----------------------------
// Wwise turns event, state and switch names into IDs (AK::SoundEngine::GetIDFromString: 0x82521538
// for char names, lowercased, 0x825213F8 for wide names; both hash with FNV-1 at 0x825213B0). With
// the XMA dump on, every name and its ID is logged with a millisecond time (steady_clock, the
// same clock as the [xmadump] lines), to line the game's sound commands up with the music voices.
static bool SoundNamesLogged()
{
    static const bool on = getenv("PEGGLE2_XMA_DUMP") != nullptr;
    return on;
}
static bool SoundEventsLogged()
{
    static const bool on = getenv("PEGGLE2_AUDIO_TRACE") != nullptr;
    return on;
}
PPC_FUNC_IMPL(__imp__sub_82521538);
PPC_FUNC(sub_82521538)
{
    uint32_t name = ctx.r3.u32;
    __imp__sub_82521538(ctx, base);
    if (!name || (!SoundNamesLogged() && !SoundEventsLogged())) return;
    const char* sound = reinterpret_cast<const char*>(GuestPtr(name));
    // The title looks up RTPC names every frame. For a long trace, log sound events only.
    if (SoundNamesLogged() || strncmp(sound, "Play_", 5) == 0 || strncmp(sound, "Stop_", 5) == 0)
        Log("[sndname] t=%llu \"%.120s\" -> %08X", (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), sound, ctx.r3.u32);
}
PPC_FUNC_IMPL(__imp__sub_825213F8);
PPC_FUNC(sub_825213F8)
{
    uint32_t name = ctx.r3.u32;
    __imp__sub_825213F8(ctx, base);
    if (SoundNamesLogged() && name)
    {
        char buf[128];
        size_t n = 0;
        for (; n + 1 < sizeof(buf); n++)   // big-endian UTF-16, shown as ASCII
        {
            uint16_t c = Load16(name + uint32_t(n) * 2);
            if (!c) break;
            buf[n] = c < 128 ? char(c) : '?';
        }
        buf[n] = 0;
        Log("[sndname] t=%llu L\"%s\" -> %08X", (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), buf, ctx.r3.u32);
    }
}

// Sound-engine parameters (RTPCs) set by name, with their values: AK::SoundEngine::SetRTPCValue(const char*,
// float, ...) at 0x82521710 and the variant at 0x82524190 (both hash the name, value in f1). Logged with
// PEGGLE2_XMA_DUMP when a parameter's value changes (the game sets several every frame).
static void LogRtpc(uint32_t namePtr, double value, const char* which)
{
    if (!SoundNamesLogged() || !namePtr) return;
    static std::mutex lock;
    static std::unordered_map<std::string, double> last;
    std::string name((const char*)GuestPtr(namePtr));
    std::lock_guard<std::mutex> g(lock);
    auto it = last.find(name);
    if (it != last.end() && it->second == value) return;
    last[name] = value;
    Log("[sndrtpc] t=%llu %s \"%s\" = %g", (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(), which, name.c_str(), value);
}
PPC_FUNC_IMPL(__imp__sub_82521710);
PPC_FUNC(sub_82521710) { LogRtpc(ctx.r3.u32, ctx.f1.f64, "set"); __imp__sub_82521710(ctx, base); }
PPC_FUNC_IMPL(__imp__sub_82524190);
PPC_FUNC(sub_82524190) { LogRtpc(ctx.r3.u32, ctx.f1.f64, "set2"); __imp__sub_82524190(ctx, base); }

// ---- XMA hardware sync point ----------------------------------------------------------------------
// The sound engine's XMA code (callers at 0x82570A18-0x82571D24) waits at 0x8260BC70 until the
// hardware has moved past a context (it polls CurrentContextIndex, register 0x606, against its
// list) before changing that context. Our register window is plain memory, so the poll matched at
// once (33,200 calls in 90 s, 0.3 ms in all) even while a decoder tick was working on the context.
// The decoder works on every context under XmaDecoderLock: waiting for that lock is the same sync
// point (uncontended almost always).
PPC_FUNC_IMPL(__imp__sub_8260BC70);
PPC_FUNC(sub_8260BC70)
{
    { std::lock_guard<std::mutex> sync(XmaDecoderLock()); }
    __imp__sub_8260BC70(ctx, base);
}

// ---- Main Menu: remove the unused Store ("COMING SOON") button and center the 4 bottom icons ----
// MainMenuPanel::Init (0x821F6210) builds buttons 0..6 in panel+4 and writes each button's D-pad
// neighbors at +704 (Up), +708 (Down), +712 (Left), +716 (Right):
//   0 = Single Player, 2 = Multiplayer,
//   1 = Leaderboards, 3 = Achievements, 4 = Store (removed), 5 = Help & Options, 6 = Exit.
// MainMenuPanel::LayoutButtons (0x821F6540) resolves MainMenuLayout via 0x821F68D0 and places the
// Store button through 0x82234758 (return address 0x821F6654). Skipping that placement keeps the
// Store widget out of the display container while leaving the map entry intact for panel teardown,
// and shifting the remaining 4 placeholders inward by 270 design units (84 px at 720p) preserves
// both the row center and original inter-icon spacing.
static void InvalidateMainMenuStoreRegion(uint32_t btn)
{
    if (btn < 0x10000) return;
    auto storeF = [](uint32_t addr, float v) {
        uint32_t u = 0;
        memcpy(&u, &v, sizeof(u));
        Store32(addr, u);
    };
    const uint32_t region = btn + 112;   // RectSpatial attached by MainMenuState::AddButton (0x82245948)
    storeF(region + 4, -10000.0f);       // x
    storeF(region + 8, -10000.0f);       // y
    storeF(region + 12, 0.0f);           // w
    storeF(region + 16, 0.0f);           // h
    storeF(region + 20, -10000.0f);      // x0
    storeF(region + 24, -10001.0f);      // x1 < x0 => ContainsPoint (0x8225C560) always false
    storeF(region + 28, -10000.0f);      // y0
    storeF(region + 32, -10001.0f);      // y1 < y0
}

PPC_FUNC_IMPL(__imp__sub_821E55A0);   // std::map<int, MainMenuButton>::operator[]
PPC_FUNC_IMPL(__imp__sub_821F6210);
PPC_FUNC(sub_821F6210)
{
    const uint32_t panel = ctx.r3.u32;
    __imp__sub_821F6210(ctx, base);
    if (panel < 0x10000 || Load32(panel) == 0) return;

    const PPCContext saved = ctx;
    auto findBtn = [&](int32_t id) -> uint32_t {
        PPCContext c = saved;
        c.r1.u32 = saved.r1.u32 - 0x200u;
        const uint32_t keyAddr = c.r1.u32 + 0x100u;
        Store32(keyAddr, uint32_t(id));
        c.r3.u64 = panel + 4;
        c.r4.u64 = keyAddr;
        __imp__sub_821E55A0(c, base);
        return c.r3.u32;
    };

    if (uint32_t mp = findBtn(2)) Store32(mp + 708, 3);        // Multiplayer Down -> Achievements
    if (uint32_t ach = findBtn(3)) Store32(ach + 716, 5);      // Achievements Right -> Help & Options
    if (uint32_t opt = findBtn(5)) Store32(opt + 712, 3);      // Help & Options Left -> Achievements
    if (uint32_t store = findBtn(4))
    {
        Store32(store + 704, 2);
        Store32(store + 708, 3);
        Store32(store + 712, 3);
        Store32(store + 716, 5);
        InvalidateMainMenuStoreRegion(store);
    }
    ctx = saved;
}

PPC_FUNC_IMPL(__imp__sub_821F68D0);
PPC_FUNC(sub_821F68D0)
{
    __imp__sub_821F68D0(ctx, base);
    const uint32_t layout = ctx.r3.u32;
    if (layout < 0x10000) return;

    auto storeF = [](uint32_t addr, float v) {
        uint32_t u = 0;
        memcpy(&u, &v, sizeof(u));
        Store32(addr, u);
    };
    const int32_t lbX = int32_t(Load32(layout + 292));
    const int32_t achX = int32_t(Load32(layout + 132));
    const int32_t optX = int32_t(Load32(layout + 260));
    const int32_t exitX = int32_t(Load32(layout + 324));
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        Log("[menu] MainMenuLayout bottom-row x: lb=%d ach=%d opt=%d exit=%d", lbX, achX, optX, exitX);
    }
    if (lbX == 1102) Store32(layout + 292, 1372);              // Leaderboards (+270 design units / +84 px)
    if (achX == 1642) Store32(layout + 132, 1912);             // Achievements (+270 design units / +84 px; +540 step)
    if (optX == 2687)
    {
        Store32(layout + 260, 2452);                           // Help & Options (-235 design units / -73 px; +540 step)
        storeF(layout + 260 + 8, 0.6f);                        // close the presentationDelay gap left by Store
    }
    if (exitX == 3235)
    {
        Store32(layout + 324, 2992);                           // Exit (-243 design units / -75 px; +540 step)
        storeF(layout + 324 + 8, 0.7f);
    }
}

PPC_FUNC_IMPL(__imp__sub_82234758);
PPC_FUNC(sub_82234758)
{
    if (uint32_t(ctx.lr) == 0x821F6654u)
    {
        if (ctx.r4.u32 > 468u) InvalidateMainMenuStoreRegion(ctx.r4.u32 - 468u);
        return;
    }
    __imp__sub_82234758(ctx, base);
}

// ---- Menu transition background smear fix ---------------------------------------------------
// FadeTransition::Start (0x82222450, vtable 0x820DB63C) immediately calls
// MenuBackground::SetState(newScene->UsesBackground()) (0x821FA9E8). When leaving a menu scene
// for LoadingScene (UsesBackground() == 0), that clears the looping 'idle' state (frames 88..387,
// 5.0 s at 60 fps) of main_menu_background.pam before oldScene has finished sliding out (State 1)
// and fading to black (State 2). If 'idle' reaches frame 387 during those ~55 frames, AnimState
// switches to frame 0 ('stop', 0 active sprites) and MenuBackground stops drawing; because menu
// frames never clear EDRAM color, the sliding UI leaves stacked ghost trails over the frozen
// background. Deferring SetState(0) until FadeTransition enters State 3 (screen fully faded out)
// keeps 'idle' looping until MenuBackground is no longer drawn.
static thread_local bool g_inFadeTransitionStart = false;
static uint32_t g_deferredMenuBgStop = 0;

PPC_FUNC_IMPL(__imp__sub_821FA9E8);   // MenuBackground::SetState(bg, state)
PPC_FUNC_IMPL(__imp__sub_82222450);   // FadeTransition / SharedBgTransition::Start
PPC_FUNC_IMPL(__imp__sub_82222088);   // FadeTransition::Update

PPC_FUNC(sub_82222450)
{
    const uint32_t trans = ctx.r3.u32;
    const bool isFade = (trans >= 0x10000u && Load32(trans) == 0x820DB63Cu);
    const bool prev = g_inFadeTransitionStart;
    g_inFadeTransitionStart = isFade;
    __imp__sub_82222450(ctx, base);
    g_inFadeTransitionStart = prev;
}

PPC_FUNC(sub_821FA9E8)
{
    const uint32_t bg = ctx.r3.u32;
    const uint32_t newState = ctx.r4.u32;
    if (g_inFadeTransitionStart && newState == 0u && bg >= 0x10000u && Load32(bg + 288) != 0u)
    {
        g_deferredMenuBgStop = bg;
        return;
    }
    if (newState != 0u && bg == g_deferredMenuBgStop)
        g_deferredMenuBgStop = 0;
    __imp__sub_821FA9E8(ctx, base);
}

PPC_FUNC(sub_82222088)
{
    const uint32_t trans = ctx.r3.u32;
    const uint32_t prevState = (trans >= 0x10000u) ? Load32(trans + 4) : 0u;
    __imp__sub_82222088(ctx, base);
    if (g_deferredMenuBgStop != 0u && trans >= 0x10000u)
    {
        const uint32_t newState = Load32(trans + 4);
        if (prevState <= 2u && newState >= 3u)
        {
            const uint32_t bg = g_deferredMenuBgStop;
            g_deferredMenuBgStop = 0;
            PPCContext c = ctx;
            c.r1.u32 = ctx.r1.u32 - 0x100u;
            c.r3.u64 = bg;
            c.r4.u64 = 0;
            __imp__sub_821FA9E8(c, base);
        }
    }
}
