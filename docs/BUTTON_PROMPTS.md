# Button prompts

Open **F1 > Controls** to change the prompt style. Choosing a style changes the displayed buttons and leaves input assignments alone.

| Style | What appears |
| --- | --- |
| Auto | Mouse icons for supported actions after mouse input, keycaps after keyboard input, and Xbox/PlayStation/Switch glyphs matching the active controller |
| Keyboard keys | Dark keycaps for the assigned keys |
| Xbox controller | Native button images, including remapped buttons |
| PlayStation | Cross at the bottom, Circle at the right, Square at the left and Triangle at the top |
| Nintendo Switch | B at the bottom, A at the right, Y at the left and X at the top |

PlayStation and Switch use the physical positions reported by the controller driver. Choose either style explicitly when a driver presents the controller as an Xbox device. The style selector does not install drivers or change which button confirms a selection.

In Auto, left-click to advance dialogue or fire, scroll the mouse wheel to aim in small steps, and hold right-click during play to speed up the bucket and moving pegs. The highlighted part of the mouse icon shows which input to use.

## If menu keys work but aiming does not

Under **Controls > Players**, enable **Keyboard (Key 1)** for Player 1. The default Key 2 column has alternate menu and action keys but no aiming keys. For single player you can enable both columns. When both are assigned, the first available binding is displayed and both work. In Local Duel, assign separate columns and fill in the second player's missing aim controls under **Controls > Keyboard**.

| Action | Default keys |
| --- | --- |
| Aim | A and D |
| Aim in small steps | Q and E or the left and right arrow keys |
| Slow aim | Hold Shift or Ctrl while aiming |
| Fire or select | Space or Z |
| Back | Esc or X |
| Speed up the bucket and moving pegs | Hold C |
| Pause or start a duel | Enter or P |
| Change costume | V |
| Change worlds | Q and E, or Page Up and Page Down when available |

The English controls page and tutorial banners update live with the active device and bindings. Some lobby instructions are created when the screen opens; reopen the screen after changing modes if its wording has not refreshed. Other languages retain the game's translated instructions.

## Replace individual icons

Create a `prompts` folder next to `peggle2_settings.ini`. Place a transparent PNG in the relevant subfolder, then restart the game. Use an 8-bit, non-interlaced RGBA PNG with a little space around the artwork. The renderer trims transparent edges and preserves the aspect ratio. Missing or unreadable images fall back to the built-in art.

| Subfolder | Example filenames |
| --- | --- |
| `keyboard` | `SPACE.png`, `ESC.png`, `ENTER.png`, `SHIFT.png`, `Z.png`, `LMB.png`, `RMB.png`, `MWHEEL.png`, `LT.png` (left arrow), `RT.png` (right arrow) |
| `xbox` | `A.png`, `B.png`, `X.png`, `Y.png`, `LB.png`, `RB.png`, `START.png`, `BACK.png` |
| `playstation` | `CROSS.png`, `CIRCLE.png`, `SQUARE.png`, `TRIANGLE.png`, `L1.png`, `R1.png`, `OPTIONS.png`, `SHARE.png` |
| `switch` | `B.png`, `A.png`, `Y.png`, `X.png`, `L.png`, `R.png`, `PLUS.png`, `MINUS.png` |

Controller filenames follow the displayed button after remapping. The keyboard pack is embedded in the executable. PlayStation and Switch glyphs are rendered at runtime. No extra downloads are needed.
