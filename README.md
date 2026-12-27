<p align="center"><img src="docs/images/logo.png" width="180" alt="Peggle 2 Recompiled logo"></p>

<h1 align="center">Peggle 2 Recompiled</h1>

<p align="center">
  <b>Peggle 2 (Xbox 360 XBLA) recompiled to run natively on Windows, Linux, and macOS (Experimental).</b>
</p>

<p align="center">
  <a href="https://github.com/Tacitts/Peggle2Recomp/releases/latest"><img src="https://img.shields.io/badge/%E2%AC%87_Download-latest_release-0078d6?style=for-the-badge&labelColor=1b2740" alt="Download the latest release"></a>
</p>

<p align="center">
  <b><a href="https://github.com/Tacitts/Peggle2Recomp/releases">Releases</a></b> ·
  <a href="docs/DEVELOPMENT.md">Development</a> ·
  <a href="https://github.com/Tacitts/Peggle2Recomp/issues">Issues</a> ·
  <a href="LICENSE">License</a>
</p>

A lightweight native port of the Xbox 360 (XBLA) version of Peggle 2 for **Windows** (DirectX 12), **Linux** (Vulkan + SDL2), and **macOS (Experimental)** (Apple Silicon, Vulkan + MoltenVK + SDL2). The game's code was statically recompiled to run natively, with no emulator.

**You need your own copy of the game.** No game files are included.

## Features

- The full game: intro, menus, levels, saves, profile and achievements
- **Optional Magical Masters DLC & 1080p HD texture pack** (built natively in-app from your own PS4 copy — zero external tools or Python):
  - Windy the Fairy & Jimmy Lightning with full powers, overlays, style shots, voices, music, and properly scaled 1080p intro/trial videos
  - Areas 7 & 8 (Hallelujah Hollow & Jimmy's Jammin' Jaunt: 20 levels + 20 trials), Garden & Spooky costumes for all 7 masters, 25 restored PS4 background animations, 5 restored Peg Party levels, and 6 DLC achievements (+450G)
  - 1080p HD texture pack (works with both vanilla and DLC, streamed asynchronously to maintain 60 fps)
  - Both DLC and 1080p HD textures are completely optional and can be toggled in Settings (F1)
- Lightweight and self-contained: ~24 MB download, low CPU and VRAM usage (~150–200 MB VRAM), and no external runtimes or background services
- Mouse aiming and menu navigation, plus an Adventure world quick-jump bar (click a world pill, hold Left/Right, scroll wheel, LB/RB, or press 1–8)
- Runs at 60 fps at normal game speed by default (with an optional 30 fps console mode)
- Any resolution, up to 4x supersampling, FXAA and anisotropic filtering
- Windowed, borderless fullscreen, 16:9 with bars or stretched
- Xbox controller (remappable) and keyboard (rebindable)
- All six of the game's languages
- Settings in the game window: a start screen (or F1 while playing) for options, installing the game, achievements and updates
- Custom in-game Achievements menu (from the main menu's Achievements button) and achievement pop-ups with an optional custom sound
- Updates from the start screen, which keep your saves and settings

## Getting started

1. Download the archive for your platform from [Releases](https://github.com/Tacitts/Peggle2Recomp/releases/latest)
   and extract it anywhere you can write to (on Windows, not Program Files).
2. Run `Peggle2.exe` (Windows), `./Peggle2` (Linux), or `Peggle2.app` (macOS): it opens on its start screen.
3. **Install the base game (required):** install from your own **Peggle 2 (Xbox 360 XBLA)** package
   (`Title ID 58411436`, full game or trial) using the **Install from package...** button, or drag
   the package onto the start screen.
4. **Install Magical Masters DLC & 1080p HD textures (optional):** click **Install PS4 DLC & HD...**
   on the start screen (or drag your PS4 package onto the window) and choose whether to install
   both DLC + 1080p HD, DLC only, or 1080p HD textures only.
   - **Already installed Magical Masters?** If the start screen offers an update, choose **Reinstall DLC + HD...** when HD textures are installed, or **Reinstall DLC only...** otherwise. Select your original PS4 package. Your saves and base game stay intact.
   - If the launcher reports that HD textures no longer match your DLC, choose **Rebuild HD textures...** and select your PS4 package again.
   - **Required PS4 title:** **Peggle 2: Magical Masters Edition** for PlayStation 4 (US **`CUSA00718`**
     or EU **`CUSA00743`**) as a **fake-signed full base fPKG** (`0000...0000` passcode, ~2 GB) or an
     already-extracted PS4 game folder containing `game_data/main.rsb`.
   - Retail-encrypted PSN `.pkg` files, small (<50 MB) DLC entitlement unlock `.pkg` files, and
     delta update/patch `.pkg` files cannot be decrypted or used on their own.
5. Press **Play**.

**Requirements:**
- **Windows:** Windows 10 or 11 (64-bit) and a DirectX 12 graphics card.
- **Linux:** 64-bit x86_64 Linux with a Vulkan 1.1+ GPU driver and SDL2 (`sudo apt install libsdl2-2.0-0 libvulkan1` on Ubuntu/Debian; FFmpeg is statically linked so no system FFmpeg package is required).
- **macOS (Experimental):** Apple Silicon (`arm64`) Mac running macOS 12+ (`Peggle2.app` is self-contained with MoltenVK, SDL2/SDL3, FFmpeg, and DXC bundled — no Homebrew required). Because the app is ad-hoc signed rather than Apple-notarized, run `xattr -cr Peggle2.app` in Terminal on first launch if macOS Gatekeeper warns that it is damaged or from an unidentified developer. The macOS port is **experimental** — please report any macOS-specific issues with your `peggle2_runtime.log`.

**While playing:** F1 (or `Cmd+,` on macOS) opens settings, F11 / Alt+Enter (`Ctrl+Cmd+F` on macOS) toggles fullscreen, F2 shows the frame counter, F3 shows the performance overlay, and F12 takes a screenshot (all F-key shortcuts can be rebound or disabled under **Controls > Shortcuts**).

For keyboard setup, controller symbols and custom PNGs, see [Button prompts](docs/BUTTON_PROMPTS.md).

## Updating and recovering saves

On Windows and Linux, keep the game in its existing folder when updating manually. Extracting a release into a new folder gives it a separate save location. On macOS, replace just `Peggle2.app`. The default data folder is `~/Library/Application Support/Peggle2Recomp`. Portable Mac installs keep data and `peggle2_portable.txt` beside the app.

The first launch of a new build backs up existing progress, profiles, achievements, settings and controller assignments under `userdata/backups/before-<version>/`. **About → Save folder** opens `userdata`. To recover, close the game, make a separate copy of your current files and choose a backup containing the `complete` marker. Copy the files you need back to the same relative paths in the data folder. For example, restore `userdata/content/00000001/PROFILE/DATA` for game progress. Keep the backup until you verify the restored game.

## Reporting problems

[Open an issue](https://github.com/Tacitts/Peggle2Recomp/issues/new/choose) and attach:

- `peggle2_runtime.log` from next to `Peggle2.exe` / `Peggle2` (or `~/Library/Application Support/Peggle2Recomp` on macOS; older runs are in the `logs` folder)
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
- **[FFmpeg](https://ffmpeg.org):** decodes the game's XMA music/sound and PS4 ATRAC9 DLC audio
- **[peggle2-nx](https://github.com/ChanseyIsTheBest/peggle2-nx)** by ChanseyIsTheBest (GPL-3.0): PS4 Magical Masters DLC conversion, Windy & Jimmy power reimplementations, and P2HD atlas pack format
- **[zlib](https://zlib.net):** faster loading and archive compression
- **[DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler)** by
  Microsoft: compiles the game's shaders at runtime (included in releases)
- **[MoltenVK](https://github.com/KhronosGroup/MoltenVK)** (Apache 2.0): runs the Vulkan renderer natively on Apple Metal (bundled in macOS releases)
- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut (MIT): in-game settings overlay, start screen and HUD
- **[Roboto](https://github.com/googlefonts/roboto-2)** by Google (Apache 2.0): UI font

And everyone who has tested the port and reported issues.

## License

Licensed under the GNU General Public License v3.0 (see [LICENSE](LICENSE)).
Third-party license notices are listed in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

Peggle is a trademark of PopCap Games / Electronic Arts. This project isn't affiliated with or
endorsed by them.
