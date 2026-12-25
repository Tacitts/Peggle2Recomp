# Button prompts and Local Duel handoff

Start with [Button prompts](BUTTON_PROMPTS.md) for controls, icon filenames and setup.

## Keyboard diagnosis

Player 1 could navigate menus with Z and X but could not aim because only Key 2 was assigned. The default aim keys are in Key 1. Enabling both columns restored aiming while keeping Z and X. This was a local settings change. Existing installations keep their player assignments so a second player's keys cannot be taken over by an update.

Under F1 > Controls > Keyboard, check the column owners and the warning for missing aim or fire bindings. If both players use the keyboard, give each a separate column and bind AimLeft and AimRight for both.

## Implementation map

- `runtime/button_prompts.cpp` classifies sprites and fits replacements in the original drawing transforms. The game keeps the Xbox images by default. Keyboard, PlayStation, Switch and PNG overrides use guest DeviceImages. The embedded dark keys are in `runtime/prompt_keys_xelu.inc`.
- `runtime/input.cpp` and `runtime/mouse_aim.cpp` report activity. Auto uses Xbox for controller activity. Select PlayStation or Switch explicitly. Settings persist in `controls.button_prompts`.
- `runtime/area_nav.cpp` shows active shoulder bindings or available Page Up and Page Down shortcuts. The overlay handles prompt selection, keyboard ownership, PNG decoding and achievement shortcuts.
- The How to Play draw hook at `0x821E7B30` updates the Controls and Peg Party labels. The StringManager lookup at `0x8229ED20` edits caller-owned text for selected tutorials, multiplayer instructions and replay prompts. Keep these changes out of the shared translation table.
- The opening lessons use separate controller, stick and highlight layers. Recheck sprite names, dimensions and widget offsets if the game data or generated guest code changes.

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

1. Exercise physical controllers, including hot-plug and Auto transitions. Forced glyph previews only verified rendering.
2. Run gameplay on Linux and macOS. The GitHub runtime check uses guest stubs and cannot verify the actual game hooks.
3. Verify later tutorial sequences, replay completion, and multiplayer text in live sessions. Re-enter a screen if it cached text before a device change. English substitutions leave other translations intact.

## Expanded DLC lobby

The follow-up commit adds runtime hooks in `runtime/dlc/peggle2_dlc_lobby.cpp` for extra master buttons and layout placeholders. The eight-card branch in `runtime/mouse_aim.cpp` uses individual rectangles for the curved row. The stock six-card branch remains available.

The Windows build included these hooks. The playtests above used the stock six-card layout. With both DLC masters installed and enabled, verify all eight slots, especially Windy, Jimmy and Random. Check hover, click, controller focus, both players locking in, and returning to the lobby. Repeat with DLC disabled to confirm the stock layout. If guest code is regenerated, verify the caller addresses and register assumptions in the hooks for `0x82203FD8` and `0x82209548`.
