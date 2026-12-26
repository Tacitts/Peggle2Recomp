// Settings overlay: the port's settings inside the game's frame (Dear ImGui, D3D12 + Win32
// backends), drawn by the renderer on its own thread, which also pumps the game window's messages.
//
// Also draws the F2 frame counter, the F3 performance overlay (with a frame-time graph) and the
// achievement pop-up over the game; those take no input and never change the pointer.
//
// Two uses: the start screen (RunBootSettings, before the game starts, over the title art the
// launcher captured; Play starts the game, launcher.skip goes straight to it next time) and F1
// while playing. The game keeps running underneath; while it is open the game gets no input (keys,
// mouse and controller go to the overlay) and the pointer is shown. Changes apply as they are made
// where the game reads them live (bindings, controller, mouse, VSync, stretch, texture filtering,
// FXAA); fullscreen and the F2/F3 overlays when it closes; the rest is marked as applying at the
// next start. Settings are saved to peggle2_settings.ini when it closes.
#include "runtime.h"
#include "platform.h"
#include "settings.h"
#include "settings_overlay.h"
#include "mouse_aim.h"
#include "area_nav.h"
#include "button_prompts.h"
#include "achievements.h"
#include "hd_pack.h"

#ifdef _WIN32
#include <d3d12.h>
#include <xinput.h>
#include <wincodec.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#else
#include <SDL.h>
#include <SDL_vulkan.h>
#include <vulkan/vulkan.h>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif
#ifdef PEGGLE2_HAVE_ZLIB
#include <zlib.h>
#endif
#endif

#include "imgui.h"
#ifdef _WIN32
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_win32.h"
#else
#include "backends/imgui_impl_sdl2.h"
#endif

#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <fstream>

void ClearHostKeys();   // input.cpp
bool PickGamePackage(void* owner, std::filesystem::path& file);                       // install.cpp
bool InstallGamePackageFrom(const std::filesystem::path& file, std::string& error);   // install.cpp
double InstallProgress();                                                             // install.cpp: 0..1 while installing
bool PickPs4Package(void* owner, std::filesystem::path& file);                        // install.cpp
bool IsPs4PkgFile(const std::filesystem::path& file);                                 // install.cpp
bool InstallPs4ContentFrom(const std::filesystem::path& ps4Input, const std::filesystem::path& gameDir,
                           int mode, std::string& summary, std::string& error);       // install.cpp
double Ps4InstallProgress(std::string* outStatus = nullptr);                          // install.cpp
void CancelPs4Install();                                                              // install.cpp
bool IsPs4InstallRunning();                                                           // install.cpp
void CheckForUpdates(bool interactive);                                               // updater.cpp
void CheckForUpdatesBackground();                                                     // updater.cpp
const char* PortVersion();                                                            // updater.cpp
#ifdef _WIN32
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

#include "font_roboto_medium.inc"

// Dialogs shown by the overlay for worker threads (OverlayMessage / OverlayAsk), one at a time.
namespace
{
    struct Dialog { std::string title, text; bool question = false; int answer = -1; };   // answer: -1 pending, 0 no/OK, 1 yes
    std::mutex g_dialogLock;
    std::condition_variable g_dialogCv;
    std::deque<Dialog*> g_dialogs;

    std::mutex g_updateLock;
    std::string g_availableUpdate;       // latest newer tag found by background check
    bool g_updateToastPending = false;
    uint64_t g_updateToastStart = 0;
    constexpr uint64_t kUpdateToastMs = 7000;
}

static int ShowDialog(const std::string& title, const std::string& text, bool question);
static constexpr char kDlcReinstallNotice[] =
    "Magical Masters update recommended (restores Jimmy's Trials music and level art). "
    "Choose \"Reinstall DLC only...\" on the start screen and select your original PS4 package. "
    "Your saves and base game stay intact.";

static void DrawDialogs();
static void RunAsync(std::function<void()> fn);
static void InstallFrom(const std::filesystem::path& file);
static void OpenFolder(const std::filesystem::path& p);
static void CreateDesktopShortcut();
static void StartTitleCapture(bool force);
static void LoadIcons();
static void PollBackground();
#ifndef _WIN32
static void RebuildVkFontTexture();
#endif

namespace
{
    bool g_ready = false;
    std::atomic<bool> g_open{ false }, g_closed{ false };
    std::atomic<bool> g_achOpen{ false };
    std::atomic<bool> g_achJustOpened{ false };
    std::atomic<bool> g_eatPadRelease{ false };   // suppress held B/A right after closing an overlay
    constexpr uint32_t kXnSysUi = 0x00000009;     // XN_SYS_UI: 1 = system UI shown, 0 = hidden
    int g_achFilter = 0;                          // 0 = All, 1 = Unlocked, 2 = Locked
    bool g_achResetScroll = false;
#ifdef _WIN32
    using OverlayTex = D3D12_GPU_DESCRIPTOR_HANDLE;
    HWND g_hwnd = nullptr;
    ID3D12DescriptorHeap* g_srvHeap = nullptr;
    ID3D12Resource* g_art = nullptr;       // userdata/launcher_title.png, the start screen's backdrop
    ID3D12Device* g_device = nullptr;
    ID3D12CommandQueue* g_queue = nullptr;
    std::vector<ID3D12Resource*> g_textures;   // kept alive while the process runs (art, icons)
    HANDLE g_capture = nullptr;            // the hidden run that captures the title art
#else
    struct OverlayTex { uint64_t ptr = 0; };
    struct VkOverlayTex
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet ds = VK_NULL_HANDLE;
    };
    struct VkOverlayVert
    {
        float x, y;
        float u, v;
        uint32_t col;
        uint32_t pad[3];
    };
    static_assert(sizeof(VkOverlayVert) == 32);
    struct VkOverlayDrawCmd
    {
        VkRect2D scissor{};
        VkDescriptorSet ds = VK_NULL_HANDLE;
        uint32_t firstIndex = 0;
        uint32_t elemCount = 0;
    };
    struct VkOverlayFrameBuf
    {
        VkBuffer stageBuf = VK_NULL_HANDLE;
        VkDeviceMemory stageMem = VK_NULL_HANDLE;
        uint8_t* stageMapped = nullptr;
        VkBuffer gpuBuf = VK_NULL_HANDLE;
        VkDeviceMemory gpuMem = VK_NULL_HANDLE;
        VkDeviceSize capacity = 0;
        VkDeviceSize idxOffset = 0;
        int fbW = 0, fbH = 0;
        float scale[2]{};
        float translate[2]{};
        bool hasDraw = false;
        std::vector<VkOverlayDrawCmd> cmds;
    };
    constexpr uint32_t kVkOverlayFrames = 2;
    void* g_hwnd = nullptr;
    SDL_Window* g_sdlWin = nullptr;
    VkPhysicalDevice g_vkPhys = VK_NULL_HANDLE;
    VkDevice g_vkDev = VK_NULL_HANDLE;
    uint32_t g_vkQueueFamily = 0;
    VkQueue g_vkQueue = VK_NULL_HANDLE;
    VkDescriptorPool g_vkPool = VK_NULL_HANDLE;
    VkDescriptorSetLayout g_vkDsLayout = VK_NULL_HANDLE;
    VkPipelineLayout g_vkPipeLayout = VK_NULL_HANDLE;
    VkShaderModule g_vkVertMod = VK_NULL_HANDLE;
    VkShaderModule g_vkFragMod = VK_NULL_HANDLE;
    VkPipeline g_vkPipe = VK_NULL_HANDLE;
    VkCommandPool g_vkCmdPool = VK_NULL_HANDLE;
    VkSampler g_vkSampler = VK_NULL_HANDLE;
    VkOverlayTex g_vkFontTex{};
    VkOverlayFrameBuf g_vkFrameBufs[kVkOverlayFrames]{};
    std::vector<VkOverlayTex> g_vkTextures;
    bool g_art = false;
    pid_t g_capturePid = -1;
    void* g_capture = nullptr;

    // Dear ImGui standard GLSL 450 vertex & fragment SPIR-V (aPos/aUV/aColor + uScale/uTranslate push constants).
    const uint32_t kVkOverlayVertSpv[] = {
        0x07230203,0x00010000,0x00080001,0x0000002e,0x00000000,0x00020011,0x00000001,0x0006000b,
        0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
        0x000a000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000b,0x0000000f,0x00000015,
        0x0000001b,0x0000001c,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
        0x00000000,0x00030005,0x00000009,0x00000000,0x00050006,0x00000009,0x00000000,0x6f6c6f43,
        0x00000072,0x00040006,0x00000009,0x00000001,0x00005655,0x00030005,0x0000000b,0x0074754f,
        0x00040005,0x0000000f,0x6c6f4361,0x0000726f,0x00030005,0x00000015,0x00565561,0x00060005,
        0x00000019,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x00000019,0x00000000,
        0x505f6c67,0x7469736f,0x006e6f69,0x00030005,0x0000001b,0x00000000,0x00040005,0x0000001c,
        0x736f5061,0x00000000,0x00060005,0x0000001e,0x73755075,0x6e6f4368,0x6e617473,0x00000074,
        0x00050006,0x0000001e,0x00000000,0x61635375,0x0000656c,0x00060006,0x0000001e,0x00000001,
        0x61725475,0x616c736e,0x00006574,0x00030005,0x00000020,0x00006370,0x00040047,0x0000000b,
        0x0000001e,0x00000000,0x00040047,0x0000000f,0x0000001e,0x00000002,0x00040047,0x00000015,
        0x0000001e,0x00000001,0x00050048,0x00000019,0x00000000,0x0000000b,0x00000000,0x00030047,
        0x00000019,0x00000002,0x00040047,0x0000001c,0x0000001e,0x00000000,0x00050048,0x0000001e,
        0x00000000,0x00000023,0x00000000,0x00050048,0x0000001e,0x00000001,0x00000023,0x00000008,
        0x00030047,0x0000001e,0x00000002,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,
        0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,0x00040017,
        0x00000008,0x00000006,0x00000002,0x0004001e,0x00000009,0x00000007,0x00000008,0x00040020,
        0x0000000a,0x00000003,0x00000009,0x0004003b,0x0000000a,0x0000000b,0x00000003,0x00040015,
        0x0000000c,0x00000020,0x00000001,0x0004002b,0x0000000c,0x0000000d,0x00000000,0x00040020,
        0x0000000e,0x00000001,0x00000007,0x0004003b,0x0000000e,0x0000000f,0x00000001,0x00040020,
        0x00000011,0x00000003,0x00000007,0x0004002b,0x0000000c,0x00000013,0x00000001,0x00040020,
        0x00000014,0x00000001,0x00000008,0x0004003b,0x00000014,0x00000015,0x00000001,0x00040020,
        0x00000017,0x00000003,0x00000008,0x0003001e,0x00000019,0x00000007,0x00040020,0x0000001a,
        0x00000003,0x00000019,0x0004003b,0x0000001a,0x0000001b,0x00000003,0x0004003b,0x00000014,
        0x0000001c,0x00000001,0x0004001e,0x0000001e,0x00000008,0x00000008,0x00040020,0x0000001f,
        0x00000009,0x0000001e,0x0004003b,0x0000001f,0x00000020,0x00000009,0x00040020,0x00000021,
        0x00000009,0x00000008,0x0004002b,0x00000006,0x00000028,0x00000000,0x0004002b,0x00000006,
        0x00000029,0x3f800000,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,
        0x00000005,0x0004003d,0x00000007,0x00000010,0x0000000f,0x00050041,0x00000011,0x00000012,
        0x0000000b,0x0000000d,0x0003003e,0x00000012,0x00000010,0x0004003d,0x00000008,0x00000016,
        0x00000015,0x00050041,0x00000017,0x00000018,0x0000000b,0x00000013,0x0003003e,0x00000018,
        0x00000016,0x0004003d,0x00000008,0x0000001d,0x0000001c,0x00050041,0x00000021,0x00000022,
        0x00000020,0x0000000d,0x0004003d,0x00000008,0x00000023,0x00000022,0x00050085,0x00000008,
        0x00000024,0x0000001d,0x00000023,0x00050041,0x00000021,0x00000025,0x00000020,0x00000013,
        0x0004003d,0x00000008,0x00000026,0x00000025,0x00050081,0x00000008,0x00000027,0x00000024,
        0x00000026,0x00050051,0x00000006,0x0000002a,0x00000027,0x00000000,0x00050051,0x00000006,
        0x0000002b,0x00000027,0x00000001,0x00070050,0x00000007,0x0000002c,0x0000002a,0x0000002b,
        0x00000028,0x00000029,0x00050041,0x00000011,0x0000002d,0x0000001b,0x0000000d,0x0003003e,
        0x0000002d,0x0000002c,0x000100fd,0x00010038
    };
    const uint32_t kVkOverlayFragSpv[] = {
        0x07230203,0x00010000,0x00080001,0x0000001e,0x00000000,0x00020011,0x00000001,0x0006000b,
        0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
        0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x0000000d,0x00030010,
        0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
        0x00000000,0x00040005,0x00000009,0x6c6f4366,0x0000726f,0x00030005,0x0000000b,0x00000000,
        0x00050006,0x0000000b,0x00000000,0x6f6c6f43,0x00000072,0x00040006,0x0000000b,0x00000001,
        0x00005655,0x00030005,0x0000000d,0x00006e49,0x00050005,0x00000016,0x78655473,0x65727574,
        0x00000000,0x00040047,0x00000009,0x0000001e,0x00000000,0x00040047,0x0000000d,0x0000001e,
        0x00000000,0x00040047,0x00000016,0x00000022,0x00000000,0x00040047,0x00000016,0x00000021,
        0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,
        0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,0x00000003,
        0x00000007,0x0004003b,0x00000008,0x00000009,0x00000003,0x00040017,0x0000000a,0x00000006,
        0x00000002,0x0004001e,0x0000000b,0x00000007,0x0000000a,0x00040020,0x0000000c,0x00000001,
        0x0000000b,0x0004003b,0x0000000c,0x0000000d,0x00000001,0x00040015,0x0000000e,0x00000020,
        0x00000001,0x0004002b,0x0000000e,0x0000000f,0x00000000,0x00040020,0x00000010,0x00000001,
        0x00000007,0x00090019,0x00000013,0x00000006,0x00000001,0x00000000,0x00000000,0x00000000,
        0x00000001,0x00000000,0x0003001b,0x00000014,0x00000013,0x00040020,0x00000015,0x00000000,
        0x00000014,0x0004003b,0x00000015,0x00000016,0x00000000,0x0004002b,0x0000000e,0x00000018,
        0x00000001,0x00040020,0x00000019,0x00000001,0x0000000a,0x00050036,0x00000002,0x00000004,
        0x00000000,0x00000003,0x000200f8,0x00000005,0x00050041,0x00000010,0x00000011,0x0000000d,
        0x0000000f,0x0004003d,0x00000007,0x00000012,0x00000011,0x0004003d,0x00000014,0x00000017,
        0x00000016,0x00050041,0x00000019,0x0000001a,0x0000000d,0x00000018,0x0004003d,0x0000000a,
        0x0000001b,0x0000001a,0x00050057,0x00000007,0x0000001c,0x00000017,0x0000001b,0x00050085,
        0x00000007,0x0000001d,0x00000012,0x0000001c,0x0003003e,0x00000009,0x0000001d,0x000100fd,
        0x00010038
    };
#endif
    ImFont* g_titleFont = nullptr;
    float g_fontScale = 0;                 // window height / 720 the font atlas was built for
    float g_dpiScale = 1.0f;               // drawable pixels / window points (e.g. 2.0 on macOS Retina)
    int g_captureRow = -1, g_captureSlot = 0;   // keyboard binding waiting for a key
    int g_captureShortcut = -1;            // shortcut binding waiting for a key
    std::atomic<bool> g_boot{ false };     // the start screen (before the game runs)
    std::atomic<bool> g_starting{ false }; // after Play on the start screen, until the first visible game frame
    std::atomic<int> g_bootResult{ 0 };    // 1 = Play, 2 = Quit
    OverlayTex g_artSrv{};
    float g_artW = 0, g_artH = 0;
#ifndef _WIN32
    size_t g_artVkIndex = SIZE_MAX;
    std::atomic<bool> g_releaseArtPending{ false };
#endif
    constexpr uint32_t kHeapSlots = 128;       // 0 font, 1 title art, 2.. achievement icons
    std::vector<OverlayTex> g_icons;           // per achievement (ptr 0: none)
    std::unordered_map<uint32_t, OverlayTex> g_iconCache;   // imageId -> cached texture handle
    uint32_t g_nextIconSlot = 2;
    bool g_iconsLoaded = false;
    std::filesystem::path g_startGameDir;       // the installed game (start screen)
    std::atomic<bool> g_gameFound{ false };
    std::atomic<bool> g_busy{ false };     // a dialog (install, file picker, update check) is open
    std::atomic<bool> g_installed{ false };    // set by the install worker: refresh on the render thread
    std::atomic<bool> g_dlcAchDirty{ false };  // refresh DLC achievement list & icons on main UI thread
    std::atomic<bool> g_dlcIconsReload{ false }; // reload DLC icon PNGs after a fresh PS4 DLC install
    uint64_t g_captureStart = 0;
    bool g_confirmReset = false;
    bool g_focusFirst = false;

    std::string KeyName(int vk)
    {
        if (vk <= 0) return "-";
        if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
        switch (vk)
        {
        case VK_LEFT: return "Left"; case VK_RIGHT: return "Right"; case VK_UP: return "Up"; case VK_DOWN: return "Down";
        case VK_SHIFT: return "Shift"; case VK_CONTROL: return "Ctrl"; case VK_MENU: return "Alt";
        case VK_RETURN: return "Enter"; case VK_SPACE: return "Space"; case VK_ESCAPE: return "Esc";
        case VK_TAB: return "Tab"; case VK_BACK: return "Backspace";
        case VK_INSERT: return "Insert"; case VK_DELETE: return "Delete";
        case VK_HOME: return "Home"; case VK_END: return "End";
        case VK_PRIOR: return "Page Up"; case VK_NEXT: return "Page Down";
        case VK_SNAPSHOT: return "Print Screen"; case VK_PAUSE: return "Pause";
        }
#ifdef _WIN32
        UINT sc = MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC);
        char buf[64] = "";
        if (sc && GetKeyNameTextA(LONG(sc << 16), buf, sizeof(buf)) > 0) return buf;
#else
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, char(vk));
        if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Num " + std::to_string(vk - VK_NUMPAD0);
        switch (vk)
        {
        case VK_OEM_MINUS: return "-"; case VK_OEM_PLUS: return "=";
        case VK_OEM_4: return "["; case VK_OEM_6: return "]";
        case VK_OEM_1: return ";"; case VK_OEM_7: return "'";
        case VK_OEM_COMMA: return ","; case VK_OEM_PERIOD: return ".";
        case VK_OEM_2: return "/"; case VK_OEM_5: return "\\";
        case VK_OEM_3: return "`";
        }
#endif
        return "Key " + std::to_string(vk);
    }

    std::string LabelWithShortcut(const char* text, int vk, const char* id)
    {
        if (vk > 0) return std::string(text) + " (" + KeyName(vk) + ")###" + id;
        return std::string(text) + "###" + id;
    }

    void BuildFonts(float scale, float dpiScale = 1.0f)
    {
        dpiScale = std::clamp(dpiScale, 1.0f, 3.0f);
        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->Clear();
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;   // static data
        cfg.OversampleH = 2;
        cfg.OversampleV = 2;
        io.Fonts->AddFontFromMemoryTTF((void*)kRobotoMedium, int(sizeof(kRobotoMedium)), 18.0f * scale * dpiScale, &cfg);
        g_titleFont = io.Fonts->AddFontFromMemoryTTF((void*)kRobotoMedium, int(sizeof(kRobotoMedium)), 22.0f * scale * dpiScale, &cfg);
        io.FontGlobalScale = 1.0f / dpiScale;
        g_dpiScale = dpiScale;

        ImGui::GetStyle() = ImGuiStyle();
        ImGui::StyleColorsDark();
        ImGuiStyle& st = ImGui::GetStyle();
        st.WindowRounding = 8.0f;
        st.ChildRounding = 6.0f;
        st.FrameRounding = 5.0f;
        st.PopupRounding = 6.0f;
        st.ScrollbarRounding = 6.0f;
        st.GrabRounding = 4.0f;
        st.TabRounding = 5.0f;
        st.WindowBorderSize = 1.0f;
        st.ChildBorderSize = 1.0f;
        st.FrameBorderSize = 0.0f;
        st.PopupBorderSize = 1.0f;
        st.WindowPadding = ImVec2(18, 16);
        st.FramePadding = ImVec2(10, 6);
        st.ItemSpacing = ImVec2(10, 8);
        st.ItemInnerSpacing = ImVec2(8, 5);
        st.ScrollbarSize = 11.0f;

        // Clean neutral dark charcoal palette with one restrained blue accent.
        ImVec4* c = st.Colors;
        c[ImGuiCol_Text]                 = ImVec4(0.93f, 0.94f, 0.96f, 1.00f);
        c[ImGuiCol_TextDisabled]         = ImVec4(0.56f, 0.59f, 0.65f, 1.00f);
        c[ImGuiCol_WindowBg]             = ImVec4(0.09f, 0.10f, 0.12f, 0.95f);
        c[ImGuiCol_ChildBg]              = ImVec4(0.11f, 0.12f, 0.14f, 0.65f);
        c[ImGuiCol_PopupBg]              = ImVec4(0.11f, 0.12f, 0.14f, 0.98f);
        c[ImGuiCol_Border]               = ImVec4(1.00f, 1.00f, 1.00f, 0.11f);
        c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_FrameBg]              = ImVec4(0.16f, 0.17f, 0.20f, 1.00f);
        c[ImGuiCol_FrameBgHovered]       = ImVec4(0.21f, 0.23f, 0.27f, 1.00f);
        c[ImGuiCol_FrameBgActive]        = ImVec4(0.25f, 0.28f, 0.33f, 1.00f);
        c[ImGuiCol_TitleBg]              = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
        c[ImGuiCol_TitleBgActive]        = ImVec4(0.09f, 0.10f, 0.12f, 1.00f);
        c[ImGuiCol_ScrollbarBg]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.30f, 0.32f, 0.37f, 0.70f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.40f, 0.43f, 0.49f, 0.85f);
        c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.50f, 0.54f, 0.62f, 1.00f);
        c[ImGuiCol_CheckMark]            = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
        c[ImGuiCol_SliderGrab]           = ImVec4(0.35f, 0.64f, 0.98f, 0.90f);
        c[ImGuiCol_SliderGrabActive]     = ImVec4(0.46f, 0.72f, 1.00f, 1.00f);
        c[ImGuiCol_Button]               = ImVec4(0.18f, 0.20f, 0.24f, 1.00f);
        c[ImGuiCol_ButtonHovered]        = ImVec4(0.24f, 0.27f, 0.32f, 1.00f);
        c[ImGuiCol_ButtonActive]         = ImVec4(0.28f, 0.32f, 0.38f, 1.00f);
        c[ImGuiCol_Header]               = ImVec4(0.22f, 0.38f, 0.62f, 0.65f);
        c[ImGuiCol_HeaderHovered]        = ImVec4(0.26f, 0.46f, 0.74f, 0.85f);
        c[ImGuiCol_HeaderActive]         = ImVec4(0.30f, 0.52f, 0.84f, 1.00f);
        c[ImGuiCol_Separator]            = ImVec4(1.00f, 1.00f, 1.00f, 0.10f);
        c[ImGuiCol_SeparatorHovered]     = ImVec4(1.00f, 1.00f, 1.00f, 0.22f);
        c[ImGuiCol_Tab]                  = ImVec4(0.13f, 0.14f, 0.17f, 1.00f);
        c[ImGuiCol_TabHovered]           = ImVec4(0.22f, 0.25f, 0.30f, 1.00f);
        c[ImGuiCol_TabSelected]          = ImVec4(0.20f, 0.36f, 0.58f, 1.00f);
        c[ImGuiCol_TabSelectedOverline]  = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
        c[ImGuiCol_PlotHistogram]        = ImVec4(0.35f, 0.64f, 0.98f, 1.00f);
        c[ImGuiCol_TableHeaderBg]        = ImVec4(0.14f, 0.15f, 0.18f, 1.00f);
        c[ImGuiCol_TableBorderStrong]    = ImVec4(1.00f, 1.00f, 1.00f, 0.12f);
        c[ImGuiCol_TableBorderLight]     = ImVec4(1.00f, 1.00f, 1.00f, 0.06f);
        c[ImGuiCol_TableRowBg]           = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_TableRowBgAlt]        = ImVec4(1.00f, 1.00f, 1.00f, 0.03f);

        st.ScaleAllSizes(scale);
        g_fontScale = scale;
#ifdef _WIN32
        ImGui_ImplDX12_InvalidateDeviceObjects();   // the font texture is rebuilt by the next NewFrame
#else
        if (g_vkDev != VK_NULL_HANDLE)
            RebuildVkFontTexture();
#endif
    }

    bool Combo(const char* label, int* value, const std::initializer_list<std::pair<const char*, int>>& items)
    {
        const char* current = "?";
        for (auto& [name, v] : items) if (v == *value) current = name;
        bool changed = false;
        if (ImGui::BeginCombo(label, current))
        {
            for (auto& [name, v] : items)
                if (ImGui::Selectable(name, v == *value)) { *value = v; changed = true; }
            ImGui::EndCombo();
        }
        return changed;
    }

    // Explanations: under the option they belong to, indented, in full sentences.
    void Hint(const char* text)
    {
        ImGui::Indent();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", text);
        ImGui::PopTextWrapPos();
        ImGui::Unindent();
    }

    // Options the game reads only when it starts. Not shown on the start screen: there, every
    // setting is in place when Play starts the game.
    void RestartNote()
    {
        if (g_boot.load()) return;
        ImGui::SameLine();
        ImGui::TextDisabled("(takes effect the next time the game starts)");
    }

    void MouseControls(Settings& s)
    {
        ImGui::SeparatorText("Aiming and clicking");
        ImGui::Checkbox("Aim and click with the mouse", &s.mouseAim);
        Hint("Left click fires or clicks menus. Right click speeds up pegs in-game, or goes back in menus.");
        Hint("Scroll wheel fine-aims during play and jumps worlds in Adventure (also hold Left/Right, LB/RB, Q/E, 1-8, or the world bar).");
        ImGui::BeginDisabled(!s.mouseAim);
        ImGui::Checkbox("Ball path passes through the pointer", &s.mouseAimTrajectory);
        Hint("When off, the cannon points straight at the pointer instead.");
        ImGui::EndDisabled();
        ImGui::SeparatorText("Pointer");
        ImGui::Checkbox("Hide the pointer during gameplay", &s.hideCursorInGameplay);
        Hint("It stays visible in menus and while the game is paused.");
        ImGui::Checkbox("Keep the pointer inside the game window", &s.confineCursor);
        Hint("Released while the game is in the background (Alt+Tab) or minimized.");
    }

    void PlayersControls(Settings& s)
    {
        Hint("Assign input devices to Player 1 and Player 2 for Local Duel. Leave Player 2 empty for single-player.");
        bool c1 = IsHostControllerConnected(0);
        bool c2 = IsHostControllerConnected(1);
        std::string c1Name = c1 ? HostControllerName(0) : "";
        std::string c2Name = c2 ? HostControllerName(1) : "";

        auto drawPlayer = [&](const char* title, const char* idPrefix, uint32_t& mine, uint32_t& other) {
            ImGui::SeparatorText(title);
            auto toggle = [&](const char* label, uint32_t bit, bool exclusive) {
                bool on = (mine & bit) != 0;
                std::string full = std::string(label) + "##" + idPrefix;
                // Keep one P1 device without silently reassigning a P2 keyboard.
                bool lastP1 = s.p1Inputs == bit && ((&mine == &s.p1Inputs && on) ||
                                                     (&other == &s.p1Inputs && !on && exclusive));
                ImGui::BeginDisabled(lastP1);
                if (ImGui::Checkbox(full.c_str(), &on))
                {
                    if (on)
                    {
                        mine |= bit;
                        if (exclusive) other &= ~bit;
                    }
                    else
                    {
                        mine &= ~bit;
                    }
                }
                ImGui::EndDisabled();
            };
            toggle("Mouse", kInputMouse, false);
            ImGui::SameLine(ImGui::GetFontSize() * 11);
            toggle("Keyboard (Key 1)", kInputKeyboard1, true);
            ImGui::SameLine(ImGui::GetFontSize() * 23);
            toggle("Keyboard (Key 2)", kInputKeyboard2, true);

            std::string c1Label = c1 ? ("Controller 1 (" + c1Name + ")") : "Controller 1 (not detected)";
            std::string c2Label = c2 ? ("Controller 2 (" + c2Name + ")") : "Controller 2 (not detected)";
            toggle(c1Label.c_str(), kInputController1, true);
            toggle(c2Label.c_str(), kInputController2, true);
        };

        drawPlayer("Player 1", "p1", s.p1Inputs, s.p2Inputs);
        drawPlayer("Player 2", "p2", s.p2Inputs, s.p1Inputs);
        Hint("Keep at least one device assigned to Player 1. A shared mouse follows the active turn.");
    }

    void ControllerControls(Settings& s)
    {
        ImGui::SeparatorText("Stick");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        Combo("Stick deadzone", &s.deadzone, { { "None (game decides)", 0 }, { "5%", 5 }, { "10%", 10 }, { "15%", 15 }, { "20%", 20 }, { "25%", 25 }, { "30%", 30 } });
        Hint("Increase if the cannon drifts when the stick is centered.");
        ImGui::Checkbox("Invert aim X", &s.invertLX);
        ImGui::SameLine(ImGui::GetFontSize() * 10);
        ImGui::Checkbox("Invert aim Y", &s.invertLY);

        ImGui::SeparatorText("Button mapping");
        Hint("Choose which of your controller's buttons acts as each game button.");
        if (ImGui::BeginTable("pad", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        {
            ImGui::TableSetupColumn("Game button");
            ImGui::TableSetupColumn("Your button");
            ImGui::TableHeadersRow();
            for (int b = 0; b < 16; b++)
            {
                if (b == 10 || b == 11 || !kButtonNames[b] || !*kButtonNames[b]) continue;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(kButtonNames[b]);
                ImGui::TableNextColumn();
                int cur = -1;
                for (int h = 0; h < 16; h++) if (s.buttonMap[b] & (1u << h)) { cur = h; break; }
                ImGui::SetNextItemWidth(-FLT_MIN);
                std::string id = "##pad" + std::to_string(b);
                if (ImGui::BeginCombo(id.c_str(), cur < 0 ? "(none)" : kButtonNames[cur]))
                {
                    if (ImGui::Selectable("(none)", cur < 0)) s.buttonMap[b] = 0;
                    for (int h = 0; h < 16; h++)
                        if (h != 10 && h != 11 && kButtonNames[h] && *kButtonNames[h] && ImGui::Selectable(kButtonNames[h], cur == h)) s.buttonMap[b] = uint16_t(1u << h);
                    ImGui::EndCombo();
                }
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Default buttons")) for (int i = 0; i < 16; i++) s.buttonMap[i] = uint16_t(1u << i);
    }

    void KeyboardControls(Settings& s)
    {
        Hint(g_captureRow >= 0 ? "Press a key for the highlighted control. Esc cancels, Delete clears it."
                               : "Click a key to change it.");
        auto owner = [&](uint32_t column) {
            return (s.p1Inputs & column) ? "Player 1" : (s.p2Inputs & column) ? "Player 2" : "Unassigned";
        };
        ImGui::Text("Key 1   %s      Key 2   %s", owner(kInputKeyboard1), owner(kInputKeyboard2));
        auto assigned = [&](int row) {
            return ((s.p1Inputs & kInputKeyboard1) && s.keys[row][0]) ||
                   ((s.p1Inputs & kInputKeyboard2) && s.keys[row][1]);
        };
        if (!assigned(10) || !assigned(14) || !assigned(15))
            Hint("Player 1 is missing keyboard aim or fire controls. Check the columns enabled under Players.");
        if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        {
            ImGui::TableSetupColumn("Control");
            ImGui::TableSetupColumn("Key 1");
            ImGui::TableSetupColumn("Key 2");
            ImGui::TableHeadersRow();
            for (int i = 0; i < kKeyControlCount; i++)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(kKeyControls[i].name);
                for (int k = 0; k < 2; k++)
                {
                    ImGui::TableNextColumn();
                    bool capturing = g_captureRow == i && g_captureSlot == k;
                    std::string label = (capturing ? std::string("...") : KeyName(s.keys[i][k])) + "##k" + std::to_string(i) + "_" + std::to_string(k);
                    if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.1f, 1));
                    if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0))) { g_captureRow = i; g_captureSlot = k; g_captureShortcut = -1; }
                    if (capturing) ImGui::PopStyleColor();
                }
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Default keys")) { g_captureRow = -1; Settings d; memcpy(s.keys, d.keys, sizeof(d.keys)); }
    }

    void ShortcutControls(Settings& s)
    {
        Hint(g_captureShortcut >= 0 ? "Press a key for the highlighted shortcut. Esc cancels, Delete disables it."
                                    : "Click a key to rebind it, or click Disable to turn a shortcut off.");
        if (ImGui::BeginTable("shortcuts", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        {
            ImGui::TableSetupColumn("Shortcut", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("##clear", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.0f);
            ImGui::TableHeadersRow();
            for (int i = 0; i < kShortcutCount; i++)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(kShortcuts[i].label);
                ImGui::TableNextColumn();
                bool capturing = g_captureShortcut == i;
                std::string keyText = capturing ? std::string("...")
                                                : (s.shortcuts[i] > 0 ? KeyName(s.shortcuts[i]) : std::string("Disabled"));
                std::string label = keyText + "##sc" + std::to_string(i);
                if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.1f, 1));
                if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0))) { g_captureShortcut = i; g_captureRow = -1; }
                if (capturing) ImGui::PopStyleColor();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(s.shortcuts[i] == 0);
                std::string clr = "Disable##sc_clr" + std::to_string(i);
                if (ImGui::Button(clr.c_str(), ImVec2(-FLT_MIN, 0)))
                {
                    s.shortcuts[i] = 0;
                    if (i == kShortcutSettings) s.skipLauncher = false;
                    if (g_captureShortcut == i) g_captureShortcut = -1;
                }
                ImGui::EndDisabled();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Default shortcuts"))
        {
            g_captureShortcut = -1;
            for (int i = 0; i < kShortcutCount; i++) s.shortcuts[i] = kShortcuts[i].defaultVk;
        }
        ImGui::SameLine();
        if (ImGui::Button("Disable all"))
        {
            g_captureShortcut = -1;
            for (int i = 0; i < kShortcutCount; i++) s.shortcuts[i] = 0;
            s.skipLauncher = false;
        }
        Hint("Alt+Enter also toggles fullscreen, and Esc closes the in-game settings overlay.");
        Hint("Hold Shift at launch (or pass --launcher) to open the start screen even when it is skipped.");
        if (s.shortcuts[kShortcutSettings] == 0)
            Hint("The start screen stays enabled while the Settings overlay shortcut is disabled.");
    }

    void ControlsTab(Settings& s, float footerH)
    {
        static const std::pair<const char*, const char*> promptModes[] = {
            { "Auto (last device used)", "auto" },
            { "Xbox controller",         "xbox" },
            { "Keyboard keys",           "keyboard" },
            { "PlayStation",             "playstation" },
            { "Nintendo Switch",         "switch" },
        };
        const char* curPrompt = promptModes[0].first;
        for (auto& [name, code] : promptModes)
            if (s.buttonPrompts == code) curPrompt = name;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Button prompts");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        if (ImGui::BeginCombo("##button_prompts", curPrompt))
        {
            for (auto& [name, code] : promptModes)
                if (ImGui::Selectable(name, s.buttonPrompts == code)) s.buttonPrompts = code;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(updates live for remapped buttons & keys)");
        if (s.buttonPrompts == "switch")
            Hint("Switch labels follow the physical button positions. The bottom button is B and the right button is A.");

        if (ImGui::BeginTabBar("controls_tabs"))
        {
            if (ImGui::BeginTabItem("Mouse"))
            {
                g_captureRow = -1;
                g_captureShortcut = -1;
                ImGui::BeginChild("c_mouse", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                MouseControls(s);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Controller"))
            {
                g_captureRow = -1;
                g_captureShortcut = -1;
                ImGui::BeginChild("c_pad", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                ControllerControls(s);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Keyboard"))
            {
                g_captureShortcut = -1;
                ImGui::BeginChild("c_keys", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                KeyboardControls(s);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Players"))
            {
                g_captureRow = -1;
                g_captureShortcut = -1;
                ImGui::BeginChild("c_players", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                PlayersControls(s);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Shortcuts"))
            {
                g_captureRow = -1;
                ImGui::BeginChild("c_shortcuts", ImVec2(0, -footerH), ImGuiChildFlags_Borders);
                ShortcutControls(s);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }

    void DisplayTab(Settings& s)
    {
        ImGui::SeparatorText("Window and frame rate");
        std::string fsLabel = LabelWithShortcut("Fullscreen", s.shortcuts[kShortcutFullscreen], "fullscreen");
        ImGui::Checkbox(fsLabel.c_str(), &s.fullscreen);
        ImGui::Checkbox("Stretch to the window (no bars)", &s.stretch);
        ImGui::Checkbox("VSync", &s.vsync);
        ImGui::Checkbox("60 fps (game speed unchanged)", &s.fps60);
        RestartNote();
        ImGui::SeparatorText("Graphics");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        Combo("Render resolution", &s.renderScale, { { "Window size", 1 }, { "2x (supersampled)", 2 }, { "3x (supersampled)", 3 }, { "4x (supersampled)", 4 } });
        ImGui::Checkbox("FXAA", &s.fxaa);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        Combo("Texture filtering", &s.anisotropy, { { "Bilinear", 1 }, { "2x anisotropic", 2 }, { "4x anisotropic", 4 }, { "8x anisotropic", 8 }, { "16x anisotropic", 16 } });
        ImGui::Checkbox("1080p HD textures (PS4 pack)", &s.hdTextures);
        if (!peggle2::hd::PackExists())
            Hint("Drop your PS4 CUSA00743 fPKG onto the start screen or click 'PS4 DLC & HD...' to build it.");
    }

    void GameplayTab(Settings& s)
    {
        ImGui::SeparatorText("General");
        ImGui::Checkbox("Skip the intro (start at the main menu)", &s.skipIntro);
        RestartNote();
        if (ImGui::Checkbox("Enable Magical Masters DLC (when installed)", &s.magicalMastersDlc))
            g_dlcAchDirty = true;
        RestartNote();
        if (MagicalMastersDlcIncompatible(g_startGameDir))
        {
            ImGui::Indent();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f),
                "Your installed Magical Masters DLC is incompatible with this version and was disabled. Reinstall the DLC from your PS4 package on the start screen.");
            ImGui::PopTextWrapPos();
            ImGui::Unindent();
        }
        else if (MagicalMastersDlcNeedsUpdate(g_startGameDir))
        {
            ImGui::Indent();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.42f, 1.0f),
                "%s", kDlcReinstallNotice);
            ImGui::PopTextWrapPos();
            ImGui::Unindent();
        }
        static const std::pair<const char*, const char*> langs[] = { { "System default", "auto" }, { "English", "en" }, { "French", "fr" },
                                                                    { "German", "de" }, { "Spanish", "es" }, { "Italian", "it" }, { "Portuguese", "pt" } };
        const char* cur = s.language.c_str();
        for (auto& [name, code] : langs) if (s.language == code) cur = name;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::BeginCombo("Language", cur))
        {
            for (auto& [name, code] : langs) if (ImGui::Selectable(name, s.language == code)) s.language = code;
            ImGui::EndCombo();
        }
        RestartNote();
        int trial = s.trial ? 1 : 0;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (Combo("Edition", &trial, { { "Full game", 0 }, { "Trial", 1 } })) s.trial = trial != 0;
        RestartNote();
        Hint("Trial plays the game as its Xbox Live Arcade demo.");
        ImGui::SeparatorText("HUD and shortcuts");
        std::string fpsLabel = LabelWithShortcut("Frame counter", s.shortcuts[kShortcutFpsCounter], "fps_counter");
        std::string perfLabel = LabelWithShortcut("Performance overlay", s.shortcuts[kShortcutPerfOverlay], "perf_overlay");
        ImGui::Checkbox(fpsLabel.c_str(), &s.fpsCounter);
        ImGui::Checkbox(perfLabel.c_str(), &s.perfOverlay);
        std::string summary;
        auto addSummary = [&](int vk, const char* desc, const char* alt = nullptr) {
            if (vk <= 0 && !alt) return;
            if (!summary.empty()) summary += "  ";
            if (vk > 0 && alt) summary += KeyName(vk) + " or " + alt + ": " + desc + ".";
            else if (vk > 0) summary += KeyName(vk) + ": " + desc + ".";
            else summary += std::string(alt) + ": " + desc + ".";
        };
        addSummary(s.shortcuts[kShortcutSettings], "settings");
        addSummary(s.shortcuts[kShortcutFpsCounter], "frame counter");
        addSummary(s.shortcuts[kShortcutPerfOverlay], "performance overlay");
        addSummary(s.shortcuts[kShortcutFullscreen], "fullscreen", "Alt+Enter");
        addSummary(s.shortcuts[kShortcutScreenshot], "screenshot");
        Hint(summary.c_str());
        Hint("Rebind or disable shortcuts under Controls > Shortcuts.");
    }

    void AchievementsTab(Settings& s)
    {
        const auto& list = Achievements();
        if (list.empty())
        {
            ImGui::TextUnformatted(g_gameFound.load() ? "Loading achievements..."
                                                      : "Achievements appear here once the game files are installed.");
        }
        else
        {
            if (!g_iconsLoaded) LoadIcons();
            uint32_t total = 0, score = 0, unlocked = 0;
            for (auto& a : list) { total += a.gamerscore; if (a.unlockedAt) { unlocked++; score += a.gamerscore; } }
            ImGui::Text("%u of %zu unlocked  -  %u of %u G", unlocked, list.size(), score, total);
            float icon = ImGui::GetFontSize() * 2.2f;
            if (ImGui::BeginTable("ach", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY,
                                  ImVec2(0, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 3.8f)))
            {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Achievement", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 1.6f);
                ImGui::TableSetupColumn("G", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 2);
                ImGui::TableSetupColumn("Unlocked", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.5f);
                ImGui::TableHeadersRow();
                for (size_t i = 0; i < list.size(); i++)
                {
                    const AchievementDef& a = list[i];
                    bool hide = a.secret && !a.unlockedAt;
                    ImGui::TableNextRow(0, icon);
                    ImGui::TableNextColumn();
                    if (i < g_icons.size() && g_icons[i].ptr)
                    {
                        ImVec4 tint = a.unlockedAt ? ImVec4(1, 1, 1, 1) : ImVec4(0.45f, 0.45f, 0.45f, 1);
                        ImGui::Image(ImTextureID(g_icons[i].ptr), ImVec2(icon, icon), ImVec2(0, 0), ImVec2(1, 1), tint);
                        ImGui::SameLine();
                    }
                    ImGui::TextWrapped("%s", hide ? "Secret achievement" : a.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextWrapped("%s", hide ? "Keep playing to unlock it."
                                                  : (a.unlockedAt || a.lockedDescription.empty() ? a.description : a.lockedDescription).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", a.gamerscore);
                    ImGui::TableNextColumn();
                    if (a.unlockedAt)
                    {
                        time_t t = time_t(a.unlockedAt);
                        tm lt{};
                        peggle2::plat::LocalTimeSafe(t, lt);
                        char when[32];
                        strftime(when, sizeof(when), "%Y-%m-%d", &lt);
                        ImGui::TextUnformatted(when);
                    }
                    else ImGui::TextDisabled("-");
                }
                ImGui::EndTable();
            }
        }
        ImGui::Checkbox("Pop-up when an achievement unlocks", &s.achievementPopups);
        ImGui::BeginDisabled(!s.achievementPopups);
        ImGui::SameLine();
        ImGui::Checkbox("With its picture", &s.popupIcon);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
        Combo("Volume", &s.popupVolume, { { "Silent", 0 }, { "25%", 25 }, { "50%", 50 }, { "80%", 80 }, { "100%", 100 } });
        std::string soundLabel = s.popupSound.empty() ? "built-in chime" : std::filesystem::path(s.popupSound).filename().string();
        ImGui::Text("Sound: %s", soundLabel.c_str());
        ImGui::SameLine();
        ImGui::BeginDisabled(g_busy.load());
        if (ImGui::Button("Choose .wav..."))
            RunAsync([] {
#ifdef _WIN32
                wchar_t file[MAX_PATH] = L"";
                OPENFILENAMEW ofn{ sizeof(ofn) };
                ofn.hwndOwner = g_hwnd;
                ofn.lpstrFilter = L"WAV sound (*.wav)\0*.wav\0";
                ofn.lpstrFile = file;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
                if (!GetOpenFileNameW(&ofn)) return;
                int n = WideCharToMultiByte(CP_UTF8, 0, file, -1, nullptr, 0, nullptr, nullptr);
                std::string u(size_t(n - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, file, -1, u.data(), n, nullptr, nullptr);
                GetSettings().popupSound = u;
#else
                std::filesystem::path file;
                if (peggle2::plat::PickFilePosix("Select WAV sound", file, "WAV sound", "*.wav"))
                    GetSettings().popupSound = file.string();
#endif
            });
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Built-in chime")) s.popupSound.clear();
        if (ImGui::Button("Test pop-up")) PreviewAchievementPopup();
        ImGui::SameLine();
        ImGui::TextDisabled("Shows a sample pop-up with the sound above. Nothing is unlocked.");
        ImGui::EndDisabled();
    }

    void AboutTab(Settings& s)
    {
        ImGui::TextUnformatted("Peggle 2 recompiled: a native PC port of the Xbox 360 game, made by static recompilation.");
        Hint("It needs your own copy of the Xbox Live Arcade game. Saves and settings stay on this PC.");
        ImGui::Text("Version %s", PortVersion());
        ImGui::SeparatorText("Updates");
        static const std::pair<const char*, const char*> modes[] = { { "Ask before updating", "ask" }, { "Update automatically", "auto" }, { "Off", "off" } };
        const char* cur = s.updateMode.c_str();
        for (auto& [name, code] : modes) if (s.updateMode == code) cur = name;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
        if (ImGui::BeginCombo("Updates", cur))
        {
            for (auto& [name, code] : modes) if (ImGui::Selectable(name, s.updateMode == code)) s.updateMode = code;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        std::string avail;
        {
            std::lock_guard<std::mutex> lk(g_updateLock);
            avail = g_availableUpdate;
        }
        ImGui::BeginDisabled(g_busy.load());
        const char* btnLabel = !avail.empty() ? (g_boot.load() ? "Update now" : "Update & restart") : "Check now";
        if (ImGui::Button(btnLabel)) RunAsync([] { SavePortSettings(); CheckForUpdates(true); });
        ImGui::EndDisabled();
        if (!avail.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.9f, 0.6f, 1));
            ImGui::Text("Version %s is available.", avail.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::SeparatorText("Folders");
        if (ImGui::Button("Save folder")) OpenFolder(PortDir() / "userdata");
        ImGui::SameLine();
        if (ImGui::Button("Game folder")) OpenFolder(g_gameFound.load() ? g_startGameDir : PortDir());
        ImGui::SameLine();
        if (ImGui::Button("Logs")) OpenFolder(PortDir());
        ImGui::SameLine();
        if (ImGui::Button("Crash reports")) OpenFolder(PortDir() / "crashes");
        ImGui::SameLine();
        if (ImGui::Button("Settings file"))
        {
            SavePortSettings();
#ifdef _WIN32
            ShellExecuteW(nullptr, L"open", L"notepad.exe", SettingsPath().wstring().c_str(), nullptr, SW_SHOWNORMAL);
#else
            peggle2::plat::OpenExternal(SettingsPath());
#endif
        }
        ImGui::SeparatorText("Maintenance");
        if (g_boot.load())
        {
            ImGui::BeginDisabled(!g_gameFound.load() || g_capture != nullptr);
            if (ImGui::Button(g_capture ? "Capturing the title art..." : "Recapture title art")) StartTitleCapture(true);
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        ImGui::BeginDisabled(g_busy.load());
        if (ImGui::Button("Create desktop shortcut")) RunAsync([] { CreateDesktopShortcut(); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Reset all settings")) g_confirmReset = true;
        if (g_confirmReset) { ImGui::OpenPopup("Reset all settings?"); g_confirmReset = false; }
        if (ImGui::BeginPopupModal("Reset all settings?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextUnformatted("Every setting goes back to its default, key bindings included.");
            if (ImGui::Button("Reset")) { ResetPortSettings(); ImGui::CloseCurrentPopup(); }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }

    // Start screen: whether the game is installed, and installing it from the player's package.
    void InstallStatus()
    {
        bool found = g_gameFound.load();
        double progress = InstallProgress();
        std::string ps4Status;
        double ps4Prog = Ps4InstallProgress(&ps4Status);
        if (progress >= 0)
        {
            char label[48];
            snprintf(label, sizeof(label), "Installing... %.0f%%", progress * 100);
            ImGui::ProgressBar(float(progress), ImVec2(-FLT_MIN, 0), label);
        }
        else if (ps4Prog >= 0)
        {
            char label[160];
            snprintf(label, sizeof(label), "%s (%.0f%%)", ps4Status.c_str(), ps4Prog * 100);
            ImGui::ProgressBar(float(ps4Prog), ImVec2(-FLT_MIN, 0), label);
        }
        else
        {
            const char* btnLabel = found ? "Reinstall from package..." : "Install from package...";
            const char* hdLabel = (peggle2::hd::PackExists() || MagicalMastersInstalled(g_startGameDir))
                ? "PS4 DLC & HD..." : "Install PS4 DLC & HD...";
            const char* scLabel = "Desktop shortcut";
            float padX = ImGui::GetStyle().FramePadding.x * 2.0f + 6.0f * g_fontScale;
            float btnW = ImGui::CalcTextSize(btnLabel).x + padX;
            float hdW = found ? (ImGui::CalcTextSize(hdLabel).x + padX) : 0.0f;
            float scW = found ? (ImGui::CalcTextSize(scLabel).x + padX) : 0.0f;
            float sp = ImGui::GetStyle().ItemSpacing.x;
            float totalRight = btnW + (found ? hdW + scW + sp * 2.0f : 0.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::PushStyleColor(ImGuiCol_Text, found ? ImVec4(0.55f, 0.88f, 0.62f, 1.0f) : ImVec4(0.95f, 0.78f, 0.42f, 1.0f));
            ImGui::TextUnformatted(found ? "Ready to play." : "Game files needed: install from your Peggle 2 package.");
            ImGui::PopStyleColor();
            ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f * g_fontScale, ImGui::GetContentRegionMax().x - totalRight));
            ImGui::BeginDisabled(g_busy.load());
            if (found)
            {
                auto pickAndInstall = [](int mode) {
                    RunAsync([mode] {
                        std::filesystem::path file;
                        if (PickPs4Package(g_hwnd, file))
                        {
                            std::filesystem::path gameDir = g_startGameDir.empty() ? (PortDir() / "game") : g_startGameDir;
                            std::string summary, error;
                            if (InstallPs4ContentFrom(file, gameDir, mode, summary, error))
                            {
                                g_dlcIconsReload = true;
                                g_dlcAchDirty = true;
                                OverlayMessage("PS4 content installed", summary);
                            }
                            else
                            {
                                OverlayMessage("PS4 install failed", error);
                            }
                        }
                    });
                };
                if (ImGui::Button(hdLabel, ImVec2(hdW, 0)))
                    ImGui::OpenPopup("ps4_install_mode");
                if (ImGui::BeginPopup("ps4_install_mode"))
                {
                    const bool hasDlc = MagicalMastersInstalled(g_startGameDir);
                    const bool dlcIncompat = MagicalMastersDlcIncompatible(g_startGameDir);
                    const bool dlcOld = MagicalMastersDlcNeedsUpdate(g_startGameDir);
                    const bool hasHd  = peggle2::hd::PackExists();
                    const bool dlcOn  = GetSettings().magicalMastersDlc;
                    const bool hdOn   = GetSettings().hdTextures;

                    auto statusLine = [](const char* label, bool installed, bool enabled, bool incompat, bool outdated) {
                        ImGui::TextUnformatted(label);
                        ImGui::SameLine();
                        if (!installed)
                            ImGui::TextColored(ImVec4(0.62f, 0.65f, 0.70f, 1.0f), "Not installed");
                        else if (incompat)
                            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, 1.0f), "Installed (reinstall required)");
                        else if (outdated)
                            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.42f, 1.0f), enabled ? "Installed (update recommended)" : "Installed (disabled, update recommended)");
                        else if (enabled)
                            ImGui::TextColored(ImVec4(0.55f, 0.88f, 0.62f, 1.0f), "Installed");
                        else
                            ImGui::TextColored(ImVec4(0.95f, 0.78f, 0.42f, 1.0f), "Installed (disabled in Settings)");
                    };
                    statusLine("Magical Masters DLC:", hasDlc, dlcOn, dlcIncompat, dlcOld);
                    statusLine("1080p HD Textures:  ", hasHd, hdOn, false, false);
                    ImGui::Separator();

                    const char* bothLbl = (hasDlc && hasHd)
                        ? "Reinstall Magical Masters DLC + 1080p HD"
                        : "Install Magical Masters DLC + 1080p HD (Recommended)";
                    const char* dlcLbl = hasDlc
                        ? "Reinstall Magical Masters DLC only"
                        : "Install Magical Masters DLC only (Windy, Jimmy, audio, achievements)";
                    const char* hdItemLbl = hasHd
                        ? "Reinstall 1080p HD textures only"
                        : "Install 1080p HD textures only (works on vanilla)";
                    if (ImGui::MenuItem(bothLbl)) pickAndInstall(0);
                    if (ImGui::MenuItem(dlcLbl)) pickAndInstall(1);
                    if (ImGui::MenuItem(hdItemLbl)) pickAndInstall(2);
                    ImGui::EndPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(scLabel, ImVec2(scW, 0))) RunAsync([] { CreateDesktopShortcut(); });
                ImGui::SameLine();
            }
            if (ImGui::Button(btnLabel, ImVec2(btnW, 0)))
                RunAsync([] {
                    std::filesystem::path file;
                    if (PickGamePackage(g_hwnd, file)) InstallFrom(file);
                });
            ImGui::EndDisabled();
            if (!found)
                Hint("Pick or drop the long hex file under Content\\...\\58411436\\000D0000 onto this window.");
            else if (MagicalMastersDlcIncompatible(g_startGameDir) || MagicalMastersDlcNeedsUpdate(g_startGameDir))
            {
                const bool incompat = MagicalMastersDlcIncompatible(g_startGameDir);
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Text, incompat ? ImVec4(1.0f, 0.45f, 0.40f, 1.0f) : ImVec4(0.95f, 0.78f, 0.42f, 1.0f));
                ImGui::AlignTextToFramePadding();
                ImGui::TextWrapped("%s", incompat
                    ? "Magical Masters DLC must be reinstalled from your PS4 package to work with this version."
                    : kDlcReinstallNotice);
                ImGui::PopStyleColor();
                ImGui::BeginDisabled(g_busy.load());
                if (ImGui::SmallButton(incompat ? "Reinstall DLC now..." : "Reinstall DLC only..."))
                {
                    RunAsync([] {
                        std::filesystem::path file;
                        if (PickPs4Package(g_hwnd, file))
                        {
                            std::filesystem::path gameDir = g_startGameDir.empty() ? (PortDir() / "game") : g_startGameDir;
                            std::string summary, error;
                            if (InstallPs4ContentFrom(file, gameDir, 1, summary, error))
                            {
                                g_dlcIconsReload = true;
                                g_dlcAchDirty = true;
                                OverlayMessage("PS4 content installed", summary);
                            }
                            else
                            {
                                OverlayMessage("PS4 install failed", error);
                            }
                        }
                    });
                }
                ImGui::EndDisabled();
            }
        }
        ImGui::Spacing();
    }

    void DrawBackdrop()
    {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImVec2 end(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        if (g_art)
        {
            // The title art, filling the window (cropped to keep its shape). Only its top 80% is
            // used: the title screen draws its Play button and copyright line from its first
            // frame on, below that.
            constexpr float kArtTop = 0.80f;
            float vr = vp->Size.x / vp->Size.y, ar = g_artW / (g_artH * kArtTop);
            ImVec2 uv0(0, 0), uv1(1, kArtTop);
            if (vr > ar) { float v = kArtTop * ar / vr; uv0.y = (kArtTop - v) * 0.5f; uv1.y = uv0.y + v; }
            else { float u = vr / ar; uv0.x = (1 - u) * 0.5f; uv1.x = 1 - uv0.x; }
            bg->AddImage(ImTextureID(g_artSrv.ptr), vp->Pos, end, uv0, uv1);
            bg->AddRectFilled(vp->Pos, end, IM_COL32(0, 0, 0, 110));
        }
        else
        {
            bg->AddRectFilled(vp->Pos, end, IM_COL32(13, 14, 17, 255));
        }
    }

    void DrawLoading()
    {
        DrawBackdrop();
        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        const char* msg = "Loading...";
        float s = g_fontScale;
        ImVec2 t = ImGui::CalcTextSize(msg);
        float px = 22 * s, py = 12 * s;
        ImVec2 size(t.x + px * 2, t.y + py * 2);
        ImVec2 pos(vp->Pos.x + (vp->Size.x - size.x) * 0.5f, vp->Pos.y + (vp->Size.y - size.y) * 0.5f);
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(18, 20, 28, 220), 8 * s);
        dl->AddText(ImVec2(pos.x + px, pos.y + py), IM_COL32(240, 240, 240, 255), msg);
    }

    void DrawUi(unsigned width, unsigned height)
    {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImVec2 end(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        bool boot = g_boot.load();
        if (boot) DrawBackdrop();
        else bg->AddRectFilled(vp->Pos, end, IM_COL32(0, 0, 0, 130));

        float s = g_fontScale;
        ImVec2 size(std::min(vp->Size.x * 0.90f, 780.0f * s), std::min(vp->Size.y * 0.90f, 640.0f * s));
        ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        if (g_focusFirst) { ImGui::SetNextWindowFocus(); g_focusFirst = false; }
        ImGui::Begin(boot ? "Peggle 2##main" : "Peggle 2 settings##main", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);

        // Clean title row with right-aligned version string.
        {
            if (g_titleFont) ImGui::PushFont(g_titleFont);
            ImGui::TextUnformatted(boot ? "Peggle 2" : "Peggle 2 Settings");
            if (g_titleFont) ImGui::PopFont();
            const char* ver = PortVersion();
            float verW = ImGui::CalcTextSize(ver).x + 6.0f * s;
            ImGui::SameLine(ImGui::GetContentRegionMax().x - verW);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f * s);
            ImGui::TextDisabled("%s", ver);
            ImGui::Separator();
            ImGui::Spacing();
        }

        Settings& set = GetSettings();
        if (boot) InstallStatus();
        float footerH = ImGui::GetFrameHeightWithSpacing() * 1.6f;
        if (ImGui::BeginTabBar("tabs"))
        {
            if (ImGui::BeginTabItem("Controls")) { ControlsTab(set, footerH); ImGui::EndTabItem(); }
            else { g_captureRow = -1; g_captureShortcut = -1; }
            if (ImGui::BeginTabItem("Display")) { ImGui::BeginChild("d", ImVec2(0, -footerH), ImGuiChildFlags_Borders); DisplayTab(set); ImGui::EndChild(); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Gameplay")) { ImGui::BeginChild("g", ImVec2(0, -footerH), ImGuiChildFlags_Borders); GameplayTab(set); ImGui::EndChild(); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("Achievements")) { ImGui::BeginChild("a", ImVec2(0, -footerH), ImGuiChildFlags_Borders); AchievementsTab(set); ImGui::EndChild(); ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("About")) { ImGui::BeginChild("b", ImVec2(0, -footerH), ImGuiChildFlags_Borders); AboutTab(set); ImGui::EndChild(); ImGui::EndTabItem(); }
            ImGui::EndTabBar();
        }
        ImGui::Spacing();
        bool noSettingsKey = set.shortcuts[kShortcutSettings] == 0;
        if (noSettingsKey) set.skipLauncher = false;
        if (boot)
        {
            ImVec2 playSize(110.0f * s, 32.0f * s);
            ImVec2 quitSize(76.0f * s, 32.0f * s);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.17f, 0.52f, 0.24f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.64f, 0.30f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.44f, 0.20f, 1.0f));
            ImGui::BeginDisabled(!g_gameFound.load() || g_busy.load());
            if (ImGui::Button("Play", playSize)) g_bootResult = 1;
            ImGui::EndDisabled();
            ImGui::PopStyleColor(3);
            if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
            ImGui::SameLine();
            if (ImGui::Button("Quit", quitSize)) g_bootResult = 2;
            ImGui::SameLine(0, 14.0f * s);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
            std::string skipLabel = !noSettingsKey
                ? ("Don't show at startup (" + KeyName(set.shortcuts[kShortcutSettings]) + " in-game)###skip_launcher")
                : std::string("Don't show at startup###skip_launcher");
            ImGui::BeginDisabled(noSettingsKey);
            ImGui::Checkbox(skipLabel.c_str(), &set.skipLauncher);
            ImGui::EndDisabled();
            if (noSettingsKey && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Bind a Settings overlay shortcut first so you can still open settings.");
        }
        else
        {
            if (ImGui::Button("Back to game", ImVec2(126.0f * s, 32.0f * s))) OverlayToggle();
            ImGui::SameLine(0, 14.0f * s);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
            ImGui::BeginDisabled(noSettingsKey);
            ImGui::Checkbox("Don't show launcher at startup", &set.skipLauncher);
            ImGui::EndDisabled();
            if (noSettingsKey && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Bind a Settings overlay shortcut first so you can still open settings.");
            std::string hintStr = !noSettingsKey
                ? (KeyName(set.shortcuts[kShortcutSettings]) + " or Esc saves")
                : std::string("Esc saves");
            const char* hint = hintStr.c_str();
            float hintW = ImGui::CalcTextSize(hint).x + 6.0f * s;
            float rightX = ImGui::GetContentRegionMax().x - hintW;
            if (rightX > ImGui::GetCursorPosX() + 12.0f * s)
            {
                ImGui::SameLine(rightX);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f * s);
                ImGui::TextDisabled("%s", hint);
            }
        }
        const auto& previous = GetInputSettings();
        if (previous.mouseAim != set.mouseAim || ((previous.p1Inputs ^ set.p1Inputs) & kInputMouse) ||
            ((previous.p2Inputs ^ set.p2Inputs) & kInputMouse))
            MouseCancelInput();
        PublishInputSettings();
        DrawDialogs();
        ImGui::End();
        (void)width; (void)height;
    }

    void CloseAchievementsOverlay(bool eatPad = false)
    {
        if (!g_achOpen.exchange(false)) return;
        if (eatPad) g_eatPadRelease.store(true, std::memory_order_release);
        ClearHostKeys();
        PostNotification(kXnSysUi, 0);
        Log("[overlay] achievements menu closed");
    }

    PromptDevice g_overlayDevice = PromptDevice::Keyboard;

    // Use the same physical pad for navigation and glyphs, even when it is
    // not the first SDL device. The overlay always uses physical positions.
    void FeedOverlayGamepad(ImGuiIO& io, bool interactive)
    {
        XINPUT_GAMEPAD pad{};
        int family = int(PromptDevice::Keyboard);
        bool connected = interactive && ReadOverlayController(pad, family);
        if (connected) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
        g_overlayDevice = PromptDevice(family);
        if (connected && GetInputSettings().buttonPrompts != "auto")
            g_overlayDevice = PromptActiveDevice();
        auto button = [&](ImGuiKey key, unsigned mask) { io.AddKeyEvent(key, (pad.wButtons & mask) != 0); };
        button(ImGuiKey_GamepadFaceDown, XINPUT_GAMEPAD_A);
        button(ImGuiKey_GamepadFaceRight, XINPUT_GAMEPAD_B);
        button(ImGuiKey_GamepadFaceLeft, XINPUT_GAMEPAD_X);
        button(ImGuiKey_GamepadFaceUp, XINPUT_GAMEPAD_Y);
        button(ImGuiKey_GamepadStart, XINPUT_GAMEPAD_START);
        button(ImGuiKey_GamepadBack, XINPUT_GAMEPAD_BACK);
        button(ImGuiKey_GamepadL1, XINPUT_GAMEPAD_LEFT_SHOULDER);
        button(ImGuiKey_GamepadR1, XINPUT_GAMEPAD_RIGHT_SHOULDER);
        button(ImGuiKey_GamepadL3, XINPUT_GAMEPAD_LEFT_THUMB);
        button(ImGuiKey_GamepadR3, XINPUT_GAMEPAD_RIGHT_THUMB);
        button(ImGuiKey_GamepadDpadLeft, XINPUT_GAMEPAD_DPAD_LEFT);
        button(ImGuiKey_GamepadDpadRight, XINPUT_GAMEPAD_DPAD_RIGHT);
        button(ImGuiKey_GamepadDpadUp, XINPUT_GAMEPAD_DPAD_UP);
        button(ImGuiKey_GamepadDpadDown, XINPUT_GAMEPAD_DPAD_DOWN);
        auto axis = [&](ImGuiKey key, int value, int dead = 8000, int limit = 32767) {
            float normalized = std::clamp(float(value - dead) / (limit - dead), 0.0f, 1.0f);
            io.AddKeyAnalogEvent(key, normalized > 0.1f, normalized);
        };
        axis(ImGuiKey_GamepadL2, pad.bLeftTrigger, 30, 255);
        axis(ImGuiKey_GamepadR2, pad.bRightTrigger, 30, 255);
        axis(ImGuiKey_GamepadLStickLeft, -pad.sThumbLX);
        axis(ImGuiKey_GamepadLStickRight, pad.sThumbLX);
        axis(ImGuiKey_GamepadLStickUp, pad.sThumbLY);
        axis(ImGuiKey_GamepadLStickDown, -pad.sThumbLY);
        axis(ImGuiKey_GamepadRStickLeft, -pad.sThumbRX);
        axis(ImGuiKey_GamepadRStickRight, pad.sThumbRX);
        axis(ImGuiKey_GamepadRStickUp, pad.sThumbRY);
        axis(ImGuiKey_GamepadRStickDown, -pad.sThumbRY);
    }

    void DrawAchievementsOverlay(unsigned width, unsigned height)
    {
        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImVec2 end(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
        ImDrawList* bg = ImGui::GetBackgroundDrawList();
        bg->AddRectFilled(vp->Pos, end, IM_COL32(0, 0, 0, 155));

        float s = g_fontScale;
        ImVec2 size(std::min(vp->Size.x * 0.88f, 840.0f * s), std::min(vp->Size.y * 0.88f, 660.0f * s));
        ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(size, ImGuiCond_Always);
        bool justOpened = g_achJustOpened.exchange(false, std::memory_order_acq_rel);
        if (justOpened)
        {
            g_achFilter = 0;
            g_achResetScroll = true;
#ifdef _WIN32
            if (GetCapture() == g_hwnd) ReleaseCapture();
#endif
            ImGui::SetNextWindowFocus();
        }
        ImGui::Begin("Achievements##ach_modal", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);

        // Gamepad shortcuts: B closes, LB/RB cycles the filter.
        // Skip on the opening frame so a held button from the main menu cannot immediately dismiss it.
        if (!justOpened)
        {
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
            {
                CloseAchievementsOverlay(true);
                ImGui::End();
                return;
            }
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow, false)) { g_achFilter = (g_achFilter + 2) % 3; g_achResetScroll = true; }
            if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_RightArrow, false)) { g_achFilter = (g_achFilter + 1) % 3; g_achResetScroll = true; }
        }

        const auto& list = Achievements();
        uint32_t totalScore = 0, earnedScore = 0, unlockedCount = 0;
        for (const auto& a : list)
        {
            totalScore += a.gamerscore;
            if (a.unlockedAt) { unlockedCount++; earnedScore += a.gamerscore; }
        }
        uint32_t lockedCount = uint32_t(list.size()) - unlockedCount;

        // Header: title on left, unlocked + gamerscore summary on right.
        {
            if (g_titleFont) ImGui::PushFont(g_titleFont);
            ImGui::TextUnformatted("Achievements");
            if (g_titleFont) ImGui::PopFont();

            if (!list.empty())
            {
                char summary[96];
                snprintf(summary, sizeof(summary), "%u / %zu Unlocked   |   %u / %u G",
                         unlockedCount, list.size(), earnedScore, totalScore);
                float sumW = ImGui::CalcTextSize(summary).x + 6.0f * s;
                ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 12.0f * s, ImGui::GetContentRegionMax().x - sumW));
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3.0f * s);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.35f, 1.0f));
                ImGui::TextUnformatted(summary);
                ImGui::PopStyleColor();
            }
            ImGui::Separator();
            ImGui::Spacing();
        }

        // Progress bar + filter buttons.
        if (!list.empty())
        {
            float frac = totalScore ? (float(earnedScore) / float(totalScore))
                                    : (float(unlockedCount) / float(list.size()));
            char progLabel[48];
            snprintf(progLabel, sizeof(progLabel), "%.0f%% Complete", frac * 100.0f);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.24f, 0.56f, 0.88f, 1.0f));
            ImGui::ProgressBar(frac, ImVec2(-FLT_MIN, 22.0f * s), progLabel);
            ImGui::PopStyleColor();
            ImGui::Spacing();

            char lblAll[32], lblUnl[32], lblLock[32];
            snprintf(lblAll, sizeof(lblAll), "All (%zu)###flt_all", list.size());
            snprintf(lblUnl, sizeof(lblUnl), "Unlocked (%u)###flt_unl", unlockedCount);
            snprintf(lblLock, sizeof(lblLock), "Locked (%u)###flt_lock", lockedCount);
            const char* labels[3] = { lblAll, lblUnl, lblLock };
            for (int f = 0; f < 3; f++)
            {
                if (f > 0) ImGui::SameLine();
                bool active = (g_achFilter == f);
                if (active)
                {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.36f, 0.58f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.44f, 0.70f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.28f, 0.50f, 0.78f, 1.0f));
                }
                if (ImGui::Button(labels[f])) { g_achFilter = f; g_achResetScroll = true; }
                if (active) ImGui::PopStyleColor(3);
            }
            ImGui::Spacing();
        }

        // Scrollable card list.
        float footerH = ImGui::GetFrameHeightWithSpacing() * 1.65f;
        ImGui::BeginChild("ach_cards", ImVec2(0, -footerH), ImGuiChildFlags_None);
        if (g_achResetScroll) { ImGui::SetScrollY(0.0f); g_achResetScroll = false; }
        {
            float scrollStep = 68.0f * s;
            float dt = ImGui::GetIO().DeltaTime;
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, true))
                ImGui::SetScrollY(std::min(ImGui::GetScrollMaxY(), ImGui::GetScrollY() + scrollStep));
            if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, true))
                ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - scrollStep));
            if (ImGui::IsKeyPressed(ImGuiKey_PageDown, true))
                ImGui::SetScrollY(std::min(ImGui::GetScrollMaxY(), ImGui::GetScrollY() + scrollStep * 4.0f));
            if (ImGui::IsKeyPressed(ImGuiKey_PageUp, true))
                ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - scrollStep * 4.0f));
            const ImGuiIO& io = ImGui::GetIO();
            auto analog = [&](ImGuiKey k) { return io.KeysData[k - ImGuiKey_NamedKey_BEGIN].AnalogValue; };
            float stickDown = analog(ImGuiKey_GamepadLStickDown) + analog(ImGuiKey_GamepadRStickDown);
            float stickUp = analog(ImGuiKey_GamepadLStickUp) + analog(ImGuiKey_GamepadRStickUp);
            if (stickDown > 0.25f)
                ImGui::SetScrollY(std::min(ImGui::GetScrollMaxY(), ImGui::GetScrollY() + stickDown * 420.0f * s * dt));
            if (stickUp > 0.25f)
                ImGui::SetScrollY(std::max(0.0f, ImGui::GetScrollY() - stickUp * 420.0f * s * dt));
        }
        if (list.empty())
        {
            ImGui::Spacing();
            ImGui::TextDisabled("No achievements found.");
        }
        else
        {
            if (!g_iconsLoaded) LoadIcons();

            // Build filtered indices: unlocked first when viewing All.
            std::vector<size_t> shown;
            shown.reserve(list.size());
            for (size_t i = 0; i < list.size(); i++)
            {
                bool unl = list[i].unlockedAt != 0;
                if (g_achFilter == 1 && !unl) continue;
                if (g_achFilter == 2 && unl) continue;
                shown.push_back(i);
            }

            if (shown.empty())
            {
                ImGui::Spacing();
                ImGui::TextDisabled("%s", g_achFilter == 1 ? "No achievements unlocked yet. Keep playing!"
                                                           : "All achievements unlocked!");
            }
            else
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                float iconSize = 54.0f * s;
                float padX = 12.0f * s, padY = 10.0f * s;
                float cardGap = 8.0f * s;
                float rightColW = 92.0f * s;
                float availW = ImGui::GetContentRegionAvail().x;
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, cardGap));

                for (size_t idx : shown)
                {
                    const AchievementDef& a = list[idx];
                    bool unl = a.unlockedAt != 0;
                    bool hide = a.secret && !unl;

                    const char* nameStr = hide ? "Secret Achievement" : a.name.c_str();
                    const char* descStr = hide
                        ? "Keep playing to unlock this secret achievement."
                        : (unl || a.lockedDescription.empty() ? a.description.c_str() : a.lockedDescription.c_str());

                    float textColW = std::max(80.0f * s, availW - padX * 2 - iconSize - 14.0f * s - rightColW - 12.0f * s);
                    ImVec2 nameSz = ImGui::CalcTextSize(nameStr, nullptr, false, textColW);
                    ImVec2 descSz = ImGui::CalcTextSize(descStr, nullptr, false, textColW);
                    float textBlockH = nameSz.y + 4.0f * s + descSz.y;
                    float cardH = std::max(iconSize, textBlockH) + padY * 2;

                    ImVec2 p0 = ImGui::GetCursorScreenPos();
                    ImVec2 p1(p0.x + availW, p0.y + cardH);

                    // Card background and border.
                    ImU32 bgCol = unl ? IM_COL32(34, 42, 54, 235) : IM_COL32(25, 27, 32, 200);
                    ImU32 borderCol = unl ? IM_COL32(95, 175, 115, 150) : IM_COL32(255, 255, 255, 24);
                    dl->AddRectFilled(p0, p1, bgCol, 7.0f * s);
                    dl->AddRect(p0, p1, borderCol, 7.0f * s, 0, 1.0f);

                    // Icon (or "?" badge for locked secret achievements / missing icon).
                    ImVec2 i0(p0.x + padX, p0.y + (cardH - iconSize) * 0.5f);
                    ImVec2 i1(i0.x + iconSize, i0.y + iconSize);
                    bool hasIcon = !hide && idx < g_icons.size() && g_icons[idx].ptr != 0;
                    if (hasIcon)
                    {
                        ImU32 tint = unl ? IM_COL32(255, 255, 255, 255) : IM_COL32(115, 115, 115, 220);
                        dl->AddImageRounded(ImTextureID(g_icons[idx].ptr), i0, i1, ImVec2(0, 0), ImVec2(1, 1), tint, 6.0f * s);
                    }
                    else
                    {
                        dl->AddRectFilled(i0, i1, IM_COL32(40, 44, 52, 255), 6.0f * s);
                        dl->AddRect(i0, i1, IM_COL32(255, 255, 255, 36), 6.0f * s);
                        const char* q = hide ? "?" : "G";
                        ImVec2 qSz = ImGui::CalcTextSize(q);
                        dl->AddText(ImVec2(i0.x + (iconSize - qSz.x) * 0.5f, i0.y + (iconSize - qSz.y) * 0.5f),
                                    IM_COL32(150, 158, 172, 255), q);
                    }

                    // Name and description.
                    float textX = i1.x + 14.0f * s;
                    float textY = p0.y + (cardH - textBlockH) * 0.5f;
                    ImGui::SetCursorScreenPos(ImVec2(textX, textY));
                    ImGui::PushTextWrapPos(textX + textColW);
                    ImGui::PushStyleColor(ImGuiCol_Text, unl ? ImVec4(0.95f, 0.96f, 0.98f, 1.0f) : ImVec4(0.70f, 0.73f, 0.78f, 1.0f));
                    ImGui::TextUnformatted(nameStr);
                    ImGui::PopStyleColor();
                    ImGui::SetCursorScreenPos(ImVec2(textX, textY + nameSz.y + 4.0f * s));
                    ImGui::PushStyleColor(ImGuiCol_Text, unl ? ImVec4(0.75f, 0.78f, 0.84f, 1.0f) : ImVec4(0.52f, 0.55f, 0.60f, 1.0f));
                    ImGui::TextUnformatted(descStr);
                    ImGui::PopStyleColor();
                    ImGui::PopTextWrapPos();

                    // Right column: Gamerscore and unlock date / status.
                    char gsBuf[24];
                    snprintf(gsBuf, sizeof(gsBuf), "%u G", a.gamerscore);
                    ImVec2 gsSz = ImGui::CalcTextSize(gsBuf);
                    char dateBuf[32] = "Locked";
                    if (unl)
                    {
                        time_t t = time_t(a.unlockedAt);
                        tm lt{};
                        peggle2::plat::LocalTimeSafe(t, lt);
                        strftime(dateBuf, sizeof(dateBuf), "%Y-%m-%d", &lt);
                    }
                    ImVec2 dateSz = ImGui::CalcTextSize(dateBuf);
                    float rightBlockH = gsSz.y + 4.0f * s + dateSz.y;
                    float rightY = p0.y + (cardH - rightBlockH) * 0.5f;
                    float rightEdge = p1.x - padX;
                    dl->AddText(ImVec2(rightEdge - gsSz.x, rightY),
                                unl ? IM_COL32(245, 206, 86, 255) : IM_COL32(135, 140, 150, 255), gsBuf);
                    dl->AddText(ImVec2(rightEdge - dateSz.x, rightY + gsSz.y + 4.0f * s),
                                unl ? IM_COL32(130, 215, 145, 255) : IM_COL32(120, 125, 135, 255), dateBuf);

                    // Advance layout cursor cleanly past the card.
                    ImGui::SetCursorScreenPos(p0);
                    ImGui::Dummy(ImVec2(availW, cardH));
                }
                ImGui::PopStyleVar();
            }
        }
        ImGui::EndChild();

        // Footer: Back button + control hints.
        ImGui::Spacing();
        if (!justOpened && ImGui::Button("Back", ImVec2(110.0f * s, 32.0f * s))) CloseAchievementsOverlay();
        else if (justOpened) ImGui::Button("Back", ImVec2(110.0f * s, 32.0f * s));
        const char* hint = "Esc to close   |   Left / Right to filter";
        switch (g_overlayDevice)
        {
        case PromptDevice::PlayStation: hint = "Circle to close   |   L1 / R1 to filter"; break;
        case PromptDevice::Switch: hint = "A to close   |   L / R to filter"; break;
        case PromptDevice::Xbox: hint = "B to close   |   LB / RB to filter"; break;
        default: break;
        }
        float hintW = ImGui::CalcTextSize(hint).x + 6.0f * s;
        float rightX = ImGui::GetContentRegionMax().x - hintW;
        if (rightX > ImGui::GetCursorPosX() + 12.0f * s)
        {
            ImGui::SameLine(rightX);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6.0f * s);
            ImGui::TextDisabled("%s", hint);
        }

        ImGui::End();
        (void)width; (void)height;
    }
}

// PNG (file or bytes) -> RGBA8.
static bool DecodePng(const std::filesystem::path* file, const std::vector<uint8_t>* bytes, std::vector<uint8_t>& px, uint32_t& w, uint32_t& h)
{
#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    w = h = 0;
    px.clear();
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)));
    if (ok && file) ok = SUCCEEDED(f->CreateDecoderFromFilename(file->wstring().c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec));
    else if (ok && bytes)
        ok = SUCCEEDED(f->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromMemory((BYTE*)bytes->data(), DWORD(bytes->size()))) &&
             SUCCEEDED(f->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &dec));
    ok = ok && dec && SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(f->CreateFormatConverter(&conv)) &&
         SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
         SUCCEEDED(conv->GetSize(&w, &h)) && w && h && w <= 8192 && h <= 8192;
    if (ok)
    {
        px.resize(size_t(w) * h * 4);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()))) { px.clear(); ok = false; }
    }
    for (IUnknown* u : { (IUnknown*)conv, (IUnknown*)frame, (IUnknown*)dec, (IUnknown*)stream, (IUnknown*)f }) if (u) u->Release();
    return ok;
#elif defined(PEGGLE2_HAVE_ZLIB)
    w = h = 0;
    px.clear();
    std::vector<uint8_t> buf;
    const uint8_t* src = nullptr;
    size_t srcLen = 0;
    if (file)
    {
        std::ifstream f(*file, std::ios::binary);
        if (!f) return false;
        buf.assign(std::istreambuf_iterator<char>(f), {});
        src = buf.data(); srcLen = buf.size();
    }
    else if (bytes) { src = bytes->data(); srcLen = bytes->size(); }
    static const uint8_t kSig[8] = { 0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A };
    if (!src || srcLen < 33 || memcmp(src, kSig, 8) != 0) return false;
    auto be32 = [](const uint8_t* p) -> uint32_t {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    };
    uint8_t bitDepth = 0, colorType = 0, interlace = 0;
    std::vector<uint8_t> idat, plte, trns;
    size_t pos = 8;
    while (pos + 12 <= srcLen)
    {
        uint32_t len = be32(src + pos);
        const char* type = reinterpret_cast<const char*>(src + pos + 4);
        if (pos + 12 + len > srcLen) break;
        const uint8_t* data = src + pos + 8;
        if (memcmp(type, "IHDR", 4) == 0 && len >= 13)
        {
            w = be32(data); h = be32(data + 4);
            bitDepth = data[8]; colorType = data[9]; interlace = data[12];
        }
        else if (memcmp(type, "PLTE", 4) == 0) plte.assign(data, data + len);
        else if (memcmp(type, "tRNS", 4) == 0) trns.assign(data, data + len);
        else if (memcmp(type, "IDAT", 4) == 0) idat.insert(idat.end(), data, data + len);
        else if (memcmp(type, "IEND", 4) == 0) break;
        pos += 12 + len;
    }
    if (!w || !h || w > 8192 || h > 8192 || bitDepth != 8 || interlace != 0 || idat.empty()) return false;
    uint32_t bpp = 0;
    switch (colorType)
    {
    case 0: bpp = 1; break; // Gray
    case 2: bpp = 3; break; // RGB
    case 3: bpp = 1; break; // Indexed
    case 4: bpp = 2; break; // Gray+Alpha
    case 6: bpp = 4; break; // RGBA
    default: return false;
    }
    const size_t stride = size_t(w) * bpp;
    const size_t rawSize = (stride + 1) * h;
    std::vector<uint8_t> raw(rawSize);
    uLongf dstLen = uLongf(rawSize);
    if (uncompress(raw.data(), &dstLen, idat.data(), uLong(idat.size())) != Z_OK || dstLen != rawSize) return false;
    std::vector<uint8_t> recon(stride * h);
    auto paeth = [](int a, int b, int c) -> uint8_t {
        int p = a + b - c;
        int pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
        if (pa <= pb && pa <= pc) return uint8_t(a);
        return uint8_t(pb <= pc ? b : c);
    };
    for (uint32_t y = 0; y < h; ++y)
    {
        uint8_t filt = raw[y * (stride + 1)];
        const uint8_t* in = raw.data() + y * (stride + 1) + 1;
        uint8_t* out = recon.data() + y * stride;
        const uint8_t* prev = y > 0 ? recon.data() + (y - 1) * stride : nullptr;
        for (size_t x = 0; x < stride; ++x)
        {
            uint8_t a = x >= bpp ? out[x - bpp] : 0;
            uint8_t b = prev ? prev[x] : 0;
            uint8_t c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            uint8_t v = in[x];
            switch (filt)
            {
            case 0: out[x] = v; break;
            case 1: out[x] = uint8_t(v + a); break;
            case 2: out[x] = uint8_t(v + b); break;
            case 3: out[x] = uint8_t(v + ((int(a) + int(b)) >> 1)); break;
            case 4: out[x] = uint8_t(v + paeth(a, b, c)); break;
            default: return false;
            }
        }
    }
    px.resize(size_t(w) * h * 4);
    for (size_t i = 0; i < size_t(w) * h; ++i)
    {
        uint8_t* d = px.data() + i * 4;
        if (colorType == 6) memcpy(d, recon.data() + i * 4, 4);
        else if (colorType == 2) { d[0] = recon[i*3]; d[1] = recon[i*3+1]; d[2] = recon[i*3+2]; d[3] = 255; }
        else if (colorType == 0) { d[0] = d[1] = d[2] = recon[i]; d[3] = 255; }
        else if (colorType == 4) { d[0] = d[1] = d[2] = recon[i*2]; d[3] = recon[i*2+1]; }
        else if (colorType == 3)
        {
            size_t idx = recon[i];
            if (idx * 3 + 2 < plte.size()) { d[0] = plte[idx*3]; d[1] = plte[idx*3+1]; d[2] = plte[idx*3+2]; }
            else d[0] = d[1] = d[2] = 0;
            d[3] = idx < trns.size() ? trns[idx] : 255;
        }
    }
    return true;
#else
    (void)file; (void)bytes; px.clear(); w = h = 0; return false;
#endif
}

bool DecodePngFile(const std::filesystem::path& path, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h)
{
    return DecodePng(&path, nullptr, rgba, w, h);
}

bool DecodePngBytes(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h)
{
    if (!data || !size) return false;
    std::vector<uint8_t> bytes(data, data + size);
    return DecodePng(nullptr, &bytes, rgba, w, h);
}

#ifdef _WIN32
// RGBA8 pixels -> a texture with its SRV in descriptor slot `slot` of the overlay's heap.
static OverlayTex MakeTexture(const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t slot)
{
    D3D12_GPU_DESCRIPTOR_HANDLE result{};
    if (px.empty() || slot >= kHeapSlots) return result;
    D3D12_HEAP_PROPERTIES def{ D3D12_HEAP_TYPE_DEFAULT }, up{ D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    UINT pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(pitch) * h;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *tex = nullptr, *upload = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    bool ok = SUCCEEDED(g_device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))) &&
              SUCCEEDED(g_device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) &&
              SUCCEEDED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
              SUCCEEDED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) &&
              SUCCEEDED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    if (ok)
    {
        uint8_t* dst = nullptr;
        upload->Map(0, nullptr, (void**)&dst);
        for (UINT y = 0; y < h; y++) memcpy(dst + size_t(y) * pitch, px.data() + size_t(y) * w * 4, size_t(w) * 4);
        upload->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = tex;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = upload;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch };
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = tex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &b);
        list->Close();
        ID3D12CommandList* lists[] = { list };
        g_queue->ExecuteCommandLists(1, lists);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
        CloseHandle(ev);
        UINT inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(inc) * slot;
        result = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        result.ptr += UINT64(inc) * slot;
        g_device->CreateShaderResourceView(tex, nullptr, cpu);
        g_textures.push_back(tex);   // never released: a reload may still be drawn by an in-flight frame
        tex = nullptr;
    }
    for (IUnknown* u : { (IUnknown*)fence, (IUnknown*)list, (IUnknown*)alloc, (IUnknown*)upload, (IUnknown*)tex }) if (u) u->Release();
    return result;
}
#else
static uint32_t FindVkMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props)
{
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(g_vkPhys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
            return i;
    return UINT32_MAX;
}

static VkDescriptorSet AllocVkTexDescriptor(VkImageView view)
{
    if (g_vkDev == VK_NULL_HANDLE || g_vkPool == VK_NULL_HANDLE || g_vkDsLayout == VK_NULL_HANDLE || view == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dsai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = g_vkPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &g_vkDsLayout;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g_vkDev, &dsai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkDescriptorImageInfo dii{};
    dii.sampler = g_vkSampler;
    dii.imageView = view;
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet wds{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    wds.dstSet = ds;
    wds.dstBinding = 0;
    wds.descriptorCount = 1;
    wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wds.pImageInfo = &dii;
    vkUpdateDescriptorSets(g_vkDev, 1, &wds, 0, nullptr);
    return ds;
}

static void DestroyVkTex(VkOverlayTex& t)
{
    if (g_vkDev == VK_NULL_HANDLE) return;
    if (t.ds && g_vkPool) { vkFreeDescriptorSets(g_vkDev, g_vkPool, 1, &t.ds); t.ds = VK_NULL_HANDLE; }
    if (t.view) { vkDestroyImageView(g_vkDev, t.view, nullptr); t.view = VK_NULL_HANDLE; }
    if (t.image) { vkDestroyImage(g_vkDev, t.image, nullptr); t.image = VK_NULL_HANDLE; }
    if (t.mem) { vkFreeMemory(g_vkDev, t.mem, nullptr); t.mem = VK_NULL_HANDLE; }
}

static bool UploadVkOverlayImage(const void* rgba, uint32_t w, uint32_t h, VkOverlayTex& tex)
{
    tex = {};
    if (!rgba || !w || !h || g_vkDev == VK_NULL_HANDLE || g_vkCmdPool == VK_NULL_HANDLE) return false;
    const VkDeviceSize size = VkDeviceSize(w) * h * 4;

    VkBuffer stageBuf = VK_NULL_HANDLE;
    VkDeviceMemory stageMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_vkDev, &bci, nullptr, &stageBuf) != VK_SUCCESS) return false;
    VkMemoryRequirements sreq{};
    vkGetBufferMemoryRequirements(g_vkDev, stageBuf, &sreq);
    uint32_t stageMt = FindVkMemoryType(sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (stageMt == UINT32_MAX) stageMt = FindVkMemoryType(sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkMemoryAllocateInfo sai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    sai.allocationSize = sreq.size;
    sai.memoryTypeIndex = stageMt;
    if (stageMt == UINT32_MAX || vkAllocateMemory(g_vkDev, &sai, nullptr, &stageMem) != VK_SUCCESS)
    {
        vkDestroyBuffer(g_vkDev, stageBuf, nullptr);
        return false;
    }
    vkBindBufferMemory(g_vkDev, stageBuf, stageMem, 0);
    void* mapped = nullptr;
    vkMapMemory(g_vkDev, stageMem, 0, size, 0, &mapped);
    memcpy(mapped, rgba, size_t(size));
    vkUnmapMemory(g_vkDev, stageMem);

    VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = { w, h, 1 };
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool ok = vkCreateImage(g_vkDev, &ici, nullptr, &tex.image) == VK_SUCCESS;
    if (ok)
    {
        VkMemoryRequirements ireq{};
        vkGetImageMemoryRequirements(g_vkDev, tex.image, &ireq);
        uint32_t imgMt = FindVkMemoryType(ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (imgMt == UINT32_MAX) imgMt = 0;
        VkMemoryAllocateInfo iai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        iai.allocationSize = ireq.size;
        iai.memoryTypeIndex = imgMt;
        ok = vkAllocateMemory(g_vkDev, &iai, nullptr, &tex.mem) == VK_SUCCESS;
        if (ok) vkBindImageMemory(g_vkDev, tex.image, tex.mem, 0);
    }
    if (ok)
    {
        VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vci.image = tex.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        ok = vkCreateImageView(g_vkDev, &vci, nullptr, &tex.view) == VK_SUCCESS;
    }
    if (ok)
    {
        VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cbai.commandPool = g_vkCmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(g_vkDev, &cbai, &cmd) == VK_SUCCESS)
        {
            VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &bi);
            VkImageMemoryBarrier b1{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b1.image = tex.image;
            b1.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
            VkBufferImageCopy reg{};
            reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            reg.imageExtent = { w, h, 1 };
            vkCmdCopyBufferToImage(cmd, stageBuf, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
            VkImageMemoryBarrier b2 = b1;
            b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            vkQueueSubmit(g_vkQueue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(g_vkQueue);
            vkFreeCommandBuffers(g_vkDev, g_vkCmdPool, 1, &cmd);
            tex.ds = AllocVkTexDescriptor(tex.view);
            if (!tex.ds) ok = false;
        }
        else ok = false;
    }
    if (!ok) DestroyVkTex(tex);
    vkDestroyBuffer(g_vkDev, stageBuf, nullptr);
    vkFreeMemory(g_vkDev, stageMem, nullptr);
    return ok;
}

static OverlayTex MakeTexture(const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t slot)
{
    (void)slot;
    OverlayTex result{};
    if (px.empty()) return result;
    VkOverlayTex tex{};
    if (UploadVkOverlayImage(px.data(), w, h, tex))
    {
        result.ptr = reinterpret_cast<uint64_t>(tex.ds);
        g_vkTextures.push_back(tex);
    }
    return result;
}

static void RebuildVkFontTexture()
{
    ImGuiIO& io = ImGui::GetIO();
    DestroyVkTex(g_vkFontTex);
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    if (pixels && width > 0 && height > 0 && UploadVkOverlayImage(pixels, uint32_t(width), uint32_t(height), g_vkFontTex))
        io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(g_vkFontTex.ds));
    else
        io.Fonts->SetTexID(0);
}

static void DestroyVkFrameBuf(VkOverlayFrameBuf& fb)
{
    if (g_vkDev == VK_NULL_HANDLE) return;
    if (fb.stageMapped && fb.stageMem) { vkUnmapMemory(g_vkDev, fb.stageMem); fb.stageMapped = nullptr; }
    if (fb.stageBuf) { vkDestroyBuffer(g_vkDev, fb.stageBuf, nullptr); fb.stageBuf = VK_NULL_HANDLE; }
    if (fb.stageMem) { vkFreeMemory(g_vkDev, fb.stageMem, nullptr); fb.stageMem = VK_NULL_HANDLE; }
    if (fb.gpuBuf) { vkDestroyBuffer(g_vkDev, fb.gpuBuf, nullptr); fb.gpuBuf = VK_NULL_HANDLE; }
    if (fb.gpuMem) { vkFreeMemory(g_vkDev, fb.gpuMem, nullptr); fb.gpuMem = VK_NULL_HANDLE; }
    fb.capacity = 0;
    fb.hasDraw = false;
    fb.cmds.clear();
}

static bool EnsureVkFrameBuf(VkOverlayFrameBuf& fb, VkDeviceSize needed)
{
    if (fb.capacity >= needed && fb.stageBuf && fb.gpuBuf && fb.stageMapped) return true;
    VkDeviceSize cap = std::max<VkDeviceSize>(2ull << 20, needed * 2);
    cap = (cap + 4095ull) & ~4095ull;
    if (fb.capacity > 0) vkDeviceWaitIdle(g_vkDev);
    DestroyVkFrameBuf(fb);

    // Persistently mapped HOST_VISIBLE | HOST_COHERENT staging buffer.
    VkBufferCreateInfo sbci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    sbci.size = cap;
    sbci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    sbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_vkDev, &sbci, nullptr, &fb.stageBuf) != VK_SUCCESS) return false;
    VkMemoryRequirements sreq{};
    vkGetBufferMemoryRequirements(g_vkDev, fb.stageBuf, &sreq);
    uint32_t smt = FindVkMemoryType(sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (smt == UINT32_MAX) smt = FindVkMemoryType(sreq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkMemoryAllocateInfo smai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    smai.allocationSize = sreq.size;
    smai.memoryTypeIndex = smt;
    if (smt == UINT32_MAX || vkAllocateMemory(g_vkDev, &smai, nullptr, &fb.stageMem) != VK_SUCCESS) { DestroyVkFrameBuf(fb); return false; }
    vkBindBufferMemory(g_vkDev, fb.stageBuf, fb.stageMem, 0);
    void* mapped = nullptr;
    if (vkMapMemory(g_vkDev, fb.stageMem, 0, cap, 0, &mapped) != VK_SUCCESS || !mapped) { DestroyVkFrameBuf(fb); return false; }
    fb.stageMapped = static_cast<uint8_t*>(mapped);

    // Dedicated DEVICE_LOCAL GPU vertex+index buffer (never fetched directly over PCIe).
    VkBufferCreateInfo gbci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    gbci.size = cap;
    gbci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    gbci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_vkDev, &gbci, nullptr, &fb.gpuBuf) != VK_SUCCESS) { DestroyVkFrameBuf(fb); return false; }
    VkMemoryRequirements greq{};
    vkGetBufferMemoryRequirements(g_vkDev, fb.gpuBuf, &greq);
    uint32_t gmt = FindVkMemoryType(greq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (gmt == UINT32_MAX) gmt = FindVkMemoryType(greq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo gmai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    gmai.allocationSize = greq.size;
    gmai.memoryTypeIndex = gmt;
    if (gmt == UINT32_MAX || vkAllocateMemory(g_vkDev, &gmai, nullptr, &fb.gpuMem) != VK_SUCCESS) { DestroyVkFrameBuf(fb); return false; }
    vkBindBufferMemory(g_vkDev, fb.gpuBuf, fb.gpuMem, 0);

    fb.capacity = cap;
    return true;
}
#endif

static std::filesystem::path TitleArtPath() { return PortDir() / "userdata" / "launcher_title.png"; }

// The title screen captured from the player's own copy (a hidden run of the game, see
// StartTitleCapture), as the start screen's backdrop. Optional.
static void LoadArt()
{
    std::filesystem::path path = TitleArtPath();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    std::vector<uint8_t> px;
    uint32_t w, h;
    if (!DecodePng(&path, nullptr, px, w, h)) return;
#ifndef _WIN32
    if (g_artVkIndex < g_vkTextures.size())
    {
        if (g_vkDev != VK_NULL_HANDLE) vkDeviceWaitIdle(g_vkDev);
        DestroyVkTex(g_vkTextures[g_artVkIndex]);
        g_artVkIndex = SIZE_MAX;
        g_artSrv = {};
        g_art = false;
    }
#endif
    OverlayTex srv = MakeTexture(px, w, h, 1);
    if (!srv.ptr) return;
    g_artSrv = srv;
#ifdef _WIN32
    g_art = g_textures.back();
#else
    g_art = true;
    g_artVkIndex = g_vkTextures.size() - 1;
#endif
    g_artW = float(w);
    g_artH = float(h);
    Log("[overlay] title art %ux%u", w, h);
}

// Batch-upload multiple RGBA8 icons, caching each unique imageId into its own persistent handle.
struct PendingIconUpload
{
    uint32_t imageId = 0;
    uint32_t slot = 0, w = 0, h = 0;
    std::vector<uint8_t> px;
};

static void UploadIconsBatch(const std::vector<PendingIconUpload>& items)
{
#ifndef _WIN32
    for (const auto& it : items)
    {
        OverlayTex h = MakeTexture(it.px, it.w, it.h, it.slot);
        if (h.ptr) g_iconCache[it.imageId] = h;
    }
    return;
#else
    if (items.empty() || !g_device || !g_queue || !g_srvHeap) return;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
    {
        if (fence) fence->Release();
        if (list) list->Release();
        if (alloc) alloc->Release();
        return;
    }

    D3D12_HEAP_PROPERTIES def{ D3D12_HEAP_TYPE_DEFAULT }, up{ D3D12_HEAP_TYPE_UPLOAD };
    std::vector<ID3D12Resource*> uploads;
    std::vector<std::tuple<uint32_t, UINT, ID3D12Resource*>> created;
    uploads.reserve(items.size());
    created.reserve(items.size());

    for (const auto& it : items)
    {
        if (it.px.empty() || it.w == 0 || it.h == 0 || it.slot >= kHeapSlots) continue;
        UINT pitch = (it.w * 4 + 255) & ~255u;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = it.w; td.Height = it.h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = UINT64(pitch) * it.h; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ID3D12Resource *tex = nullptr, *upload = nullptr;
        if (FAILED(g_device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))) ||
            FAILED(g_device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))))
        {
            if (upload) upload->Release();
            if (tex) tex->Release();
            continue;
        }
        uint8_t* dst = nullptr;
        if (FAILED(upload->Map(0, nullptr, (void**)&dst)))
        {
            upload->Release();
            tex->Release();
            continue;
        }
        for (UINT y = 0; y < it.h; y++) memcpy(dst + size_t(y) * pitch, it.px.data() + size_t(y) * it.w * 4, size_t(it.w) * 4);
        upload->Unmap(0, nullptr);

        D3D12_TEXTURE_COPY_LOCATION to{}, from{};
        to.pResource = tex; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.pResource = upload; from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, it.w, it.h, 1, pitch };
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = tex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &b);

        uploads.push_back(upload);
        created.emplace_back(it.imageId, it.slot, tex);
    }

    if (!created.empty())
    {
        list->Close();
        ID3D12CommandList* lists[] = { list };
        g_queue->ExecuteCommandLists(1, lists);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        g_queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
        CloseHandle(ev);

        UINT inc = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        for (const auto& [imageId, slot, tex] : created)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE cpu{ cpuBase.ptr + SIZE_T(inc) * slot };
            D3D12_GPU_DESCRIPTOR_HANDLE gpu{ gpuBase.ptr + UINT64(inc) * slot };
            g_device->CreateShaderResourceView(tex, nullptr, cpu);
            g_textures.push_back(tex);
            g_iconCache[imageId] = gpu;
        }
    }
    for (ID3D12Resource* u : uploads) u->Release();
    fence->Release();
    list->Release();
    alloc->Release();
#endif
}

static OverlayTex EnsureIcon(uint32_t imageId)
{
    if (auto it = g_iconCache.find(imageId); it != g_iconCache.end()) return it->second;
    if (g_nextIconSlot >= kHeapSlots) return {};
    if (auto png = AchievementImage(imageId); !png.empty())
    {
        PendingIconUpload p;
        p.imageId = imageId;
        if (DecodePng(nullptr, &png, p.px, p.w, p.h))
        {
            p.slot = g_nextIconSlot++;
            UploadIconsBatch({ std::move(p) });
            if (auto it = g_iconCache.find(imageId); it != g_iconCache.end()) return it->second;
        }
    }
    return {};
}

// Achievement icons (from the game's XDBF + Magical Masters DLC), batch-uploaded once per unique imageId.
static void LoadIcons()
{
    g_iconsLoaded = true;
    const auto list = Achievements();
    std::vector<PendingIconUpload> batch;
    for (const auto& a : list)
    {
        if (g_iconCache.count(a.imageId) || g_nextIconSlot >= kHeapSlots) continue;
        bool dup = false;
        for (const auto& q : batch) if (q.imageId == a.imageId) { dup = true; break; }
        if (dup) continue;
        if (auto png = AchievementImage(a.imageId); !png.empty())
        {
            PendingIconUpload p;
            p.imageId = a.imageId;
            if (DecodePng(nullptr, &png, p.px, p.w, p.h))
            {
                p.slot = g_nextIconSlot++;
                batch.push_back(std::move(p));
            }
        }
    }
    if (!batch.empty()) UploadIconsBatch(batch);
    g_icons.assign(list.size(), OverlayTex{});
    for (size_t i = 0; i < list.size(); i++)
        if (auto it = g_iconCache.find(list[i].imageId); it != g_iconCache.end())
            g_icons[i] = it->second;
}

// The title art comes from the player's own copy: the game runs hidden and muted to its title
// screen, saves that frame and exits (PEGGLE2_CAPTURE_TITLE, render.cpp). Done once after
// installing, or on request.
static void StartTitleCapture(bool force)
{
#ifdef _WIN32
    std::error_code ec;
    if (!g_gameFound.load() || g_capture || (!force && std::filesystem::exists(TitleArtPath(), ec))) return;
    auto work = PortDir() / "userdata" / "capture";   // its own log and shader cache
    std::filesystem::create_directories(work, ec);
    if (force) std::filesystem::remove(TitleArtPath(), ec);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(self) + L"\" \"" + g_startGameDir.wstring() + L"\"";
    SetEnvironmentVariableW(L"PEGGLE2_CAPTURE_TITLE", TitleArtPath().wstring().c_str());
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, work.wstring().c_str(), &si, &pi))
    {
        CloseHandle(pi.hThread);
        g_capture = pi.hProcess;
        g_captureStart = peggle2::plat::TickMs();
        Log("[overlay] capturing the title screen for the start screen");
    }
    SetEnvironmentVariableW(L"PEGGLE2_CAPTURE_TITLE", nullptr);
#else
    std::error_code ec;
    if (!g_gameFound.load() || g_capturePid > 0 || (!force && std::filesystem::exists(TitleArtPath(), ec))) return;
    auto work = PortDir() / "userdata" / "capture";
    std::filesystem::create_directories(work, ec);
    if (force) std::filesystem::remove(TitleArtPath(), ec);
    std::string selfStr = peggle2::plat::ExecutablePath().string();
    std::string gameStr = g_startGameDir.string();
    std::string outStr = TitleArtPath().string();
    std::string workStr = work.string();
    // Use posix_spawn instead of fork()+setenv()+execv() so multi-threaded macOS Cocoa/Metal
    // processes never deadlock on heap/Obj-C locks across fork().
    std::vector<std::string> envStorage;
#if defined(__APPLE__)
    char** curEnv = *_NSGetEnviron();
#else
    char** curEnv = environ;
#endif
    if (curEnv)
    {
        for (char** p = curEnv; *p; ++p)
        {
            std::string entry(*p);
            if (entry.rfind("PEGGLE2_CAPTURE_TITLE=", 0) == 0 ||
                entry.rfind("PEGGLE2_TEST_HIDDEN=", 0) == 0 ||
                entry.rfind("PEGGLE2_LOG_DIR=", 0) == 0 ||
                entry.rfind("SDL_AUDIODRIVER=", 0) == 0)
                continue;
            envStorage.push_back(std::move(entry));
        }
    }
    envStorage.push_back("PEGGLE2_CAPTURE_TITLE=" + outStr);
    envStorage.push_back("PEGGLE2_TEST_HIDDEN=1");
    envStorage.push_back("PEGGLE2_LOG_DIR=" + workStr);
    envStorage.push_back("SDL_AUDIODRIVER=dummy");
    std::vector<char*> envp;
    envp.reserve(envStorage.size() + 1);
    for (auto& s : envStorage) envp.push_back(s.data());
    envp.push_back(nullptr);

    char* args[3] = { selfStr.data(), gameStr.data(), nullptr };
    pid_t pid = -1;
    if (posix_spawn(&pid, selfStr.c_str(), nullptr, nullptr, args, envp.data()) == 0 && pid > 0)
    {
        g_capturePid = pid;
        g_capture = reinterpret_cast<void*>(intptr_t(pid));
        g_captureStart = peggle2::plat::TickMs();
        Log("[overlay] capturing the title screen for the start screen (pid %d)", int(pid));
    }
#endif
}

// Render thread, every frame: finish a capture (reload the art), react to an install.
static void PollBackground()
{
#ifdef _WIN32
    if (g_capture && (WaitForSingleObject(g_capture, 0) == WAIT_OBJECT_0 || peggle2::plat::TickMs() - g_captureStart > 90000))
    {
        if (WaitForSingleObject(g_capture, 0) != WAIT_OBJECT_0) { TerminateProcess(g_capture, 1); Log("[overlay] title capture took too long: ended"); }
        CloseHandle(g_capture);
        g_capture = nullptr;
        LoadArt();
    }
#else
    if (g_capturePid > 0)
    {
        int status = 0;
        pid_t r = waitpid(g_capturePid, &status, WNOHANG);
        bool timedOut = (r == 0) && (peggle2::plat::TickMs() - g_captureStart > 90000);
        if (timedOut)
        {
            kill(g_capturePid, SIGKILL);
            waitpid(g_capturePid, &status, 0);
            Log("[overlay] title capture took too long: ended");
            r = g_capturePid;
        }
        if (r == g_capturePid || r < 0)
        {
            g_capturePid = -1;
            g_capture = nullptr;
            LoadArt();
        }
    }
#endif
    if (g_installed.exchange(false))
    {
        g_startGameDir = PortDir() / "game";
        g_gameFound = true;
        LoadAchievements(g_startGameDir, XboxLanguageId());
        g_iconsLoaded = false;
#ifndef _WIN32
        ApplyHostWindowIcon();
#endif
        StartTitleCapture(true);   // fresh art from the newly installed game
    }
    if ((g_boot.load() || g_starting.load()) && g_dlcAchDirty.exchange(false))
    {
        if (g_dlcIconsReload.exchange(false))
        {
            // Drop cached DLC badge SRVs so freshly extracted TROPHY00.TRP icons replace fallbacks.
            for (auto it = g_iconCache.begin(); it != g_iconCache.end();)
            {
                if (it->first >= 0xD1C00100u && it->first <= 0xD1C001FFu) it = g_iconCache.erase(it);
                else ++it;
            }
        }
        std::filesystem::path gameDir = g_startGameDir.empty() ? (PortDir() / "game") : g_startGameDir;
        RefreshDlcAchievements(gameDir);
        g_iconsLoaded = false;
    }
}

// Wait for the GPU to finish what was submitted (before the font texture is replaced: the HUD
// can be in every frame, so an earlier frame may still be drawing with it).
static void WaitGpuIdle()
{
#ifdef _WIN32
    static ID3D12Fence* fence = nullptr;
    static HANDLE ev = nullptr;
    static UINT64 value = 0;
    if (!fence)
    {
        if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return;
        ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    g_queue->Signal(fence, ++value);
    fence->SetEventOnCompletion(value, ev);
    WaitForSingleObject(ev, 2000);
#else
    if (g_vkDev != VK_NULL_HANDLE) vkDeviceWaitIdle(g_vkDev);
#endif
}

static constexpr ImGuiWindowFlags kHudFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;

// F2 / F3: top-left.
static void DrawHud(const HudInfo& hud)
{
    float s = g_fontScale;
    ImGui::SetNextWindowPos(ImVec2(12 * s, 12 * s));
    ImGui::SetNextWindowBgAlpha(0.65f);
    ImGui::Begin("##hud", nullptr, kHudFlags);
    bool smooth = hud.fpsValue >= 29.5f;
    ImGui::TextColored(smooth ? ImVec4(0.47f, 0.9f, 0.47f, 1) : ImVec4(1, 0.78f, 0.31f, 1), "%.0f fps", hud.fpsValue);
    if (hud.perf)
    {
        ImGui::Text("Worst frame %.1f ms   Render %.1f ms", hud.worstMs, hud.renderMs);
        ImGui::TextColored(hud.late10 ? ImVec4(1, 0.78f, 0.31f, 1) : ImVec4(0.9f, 0.9f, 0.9f, 1),
                           "Hitches on screen: %u last second, %u last 10 s", hud.lateSec, hud.late10);
        if (hud.times && hud.count > 0)
        {
            float peak = 0;
            for (int i = 0; i < hud.count; i++) peak = std::max(peak, hud.times[i]);
            char label[48];
            snprintf(label, sizeof(label), "frame time, peak %.0f ms", peak);
            ImGui::PlotLines("##ft", hud.times, hud.count, hud.offset, label, 0.0f, std::max(50.0f, peak),
                             ImVec2(ImGui::GetContentRegionAvail().x, 70 * s));
        }
    }
    ImGui::End();
}

// Achievement pop-up: bottom centre, while the achievement module shows one (the chime is its own).
// Drawn on the foreground layer: above everything, the settings panel included, and never focused.
// With popup_icon, the achievement's own picture (from the game's XDBF) sits left of the text.
static void DrawPopup(const std::string& title, const std::string& detail, uint32_t achievementId)
{
    float s = g_fontScale;
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 t = ImGui::CalcTextSize(title.c_str()), d = ImGui::CalcTextSize(detail.c_str());
    float pad = 14 * s, gap = 4 * s, textH = t.y + d.y + gap;
    ImTextureID icon = 0;
    if (GetSettings().popupIcon)
    {
        const auto list = Achievements();
        for (const auto& a : list)
        {
            if (a.id == achievementId)
            {
                OverlayTex h = EnsureIcon(a.imageId);
                if (h.ptr) icon = ImTextureID(h.ptr);
                break;
            }
        }
    }
    float iconSize = icon ? textH + 8 * s : 0, iconGap = icon ? 12 * s : 0;
    ImVec2 size(iconSize + iconGap + std::max(t.x, d.x) + pad * 2, std::max(textH, iconSize) + pad * 2);
    ImVec2 pos(vp->Pos.x + (vp->Size.x - size.x) * 0.5f, vp->Pos.y + vp->Size.y - 40 * s - size.y);
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(18, 20, 28, 225), 8 * s);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), IM_COL32(140, 220, 110, 160), 8 * s, 0, 1.5f * s);
    float textX = pos.x + pad + iconSize + iconGap, textY = pos.y + (size.y - textH) * 0.5f;
    if (icon)
    {
        ImVec2 i0(pos.x + pad, pos.y + (size.y - iconSize) * 0.5f);
        dl->AddImageRounded(icon, i0, ImVec2(i0.x + iconSize, i0.y + iconSize), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 6 * s);
    }
    dl->AddText(ImVec2(textX, textY), IM_COL32(140, 220, 110, 255), title.c_str());
    dl->AddText(ImVec2(textX, textY + t.y + gap), IM_COL32(240, 240, 240, 255), detail.c_str());
}

static int ShowDialog(const std::string& title, const std::string& text, bool question)
{
    Log("[overlay] %s: %s", title.c_str(), text.c_str());
    if (!g_open.load()) return 0;
    Dialog d{ title, text, question };
    std::unique_lock<std::mutex> lk(g_dialogLock);
    g_dialogs.push_back(&d);
    g_dialogCv.wait(lk, [&] { return d.answer >= 0 || !g_open.load(); });
    if (d.answer < 0) g_dialogs.erase(std::remove(g_dialogs.begin(), g_dialogs.end(), &d), g_dialogs.end());   // overlay closed
    return d.answer > 0 ? 1 : 0;
}

void OverlayMessage(const std::string& title, const std::string& text) { ShowDialog(title, text, false); }

// Worker thread: install from a package file (Xbox 360 STFS or PS4 CUSA00743 fPKG) and say how it went.
static void InstallFrom(const std::filesystem::path& file)
{
    std::string error;
    std::error_code ec;
    std::string ext = file.extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    const bool isPs4Dir = std::filesystem::is_directory(file, ec) &&
                          !std::filesystem::is_regular_file(file / "Default.xex", ec) &&
                          (std::filesystem::is_regular_file(file / "game_data" / "main.rsb", ec) ||
                           std::filesystem::is_regular_file(file / "main.rsb", ec));
    if (isPs4Dir || IsPs4PkgFile(file) || ext == ".pkg" || ext == ".rsb")
    {
        std::filesystem::path gameDir = g_startGameDir.empty() ? (PortDir() / "game") : g_startGameDir;
        std::string summary;
        if (InstallPs4ContentFrom(file, gameDir, 0, summary, error))
        {
            g_dlcIconsReload = true;
            g_dlcAchDirty = true;
            OverlayMessage("PS4 Magical Masters & HD Pack installed", summary + "\n\nPress Play to enjoy Magical Masters DLC and 1080p HD textures.");
        }
        else
            OverlayMessage("PS4 install failed", error);
        return;
    }
    if (InstallGamePackageFrom(file, error))
    {
        g_installed = true;
        OverlayMessage("Peggle 2 installed", "The game is installed. Press Play to start.");
    }
    else OverlayMessage("Install failed", error);
}
bool OverlayAsk(const std::string& title, const std::string& text) { return ShowDialog(title, text, true) == 1; }

void OverlayNotifyUpdate(const std::string& tag)
{
    std::lock_guard<std::mutex> lk(g_updateLock);
    g_availableUpdate = tag;
    g_updateToastPending = true;
    g_updateToastStart = 0;
}

void StartBackgroundUpdateCheck()
{
    if (!getenv("PEGGLE2_TEST_HIDDEN") && GetSettings().updateMode != "off") std::thread([] { CheckForUpdatesBackground(); }).detach();
}

static bool CurrentUpdateToast(std::string& title, std::string& detail, bool startTimer)
{
    std::lock_guard<std::mutex> lk(g_updateLock);
    if (!g_updateToastPending || g_availableUpdate.empty()) return false;
    uint64_t now = peggle2::plat::TickMs();
    if (g_updateToastStart == 0)
    {
        if (startTimer) g_updateToastStart = now;
    }
    else if (now - g_updateToastStart >= kUpdateToastMs)
    {
        g_updateToastPending = false;
        return false;
    }
    title = "Update available (" + g_availableUpdate + ")";
    int settingsVk = GetSettings().shortcuts[kShortcutSettings];
    detail = settingsVk > 0 ? ("Open " + KeyName(settingsVk) + " > About to update and restart.")
                            : std::string("Open Settings > About to update and restart.");
    return true;
}

// Render thread: the dialog at the front of the queue, as a modal over the settings.
static void DrawDialogs()
{
    std::lock_guard<std::mutex> lk(g_dialogLock);
    if (g_dialogs.empty()) return;
    Dialog* d = g_dialogs.front();
    std::string id = d->title + "##dialog";
    if (!ImGui::IsPopupOpen(id.c_str())) ImGui::OpenPopup(id.c_str());
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(vp->Size.x * 0.6f, FLT_MAX));
    if (ImGui::BeginPopupModal(id.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove))
    {
        ImGui::PushTextWrapPos(vp->Size.x * 0.55f);
        ImGui::TextUnformatted(d->text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        int answer = -1;
        if (d->question)
        {
            if (ImGui::Button("Yes")) answer = 1;
            if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
            ImGui::SameLine();
            if (ImGui::Button("No")) answer = 0;
        }
        else
        {
            if (ImGui::Button("OK")) answer = 0;
            if (ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
        }
        if (answer >= 0)
        {
            d->answer = answer;
            g_dialogs.pop_front();
            ImGui::CloseCurrentPopup();
            g_dialogCv.notify_all();
        }
        ImGui::EndPopup();
    }
}

// Dialogs block, so they run on a worker thread (one at a time); the overlay keeps drawing.
static void RunAsync(std::function<void()> fn)
{
    if (g_busy.exchange(true)) return;
    std::thread([fn = std::move(fn)] { fn(); g_busy = false; }).detach();
}

static void OpenFolder(const std::filesystem::path& p)
{
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    peggle2::plat::OpenExternal(p);
}

#ifdef _WIN32
// Wrap a PNG (e.g. game/SmallLogo.png) into a Vista+ .ico file (ICONDIR + ICONDIRENTRY + PNG bytes).
static bool BuildIcoFromPng(const std::filesystem::path& pngPath, const std::filesystem::path& icoPath)
{
    std::ifstream in(pngPath, std::ios::binary);
    if (!in) return false;
    std::vector<uint8_t> png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    static const uint8_t kSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (png.size() < 24 || memcmp(png.data(), kSig, 8) != 0) return false;
    uint32_t w = (uint32_t(png[16]) << 24) | (uint32_t(png[17]) << 16) | (uint32_t(png[18]) << 8) | png[19];
    uint32_t h = (uint32_t(png[20]) << 24) | (uint32_t(png[21]) << 16) | (uint32_t(png[22]) << 8) | png[23];
    uint32_t dataSize = uint32_t(png.size());
    uint32_t dataOffset = 22;
    uint8_t hdr[22] = {
        0, 0, 1, 0, 1, 0,
        uint8_t(w % 256), uint8_t(h % 256), 0, 0,
        1, 0, 32, 0,
        uint8_t(dataSize & 0xFF), uint8_t((dataSize >> 8) & 0xFF), uint8_t((dataSize >> 16) & 0xFF), uint8_t((dataSize >> 24) & 0xFF),
        uint8_t(dataOffset & 0xFF), uint8_t((dataOffset >> 8) & 0xFF), uint8_t((dataOffset >> 16) & 0xFF), uint8_t((dataOffset >> 24) & 0xFF),
    };
    std::error_code ec;
    std::filesystem::create_directories(icoPath.parent_path(), ec);
    std::ofstream out(icoPath, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write((const char*)hdr, sizeof(hdr));
    out.write((const char*)png.data(), std::streamsize(png.size()));
    return out.good();
}

static void CreateDesktopShortcut()
{
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool didCo = SUCCEEDED(hrCo);

    PWSTR desktopW = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktopW)) || !desktopW)
    {
        if (didCo) CoUninitialize();
        OverlayMessage("Desktop shortcut", "Could not locate your Desktop folder.");
        return;
    }
    std::filesystem::path lnkPath = std::filesystem::path(desktopW) / L"Peggle 2.lnk";
    CoTaskMemFree(desktopW);

    wchar_t selfW[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, selfW, MAX_PATH);
    std::filesystem::path workDir = PortDir();

    // Prefer the player's installed SmallLogo.png converted to userdata/peggle2.ico.
    std::filesystem::path iconPath = selfW;
    std::filesystem::path logo = (!g_startGameDir.empty() ? g_startGameDir : (workDir / "game")) / "SmallLogo.png";
    std::filesystem::path ico = workDir / "userdata" / "peggle2.ico";
    if (BuildIcoFromPng(logo, ico)) iconPath = ico;

    IShellLinkW* sl = nullptr;
    IPersistFile* pf = nullptr;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) &&
              SUCCEEDED(sl->SetPath(selfW)) &&
              SUCCEEDED(sl->SetWorkingDirectory(workDir.wstring().c_str())) &&
              SUCCEEDED(sl->SetDescription(L"Peggle 2")) &&
              SUCCEEDED(sl->SetIconLocation(iconPath.wstring().c_str(), 0)) &&
              SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf))) &&
              SUCCEEDED(pf->Save(lnkPath.wstring().c_str(), TRUE));
    if (pf) pf->Release();
    if (sl) sl->Release();
    if (didCo) CoUninitialize();

    if (ok) OverlayMessage("Desktop shortcut", "Created \"Peggle 2\" shortcut on your Desktop.");
    else OverlayMessage("Desktop shortcut", "Could not create the Desktop shortcut.");
}

bool OverlayInit(HWND hwnd, ID3D12Device* device, ID3D12CommandQueue* queue, int framesInFlight)
{
    g_hwnd = hwnd;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kHeapSlots;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_srvHeap)))) { Log("[overlay] descriptor heap failed"); return false; }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX12_Init(device, framesInFlight, DXGI_FORMAT_B8G8R8A8_UNORM, g_srvHeap,
                        g_srvHeap->GetCPUDescriptorHandleForHeapStart(), g_srvHeap->GetGPUDescriptorHandleForHeapStart());
    g_device = device;
    g_queue = queue;
    RECT rc{};
    GetClientRect(hwnd, &rc);
    float initScale = (rc.bottom > rc.top) ? std::clamp(float(rc.bottom - rc.top) / 720.0f, 0.75f, 3.0f) : 1.0f;
    BuildFonts(initScale);
    ImGui_ImplDX12_CreateDeviceObjects();
    LoadArt();
    g_ready = true;
    RendererWake();
    int settingsVk = GetSettings().shortcuts[kShortcutSettings];
    Log("[overlay] ready (%s)", settingsVk > 0 ? KeyName(settingsVk).c_str() : "disabled");
    return true;
}
#else
static void CreateDesktopShortcut()
{
#if defined(__linux__)
    const char* home = getenv("HOME");
    if (!home || !*home) { OverlayMessage("Desktop shortcut", "Could not locate HOME."); return; }

    auto shellSingleQuote = [](const std::string& s) {
        std::string out = "'";
        for (char c : s)
        {
            if (c == '\'') out += "'\\''";
            else out.push_back(c);
        }
        out.push_back('\'');
        return out;
    };

    // Resolve the user's actual Desktop directory (handles localized Ubuntu installs via xdg-user-dir).
    std::filesystem::path desktopDir;
    if (FILE* p = popen("xdg-user-dir DESKTOP 2>/dev/null", "r"))
    {
        char buf[1024]{};
        if (fgets(buf, sizeof(buf), p))
        {
            std::string line(buf);
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
            if (!line.empty()) desktopDir = line;
        }
        pclose(p);
    }
    std::error_code ec;
    if (desktopDir.empty() || !std::filesystem::is_directory(desktopDir, ec))
        desktopDir = std::filesystem::path(home) / "Desktop";

    std::filesystem::path appsDir = std::filesystem::path(home) / ".local" / "share" / "applications";
    std::filesystem::create_directories(appsDir, ec);

    std::filesystem::path self = peggle2::plat::ExecutablePath();
    std::filesystem::path workDir = PortDir();
    std::filesystem::path icon = (!g_startGameDir.empty() ? g_startGameDir : (workDir / "game")) / "SmallLogo.png";

    // Escape special characters inside quoted Exec= per FreeDesktop Desktop Entry spec.
    std::string execQuoted = "\"";
    for (char c : self.string())
    {
        if (c == '"' || c == '`' || c == '$' || c == '\\') execQuoted.push_back('\\');
        execQuoted.push_back(c);
    }
    execQuoted.push_back('"');

    std::string desktopEntry =
        "[Desktop Entry]\n"
        "Version=1.0\n"
        "Type=Application\n"
        "Name=Peggle 2\n"
        "Comment=Peggle 2 Recompiled\n"
        "Exec=" + execQuoted + "\n"
        "Path=" + workDir.string() + "\n"
        "Terminal=false\n"
        "StartupNotify=true\n"
        "Categories=Game;\n";
    if (std::filesystem::exists(icon, ec))
        desktopEntry += "Icon=" + icon.string() + "\n";

    auto writeDesktopFile = [&](const std::filesystem::path& target, bool markTrusted) -> bool {
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(desktopEntry.data(), std::streamsize(desktopEntry.size()));
        out.close();
        if (!out) return false;
        std::filesystem::permissions(target,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec |
            std::filesystem::perms::group_read | std::filesystem::perms::group_exec |
            std::filesystem::perms::others_read | std::filesystem::perms::others_exec,
            std::filesystem::perm_options::replace, ec);
        if (markTrusted)
        {
            // Ubuntu GNOME Desktop Icons (DING) requires metadata::trusted=true to allow double-click launch.
            std::string cmd = "gio set " + shellSingleQuote(target.string()) + " metadata::trusted true >/dev/null 2>&1";
            (void)std::system(cmd.c_str());
        }
        return true;
    };

    bool wroteApp = writeDesktopFile(appsDir / "Peggle2.desktop", false);
    if (wroteApp)
    {
        std::string upd = "update-desktop-database " + shellSingleQuote(appsDir.string()) + " >/dev/null 2>&1";
        (void)std::system(upd.c_str());
    }
    bool wroteDesk = false;
    std::filesystem::path deskFile = desktopDir / "Peggle2.desktop";
    if (std::filesystem::is_directory(desktopDir, ec))
        wroteDesk = writeDesktopFile(deskFile, true);

    if (wroteDesk && wroteApp)
        OverlayMessage("Desktop shortcut",
                       "Created Desktop shortcut (" + deskFile.string() + ") and added Peggle 2 to your application menu.\n\n"
                       "Note: If Ubuntu asks on first click, right-click the Desktop icon and choose \"Allow Launching\".");
    else if (wroteDesk)
        OverlayMessage("Desktop shortcut", "Created " + deskFile.string());
    else if (wroteApp)
        OverlayMessage("Desktop shortcut", "Added Peggle 2 to your application menu (" + (appsDir / "Peggle2.desktop").string() + ").");
    else
        OverlayMessage("Desktop shortcut", "Could not write desktop entry.");
#elif defined(__APPLE__)
    const char* home = getenv("HOME");
    if (!home || !*home) { OverlayMessage("Desktop shortcut", "Could not locate HOME."); return; }
    std::error_code ec;
    std::filesystem::path desktopDir = std::filesystem::path(home) / "Desktop";
    std::filesystem::path self = peggle2::plat::ExecutablePath();
    std::filesystem::path appBundle;
    for (auto p = self; p.has_parent_path() && p != p.parent_path(); p = p.parent_path())
        if (p.extension() == ".app") { appBundle = p; break; }

    if (!appBundle.empty())
    {
        std::filesystem::path linkPath = desktopDir / "Peggle 2.app";
        if (std::filesystem::exists(linkPath, ec) && std::filesystem::equivalent(appBundle, linkPath, ec))
        {
            OverlayMessage("Desktop shortcut", "Peggle 2.app is already on your Desktop.");
            return;
        }
        std::filesystem::remove(linkPath, ec);
        std::filesystem::create_directory_symlink(appBundle, linkPath, ec);
        if (!ec) OverlayMessage("Desktop shortcut", "Created \"Peggle 2.app\" shortcut on your Desktop.");
        else OverlayMessage("Desktop shortcut", "Could not create Desktop shortcut (" + ec.message() + ").");
    }
    else
    {
        std::filesystem::path cmdFile = desktopDir / "Peggle 2.command";
        std::ofstream out(cmdFile, std::ios::binary | std::ios::trunc);
        if (out)
        {
            out << "#!/bin/bash\ncd " << peggle2::plat::ShellSingleQuote(PortDir().string())
                << " && exec " << peggle2::plat::ShellSingleQuote(self.string()) << " \"$@\"\n";
            out.close();
            std::filesystem::permissions(cmdFile,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec |
                std::filesystem::perms::group_read | std::filesystem::perms::group_exec |
                std::filesystem::perms::others_read | std::filesystem::perms::others_exec,
                std::filesystem::perm_options::replace, ec);
            OverlayMessage("Desktop shortcut", "Created \"Peggle 2.command\" shortcut on your Desktop.");
        }
        else OverlayMessage("Desktop shortcut", "Could not write Desktop shortcut.");
    }
#else
    OverlayMessage("Desktop shortcut", "Desktop shortcuts are not supported on this platform.");
#endif
}

bool OverlayInitVk(SDL_Window* window, VkInstance_T* instance, VkPhysicalDevice_T* physDevice,
                   VkDevice_T* device, uint32_t queueFamily, VkQueue_T* queue,
                   VkRenderPass_T* renderPass, uint32_t minImageCount, uint32_t imageCount)
{
    (void)instance; (void)minImageCount; (void)imageCount;
    g_sdlWin = window;
    g_vkPhys = physDevice;
    g_vkDev = device;
    g_vkQueueFamily = queueFamily;
    g_vkQueue = queue;

    VkDescriptorPoolSize poolSizes[] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256 },
    };
    VkDescriptorPoolCreateInfo dpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 256;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(g_vkDev, &dpci, nullptr, &g_vkPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    if (vkCreateCommandPool(g_vkDev, &cpci, nullptr, &g_vkCmdPool) != VK_SUCCESS) return false;

    VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(g_vkDev, &sci, nullptr, &g_vkSampler) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding bind{};
    bind.binding = 0;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bind.descriptorCount = 1;
    bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dslci.bindingCount = 1;
    dslci.pBindings = &bind;
    if (vkCreateDescriptorSetLayout(g_vkDev, &dslci, nullptr, &g_vkDsLayout) != VK_SUCCESS) return false;

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(float) * 4;
    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &g_vkDsLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(g_vkDev, &plci, nullptr, &g_vkPipeLayout) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo vsci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    vsci.codeSize = sizeof(kVkOverlayVertSpv);
    vsci.pCode = kVkOverlayVertSpv;
    VkShaderModuleCreateInfo fsci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    fsci.codeSize = sizeof(kVkOverlayFragSpv);
    fsci.pCode = kVkOverlayFragSpv;
    if (vkCreateShaderModule(g_vkDev, &vsci, nullptr, &g_vkVertMod) != VK_SUCCESS ||
        vkCreateShaderModule(g_vkDev, &fsci, nullptr, &g_vkFragMod) != VK_SUCCESS)
        return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g_vkVertMod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = g_vkFragMod;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vbind{};
    vbind.binding = 0;
    vbind.stride = sizeof(VkOverlayVert);
    vbind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    VkVertexInputAttributeDescription vattrs[3]{};
    vattrs[0] = { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(VkOverlayVert, x) };
    vattrs[1] = { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(VkOverlayVert, u) };
    vattrs[2] = { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(VkOverlayVert, col) };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vbind;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = vattrs;

    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dynStates;

    VkGraphicsPipelineCreateInfo gpci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = g_vkPipeLayout;
    gpci.renderPass = renderPass;
    gpci.subpass = 0;
    if (vkCreateGraphicsPipelines(g_vkDev, VK_NULL_HANDLE, 1, &gpci, nullptr, &g_vkPipe) != VK_SUCCESS)
        return false;

    for (uint32_t i = 0; i < kVkOverlayFrames; ++i)
        if (!EnsureVkFrameBuf(g_vkFrameBufs[i], 2ull << 20)) return false;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendRendererName = "peggle2_vulkan_staged";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL2_InitForVulkan(window);

    int ww = 1280, wh = 720, dw = 1280, dh = 720;
    SDL_GetWindowSize(window, &ww, &wh);
    SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
    float initScale = wh > 0 ? std::clamp(float(wh) / 720.0f, 0.75f, 3.0f) : 1.0f;
    float initDpi = (wh > 0 && dh > 0) ? std::clamp(float(dh) / float(wh), 1.0f, 3.0f) : 1.0f;
    BuildFonts(initScale, initDpi);
    LoadArt();
    g_ready = true;
    RendererWake();
    int settingsVk = GetSettings().shortcuts[kShortcutSettings];
    Log("[overlay] Vulkan/SDL2 overlay ready (%s, DEVICE_LOCAL staged)", settingsVk > 0 ? KeyName(settingsVk).c_str() : "disabled");
    return true;
}

void OverlaySetSwapchainImageCountVk(uint32_t minImageCount)
{
    (void)minImageCount;
}

void OverlayShutdownVk()
{
    if (!g_ready || g_vkDev == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(g_vkDev);
    for (uint32_t i = 0; i < kVkOverlayFrames; ++i) DestroyVkFrameBuf(g_vkFrameBufs[i]);
    DestroyVkTex(g_vkFontTex);
    for (auto& t : g_vkTextures) DestroyVkTex(t);
    g_vkTextures.clear();
    g_icons.clear();
    g_iconCache.clear();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    if (g_vkPipe) { vkDestroyPipeline(g_vkDev, g_vkPipe, nullptr); g_vkPipe = VK_NULL_HANDLE; }
    if (g_vkVertMod) { vkDestroyShaderModule(g_vkDev, g_vkVertMod, nullptr); g_vkVertMod = VK_NULL_HANDLE; }
    if (g_vkFragMod) { vkDestroyShaderModule(g_vkDev, g_vkFragMod, nullptr); g_vkFragMod = VK_NULL_HANDLE; }
    if (g_vkPipeLayout) { vkDestroyPipelineLayout(g_vkDev, g_vkPipeLayout, nullptr); g_vkPipeLayout = VK_NULL_HANDLE; }
    if (g_vkDsLayout) { vkDestroyDescriptorSetLayout(g_vkDev, g_vkDsLayout, nullptr); g_vkDsLayout = VK_NULL_HANDLE; }
    if (g_vkSampler) { vkDestroySampler(g_vkDev, g_vkSampler, nullptr); g_vkSampler = VK_NULL_HANDLE; }
    if (g_vkCmdPool) { vkDestroyCommandPool(g_vkDev, g_vkCmdPool, nullptr); g_vkCmdPool = VK_NULL_HANDLE; }
    if (g_vkPool) { vkDestroyDescriptorPool(g_vkDev, g_vkPool, nullptr); g_vkPool = VK_NULL_HANDLE; }
    g_vkDev = VK_NULL_HANDLE;
    g_ready = false;
}
#endif

bool OverlayOpen() { return g_open.load() || g_achOpen.load(); }

void OverlayOpenAchievements()
{
    if (!g_ready || g_boot.load()) return;
    if (g_open.load()) return;   // F1 settings already open
    if (g_achOpen.exchange(true)) return;
    g_achJustOpened.store(true, std::memory_order_release);
    ClearHostKeys();
    MouseAimButton(0, false);
    MouseAimButton(1, false);
    PostNotification(kXnSysUi, 1);
    RendererWake();
    Log("[overlay] achievements menu opened");
}

void OverlayToggle()
{
    if (!g_ready || g_boot.load()) return;
    if (g_achOpen.load()) CloseAchievementsOverlay();
    if (!g_open.load())
    {
        g_captureRow = -1;
        g_captureShortcut = -1;
        g_focusFirst = true;
        ClearHostKeys();
        MouseAimButton(0, false);
        MouseAimButton(1, false);
#ifdef _WIN32
        if (GetCapture() == g_hwnd) ReleaseCapture();
#endif
        g_open = true;
        Log("[overlay] opened");
    }
    else
    {
        g_open = false;
        g_dialogCv.notify_all();
        g_captureRow = -1;
        g_captureShortcut = -1;
        SavePortSettings();
        g_closed = true;
        Log("[overlay] closed, settings saved");
    }
}

bool OverlayTakeClosed() { return g_closed.exchange(false); }

bool OverlayBootMenu() { return g_boot.load(); }
bool OverlayStartingGame() { return g_starting.load(); }
void OverlaySetStartingGame() { g_starting.store(true); RendererWake(); }
void OverlayClearStartingGame()
{
    if (g_starting.exchange(false))
    {
#ifndef _WIN32
        if (g_art && !g_boot.load()) g_releaseArtPending.store(true, std::memory_order_release);
#endif
    }
}

bool RunBootSettings(const std::filesystem::path& gameDir)
{
    for (int i = 0; i < 10000 && !g_ready; i++) peggle2::plat::SleepMs(1);   // the renderer creates the overlay
    if (!g_ready) { Log("[overlay] not available: starting the game"); return !gameDir.empty(); }
    g_startGameDir = gameDir;
    g_gameFound = !gameDir.empty();
#ifdef _WIN32
    DragAcceptFiles(g_hwnd, TRUE);   // a package dropped onto the window installs it
#endif
    g_captureRow = -1;
    g_captureShortcut = -1;
    g_bootResult = 0;
    g_focusFirst = true;
    g_boot = true;
    g_open = true;
    RendererWake();
    Log("[overlay] start screen");
    if (g_gameFound.load() && Achievements().empty())
        std::thread([gameDir] { LoadAchievements(gameDir, XboxLanguageId()); }).detach();
    if (!getenv("PEGGLE2_TEST_HIDDEN") && GetSettings().updateMode != "off") RunAsync([] { CheckForUpdates(false); });
    StartTitleCapture(false);        // first start after installing: the backdrop
    while (g_bootResult.load() == 0) peggle2::plat::SleepMs(10);
    if (g_bootResult.load() != 1 && IsPs4InstallRunning())
    {
        CancelPs4Install();
        for (int i = 0; i < 300 && IsPs4InstallRunning(); ++i) peggle2::plat::SleepMs(10);
    }
#ifdef _WIN32
    DragAcceptFiles(g_hwnd, FALSE);
#endif
    if (g_bootResult.load() == 1) g_starting = true;   // keep title art + "Loading..." until first game frame
    g_open = false;
    g_boot = false;
    SavePortSettings();
    g_closed = true;   // apply what the renderer applies (fullscreen, F2/F3)
    Log("[overlay] start screen: %s", g_bootResult.load() == 1 ? "play" : "quit");
    return g_bootResult.load() == 1;
}

void OverlayFilterPad(XINPUT_GAMEPAD& p)
{
    if (OverlayOpen()) { p = XINPUT_GAMEPAD{}; return; }
    if (g_eatPadRelease.load(std::memory_order_acquire))
    {
        if (p.wButtons & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_A))
            p.wButtons &= ~(XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_A);
        else
            g_eatPadRelease.store(false, std::memory_order_release);
    }
}

#ifdef _WIN32
bool OverlayWndProc(HWND hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* out)
{
    if (!OverlayOpen()) return false;
    *out = 0;
    bool achOnly = !g_open.load() && g_achOpen.load();
    if (msg == WM_DROPFILES)
    {
        HDROP drop = HDROP(wp);
        wchar_t file[MAX_PATH] = L"";
        DragQueryFileW(drop, 0, file, MAX_PATH);
        DragFinish(drop);
        std::filesystem::path f = file;
        if (g_boot.load() && file[0]) RunAsync([f] { InstallFrom(f); });
        return true;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
    {
        int vk = int(wp);
        if (achOnly)
        {
            if (vk == VK_ESCAPE && !(lp & (1 << 30))) { CloseAchievementsOverlay(); return true; }
            int settingsVk = GetSettings().shortcuts[kShortcutSettings];
            if (settingsVk && vk == settingsVk && !(lp & (1 << 30))) { OverlayToggle(); return true; }
        }
        else if (g_captureRow >= 0 || g_captureShortcut >= 0)   // binding a key or shortcut
        {
            if (vk == VK_LSHIFT || vk == VK_RSHIFT) vk = VK_SHIFT;
            if (vk == VK_LCONTROL || vk == VK_RCONTROL) vk = VK_CONTROL;
            if (vk == VK_LMENU || vk == VK_RMENU) vk = VK_MENU;
            int& target = g_captureRow >= 0 ? GetSettings().keys[g_captureRow][g_captureSlot]
                                            : GetSettings().shortcuts[g_captureShortcut];
            if (vk == VK_DELETE)
            {
                target = 0;
                if (g_captureShortcut == kShortcutSettings) GetSettings().skipLauncher = false;
            }
            else if (vk != VK_ESCAPE) target = vk;
            PublishInputSettings();
            g_captureRow = -1;
            g_captureShortcut = -1;
            return true;
        }
        else
        {
            int settingsVk = GetSettings().shortcuts[kShortcutSettings];
            if (((settingsVk && vk == settingsVk) || vk == VK_ESCAPE) && !(lp & (1 << 30)) && !g_boot.load())
            {
                // Esc first closes an open dropdown (ImGui), then the overlay.
                if (vk == VK_ESCAPE && ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) { ImGui_ImplWin32_WndProcHandler(hwnd, msg, WPARAM(wp), LPARAM(lp)); return true; }
                OverlayToggle();
                return true;
            }
        }
    }
    LRESULT r = ImGui_ImplWin32_WndProcHandler(hwnd, msg, WPARAM(wp), LPARAM(lp));
    // Input stays with the overlay; window management (size, focus, close) goes on as usual.
    switch (msg)
    {
    case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR:
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_LBUTTONDBLCLK:
        *out = r;
        return true;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) { *out = r ? r : (SetCursor(LoadCursor(nullptr, IDC_ARROW)), TRUE); return true; }
        return false;
    }
    return false;
}
#else
bool OverlaySdlEvent(const SDL_Event* ev, int vk)
{
    if (!g_ready || !ev) return false;
    if (ev->type == SDL_DROPFILE && g_boot.load() && ev->drop.file)
    {
        std::filesystem::path f(ev->drop.file);
        SDL_free(ev->drop.file);
        RunAsync([f] { InstallFrom(f); });
        return true;
    }
    if (!OverlayOpen()) return false;
    bool achOnly = !g_open.load() && g_achOpen.load();
    if (ev->type == SDL_KEYDOWN && vk > 0)
    {
        bool repeat = ev->key.repeat != 0;
        if (achOnly)
        {
            if (vk == VK_ESCAPE && !repeat) { CloseAchievementsOverlay(); return true; }
            int settingsVk = GetSettings().shortcuts[kShortcutSettings];
            if (settingsVk && vk == settingsVk && !repeat) { OverlayToggle(); return true; }
        }
        else if (g_captureRow >= 0 || g_captureShortcut >= 0)
        {
            if (vk == VK_LSHIFT || vk == VK_RSHIFT) vk = VK_SHIFT;
            if (vk == VK_LCONTROL || vk == VK_RCONTROL) vk = VK_CONTROL;
            if (vk == VK_LMENU || vk == VK_RMENU) vk = VK_MENU;
            int& target = g_captureRow >= 0 ? GetSettings().keys[g_captureRow][g_captureSlot]
                                            : GetSettings().shortcuts[g_captureShortcut];
            if (vk == VK_DELETE)
            {
                target = 0;
                if (g_captureShortcut == kShortcutSettings) GetSettings().skipLauncher = false;
            }
            else if (vk != VK_ESCAPE) target = vk;
            PublishInputSettings();
            g_captureRow = -1;
            g_captureShortcut = -1;
            return true;
        }
        else
        {
            int settingsVk = GetSettings().shortcuts[kShortcutSettings];
            if (((settingsVk && vk == settingsVk) || vk == VK_ESCAPE) && !repeat && !g_boot.load())
            {
                if (vk == VK_ESCAPE && ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId))
                {
                    ImGui_ImplSDL2_ProcessEvent(ev);
                    return true;
                }
                OverlayToggle();
                return true;
            }
        }
    }
    ImGui_ImplSDL2_ProcessEvent(ev);
    switch (ev->type)
    {
    case SDL_KEYDOWN: case SDL_KEYUP: case SDL_TEXTINPUT:
    case SDL_MOUSEMOTION: case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: case SDL_MOUSEWHEEL:
        return true;
    default:
        return false;
    }
}
#endif

bool OverlayWantsFrame(const HudInfo& hud)
{
    if (!g_ready) return false;
#ifndef _WIN32
    if (g_releaseArtPending.exchange(false, std::memory_order_acq_rel) && !g_boot.load() && !g_starting.load())
    {
        if (g_artVkIndex < g_vkTextures.size())
        {
            if (g_vkDev != VK_NULL_HANDLE) vkDeviceWaitIdle(g_vkDev);
            DestroyVkTex(g_vkTextures[g_artVkIndex]);
            g_artVkIndex = SIZE_MAX;
            g_artSrv = {};
            g_art = false;
            g_artW = g_artH = 0;
            peggle2::plat::TrimHeap();
        }
    }
#endif
    PollBackground();
    std::string title, detail;
    LobbyRect hover;
    float lAlpha = 0;
    bool lightFill = false, showSettings = false, showStart = false;
    MouseLobbyStaticButtons(showSettings, showStart, lAlpha);
    bool lobbyUi = showSettings || showStart || MouseLobbyHoverRect(hover, lightFill);
    return OverlayOpen() || g_starting.load() || MouseHelpBackHovered() || lobbyUi || AreaNavActive() || hud.fps || hud.perf || CurrentAchievementPopup(title, detail) || CurrentUpdateToast(title, detail, false);
}

static void BuildOverlayFrame(unsigned width, unsigned height, const HudInfo& hud)
{
    bool settings = g_open.load();
    bool achMenu = !settings && g_achOpen.load();
    bool interactive = settings || achMenu;
    bool starting = !interactive && g_starting.load();
    std::string title, detail;
    uint32_t popupId = 0xFFFFFFFF;
    bool popup = CurrentAchievementPopup(title, detail, &popupId);
    if (!popup) popup = CurrentUpdateToast(title, detail, true);
    bool helpBack = !interactive && !starting && MouseHelpBackHovered();
    LobbyRect hover;
    bool lightFill = false;
    bool lobbyHover = !interactive && !starting && MouseLobbyHoverRect(hover, lightFill);
    bool lobbyShowSettings = false, lobbyShowStart = false;
    float lobbyHintAlpha = 0.0f;
    if (!interactive && !starting) MouseLobbyStaticButtons(lobbyShowSettings, lobbyShowStart, lobbyHintAlpha);
    bool areaBar = !interactive && !starting && AreaNavActive();
    // How to Play draws Back outside its pointer tree. Outline it in the
    // same viewport as the game so the hover follows letterboxing and stretch.
    if (helpBack)
    {
        float sx = width / 1280.0f, sy = height / 720.0f;
        if (!GetSettings().stretch) sx = sy = std::min(sx, sy);
        float left = (width - 1280 * sx) * 0.5f, top = (height - 720 * sy) * 0.5f;
        ImVec2 lo(left + 45 * sx, top + 654 * sy), hi(left + 266 * sx, top + 707 * sy);
        auto* draw = ImGui::GetForegroundDrawList();
        draw->AddRect(lo, hi, IM_COL32(255, 191, 43, 90), 17 * sy, 0, 8 * sy);
        draw->AddRect(lo, hi, IM_COL32(255, 241, 165, 255), 17 * sy, 0, 3 * sy);
    }
    if ((lobbyShowSettings || lobbyShowStart) && lobbyHintAlpha > 0.01f)
    {
        float sx = width / 1280.0f, sy = height / 720.0f;
        if (!GetSettings().stretch) sx = sy = std::min(sx, sy);
        float left = (width - 1280 * sx) * 0.5f, top = (height - 720 * sy) * 0.5f;
        auto* draw = ImGui::GetForegroundDrawList();
        int fillA = int(std::lround(64.0f * lobbyHintAlpha));
        int rimA = int(std::lround(135.0f * lobbyHintAlpha));
        auto drawHint = [&](const LobbyRect& r) {
            ImVec2 lo(left + r.x0 * sx, top + r.y0 * sy), hi(left + r.x1 * sx, top + r.y1 * sy);
            draw->AddRectFilled(lo, hi, IM_COL32(14, 34, 62, fillA), r.radius * sy);
            draw->AddRect(lo, hi, IM_COL32(140, 205, 245, rimA), r.radius * sy, 0, 1.8f * sy);
        };
        if (GetSettings().mouseAim && MouseDuelSessionActive() && (GetSettings().p2Inputs & kInputMouse))
        {
            bool joined;
            int selected = MouseLobbySelection(joined);
            // Fade both player labels in with the native lobby's Settings hint.
            const int labelA = int(std::lround(255.0f * lobbyHintAlpha));
            const int panelA = int(std::lround(205.0f * lobbyHintAlpha));
            const int borderA = int(std::lround(235.0f * lobbyHintAlpha));
            auto panel = [&](float center, const char* label, bool active) {
                ImVec2 size = ImGui::CalcTextSize(label);
                float x = left + center * sx, y = top + 528 * sy - size.y * 0.5f;
                float half = size.x * 0.5f + 9 * sx;
                ImVec2 lo(x - half, y - 6 * sy), hi(x + half, y + size.y + 6 * sy);
                draw->AddRectFilled(lo, hi, IM_COL32(10, 25, 46, panelA), 10 * sy);
                if (active) draw->AddRect(lo, hi, IM_COL32(200, 240, 255, borderA), 10 * sy, 0, 2 * sy);
                draw->AddText(ImVec2(x - size.x * 0.5f, y), IM_COL32(255, 255, 255, labelA), label);
            };
            if (GetSettings().p1Inputs & kInputMouse)
                panel(115, selected == 0 ? "Selecting P1" : "Select P1", selected == 0);
            panel(1165, !joined ? "Click to join" : selected == 1 ? "Selecting P2" : "Select P2", selected == 1);
        }
        if (lobbyShowSettings && MouseLobbyLevelFallback())
        {
            const char* note = "Level locked. Kept your other settings and selected an unlocked level.";
            const ImVec2 size = ImGui::CalcTextSize(note);
            const ImVec2 pos(left + 640 * sx - size.x / 2, top + 590 * sy);
            draw->AddRectFilled({pos.x - 10, pos.y - 5}, {pos.x + size.x + 10, pos.y + size.y + 5},
                                IM_COL32(14, 34, 62, 235), 6);
            draw->AddText(pos, IM_COL32_WHITE, note);
        }
        if (lobbyShowSettings) drawHint(MouseLobbySettingsRect());
        if (lobbyShowStart)    drawHint(kLobbyStart);
    }
    if (lobbyHover)
    {
        float sx = width / 1280.0f, sy = height / 720.0f;
        if (!GetSettings().stretch) sx = sy = std::min(sx, sy);
        float left = (width - 1280 * sx) * 0.5f, top = (height - 720 * sy) * 0.5f;
        ImVec2 lo(left + hover.x0 * sx, top + hover.y0 * sy);
        ImVec2 hi(left + hover.x1 * sx, top + hover.y1 * sy);
        auto* draw = ImGui::GetForegroundDrawList();
        const float mid = (lo.y + hi.y) * 0.5f;
        if (hover.shape == LobbyRect::LeftPanel || hover.shape == LobbyRect::RightPanel)
        {
            bool right = hover.shape == LobbyRect::RightPanel;
            float outer = right ? hi.x : lo.x, inner = right ? lo.x : hi.x;
            ImVec2 points[] = {{outer, lo.y}, {inner, lo.y}, {inner + (right ? 30 : -30) * sx, mid},
                               {inner, hi.y}, {outer, hi.y}};
            draw->AddPolyline(points, 5, IM_COL32(140, 220, 255, 100), ImDrawFlags_Closed, 7 * sy);
            draw->AddPolyline(points, 5, IM_COL32(255, 255, 255, 230), ImDrawFlags_None, 2.5f * sy);
        }
        else
        {
            float radius = hover.radius * sy;
            draw->AddRectFilled(lo, hi, IM_COL32(255, 255, 255, lightFill ? 26 : 34), radius);
            draw->AddRect(lo, hi, IM_COL32(140, 220, 255, 70), radius, 0, 8 * sy);
            draw->AddRect(lo, hi, IM_COL32(210, 245, 255, 115), radius, 0, 4 * sy);
            draw->AddRect(lo, hi, IM_COL32(255, 255, 255, 240), radius, 0, 2.4f * sy);
        }
    }
    if (areaBar) AreaNavDrawOverlay(width, height);
    if (starting) DrawLoading();
    if (hud.fps || hud.perf) DrawHud(hud);
    if (popup) DrawPopup(title, detail, popupId);
    if (settings) DrawUi(width, height);
    else if (achMenu) DrawAchievementsOverlay(width, height);
}

#ifdef _WIN32
void OverlayRender(ID3D12GraphicsCommandList* list, uint64_t rtv, unsigned width, unsigned height, const HudInfo& hud)
{
    if (!g_ready) return;
    bool settings = g_open.load();
    bool achMenu = !settings && g_achOpen.load();
    bool interactive = settings || achMenu;
    bool starting = !interactive && g_starting.load();
    std::string title, detail;
    uint32_t popupId = 0xFFFFFFFF;
    bool popup = CurrentAchievementPopup(title, detail, &popupId);
    if (!popup) popup = CurrentUpdateToast(title, detail, true);
    bool helpBack = !interactive && !starting && MouseHelpBackHovered();
    LobbyRect hover;
    bool lightFill = false;
    bool lobbyHover = !interactive && !starting && MouseLobbyHoverRect(hover, lightFill);
    bool lobbyShowSettings = false, lobbyShowStart = false;
    float lobbyHintAlpha = 0.0f;
    if (!interactive && !starting) MouseLobbyStaticButtons(lobbyShowSettings, lobbyShowStart, lobbyHintAlpha);
    bool areaBar = !interactive && !starting && AreaNavActive();
    if (!interactive && !starting && !hud.fps && !hud.perf && !popup && !helpBack && !lobbyHover && !lobbyShowSettings && !lobbyShowStart && !areaBar) return;
    // The font follows the window's height (rebuilt once the GPU is done with the old one).
    float scale = std::clamp(float(height) / 720.0f, 0.75f, 3.0f);
    if (std::fabs(scale - g_fontScale) > 0.05f)
    {
        WaitGpuIdle();
        BuildFonts(scale);
    }
    // Only interactive overlays take input; the HUD and the pop-up leave the pointer and the pad alone.
    ImGuiIO& io = ImGui::GetIO();
    if (interactive) io.ConfigFlags = (io.ConfigFlags & ~(ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse)) |
                                      ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags = (io.ConfigFlags & ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad)) |
                          ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse;
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    FeedOverlayGamepad(io, interactive);
    ImGui::NewFrame();
    BuildOverlayFrame(width, height, hud);
    ImGui::Render();
    D3D12_CPU_DESCRIPTOR_HANDLE h{ SIZE_T(rtv) };
    list->OMSetRenderTargets(1, &h, FALSE, nullptr);
    list->SetDescriptorHeaps(1, &g_srvHeap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list);
}
#else
bool OverlayPrepareVk(unsigned width, unsigned height, const HudInfo& hud)
{
    if (!g_ready) return false;
    bool settings = g_open.load();
    bool achMenu = !settings && g_achOpen.load();
    bool interactive = settings || achMenu;
    bool starting = !interactive && g_starting.load();
    std::string title, detail;
    uint32_t popupId = 0xFFFFFFFF;
    bool popup = CurrentAchievementPopup(title, detail, &popupId);
    if (!popup) popup = CurrentUpdateToast(title, detail, true);
    bool helpBack = !interactive && !starting && MouseHelpBackHovered();
    LobbyRect hover;
    bool lightFill = false;
    bool lobbyHover = !interactive && !starting && MouseLobbyHoverRect(hover, lightFill);
    bool lobbyShowSettings = false, lobbyShowStart = false;
    float lobbyHintAlpha = 0.0f;
    if (!interactive && !starting) MouseLobbyStaticButtons(lobbyShowSettings, lobbyShowStart, lobbyHintAlpha);
    bool areaBar = !interactive && !starting && AreaNavActive();
    if (!interactive && !starting && !hud.fps && !hud.perf && !popup && !helpBack && !lobbyHover && !lobbyShowSettings && !lobbyShowStart && !areaBar) return false;
    int ww = int(width), wh = int(height), dw = int(width), dh = int(height);
    if (g_sdlWin)
    {
        SDL_GetWindowSize(g_sdlWin, &ww, &wh);
        SDL_Vulkan_GetDrawableSize(g_sdlWin, &dw, &dh);
    }
    float scale = std::clamp(float(height) / 720.0f, 0.75f, 3.0f);
    float dpi = (wh > 0 && dh > 0) ? std::clamp(float(dh) / float(wh), 1.0f, 3.0f) : 1.0f;
    if (std::fabs(scale - g_fontScale) > 0.05f || std::fabs(dpi - g_dpiScale) > 0.05f)
    {
        WaitGpuIdle();
        BuildFonts(scale, dpi);
    }
    ImGuiIO& io = ImGui::GetIO();
    if (interactive) io.ConfigFlags = (io.ConfigFlags & ~(ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse)) |
                                      ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    else io.ConfigFlags = (io.ConfigFlags & ~(ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad)) |
                          ImGuiConfigFlags_NoMouseCursorChange | ImGuiConfigFlags_NoMouse;
    if (!g_vkFontTex.ds) RebuildVkFontTexture();
    // Skip the backend's independent first-device poll.
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplSDL2_NewFrame();
    if (interactive) io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    FeedOverlayGamepad(io, interactive);
    ImGui::NewFrame();
    BuildOverlayFrame(width, height, hud);
    ImGui::Render();
    return true;
}

void OverlayUploadVk(VkCommandBuffer_T* cmd, uint32_t frameSlot)
{
    if (!g_ready) return;
    VkOverlayFrameBuf& fb = g_vkFrameBufs[frameSlot % kVkOverlayFrames];
    fb.hasDraw = false;
    fb.cmds.clear();

    ImDrawData* dd = ImGui::GetDrawData();
    if (!dd || dd->TotalVtxCount <= 0 || dd->TotalIdxCount <= 0) return;
    int fbW = int(dd->DisplaySize.x * dd->FramebufferScale.x);
    int fbH = int(dd->DisplaySize.y * dd->FramebufferScale.y);
    if (fbW <= 0 || fbH <= 0) return;

    VkDeviceSize vtxBytes = VkDeviceSize(dd->TotalVtxCount) * sizeof(VkOverlayVert);
    VkDeviceSize idxOff = (vtxBytes + 255ull) & ~255ull;
    VkDeviceSize maxIdxBytes = VkDeviceSize(dd->TotalIdxCount) * sizeof(uint32_t);
    VkDeviceSize totalBytes = (idxOff + maxIdxBytes + 255ull) & ~255ull;
    if (!EnsureVkFrameBuf(fb, totalBytes)) return;

    // Pack 32-byte aligned vertices into persistently mapped coherent staging buffer.
    VkOverlayVert* vDst = reinterpret_cast<VkOverlayVert*>(fb.stageMapped);
    for (int n = 0; n < dd->CmdListsCount; ++n)
    {
        const ImDrawList* dl = dd->CmdLists[n];
        const ImDrawVert* vSrc = dl->VtxBuffer.Data;
        for (int i = 0; i < dl->VtxBuffer.Size; ++i)
        {
            vDst->x = vSrc[i].pos.x;
            vDst->y = vSrc[i].pos.y;
            vDst->u = vSrc[i].uv.x;
            vDst->v = vSrc[i].uv.y;
            vDst->col = vSrc[i].col;
            vDst->pad[0] = vDst->pad[1] = vDst->pad[2] = 0;
            ++vDst;
        }
    }

    // Pack 32-bit indices with global + per-command vertex offsets pre-applied (vertexOffset = 0).
    uint32_t* iDst = reinterpret_cast<uint32_t*>(fb.stageMapped + idxOff);
    uint32_t writtenIdx = 0;
    uint32_t globalVtxOff = 0;
    ImVec2 clipOff = dd->DisplayPos;
    ImVec2 clipScale = dd->FramebufferScale;
    for (int n = 0; n < dd->CmdListsCount; ++n)
    {
        const ImDrawList* dl = dd->CmdLists[n];
        for (int ci = 0; ci < dl->CmdBuffer.Size; ++ci)
        {
            const ImDrawCmd& c = dl->CmdBuffer[ci];
            if (c.UserCallback != nullptr || c.ElemCount == 0) continue;
            float x0 = std::max(0.0f, (c.ClipRect.x - clipOff.x) * clipScale.x);
            float y0 = std::max(0.0f, (c.ClipRect.y - clipOff.y) * clipScale.y);
            float x1 = std::min(float(fbW), (c.ClipRect.z - clipOff.x) * clipScale.x);
            float y1 = std::min(float(fbH), (c.ClipRect.w - clipOff.y) * clipScale.y);
            if (x1 <= x0 || y1 <= y0) continue;
            VkDescriptorSet ds = reinterpret_cast<VkDescriptorSet>(c.GetTexID());
            if (!ds) ds = g_vkFontTex.ds;
            if (!ds) continue;
            const uint32_t baseVtx = globalVtxOff + c.VtxOffset;
            const ImDrawIdx* iSrc = dl->IdxBuffer.Data + c.IdxOffset;
            for (uint32_t k = 0; k < c.ElemCount; ++k)
                iDst[writtenIdx + k] = uint32_t(iSrc[k]) + baseVtx;
            VkOverlayDrawCmd out{};
            out.scissor.offset = { int32_t(x0), int32_t(y0) };
            out.scissor.extent = { uint32_t(x1 - x0), uint32_t(y1 - y0) };
            out.ds = ds;
            out.firstIndex = writtenIdx;
            out.elemCount = c.ElemCount;
            fb.cmds.push_back(out);
            writtenIdx += c.ElemCount;
        }
        globalVtxOff += uint32_t(dl->VtxBuffer.Size);
    }
    if (fb.cmds.empty() || writtenIdx == 0) return;

    VkDeviceSize copySize = (idxOff + VkDeviceSize(writtenIdx) * sizeof(uint32_t) + 255ull) & ~255ull;
    if (copySize > fb.capacity) copySize = fb.capacity;
    VkBufferMemoryBarrier pre{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    pre.srcAccessMask = 0;
    pre.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.buffer = fb.gpuBuf;
    pre.offset = 0;
    pre.size = copySize;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &pre, 0, nullptr);

    VkBufferCopy copy{};
    copy.srcOffset = 0;
    copy.dstOffset = 0;
    copy.size = copySize;
    vkCmdCopyBuffer(cmd, fb.stageBuf, fb.gpuBuf, 1, &copy);

    VkBufferMemoryBarrier b{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = fb.gpuBuf;
    b.offset = 0;
    b.size = copySize;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                         0, 0, nullptr, 1, &b, 0, nullptr);

    fb.idxOffset = idxOff;
    fb.fbW = fbW;
    fb.fbH = fbH;
    fb.scale[0] = 2.0f / dd->DisplaySize.x;
    fb.scale[1] = 2.0f / dd->DisplaySize.y;
    fb.translate[0] = -1.0f - dd->DisplayPos.x * fb.scale[0];
    fb.translate[1] = -1.0f - dd->DisplayPos.y * fb.scale[1];
    fb.hasDraw = true;
}

void OverlayRecordVk(VkCommandBuffer_T* cmd, uint32_t frameSlot)
{
    if (!g_ready || g_vkPipe == VK_NULL_HANDLE) return;
    const VkOverlayFrameBuf& fb = g_vkFrameBufs[frameSlot % kVkOverlayFrames];
    if (!fb.hasDraw || fb.cmds.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vkPipe);
    VkBuffer vb = fb.gpuBuf;
    VkDeviceSize voff = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &voff);
    vkCmdBindIndexBuffer(cmd, fb.gpuBuf, fb.idxOffset, VK_INDEX_TYPE_UINT32);

    VkViewport vp{ 0.0f, 0.0f, float(fb.fbW), float(fb.fbH), 0.0f, 1.0f };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    float pc[4] = { fb.scale[0], fb.scale[1], fb.translate[0], fb.translate[1] };
    vkCmdPushConstants(cmd, g_vkPipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), pc);

    VkDescriptorSet boundDs = VK_NULL_HANDLE;
    for (const auto& c : fb.cmds)
    {
        vkCmdSetScissor(cmd, 0, 1, &c.scissor);
        if (c.ds != boundDs)
        {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_vkPipeLayout, 0, 1, &c.ds, 0, nullptr);
            boundDs = c.ds;
        }
        vkCmdDrawIndexed(cmd, c.elemCount, 1, c.firstIndex, 0, 0);
    }
    VkRect2D fullScissor{ { 0, 0 }, { uint32_t(fb.fbW), uint32_t(fb.fbH) } };
    vkCmdSetScissor(cmd, 0, 1, &fullScissor);
}
#endif
