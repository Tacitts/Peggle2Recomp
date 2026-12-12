// Native mouse aiming: the launcher follows the mouse pointer, left click fires.
//
// How the title aims (found in the recompiled code, Peggle 2 XBLA):
//   - The shooter object keeps the aim as a unit direction vector at +536/+540 (x right, y down;
//     angle = atan2(y, x), pi/2 is straight down). SetAimDirection (0x821A7398, r3 = shooter,
//     r4 = vec2*) stores it, clamping y >= -0.2285 when the shooter's limit flag is set.
//   - The local player's aim controller (0x8223BD10, r3 = controller, controller+204 = shooter)
//     runs every update while aiming. Before turning the aim by the stick it asks its input source
//     for an absolute aim direction: virtual call at 0x8223BE98 (r4 = vec2 out, returns bool).
//     If the answer is true, the vector goes straight to SetAimDirection. The controller's input
//     source answers with the shared "return 0" function 0x823C2A78, so the stick path is taken.
//   - We override 0x823C2A78: called from that one site (LR 0x8223BE9C) while the mouse owns
//     the aim, it returns the direction towards the pointer and true. Every other caller gets 0.
//     The title then applies it through its own code (clamp, cannon sound, Super Guide, replays).
//
// Pointer -> board: board units to the 1280x720 frame are x*7.0695 + 343.08, y*7.0695 - 0.19
// while aiming (fitted to the Super Guide's dots to within a pixel; the playfield surface is
// 7.2 px per unit, composited at 0.982). The shooter's pivot is at shooter+0x14/+0x18.
//
// Trajectory: the ball leaves the muzzle 10.413 units from the pivot along the aim, then follows
// a parabola with gravity/speed^2 = 0.018331 per unit (fitted to the title's own predicted path,
// exact to 4 digits at two angles). With mouse_aim_trajectory (default) the angle is chosen so
// the ball's path passes through the pointer; otherwise the barrel points at it.
#include "runtime.h"
#include "settings.h"
#include "mouse_aim.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <cstring>

namespace
{
    constexpr float kScreenX0 = 343.08f, kScreenY0 = -0.19f, kScreenScale = 7.0695f;
    constexpr double kBarrel = 10.413;       // muzzle distance from the pivot (board units)
    constexpr double kCurve = 0.018331;      // gravity / launch speed^2 (per board unit)
    constexpr double kMinDirY = -0.2285;     // SetAimDirection's clamp (constant at 0x820CFC10)
    constexpr uint32_t kAbsoluteAimReturn = 0x8223BE9C;   // return address of the query in 0x8223BD10

    std::atomic<float> g_x{ 640.0f }, g_y{ 360.0f };      // pointer in the 1280x720 frame
    std::atomic<ULONGLONG> g_mouseTime{ 0 }, g_padTime{ 0 };
    std::atomic<bool> g_button{ false };
    std::atomic<bool> g_rightButton{ false }, g_rightTapped{ false };
    std::atomic<int> g_wheelDelta{ 0 };                   // accumulated WM_MOUSEWHEEL delta (120 = 1 notch)
    std::atomic<bool> g_wheelMode{ false };               // true while scroll-wheel fine-aim owns the angle
    std::atomic<float> g_wheelAnchorX{ 0.0f }, g_wheelAnchorY{ 0.0f };
    double g_wheelAngle = 0.0;                            // game thread only: current fine-aimed angle (rad)
    constexpr double kWheelStepRad = 0.0015;              // ~0.086 deg per notch (fine-aim)
    std::atomic<uint64_t> g_moves{ 0 }, g_leftPresses{ 0 }, g_leftReleases{ 0 };
    std::atomic<bool> g_clickAsA{ false }, g_clickTap{ false }, g_sawA{ false };
    std::atomic<ULONGLONG> g_aimQueryTime{ 0 };
    std::atomic<uint32_t> g_mainWidget{ 0 };
    std::atomic<ULONGLONG> g_launcherTime{ 0 };
    std::atomic<ULONGLONG> g_settingsMenuTime{ 0 };
    std::atomic<ULONGLONG> g_howToPlayTime{ 0 };
    std::atomic<bool> g_menuTargets{ false };   // the last pointer move found buttons (a menu is up)

    float LoadF(uint32_t a) { uint32_t u = Load32(a); float f; memcpy(&f, &u, 4); return f; }
    void StoreF(uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); Store32(a, u); }

    // Height mismatch of the path launched at angle t against the target (x, y) relative to the
    // pivot: path(u) = (kBarrel + u) * dir + (kCurve / 2) * u^2 * down, u >= 0 along the launch.
    // Returns false when the target's x can't be reached at that angle (u < 0).
    bool PathMiss(double t, double x, double y, double& miss)
    {
        double c = std::cos(t), s = std::sin(t);
        if (std::fabs(c) < 1e-6) return false;
        double u = x / c - kBarrel;
        if (u < 0) return false;
        miss = (kBarrel + u) * s + 0.5 * kCurve * u * u - y;
        return true;
    }

    // Launch angle for a target relative to the pivot (board units).
    double SolveAngle(double x, double y, bool trajectory)
    {
        const double lo = std::asin(kMinDirY), hi = std::numbers::pi - lo;   // allowed range, down = pi/2
        double direct = std::atan2(y, x);
        if (direct < -(std::numbers::pi / 2)) direct += 2 * std::numbers::pi;                 // keep angles continuous over the top-left
        if (!trajectory || std::hypot(x, y) < kBarrel + 0.5) return std::clamp(direct, lo, hi);

        // Scan for every angle whose path crosses the target, refine by bisection, and take the
        // one nearest the direct line (the flat arc rather than a lob).
        constexpr int kSteps = 720;
        double best = 0, bestDist = 1e9;
        double pt = lo, pm = 0;
        bool pv = PathMiss(pt, x, y, pm);
        for (int i = 1; i <= kSteps; i++)
        {
            double t = lo + (hi - lo) * i / kSteps, m = 0;
            bool v = PathMiss(t, x, y, m);
            if (v && pv && (m == 0 || (m > 0) != (pm > 0)))
            {
                double a = pt, b = t, ma = pm;
                for (int k = 0; k < 40; k++)
                {
                    double mid = 0.5 * (a + b), mm = 0;
                    if (!PathMiss(mid, x, y, mm)) break;
                    if ((mm > 0) == (ma > 0)) { a = mid; ma = mm; } else b = mid;
                }
                double r = 0.5 * (a + b);
                if (std::fabs(r - direct) < bestDist) { bestDist = std::fabs(r - direct); best = r; }
            }
            pt = t; pm = m; pv = v;
        }
        if (bestDist < 1e9) return best;
        return std::clamp(direct, lo, hi);   // out of reach: point at it
    }
}

void MouseAimPointer(float gx, float gy)
{
    if (gx == g_x.load() && gy == g_y.load()) return;   // spurious WM_MOUSEMOVE
    g_x = gx;
    g_y = gy;
    if (g_wheelMode.load(std::memory_order_relaxed))
    {
        float dx = gx - g_wheelAnchorX.load(std::memory_order_relaxed);
        float dy = gy - g_wheelAnchorY.load(std::memory_order_relaxed);
        if (dx * dx + dy * dy < 9.0f) return;   // ignore < 3 px bump while fine-aiming
        g_wheelMode.store(false, std::memory_order_relaxed);
    }
    g_mouseTime = GetTickCount64();
    g_moves++;
}

void MouseAimWheel(int delta)
{
    if (!delta || !GetSettings().mouseAim) return;
    g_wheelDelta.fetch_add(delta, std::memory_order_relaxed);
    g_mouseTime = GetTickCount64();
}

void MouseAimButton(int button, bool down)
{
    if (button == 1)   // right: B (back)
    {
        g_rightButton = down;
        if (down) g_rightTapped = true;
        return;
    }
    g_button = down;
    if (down) { g_leftPresses++; g_mouseTime = GetTickCount64(); }
    else g_leftReleases++;
}

void MouseAimPadUsed()
{
    g_wheelMode.store(false, std::memory_order_relaxed);
    g_wheelDelta.store(0, std::memory_order_relaxed);
    g_padTime = GetTickCount64();
}

void MouseAimSawA() { g_sawA = true; }

bool MouseAimOwnsAim()
{
    return GetSettings().mouseAim && g_mouseTime.load() != 0 && g_mouseTime.load() >= g_padTime.load();
}

// The aim controller asked for an absolute aim while the launcher had an active aim preview
// (a shot is being aimed, not during Bjorn/Master dialogue or ball flight).
static bool Aiming() { return GetTickCount64() - g_aimQueryTime.load() < 60; }

// A left click becomes A (decided by MouseMenuUpdate) while aiming, on "press A" prompts and
// whenever the pointer isn't on a button. g_clickTap makes even a click shorter than a poll count.
bool MouseAimFireDown()
{
    if (!GetSettings().mouseAim) return false;
    return g_clickAsA.load() || g_clickTap.exchange(false);
}

// Holding right click during gameplay (no menu up) holds X to speed up pegs and the bucket,
// matching Peggle Deluxe.
bool MouseAimSpeedUpDown()
{
    if (!GetSettings().mouseAim) return false;
    return g_rightButton.load() && MouseGameplayActive() && !g_menuTargets.load();
}

bool MouseAimBackDown()
{
    if (!GetSettings().mouseAim) return false;
    // Never send B on right-click during live gameplay or in-level results/Try Again overlays
    // (where right-click is speed-up during play and overlays should require clicking a button).
    if (MouseGameplayActive())
    {
        g_rightTapped.store(false);
        return false;
    }
    return g_rightButton.load() || g_rightTapped.exchange(false);
}

// ---- Menus ----------------------------------------------------------------------------------
// The title's root widget, MainWidget (constructor 0x8226B8E0, destructor 0x8226BB68; its
// Sexy::Widget base is at +4), still has the PC framework's mouse handlers. They turn mouse
// events into the pointer ("spatial") messages its menus react to (hover highlights, press and
// release activate the hovered button), the input the Xbox One version took from Kinect:
//   MouseMove(x, y) 0x8226C4A8, MouseDown(x, y, clicks) 0x8226C348, MouseUp(x, y, clicks)
//   0x8226C3F8, all in 1280x720 pixels and active while the app's byte +1402 is set (it is).
// Nothing on the console calls them; MouseMenuUpdate does, on the game thread, once per update.
//
// Hover is tracked by the spatial tree (0x8225C9D0, r3 = tree; tree+24 = hovered node; node:
// +0 parent, +4 first child, +8 next sibling, +12 handler, handler+4 = its hit region). Pointer
// presses go to the hovered handler, so a click is sent as a press when a button is hovered, and
// as A otherwise. The very first presses of a session are A too: a pointer press on the title
// screen's Play has no controller behind it and the title refuses ("Please sign-in to proceed").
PPC_EXTERN_FUNC(sub_8226C4A8);
PPC_EXTERN_FUNC(sub_8226C348);
PPC_EXTERN_FUNC(sub_8226C3F8);
PPC_FUNC_IMPL(__imp__sub_8223FB80);   // UISliderState::SetValue(state, val)
PPC_FUNC_IMPL(__imp__sub_821E7C08);   // HowToPlayWidget::SelectTopic(widget, index)

static bool SettingsMenuOpen() { return GetTickCount64() - g_settingsMenuTime.load(std::memory_order_relaxed) < 150; }
static bool HowToPlayOpen() { return GetTickCount64() - g_howToPlayTime.load(std::memory_order_relaxed) < 150; }

// SettingsMenu::HandleEvent (0x8225EEF8): PopAnim-drawn controls aren't registered in the spatial
// hover tree, so handle all 5 controls directly in 1280x720 coordinates: Colorblind Mode (+36),
// Sound/Music/Screen Size sliders (+24/+28/+32 via sub_8223FB80), and Accept Changes (+40).
static thread_local int t_settingsDragSlider = -1;
static thread_local bool t_settingsColorblindDown = false;
static thread_local bool t_settingsAcceptDown = false;
PPC_FUNC_IMPL(__imp__sub_8225EEF8);
PPC_FUNC(sub_8225EEF8)
{
    uint32_t settings = ctx.r3.u32;
    uint32_t ev = ctx.r4.u32;
    if (settings) g_settingsMenuTime.store(GetTickCount64(), std::memory_order_relaxed);
    if (GetSettings().mouseAim && settings && ev && Load32(ev + 4) == 20)
    {
        float mx = LoadF(ev + 16), my = LoadF(ev + 20);
        uint32_t evVt = Load32(ev);
        PPCContext c = ctx;
        c.r1.u64 = ctx.r1.u64 - 0x400;
        c.r3.u64 = ev;
        CallGuest(c, Load32(evVt + 4));   // 1=Move, 3=Down, 4=Up
        int32_t sub = c.r3.s32;

        constexpr float kTrackMinX = 530.0f;
        constexpr float kTrackMaxX = 934.0f;
        constexpr float kSliderY[3] = { 353.0f, 430.0f, 505.0f };

        auto setFocusIndex = [&](uint32_t idx) {
            uint32_t arr = Load32(settings + 44);
            uint32_t arrEnd = Load32(settings + 48);
            if (!arr || arrEnd <= arr || idx >= (arrEnd - arr) / 4) return;
            if (Load32(settings + 60) == idx) return;
            auto setCtrlFocus = [&](uint32_t ctrl, uint32_t focused) {
                if (!ctrl) return;
                PPCContext fc = ctx;
                fc.r1.u64 = ctx.r1.u64 - 0x400;
                fc.r3.u64 = ctrl;
                CallGuest(fc, Load32(Load32(ctrl) + 4));   // GetState()
                uint32_t st = fc.r3.u32;
                if (!st) return;
                fc = ctx;
                fc.r1.u64 = ctx.r1.u64 - 0x400;
                fc.r3.u64 = st;
                fc.r4.u64 = focused;
                CallGuest(fc, Load32(Load32(st) + 12));    // SetFocused(focused)
            };
            setCtrlFocus(Load32(settings + 64), 0);
            uint32_t nextCtrl = Load32(arr + idx * 4);
            Store32(settings + 60, idx);
            Store32(settings + 64, nextCtrl);
            setCtrlFocus(nextCtrl, 1);
        };

        auto applySliderAt = [&](int idx, bool checkY) -> bool {
            if (checkY && (mx < kTrackMinX - 24.0f || mx > kTrackMaxX + 24.0f || std::fabs(my - kSliderY[idx]) > 28.0f))
                return false;
            uint32_t ctrl = Load32(settings + 24 + idx * 4);
            uint32_t st = ctrl ? Load32(ctrl + 4) : 0;
            if (!st) return false;
            int32_t lo = int32_t(Load32(st + 88));
            int32_t hi = int32_t(Load32(st + 92));
            if (hi <= lo) return false;
            float t = std::clamp((mx - kTrackMinX) / (kTrackMaxX - kTrackMinX), 0.0f, 1.0f);
            int32_t val = lo + int32_t(std::lround(t * float(hi - lo)));
            if (val != int32_t(Load32(st + 96)))
            {
                PPCContext sc = ctx;
                sc.r1.u64 = ctx.r1.u64 - 0x400;
                sc.r3.u64 = st;
                sc.r4.s64 = val;
                __imp__sub_8223FB80(sc, base);
            }
            return true;
        };

        auto triggerButtonControl = [&](uint32_t ctrlOffset) {
            uint32_t ctrl = Load32(settings + ctrlOffset);
            uint32_t st = ctrl ? Load32(ctrl + 4) : 0;
            if (!st) return;
            uint32_t stVt = Load32(st);
            PPCContext bc = ctx;
            bc.r1.u64 = ctx.r1.u64 - 0x400;
            bc.r3.u64 = st;
            CallGuest(bc, Load32(stVt + 16));   // UIButtonState::Press()
            bc = ctx;
            bc.r1.u64 = ctx.r1.u64 - 0x400;
            bc.r3.u64 = st;
            CallGuest(bc, Load32(stVt + 20));   // UIButtonState::Release()
        };

        bool inColorblind = mx >= 490.0f && mx <= 795.0f && my >= 260.0f && my <= 315.0f;
        bool inAccept = mx >= 530.0f && mx <= 765.0f && my >= 555.0f && my <= 618.0f;

        if (sub == 3)   // MouseDown
        {
            t_settingsDragSlider = -1;
            t_settingsColorblindDown = inColorblind;
            t_settingsAcceptDown = inAccept;
            if (inColorblind)
                setFocusIndex(0);
            else if (inAccept)
                setFocusIndex(4);
            else
            {
                for (int i = 0; i < 3; ++i)
                {
                    if (applySliderAt(i, true))
                    {
                        t_settingsDragSlider = i;
                        setFocusIndex(uint32_t(i + 1));
                        break;
                    }
                }
            }
            if (t_settingsDragSlider >= 0 || inColorblind || inAccept) return;
        }
        else if (sub == 1)   // MouseMove
        {
            if (t_settingsDragSlider >= 0)
            {
                applySliderAt(t_settingsDragSlider, false);
                return;
            }
            if (inColorblind) setFocusIndex(0);
            else if (inAccept) setFocusIndex(4);
            else
            {
                for (int i = 0; i < 3; ++i)
                {
                    if (mx >= kTrackMinX - 24.0f && mx <= kTrackMaxX + 24.0f && std::fabs(my - kSliderY[i]) <= 28.0f)
                    {
                        setFocusIndex(uint32_t(i + 1));
                        break;
                    }
                }
            }
        }
        else if (sub == 4)   // MouseUp
        {
            bool handled = t_settingsDragSlider >= 0 || t_settingsColorblindDown || t_settingsAcceptDown;
            if (t_settingsDragSlider >= 0)
                applySliderAt(t_settingsDragSlider, false);
            else if (t_settingsColorblindDown && inColorblind)
                triggerButtonControl(36);
            else if (t_settingsAcceptDown && inAccept)
                triggerButtonControl(40);
            t_settingsDragSlider = -1;
            t_settingsColorblindDown = false;
            t_settingsAcceptDown = false;
            if (handled) return;
        }
    }
    __imp__sub_8225EEF8(ctx, base);
}

// HowToPlay::HandleEvent (0x8225F798): left sidebar has 12 topics (y=125..510, 30px per row,
// last item wraps to 2 lines) and bottom-left has the (B) Back button (x=45..265, y=650..708).
// Also supports mouse-wheel stepping through topics.
static thread_local bool t_howToPlayBackDown = false;
PPC_FUNC_IMPL(__imp__sub_8225F798);
PPC_FUNC(sub_8225F798)
{
    uint32_t self = ctx.r3.u32;
    uint32_t ev = ctx.r4.u32;
    if (self) g_howToPlayTime.store(GetTickCount64(), std::memory_order_relaxed);
    if (GetSettings().mouseAim && self && ev)
    {
        uint32_t widget = Load32(self + 20);
        uint32_t count = widget ? Load32(widget + 1228) : 0;
        auto selectTopic = [&](uint32_t idx) {
            if (!widget || count == 0 || idx >= count) return;
            if (Load32(widget + 1224) == idx) return;
            PPCContext sc = ctx;
            sc.r1.u64 = ctx.r1.u64 - 0x400;
            sc.r3.u64 = widget;
            sc.r4.u64 = idx;
            __imp__sub_821E7C08(sc, base);
        };

        int wheel = g_wheelDelta.exchange(0, std::memory_order_relaxed);
        if (wheel != 0 && widget && count > 0)
        {
            int32_t cur = int32_t(Load32(widget + 1224));
            int32_t step = (wheel > 0) ? -1 : 1;
            int32_t next = std::clamp(cur + step, 0, int32_t(count) - 1);
            selectTopic(uint32_t(next));
        }

        if (Load32(ev + 4) == 20)
        {
            float mx = LoadF(ev + 16), my = LoadF(ev + 20);
            uint32_t evVt = Load32(ev);
            PPCContext c = ctx;
            c.r1.u64 = ctx.r1.u64 - 0x400;
            c.r3.u64 = ev;
            CallGuest(c, Load32(evVt + 4));   // 1=Move, 3=Down, 4=Up
            int32_t sub = c.r3.s32;

            bool inBack = mx >= 45.0f && mx <= 265.0f && my >= 650.0f && my <= 708.0f;
            int topicHit = -1;
            if (mx >= 70.0f && mx <= 335.0f && my >= 125.0f && my <= 510.0f && count > 0)
            {
                int idx = int((my - 125.0f) / 30.0f);
                if (idx >= int(count)) idx = int(count) - 1;
                if (idx >= 0) topicHit = idx;
            }

            if (sub == 3)   // MouseDown
            {
                t_howToPlayBackDown = inBack;
                if (topicHit >= 0)
                {
                    selectTopic(uint32_t(topicHit));
                    return;
                }
                if (inBack) return;
            }
            else if (sub == 4)   // MouseUp
            {
                bool handled = t_howToPlayBackDown;
                if (t_howToPlayBackDown && inBack)
                    Store8(self + 16, 1);
                t_howToPlayBackDown = false;
                if (handled) return;
            }
        }
    }
    __imp__sub_8225F798(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8226B8E0);
PPC_FUNC(sub_8226B8E0)
{
    uint32_t self = ctx.r3.u32;
    __imp__sub_8226B8E0(ctx, base);
    g_mainWidget = self + 4;
    Log("[mouse] main widget at 0x%08X", self + 4);
}

PPC_FUNC_IMPL(__imp__sub_8226BB68);
PPC_FUNC(sub_8226BB68)
{
    if (ctx.r3.u32 + 4 == g_mainWidget.load()) g_mainWidget = 0;
    __imp__sub_8226BB68(ctx, base);
}

// Each UI layer has its own tree; the ones that handled the last pointer move are the live ones.
namespace { uint32_t g_trees[8]; int g_treeCount = 0; }   // game thread only
PPC_FUNC_IMPL(__imp__sub_8225C9D0);
PPC_FUNC(sub_8225C9D0)
{
    uint32_t tree = ctx.r3.u32;
    if (std::find(g_trees, g_trees + g_treeCount, tree) == g_trees + g_treeCount && g_treeCount < 8) g_trees[g_treeCount++] = tree;
    __imp__sub_8225C9D0(ctx, base);
}

// Reads for walking the game's UI structures from our own code: a tree or node can be freed
// between two updates (a screen closing), so every read checks that the page is committed and a
// stale pointer reads as 0 instead of faulting.
static bool GuestReadable(uint32_t a)
{
    uintptr_t h = uintptr_t(g_base) + a;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery((void*)h, &m, sizeof(m)) || m.State != MEM_COMMIT || m.Protect == 0 || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return h + 4 <= uintptr_t(m.BaseAddress) + m.RegionSize;
}
// A sibling can be visited once per button. Remember checked values only for
// one read-only traversal, never across guest calls (which can free UI nodes).
struct TargetReads
{
    struct Entry { uint32_t address, value; };
    Entry entries[2048]{};
    static inline thread_local TargetReads* active = nullptr;
    TargetReads* previous = active;
    TargetReads() { active = this; }
    ~TargetReads() { active = previous; }
};

static uint32_t SLoad32(uint32_t a)
{
    if ((a & 3) || a < 0x10000) return 0;
    if (!TargetReads::active) return GuestReadable(a) ? Load32(a) : 0;
    auto& entry = TargetReads::active->entries[((a >> 2) ^ (a >> 13)) & 2047];
    if (entry.address != a) entry = { a, GuestReadable(a) ? Load32(a) : 0 };
    return entry.value;
}
static float SLoadF(uint32_t a) { uint32_t u = SLoad32(a); float f; memcpy(&f, &u, 4); return f; }
constexpr uint32_t kSpatialTreeVtable = 0x820DE540;

// Hit regions: RectSpatial (vtable 0x820D7B70; x, y, w, h at +4..+16, bounds x0, x1, y0, y1 at
// +20..+32), tested by RectSpatial::Contains (0x8225C560, f1 = x, f2 = y).
//
// A button's region is the RectSpatial embedded at +112 of its UIComponent (constructor
// 0x82236960), placed at the component's anchor plus the art's integer offset (+24..+36: x, y,
// w, h, e.g. -215, -44, 428, 127) in the art's own units. The art is 1080p-sized and drawn at
// 2/3 around the anchor, but the region keeps the full size: on screen the regions are 1.5x too
// big and off-centre (the pause menu's buttons are 78 px apart, their regions 115 px tall, offset
// down-right). For those (see OverlapsSibling) Contains is answered with the drawn rectangle:
// anchor + 2/3 * offset.
// Checked against the drawn buttons: pause menu and Help & Options to within a few pixels.
namespace
{
    constexpr uint32_t kRectSpatialVtable = 0x820D7B70;
    constexpr float kArtScale = 2.0f / 3.0f;
    struct Bounds { float x0, x1, y0, y1; };

    // The drawn rectangle of a component's region; false for regions that aren't a component's.
    bool DrawnBounds(uint32_t r, Bounds& out)
    {
        uint32_t comp = r - 112;
        uint32_t vt = SLoad32(comp);
        if (vt < 0x82000000 || vt >= 0x82DF0000) return false;
        int32_t ox = int32_t(SLoad32(comp + 24)), oy = int32_t(SLoad32(comp + 28));
        int32_t w = int32_t(SLoad32(comp + 32)), h = int32_t(SLoad32(comp + 36));
        float rx = SLoadF(r + 4), ry = SLoadF(r + 8), rw = SLoadF(r + 12), rh = SLoadF(r + 16);
        if (w <= 0 || h <= 0 || float(w) != rw || float(h) != rh) return false;   // not laid out from art
        float ax = rx - float(ox), ay = ry - float(oy);   // the component's anchor
        out = { ax + kArtScale * float(ox), ax + kArtScale * float(ox + w), ay + kArtScale * float(oy), ay + kArtScale * float(oy + h) };
        return true;
    }
}

// The hover tree's node for a region (see TargetHovered): +0 parent, +4 first child, +8 next
// sibling, +12 handler whose +4 is the region.
static uint32_t RegionOfNode(uint32_t node)
{
    uint32_t handler = node ? SLoad32(node + 12) : 0;
    return handler ? SLoad32(handler + 4) : 0;
}

// Only regions that overlap a sibling's are the oversized art-sized ones (pause menu, Help &
// Options, the main menu's icons). Others were drawn up by hand for the pointer (the results
// screen's Quit/Retry: 140 x 62 around the button) and are used as they are.
static bool OverlapsSibling(uint32_t node, uint32_t r)
{
    uint32_t parent = node ? SLoad32(node) : 0;
    if (!parent) return false;
    float x0 = SLoadF(r + 20), x1 = SLoadF(r + 24), y0 = SLoadF(r + 28), y1 = SLoadF(r + 32);
    int guard = 0;
    for (uint32_t sib = SLoad32(parent + 4); sib && guard < 256; sib = SLoad32(sib + 8), guard++)
    {
        uint32_t s = RegionOfNode(sib);
        if (sib == node || !s || s == r || SLoad32(s) != kRectSpatialVtable) continue;
        float sx0 = SLoadF(s + 20), sx1 = SLoadF(s + 24), sy0 = SLoadF(s + 28), sy1 = SLoadF(s + 32);
        if (sx1 > sx0 && sy1 > sy0 && sx0 < x1 && x0 < sx1 && sy0 < y1 && y0 < sy1) return true;
    }
    return false;
}

// A target's region as hit-tested: corrected when it overlaps a sibling's, else as authored.
static bool EffectiveBounds(uint32_t node, Bounds& b)
{
    uint32_t r = RegionOfNode(node);
    if (!r || SLoad32(r) != kRectSpatialVtable) return false;
    if (OverlapsSibling(node, r) && DrawnBounds(r, b)) return true;
    b = { SLoadF(r + 20), SLoadF(r + 24), SLoadF(r + 28), SLoadF(r + 32) };
    return true;
}

PPC_FUNC_IMPL(__imp__sub_8225C560);
PPC_FUNC(sub_8225C560)
{
    uint32_t r = ctx.r3.u32;
    float x = float(ctx.f1.f64), y = float(ctx.f2.f64);
    // The tree's two tests: a child of the hovered node (r27) or the hovered node itself (r26).
    uint32_t node = ctx.lr == 0x8225CA28 ? ctx.r27.u32 : ctx.lr == 0x8225CA68 ? ctx.r26.u32 : 0;
    Bounds b;
    if (GetSettings().mouseAim && SLoad32(r) == kRectSpatialVtable && RegionOfNode(node) == r && OverlapsSibling(node, r) &&
        DrawnBounds(r, b))
    {
        ctx.r3.u64 = (x >= b.x0 && x <= b.x1 && y >= b.y0 && y <= b.y1) ? 1 : 0;
        return;
    }
    __imp__sub_8225C560(ctx, base);
}

// Pointer targets: buttons, sliders and other clickable regions (Kinect-era adapters). Regions
// covering much of the screen aren't buttons but "press anywhere" areas (one of 800 x 600 is live
// during play): clicks there are A, and they don't count as a menu being up.
static bool IsTarget(uint32_t node)
{
    uint32_t handler = node ? SLoad32(node + 12) : 0;
    uint32_t vt = handler ? SLoad32(handler) : 0;
    if (vt != 0x820DACE4 /* SpatialButtonDeviceAdapter */ && vt != 0x820DE714 /* SpatialSliderDeviceAdapter */ &&
        vt != 0x820DC8A8 /* SpatialRegionAdapter */)
        return false;
    uint32_t r = SLoad32(handler + 4);
    return r && SLoadF(r + 12) * SLoadF(r + 16) < 0.4f * 1280.0f * 720.0f;
}

// Is a target under the pointer, per the live spatial trees?
static bool TargetHovered()
{
    for (int i = 0; i < g_treeCount; i++)
        if (SLoad32(g_trees[i]) == kSpatialTreeVtable && IsTarget(SLoad32(g_trees[i] + 24))) return true;
    return false;
}

static bool EffectiveBounds(uint32_t node, Bounds& b);   // below

// The pointer targets of the live trees with non-empty regions: cb(node, bounds as hit-tested).
template <class F> static void ForEachTarget(F&& cb)
{
    TargetReads reads;
    for (int i = 0; i < g_treeCount; i++)
    {
        if (SLoad32(g_trees[i]) != kSpatialTreeVtable) continue;   // freed since the last move
        uint32_t node = SLoad32(g_trees[i] + 24);
        for (int up = 0; node && SLoad32(node) && up < 64; up++) node = SLoad32(node);   // to the root
        uint32_t stack[64];
        int sp = 0, visited = 0;
        if (node) stack[sp++] = node;
        while (sp && visited++ < 1024)
        {
            uint32_t n = stack[--sp];
            Bounds b;
            if (IsTarget(n) && EffectiveBounds(n, b) && b.x1 > b.x0 && b.y1 > b.y0) cb(n, b);
            for (uint32_t c = SLoad32(n + 4); c && sp < 64; c = SLoad32(c + 8)) stack[sp++] = c;
        }
    }
}

static bool TitlePlayHovered()
{
    for (int i = 0; i < g_treeCount; i++)
    {
        if (SLoad32(g_trees[i]) != kSpatialTreeVtable) continue;
        uint32_t node = SLoad32(g_trees[i] + 24);
        if (!IsTarget(node)) continue;
        uint32_t r = RegionOfNode(node);
        if (SLoadF(r + 4) == 484 && SLoadF(r + 8) == 588 && SLoadF(r + 12) == 314 && SLoadF(r + 16) == 91) return true;
    }
    return false;
}

// Does any live tree hold a target (a menu the pointer can click)?
static bool AnyTargets()
{
    bool any = false;
    ForEachTarget([&](uint32_t, const Bounds&) { any = true; });
    return any;
}

// The pointer snaps to the nearest target within kSnap px (1280x720 units) when it isn't inside
// one: the regions were drawn up for the Xbox One's Kinect cursor and don't always cover the art
// (the results screen's Next: region from 41% into the button to past its right end).
constexpr float kSnap = 96.0f;
// In-level overlays (Try Again / Results): the authored 140x62 regions already cover the button's
// full height (~42 px) and only fall ~30 px short on the left/right edges of the ~190 px pill art.
constexpr float kOverlaySnapX = 32.0f;
constexpr float kOverlaySnapY = 0.0f;
// Answer presence, containment and snap distance from the same tree walk.
// A point inside any button always wins over a nearby button.
struct PointerProbe { bool any, snap; float x, y; };
static PointerProbe ProbeTargets(float x, float y)
{
    bool overlay = MouseGameplayActive();
    float maxDx = overlay ? kOverlaySnapX : kSnap;
    float maxDy = overlay ? kOverlaySnapY : kSnap;
    float best = kSnap * kSnap;
    bool inside = false;
    PointerProbe result{ false, false, x, y };
    ForEachTarget([&](uint32_t, const Bounds& b) {
        result.any = true;
        if (inside) return;
        if (x >= b.x0 && x <= b.x1 && y >= b.y0 && y <= b.y1)
        {
            inside = true;
            result = { true, false, x, y };
            return;
        }
        float dx = x < b.x0 ? b.x0 - x : x > b.x1 ? x - b.x1 : 0, dy = y < b.y0 ? b.y0 - y : y > b.y1 ? y - b.y1 : 0;
        if (dx > maxDx || dy > maxDy) return;
        float d = dx * dx + dy * dy;
        if (d <= best)
        {
            best = d;
            result = { true, true, (b.x0 + b.x1) * 0.5f, (b.y0 + b.y1) * 0.5f };
        }
    });
    return result;
}

static void CallWidget(PPCContext& ctx, uint8_t* base, PPCFunc* fn, uint32_t widget, int x, int y, int clicks)
{
    PPCContext c = ctx;
    c.r1.u64 = ctx.r1.u64 - 0x400;   // below the caller's frame
    c.r3.u64 = widget;
    c.r4.s64 = x;
    c.r5.s64 = y;
    c.r6.s64 = clicks;
    fn(c, base);
}

void MouseMenuUpdate(PPCContext& ctx, uint8_t* base)
{
    if (!GetSettings().mouseAim) return;
    uint32_t widget = g_mainWidget.load();
    float px = g_x.load(), py = g_y.load();

    static uint64_t sentMove = 0, sentPresses = 0, sentReleases = 0;
    static bool pointerClick = false;   // the click in progress went to the menu as a pointer press
    static int sentX = -1, sentY = -1;  // where the game last saw the pointer (snapped)
    static bool movedThisUpdate = false;
    static bool wasAiming = false;
    static ULONGLONG lastProbeTime = 0;
    uint64_t moves = g_moves.load(), presses = g_leftPresses.load(), releases = g_leftReleases.load();
    ULONGLONG now = GetTickCount64();
    bool aiming = Aiming();
    bool settingsOpen = !aiming && SettingsMenuOpen();
    bool howToPlayOpen = !aiming && HowToPlayOpen();
    bool customMenuOpen = settingsOpen || howToPlayOpen;
    movedThisUpdate = false;
    if (aiming) g_menuTargets = false;
    else if (!MouseGameplayActive() || g_menuTargets.load())
    {
        if (!howToPlayOpen) g_wheelDelta.store(0, std::memory_order_relaxed);
        g_wheelMode.store(false, std::memory_order_relaxed);
    }

    bool mouseMoved = moves != sentMove;
    bool needProbe = !aiming && widget && (mouseMoved || wasAiming || (now - lastProbeTime >= 100) ||
                                           (presses != sentPresses && now - lastProbeTime >= 16));
    if (mouseMoved) sentMove = moves;
    wasAiming = aiming;
    if (needProbe)
    {
        // Snap to the nearest button when the pointer is near one, except on custom PopAnim
        // menus (SettingsMenu / HowToPlay) where snapping would hit buttons behind them.
        const auto before = customMenuOpen ? PointerProbe{ true, false, px, py } : ProbeTargets(px, py);
        int nextX = int(std::lround(before.x));
        int nextY = int(std::lround(before.y));
        bool prevTargets = g_menuTargets.load();
        bool posChanged = nextX != sentX || nextY != sentY;
        sentX = nextX;
        sentY = nextY;
        g_treeCount = 0;   // collected again by this move
        CallWidget(ctx, base, sub_8226C4A8, widget, sentX, sentY, 0);
        // Re-snap once if new targets just appeared on this probe (e.g. Try Again / Results screen).
        const auto after = customMenuOpen ? before : ProbeTargets(px, py);
        bool nowTargets = after.any;
        if (after.snap)
        {
            int snapX = int(std::lround(after.x)), snapY = int(std::lround(after.y));
            if (snapX != sentX || snapY != sentY)
            {
                sentX = snapX;
                sentY = snapY;
                g_treeCount = 0;
                CallWidget(ctx, base, sub_8226C4A8, widget, sentX, sentY, 0);
                posChanged = true;
            }
        }
        g_menuTargets = nowTargets;
        lastProbeTime = now;
        if (mouseMoved || posChanged || (!prevTargets && nowTargets))
            movedThisUpdate = true;
    }
    if (presses != sentPresses)
    {
        if (movedThisUpdate) return;   // let the hover reach the button first; press next update
        sentPresses = presses;
        if (customMenuOpen && widget)
        {
            pointerClick = true;
            sentX = int(std::lround(px));
            sentY = int(std::lround(py));
            CallWidget(ctx, base, sub_8226C348, widget, sentX, sentY, 1);
            return;
        }
        // Aiming, the title screen (before any A) and screens without pointer targets: A.
        // A target under the (snapped) pointer: press it. Away from a menu's targets: nothing (A
        // would activate whatever the controller focus is on, usually the default item).
        bool menu = !aiming && widget && g_sawA.load();
        // The title screen's Play (region 484, 588, 314 x 91) takes A: a pointer press there has
        // no controller behind it and the title asks to sign in.
        bool titlePlay = menu && TitlePlayHovered();
        pointerClick = menu && !titlePlay && TargetHovered();
        bool swallow = menu && !titlePlay && !pointerClick && AnyTargets();
        Log("[mouse] click at %.0f,%.0f (as %d,%d): %s", px, py, sentX, sentY,
            pointerClick ? "pointer press" : swallow ? "ignored (no button there)" : "A");
        if (pointerClick) CallWidget(ctx, base, sub_8226C348, widget, sentX, sentY, 1);
        else if (!swallow) { g_clickAsA = true; g_clickTap = true; }
    }
    if (releases != sentReleases && presses == sentPresses)
    {
        sentReleases = releases;
        if (pointerClick && widget)
        {
            CallWidget(ctx, base, sub_8226C3F8, widget, sentX, sentY, 1);
            g_treeCount = 0;   // the activated button may have destroyed/unloaded the current screen
        }
        pointerClick = false;
        g_clickAsA = false;
    }
}

// Gameplay (for hide_cursor_in_gameplay): the launcher's per-update function (0x82155858) runs
// while a level is being played, aiming and ball flight alike, and stops while the game is
// paused or a level isn't up. A screen over a live board (the results) shows its buttons to the
// pointer as soon as it moves (g_menuTargets, from MouseMenuUpdate).
PPC_FUNC_IMPL(__imp__sub_82155858);
PPC_FUNC(sub_82155858)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_launcherTime.load() > 250) g_menuTargets = false;   // back in play
    g_launcherTime = now;
    __imp__sub_82155858(ctx, base);
}

bool MouseGameplayActive() { return GetTickCount64() - g_launcherTime.load() < 250; }

// The tutorial's "aim with the left stick" step (AimInputListener, message handler 0x8229C100):
// stick-aim input events set its byte +8 ("aiming") and clear it on release; while it is set,
// each update adds its time to +12, and at 20 the step is done. Aiming with the pointer sends no
// stick events, so while the pointer aims and moves the byte is set here; the listener's own
// timer then counts as it does for a held stick. Cleared again only if set here.
PPC_FUNC_IMPL(__imp__sub_8229C100);
PPC_FUNC(sub_8229C100)
{
    static uint32_t forced = 0;
    uint32_t self = ctx.r3.u32;
    bool moving = GetSettings().mouseAim && Aiming() && MouseAimOwnsAim() && GetTickCount64() - g_mouseTime.load() < 150;
    if (moving) { Store8(self + 8, 1); forced = self; }
    else if (forced == self) { Store8(self + 8, 0); forced = 0; }
    __imp__sub_8229C100(ctx, base);
}

bool MouseCursorHiddenForGameplay()
{
    if (!GetSettings().hideCursorInGameplay) return false;
    return GetTickCount64() - g_launcherTime.load() < 250 && !g_menuTargets.load();
}

// The shared "return 0" function: also the local input source's absolute-aim query.
PPC_FUNC_IMPL(__imp__sub_823C2A78);
PPC_FUNC(sub_823C2A78)
{
    if (ctx.lr == kAbsoluteAimReturn)
    {
        uint32_t shooter = Load32(ctx.r31.u32 + 204);   // r31 = the aim controller (0x8223BD24)
        // Keep moving the cannon with the mouse whenever aim dots are populated (including during
        // ball flight so you can pre-aim the next shot), unless a menu overlay is up over the board.
        // Only treat the player as actively "aiming" (suppressing menu probes and firing on click)
        // when the launcher is in the ready-to-fire state (shooter+528 == 3) with a ball loaded
        // (shooter+1528 != 0); otherwise UpdateAimDots (0x821A8068) leaves +1800..+1804 stale on
        // the Try Again screen and blocks menu hit-testing.
        bool hasAimDots = shooter && Load32(shooter + 1800) != Load32(shooter + 1804);
        bool readyToFire = hasAimDots && Load32(shooter + 528) == 3 && Load32(shooter + 1528) != 0;
        if (readyToFire) g_aimQueryTime = GetTickCount64();
        if (hasAimDots && (readyToFire || !g_menuTargets.load()) && MouseAimOwnsAim())
        {
            uint32_t out = ctx.r4.u32;
            if (out)
            {
                const double lo = std::asin(kMinDirY), hi = std::numbers::pi - lo;
                int wheel = g_wheelDelta.exchange(0, std::memory_order_relaxed);
                if (wheel != 0)
                {
                    if (!g_wheelMode.load(std::memory_order_relaxed))
                    {
                        double cur = std::atan2(double(LoadF(shooter + 540)), double(LoadF(shooter + 536)));
                        if (cur < -(std::numbers::pi / 2)) cur += 2 * std::numbers::pi;
                        g_wheelAngle = std::clamp(cur, lo, hi);
                        g_wheelAnchorX.store(g_x.load(), std::memory_order_relaxed);
                        g_wheelAnchorY.store(g_y.load(), std::memory_order_relaxed);
                        g_wheelMode.store(true, std::memory_order_relaxed);
                    }
                    g_wheelAngle = std::clamp(g_wheelAngle - (double(wheel) / 120.0) * kWheelStepRad, lo, hi);
                }

                double t;
                if (g_wheelMode.load(std::memory_order_relaxed))
                {
                    t = g_wheelAngle;
                }
                else
                {
                    double px = LoadF(shooter + 0x14), py = LoadF(shooter + 0x18);
                    double tx = (g_x.load() - kScreenX0) / kScreenScale, ty = (g_y.load() - kScreenY0) / kScreenScale;
                    t = SolveAngle(tx - px, ty - py, GetSettings().mouseAimTrajectory);
                }
                StoreF(out, float(std::cos(t)));
                StoreF(out + 4, float(std::sin(t)));
                ctx.r3.u64 = 1;
                return;
            }
        }
    }
    __imp__sub_823C2A78(ctx, base);
}
