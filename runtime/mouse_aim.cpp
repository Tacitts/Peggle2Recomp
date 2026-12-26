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
#include "platform.h"
#include "settings.h"
#include "mouse_aim.h"
#include "area_nav.h"
#include "button_prompts.h"
#include "settings_overlay.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <numbers>
#include <cstring>

uint32_t DlcMultiplayerLobbyRow();   // dlc/peggle2_dlc_lobby.cpp

namespace
{
    constexpr float kScreenX0 = 343.08f, kScreenY0 = -0.19f, kScreenScale = 7.0695f;
    constexpr double kBarrel = 10.413;       // muzzle distance from the pivot (board units)
    constexpr double kCurve = 0.018331;      // gravity / launch speed^2 (per board unit)
    constexpr double kMinDirY = -0.2285;     // SetAimDirection's clamp (constant at 0x820CFC10)
    constexpr uint32_t kAbsoluteAimReturn = 0x8223BE9C;   // return address of the query in 0x8223BD10

    std::atomic<float> g_x{ 640.0f }, g_y{ 360.0f };      // pointer in the 1280x720 frame
    std::atomic<uint64_t> g_mouseTime{ 0 }, g_padTime{ 0 };
    std::atomic<bool> g_helpBackHovered{ false };
    std::atomic<bool> g_rightButton{ false }, g_rightTapped{ false };
    std::atomic<int> g_wheelDelta{ 0 };                   // accumulated WM_MOUSEWHEEL delta (120 = 1 notch)
    uint64_t g_appliedNudges = 0; // game thread, only after applying a wheel adjustment
    std::atomic<uint64_t> g_cancelGeneration{0}, g_levelFallbackUntil{0};
    std::atomic<bool> g_wheelMode{ false };               // true while scroll-wheel fine-aim owns the angle
    std::atomic<float> g_wheelAnchorX{ 0.0f }, g_wheelAnchorY{ 0.0f };
    double g_wheelAngle = 0.0;                            // game thread only: current fine-aimed angle (rad)
    constexpr double kWheelStepRad = 0.0015;              // ~0.086 deg per notch (fine-aim)
    std::atomic<uint64_t> g_moves{ 0 }, g_leftPresses{ 0 }, g_leftReleases{ 0 };
    std::atomic<bool> g_clickAsA{ false }, g_clickTap{ false };
    std::atomic<uint64_t> g_aimQueryTime{ 0 };
    std::atomic<uint32_t> g_mainWidget{ 0 };
    std::atomic<uint64_t> g_launcherTime{ 0 };
    std::atomic<uint64_t> g_mpLobbyTime{ 0 };
    std::atomic<uint64_t> g_lobbyReadySince{ 0 };
    std::atomic<bool> g_duelSessionActive{ false };
    std::atomic<int> g_activeTurnPlayer{ 0 };   // 0 = P1, 1 = P2 (from TurnManager::TickTurn 0x82253C70)
    constexpr uint32_t kStockRow = (6u << 8) | 0x3fu;
    std::atomic<uint32_t> g_lobbyRow{kStockRow};
    std::atomic<int> g_mpLobbyView{ 0 };   // 0 = none/modal, 2 = main lobby, 3 = duel settings
    std::atomic<bool> g_mpLobbyCanStart{ false };
    std::atomic<bool> g_lobbyLocked{ false };
    std::atomic<bool> g_p2Joined{ false };
    std::atomic<int> g_lobbyPlayer{ 0 };
    std::atomic<int> g_mpLobbyPendingCard{ -1 };
    std::atomic<int> g_mpLobbyPendingRelock{ -1 };
    std::atomic<int> g_mpLobbyHoverCard{ -1 };
    std::atomic<uint64_t> g_mpLobbyHoverMove{ 0 };
    // Duel Settings (state == 3) mouse state:
    std::atomic<bool> g_duelCanScrollLeft{ false };
    std::atomic<bool> g_duelCanScrollRight{ true };
    std::atomic<bool> g_duelSettingsBack{ false };
    std::atomic<int> g_duelSettingsLevelAction{ 0 };   // 0 = none, 1..5 = visible slot 0..4, 10 = left arrow, 11 = right arrow
    std::atomic<int> g_duelDragSlider{ -1 };
    std::atomic<float> g_duelDragX{ 0.0f };
    std::atomic<bool> g_duelDragActive{ false };
    std::atomic<int> g_duelHoverSlider{ -1 };
    std::atomic<bool> g_duelHoverCarousel{ false };
    std::atomic<uint64_t> g_duelHoverMove{ 0 };
    std::mutex g_lobbyHoverLock;
    bool g_lobbyHoverActive = false;
    bool g_lobbyHoverLightFill = false;
    LobbyRect g_lobbyHoverRect{};
    std::mutex g_lobbyPulseLock;
    struct LobbyPulse { uint16_t button = 0; int polls = 0; };
    LobbyPulse g_lobbyPulses[2];

    enum class LobbyHitKind { None, Back, Costume, Start, Settings, Card, Player1, Player2 };
    struct LobbyHit
    {
        LobbyHitKind kind = LobbyHitKind::None;
        int cardIdx = -1;
        LobbyRect rect{};
    };

    enum class DuelSettingsHitKind { None, Back, LevelSlot, ArrowLeft, ArrowRight, Slider };
    struct DuelSettingsHit
    {
        DuelSettingsHitKind kind = DuelSettingsHitKind::None;
        int index = -1;
        LobbyRect rect{};
    };

    bool MultiplayerLobbyMainView()
    {
        uint64_t t = g_mpLobbyTime.load(std::memory_order_relaxed);
        return t != 0 && peggle2::plat::TickMs() - t < 750 && g_mpLobbyView.load(std::memory_order_relaxed) == 2;
    }

    bool MultiplayerDuelSettingsView()
    {
        uint64_t t = g_mpLobbyTime.load(std::memory_order_relaxed);
        return t != 0 && peggle2::plat::TickMs() - t < 750 && g_mpLobbyView.load(std::memory_order_relaxed) == 3;
    }

    void QueueLobbyPulse(uint16_t button, int player = 0)
    {
        std::lock_guard<std::mutex> lk(g_lobbyPulseLock);
        g_lobbyPulses[player] = { button, 2 };
    }

    void SelectLobbyPlayer(int player)
    {
        if (g_lobbyPlayer.exchange(player) == player) return;
        g_mpLobbyPendingCard = g_mpLobbyPendingRelock = -1;
        g_mpLobbyHoverCard = -1;
        g_lobbyLocked = false;
    }

    constexpr LobbyRect kLobbyBack{47, 656, 265, 706, 18};

    LobbyHit HitTestMultiplayerLobby(float px, float py)
    {
        if (MouseDuelSessionActive() && (GetInputSettings().p2Inputs & kInputMouse))
        {
            constexpr LobbyRect left{0, 17, 218, 562, 0, LobbyRect::LeftPanel};
            constexpr LobbyRect right{1062, 17, 1280, 562, 0, LobbyRect::RightPanel};
            if (right.contains(px, py)) return { LobbyHitKind::Player2, -1, right };
            if ((GetInputSettings().p1Inputs & kInputMouse) && left.contains(px, py))
                return { LobbyHitKind::Player1, -1, left };
        }
        constexpr LobbyRect costume{318, 656, 536, 706, 18};
        if (kLobbyBack.contains(px, py)) return { LobbyHitKind::Back, -1, kLobbyBack };
        if (costume.contains(px, py)) return { LobbyHitKind::Costume, -1, costume };
        if (g_mpLobbyCanStart.load(std::memory_order_relaxed) && kLobbyStart.contains(px, py))
            return { LobbyHitKind::Start, -1, kLobbyStart };
        const LobbyRect settings = MouseLobbySettingsRect();
        if (settings.contains(px, py)) return { LobbyHitKind::Settings, -1, settings };

        // Visible portrait edges, excluding the player badges and selection glow.
        static constexpr LobbyRect expanded[] = {
            {300, 84, 381, 176, 13}, {389, 73, 470, 165, 13},
            {475, 59, 556, 151, 13}, {562, 47, 643, 139, 13},
            {649, 47, 730, 139, 13}, {734, 59, 815, 151, 13},
            {821, 73, 902, 165, 13}, {909, 84, 990, 176, 13},
        };
        static constexpr LobbyRect stock[] = {
            {269, 65, 370, 181, 16}, {395, 54, 496, 170, 16},
            {520, 46, 621, 162, 16}, {656, 46, 757, 162, 16},
            {784, 53, 885, 169, 16}, {908, 62, 1009, 178, 16},
        };
        const uint32_t row = g_lobbyRow.load(std::memory_order_relaxed);
        const int count = int(row >> 8);
        for (int i = 0; i < count; ++i)
        {
            if (!(row & (1u << i))) continue;
            LobbyRect card = count == 6 ? stock[i] : expanded[i];
            // RowPosition centers a single extra master between adjacent full-row slots.
            if (count == 7)
            {
                const auto& next = expanded[i + 1];
                card = {(card.x0 + next.x0) / 2, (card.y0 + next.y0) / 2,
                        (card.x1 + next.x1) / 2, (card.y1 + next.y1) / 2, card.radius};
            }
            if (card.contains(px, py))
                return { LobbyHitKind::Card, (i + 1) % count, card }; // Random is index zero.
        }
        return {};
    }

    // Slider values follow the centers of the first and last ticks, inside the track.
    constexpr float kDuelSliderMinX = 572, kDuelSliderMaxX = 868;

    int HitTestDuelSliderRow(float px, float py)
    {
        if (px < 435.0f || px > 925.0f) return -1;
        for (int i = 0; i < 4; ++i)
        {
            float y = 435.0f + 34.0f * i;
            if (py >= y - 15.0f && py <= y + 15.0f) return i;
        }
        return -1;
    }

    DuelSettingsHit HitTestDuelSettings(float px, float py)
    {
        if (kLobbyBack.contains(px, py)) return { DuelSettingsHitKind::Back, -1, kLobbyBack };
        constexpr LobbyRect left{239, 277, 256, 356, 0};
        constexpr LobbyRect right{1089, 277, 1106, 356, 0};
        if (g_duelCanScrollLeft.load(std::memory_order_relaxed) && left.contains(px, py))
            return { DuelSettingsHitKind::ArrowLeft, -1, left };
        if (g_duelCanScrollRight.load(std::memory_order_relaxed) && right.contains(px, py))
            return { DuelSettingsHitKind::ArrowRight, -1, right };
        for (int i = 0; i < 5; ++i)
        {
            float x = 277 + 160.5f * i;
            LobbyRect slot{x, 233, x + 150, 365, 7};
            if (slot.contains(px, py)) return { DuelSettingsHitKind::LevelSlot, i, slot };
        }
        for (int i = 0; i < 4; ++i)
        {
            float y = 435 + 34.0f * i;
            LobbyRect track{557, y - 13, 883, y + 13, 10};
            if (track.contains(px, py)) return { DuelSettingsHitKind::Slider, i, track };
        }
        return {};
    }
    // Set by the handlers that actually received the current pointer move.
    thread_local bool t_settingsMenu = false, t_howToPlay = false;
    thread_local bool t_adventure = false, t_dialogOK = false;
    std::atomic<int> g_menuDirection{ 0 };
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
        // No parabolic arc reaches (x, y): either straight down near x == 0 or above the
        // highest reachable trajectory on that side. Hold the side's upward extreme instead
        // of falling back to the straight-line angle, which otherwise snaps inward.
        if (y > 0 && std::fabs(x) < 1.0) return std::clamp(direct, lo, hi);
        return x >= 0 ? lo : hi;
    }
}

void MouseCancelInput()
{
    g_clickTap = g_clickAsA = g_rightButton = g_rightTapped = false;
    g_duelDragActive = false;
    g_wheelDelta = 0;
    g_wheelMode = false;
    g_mouseTime = 0;
    g_cancelGeneration.fetch_add(1);
}

void MouseAimPointer(float gx, float gy, bool motion)
{
    if (gx == g_x.load() && gy == g_y.load()) return;   // spurious WM_MOUSEMOVE
    g_x = gx;
    g_y = gy;
    if (!motion || !GetInputSettings().mouseAim || OverlayOpen()) return;
    if (g_wheelMode.load(std::memory_order_relaxed))
    {
        float dx = gx - g_wheelAnchorX.load(std::memory_order_relaxed);
        float dy = gy - g_wheelAnchorY.load(std::memory_order_relaxed);
        if (dx * dx + dy * dy < 9.0f) return;   // ignore < 3 px bump while fine-aiming
        g_wheelMode.store(false, std::memory_order_relaxed);
    }
    PromptNotifyMouseInput();
    g_mouseTime = peggle2::plat::TickMs();
    g_moves++;
}

int MouseMenuDirection()
{
    return g_menuDirection.exchange(0);
}

void MouseAimWheel(int delta)
{
    if (!delta || !GetInputSettings().mouseAim || OverlayOpen()) return;
    PromptNotifyMouseInput();
    g_wheelDelta.fetch_add(delta, std::memory_order_relaxed);
    uint64_t now = peggle2::plat::TickMs();
    g_mouseTime = now;
}

void MouseAimButton(int button, bool down)
{
    if (button != 0 && button != 1) return;
    if (down && (!GetInputSettings().mouseAim || OverlayOpen())) return;
    if (down)
    {
        g_mouseTime = peggle2::plat::TickMs();
        PromptNotifyMouseInput();
    }
    if (button == 1)   // right: B (back)
    {
        g_rightButton = down;
        if (down) g_rightTapped = true;
        return;
    }
    if (down) ++g_leftPresses;
    else g_leftReleases++;
}

void MouseAimPadUsed()
{
    g_wheelMode.store(false, std::memory_order_relaxed);
    g_wheelDelta.store(0, std::memory_order_relaxed);
    g_mouseTime = 0;
    g_padTime = peggle2::plat::TickMs();
}

bool MouseAimOwnsAim()
{
    return GetInputSettings().mouseAim && g_mouseTime.load() != 0 && g_mouseTime.load() >= g_padTime.load();
}

// The aim controller asked for an absolute aim while the launcher had an active aim preview
// (a shot is being aimed, not during Bjorn/Master dialogue or ball flight).
static bool Aiming() { return peggle2::plat::TickMs() - g_aimQueryTime.load() < 60; }

// A left click becomes A (decided by MouseMenuUpdate) while aiming, on "press A" prompts and
// whenever the pointer isn't on a button. g_clickTap makes even a click shorter than a poll count.
bool MouseAimFireDown()
{
    if (!GetInputSettings().mouseAim) return false;
    return g_clickTap.exchange(false) || g_clickAsA.load();
}

// Holding right click during gameplay (no menu up) holds X to speed up pegs and the bucket,
// matching Peggle Deluxe.
bool MouseAimSpeedUpDown()
{
    if (!GetInputSettings().mouseAim) return false;
    return g_rightButton.load() && MouseGameplayActive() && !g_menuTargets.load();
}

bool MouseHelpBackHovered()
{
    return GetInputSettings().mouseAim && g_helpBackHovered.load();
}

bool MouseAimBackDown()
{
    if (!GetInputSettings().mouseAim) return false;
    // Never send B on right-click during live gameplay or in-level results/Try Again overlays
    // (where right-click is speed-up during play and overlays should require clicking a button).
    if (MouseGameplayActive() || MultiplayerLobbyMainView() || MultiplayerDuelSettingsView())
    {
        g_rightTapped.store(false);
        return false;
    }
    return g_rightTapped.exchange(false) || g_rightButton.load();
}

bool MouseMultiplayerLobbyOpen()
{
    uint64_t t = g_mpLobbyTime.load(std::memory_order_relaxed);
    return t != 0 && peggle2::plat::TickMs() - t < 750;
}

bool MouseDuelSessionActive()
{
    return g_duelSessionActive.load(std::memory_order_relaxed);
}

int MouseInputPlayer()
{
    if (!MouseDuelSessionActive() || MouseMultiplayerLobbyOpen() || !MouseGameplayActive()) return 0;
    return g_activeTurnPlayer.load(std::memory_order_relaxed);
}

// MultiplayerModeLocalDuelTypeStateController slots 7/8 own the whole session,
// including the transition between the lobby and the board. No pointer probes needed.
static void SetDuelSession(bool active)
{
    Log("[input] Local Duel %s", active ? "entered" : "exited");
    g_duelSessionActive.store(active);
    g_activeTurnPlayer.store(0);
    g_mpLobbyTime.store(0);
    g_lobbyReadySince = g_levelFallbackUntil = 0;
    g_mpLobbyView.store(0);
    g_lobbyRow.store(kStockRow);
    g_clickTap = g_clickAsA = false;
    g_rightTapped = g_rightButton = false;
    std::lock_guard<std::mutex> lk(g_lobbyPulseLock);
    g_lobbyPulses[0] = g_lobbyPulses[1] = {};
    g_p2Joined = false;
    g_lobbyPlayer = 0;
    g_lobbyLocked = false;
    g_mpLobbyPendingCard = g_mpLobbyPendingRelock = -1;
    g_mpLobbyHoverCard = -1;
}

PPC_FUNC_IMPL(__imp__sub_82283AB0);
PPC_FUNC(sub_82283AB0)
{
    SetDuelSession(true);
    __imp__sub_82283AB0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_82283CB0);
PPC_FUNC(sub_82283CB0)
{
    __imp__sub_82283CB0(ctx, base);
    SetDuelSession(false);
}

LobbyRect MouseLobbySettingsRect()
{
    return (g_lobbyRow.load(std::memory_order_relaxed) >> 8) == 6
        ? LobbyRect{514, 446, 699, 496, 14}
        : LobbyRect{549, 454, 738, 504, 14};
}

bool MouseLobbyHoverRect(LobbyRect& rect, bool& lightFill)
{
    bool mainView = MultiplayerLobbyMainView();
    bool duelView = MultiplayerDuelSettingsView();
    if (!mainView && !duelView) return false;
    if (mainView && !g_lobbyReadySince.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_lobbyHoverLock);
    if (!g_lobbyHoverActive) return false;
    rect = g_lobbyHoverRect;
    lightFill = g_lobbyHoverLightFill;
    return true;
}

void MouseLobbyStaticButtons(bool& showSettings, bool& showStart, float& alpha)
{
    showSettings = false;
    showStart = false;
    alpha = 0.0f;
    if (!MultiplayerLobbyMainView()) return;
    uint64_t since = g_lobbyReadySince.load(std::memory_order_relaxed);
    if (!since) return;
    uint64_t elapsed = peggle2::plat::TickMs() - since;
    alpha = std::clamp(float(elapsed) / 180.0f, 0.0f, 1.0f);
    showSettings = true;
    showStart = g_mpLobbyCanStart.load(std::memory_order_relaxed);
}

uint16_t MouseLobbyPulseButtons(int player)
{
    std::lock_guard<std::mutex> lk(g_lobbyPulseLock);
    auto& pulse = g_lobbyPulses[player];
    if (!pulse.polls) return 0;
    if (g_mpLobbyView.load() != 2 || !GetInputSettings().mouseAim)
    {
        pulse = {};
        return 0;
    }
    --pulse.polls;
    return pulse.button;
}

int MouseLobbySelection(bool& joined)
{
    joined = g_p2Joined.load();
    return g_lobbyPlayer.load();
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
// presses go to the hovered handler. The title screen's Play uses A because the pointer press
// has no controller behind it and the title refuses ("Please sign-in to proceed").
PPC_EXTERN_FUNC(sub_8226C4A8);
PPC_EXTERN_FUNC(sub_8226C348);
PPC_EXTERN_FUNC(sub_8226C3F8);
PPC_FUNC_IMPL(__imp__sub_8223FB80);   // UISliderState::SetValue(state, val)
PPC_FUNC_IMPL(__imp__sub_821E7C08);   // HowToPlayWidget::SelectTopic(widget, index)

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

    if (GetInputSettings().mouseAim && settings && ev && Load32(ev + 4) == 20)
    {
        t_settingsMenu = true;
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
static bool InBackButton(float x, float y)
{
    return x >= 45 && x <= 266 && y >= 654 && y <= 707;
}

static thread_local bool t_howToPlayBackDown = false;
PPC_FUNC_IMPL(__imp__sub_8225F798);
PPC_FUNC(sub_8225F798)
{
    uint32_t self = ctx.r3.u32;
    uint32_t ev = ctx.r4.u32;

    if (GetInputSettings().mouseAim && self && ev)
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
            t_howToPlay = true;
            float mx = LoadF(ev + 16), my = LoadF(ev + 20);
            uint32_t evVt = Load32(ev);
            PPCContext c = ctx;
            c.r1.u64 = ctx.r1.u64 - 0x400;
            c.r3.u64 = ev;
            CallGuest(c, Load32(evVt + 4));   // 1=Move, 3=Down, 4=Up
            int32_t sub = c.r3.s32;

            bool inBack = InBackButton(mx, my);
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
#ifdef _WIN32
    uintptr_t h = uintptr_t(g_base) + a;
    MEMORY_BASIC_INFORMATION m{};
    if (!VirtualQuery((void*)h, &m, sizeof(m)) || m.State != MEM_COMMIT || m.Protect == 0 || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return h + 4 <= uintptr_t(m.BaseAddress) + m.RegionSize;
#else
    if (!IsGuestPageCommitted(a)) return false;
    if ((a & 0xFFFu) > 0xFFCu) return IsGuestPageCommitted(a + 4);
    return true;
#endif
}
// Remember checked values within a read-only tree traversal. Guest calls can free UI nodes.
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
static uint8_t SLoad8(uint32_t a)
{
    if (a < 0x10000) return 0;
    return GuestReadable(a) ? Load8(a) : 0;
}
static float SLoadF(uint32_t a) { uint32_t u = SLoad32(a); float f; memcpy(&f, &u, 4); return f; }
constexpr uint32_t kSpatialTreeVtable = 0x820DE540;

// MultiplayerLobbyState::HandleEvent (0x8227CCF8): runs every frame while the Local Duel /
// Multiplayer lobby is open. Tracks lobby presence (for gating the Player 2 slot), drives the selected player's
// character selector directly (state == 2), and drives Duel Settings level cards/sliders (state == 3).
PPC_FUNC_IMPL(__imp__sub_8227B1B0);   // CharacterSelector::SetReady(sel, ready)
PPC_FUNC_IMPL(__imp__sub_8227B248);   // CharacterSelector::SetMasterIndex(sel, idx)
PPC_FUNC_IMPL(__imp__sub_82208648);   // LobbySettingsSummary::Refresh(panel)
PPC_FUNC_IMPL(__imp__sub_822183B8);   // DuelSettingsUI::UpdateLevelCarousel(ui)
PPC_FUNC_IMPL(__imp__sub_82218928);   // DuelSettingsUI::UpdateSliderFocus(ui)
PPC_FUNC_IMPL(__imp__sub_822189C0);   // DuelSettingsUI::UpdateSliderValue(ui)
PPC_FUNC_IMPL(__imp__sub_82218F58);   // DuelSettingsUI::FocusLevelCarousel(ui)
PPC_FUNC_IMPL(__imp__sub_82219040);   // DuelSettingsUI::UnfocusLevelCarousel(ui)
PPC_FUNC_IMPL(__imp__sub_822190E0);   // DuelSettingsUI::UnfocusSliders(ui)
// DuelSettingsState::Update consumes both mouse and native input here, before
// the lobby can restore its snapshot on cancel (8227D558). The single Back
// button in Local Duel should apply changes with native validation (8227C324).
bool MouseLobbyLevelFallback()
{
    return peggle2::plat::TickMs() < g_levelFallbackUntil.load();
}

// Return count if the level list has no usable entries.
template<class Allowed>
static uint32_t PlayableDuelLevel(uint32_t count, uint32_t preferred, Allowed allowed)
{
    if (preferred < count && allowed(preferred)) return preferred;
    for (uint32_t i = 0; i < count; ++i)
        if (i != preferred && allowed(i)) return i;
    return count;
}

PPC_FUNC_IMPL(__imp__sub_82281548);
PPC_FUNC_IMPL(__imp__sub_8227BCD0);
PPC_FUNC(sub_8227BCD0)
{
    const uint32_t ds = ctx.r3.u32;
    const uint32_t focus = ds ? SLoad32(ds + 96) : 0;
    const bool backAsApply = ds && MouseDuelSessionActive() && focus >= 1 && focus <= 3 && SLoad8(ds + 105);
    if (backAsApply)
    {
        // The native Cancel path restores the entire snapshot. If only the
        // level is locked, keep the sliders and restore just the last valid level.
        uint32_t mgr = SLoad32(ds + 28);
        uint32_t selected = SLoad32(mgr + 100), saved = SLoad32(mgr + 104);
        uint32_t mode = SLoad32(selected);
        if (selected && mode < 2)
        {
            uint32_t offset = (mode + 1) * 4;
            uint32_t cfg = SLoad32(selected + offset);
            uint32_t begin = SLoad32(mgr + 36 + mode * 32), end = SLoad32(mgr + 40 + mode * 32);
            uint32_t count = begin && end > begin ? (end - begin) / 4 : 0;
            auto allowed = [&](uint32_t index) {
                if (index >= count) return false;
                PPCContext check = ctx;
                check.r1.u64 -= 0x400;
                check.r3.u64 = mgr;
                check.r4.u64 = SLoad32(begin + 4 * index);
                __imp__sub_82281548(check, base);
                return (check.r3.u32 & 255) != 0;
            };
            if (cfg && count && !allowed(SLoad32(cfg)))
            {
                uint32_t original = SLoad32(saved + offset);
                uint32_t level = PlayableDuelLevel(count, original ? SLoad32(original) : 0, allowed);
                if (level < count)
                {
                    Store32(cfg, level);
                    g_levelFallbackUntil = peggle2::plat::TickMs() + 4800;
                }
                else
                {
                    // No playable level exists. Let the original Back action close safely.
                    __imp__sub_8227BCD0(ctx, base);
                    return;
                }
            }
        }
        Store8(ds + 105, 0);
        Store8(ds + 104, 1);
    }
    __imp__sub_8227BCD0(ctx, base);
}

PPC_FUNC_IMPL(__imp__sub_8227CCF8);
PPC_FUNC(sub_8227CCF8)
{
    uint32_t self = ctx.r3.u32;
    uint32_t ev = ctx.r4.u32;
    uint32_t evType = ev ? SLoad32(ev + 4) : 0;   // capture BEFORE call clobbers ctx.r4!
    bool wasDuelSettings = self && SLoad32(self + 92) == 3;
    __imp__sub_8227CCF8(ctx, base);
    if (!self) return;
    if (wasDuelSettings && SLoad32(self + 92) == 2 && MouseDuelSessionActive())
    {
        // Local Duel has no online host broadcast (packet 40 -> event 25 at 8227D19C)
        // to echo applied settings back to the lobby summary panel, so refresh it directly.
        uint32_t lobbyUi = SLoad32(self + 36);
        uint32_t summaryPanel = lobbyUi ? SLoad32(lobbyUi + 160) : 0;
        if (summaryPanel)
        {
            PPCContext rc = ctx;
            rc.r1.u64 = ctx.r1.u64 - 0x400;
            rc.r3.u64 = summaryPanel;
            __imp__sub_82208648(rc, base);
        }
    }
    uint64_t now = peggle2::plat::TickMs();
    g_mpLobbyTime.store(now, std::memory_order_relaxed);
    auto isDialogOpen = [&](uint32_t dlg) -> bool {
        if (!dlg) return false;
        uint32_t vt = SLoad32(dlg);
        uint32_t fn = vt ? SLoad32(vt + 4) : 0;
        if (!fn) return false;
        PPCContext dc = ctx;
        dc.r1.u64 = ctx.r1.u64 - 0x400;
        dc.r3.u64 = dlg;
        CallGuest(dc, fn);   // Dialog::IsOpen()
        return (dc.r3.u32 & 0xFF) != 0;
    };

    uint8_t entering = SLoad8(self + 29);
    uint8_t leaving = SLoad8(self + 28);
    bool anyModal = (SLoad32(self + 48) != 0) || isDialogOpen(SLoad32(self + 44));
    uint32_t arrAll = SLoad32(self + 68);
    if (!anyModal && arrAll)
    {
        for (int i = 0; i < 4; i++)
        {
            uint32_t pi = SLoad32(arrAll + uint32_t(i) * 4);
            if (pi && isDialogOpen(SLoad32(pi + 24))) { anyModal = true; break; }
        }
    }
    uint32_t state = SLoad32(self + 92);
    uint32_t lobbyData = SLoad32(self + 104);
    uint32_t readyPhase = lobbyData ? SLoad32(lobbyData + 304) : 0;   // 0..2 = interactive lobby, 3 = starting/curtains
    int view = 0;
    if (!anyModal && entering == 0 && leaving == 0 && readyPhase < 3)
    {
        if (state == 2)
        {
            view = 2;
        }
        else if (state == 3)
        {
            // DuelSettingsState+96: 0 = opening anim, 1..3 = interactive, 4..5 = closing anim.
            uint32_t ds = SLoad32(self + 96);
            uint32_t dsFocus = ds ? SLoad32(ds + 96) : 0;
            if (dsFocus >= 1 && dsFocus <= 3) view = 3;
        }
    }
    if (view == 2) g_lobbyRow.store(DlcMultiplayerLobbyRow(), std::memory_order_relaxed);
    int prevView = g_mpLobbyView.exchange(view, std::memory_order_relaxed);
    // State 2 can resume while the victory curtains still cover the lobby.
    // sub_82221170 sets scene +80 once the active panel (+84) has settled.
    // Latch readiness on entry: selecting a master also briefly clears +80.
    static uint64_t mainViewSince = 0;
    if (view != 2 || prevView != 2)
    {
        mainViewSince = now;
        g_lobbyReadySince.store(0, std::memory_order_relaxed);
    }
    else if (evType == 2 && !g_lobbyReadySince.load(std::memory_order_relaxed) &&
             now - mainViewSince >= 480)
    {
        uint32_t ui = SLoad32(self + 36);
        uint32_t summary = ui ? SLoad32(ui + 160) : 0;
        if (!MouseDuelSessionActive() ||
            (summary && SLoad32(ui + 84) == summary && SLoad8(ui + 80)))
            g_lobbyReadySince.store(now, std::memory_order_relaxed);
    }
    int readyCount = 0;
    if (view == 2)
    {
        uint32_t arr = SLoad32(self + 68);
        if (arr)
        {
            for (int i = 0; i < 4; i++)
            {
                uint32_t pi = SLoad32(arr + uint32_t(i) * 4);
                if (pi && SLoad32(pi + 28) == 2) ++readyCount;
            }
        }
    }
    g_mpLobbyCanStart.store(view == 2 && readyCount >= 2, std::memory_order_relaxed);
    if (view != 2)
    {
        g_lobbyLocked = false;
        g_mpLobbyPendingCard.store(-1, std::memory_order_relaxed);
        g_mpLobbyPendingRelock.store(-1, std::memory_order_relaxed);
    }
    if (view != 3)
    {
        g_duelSettingsBack.store(false, std::memory_order_relaxed);
        g_duelSettingsLevelAction.store(0, std::memory_order_relaxed);
        g_duelDragSlider.store(-1, std::memory_order_relaxed);
        g_duelDragActive.store(false, std::memory_order_relaxed);
        g_duelHoverSlider.store(-1, std::memory_order_relaxed);
        g_duelHoverCarousel.store(false, std::memory_order_relaxed);
        g_duelHoverMove.store(0, std::memory_order_relaxed);
    }

    // Only drive UI state once per frame (on Update event type 2).
    if (evType != 2) return;

    if (view == 2)
    {
        uint32_t arr = SLoad32(self + 68);
        // The second selector exists before join. Its local user index is -1
        // until the game processes the P2 A press. Never edit an empty selector.
        uint32_t second = arr ? SLoad32(arr + 4) : 0;
        uint32_t data = second ? SLoad32(second + 20) : 0;
        bool joined = data && SLoad32(data + 12) == 1;
        bool p2Mouse = MouseDuelSessionActive() && (GetInputSettings().p2Inputs & kInputMouse);
        if (!p2Mouse || (!joined && g_p2Joined.load())) SelectLobbyPlayer(0);
        else if (joined && !(GetInputSettings().p1Inputs & kInputMouse)) SelectLobbyPlayer(1);
        g_p2Joined = joined;
        int player = g_lobbyPlayer.load();
        if (player == 1 && !joined) return;
        if (player == 0 && !(GetInputSettings().p1Inputs & kInputMouse)) return;
        uint32_t sel = player == 1 ? second : (arr ? SLoad32(arr) : 0);
        uint32_t selData = sel ? SLoad32(sel + 20) : 0;
        if (!sel || !selData) return;

        int curIdx = int(SLoad8(selData + 22));
        uint32_t selState = SLoad32(sel + 28);   // 0 = unlocked/browsing, 1 = transitioning, 2 = locked
        g_lobbyLocked = selState == 2;

        auto callSetMaster = [&](int idx) {
            PPCContext c = ctx;
            c.r1.u64 = ctx.r1.u64 - 0x400;
            c.r3.u64 = sel;
            c.r4.u64 = uint32_t(idx);
            __imp__sub_8227B248(c, base);
        };
        auto callSetReady = [&](uint32_t ready) {
            PPCContext c = ctx;
            c.r1.u64 = ctx.r1.u64 - 0x400;
            c.r3.u64 = sel;
            c.r4.u64 = ready;
            __imp__sub_8227B1B0(c, base);
        };

        // 1. Complete a pending lock-in after jumping directly to a new character card.
        int relock = g_mpLobbyPendingRelock.load(std::memory_order_relaxed);
        if (relock >= 0 && selState == 0)
        {
            if (curIdx != relock)
            {
                callSetMaster(relock);
                curIdx = int(SLoad8(selData + 22));
            }
            if (curIdx == relock)
            {
                g_mpLobbyPendingRelock.store(-1, std::memory_order_relaxed);
                QueueLobbyPulse(0x1000, player);   // XINPUT_GAMEPAD_A (plays SFX & checks unlocks)
            }
            return;
        }

        // 2. Direct click on a character card: jump straight to it without D-pad dragging.
        int pending = g_mpLobbyPendingCard.exchange(-1, std::memory_order_acq_rel);
        if (pending >= 0)
        {
            if (selState == 2)
            {
                if (pending == curIdx)
                {
                    callSetReady(0);   // clicking the already-locked card unlocks it
                }
                else
                {
                    callSetReady(0);
                    callSetMaster(pending);
                    g_mpLobbyPendingRelock.store(pending, std::memory_order_relaxed);
                }
            }
            else if (selState == 0)
            {
                if (pending != curIdx)
                {
                    callSetMaster(pending);
                    curIdx = int(SLoad8(selData + 22));
                }
                if (curIdx == pending) QueueLobbyPulse(0x1000, player);
                else g_mpLobbyPendingRelock.store(pending, std::memory_order_relaxed);
            }
            return;
        }

        // 3. Hovering a character card while unlocked snaps the selected player's highlight directly to that card.
        static uint64_t s_appliedHoverMove = 0;
        uint64_t hoverMove = g_mpLobbyHoverMove.load(std::memory_order_relaxed);
        int hoverCard = g_mpLobbyHoverCard.load(std::memory_order_relaxed);
        if (selState == 0 && hoverCard >= 0 && hoverMove != s_appliedHoverMove && MouseAimOwnsAim())
        {
            s_appliedHoverMove = hoverMove;
            if (hoverCard != curIdx) callSetMaster(hoverCard);
        }
        return;
    }

    if (view == 3)
    {
        uint32_t ds = SLoad32(self + 96);   // DuelSettingsState*
        if (!ds) return;
        if (g_duelSettingsBack.exchange(false, std::memory_order_acq_rel))
        {
            Store8(ds + 105, 1);   // Same request as the native Back button.
            return;
        }
        uint32_t mgr = SLoad32(ds + 28);
        uint32_t ui = SLoad32(ds + 32);
        if (!mgr || !ui) return;
        uint32_t sel = SLoad32(mgr + 100);
        if (!sel) return;
        uint32_t mode = SLoad32(sel);
        uint32_t modeCfg = SLoad32(sel + (mode + 1) * 4);
        if (!modeCfg) return;

        // Track whether the left/right carousel scroll arrows are actually visible.
        uint32_t lvlBeginCur = SLoad32(mgr + mode * 32 + 36);
        uint32_t lvlEndCur = SLoad32(mgr + mode * 32 + 40);
        int lvlCountCur = (lvlEndCur > lvlBeginCur) ? int((lvlEndCur - lvlBeginCur) / 4) : 0;
        int curLvlUi = int(SLoad32(ui + 252));
        g_duelCanScrollLeft.store(curLvlUi > 0, std::memory_order_relaxed);
        g_duelCanScrollRight.store(lvlCountCur > 0 && curLvlUi + 1 < lvlCountCur, std::memory_order_relaxed);

        auto callUi = [&](void (*fn)(PPCContext&, uint8_t*)) {
            PPCContext c = ctx;
            c.r1.u64 = ctx.r1.u64 - 0x400;
            c.r3.u64 = ui;
            fn(c, base);
        };
        auto focusSection = [&](uint32_t targetSec) {
            uint32_t curSec = SLoad32(ds + 96);
            if (curSec == targetSec) return;
            if (targetSec == 2)
            {
                if (curSec == 3) callUi(__imp__sub_822190E0);
                callUi(__imp__sub_82218F58);
                Store32(ds + 96, 2);
            }
            else if (targetSec == 3)
            {
                if (curSec == 2) callUi(__imp__sub_82219040);
                callUi(__imp__sub_82218928);
                Store32(ds + 96, 3);
            }
        };

        // Level carousel click (visible slot 0..4 or left/right arrows).
        int lvlAct = g_duelSettingsLevelAction.exchange(0, std::memory_order_acq_rel);
        if (lvlAct != 0)
        {
            uint32_t lvlBegin = SLoad32(mgr + mode * 32 + 36);
            uint32_t lvlEnd = SLoad32(mgr + mode * 32 + 40);
            int lvlCount = (lvlEnd > lvlBegin) ? int((lvlEnd - lvlBegin) / 4) : 0;
            if (lvlCount > 0)
            {
                focusSection(2);
                int curLvl = int(SLoad32(ui + 252));
                int curSlot = int(SLoad32(ui + 268));
                int targetLvl = curLvl;
                if (lvlAct >= 1 && lvlAct <= 5)
                    targetLvl = std::clamp(curLvl - curSlot + (lvlAct - 1), 0, lvlCount - 1);
                else if (lvlAct == 10)
                    targetLvl = std::max(0, curLvl - 1);
                else if (lvlAct == 11)
                    targetLvl = std::min(lvlCount - 1, curLvl + 1);

                // Step through sub_822183B8 so carousel slot pointers stay synced (instant in one frame).
                while (curLvl != targetLvl)
                {
                    curLvl += (targetLvl > curLvl) ? 1 : -1;
                    Store32(modeCfg, uint32_t(curLvl));
                    callUi(__imp__sub_822183B8);
                }
            }
            return;
        }

        // Slider click or continuous drag (just like SettingsMenu).
        int dragIdx = g_duelDragSlider.load(std::memory_order_relaxed);
        if (dragIdx >= 0 && g_duelDragActive.load(std::memory_order_relaxed))
        {
            uint32_t slBegin = SLoad32(mgr + mode * 32 + 52);
            uint32_t slEnd = SLoad32(mgr + mode * 32 + 56);
            int slCount = (slEnd > slBegin) ? int((slEnd - slBegin) / 48) : 0;
            if (dragIdx < slCount)
            {
                uint32_t slDef = slBegin + uint32_t(dragIdx) * 48;
                uint32_t stBegin = SLoad32(slDef + 32);
                uint32_t stEnd = SLoad32(slDef + 36);
                int stepCount = (stEnd > stBegin) ? int((stEnd - stBegin) / 32) : 0;
                if (stepCount > 1)
                {
                    if (int(SLoad32(modeCfg + 4)) != dragIdx)
                    {
                        Store32(modeCfg + 4, uint32_t(dragIdx));
                        if (SLoad32(ds + 96) == 3) callUi(__imp__sub_82218928);
                    }
                    focusSection(3);
                    float mx = g_duelDragX.load(std::memory_order_relaxed);
                    float t = std::clamp((mx - kDuelSliderMinX) / (kDuelSliderMaxX - kDuelSliderMinX), 0.0f, 1.0f);
                    int newStep = int(std::lround(t * float(stepCount - 1)));
                    uint32_t valAddr = modeCfg + uint32_t(dragIdx + 2) * 4;
                    if (int(SLoad32(valAddr)) != newStep)
                    {
                        Store32(valAddr, uint32_t(newStep));
                        callUi(__imp__sub_822189C0);
                    }
                }
            }
            return;
        }

        // Hovering a slider row uses native slider highlight; hovering the carousel restores carousel focus.
        static uint64_t s_appliedDuelHoverMove = 0;
        uint64_t hoverMove = g_duelHoverMove.load(std::memory_order_relaxed);
        if (hoverMove != 0 && hoverMove != s_appliedDuelHoverMove && MouseAimOwnsAim())
        {
            s_appliedDuelHoverMove = hoverMove;
            int hoverSlider = g_duelHoverSlider.load(std::memory_order_relaxed);
            if (hoverSlider >= 0)
            {
                uint32_t slBegin = SLoad32(mgr + mode * 32 + 52);
                uint32_t slEnd = SLoad32(mgr + mode * 32 + 56);
                int slCount = (slEnd > slBegin) ? int((slEnd - slBegin) / 48) : 0;
                if (hoverSlider < slCount)
                {
                    if (int(SLoad32(modeCfg + 4)) != hoverSlider)
                    {
                        Store32(modeCfg + 4, uint32_t(hoverSlider));
                        if (SLoad32(ds + 96) == 3) callUi(__imp__sub_82218928);
                    }
                    focusSection(3);
                }
            }
            else if (g_duelHoverCarousel.load(std::memory_order_relaxed))
            {
                focusSection(2);
            }
        }
    }
}

static bool TryClickDuelSettings(float px, float py)
{
    DuelSettingsHit hit = HitTestDuelSettings(px, py);
    switch (hit.kind)
    {
    case DuelSettingsHitKind::Back:
        g_duelSettingsBack.store(true, std::memory_order_release);
        Log("[mouse] duel settings click at %.0f,%.0f: Back", px, py);
        return true;
    case DuelSettingsHitKind::ArrowLeft:
        g_duelSettingsLevelAction.store(10, std::memory_order_release);
        Log("[mouse] duel settings click at %.0f,%.0f: Level Left", px, py);
        return true;
    case DuelSettingsHitKind::ArrowRight:
        g_duelSettingsLevelAction.store(11, std::memory_order_release);
        Log("[mouse] duel settings click at %.0f,%.0f: Level Right", px, py);
        return true;
    case DuelSettingsHitKind::LevelSlot:
        g_duelSettingsLevelAction.store(hit.index + 1, std::memory_order_release);
        Log("[mouse] duel settings click at %.0f,%.0f: Level Slot %d", px, py, hit.index);
        return true;
    case DuelSettingsHitKind::Slider:
        g_duelDragX.store(px, std::memory_order_relaxed);
        g_duelDragSlider.store(hit.index, std::memory_order_relaxed);
        g_duelDragActive.store(true, std::memory_order_release);
        Log("[mouse] duel settings click at %.0f,%.0f: Slider %d", px, py, hit.index);
        return true;
    case DuelSettingsHitKind::None:
        break;
    }
    Log("[mouse] duel settings click at %.0f,%.0f: ignored (empty space)", px, py);
    return false;
}

static bool TryClickMultiplayerLobby(float px, float py)
{
    if (!g_lobbyReadySince.load(std::memory_order_relaxed)) return false;
    LobbyHit hit = HitTestMultiplayerLobby(px, py);
    switch (hit.kind)
    {
    case LobbyHitKind::Player1:
        SelectLobbyPlayer(0);
        return true;
    case LobbyHitKind::Player2:
        SelectLobbyPlayer(1);
        if (!g_p2Joined.load()) QueueLobbyPulse(0x1000, 1);
        Log("[mouse] lobby: %s P2", g_p2Joined.load() ? "select" : "join");
        return true;
    case LobbyHitKind::Back:
        QueueLobbyPulse(0x2000);   // XINPUT_GAMEPAD_B
        Log("[mouse] lobby click at %.0f,%.0f: Back (B)", px, py);
        return true;
    case LobbyHitKind::Costume:
        QueueLobbyPulse(0x8000, g_lobbyPlayer.load());   // XINPUT_GAMEPAD_Y
        Log("[mouse] lobby click at %.0f,%.0f: Change Costume (Y)", px, py);
        return true;
    case LobbyHitKind::Start:
        QueueLobbyPulse(0x0010);   // XINPUT_GAMEPAD_START
        Log("[mouse] lobby click at %.0f,%.0f: Press to Start (Start)", px, py);
        return true;
    case LobbyHitKind::Settings:
        QueueLobbyPulse(0x0200);   // XINPUT_GAMEPAD_RIGHT_SHOULDER
        Log("[mouse] lobby click at %.0f,%.0f: Settings (RB)", px, py);
        return true;
    case LobbyHitKind::Card:
        g_mpLobbyPendingRelock.store(-1, std::memory_order_relaxed);
        g_mpLobbyPendingCard.store(hit.cardIdx, std::memory_order_release);
        Log("[mouse] lobby click at %.0f,%.0f: P%d select character %d", px, py, g_lobbyPlayer.load() + 1, hit.cardIdx);
        return true;
    case LobbyHitKind::None:
        break;
    }
    Log("[mouse] lobby click at %.0f,%.0f: ignored (empty space)", px, py);
    return false;
}

// Hit regions: RectSpatial (vtable 0x820D7B70; x, y, w, h at +4..+16, bounds x0, x1, y0, y1 at
// +20..+32), tested by RectSpatial::Contains (0x8225C560, f1 = x, f2 = y).
//
// A button's region is the RectSpatial embedded at +112 of its UIComponent (constructor
// 0x82236960), placed at the component's anchor plus the art's integer offset (+24..+36: x, y,
// w, h, e.g. -215, -44, 428, 127) in the art's own units. The art is 1080p-sized and drawn at
// 2/3 around the anchor, but the region keeps the full size: on screen the regions are 1.5x too
// big and off-centre on some menus. Only apply the scale when overlapping sibling
// rectangles indicate that the layout uses those larger art dimensions.
namespace
{
    constexpr uint32_t kRectSpatialVtable = 0x820D7B70;
    constexpr uint32_t kSpatialButtonVtable = 0x820DACE4;
    constexpr uint32_t kSpatialRegionVtable = 0x820DC8A8;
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

// The title's Play rectangle is authored separately from the component art.
static bool IsTitlePlayRegion(uint32_t r)
{
    return SLoadF(r + 4) == 484 && SLoadF(r + 8) == 588 && SLoadF(r + 12) == 314 && SLoadF(r + 16) == 91;
}

static uint32_t RegionOfNode(uint32_t node)
{
    uint32_t handler = node ? SLoad32(node + 12) : 0;
    return handler ? SLoad32(handler + 4) : 0;
}

// Closely stacked buttons (such as pause or Help & Options) can have overlapping
// authored rectangles because their art dimensions are in 1080p units.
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

// The main menu mixes authoring scales and has several offset regions. The
// authored rectangle identifies each control; hit coordinates follow the art
// in the 1280x720 frame, including the badges on the large buttons.
static bool MainMenuButtonBounds(float x, float y, float w, float h, Bounds& b)
{
    static constexpr struct { float x, y, w, h; Bounds hit; } buttons[] = {
        { 488, 100, 464, 131, { 490, 946, 108, 218 } },    // Single Player
        { 529, 233, 474, 152, { 565, 982, 230, 363 } },    // Multiplayer
        { 428, 448,  68,  46, { 429, 578, 449, 547 } },    // Leaderboards
        { 577, 429, 178, 149, { 596, 746, 447, 548 } },    // Trophies
        { 755, 422, 184, 146, { 765, 929, 438, 547 } },    // Help & Options
        { 935, 448, 184, 148, { 935, 1084, 449, 547 } },   // Exit
    };
    for (const auto& button : buttons)
    {
        if (w == button.w && h == button.h && x == button.x && y == button.y)
        {
            b = button.hit;
            return true;
        }
    }
    return false;
}

static bool ButtonBounds(uint32_t node, uint32_t r, Bounds& b)
{
    uint32_t handler = SLoad32(node + 12);
    uint32_t handlerVtable = handler ? SLoad32(handler) : 0;
    if (handlerVtable != kSpatialButtonVtable && handlerVtable != kSpatialRegionVtable) return false;
    if (IsTitlePlayRegion(r))
    {
        b = { 512, 772, 602, 664 };
        return true;
    }

    float x = LoadF(r + 4), y = LoadF(r + 8), w = LoadF(r + 12), h = LoadF(r + 16);
    // Adventure's Levels and Trials tiles slide horizontally with each world.
    if (handlerVtable == kSpatialButtonVtable && y == 335.5f && h == 250 && (w == 215 || w == 220))
    {
        t_adventure = true;
        // The full-size Trials rectangle overlaps Levels. Use the drawn
        // bounds for both entry and retention, even as siblings change.
        return DrawnBounds(r, b);
    }
    // The locked-world message has its own OK button. The game continues
    // hit-testing the Adventure tiles and footer behind this dialog.
    if (x == 507 && y == 558 && w == 306 && h == 156)
        t_dialogOK = true;
    if (x == 25 && y == 635 && w == 265 && h == 85)
    {
        b = { 45, 266, 654, 707 };
        return true;
    }
    if (handlerVtable == kSpatialButtonVtable && MainMenuButtonBounds(x, y, w, h, b)) return true;

    // Level thumbnails already use screen pixels. Adjacent rows overlap by a
    // few pixels, which otherwise triggers the 1080p correction on some tiles.
    if (w == 109 && h == 90 && SLoad32(r - 112) == 0x820D8D90) return false;

    // Victory's Retry and Next regions are offset from the visible buttons.
    // Use the same screen-space bounds for entry and retention, even after the
    // board stops updating. The glow expands beyond the resting button art.
    if (w == 140 && h == 62 && y == 617 && (x == 493 || x == 899))
    {
        b = x == 493 ? Bounds{ 445, 665, 627, 679 } : Bounds{ 809, 1028, 627, 679 };
        return true;
    }

    // The in-level results pills are about 190x42, with a standalone 140x62
    // region at the center. Recover the visible ends and trim the vertical padding.
    if (w == 140 && h == 62 && MouseGameplayActive())
    {
        float cx = x + w * 0.5f, cy = y + h * 0.5f;
        b = { cx - 95, cx + 95, cy - 21, cy + 21 };
        return true;
    }
    return DrawnBounds(r, b) && OverlapsSibling(node, r);
}

PPC_FUNC_IMPL(__imp__sub_8225C560);
PPC_FUNC(sub_8225C560)
{
    uint32_t r = ctx.r3.u32;
    float x = float(ctx.f1.f64), y = float(ctx.f2.f64);
    // The tree's two tests: a child of the hovered node (r27) or the hovered node itself (r26).
    uint32_t node = ctx.lr == 0x8225CA28 ? ctx.r27.u32 : ctx.lr == 0x8225CA68 ? ctx.r26.u32 : 0;
    Bounds b;
    if (node && GetInputSettings().mouseAim && SLoad32(r) == kRectSpatialVtable && RegionOfNode(node) == r &&
        ButtonBounds(node, r, b))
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
    if (vt != kSpatialButtonVtable && vt != 0x820DE714 /* SpatialSliderDeviceAdapter */ &&
        vt != kSpatialRegionVtable)
        return false;
    uint32_t r = SLoad32(handler + 4);
    if (!r || SLoad32(r) != kRectSpatialVtable) return false;
    float w = SLoadF(r + 12), h = SLoadF(r + 16);
    return w > 0 && h > 0 && w * h < 0.4f * 1280.0f * 720.0f;
}

// Is a target under the pointer, per the live spatial trees?
static bool TargetHovered()
{
    for (int i = 0; i < g_treeCount; i++)
        if (SLoad32(g_trees[i]) == kSpatialTreeVtable && IsTarget(SLoad32(g_trees[i] + 24))) return true;
    return false;
}

// Does any live tree hold a button, including when the pointer is over empty menu space?
static bool AnyTargets()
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
            if (IsTarget(n)) return true;
            for (uint32_t c = SLoad32(n + 4); c && sp < 64; c = SLoad32(c + 8)) stack[sp++] = c;
        }
    }
    return false;
}

static bool TitlePlayHovered()
{
    for (int i = 0; i < g_treeCount; i++)
    {
        if (SLoad32(g_trees[i]) != kSpatialTreeVtable) continue;
        uint32_t node = SLoad32(g_trees[i] + 24);
        if (!IsTarget(node)) continue;
        if (IsTitlePlayRegion(RegionOfNode(node))) return true;
    }
    return false;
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
    uint32_t widget = g_mainWidget.load();
    static uint64_t sentMove = 0, sentPresses = 0, sentReleases = 0;
    static bool pointerClick = false;   // the click in progress went to the menu as a pointer press
    static int sentX = -1, sentY = -1;  // where the game last saw the pointer
    static bool wasAiming = false;
    static uint64_t lastProbeTime = 0, transitionUntil = 0;
    static uint64_t nextStep = 0, adventureUntil = 0;
    static uint64_t stepMove = 0;
    static uint64_t waitingPress = 0;
    static float waitingX = 0, waitingY = 0;
    uint64_t moves = g_moves.load(), presses = g_leftPresses.load(), releases = g_leftReleases.load();
    static uint64_t lastCancel = 0;
    auto cancel = g_cancelGeneration.load();
    if (lastCancel != cancel || !GetInputSettings().mouseAim || OverlayOpen())
    {
        lastCancel = cancel;
        sentPresses = presses;
        sentReleases = releases;
        pointerClick = false;
        transitionUntil = waitingPress = 0;
        g_clickAsA = g_clickTap = g_duelDragActive = g_helpBackHovered = false;
        g_menuDirection = 0;
        g_mpLobbyHoverCard = -1;
        AreaNavUpdateHover(640.0f, 360.0f, false);
        std::lock_guard lock(g_lobbyHoverLock);
        g_lobbyHoverActive = false;
        return;
    }
    float px = g_x.load(), py = g_y.load();
    uint64_t now = peggle2::plat::TickMs();
    bool duelLiveProbe = MouseDuelSessionActive() && widget && !MultiplayerLobbyMainView() && !MultiplayerDuelSettingsView();
    bool aiming = Aiming() && !g_menuTargets.load(std::memory_order_relaxed);
    bool pressPending = presses != sentPresses;
    if (aiming || !widget || now >= transitionUntil) transitionUntil = 0;
    // A queued menu click must never turn into a shot or a generic A press.
    if (waitingPress && waitingPress == presses && !transitionUntil)
    {
        sentPresses = presses;
        pressPending = false;
        waitingPress = 0;
    }
    if (waitingPress && waitingPress == presses)
    {
        px = waitingX;
        py = waitingY;
    }
    else waitingPress = 0;
    if ((aiming && !duelLiveProbe) || !widget)
    {
        g_helpBackHovered = false;
        g_menuTargets = false;
    }
    else if (!MouseGameplayActive() || g_menuTargets.load())
    {
        if (!t_howToPlay && !t_adventure && !AreaNavActive()) g_wheelDelta.store(0, std::memory_order_relaxed);
        g_wheelMode.store(false, std::memory_order_relaxed);
    }

    bool areaNav = !aiming && widget && AreaNavActive();
    AreaNavUpdateHover(px, py, areaNav && MouseAimOwnsAim());
    bool suppressAreaHover = areaNav && AreaNavSuppressHover(moves);

    bool mpLobby = !aiming && widget && MultiplayerLobbyMainView() && !OverlayOpen();
    bool duelSettings = !aiming && widget && MultiplayerDuelSettingsView() && !OverlayOpen();
    if (duelSettings && g_duelDragActive.load(std::memory_order_relaxed))
        g_duelDragX.store(px, std::memory_order_relaxed);
    if (mpLobby && g_lobbyReadySince.load(std::memory_order_relaxed) && MouseAimOwnsAim())
    {
        LobbyHit hit = HitTestMultiplayerLobby(px, py);
        // Character cards already show P1's native blue selection glow while browsing;
        // only draw the subtle hover rim on cards when P1 is locked, or on buttons.
        bool showRim = (hit.kind != LobbyHitKind::None) &&
                       (hit.kind != LobbyHitKind::Card || g_lobbyLocked.load(std::memory_order_relaxed));
        {
            std::lock_guard<std::mutex> lk(g_lobbyHoverLock);
            g_lobbyHoverActive = showRim;
            g_lobbyHoverLightFill = (hit.kind == LobbyHitKind::Back || hit.kind == LobbyHitKind::Costume);
            g_lobbyHoverRect = hit.rect;
        }
        int prevCard = g_mpLobbyHoverCard.exchange(hit.kind == LobbyHitKind::Card ? hit.cardIdx : -1,
                                                   std::memory_order_relaxed);
        if (hit.kind == LobbyHitKind::Card && (moves != sentMove || prevCard != hit.cardIdx))
            g_mpLobbyHoverMove.store(moves, std::memory_order_relaxed);
    }
    else if (duelSettings && MouseAimOwnsAim())
    {
        DuelSettingsHit hit = HitTestDuelSettings(px, py);
        // Sliders and arrows already have native feedback.
        bool showRim = hit.kind == DuelSettingsHitKind::Back || hit.kind == DuelSettingsHitKind::LevelSlot;
        {
            std::lock_guard<std::mutex> lk(g_lobbyHoverLock);
            g_lobbyHoverActive = showRim;
            g_lobbyHoverLightFill = (hit.kind == DuelSettingsHitKind::Back);
            g_lobbyHoverRect = hit.rect;
        }
        g_mpLobbyHoverCard.store(-1, std::memory_order_relaxed);
        int hoverSlider = HitTestDuelSliderRow(px, py);
        bool hoverCarousel = hit.kind == DuelSettingsHitKind::LevelSlot ||
                             hit.kind == DuelSettingsHitKind::ArrowLeft ||
                             hit.kind == DuelSettingsHitKind::ArrowRight;
        int prevSlider = g_duelHoverSlider.exchange(hoverSlider, std::memory_order_relaxed);
        bool prevCarousel = g_duelHoverCarousel.exchange(hoverCarousel, std::memory_order_relaxed);
        if ((hoverSlider >= 0 || hoverCarousel) &&
            (moves != sentMove || prevSlider != hoverSlider || prevCarousel != hoverCarousel))
            g_duelHoverMove.store(moves ? moves : 1, std::memory_order_relaxed);
    }
    else
    {
        {
            std::lock_guard<std::mutex> lk(g_lobbyHoverLock);
            g_lobbyHoverActive = false;
            g_lobbyHoverLightFill = false;
        }
        g_mpLobbyHoverCard.store(-1, std::memory_order_relaxed);
    }

    // Recheck when the pointer is still so a newly opened or animated menu can
    // highlight the button underneath it. A pending click always refreshes hover first.
    // In Local Duel, the board stays live behind the Pause Menu, so keep probing for menu targets.
    constexpr uint64_t kHoverRefreshMs = 32;
    bool needProbe = widget && (!aiming || duelLiveProbe) &&
                     (moves != sentMove || wasAiming || pressPending || transitionUntil ||
                      now - lastProbeTime >= kHoverRefreshMs);
    sentMove = moves;
    wasAiming = aiming;
    if (needProbe)
    {
        sentX = int(std::lround(px));
        sentY = int(std::lround(py));
        // When a controller/keyboard owns navigation (or the cursor is parked/hidden),
        // move the spatial hover probe off-screen so an invisible pointer never leaves
        // a second menu button highlighted alongside the controller selection.
        if (!MouseAimOwnsAim() && !pressPending && !pointerClick)
        {
            sentX = -100;
            sentY = -100;
        }
        // A stationary mouse must not reselect tiles sliding underneath it.
        else if ((t_adventure || areaNav) && !pressPending && !pointerClick &&
                 ((now < nextStep && moves == stepMove) || suppressAreaHover))
        {
            sentX = 640;
            sentY = 180;
        }
        else if (areaNav && AreaNavPointerOverUi(px, py))
        {
            sentX = 640;
            sentY = 180;
        }
        t_settingsMenu = t_howToPlay = t_adventure = t_dialogOK = false;
        g_treeCount = 0;   // collected again by this move
        CallWidget(ctx, base, sub_8226C4A8, widget, sentX, sentY, 0);
        g_helpBackHovered = t_howToPlay && InBackButton(sentX, sentY);
        g_menuTargets = t_settingsMenu || t_howToPlay || MultiplayerLobbyMainView() || MultiplayerDuelSettingsView() || TargetHovered() || AnyTargets();
        if (g_menuTargets.load(std::memory_order_relaxed)) aiming = false;
        lastProbeTime = now;
    }

    static int scroll = 0;
    bool adventure = !aiming && widget && t_adventure && !t_settingsMenu && !t_howToPlay;
    // The guest removes the spatial tree for about 450 ms when changing
    // worlds, but keeps it live when changing between Levels and Trials.
    // Remember the screen across that gap, including controller-driven slides.
    if (adventure || areaNav) adventureUntil = now + 900;
    else if (aiming || !widget || g_menuTargets.load()) { adventureUntil = nextStep = 0; g_menuDirection = 0; }
    if (areaNav && !t_dialogOK && !OverlayOpen() && MouseAimOwnsAim() &&
        !pointerClick && !g_rightButton && !pressPending)
    {
        int delta = g_wheelDelta.exchange(0);
        AreaNavConsumeWheel(delta);
        scroll = 0;
    }
    else if (adventure && !t_dialogOK && !OverlayOpen() && MouseAimOwnsAim() &&
             !pointerClick && !g_rightButton && !pressPending)
    {
        int delta = g_wheelDelta.exchange(0);
        if ((delta > 0 && scroll < 0) || (delta < 0 && scroll > 0)) scroll = 0;
        scroll = std::clamp(scroll + delta, -WHEEL_DELTA, WHEEL_DELTA);
        // Accumulate partial notches, but queue at most one step during a slide.
        if (!g_menuDirection.load() && now >= nextStep && std::abs(scroll) >= WHEEL_DELTA)
        {
            g_menuDirection = scroll > 0 ? -1 : 1;
            scroll = 0;
            nextStep = now + 650;
            stepMove = moves;
        }
    }
    else
    {
        scroll = 0;
        if (adventure || areaNav) g_wheelDelta.exchange(0);
    }
    if (pressPending)
    {
        // Quick-jump bar pills and < / > buttons work immediately (even mid-slide).
        if (areaNav && !t_dialogOK && !OverlayOpen() && AreaNavTryClick(px, py))
        {
            sentPresses = presses;
            waitingPress = 0;
            transitionUntil = 0;
            Log("[mouse] click at %.0f,%.0f: area quick-jump", px, py);
            return;
        }
        // A click on a moving world belongs to neither the old selection
        // nor the next world. Never replay it or fall through to generic A.
        if (!adventure && now < adventureUntil)
        {
            sentPresses = presses;
            waitingPress = 0;
            Log("[mouse] click at %.0f,%.0f: ignored during world slide", px, py);
            return;
        }
        // During a menu slide there can be no live tree. Hold a quick follow-up
        // click at its original position until the new screen accepts input.
        if (transitionUntil && !g_menuTargets.load())
        {
            waitingPress = presses;
            waitingX = px;
            waitingY = py;
            return;
        }
        if (waitingPress) lastProbeTime = 0;
        waitingPress = 0;
        transitionUntil = 0;
        sentPresses = presses;
        if (!aiming && widget && MultiplayerLobbyMainView())
        {
            TryClickMultiplayerLobby(px, py);
            return;
        }
        if (!aiming && widget && MultiplayerDuelSettingsView())
        {
            TryClickDuelSettings(px, py);
            return;
        }
        if ((adventure || MouseMultiplayerLobbyOpen()) && t_dialogOK)
        {
            // Send only A to the modal. Never dispatch a pointer press to
            // the second live tree beneath it, including the Back button.
            if ((adventure && InBackButton(px, py)) || (px >= 535 && px <= 745 && py >= 592 && py <= 665))
                g_clickTap = true;
            return;
        }
        if (!aiming && widget && (t_settingsMenu || t_howToPlay))
        {
            pointerClick = true;
            CallWidget(ctx, base, sub_8226C348, widget, sentX, sentY, 1);
            return;
        }
        // Aiming and screens without pointer targets use A. Menu clicks activate the
        // hovered button or are ignored if the pointer is over empty space.
        bool menu = !aiming && widget;
        // The title screen's Play (region 484, 588, 314 x 91) takes A: a pointer press there has
        // no controller behind it and the title asks to sign in.
        bool titlePlay = menu && TitlePlayHovered();
        pointerClick = menu && !titlePlay && TargetHovered();
        bool swallow = menu && !titlePlay && !pointerClick && (adventure || g_menuTargets.load());
        Log("[mouse] click at %.0f,%.0f: %s", px, py,
            pointerClick ? "pointer press" : swallow ? "ignored (no button there)" : "A");
        if (pointerClick) CallWidget(ctx, base, sub_8226C348, widget, sentX, sentY, 1);
        else if (!swallow) { g_clickAsA = true; g_clickTap = true; }
    }
    // A quick tap can queue both edges before the same guest update. Give the
    // menu one update to process its pressed state before delivering MouseUp.
    if (releases != sentReleases && !(pressPending && pointerClick))
    {
        sentReleases = releases;
        g_duelDragActive.store(false, std::memory_order_release);
        g_duelDragSlider.store(-1, std::memory_order_relaxed);
        if (pointerClick && widget)
        {
            CallWidget(ctx, base, sub_8226C3F8, widget, sentX, sentY, 1);
            g_treeCount = 0;   // the activated button may have destroyed/unloaded the current screen
            lastProbeTime = 0;
            transitionUntil = now + 900;   // upper bound for a menu slide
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
    uint64_t now = peggle2::plat::TickMs();
    if (now - g_launcherTime.load() > 250) g_menuTargets = false;   // back in play
    g_launcherTime = now;
    __imp__sub_82155858(ctx, base);
}

bool MouseGameplayActive() { return peggle2::plat::TickMs() - g_launcherTime.load() < 250; }
bool MouseMenuTargetsActive() { return g_menuTargets.load(std::memory_order_relaxed); }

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
    bool moving = GetInputSettings().mouseAim && Aiming() && MouseAimOwnsAim() && peggle2::plat::TickMs() - g_mouseTime.load() < 150;
    if (moving) { Store8(self + 8, 1); forced = self; }
    else if (forced == self) { Store8(self + 8, 0); forced = 0; }
    __imp__sub_8229C100(ctx, base);
}

// Only an applied change in aim can finish a precision lesson. A menu
// scroll or a canceled wheel delta never counts, even after an idle period.
static void CheckWheelLesson(uint32_t self, bool slow)
{
    struct Listener { uint32_t self = 0; bool slow = false; uint64_t baseline = 0; };
    static Listener active;
    if (!self || active.self != self || active.slow != slow)
        active = {self, slow, g_appliedNudges};
    if (!self || active.baseline == g_appliedNudges) return;
    active.baseline = g_appliedNudges;
    if (!GetInputSettings().mouseAim || !MouseAimOwnsAim()) return;
    if (slow)
    {
        const auto& cfg = GetInputSettings();
        for (int col = 0; col < 2; ++col)
        {
            if (!(cfg.p1Inputs & (kInputKeyboard1 << col))) continue;
            for (int row : {22, 23})
            {
                const int vk = cfg.keys[row][col];
                if (vk && std::find(std::begin(cfg.shortcuts), std::end(cfg.shortcuts), vk) == std::end(cfg.shortcuts))
                    return;
            }
        }
    }
    Store8(self + 4, 1);
}

PPC_FUNC_IMPL(__imp__sub_8229C468);
PPC_FUNC(sub_8229C468)
{
    CheckWheelLesson(ctx.r3.u32, false);
    __imp__sub_8229C468(ctx, base);
}

// The slow-aim listener normally requires left/right input while a trigger is held.
PPC_FUNC_IMPL(__imp__sub_8229C320);
PPC_FUNC(sub_8229C320)
{
    CheckWheelLesson(ctx.r3.u32, true);
    __imp__sub_8229C320(ctx, base);
}

bool MouseCursorHiddenForGameplay()
{
    if (!GetInputSettings().hideCursorInGameplay) return false;
    return peggle2::plat::TickMs() - g_launcherTime.load() < 250 && !g_menuTargets.load();
}

// TurnManager::TickTurn (0x82253C70): runs every frame during gameplay.
// +36..+40 = std::vector<Player*>, +56 = active player index (0 = P1, 1 = P2).
PPC_FUNC_IMPL(__imp__sub_82253C70);
PPC_FUNC(sub_82253C70)
{
    uint32_t self = ctx.r3.u32;
    if (self)
    {
        uint32_t begin = SLoad32(self + 36);
        uint32_t end = SLoad32(self + 40);
        uint32_t count = (end > begin) ? (end - begin) / 4 : 0;
        uint32_t idx = SLoad32(self + 56);
        if (MouseDuelSessionActive() && idx < count && idx < 2 && int(idx) != g_activeTurnPlayer.load())
        {
            // A held press must not carry over to the next player's turn.
            g_clickTap = g_clickAsA = false;
            g_rightTapped = g_rightButton = false;
            g_wheelMode = false;
            g_wheelDelta = 0;
            g_activeTurnPlayer.store(int(idx));
            Log("[input] Local Duel turn P%u", idx + 1);
        }
    }
    __imp__sub_82253C70(ctx, base);
}

// The shared "return 0" function: also the local input source's absolute-aim query.
PPC_FUNC_IMPL(__imp__sub_823C2A78);
PPC_FUNC(sub_823C2A78)
{
    if (ctx.lr == kAbsoluteAimReturn)
    {
        uint32_t shooter = Load32(ctx.r31.u32 + 204);   // r31 = the aim controller (0x8223BD24)
        // Keep moving the cannon with the mouse once a ball has been loaded into the shooter
        // (shooter+1528 != 0, which stays clear during intro fly-ins/dialogue and stays populated
        // during ball flight so you can pre-aim the next shot), unless a menu overlay is up over
        // the board. Do not gate on aim dots (+1800..+1804), since "No Aimer" trials set
        // aimerLengthMultiplier (+140) to 0 and leave the dot vector empty. Only treat the player
        // as actively "aiming" (suppressing menu probes and firing on click) when the launcher is
        // in STATE_LOADED (shooter+528 == 3), so Try Again / Results overlays remain clickable.
        bool hasBall = shooter && Load32(shooter + 1528) != 0;
        bool readyToFire = hasBall && Load32(shooter + 528) == 3;
        int activePlayer = MouseDuelSessionActive() ? g_activeTurnPlayer.load(std::memory_order_relaxed) : 0;
        uint32_t activeMask = (activePlayer == 1) ? GetInputSettings().p2Inputs : GetInputSettings().p1Inputs;
        bool activeHasMouse = (activeMask & kInputMouse) != 0;
        bool menuUp = g_menuTargets.load(std::memory_order_relaxed);
        if (readyToFire && activeHasMouse && !menuUp) g_aimQueryTime = peggle2::plat::TickMs();
        if (activeHasMouse && hasBall && !menuUp && MouseAimOwnsAim())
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
                    const double before = g_wheelAngle;
                    g_wheelAngle = std::clamp(g_wheelAngle - (double(wheel) / 120.0) * kWheelStepRad, lo, hi);
                    if (readyToFire && g_wheelAngle != before) ++g_appliedNudges;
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
                    t = SolveAngle(tx - px, ty - py, GetInputSettings().mouseAimTrajectory);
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
