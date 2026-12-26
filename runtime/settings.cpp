// Port settings (settings.h): parse / write peggle2_settings.ini.
#include "settings.h"
#include "update_files.h"
#include "runtime.h"
#include "platform.h"

#include <algorithm>
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>

const char* const kButtonNames[16] = {
    "DPadUp", "DPadDown", "DPadLeft", "DPadRight", "Start", "Back", "LeftStick", "RightStick",
    "LB", "RB", "Unused10", "Unused11", "A", "B", "X", "Y",
};

// Keyboard controls. In Peggle 2: left stick aims, A fires, the triggers fine-aim, Start pauses.
const KeyControl kKeyControls[] = {
    { "DPadUp", 0x0001, 0, 0 },   { "DPadDown", 0x0002, 0, 0 }, { "DPadLeft", 0x0004, 0, 0 }, { "DPadRight", 0x0008, 0, 0 },
    { "Start", 0x0010, 0, 0 },    { "Back", 0x0020, 0, 0 },     { "LeftStick", 0x0040, 0, 0 }, { "RightStick", 0x0080, 0, 0 },
    { "LB", 0x0100, 0, 0 },       { "RB", 0x0200, 0, 0 },       { "A", 0x1000, 0, 0 },         { "B", 0x2000, 0, 0 },
    { "X", 0x4000, 0, 0 },        { "Y", 0x8000, 0, 0 },
    { "AimLeft", 0, 1, -1 },      { "AimRight", 0, 1, 1 },      { "AimUp", 0, 2, 1 },          { "AimDown", 0, 2, -1 },
    { "RightStickLeft", 0, 3, -1 }, { "RightStickRight", 0, 3, 1 }, { "RightStickUp", 0, 4, 1 }, { "RightStickDown", 0, 4, -1 },
    { "LT", 0, 5, 1 },            { "RT", 0, 6, 1 },
};
const int kKeyControlCount = int(sizeof(kKeyControls) / sizeof(kKeyControls[0]));
static_assert(sizeof(kKeyControls) / sizeof(kKeyControls[0]) == 24, "Settings::keys has 24 rows");

const ShortcutDef kShortcuts[kShortcutCount] = {
    { "shortcut_settings",     "Settings overlay",    VK_F1  },
    { "shortcut_fps_counter",  "Frame counter",       VK_F2  },
    { "shortcut_perf_overlay", "Performance overlay", VK_F3  },
    { "shortcut_fullscreen",   "Fullscreen",          VK_F11 },
    { "shortcut_screenshot",   "Screenshot",          VK_F12 },
};
static_assert(sizeof(Settings::shortcuts) / sizeof(Settings::shortcuts[0]) == kShortcutCount, "Settings::shortcuts size mismatch");

InputSettings::InputSettings()
{
    for (int i = 0; i < 16; i++) buttonMap[i] = uint16_t(1u << i);
    static const int def[24][2] = {
        { VK_UP, 0 }, { VK_DOWN, 0 }, { VK_LEFT, 0 }, { VK_RIGHT, 0 },
        { VK_RETURN, 'P' }, { VK_TAB, VK_BACK }, { 0, 0 }, { 0, 0 },
        { 'Q', 0 }, { 'E', 0 }, { VK_SPACE, 'Z' }, { VK_ESCAPE, 'X' },
        { 'C', 0 }, { 'V', 0 },
        { 'A', 0 }, { 'D', 0 }, { 'W', 0 }, { 'S', 0 },
        { 'J', 0 }, { 'L', 0 }, { 'I', 0 }, { 'K', 0 },
        { VK_SHIFT, 0 }, { VK_CONTROL, 0 },
    };
    memcpy(keys, def, sizeof(keys));
    for (int i = 0; i < kShortcutCount; i++) shortcuts[i] = kShortcuts[i].defaultVk;
}

static Settings g_settings;
static std::mutex g_controlsMutex;
static InputSettings g_controls;
static std::atomic<uint64_t> g_controlsVersion{1};

void PublishInputSettings()
{
    std::lock_guard lock(g_controlsMutex);
    if (g_controls == g_settings) return;
    g_controls = g_settings;
    g_controlsVersion.fetch_add(1, std::memory_order_release);
}

const InputSettings& GetInputSettings()
{
    thread_local InputSettings snapshot;
    thread_local uint64_t version = 0;
    if (version != g_controlsVersion.load(std::memory_order_acquire))
    {
        std::lock_guard lock(g_controlsMutex);
        snapshot = g_controls;
        version = g_controlsVersion.load(std::memory_order_relaxed);
    }
    return snapshot;
}

Settings& GetSettings() { return g_settings; }

std::filesystem::path PortDir()
{
    return peggle2::plat::DataDir();
}

std::filesystem::path SettingsPath() { return PortDir() / "peggle2_settings.ini"; }

namespace
{
    std::string Trim(const std::string& s)
    {
        size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    }
    bool ParseBool(const std::string& v, bool def)
    {
        if (v == "true" || v == "1" || v == "yes" || v == "on") return true;
        if (v == "false" || v == "0" || v == "no" || v == "off") return false;
        return def;
    }
    int ParseInt(const std::string& v, int def, int lo, int hi)
    {
        char* end = nullptr;
        long n = strtol(v.c_str(), &end, 0);
        if (end == v.c_str()) return def;
        return int(std::clamp<long>(n, lo, hi));
    }
}

void LoadPortSettings()
{
    g_settings = Settings();
    std::ifstream f(SettingsPath());
    if (!f) { PublishInputSettings(); Log("[settings] %s not found: defaults", SettingsPath().string().c_str()); return; }
    std::map<std::string, std::string> kv;
    std::string line, section;
    while (std::getline(f, line))
    {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') { section = Trim(line.substr(1, line.size() - 2)); continue; }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string v = Trim(line.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        kv[section + "." + Trim(line.substr(0, eq))] = v;
    }
    Settings& s = g_settings;
    auto get = [&](const char* k) -> const std::string* { auto it = kv.find(k); return it == kv.end() ? nullptr : &it->second; };
    auto B = [&](const char* k, bool& out) { if (auto* v = get(k)) out = ParseBool(*v, out); };
    auto I = [&](const char* k, int& out, int lo, int hi) { if (auto* v = get(k)) out = ParseInt(*v, out, lo, hi); };
    auto S = [&](const char* k, std::string& out) { if (auto* v = get(k)) out = *v; };
    B("display.fullscreen", s.fullscreen);
    I("display.monitor", s.monitor, 0, 16);
    I("display.window_width", s.windowWidth, 0, 16384);
    I("display.window_height", s.windowHeight, 0, 16384);
    I("display.last_x", s.lastX, -32768, 32767);
    I("display.last_y", s.lastY, -32768, 32767);
    I("display.last_width", s.lastW, 0, 16384);
    I("display.last_height", s.lastH, 0, 16384);
    B("display.stretch", s.stretch);
    B("display.vsync", s.vsync);
    I("graphics.render_scale", s.renderScale, 1, 4);
    I("graphics.msaa", s.msaa, 1, 4);
    if (s.msaa == 3) s.msaa = 2;
    B("graphics.fxaa", s.fxaa);
    I("graphics.anisotropy", s.anisotropy, 1, 16);
    B("graphics.hd_textures", s.hdTextures);
    B("gameplay.fps60", s.fps60);
    B("gameplay.magical_masters_dlc", s.magicalMastersDlc);
    B("gameplay.fps_counter", s.fpsCounter);
    B("gameplay.perf_overlay", s.perfOverlay);
    B("gameplay.trial", s.trial);
    S("gameplay.language", s.language);
    for (int i = 0; i < 16; i++)
    {
        std::string k = std::string("controls.button_") + kButtonNames[i];
        if (auto* v = get(k.c_str())) s.buttonMap[i] = uint16_t(ParseInt(*v, s.buttonMap[i], 0, 0xFFFF));
    }
    for (int i = 0; i < kKeyControlCount; i++)
    {
        std::string k = std::string("controls.key_") + kKeyControls[i].name;
        if (auto* v = get(k.c_str()))
        {
            int a = 0, b = 0;
            if (sscanf(v->c_str(), "%i , %i", &a, &b) >= 1) { s.keys[i][0] = std::clamp(a, 0, 255); s.keys[i][1] = std::clamp(b, 0, 255); }
        }
    }
    for (int i = 0; i < kShortcutCount; i++)
    {
        std::string k = std::string("controls.") + kShortcuts[i].iniKey;
        I(k.c_str(), s.shortcuts[i], 0, 255);
    }
    I("controls.deadzone", s.deadzone, 0, 90);
    B("controls.invert_lx", s.invertLX);
    B("controls.invert_ly", s.invertLY);
    B("controls.invert_rx", s.invertRX);
    B("controls.invert_ry", s.invertRY);
    B("gameplay.skip_intro", s.skipIntro);
    B("launcher.skip", s.skipLauncher);
    B("controls.mouse_aim", s.mouseAim);
    B("controls.mouse_aim_trajectory", s.mouseAimTrajectory);
    B("controls.hide_cursor_in_gameplay", s.hideCursorInGameplay);
    B("controls.confine_cursor", s.confineCursor);
    int p1In = int(s.p1Inputs), p2In = int(s.p2Inputs);
    I("controls.p1_inputs", p1In, 0, 31);
    I("controls.p2_inputs", p2In, 0, 31);
    // XInput bits 10/11 are reserved. Triggers are separate analog inputs.
    for (int bit = 0; bit < 16; ++bit)
    {
        if (bit == 10 || bit == 11) continue;
        if (s.buttonMap[bit] & 0x0C00)
        {
            s.buttonMap[bit] &= ~0x0C00;
            if (!s.buttonMap[bit]) s.buttonMap[bit] = uint16_t(1u << bit);
        }
    }
    S("controls.button_prompts", s.buttonPrompts);
    if (s.buttonPrompts != "auto" && s.buttonPrompts != "xbox" && s.buttonPrompts != "keyboard" &&
        s.buttonPrompts != "playstation" && s.buttonPrompts != "switch")
        s.buttonPrompts = "auto";
    s.p1Inputs = p1In ? uint32_t(p1In) : uint32_t(kInputKeyboard1 | kInputMouse);
    s.p2Inputs = uint32_t(p2In);
    // Older versions could give Key 1 back to P1 after it was assigned to P2.
    // Keep P2's explicit bindings if P1 still has a usable alternative.
    const uint32_t overlap = s.p1Inputs & s.p2Inputs & ~uint32_t(kInputMouse);
    if (overlap)
    {
        const uint32_t usable = s.mouseAim ? ~0u : ~uint32_t(kInputMouse);
        if (s.p1Inputs & ~overlap & usable)
            s.p1Inputs &= ~overlap;
        else
        {
            s.p2Inputs &= ~overlap;
            if (!(s.p2Inputs & usable))
            {
                // Split the keyboard instead of assuming another controller exists.
                uint32_t column = (s.p1Inputs & kInputKeyboard1) ? kInputKeyboard2 : kInputKeyboard1;
                s.p1Inputs &= ~column;
                s.p2Inputs |= column;
            }
        }
        Log("[settings] resolved shared devices: P1 %d -> %u, P2 %d -> %u", p1In, s.p1Inputs, p2In, s.p2Inputs);
    }
    B("extras.achievement_popups", s.achievementPopups);
    B("extras.popup_icon", s.popupIcon);
    S("extras.popup_sound", s.popupSound);
    I("extras.popup_volume", s.popupVolume, 0, 100);
    S("extras.update_mode", s.updateMode);
    if (s.updateMode != "ask" && s.updateMode != "auto" && s.updateMode != "off") s.updateMode = "ask";
    S("extras.last_update_check", s.lastUpdateCheck);
    PublishInputSettings();
    Log("[settings] loaded %s", SettingsPath().string().c_str());
}

bool SavePortSettings()
{
    const Settings& s = g_settings;
    std::ostringstream o;
    auto b = [](bool v) { return v ? "true" : "false"; };
    o << "# Peggle 2 recompiled: settings (written by the launcher; safe to edit by hand)\n\n";
    o << "[launcher]\nskip = " << b(s.skipLauncher) << "\n\n";
    o << "[display]\nfullscreen = " << b(s.fullscreen) << "\nmonitor = " << s.monitor
      << "\nwindow_width = " << s.windowWidth << "\nwindow_height = " << s.windowHeight
      << "\nlast_x = " << s.lastX << "\nlast_y = " << s.lastY << "\nlast_width = " << s.lastW << "\nlast_height = " << s.lastH
      << "\nstretch = " << b(s.stretch) << "\nvsync = " << b(s.vsync) << "\n\n";
    o << "[graphics]\nrender_scale = " << s.renderScale << "\nmsaa = " << s.msaa << "\nfxaa = " << b(s.fxaa)
      << "\nanisotropy = " << s.anisotropy << "\nhd_textures = " << b(s.hdTextures) << "\n\n";
    o << "[gameplay]\nfps60 = " << b(s.fps60) << "\nmagical_masters_dlc = " << b(s.magicalMastersDlc) << "\nfps_counter = " << b(s.fpsCounter) << "\nperf_overlay = " << b(s.perfOverlay)
      << "\ntrial = " << b(s.trial) << "\nlanguage = " << s.language << "\nskip_intro = " << b(s.skipIntro) << "\n\n";
    o << "[controls]\n";
    for (int i = 0; i < 16; i++)
        if (i != 10 && i != 11)
        {
            char buf[16];
            snprintf(buf, sizeof(buf), "0x%04X", s.buttonMap[i]);
            o << "button_" << kButtonNames[i] << " = " << buf << "\n";
        }
    for (int i = 0; i < kKeyControlCount; i++) o << "key_" << kKeyControls[i].name << " = " << s.keys[i][0] << ", " << s.keys[i][1] << "\n";
    for (int i = 0; i < kShortcutCount; i++) o << kShortcuts[i].iniKey << " = " << s.shortcuts[i] << "\n";
    o << "deadzone = " << s.deadzone << "\ninvert_lx = " << b(s.invertLX) << "\ninvert_ly = " << b(s.invertLY)
      << "\ninvert_rx = " << b(s.invertRX) << "\ninvert_ry = " << b(s.invertRY) << "\nmouse_aim = " << b(s.mouseAim)
      << "\nmouse_aim_trajectory = " << b(s.mouseAimTrajectory) << "\nhide_cursor_in_gameplay = " << b(s.hideCursorInGameplay)
      << "\nconfine_cursor = " << b(s.confineCursor)
      << "\np1_inputs = " << s.p1Inputs
      << "\np2_inputs = " << s.p2Inputs
      << "\nbutton_prompts = " << s.buttonPrompts << "\n\n";
    o << "[extras]\nachievement_popups = " << b(s.achievementPopups) << "\npopup_icon = " << b(s.popupIcon)
      << "\npopup_sound = \"" << s.popupSound << "\""
      << "\npopup_volume = " << s.popupVolume << "\nupdate_mode = " << s.updateMode
      << "\nlast_update_check = " << s.lastUpdateCheck << "\n";
    if (peggle2::update::WriteText(SettingsPath(), o.str())) return true;
    Log("[settings] cannot write settings, previous file retained");
    return false;
}

void ResetPortSettings() { g_settings = Settings(); PublishInputSettings(); }

void ApplySettingsToEnvironment()
{
    if (g_settings.fps60) peggle2::plat::SetEnvIfUnset("PEGGLE2_60FPS", "1");
}
