# Button prompts and Local Duel handoff

Start with [Button prompts](BUTTON_PROMPTS.md) for controls, icon filenames and setup.

## Post-v0.5.5 audit follow-up

Windows now uses the same SDL2 controller backend as Linux and macOS. Earlier Raw Input notes below describe the previous implementation. The first Windows configure fetches SDL2 unless a local source directory is provided. See [Development](DEVELOPMENT.md) for build and test commands.

The muted Windows startup check detected a DualSense and loaded Magical Masters. The Linux runtime build used guest stubs. The standalone tests use virtual controllers and synthetic lobby rows. They cover different input types for the two players, disconnects, overlay navigation input, unbound prompts, incomplete placement, level fallback and DLC image names. The R1 fit check covered widths of 1280, 1558 and 1920 pixels.

Older DLC installs remain playable. Choose **Reinstall DLC only...** on the start screen with the original PS4 package to restore missing board art. The development v3 archive contains all 28 referenced board identifiers. The converter now rejects an unresolved board image.

Still verify native macOS, physical controller switching and rumble, a full match after leaving a locked level, tutorial progression and moon collisions in the final build. The Windows heap corruption report remains open.

## Keyboard diagnosis

Player 1 could navigate menus with Z and X but could not aim because only Key 2 was assigned. The default aim keys are in Key 1. Enabling both columns restored aiming while keeping Z and X. This was a local settings change. Existing installations keep their player assignments so a second player's keys cannot be taken over by an update.

Under F1 > Controls > Keyboard, check the column owners and the warning for missing aim or fire bindings. If both players use the keyboard, give each a separate column and bind AimLeft and AimRight for both.

## Implementation map

- `runtime/button_prompts.cpp` classifies sprites and fits replacements in the original drawing transforms. The game keeps the Xbox images by default. Keyboard, PlayStation, Switch and PNG overrides use guest DeviceImages. The embedded dark keys are in `runtime/prompt_keys_xelu.inc`.
- `runtime/input.cpp` and `runtime/mouse_aim.cpp` report activity. Windows, Linux and macOS use SDL2 GameController. The window thread owns handles, hotplug, rumble and controller events. Both the overlay and guest read samples from the same slot. Auto chooses Xbox, PlayStation or Switch from the active slot. The style setting is stored in `controls.button_prompts`.
- `runtime/area_nav.cpp` shows active shoulder bindings or available Page Up and Page Down shortcuts. The overlay handles prompt selection, keyboard ownership, PNG decoding and achievement shortcuts.
- The How to Play draw hook at `0x821E7B30` updates the Controls and Peg Party labels. The StringManager lookup at `0x8229ED20` edits caller-owned text for selected tutorials, multiplayer instructions and replay prompts, and `GameAnim::DrawTextLabel` (`0x8218DF10`) + `TextEntry::RebuildWrappedText` (`0x8218DA98`) keep all six tutorial labels synced live when switching between mouse, keyboard and controller mid-tutorial. Keep these changes out of the shared translation table.
- All six controller tutorials in `backgrounds.pam` (`aim`, `fire`, `nudge`, `slow_aim`, `pause`, `speed_up`) are distinguished by the root PopAnim timeline frame (`GameAnim +152 -> PopAnim +216 -> PASpriteInst +28`), leaving the four HUD arrow lessons (`323..820`) intact. Recheck sprite names, frame ranges and struct offsets if the game data or generated guest code changes.

## Windows verification

Tests ran against isolated saves with automated window input and in-game screenshots. No game data, player saves, local settings or screenshots are included in this commit.

| Check | Observed result |
| --- | --- |
| Fresh profile | A and D appeared in the first lesson. D moved the cannon and Space fired a ball. |
| Keyboard-only Adventure | Selected a level and master, aimed, fired repeatedly, paused and resumed. The longer run reached 54,300 points. |
| Remapped keyboard | H and K aimed, F replaced Space in the menu and fired in play. |
| Local Duel | Shared mouse and split keyboard joins worked in the stock lobby. E opened settings, Esc returned, and Enter started the countdown after both players readied up. |
| Prompt styles | Checked forced PlayStation and Switch icons and English help. Verified an Xbox remap and a custom PNG for the remapped button. |

## Remaining checks

1. Run gameplay on Linux and macOS (SDL2 controller type detection, Vulkan rendering, and prompts). The GitHub runtime check uses guest stubs and cannot verify the actual game hooks.
2. Physically test 2-controller hot-plugging (plug/unplug a second controller live in Local Duel) on Windows once a second physical controller is handy.
3. Restore the user's backed-up runtime save from `build/save-backups/before-fresh-tutorial-20261225-1428` once tutorial testing is finished, and commit/push the working tree changes.

## Expanded DLC lobby

The follow-up commit adds runtime hooks in `runtime/dlc/peggle2_dlc_lobby.cpp` for extra master buttons and layout placeholders. The eight-card branch in `runtime/mouse_aim.cpp` uses individual rectangles for the curved row. The stock six-card branch remains available.

The Windows build included these hooks. The playtests above used the stock six-card layout. With both DLC masters installed and enabled, verify all eight slots, especially Windy, Jimmy and Random. Check hover, click, controller focus, both players locking in, and returning to the lobby. Repeat with DLC disabled to confirm the stock layout. If guest code is regenerated, verify the caller addresses and register assumptions in the hooks for `0x82203FD8` and `0x82209548`.

## Windows follow-up with DLC builder v3

Tested in an isolated 800x450 build with a copied save, shared mouse and split keyboard.

- Hallelujah Hollow 8 (Shoot the Chutes) displayed both moving Super Balls on opposite sides of the two lanes. Both stayed visible during and after a shot scoring 8,260. Direct collision alignment was not measured.
- Local Duel showed eight cards. Mouse clicks selected Bjorn, Jeffrey, Windy, Jimmy and Random. Berg, Gnorman and Luna each showed the corresponding unlock dialog. P2 joined with Z. P1 locked Windy and P2 locked Jimmy. Enter started the countdown and both masters played turns.
- Follow up on the duel pause menu. Clicking Quit or pressing confirm with Quit highlighted returned to gameplay and fired a shot during this test. Check input routing and timing with shared mouse and split keyboard. Return to lobby and physical controllers remain unverified.

## Local Duel mouse alignment

The original 800x450 test showed the white rim below and to the right of the portraits. Rechecked with a muted Windows build at 960x540. Windy and Jimmy locked in with aligned rims. With DLC disabled, checked Bjorn and the different Settings position. The partial seven-card row was checked with a geometry test only.

Both carousel arrows and all four sliders responded to clicks. Sliders use native feedback without a hover box.

## Local Duel settings Back fix and mouse prompts

- Routed Local Duel settings Back (`sub_8227BCD0`) through the native validated apply path (`+104`) for both mouse clicks and Escape/B, retaining edits by selecting an available level if the requested level is locked. Native cancel remains the fallback if no playable level exists. Refreshed the lobby summary panel (`sub_82208648`) when leaving Duel Settings in Local Duel (`sub_8227CCF8`) since there is no online host packet echo (`40`).
- Verified in a muted Windows playtest across two consecutive edits (mouse Back, then Escape): both kept the selected level and all four sliders and updated the lobby summary immediately.
- Added native slider row hover focus in Duel Settings (`sub_8227CCF8`) so hovering any of the four sliders highlights its knob without an overlay box, and moving back to the level carousel restores carousel focus and scroll arrows (verified live).
- Added left-click and right-click mouse button icons (`LMB`/`RMB`) in Auto prompt mode for dialogue speech bubbles and gameplay prompts (switching back to keycaps on keyboard input), and updated How to Play and `TutorialSpeedUp` to read "Hold C or right-click to speed up..." (verified on the Controls page).

## Later tutorials, DualSense HID and hover polish (Windows verified)

- **All 6 control tutorials & live switching** (`runtime/button_prompts.cpp`, `runtime/mouse_aim.cpp`):
  - Replaced all 6 controller tutorials (Aim, Fire, Step Aim/Nudge, Slow Aim, Pause/Objectives, Speed Up) using root `PASpriteInst::mFrameNum`, hid leftover Xbox overlays (`712x421`, `270x85`, `305x180*`, `388x234`), classified `backgrounds_204x199*` (Start) and `backgrounds_204x198_3`/`_4` (X), and guarded HUD arrow lessons (`323..820`).
  - Added mouse-wheel completion to `NudgeInputListener` (`sub_8229C468`), a `MWHEEL` mouse icon, and mouse-wheel wording in `TutorialAimingStepText`.
  - Fixed speech-bubble detection in `sub_8218EF20` (tracking `speechbubble/bubble` per `GameAnim`) so mid-level speech bubbles show `LMB` from frame 1 while clickable UI buttons (`NEXT`/`CONTINUE`) always show `Space`.
  - Added 2.4× high-res SDF tutorial keycaps, 2× PlayStation/Switch badges, PS4/PS5 vertical pill Options/Share icons, contoured L1/R1 (L/R) bumpers, curved L2/R2 (ZL/ZR) triggers (both shown on Slow Aim), and dead-center Nudge `OK` alignment (`0.65f`).
  - Hooked `GameAnim::DrawTextLabel` (`sub_8218DF10`) + `TextEntry::RebuildWrappedText` (`sub_8218DA98`) so all 6 tutorial text labels update live when switching devices mid-tutorial.
- **Native Windows DualSense & HID support** (`runtime/input.cpp`, `runtime/render.cpp`, `runtime/CMakeLists.txt`):
  - Added Raw Input HID controller backend supporting DualSense / DualSense Edge (USB & BT), DualShock 4 (USB & BT), Switch Pro, and generic HID gamepads with live hotplug and automatic PlayStation/Switch/Xbox prompt switching in Auto mode. Verified live with a physical PS5 DualSense controller on Windows.
- **Mouse / controller focus & hover fixes** (`runtime/render.cpp`, `runtime/mouse_aim.cpp`, `runtime/input.cpp`):
  - Ignored zero-motion synthetic `WM_MOUSEMOVE` events (e.g., on fullscreen/windowed toggle) so controller prompts don't flip back to mouse.
  - Parked the spatial hover probe off-screen (`-100, -100`) on all menus whenever controller/keyboard owns input (`!MouseAimOwnsAim()`), and triggered `MouseAimPadUsed()` on any physical controller activity so an invisible cursor never leaves a second button highlighted (verified live on Pause menu).

## Local Duel Pause Menu Quit fix & prompt / hotplug polish (Windows verified)

- **Local Duel Pause Menu Quit bug fixed** (`runtime/mouse_aim.cpp`):
  - Root cause: Local Duel's Pause Menu is a non-pausing overlay (cannon and shot clock keep ticking behind it), so `sub_823C2A78` kept `Aiming() == true`. That suppressed menu spatial probing and routed clicks on the Pause Menu as generic `A` presses (activating Resume and firing a ball).
  - Fix: Added `duelLiveProbe` in `MouseMenuUpdate` so Local Duel continues probing spatial menu targets while live, sets `aiming = false` whenever menu targets are present (`g_menuTargets`), and gates `sub_823C2A78` on `!menuUp`.
  - Verified live in a hidden, muted isolated Windows run: clicking empty space on the Local Duel Pause Menu is ignored without firing a ball (`BALLJECTOR: 10`), clicking `Quit` opens the `"ARE YOU SURE YOU WANT TO QUIT..."` dialog (`OK [Space]` / `CANCEL [Esc]`), and both `Space` confirm and mouse-only clicking `OK` exit Local Duel cleanly back to the Multiplayer menu.
- **Multiplayer / replay prompt & 2-controller hotplug polish** (`runtime/button_prompts.cpp`, `runtime/input.cpp`):
  - Verified `MPLobby_InviteB` live (`"PRESS Z TO JOIN"` in Local Duel) and fixed the keyboard-P1 / controller-P2 case so it shows `"Press <A/Cross/B> on another controller"` (falling back to Xbox `A` if Controller 2 is not connected yet) instead of `"Assign Player 2 in Controls"`.
  - Confirmed `Hud_ReplayEnd` is a leftover engine string alongside `Kinect_Shoot1`/`Kinect_Shoot2` (Peggle 2 Xbox 360 has no manual Instant Replay trigger), and `MPLobby_InviteA` / `MPInGame_PressToView` are Xbox Live online-only strings; all three remain wired in `sub_8229ED20`.
  - Migrated Windows controller handling to static SDL2 (`runtime/input.cpp`, `runtime/CMakeLists.txt`), published thread-safe `GetInputSettings()` snapshots (`runtime/settings.cpp`), and hardened `NativePromptRefs` / sprite metadata caching (`runtime/button_prompts.cpp`).
  - Added optional `-DPEGGLE2_ASAN=ON` diagnostic build support (`runtime/CMakeLists.txt`, `runtime/main.cpp`) and verified the 8-card DLC Local Duel lobby live under Windows AddressSanitizer across 11 consecutive DualSense ↔ Xbox One hotplug swaps, lobby clicks, and 6,000+ frames with 0 ASan errors and 0 crashes.
