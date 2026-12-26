// Two guest pads with independently assigned keyboard columns, mouse and host controllers.
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "mouse_aim.h"
#include "area_nav.h"
#include "button_prompts.h"
#include "settings_overlay.h"
bool IntroSkipPressingA();   // skip_intro.cpp

#include <algorithm>
#include <cmath>

#include <cstdlib>
#include <mutex>

#ifdef _WIN32
#include <xinput.h>
#define SDL_MAIN_HANDLED
#endif
#include <SDL.h>
#include <fstream>
#include <vector>
#include <array>
#include <utility>

namespace
{

    // A quick tap belongs to each player independently, regardless of guest poll order.
    std::atomic<bool> g_keys[256]{}, g_tapped[2][256]{};
    void ClearTaps(int player)
    {
        for (auto& t : g_tapped[player]) t.store(false, std::memory_order_relaxed);
    }
    // Larger magnitude wins per axis, so keyboard and controller can be used together.
    int16_t MergeAxis(int16_t a, int16_t b) { return std::abs(int(a)) >= std::abs(int(b)) ? a : b; }

    int16_t Invert(int16_t v) { return v == -32768 ? int16_t(32767) : int16_t(-v); }

    // Radial deadzone on one stick: inside it reads as centred, outside it is rescaled so the
    // stick still reaches full travel.
    void ApplyDeadzone(int16_t& x, int16_t& y, int percent)
    {
        if (percent <= 0) return;
        double fx = x / 32767.0, fy = y / 32767.0, m = std::sqrt(fx * fx + fy * fy), dz = percent / 100.0;
        if (m <= dz) { x = y = 0; return; }
        double k = std::min(1.0, (m - dz) / (1.0 - dz)) / m;
        x = int16_t(std::clamp(fx * k * 32767.0, -32768.0, 32767.0));
        y = int16_t(std::clamp(fy * k * 32767.0, -32768.0, 32767.0));
    }

    std::atomic<bool> g_p2Notified{false};

    void UpdateP2SigninNotification(bool p2Connected)
    {
        bool prev = g_p2Notified.exchange(p2Connected, std::memory_order_acq_rel);
        if (prev != p2Connected)
        {
            if (!p2Connected) ClearTaps(1);
            Log("[input] Player 2 controller %s", p2Connected ? "connected" : "disconnected");
            NotifyPlayer2SigninChanged(p2Connected);
        }
    }

    // SDL handles and event state belong to the window thread. Guest readers
    // only see complete samples, including the instance, label and controller family.
    struct HostPad
    {
        SDL_JoystickID id = -1;
        PromptDevice family = PromptDevice::Xbox;
        std::string name;
        XINPUT_GAMEPAD state{};
        uint16_t taps = 0;
        int tapOwner = -1;
        uint32_t rumble = 0;
        bool rumbleDirty = false;
    };
    std::mutex g_padLock;
    HostPad g_pads[2];
    SDL_GameController* g_sdlPads[2]{};
    SDL_JoystickID g_sdlPadIds[2]{-1, -1};
    uint16_t g_frameTaps[2]{};
    bool g_rescan = true, g_focused = true;
    int g_overlayPad = -1;

    constexpr uint16_t kButtons[] = {
        XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
        XINPUT_GAMEPAD_BACK, 0, XINPUT_GAMEPAD_START,
        XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
        XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER,
        XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN,
        XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT
    };
    static_assert(SDL_CONTROLLER_BUTTON_DPAD_RIGHT + 1 == std::size(kButtons));

    PromptDevice Family(SDL_GameController* controller)
    {
#if SDL_VERSION_ATLEAST(2, 0, 12)
        switch (SDL_GameControllerGetType(controller))
        {
        case SDL_CONTROLLER_TYPE_PS3:
        case SDL_CONTROLLER_TYPE_PS4:
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLER_TYPE_PS5:
#endif
            return PromptDevice::PlayStation;
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
#endif
            return PromptDevice::Switch;
        default: break;
        }
#endif
        return PromptDevice::Xbox;
    }

    // Device indices change on hotplug. Keep the live instance ID and remember
    // the preferred slot across launches without writing raw serial numbers.
    uint64_t ControllerKey(SDL_GameController* pad)
    {
        auto guid = SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(pad));
        uint64_t key = 14695981039346656037ull;
        auto add = [&](uint8_t b) { key = (key ^ b) * 1099511628211ull; };
        for (auto b : guid.data) add(b);
#if SDL_VERSION_ATLEAST(2, 0, 14)
        if (auto serial = SDL_GameControllerGetSerial(pad))
            while (*serial) add(uint8_t(*serial++));
#endif
        return key;
    }

    int16_t ScaleAxis(int16_t v, bool invertY)
    {
        if (!invertY) return v;
        return v == -32768 ? int16_t(32767) : int16_t(-v);
    }

    void RefreshHostSlots()
    {
        UpdateP2SigninNotification(IsPlayer2Connected());
    }

    void MergeKeyboardColumn(XINPUT_GAMEPAD& pad, const InputSettings& set, int col, const bool* tapped)
    {
        int axis[7] = {};
        for (int i = 0; i < kKeyControlCount; i++)
        {
            const KeyControl& c = kKeyControls[i];
            int vk = set.keys[i][col];
            if (vk <= 0 || vk >= 256 || !(tapped[vk] || g_keys[vk].load(std::memory_order_relaxed))) continue;
            if (c.button) pad.wButtons |= c.button;
            else axis[c.axis] += c.dir;
        }
        auto full = [](int d) { return int16_t(d > 0 ? 32767 : d < 0 ? -32767 : 0); };
        pad.sThumbLX = MergeAxis(pad.sThumbLX, full(axis[1]));
        pad.sThumbLY = MergeAxis(pad.sThumbLY, full(axis[2]));
        pad.sThumbRX = MergeAxis(pad.sThumbRX, full(axis[3]));
        pad.sThumbRY = MergeAxis(pad.sThumbRY, full(axis[4]));
        if (axis[5] > 0) pad.bLeftTrigger = 255;
        if (axis[6] > 0) pad.bRightTrigger = 255;
    }

    void ApplyPadSettings(XINPUT_GAMEPAD& pad, const InputSettings& set);

    void MergeHostPadForMask(XINPUT_GAMEPAD& pad, uint32_t mask, const InputSettings& set, int player)
    {
        {
            std::lock_guard lock(g_padLock);
            for (int i = 0; i < 2; ++i)
            {
                auto& host = g_pads[i];
                if (!(mask & (kInputController1 << i)) || host.id < 0) continue;
                XINPUT_GAMEPAD c = host.state;
                if (!OverlayOpen() && host.tapOwner == player) c.wButtons |= std::exchange(host.taps, uint16_t(0));
                ApplyPadSettings(c, set);
                pad.wButtons |= c.wButtons;
                pad.sThumbLX = MergeAxis(pad.sThumbLX, c.sThumbLX);
                pad.sThumbLY = MergeAxis(pad.sThumbLY, c.sThumbLY);
                pad.sThumbRX = MergeAxis(pad.sThumbRX, c.sThumbRX);
                pad.sThumbRY = MergeAxis(pad.sThumbRY, c.sThumbRY);
                pad.bLeftTrigger = std::max(pad.bLeftTrigger, c.bLeftTrigger);
                pad.bRightTrigger = std::max(pad.bRightTrigger, c.bRightTrigger);
            }
        }
        bool tapped[256]{};
        for (int i = 0; i < 256; ++i)
            if (g_tapped[player][i].load(std::memory_order_relaxed))
                tapped[i] = g_tapped[player][i].exchange(false, std::memory_order_relaxed);
        if (mask & kInputKeyboard1) MergeKeyboardColumn(pad, set, 0, tapped);
        if (mask & kInputKeyboard2) MergeKeyboardColumn(pad, set, 1, tapped);
    }

    void ApplyPadSettings(XINPUT_GAMEPAD& pad, const InputSettings& set)
    {
        uint16_t host = pad.wButtons, mapped = 0;
        for (int i = 0; i < 16; i++) if (host & set.buttonMap[i]) mapped |= uint16_t(1u << i);
        pad.wButtons = mapped;
        ApplyDeadzone(pad.sThumbLX, pad.sThumbLY, set.deadzone);
        ApplyDeadzone(pad.sThumbRX, pad.sThumbRY, set.deadzone);
        if (set.invertLX) pad.sThumbLX = Invert(pad.sThumbLX);
        if (set.invertLY) pad.sThumbLY = Invert(pad.sThumbLY);
        if (set.invertRX) pad.sThumbRX = Invert(pad.sThumbRX);
        if (set.invertRY) pad.sThumbRY = Invert(pad.sThumbRY);
    }

    XINPUT_GAMEPAD ReadHostPadP1()
    {
        RefreshHostSlots();
        XINPUT_GAMEPAD pad{};
        const InputSettings& set = GetInputSettings();
        MergeHostPadForMask(pad, set.p1Inputs, set, 0);
        return pad;
    }

    constexpr uint32_t X_ERROR_DEVICE_NOT_CONNECTED = 0x48F;
    std::atomic<uint32_t> g_packet[2]{ { 0 }, { 0 } };

    // Debug aid for shader capture: with PEGGLE2_AUTOPRESS set, pulse A and Start alternately
    // (pressed 150 ms out of every 1.5 s) so the game advances past the intro and through menus
    // without a controller. Returns the buttons held right now.
    uint16_t AutoPressButtons(XINPUT_GAMEPAD& pad)
    {
        static const bool enabled = getenv("PEGGLE2_AUTOPRESS") != nullptr;
        if (!enabled)
            return 0;
        static const auto start = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        // Fresh profiles require stick motion to finish the aiming tutorial.
        // Sweep so the game sees motion every tick.
        static const bool aim = getenv("PEGGLE2_TEST_AIM") != nullptr;
        if (aim && ms >= 38000)
        {
            const double angle = 0.95 * std::sin(ms * 0.003);
            pad.sThumbLX = int16_t(32000 * std::sin(angle));
            pad.sThumbLY = int16_t(-32000 * std::cos(angle));
        }
        if (ms % 1500 >= 150)
            return 0;
        static const bool onlyA = getenv("PEGGLE2_AUTOPRESS")[0] == 'a' || getenv("PEGGLE2_AUTOPRESS")[0] == 'A';
        if (onlyA) return 0x1000;   // PEGGLE2_AUTOPRESS=A: only A (fires shots without pausing)
        return ((ms / 1500) % 2) ? 0x0010 /* START */ : 0x1000 /* A */;
    }

    // X_INPUT_GAMEPAD: u16 buttons, u8 leftTrigger, u8 rightTrigger, s16 lx, ly, rx, ry
    void WritePad(int guestUser, uint32_t pad, const XINPUT_GAMEPAD& p)
    {
        // The packet number changes whenever the state does (titles use it to skip work).
        static std::mutex lock;
        static XINPUT_GAMEPAD last[2]{};
        {
            std::lock_guard<std::mutex> g(lock);
            if (memcmp(&p, &last[guestUser], sizeof(p)) != 0) { last[guestUser] = p; ++g_packet[guestUser]; }
        }
        Store16(pad + 0, p.wButtons);
        Store8(pad + 2, p.bLeftTrigger);
        Store8(pad + 3, p.bRightTrigger);
        Store16(pad + 4, uint16_t(p.sThumbLX));
        Store16(pad + 6, uint16_t(p.sThumbLY));
        Store16(pad + 8, uint16_t(p.sThumbRX));
        Store16(pad + 10, uint16_t(p.sThumbRY));
    }

    void ReadPadP1(uint32_t pad)
    {
        XINPUT_GAMEPAD p = ReadHostPadP1();
        p.wButtons |= AutoPressButtons(p);
        if (IntroSkipPressingA()) p.wButtons |= 0x1000;   // skip_intro (skip_intro.cpp)

        // Mouse: left click fires (A) while aiming (in menus it clicks, mouse_aim.cpp), right
        // click is B. Aiming with the stick, keys or D-pad hands the aim back
        // from the pointer (mouse_aim.cpp) until the mouse moves again.
        if ((GetInputSettings().p1Inputs & kInputMouse) && MouseInputPlayer() == 0)
        {
            if (MouseAimFireDown()) p.wButtons |= 0x1000;
            if (MouseAimSpeedUpDown()) p.wButtons |= 0x4000;
            if (MouseAimBackDown()) p.wButtons |= 0x2000;
        }
        if ((GetInputSettings().p1Inputs | GetInputSettings().p2Inputs) & kInputMouse)
            p.wButtons |= MouseLobbyPulseButtons(0);
        OverlayFilterPad(p);   // the F1 overlay has the input (settings_overlay.cpp)
        if (!OverlayOpen() && AreaNavFeedPad(p.wButtons, p.sThumbLX, p.sThumbLY))
        {
            p.wButtons &= uint16_t(~(XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER));
        }
        else if (int direction = MouseMenuDirection(); direction && !OverlayOpen())
            p.wButtons |= direction < 0 ? XINPUT_GAMEPAD_DPAD_LEFT : XINPUT_GAMEPAD_DPAD_RIGHT;

        WritePad(0, pad, p);
    }

    bool ReadPadP2(uint32_t pad)
    {
        RefreshHostSlots();
        if (!IsPlayer2Connected()) return false;
        const InputSettings& set = GetInputSettings();
        XINPUT_GAMEPAD p{};
        MergeHostPadForMask(p, set.p2Inputs, set, 1);
        if ((set.p2Inputs & kInputMouse) && MouseInputPlayer() == 1)
        {
            if (MouseAimFireDown()) p.wButtons |= 0x1000;
            if (MouseAimSpeedUpDown()) p.wButtons |= 0x4000;
            if (MouseAimBackDown()) p.wButtons |= 0x2000;
        }
        if (set.p2Inputs & kInputMouse) p.wButtons |= MouseLobbyPulseButtons(1);
        if (OverlayOpen()) p = {};   // keep P2 quiet while F1 settings overlay is open
        WritePad(1, pad, p);
        return true;
    }
}

bool IsHostControllerConnected(int hostIdx)
{
    std::lock_guard lock(g_padLock);
    return hostIdx >= 0 && hostIdx < 2 && g_pads[hostIdx].id >= 0;
}

std::string HostControllerName(int hostIdx)
{
    std::lock_guard lock(g_padLock);
    return hostIdx >= 0 && hostIdx < 2 ? g_pads[hostIdx].name : std::string{};
}

int HostControllerPromptDevice(int hostIdx)
{
    std::lock_guard lock(g_padLock);
    if (hostIdx < 0 || hostIdx > 1 || g_pads[hostIdx].id < 0) return -1;
    return int(g_pads[hostIdx].family);
}

bool ReadOverlayController(XINPUT_GAMEPAD& out, int& family)
{
    std::lock_guard lock(g_padLock);
    int i = g_overlayPad;
    if (i < 0 || g_pads[i].id < 0) i = g_pads[0].id >= 0 ? 0 : 1;
    if (g_pads[i].id < 0) return false;
    out = g_pads[i].state;
    if (g_pads[i].tapOwner == -1) out.wButtons |= std::exchange(g_pads[i].taps, uint16_t(0));
    family = int(g_pads[i].family);
    return true;
}

bool IsPlayer2Connected()
{
    if (!MouseDuelSessionActive()) return false;
    const auto& cfg = GetInputSettings();
    uint32_t m = cfg.p2Inputs;
    if ((m & kInputMouse) && cfg.mouseAim) return true;
    for (int col = 0; col < 2; ++col)
    {
        int key = cfg.keys[10][col]; // Confirm
        if ((m & (kInputKeyboard1 << col)) && key &&
            std::find(std::begin(cfg.shortcuts), std::end(cfg.shortcuts), key) == std::end(cfg.shortcuts))
            return true;
    }
    if (!cfg.buttonMap[12]) return false;
    if ((m & kInputController1) && IsHostControllerConnected(0)) return true;
    if ((m & kInputController2) && IsHostControllerConnected(1)) return true;
    return false;
}

void SetHostKey(int vk, bool down)
{
    if (vk < 0 || vk >= 256) return;
    g_keys[vk].store(down, std::memory_order_relaxed);
    if (down)
    {
        if (!OverlayOpen()) PromptNotifyKeyboardInput(vk);
        g_tapped[0][vk].store(true, std::memory_order_relaxed);
        if (MouseDuelSessionActive()) g_tapped[1][vk].store(true, std::memory_order_relaxed);
    }
}

void ClearHostKeys()
{
    for (auto& k : g_keys) k.store(false, std::memory_order_relaxed);
    ClearTaps(0);
    ClearTaps(1);
}

// u32 XamInputGetState(u32 userIndex, u32 flags, X_INPUT_STATE* state)
// X_INPUT_STATE: u32 packetNumber, X_INPUT_GAMEPAD gamepad
IMPORT(XamInputGetState)
{
    uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true)) Log("[input] first XamInputGetState(user %u, flags 0x%X)", user, ctx.r4.u32);
    if (user == 0 || user == 0xFF)
    {
        if (state)
        {
            ReadPadP1(state + 4);
            Store32(state, g_packet[0].load());
        }
        ctx.r3.u64 = 0;
        return;
    }
    if (user == 1)
    {
        if (state)
        {
            if (!ReadPadP2(state + 4)) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }
            Store32(state, g_packet[1].load());
        }
        else if (!IsPlayer2Connected())
        {
            ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
            return;
        }
        ctx.r3.u64 = 0;
        return;
    }
    ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
}

// u32 XamInputSetState(u32 userIndex, u32 flags, X_INPUT_VIBRATION*): rumble to the host
// controller. X_INPUT_VIBRATION: u16 left motor, u16 right motor.
IMPORT(XamInputSetState)
{
    uint32_t user = ctx.r3.u32, vib = ctx.r5.u32;
    int guestIdx = (user == 0 || user == 0xFF) ? 0 : (user == 1 ? 1 : -1);
    if (guestIdx < 0 || (guestIdx == 1 && !IsPlayer2Connected()))
    {
        ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    if (vib)
    {
        const auto& cfg = GetInputSettings();
        const uint32_t mask = guestIdx == 0 ? cfg.p1Inputs : cfg.p2Inputs;
        std::lock_guard lock(g_padLock);
        for (int i = 0; i < 2; ++i)
        {
            if (!(mask & (kInputController1 << i)) || g_pads[i].id < 0) continue;
            g_pads[i].rumble = (uint32_t(Load16(vib)) << 16) | Load16(vib + 2);
            g_pads[i].rumbleDirty = true;
        }
    }
    ctx.r3.u64 = 0;
}

// u32 XamInputGetCapabilities(u32 userIndex, u32 flags, X_INPUT_CAPABILITIES* caps)
// X_INPUT_CAPABILITIES: u8 type, u8 subType, u16 flags, X_INPUT_GAMEPAD gamepad, X_INPUT_VIBRATION vibration
IMPORT(XamInputGetCapabilities)
{
    uint32_t user = ctx.r3.u32, caps = ctx.r5.u32;
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true)) Log("[input] first XamInputGetCapabilities(user %u, flags 0x%X)", user, ctx.r4.u32);
    if (user == 1) RefreshHostSlots();
    if (user != 0 && user != 0xFF && !(user == 1 && IsPlayer2Connected()))
    {
        ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
        return;
    }
    if (caps)
    {
        memset(GuestPtr(caps), 0, 0x14);
        Store8(caps + 0, 0x01);         // XINPUT_DEVTYPE_GAMEPAD
        Store8(caps + 1, 0x01);         // XINPUT_DEVSUBTYPE_GAMEPAD
        Store16(caps + 4, 0xFFFF);      // all buttons supported
        Store8(caps + 6, 0xFF);
        Store8(caps + 7, 0xFF);
        Store16(caps + 8, 0xFFFF); Store16(caps + 10, 0xFFFF); Store16(caps + 12, 0xFFFF); Store16(caps + 14, 0xFFFF);
    }
    ctx.r3.u64 = 0;
}

// Both render loops forward SDL button edges, including taps shorter than one frame.
void HostControllerEvent(const void* event)
{
    const auto& ev = *static_cast<const SDL_Event*>(event);
    if (ev.type == SDL_CONTROLLERDEVICEADDED || ev.type == SDL_CONTROLLERDEVICEREMOVED ||
        ev.type == SDL_CONTROLLERDEVICEREMAPPED) g_rescan = true;
    if (!g_focused || ev.type != SDL_CONTROLLERBUTTONDOWN || ev.cbutton.button >= std::size(kButtons)) return;
    for (int i = 0; i < 2; ++i)
        if (ev.cbutton.which == g_sdlPadIds[i]) g_frameTaps[i] |= kButtons[ev.cbutton.button];
}

void HostControllerFocus(bool focused)
{
    g_focused = focused;
    if (focused) return;
    std::lock_guard lock(g_padLock);
    for (int i = 0; i < 2; ++i)
    {
        g_frameTaps[i] = g_pads[i].taps = 0;
        g_pads[i].state = {};
        g_pads[i].rumble = 0;
        g_pads[i].rumbleDirty = true;
    }
}

#ifdef _WIN32
void InitWinControllers()
{
    SDL_SetMainReady();
    SDL_SetHint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "0");
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0)
        Log("[input] SDL controller initialization failed: %s", SDL_GetError());
}
#endif

void UpdateHostSdlController()
{
    if (!(SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER)) return;
#ifdef _WIN32
    SDL_Event event;
    while (SDL_PollEvent(&event)) HostControllerEvent(&event);
#endif
    static uint64_t nextScan = 0;
    static std::vector<SDL_JoystickID> previous;
    static bool retry = false;
    static uint32_t lastAssignments = 0;
    bool detached = false;
    for (auto pad : g_sdlPads)
        if (pad && !SDL_GameControllerGetAttached(pad)) detached = true;

    const auto& settings = GetInputSettings();
    const uint32_t assignments = (settings.p1Inputs | settings.p2Inputs) & (kInputController1 | kInputController2);
    if (g_rescan || detached || assignments != lastAssignments || peggle2::plat::TickMs() >= nextScan)
    {
        nextScan = peggle2::plat::TickMs() + 1000;
        std::vector<SDL_JoystickID> devices;
        int n = SDL_NumJoysticks();
        for (int i = 0; i < n; ++i)
            devices.push_back(SDL_IsGameController(i) ? SDL_JoystickGetDeviceInstanceID(i) : -1);

        if (n >= 0 && (g_rescan || retry || detached || devices != previous || assignments != lastAssignments))
        {
            static const auto path = peggle2::plat::DataDir() / "controller_slots.txt";
            static uint64_t preferred[2]{};
            static bool loaded = false;
            if (!loaded)
            {
                loaded = true;
                std::ifstream(path) >> preferred[0] >> preferred[1];
            }
            struct Candidate { SDL_GameController* pad; SDL_JoystickID id; int index; uint64_t key; };
            std::vector<Candidate> pads;
            g_rescan = retry = false;
            for (int i = 0; i < n; ++i)
            {
                auto id = devices[i];
                if (id < 0) continue;
                // SDL opens are reference counted. Acquire before releasing the old pair.
                if (auto pad = SDL_GameControllerOpen(i))
                    pads.push_back({pad, id, i, ControllerKey(pad)});
                else retry = true;
            }
            previous = std::move(devices);
            lastAssignments = assignments;

            // Preserve every live assignment first. A returning preferred pad
            // must never displace a controller that is already playing.
            Candidate* selected[2]{};
            for (int pass = 0; pass < 3; ++pass)
            {
                for (int slot = 0; slot < 2; ++slot)
                {
                    if (selected[slot]) continue;
                    if (pads.size() == 1 && assignments && !(assignments & (kInputController1 << slot))) continue;
                    for (auto& c : pads)
                    {
                        if (&c == selected[1 - slot]) continue;
                        if (pass == 0 && c.id != g_sdlPadIds[slot]) continue;
                        if (pass == 1 && c.key != preferred[slot]) continue;
                        selected[slot] = &c;
                        break;
                    }
                }
            }

            bool changed = false;
            for (int slot = 0; slot < 2; ++slot)
            {
                auto* c = selected[slot];
                auto id = c ? c->id : -1;
                if (g_sdlPads[slot]) SDL_GameControllerClose(g_sdlPads[slot]);
                g_sdlPads[slot] = c ? c->pad : nullptr;
                const char* label = c ? SDL_GameControllerName(c->pad) : nullptr;
                std::string name = c ? (label && *label ? label : "Controller") : "";
                auto family = c ? Family(c->pad) : PromptDevice::Xbox;
                bool replaced = id != g_sdlPadIds[slot];
                {
                    std::lock_guard lock(g_padLock);
                    auto& host = g_pads[slot];
                    if (!replaced && family == host.family) continue;
                    host = {};
                    host.id = id;
                    host.family = family;
                    host.name = name;
                }
                g_sdlPadIds[slot] = id;
                g_frameTaps[slot] = 0;
                PromptControllerChanged(slot);
                Log("[input] host controller %d: %s", slot + 1, c ? name.c_str() : "disconnected");
                if (c && !preferred[slot] && !(pads.size() == 1 && c->key == preferred[1 - slot]))
                {
                    preferred[slot] = c->key;
                    changed = true;
                }
            }
            for (auto& c : pads)
                if (&c != selected[0] && &c != selected[1]) SDL_GameControllerClose(c.pad);
            if (changed) std::ofstream(path) << preferred[0] << ' ' << preferred[1] << '\n';
        }
    }
    UpdateP2SigninNotification(IsPlayer2Connected());
    for (int s = 0; s < 2; ++s)
    {
        if (!g_sdlPads[s]) continue;
        uint32_t packed;
        bool rumble;
        {
            std::lock_guard lock(g_padLock);
            rumble = std::exchange(g_pads[s].rumbleDirty, false);
            packed = g_pads[s].rumble;
        }
        if (rumble && SDL_GameControllerRumble(g_sdlPads[s], uint16_t(packed >> 16), uint16_t(packed), 1000) < 0)
        {
            static SDL_JoystickID warned[2]{-1,-1};
            if (warned[s] != g_sdlPadIds[s])
                Log("[input] controller %d rumble unavailable: %s", s + 1, SDL_GetError());
            warned[s] = g_sdlPadIds[s];
        }
        if (!g_focused) continue;
        XINPUT_GAMEPAD pad{};
        for (int b = 0; b < int(std::size(kButtons)); ++b)
            if (SDL_GameControllerGetButton(g_sdlPads[s], SDL_GameControllerButton(b)))
                pad.wButtons |= kButtons[b];
        pad.sThumbLX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_LEFTX), false);
        pad.sThumbLY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_LEFTY), true);
        pad.sThumbRX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_RIGHTX), false);
        pad.sThumbRY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_RIGHTY), true);
        int lt = SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        pad.bLeftTrigger = uint8_t(std::clamp(lt * 255 / 32767, 0, 255));
        pad.bRightTrigger = uint8_t(std::clamp(rt * 255 / 32767, 0, 255));
        const auto& cfg = GetInputSettings();
        const uint32_t bit = kInputController1 << s;
        const int player = (cfg.p1Inputs & bit) ? 0 : (cfg.p2Inputs & bit) ? 1 : -1;
        const bool overlay = OverlayOpen();
        bool active;
        {
            std::lock_guard lock(g_padLock);
            auto& host = g_pads[s];
            const auto& prev = host.state;
            auto moved = [](int cur, int old, int threshold) {
                return std::abs(cur) > threshold &&
                       (std::abs(old) <= threshold || std::abs(cur - old) > threshold / 6);
            };
            active = g_frameTaps[s] || (pad.wButtons & ~prev.wButtons) ||
                     moved(pad.sThumbLX, prev.sThumbLX, 8000) || moved(pad.sThumbLY, prev.sThumbLY, 8000) ||
                     moved(pad.sThumbRX, prev.sThumbRX, 12000) || moved(pad.sThumbRY, prev.sThumbRY, 12000) ||
                     moved(pad.bLeftTrigger, prev.bLeftTrigger, 64) || moved(pad.bRightTrigger, prev.bRightTrigger, 64);
            host.state = pad;
            if (active) g_overlayPad = s;
            // Overlay edges are consumed by ImGui only. Do not replay P2 actions on join.
            const int owner = overlay ? -1 : player;
            if (owner != host.tapOwner) host.taps = 0;
            host.tapOwner = owner;
            if (overlay) host.taps = g_frameTaps[s];
            else if (player == 0 || (player == 1 && MouseDuelSessionActive()))
                host.taps |= g_frameTaps[s];
            else host.taps = 0;
            g_frameTaps[s] = 0;
        }
        if (active && player >= 0 && !overlay)
        {
            PromptNotifyControllerInput(player, s);
            if (player == MouseInputPlayer()) MouseAimPadUsed();
        }
    }
}
