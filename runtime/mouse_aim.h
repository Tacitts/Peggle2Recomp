// Native mouse aiming (mouse_aim.cpp). render.cpp feeds the pointer and the left button,
// input.cpp reports stick/D-pad aiming and asks whether the left button fires.
#pragma once
#include <cstdint>

void MouseAimPointer(float gameX, float gameY);   // pointer moved, in the game's 1280x720 frame
void MouseAimButton(int button, bool down);       // 0 = left (fire / click menus), 1 = right (B)
void MouseAimWheel(int delta);                    // scroll wheel delta (120 per notch)
int MouseMenuDirection();                         // Adventure navigation: -1 left, +1 right
void MouseAimPadUsed();                           // the controller/keyboard aimed: it takes over
bool MouseAimOwnsAim();                           // the pointer drives the aim right now
bool MouseAimFireDown();                          // left button held (or tapped) while aiming: A
bool MouseAimSpeedUpDown();                       // right button held during gameplay: X (speed up pegs/bucket)
bool MouseHelpBackHovered();
bool MouseAimBackDown();                          // right button held (or tapped) in menus: B
bool MouseCursorHiddenForGameplay();              // hide_cursor_in_gameplay and a level is being played
bool MouseGameplayActive();                       // a level is being played (not paused)

struct PPCContext;
void MouseMenuUpdate(PPCContext& ctx, uint8_t* base);   // game thread, once per update (hooks.cpp)
