// F1 settings overlay (settings_overlay.cpp): Dear ImGui drawn into the game's frame by the
// renderer (render.cpp), on the render thread, which also pumps the game window's messages.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct HWND__;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct _XINPUT_GAMEPAD;
struct ID3D12CommandQueue;

#ifdef _WIN32
bool OverlayInit(HWND__* hwnd, ID3D12Device* device, ID3D12CommandQueue* queue, int framesInFlight);   // render thread
#else
struct SDL_Window;
union SDL_Event;
struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;
struct VkRenderPass_T;
struct VkCommandBuffer_T;
bool OverlayInitVk(SDL_Window* window, VkInstance_T* instance, VkPhysicalDevice_T* physDevice,
                   VkDevice_T* device, uint32_t queueFamily, VkQueue_T* queue,
                   VkRenderPass_T* renderPass, uint32_t minImageCount, uint32_t imageCount);
void OverlaySetSwapchainImageCountVk(uint32_t minImageCount);
void OverlayShutdownVk();
bool OverlaySdlEvent(const SDL_Event* ev, int vkKey);
bool DecodePngFile(const std::filesystem::path& path, std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h);
void ApplyHostWindowIcon();
#endif
// Before the game starts (main.cpp): the settings as the start screen; true = Play, false = Quit.
bool RunBootSettings(const std::filesystem::path& gameDir);   // gameDir empty: offers to install
bool OverlayBootMenu();   // the start screen is up (render.cpp presents on its own then)
bool OverlayStartingGame();          // between Play on the start screen and the first visible game frame
void OverlaySetStartingGame();       // show title art + "Loading..." immediately (when skipping start screen)
void OverlayClearStartingGame();     // first visible game frame is ready (render.cpp)
// Messages and questions in the overlay (install, updates), from worker threads only: they wait
// until the player answers. A question returns true for Yes; when the overlay isn't open the
// message is only logged and a question answers No.
void OverlayMessage(const std::string& title, const std::string& text);
bool OverlayAsk(const std::string& title, const std::string& text);
void OverlayNotifyUpdate(const std::string& tag);   // background check found a newer release
void StartBackgroundUpdateCheck();                  // when the start screen is skipped (main.cpp)
void OverlayToggle();                                                        // F1
void OverlayOpenAchievements();                                              // XamShowAchievementsUI (in-game button)
bool OverlayOpen();
// Window messages while the overlay is open: true = handled (not for the game); result in *out.
bool OverlayWndProc(HWND__* hwnd, unsigned msg, uintptr_t wp, intptr_t lp, intptr_t* out);
// F2 frame counter / F3 performance overlay (measured by render.cpp, drawn here).
struct HudInfo
{
    bool fps = false, perf = false;
    float fpsValue = 0, worstMs = 0, renderMs = 0;   // last second
    unsigned lateSec = 0, late10 = 0;                // frames shown late: last second, last 10 s
    const float* times = nullptr;                    // time between shown frames (ms), a ring
    int count = 0, offset = 0;                       // ring size, oldest entry
};
// Anything to draw this frame (settings, F2/F3, an achievement pop-up)?
bool OverlayWantsFrame(const HudInfo& hud);
// Draw into the back buffer (in RENDER_TARGET state; rtv = its descriptor handle), last in the frame.
#ifdef _WIN32
void OverlayRender(ID3D12GraphicsCommandList* list, uint64_t rtv, unsigned width, unsigned height, const HudInfo& hud);
#else
bool OverlayPrepareVk(unsigned width, unsigned height, const HudInfo& hud);
void OverlayUploadVk(VkCommandBuffer_T* cmd, uint32_t frameSlot);
void OverlayRecordVk(VkCommandBuffer_T* cmd, uint32_t frameSlot);
#endif
// The overlay was just closed: settings that apply live should be re-read (render.cpp).
bool OverlayTakeClosed();
// Input to the game while the overlay is open (input.cpp): nothing, except one Start press to
// pause a level that was being played when the overlay opened.
bool ReadOverlayController(_XINPUT_GAMEPAD& pad, int& family);
void OverlayFilterPad(_XINPUT_GAMEPAD& pad);
