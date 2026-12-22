// Controller input (XamInput*). Guest controller 1 is always connected and merges:
//   - the first connected host XInput controller (same XINPUT_GAMEPAD layout and button bits),
//     with the launcher's button remap, stick deadzone and axis inversion (settings.h),
//   - the keyboard, while a window of this process has focus (bindings in settings.h),
//   - PEGGLE2_AUTOPRESS (debug pulses of A/Start).
// Guest controllers 2-4 are not connected. Rumble goes to the host controller.
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "mouse_aim.h"
#include "area_nav.h"
#include "settings_overlay.h"
bool IntroSkipPressingA();   // skip_intro.cpp

#include <algorithm>
#include <cmath>

#include <cstdlib>
#include <mutex>

#ifdef _WIN32
#include <xinput.h>
#else
#include <SDL.h>
#endif

namespace
{

    // Set from the game window's WM_KEYDOWN/WM_KEYUP (render.cpp), cleared when it loses focus.
    // g_tapped latches a key-down until the next poll, so a tap shorter than one game frame
    // is still seen as one press.
    std::atomic<bool> g_keys[256], g_tapped[256];
    bool Down(int vk)
    {
        return vk > 0 && vk < 256 && (g_keys[vk].load(std::memory_order_relaxed) || g_tapped[vk].load(std::memory_order_relaxed));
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

    // Host controller in use (-1: none). Polling a disconnected slot is slow, so only re-scan
    // for a controller every 2 s.
    std::atomic<int> g_slot{ -1 };
#ifndef _WIN32
    std::mutex g_sdlPadLock;
    SDL_GameController* g_sdlPad = nullptr;
    SDL_JoystickID g_sdlPadId = -1;
    XINPUT_GAMEPAD g_sdlCachedPad{};
    bool g_sdlPadConnected = false;
    std::atomic<uint32_t> g_sdlRumblePacked{ 0 };
    std::atomic<bool> g_sdlRumbleDirty{ false };

    int16_t ScaleAxis(int16_t v, bool invertY)
    {
        if (!invertY) return v;
        return v == -32768 ? int16_t(32767) : int16_t(-v);
    }

    bool PollSdlController(XINPUT_GAMEPAD& pad)
    {
        std::lock_guard<std::mutex> lk(g_sdlPadLock);
        if (!g_sdlPadConnected) return false;
        pad = g_sdlCachedPad;
        return true;
    }
#endif

    XINPUT_GAMEPAD ReadHostPad()
    {
        XINPUT_GAMEPAD pad{};
        static const bool hiddenTest = getenv("PEGGLE2_TEST_HIDDEN") != nullptr;
        const Settings& set = GetSettings();
        if (!hiddenTest)   // never poll or vibrate a controller during background runs
        {
#ifdef _WIN32
            int slot = g_slot.load();
            static uint64_t nextScan = 0;
            XINPUT_STATE st{};
            if (slot >= 0 && XInputGetState(slot, &st) == ERROR_SUCCESS)
                pad = st.Gamepad;
            else if (peggle2::plat::TickMs() >= nextScan)
            {
                int prev = slot;
                slot = -1;
                nextScan = peggle2::plat::TickMs() + 2000;
                for (int i = 0; i < 4; i++)
                    if (XInputGetState(i, &st) == ERROR_SUCCESS) { slot = i; pad = st.Gamepad; break; }
                if (slot != prev) Log("[input] host controller %s", slot >= 0 ? "connected" : "not found");
                g_slot = slot;
            }
#else
            PollSdlController(pad);
#endif

            // Controller: remap buttons (game button i is driven by host buttons buttonMap[i]),
            // deadzone, inversion.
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

        // Keyboard: two bindings per control.
        int axis[7] = {};   // index by KeyControl::axis
        for (int i = 0; i < kKeyControlCount; i++)
        {
            const KeyControl& c = kKeyControls[i];
            if (!Down(set.keys[i][0]) && !Down(set.keys[i][1])) continue;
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
        for (auto& t : g_tapped) t.store(false, std::memory_order_relaxed);
        return pad;
    }

    constexpr uint32_t X_ERROR_DEVICE_NOT_CONNECTED = 0x48F;
    std::atomic<uint32_t> g_packet{ 0 };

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
    void ReadPad(uint32_t pad)
    {
        XINPUT_GAMEPAD p = ReadHostPad();
        p.wButtons |= AutoPressButtons(p);
        if (IntroSkipPressingA()) p.wButtons |= 0x1000;   // skip_intro (skip_intro.cpp)

        // Mouse: left click fires (A) while aiming (in menus it clicks, mouse_aim.cpp), right
        // click is B. Aiming with the stick, keys or D-pad hands the aim back
        // from the pointer (mouse_aim.cpp) until the mouse moves again.
        if (MouseAimFireDown()) p.wButtons |= 0x1000;
        if (MouseAimSpeedUpDown()) p.wButtons |= 0x4000;
        if (MouseAimBackDown()) p.wButtons |= 0x2000;
        OverlayFilterPad(p);   // the F1 overlay has the input (settings_overlay.cpp)
        if (!OverlayOpen() && AreaNavFeedPad(p.wButtons, p.sThumbLX, p.sThumbLY))
        {
            p.wButtons &= uint16_t(~(XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER));
            MouseAimPadUsed();
        }
        if (std::abs(int(p.sThumbLX)) > 8000 || std::abs(int(p.sThumbLY)) > 8000 || (p.wButtons & 0x000F))
            MouseAimPadUsed();
        else if (int direction = MouseMenuDirection(); direction && !OverlayOpen())
            p.wButtons |= direction < 0 ? XINPUT_GAMEPAD_DPAD_LEFT : XINPUT_GAMEPAD_DPAD_RIGHT;

        // The packet number changes whenever the state does (titles use it to skip work).
        static std::mutex lock;
        static XINPUT_GAMEPAD last{};
        {
            std::lock_guard<std::mutex> g(lock);
            if (memcmp(&p, &last, sizeof(p)) != 0) { last = p; ++g_packet; }
        }
        Store16(pad + 0, p.wButtons);
        Store8(pad + 2, p.bLeftTrigger);
        Store8(pad + 3, p.bRightTrigger);
        Store16(pad + 4, uint16_t(p.sThumbLX));
        Store16(pad + 6, uint16_t(p.sThumbLY));
        Store16(pad + 8, uint16_t(p.sThumbRX));
        Store16(pad + 10, uint16_t(p.sThumbRY));
    }
}

void SetHostKey(int vk, bool down)
{
    if (vk < 0 || vk >= 256) return;
    g_keys[vk].store(down, std::memory_order_relaxed);
    if (down) g_tapped[vk].store(true, std::memory_order_relaxed);
}

void ClearHostKeys()
{
    for (auto& k : g_keys) k.store(false, std::memory_order_relaxed);
    for (auto& t : g_tapped) t.store(false, std::memory_order_relaxed);
}

// u32 XamInputGetState(u32 userIndex, u32 flags, X_INPUT_STATE* state)
// X_INPUT_STATE: u32 packetNumber, X_INPUT_GAMEPAD gamepad
IMPORT(XamInputGetState)
{
    uint32_t user = ctx.r3.u32, state = ctx.r5.u32;
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true)) Log("[input] first XamInputGetState(user %u, flags 0x%X)", user, ctx.r4.u32);
    if (user != 0 && user != 0xFF) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }
    if (state)
    {
        ReadPad(state + 4);
        Store32(state, g_packet.load());
    }
    ctx.r3.u64 = 0;
}

// u32 XamInputSetState(u32 userIndex, u32 flags, X_INPUT_VIBRATION*): rumble to the host
// controller. X_INPUT_VIBRATION: u16 left motor, u16 right motor.
IMPORT(XamInputSetState)
{
    uint32_t user = ctx.r3.u32, vib = ctx.r5.u32;
    if (user != 0 && user != 0xFF) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }
    int slot = g_slot.load();
    if (vib && slot >= 0)
    {
        uint16_t left = Load16(vib + 0);
        uint16_t right = Load16(vib + 2);
#ifdef _WIN32
        XINPUT_VIBRATION v{};
        v.wLeftMotorSpeed = left;
        v.wRightMotorSpeed = right;
        XInputSetState(DWORD(slot), &v);
#else
        g_sdlRumblePacked.store((uint32_t(left) << 16) | uint32_t(right), std::memory_order_relaxed);
        g_sdlRumbleDirty.store(true, std::memory_order_release);
#endif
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
    if (user != 0 && user != 0xFF) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }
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

#ifndef _WIN32
// Main-thread SDL2 controller poller (called from render_vk.cpp's SDL event loop).
void UpdateHostSdlController()
{
    if (!(SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER)) return;
    if (g_sdlPad && !SDL_GameControllerGetAttached(g_sdlPad))
    {
        SDL_GameControllerClose(g_sdlPad);
        g_sdlPad = nullptr;
        g_sdlPadId = -1;
        g_slot = -1;
        std::lock_guard<std::mutex> lk(g_sdlPadLock);
        g_sdlPadConnected = false;
        g_sdlCachedPad = {};
        Log("[input] host controller disconnected");
    }
    static uint64_t nextScan = 0;
    if (!g_sdlPad && peggle2::plat::TickMs() >= nextScan)
    {
        nextScan = peggle2::plat::TickMs() + 1000;
        int n = SDL_NumJoysticks();
        for (int i = 0; i < n; ++i)
        {
            if (SDL_IsGameController(i))
            {
                g_sdlPad = SDL_GameControllerOpen(i);
                if (g_sdlPad)
                {
                    g_sdlPadId = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_sdlPad));
                    g_slot = i;
                    Log("[input] host controller connected: %s", SDL_GameControllerName(g_sdlPad));
                    break;
                }
            }
        }
    }
    if (!g_sdlPad) return;
    if (g_sdlRumbleDirty.exchange(false, std::memory_order_acquire))
    {
        uint32_t packed = g_sdlRumblePacked.load(std::memory_order_relaxed);
        SDL_GameControllerRumble(g_sdlPad, uint16_t(packed >> 16), uint16_t(packed & 0xFFFF), 1000);
    }
    XINPUT_GAMEPAD pad{};
    auto btn = [&](SDL_GameControllerButton b, uint16_t mask) {
        if (SDL_GameControllerGetButton(g_sdlPad, b)) pad.wButtons |= mask;
    };
    btn(SDL_CONTROLLER_BUTTON_DPAD_UP, XINPUT_GAMEPAD_DPAD_UP);
    btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_DOWN);
    btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_LEFT);
    btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, XINPUT_GAMEPAD_DPAD_RIGHT);
    btn(SDL_CONTROLLER_BUTTON_START, XINPUT_GAMEPAD_START);
    btn(SDL_CONTROLLER_BUTTON_BACK, XINPUT_GAMEPAD_BACK);
    btn(SDL_CONTROLLER_BUTTON_LEFTSTICK, XINPUT_GAMEPAD_LEFT_THUMB);
    btn(SDL_CONTROLLER_BUTTON_RIGHTSTICK, XINPUT_GAMEPAD_RIGHT_THUMB);
    btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, XINPUT_GAMEPAD_LEFT_SHOULDER);
    btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER);
    btn(SDL_CONTROLLER_BUTTON_A, XINPUT_GAMEPAD_A);
    btn(SDL_CONTROLLER_BUTTON_B, XINPUT_GAMEPAD_B);
    btn(SDL_CONTROLLER_BUTTON_X, XINPUT_GAMEPAD_X);
    btn(SDL_CONTROLLER_BUTTON_Y, XINPUT_GAMEPAD_Y);
    pad.sThumbLX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_LEFTX), false);
    pad.sThumbLY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_LEFTY), true);
    pad.sThumbRX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_RIGHTX), false);
    pad.sThumbRY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_RIGHTY), true);
    int lt = SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    int rt = SDL_GameControllerGetAxis(g_sdlPad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    pad.bLeftTrigger = uint8_t(std::clamp(lt * 255 / 32767, 0, 255));
    pad.bRightTrigger = uint8_t(std::clamp(rt * 255 / 32767, 0, 255));
    std::lock_guard<std::mutex> lk(g_sdlPadLock);
    g_sdlCachedPad = pad;
    g_sdlPadConnected = true;
}
#endif
