// Device selection and labels shared by the native game and the port overlays.
#pragma once

#include <cstdint>
#include <string>

enum class PromptDevice : uint8_t
{
    Xbox = 0,
    Keyboard = 1,
    PlayStation = 2,
    Switch = 3,
};

// Called from input.cpp / mouse_aim.cpp on real user input to drive "auto" prompt switching.
void PromptNotifyKeyboardInput(int vk);
void PromptNotifyMouseInput();
void PromptNotifyControllerInput(int player, int host);
void PromptControllerChanged(int host);
void PromptNotifyNavigationKey();

// Effective prompt device for a player (0 = P1, 1 = P2), honoring Settings::buttonPrompts.
PromptDevice PromptActiveDevice(int player = 0);

// Compact keycap label for a Windows/platform virtual-key code (e.g. "SPACE", "ESC", "Z", "SHIFT").
std::string PromptKeyCapLabel(int vk);

// Empty if the active keyboard has no binding for this direction.
std::string PromptWorldLabel(bool next);
