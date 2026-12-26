// Port settings: peggle2_settings.ini next to the executable (plain text, "key = value" in
// [sections]), edited by the launcher (launcher.cpp) or by hand. Read once at startup; the
// launcher writes it back. Environment variables (PEGGLE2_60FPS, ...) still override.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

struct InputSettings
{
    // [controls]
    // Controller remap: for each guest button (XINPUT bit order, see kButtonNames), the host
    // button that drives it.
    uint16_t buttonMap[16];
    // Keyboard bindings: virtual-key codes per guest control (kKeyControls order), 2 per control.
    int keys[24][2];
    // Window/overlay shortcut keys: virtual-key codes per ShortcutAction (0 = disabled).
    int shortcuts[5];
    int deadzone = 0;                  // percent of full stick travel ignored around centre
    bool invertLX = false, invertLY = false, invertRX = false, invertRY = false;
    bool mouseAim = true;              // aim at the mouse pointer, left click fires (mouse_aim.cpp)
    bool mouseAimTrajectory = true;    // true: the ball's path passes through the pointer; false: the barrel points at it
    bool hideCursorInGameplay = false; // hide the mouse pointer while a level is being played (shown in menus)
    bool confineCursor = false;        // keep the pointer inside the game window while it has focus
    // Bitmask of PlayerInputBits assigned to Player 1 and Player 2 (see Controls -> Players).
    uint32_t p1Inputs = 0x0Fu;         // Mouse | Key 1 | Key 2 | Controller 1
    uint32_t p2Inputs = 0x00u;         // None by default (assign in Controls -> Players for Local Duel)
    std::string buttonPrompts = "auto"; // auto, xbox, keyboard, playstation, switch

    InputSettings();
    bool operator==(const InputSettings&) const = default;
};

// The overlay owns the editable copy. Guest threads read published control bindings.
const InputSettings& GetInputSettings();
void PublishInputSettings();

struct Settings : InputSettings
{
    // [launcher]
    bool skipLauncher = false;         // start the game directly; the settings stay on F1 (settings_overlay.cpp)

    // [display]
    bool fullscreen = false;           // borderless fullscreen on `monitor` (F11 / Alt+Enter toggle)
    int monitor = 0;                   // 0 = primary, 1.. = others in enumeration order
    int windowWidth = 0, windowHeight = 0;   // 0 = fit to the screen
    int lastX = 0, lastY = 0, lastW = 0, lastH = 0;   // game window as it was last closed (0: none)
    bool stretch = false;              // fill the window instead of letterboxing to 16:9
    bool vsync = true;

    // [graphics]
    int renderScale = 1;               // internal resolution: 1 = 720p ... 4 = 2880p
    int msaa = 1;                      // 1, 2 or 4
    bool fxaa = false;
    int anisotropy = 16;               // texture filtering: 1 (off) .. 16
    bool hdTextures = true;            // use 1080p HD atlases from peggle2_hd.pack when installed

    // [gameplay]
    bool fps60 = true;                 // draw every logic update (60 fps); see hooks.cpp
    bool magicalMastersDlc = true;     // load Magical Masters DLC overlay (mods/magical_masters/main.rsb) when installed
    bool skipIntro = false;            // boot straight to the main menu (skip_intro.cpp)
    bool fpsCounter = false;           // F2
    bool perfOverlay = false;          // F3
    bool trial = false;                // run as the XBLA trial
    std::string language = "auto";    // auto, en, fr, de, es, it, ja, ...

    // [extras]
    bool achievementPopups = true;
    bool popupIcon = true;             // the achievement's picture in the pop-up (left of the text)
    std::string popupSound;            // empty = built-in chime, or a .wav path
    int popupVolume = 80;              // percent
    std::string updateMode = "ask";    // ask, auto, off
    std::string lastUpdateCheck;       // release tag seen last

};

// Guest controls in kKeyControls order (keyboard bindings) and the 16 XINPUT button bits.
extern const char* const kButtonNames[16];
struct KeyControl { const char* name; uint16_t button; int axis; int dir; };   // axis: 0 none, 1 LX, 2 LY, 3 RX, 4 RY, 5 LT, 6 RT
extern const KeyControl kKeyControls[];
extern const int kKeyControlCount;

// Input devices that can be assigned to Player 1 or Player 2 in Controls -> Players.
enum PlayerInputBits : uint32_t
{
    kInputNone        = 0,
    kInputMouse       = 1u << 0,
    kInputKeyboard1   = 1u << 1,   // 1st key column in Keyboard bindings
    kInputKeyboard2   = 1u << 2,   // 2nd key column in Keyboard bindings
    kInputController1 = 1u << 3,   // 1st detected host controller
    kInputController2 = 1u << 4,   // 2nd detected host controller
};

// Rebindable window/overlay shortcuts (0 = disabled).
enum ShortcutAction
{
    kShortcutSettings = 0,     // F1
    kShortcutFpsCounter,       // F2
    kShortcutPerfOverlay,      // F3
    kShortcutFullscreen,       // F11
    kShortcutScreenshot,       // F12
    kShortcutCount
};
struct ShortcutDef { const char* iniKey; const char* label; int defaultVk; };
extern const ShortcutDef kShortcuts[kShortcutCount];

Settings& GetSettings();
std::filesystem::path SettingsPath();
std::filesystem::path PortDir();           // folder of the executable
int PrepareInstall(const std::filesystem::path& input);   // --prepare (RecompLauncher), install.cpp
void LoadPortSettings();
bool SavePortSettings();
void ResetPortSettings();
// Apply settings that are environment switches elsewhere (PEGGLE2_60FPS ...), unless set already.
void ApplySettingsToEnvironment();
