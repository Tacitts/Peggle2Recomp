<p align="center"><img src="docs/images/logo.png" width="180" alt="Peggle 2 Recompiled logo"></p>

<h1 align="center">Peggle 2 Recompiled</h1>

<p align="center">
  <b>Peggle 2 (Xbox 360 XBLA) recompiled to run natively on Windows.</b>
</p>

<p align="center">
  <a href="https://github.com/Tacitts/Peggle2Recomp/releases/latest"><img src="https://img.shields.io/badge/%E2%AC%87_Download-latest_for_Windows-0078d6?style=for-the-badge&labelColor=1b2740" alt="Download the latest release for Windows"></a>
</p>

<p align="center">
  <b><a href="https://github.com/Tacitts/Peggle2Recomp/releases">Releases</a></b> ·
  <a href="docs/DEVELOPMENT.md">Development</a> ·
  <a href="https://github.com/Tacitts/Peggle2Recomp/issues">Issues</a> ·
  <a href="LICENSE">License</a>
</p>

A lightweight native Windows port of the Xbox 360 (XBLA) version of Peggle 2. The game's
code was statically recompiled to run as a native Windows program, with no emulator.

**You need your own copy of the game.** No game files are included.

## Features

- The full game: intro, menus, levels, saves, profile and achievements
- Lightweight and self-contained: ~24 MB download, low CPU and VRAM usage (~150–200 MB VRAM), and no external runtimes or background services
- Mouse aiming and menu navigation. In Adventure, scroll up to move left or down to move right.
- Runs at 60 fps at normal game speed by default (with an optional 30 fps console mode)
- Any resolution, up to 4x supersampling, FXAA and anisotropic filtering
- Windowed, borderless fullscreen, 16:9 with bars or stretched
- Xbox controller (remappable) and keyboard (rebindable)
- All six of the game's languages
- Settings in the game window: a start screen (or F1 while playing) for options, installing the game, achievements and updates
- Custom in-game Achievements menu (from the main menu's Achievements button) and achievement pop-ups with an optional custom sound
- Updates from the start screen, which keep your saves and settings

## Getting started

1. Download the zip from [Releases](https://github.com/Tacitts/Peggle2Recomp/releases/latest)
   and extract it anywhere you can write to (not Program Files).
2. Run `Peggle2.exe`: it opens on its start screen.
3. Install the game from your own Peggle 2 XBLA package (full game or trial): use the button,
   or drag the package onto the window.
4. Press Play.

**Requirements:** Windows 10 or 11 (64-bit) and a DirectX 12 graphics card.

**While playing:** F1 opens settings, F11 or Alt+Enter toggles fullscreen, F2 shows the frame counter, F3 shows the performance overlay, and F12 takes a screenshot (all F-key shortcuts can be rebound or disabled under **Controls > Shortcuts**).

## Reporting problems

[Open an issue](https://github.com/Tacitts/Peggle2Recomp/issues/new/choose) and attach:

- `peggle2_runtime.log` from next to `Peggle2.exe` (older runs are in the `logs` folder)
- For a crash, also the files from the `crashes` folder, zipped

## Building from source

See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for build steps, how the port works and debugging
tools.

## Credits

- **[Tacitts](https://github.com/Tacitts):** project lead, testing and releases
- **[qurao](https://github.com/qurao):** native mouse support, skip-intro, and Dear ImGui in-game settings overlay
- **Claude (Anthropic):** co-developer of the runtime, renderer, audio and launcher
- **PopCap Games:** made Peggle 2

Built on the work of:

- **[XenonRecomp](https://github.com/hedge-dev/XenonRecomp)** and
  **[XenosRecomp](https://github.com/hedge-dev/XenosRecomp)** by hedge-dev: the recompilers
  that turn the game's PowerPC code and shaders into C++ and HLSL
- **[Xenia](https://github.com/xenia-project/xenia)** and
  **[xenia-canary](https://github.com/xenia-canary/xenia-canary)**: the Xbox 360 emulator whose
  research documents the console's kernel, GPU and audio hardware
- **[FFmpeg](https://ffmpeg.org):** decodes the game's XMA music and sound
- **[zlib](https://zlib.net):** faster loading
- **[DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler)** by
  Microsoft: compiles the game's shaders at runtime (included in releases)
- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut (MIT): in-game settings overlay, start screen and HUD
- **[Roboto](https://github.com/googlefonts/roboto-2)** by Google (Apache 2.0): UI font

And everyone who has tested the port and reported issues.

## License

Licensed under the GNU General Public License v3.0 (see [LICENSE](LICENSE)).
Third-party license notices are listed in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

Peggle is a trademark of PopCap Games / Electronic Arts. This project isn't affiliated with or
endorsed by them.
