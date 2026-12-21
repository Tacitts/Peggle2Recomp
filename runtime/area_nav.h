// Quick navigation for the Adventure / Area Select screen (area_nav.cpp).
//
// Hooks AreaSelectState lifecycle and update so players can jump directly between worlds
// (all 6 vanilla worlds or all 8 Magical Masters DLC worlds) with:
//   - Controller LB / RB (and keyboard Q / E, or whatever LB/RB is mapped to)
//   - Keyboard 1-8, Home / End, PageUp / PageDown
//   - Mouse scroll wheel (1 notch = 1 full world, multi-notch flicks jump straight across)
//   - A compact bottom-center World Quick-Jump Bar drawn on the ImGui foreground layer
#pragma once

#include <cstdint>

// True while Area Select is on-screen, interactive, and unobstructed by modal dialogs.
bool AreaNavActive();

// Mouse integration (called from mouse_aim.cpp on the game thread).
void AreaNavUpdateHover(float gx, float gy, bool mouseOwns);
bool AreaNavPointerOverUi(float gx, float gy);
bool AreaNavTryClick(float gx, float gy);
bool AreaNavConsumeWheel(int delta);
bool AreaNavSuppressHover(uint64_t mouseMoves);

// Controller / mapped keyboard integration (called from input.cpp):
//   - LB / RB (and Q / E): immediate whole-world step + hold auto-repeat (returns true so LB/RB is consumed).
//   - Held D-pad Left/Right or Left Stick Left/Right (and Arrow keys / A / D): preserves native initial tap
//     and smoothly repeats world-by-world while held.
bool AreaNavFeedPad(uint16_t buttons, int16_t thumbLX, int16_t thumbLY);

// Direct keyboard shortcuts on Area Select (called from render.cpp WM_KEYDOWN).
// Returns true if the key was consumed (1-8, Numpad 1-8, Home, End, PageUp, PageDown).
bool AreaNavHandleKeyDown(int vk, bool repeat);

// ImGui foreground overlay draw (called from settings_overlay.cpp on the render thread).
void AreaNavDrawOverlay(unsigned width, unsigned height);
