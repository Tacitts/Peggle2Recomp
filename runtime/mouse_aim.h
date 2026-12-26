// Native mouse aiming (mouse_aim.cpp). render.cpp feeds the pointer and the left button,
// input.cpp reports stick/D-pad aiming and asks whether the left button fires.
#pragma once
#include <cstdint>

void MouseCancelInput();
void MouseAimPointer(float gameX, float gameY, bool motion = true);   // pointer moved, in the game's 1280x720 frame
void MouseAimButton(int button, bool down);       // 0 = left (fire / click menus), 1 = right (B)
void MouseAimWheel(int delta);                    // scroll wheel delta (120 per notch)
int MouseMenuDirection();                         // Adventure navigation: -1 left, +1 right
void MouseAimPadUsed();                           // the controller/keyboard aimed: it takes over
bool MouseAimOwnsAim();                           // the pointer drives the aim right now
int MouseInputPlayer();                         // P1 in menus, active player during Duel play
bool MouseAimFireDown();                          // left button held (or tapped) while aiming: A
bool MouseAimSpeedUpDown();                       // right button held during gameplay: X (speed up pegs/bucket)
bool MouseHelpBackHovered();
bool MouseAimBackDown();                          // right button held (or tapped) in menus: B
bool MouseCursorHiddenForGameplay();              // hide_cursor_in_gameplay and a level is being played
bool MouseGameplayActive();                       // a level is being played (not paused)
bool MouseMenuTargetsActive();                    // clickable menu/overlay buttons are currently up
bool MouseLobbyLevelFallback();
bool MouseMultiplayerLobbyOpen();                 // Local Duel / Multiplayer lobby is open
bool MouseDuelSessionActive();                    // True from entering Local Duel lobby until returning to Main Menu / Adventure
int MouseLobbySelection(bool& joined);
uint16_t MouseLobbyPulseButtons(int player);                // virtual button pulse for Local Duel lobby clicks
// Lobby geometry uses the same 1280x720 frame for input and overlay drawing.
struct LobbyRect
{
    enum Shape { Box, LeftPanel, RightPanel };
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, radius = 14;
    Shape shape = Box;
    bool contains(float x, float y) const
    {
        if (x < x0 || x > x1 || y < y0 || y > y1) return false;
        if (shape == LeftPanel || shape == RightPanel)
        {
            float t = (y - y0) / (y1 - y0);
            float inset = 30 * (t < 0.5f ? t : 1 - t) * 2;
            return shape == LeftPanel ? x <= x1 - inset : x >= x0 + inset;
        }
        return true;
    }
};
LobbyRect MouseLobbySettingsRect();
inline constexpr LobbyRect kLobbyStart{530, 208, 744, 260, 14};
bool MouseLobbyHoverRect(LobbyRect& rect, bool& lightFill);
// Always-visible subtle clickable outlines on Local Duel lobby (Settings, and Press to Start when ready).
// alpha is 0..1 for smooth fade-in once the lobby panel finishes sliding in.
void MouseLobbyStaticButtons(bool& showSettings, bool& showStart, float& alpha);

struct PPCContext;
void MouseMenuUpdate(PPCContext& ctx, uint8_t* base);   // game thread, once per update (hooks.cpp)
