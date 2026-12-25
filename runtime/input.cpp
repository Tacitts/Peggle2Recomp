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
#include <mmsystem.h>
#include <xinput.h>
#else
#include <SDL.h>
#include <fstream>
#include <vector>
#endif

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

    // Host controllers in use for guest slots 0 (P1) and 1 (P2) (-1: none).
    // Polling disconnected XInput slots is slow, so only re-scan every 2 s.
    std::atomic<int> g_hostSlots[2]{ { -1 }, { -1 } };
    std::mutex g_hostNameLock;
    std::string g_hostNames[2];
    std::atomic<bool> g_p2Notified{ false };

#ifdef _WIN32
    std::string FriendlyXboxName(uint32_t vid, uint32_t pid)
    {
        if (vid != 0x045E) return {};
        switch (pid)
        {
        case 0x028E: case 0x028F: case 0x02A1: case 0x0719: return "Xbox 360 Controller";
        case 0x02D1: case 0x02DD: case 0x02E0: case 0x02EA: case 0x02FD: case 0x02FF: return "Xbox One Controller";
        case 0x02E3: case 0x0B00: case 0x0B05: case 0x0B22: return "Xbox Elite Controller";
        case 0x0B12: case 0x0B13: return "Xbox Series X|S Controller";
        case 0x0B20: case 0x0B21: return "Xbox Adaptive Controller";
        default: return {};
        }
    }

    std::string QueryRegistryOemName(uint16_t vid, uint16_t pid)
    {
        if (!vid && !pid) return {};
        wchar_t subkey[160]{};
        swprintf_s(subkey,
                   L"SYSTEM\\CurrentControlSet\\Control\\MediaProperties\\PrivateProperties\\Joystick\\OEM\\VID_%04X&PID_%04X",
                   unsigned(vid), unsigned(pid));
        const HKEY roots[2] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
        for (HKEY root : roots)
        {
            HKEY hKey = nullptr;
            if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) continue;
            wchar_t wbuf[128]{};
            DWORD type = 0, bytes = sizeof(wbuf) - sizeof(wchar_t);
            LSTATUS rc = RegQueryValueExW(hKey, L"OEMName", nullptr, &type, reinterpret_cast<LPBYTE>(wbuf), &bytes);
            RegCloseKey(hKey);
            if (rc == ERROR_SUCCESS && type == REG_SZ && wbuf[0])
            {
                int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1)
                {
                    std::string out(size_t(n - 1), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out.data(), n, nullptr, nullptr);
                    return out;
                }
            }
        }
        return {};
    }

    // Query connected multimedia joystick devices via winmm (no Raw Input / hid.dll dynamic loading).
    std::vector<std::string> QueryWindowsXInputNames()
    {
        std::vector<std::string> out;
        UINT maxDevs = joyGetNumDevs();
        if (maxDevs > 16) maxDevs = 16;
        for (UINT id = 0; id < maxDevs; ++id)
        {
            JOYINFOEX ji{};
            ji.dwSize = sizeof(ji);
            ji.dwFlags = JOY_RETURNBUTTONS;
            if (joyGetPosEx(id, &ji) != JOYERR_NOERROR) continue;

            JOYCAPSW caps{};
            if (joyGetDevCapsW(id, &caps, sizeof(caps)) != JOYERR_NOERROR) continue;

            std::string name = FriendlyXboxName(caps.wMid, caps.wPid);
            if (name.empty()) name = QueryRegistryOemName(caps.wMid, caps.wPid);
            if (name.empty() && caps.szPname[0] && wcscmp(caps.szPname, L"Microsoft PC-joystick driver") != 0)
            {
                int n = WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, nullptr, 0, nullptr, nullptr);
                if (n > 1)
                {
                    name.resize(size_t(n - 1));
                    WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, name.data(), n, nullptr, nullptr);
                }
            }
            if (name.empty()) name = "Xbox Controller";
            out.push_back(std::move(name));
        }
        return out;
    }
#endif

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

#ifndef _WIN32
    std::mutex g_sdlPadLock;
    SDL_GameController* g_sdlPads[2] = { nullptr, nullptr };
    SDL_JoystickID g_sdlPadIds[2] = { -1, -1 };
    XINPUT_GAMEPAD g_sdlCachedPads[2]{};
    bool g_sdlPadConnected[2] = { false, false };
    std::atomic<uint32_t> g_sdlRumblePacked[2]{ { 0 }, { 0 } };
    std::atomic<bool> g_sdlRumbleDirty[2]{ { false }, { false } };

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

    bool PollSdlController(int hostIdx, XINPUT_GAMEPAD& pad)
    {
        if (hostIdx < 0 || hostIdx >= 2) return false;
        std::lock_guard<std::mutex> lk(g_sdlPadLock);
        if (!g_sdlPadConnected[hostIdx]) return false;
        pad = g_sdlCachedPads[hostIdx];
        return true;
    }
#endif

#ifdef _WIN32
    void ScanWindowsHostSlots()
    {
        static const bool hiddenTest = getenv("PEGGLE2_TEST_HIDDEN") != nullptr;
        if (hiddenTest) return;
        static std::mutex scanLock;
        static uint64_t nextScan = 0;
        std::lock_guard<std::mutex> lk(scanLock);
        uint64_t now = peggle2::plat::TickMs();
        if (now < nextScan) return;
        nextScan = now + 2000;
        int s0 = g_hostSlots[0].load(std::memory_order_relaxed);
        int s1 = g_hostSlots[1].load(std::memory_order_relaxed);
        int found[2] = { -1, -1 };
        int n = 0;
        XINPUT_STATE st{};
        for (int i = 0; i < 4 && n < 2; i++)
            if (XInputGetState(i, &st) == ERROR_SUCCESS) found[n++] = i;
        if (found[0] != s0) Log("[input] host controller 1 %s", found[0] >= 0 ? "connected" : "not found");
        if (found[1] != s1) Log("[input] host controller 2 %s", found[1] >= 0 ? "connected" : "not found");
        g_hostSlots[0].store(found[0], std::memory_order_release);
        g_hostSlots[1].store(found[1], std::memory_order_release);
        if (found[0] != s0 || found[1] != s1 || (found[0] >= 0 && g_hostNames[0].empty()) || (found[1] >= 0 && g_hostNames[1].empty()))
        {
            auto names = (found[0] >= 0 || found[1] >= 0) ? QueryWindowsXInputNames() : std::vector<std::string>{};
            std::lock_guard<std::mutex> nl(g_hostNameLock);
            for (int k = 0; k < 2; ++k)
            {
                if (found[k] < 0) g_hostNames[k].clear();
                else if (size_t(k) < names.size()) g_hostNames[k] = names[size_t(k)];
                else g_hostNames[k] = "Xbox Controller";
            }
        }
    }
#endif

    void RefreshHostSlots()
    {
        static const bool hiddenTest = getenv("PEGGLE2_TEST_HIDDEN") != nullptr;
        if (hiddenTest) { UpdateP2SigninNotification(IsPlayer2Connected()); return; }
#ifdef _WIN32
        ScanWindowsHostSlots();
#endif
        UpdateP2SigninNotification(IsPlayer2Connected());
    }

    int HostControllerIndexForGuest(int guestUser)
    {
        uint32_t mask = guestUser == 0 ? GetSettings().p1Inputs : (guestUser == 1 ? GetSettings().p2Inputs : 0);
        if (mask & kInputController1) return 0;
        if (mask & kInputController2) return 1;
        return -1;
    }

    void MergeKeyboardColumn(XINPUT_GAMEPAD& pad, const Settings& set, int col, const bool* tapped)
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

    bool ReadHostController(int hostIdx, XINPUT_GAMEPAD& pad);

    void MergeHostPadForMask(XINPUT_GAMEPAD& pad, uint32_t mask, const Settings& set, int player)
    {
        auto hasPadActivity = [](const XINPUT_GAMEPAD& c) {
            return c.wButtons != 0 || c.bLeftTrigger > 64 || c.bRightTrigger > 64 ||
                   std::abs(int(c.sThumbLX)) > 12000 || std::abs(int(c.sThumbLY)) > 12000 ||
                   std::abs(int(c.sThumbRX)) > 12000 || std::abs(int(c.sThumbRY)) > 12000;
        };
        if (mask & kInputController1)
        {
            XINPUT_GAMEPAD c{};
            if (ReadHostController(0, c))
            {
                if (!OverlayOpen() && hasPadActivity(c)) PromptNotifyControllerInput(player);
                pad.wButtons |= c.wButtons;
                pad.sThumbLX = MergeAxis(pad.sThumbLX, c.sThumbLX);
                pad.sThumbLY = MergeAxis(pad.sThumbLY, c.sThumbLY);
                pad.sThumbRX = MergeAxis(pad.sThumbRX, c.sThumbRX);
                pad.sThumbRY = MergeAxis(pad.sThumbRY, c.sThumbRY);
                pad.bLeftTrigger = std::max(pad.bLeftTrigger, c.bLeftTrigger);
                pad.bRightTrigger = std::max(pad.bRightTrigger, c.bRightTrigger);
            }
        }
        if (mask & kInputController2)
        {
            XINPUT_GAMEPAD c{};
            if (ReadHostController(1, c))
            {
                if (!OverlayOpen() && hasPadActivity(c)) PromptNotifyControllerInput(player);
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

    void ApplyPadSettings(XINPUT_GAMEPAD& pad, const Settings& set)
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

    bool ReadHostController(int hostIdx, XINPUT_GAMEPAD& pad)
    {
        pad = {};
        static const bool hiddenTest = getenv("PEGGLE2_TEST_HIDDEN") != nullptr;
        if (hiddenTest || hostIdx < 0 || hostIdx >= 2) return false;
#ifdef _WIN32
        int slot = g_hostSlots[hostIdx].load(std::memory_order_acquire);
        if (slot < 0) return false;
        XINPUT_STATE st{};
        if (XInputGetState(slot, &st) != ERROR_SUCCESS)
        {
            g_hostSlots[hostIdx].store(-1, std::memory_order_release);
            UpdateP2SigninNotification(IsPlayer2Connected());
            return false;
        }
        pad = st.Gamepad;
#else
        if (!PollSdlController(hostIdx, pad)) return false;
#endif
        ApplyPadSettings(pad, GetSettings());
        return true;
    }

    XINPUT_GAMEPAD ReadHostPadP1()
    {
        RefreshHostSlots();
        XINPUT_GAMEPAD pad{};
        const Settings& set = GetSettings();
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
        if ((GetSettings().p1Inputs & kInputMouse) && MouseInputPlayer() == 0)
        {
            if (MouseAimFireDown()) p.wButtons |= 0x1000;
            if (MouseAimSpeedUpDown()) p.wButtons |= 0x4000;
            if (MouseAimBackDown()) p.wButtons |= 0x2000;
        }
        if ((GetSettings().p1Inputs | GetSettings().p2Inputs) & kInputMouse)
            p.wButtons |= MouseLobbyPulseButtons(0);
        OverlayFilterPad(p);   // the F1 overlay has the input (settings_overlay.cpp)
        if (!OverlayOpen() && AreaNavFeedPad(p.wButtons, p.sThumbLX, p.sThumbLY))
        {
            p.wButtons &= uint16_t(~(XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER));
            MouseAimPadUsed();
        }
        if (MouseInputPlayer() == 0 && (std::abs(int(p.sThumbLX)) > 8000 || std::abs(int(p.sThumbLY)) > 8000 || (p.wButtons & 0x000F)))
            MouseAimPadUsed();
        else if (int direction = MouseMenuDirection(); direction && !OverlayOpen())
            p.wButtons |= direction < 0 ? XINPUT_GAMEPAD_DPAD_LEFT : XINPUT_GAMEPAD_DPAD_RIGHT;

        WritePad(0, pad, p);
    }

    bool ReadPadP2(uint32_t pad)
    {
        RefreshHostSlots();
        if (!IsPlayer2Connected()) return false;
        const Settings& set = GetSettings();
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
        else if (MouseInputPlayer() == 1 && (set.p2Inputs & kInputMouse) &&
                 (std::abs(int(p.sThumbLX)) > 8000 || std::abs(int(p.sThumbLY)) > 8000 || (p.wButtons & 0x000F)))
            MouseAimPadUsed();
        WritePad(1, pad, p);
        return true;
    }
}

bool IsHostControllerConnected(int hostIdx)
{
#ifdef _WIN32
    ScanWindowsHostSlots();
#endif
    return hostIdx >= 0 && hostIdx < 2 && g_hostSlots[hostIdx].load(std::memory_order_acquire) >= 0;
}

std::string HostControllerName(int hostIdx)
{
    if (!IsHostControllerConnected(hostIdx)) return {};
    std::lock_guard<std::mutex> lk(g_hostNameLock);
    return g_hostNames[hostIdx].empty() ? std::string("Controller") : g_hostNames[hostIdx];
}

bool IsPlayer2Connected()
{
    if (!MouseDuelSessionActive()) return false;
    uint32_t m = GetSettings().p2Inputs;
    if (!m) return false;
    if (m & (kInputMouse | kInputKeyboard1 | kInputKeyboard2)) return true;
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
    int hostIdx = HostControllerIndexForGuest(guestIdx);
    int slot = (hostIdx >= 0 && hostIdx < 2) ? g_hostSlots[hostIdx].load(std::memory_order_acquire) : -1;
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
        g_sdlRumblePacked[hostIdx].store((uint32_t(left) << 16) | uint32_t(right), std::memory_order_relaxed);
        g_sdlRumbleDirty[hostIdx].store(true, std::memory_order_release);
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

#ifndef _WIN32
// Main-thread SDL2 controller poller (called from render_vk.cpp's SDL event loop).
void UpdateHostSdlController()
{
    if (!(SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER)) return;
    static uint64_t nextScan = 0;
    static std::vector<SDL_JoystickID> previous;
    static bool retry = false;
    static bool usedSecondSlot = false;
    bool detached = false;
    for (auto pad : g_sdlPads)
        if (pad && !SDL_GameControllerGetAttached(pad)) detached = true;

    if (detached || peggle2::plat::TickMs() >= nextScan)
    {
        nextScan = peggle2::plat::TickMs() + 1000;
        std::vector<SDL_JoystickID> devices;
        int n = SDL_NumJoysticks();
        for (int i = 0; i < n; ++i)
            devices.push_back(SDL_IsGameController(i) ? SDL_JoystickGetDeviceInstanceID(i) : -1);

        // Rescan even when both slots are occupied: a preferred pad can return
        // while a temporary controller is filling its slot.
        bool useSecondSlot = ((GetSettings().p1Inputs | GetSettings().p2Inputs) & kInputController2) != 0;
        if (n >= 0 && (retry || detached || devices != previous || useSecondSlot != usedSecondSlot))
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
            retry = false;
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
            usedSecondSlot = useSecondSlot;

            // A lone controller still drives P1 with default single-pad settings.
            bool solo = pads.size() == 1 && !useSecondSlot;
            Candidate* selected[2]{};
            // Keep matching live assignments first (including identical models),
            // then restore preferences, retain temporary pads, and fill empty slots.
            for (int pass = 0; pass < 4; ++pass)
            {
                for (int slot = 0; slot < 2; ++slot)
                {
                    if (selected[slot] || (solo && slot == 1)) continue;
                    for (auto& c : pads)
                    {
                        if (&c == selected[1 - slot]) continue;
                        bool same = c.id == g_sdlPadIds[slot];
                        bool match = c.key == preferred[slot];
                        if ((pass < 2 && !match) || ((pass == 0 || pass == 2) && !same)) continue;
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
                if (id == g_sdlPadIds[slot])
                {
                    if (c) g_hostSlots[slot].store(c->index, std::memory_order_release);
                    continue;
                }
                g_sdlPadIds[slot] = id;
                g_sdlRumbleDirty[slot].store(false);
                g_sdlRumblePacked[slot].store(0);
                {
                    std::lock_guard<std::mutex> lk(g_sdlPadLock);
                    g_sdlPadConnected[slot] = false;
                    g_sdlCachedPads[slot] = {};
                }
                const char* name = c ? SDL_GameControllerName(c->pad) : nullptr;
                {
                    std::lock_guard<std::mutex> nl(g_hostNameLock);
                    g_hostNames[slot] = c ? ((name && *name) ? name : "Controller") : "";
                }
                g_hostSlots[slot].store(c ? c->index : -1, std::memory_order_release);
                Log("[input] host controller %d: %s", slot + 1, c ? (name ? name : "Controller") : "disconnected");
                if (c && !preferred[slot] && !(solo && c->key == preferred[1]))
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
        if (g_sdlRumbleDirty[s].exchange(false, std::memory_order_acquire))
        {
            uint32_t packed = g_sdlRumblePacked[s].load(std::memory_order_relaxed);
            SDL_GameControllerRumble(g_sdlPads[s], uint16_t(packed >> 16), uint16_t(packed & 0xFFFF), 1000);
        }
        XINPUT_GAMEPAD pad{};
        auto btn = [&](SDL_GameControllerButton b, uint16_t mask) {
            if (SDL_GameControllerGetButton(g_sdlPads[s], b)) pad.wButtons |= mask;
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
        pad.sThumbLX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_LEFTX), false);
        pad.sThumbLY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_LEFTY), true);
        pad.sThumbRX = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_RIGHTX), false);
        pad.sThumbRY = ScaleAxis(SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_RIGHTY), true);
        int lt = SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(g_sdlPads[s], SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        pad.bLeftTrigger = uint8_t(std::clamp(lt * 255 / 32767, 0, 255));
        pad.bRightTrigger = uint8_t(std::clamp(rt * 255 / 32767, 0, 255));
        std::lock_guard<std::mutex> lk(g_sdlPadLock);
        g_sdlCachedPads[s] = pad;
        g_sdlPadConnected[s] = true;
    }
}
#endif
