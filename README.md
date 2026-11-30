# Peggle 2 Recompiled

An unofficial native Windows port of the Xbox 360 (XBLA) version of Peggle 2. The game's
code was statically recompiled to run as a native Windows program, with no emulator.

**You need your own copy of the game.** No game files are included.

**[Download the latest release](https://github.com/Tacitts/Peggle2Recomp/releases/latest)**

## Features

- The full game: intro, menus, levels, saves, profile and achievements
- Runs at a steady 30 fps like the console, or an optional 60 fps at normal game speed
- Any resolution, up to 4x supersampling, FXAA and anisotropic filtering
- Windowed, borderless fullscreen, 16:9 with bars or stretched
- Music and sound effects
- Xbox controller (remappable, with vibration) and keyboard (rebindable)
- All six of the game's languages
- A launcher for settings, installing the game, achievements and updates
- Achievement pop-ups, with an optional custom sound
- Updates through the launcher, which keep your saves and settings

## Getting started

1. Download the zip from [Releases](https://github.com/Tacitts/Peggle2Recomp/releases/latest)
   and extract it anywhere you can write to (not Program Files).
2. Run `Peggle2.exe` to open the launcher.
3. Install the game from your own Peggle 2 XBLA package (full game or trial): use the button,
   or drag the package onto the window.
4. Press Play.

**Requirements:** Windows 10 or 11 (64-bit) and a DirectX 12 graphics card.

**While playing:** F11 or Alt+Enter toggles fullscreen, F2 shows the frame counter and F3 shows
the performance overlay.

## Known issues

- Short hitches while a level loads
- Some gradient banding above 720p
- Xbox Live features (leaderboards, online play) don't work
- A full playthrough hasn't been confirmed yet, so later levels may have problems

With one orange peg left, the music switches to the game's quiet "tense" mode. That's how the
original game works, not a bug.

## Reporting problems

[Open an issue](https://github.com/Tacitts/Peggle2Recomp/issues/new/choose) and attach:

- `peggle2_runtime.log` from next to `Peggle2.exe` (older runs are in the `logs` folder)
- For a crash, also the files from the `crashes` folder, zipped

## Building from source

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for build steps, how the port works and debugging
tools.

## License and credits

Licensed under the GNU General Public License v3.0 (see [LICENSE](LICENSE)).

Built with [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and
[XenosRecomp](https://github.com/hedge-dev/XenosRecomp). PS4 package reading is based on
[peggle2-nx-installer](https://github.com/ChanseyIsTheBest/peggle2-nx-installer) by
ChanseyIsTheBest (GPL-3.0). Releases include Microsoft's DirectX Shader Compiler.

Peggle is a trademark of PopCap Games / Electronic Arts. This project isn't affiliated with or
endorsed by them.
