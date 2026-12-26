# Peggle2Recomp: development notes

Building from source, how the port works, and what was found along the way. For players, see the
[README](../README.md).

## Setup

Requirements: Windows 10 1803+, Visual Studio 2022 Build Tools (C++), LLVM/Clang 18+,
CMake, Ninja, Python 3.12, Git.

The first Windows CMake configure downloads the pinned SDL2 2.32.10 source archive and verifies its SHA-256.
For offline configuration, pass `-DFETCHCONTENT_SOURCE_DIR_SDL2=<absolute path to extracted SDL2 source>`.
SDL2 is linked statically on Windows. Linux and macOS use the installed SDL2 development package.

```powershell
git clone --recursive https://github.com/hedge-dev/XenonRecomp.git third_party/XenonRecomp
git clone --recursive https://github.com/hedge-dev/XenosRecomp.git third_party/XenosRecomp
git clone --depth 1 --branch v1.91.5 https://github.com/ocornut/imgui.git third_party/imgui
git clone --depth 1 https://github.com/elripalda/RecompAchievements.git third_party/RecompAchievements   # optional: RecompLauncher achievements bridge
git -C third_party/XenonRecomp apply ../../patches/xenonrecomp-peggle2-opcodes.patch
git -C third_party/XenosRecomp apply ../../patches/xenosrecomp-peggle2.patch
```

Optional, for music and sound effects (XMA audio): FFmpeg's codec library from vcpkg, cloned
next to this repository (`../vcpkg`, e.g. `C:\dev\vcpkg` for a clone at `C:\dev\Peggle2Recomp`).
The first build takes 20-40 minutes. Without it everything builds and runs; XMA sounds are silent.

```powershell
git clone https://github.com/microsoft/vcpkg ..\vcpkg
..\vcpkg\bootstrap-vcpkg.bat -disableMetrics
..\vcpkg\vcpkg install "ffmpeg[core,avcodec]:x64-windows-static"
..\vcpkg\vcpkg install "zlib:x64-windows-static"   # optional: native inflate (faster loading), on when present
```

If vcpkg lives elsewhere (for example because this repository's path contains a space), pass
its installed tree to the runtime build, quoted because cmd splits arguments at `=`:
`tools\build.cmd runtime build\runtime "-DPEGGLE2_FFMPEG_ROOT=C:/dev/vcpkg/installed/x64-windows-static"`.

### Input regression tests

On Linux with SDL2 2.24 or newer and a configured Ninja build, run
`bash tools/tests/run_input_tests.sh build/linux` from the repository root. The runtime-only
build also works. Run with physical controllers disconnected so the two test slots
belong to the virtual devices. The tests cover controller assignments, button prompts,
lobby hit regions and DLC image references. They do not launch the game.

## Linux & macOS (Apple Silicon) builds

After cloning the `third_party/` dependencies above and generating `ppc/` + `runtime/generated/import_stubs.cpp`
from your own Xbox 360 copy of Peggle 2:

- **Ubuntu / Debian (x86_64):**
  ```bash
  sudo apt install clang ninja-build cmake pkg-config libsdl2-dev libvulkan-dev libavcodec-dev libavutil-dev zlib1g-dev
  cmake -S runtime -B build/linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
  cmake --build build/linux
  ```
- **macOS (Apple Silicon, Vulkan via MoltenVK):**
  ```bash
  brew install ninja cmake pkg-config sdl2 molten-vk vulkan-headers vulkan-loader ffmpeg dylibbundler
  BREW_PREFIX="$(brew --prefix)"
  PKG_CONFIG_PATH="${BREW_PREFIX}/lib/pkgconfig" cmake -S runtime -B build/macos -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="${BREW_PREFIX}" \
    -DVulkan_INCLUDE_DIR="${BREW_PREFIX}/include" -DVulkan_LIBRARY="${BREW_PREFIX}/lib/libvulkan.dylib"
  cmake --build build/macos
  ```
  See `.github/workflows/build.yml` for the self-contained `Peggle2.app` + `MoltenVK` bundling steps.
  On macOS, unsigned/ad-hoc-signed `.app` bundles downloaded from the internet require clearing the quarantine attribute once (`xattr -cr Peggle2.app`) before opening.

Test scripts (all run the built `build\runtime\Peggle2.exe` without the start screen):

| Script | What it does |
|---|---|
| `tools\soak.ps1 -Runs 10 -Seconds 60 -AutoPress 1` | Repeated runs; crash signatures summarised, logs in `build\soak\`. `-AutoPress A` plays a level. |
| `tools\bench_load.ps1 -Runs 3` | Boot and walk into a level; totals how late game frames and shown frames were. |

Run them with `powershell -NoProfile -ExecutionPolicy Bypass -File <script> ...`.

Then follow "Reproduce" below, pointing `stfs_extract.py` at your own Peggle 2 package file
(the `58411436\000D0000\...` file from your console/storage device).

Useful analysis scripts used during bring-up live in `tools/analysis/` (call graphs, store
finders, `.pdata` lookups, shader-container scanning); they take the decrypted image
written by `xexdump --dump-image`.

### Load profiling and CPU builds

To check the playfield background, set `PEGGLE2_SCREENSHOT_FRAME=2850,3100` and
`PEGGLE2_DUMP_FRAME=2850` for a 55-second fresh-save run. In the aiming tutorial,
the landscape should reach the inside of the right rail. The texture fetch specifies
810×720 even though the copy scissor spans 816 pixels and the row pitch is 832.
Check for an 810×720 resolve in the log and 1280×720 front buffers.

Use `-Background` to hide the window, send silent samples to the audio endpoint and
ignore physical controllers. The renderer and mixer still run. Add `-Aim` to sweep
the left stick after 38 seconds for the tutorial. The benchmark sets
`PEGGLE2_AUTOPRESS`, which normally bypasses the launcher and its update checks.
To disable automatic checks even when forcing the launcher, set `update_mode = off`
under `[extras]` in the test build's `peggle2_settings.ini`.

Use a separate build directory to isolate saves. Keep the starting save, shader
cache and settings identical between runs. Use `-Spikes` to identify slow calls,
then repeat without sampling or screenshots to measure frame times. Compare
game swaps separately for startup and level entry. Hidden windows can change
presentation timing.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\bench_load.ps1 -Background -Spikes -Runs 1 -Seconds 70 -BuildDir build\test -GameDir build\runtime\game
```

#### Loading and texture lifetime

- `fs.cpp` caches and shares a read-only view of `main.rsb` across opens of the
  same file. Normal and scatter reads clip to EOF and fall back to `ReadFile`
  if mapping fails or a mapped page cannot be read. Transfers below 2 MiB run
  on the caller. For larger mapped transfers the caller and up to three workers
  copy 512 KiB chunks, increasing to 2 MiB chunks at 8 MiB. All work finishes
  before the read returns.
- `hooks.cpp` preserves the guest lock and reference count during audio bank
  lookup (`0x825441C0`). The PopAnim reader (`0x82428428`) copies complete,
  byte-aligned strings up to 15 bytes directly. Other inputs use the guest reader.
- When physical memory is freed or reused, `memory.cpp` queues invalidations
  for the GPU and render threads. The GPU discards overlapping snapshots and
  movie planes. The renderer evicts stale resolve targets before draws and
  evicts unused regular textures after recording draws (so in-flight frames
  holding 0-byte snapshot tokens never fall back to freed guest memory),
  keeping resources alive until the frame fence completes.

#### CPU targets and profile-guided builds

The default CPU target is Sandy Bridge. For an AVX2/FMA machine, add
`"-DPEGGLE2_CPU=haswell"` to both build commands below. Keep the two builds on
the same revision, compiler, CPU target and optional dependencies. In a cmd.exe prompt
at the repository root, with your extracted game in build\runtime\game, run

```bat
tools\build.cmd runtime build\train "-DPEGGLE2_PGO_GENERATE=ON"
set "LLVM_PROFILE_FILE=%CD%\build\train\gameplay.profraw"
powershell -NoProfile -ExecutionPolicy Bypass -File tools\bench_load.ps1 -Background -Aim -Runs 1 -Seconds 130 -BuildDir build\train -GameDir build\runtime\game
"C:\Program Files\LLVM\bin\llvm-profdata.exe" merge -o build\gameplay.profdata build\train\gameplay.profraw
tools\build.cmd runtime build\optimized "-DPEGGLE2_PGO_USE=%CD%\build\gameplay.profdata"
set "LLVM_PROFILE_FILE="
```

The instrumented build writes counters once after 120 seconds of runtime because the game
and benchmark can exit without running CRT cleanup. Check for a zero result in the
`[pgo]` log line. Use the optimized build for timing. Training builds collect counters
on both guest and runtime code and have additional overhead.

## Start screen and settings

`Peggle2.exe` opens its own window on a start screen: the settings, drawn in the game window with
Dear ImGui (`settings_overlay.cpp`), over the title art; the game starts only when Play is pressed.
With "Don't show this at startup" (`[launcher] skip`) the game starts directly; the same settings
open over the running game with F1 (the game keeps running; its input is held while they are open).
Everything is saved to `peggle2_settings.ini` next to the program, a plain-text file that can also
be edited by hand. Automated runs (`PEGGLE2_AUTOPRESS`, `PEGGLE2_NO_LAUNCHER`) skip the start
screen. It is a Windows program: no console window opens. The log is `peggle2_runtime.log` next to
the executable (older runs in `logs\`); `PEGGLE2_CONSOLE=1` also shows it in a console window.

The start screen's art comes from your own copy of the game; none is stored in this repository or
generated. On first start the game runs hidden and muted to its title screen and keeps that frame
(`userdata\launcher_title.png`; "Recapture title art" on the About tab redoes it), of which the top
80% is shown (the title screen draws its Play button from its first frame). The executable's icon is
built from the package's 64x64 dashboard logo (`game\SmallLogo.png`, wrapped by
`tools/make_icon.py` at build time); without the game files the build simply has no icon.

The settings work with mouse, keyboard and controller. F1 or Esc closes them in game.

- **Start screen:** "Ready to play" or "game files needed"; install the game from your own Xbox
  Live Arcade package with the button ("Reinstall from package..." once installed) or by dropping
  the package file onto the window (the title ID is checked; the files go to `game\` next to the
  program).
- **Controls:** keyboard bindings (two keys per control), controller button remapping, stick
  deadzone and axis inversion.
- **Mouse:** aim with the pointer (the ball's path through it, or the cannon pointing at it), left
  click A / right click B, hide the pointer while playing, keep it inside the window
  (`mouse_aim.cpp`).
- **Display:** fullscreen (F11 or Alt+Enter while playing), stretch instead of 16:9 bars, VSync,
  render resolution (the window's own resolution, or 2x-4x supersampled), FXAA, anisotropic
  texture filtering. The game window remembers its size, position and fullscreen state between
  runs.
- **Gameplay:** 60 fps (one logic update per drawn frame; same game speed), F2 frame counter, F3
  performance overlay, skip the intro (`skip_intro.cpp`), language (the game's six, given to it as
  the console's system language), full game or trial.
- **Achievements:** the game's achievements with their icons, read from your copy of the game;
  unlocks are kept in `userdata\achievements.ini` and shown as a pop-up with a chime (or your own
  `.wav`).
- **About:** update checks against this repository's GitHub releases (ask / automatic / off,
  "Check now" on the start screen; only the port's own files are replaced), buttons for the save,
  game, log and crash folders and the settings file, recapture the title art, reset all settings.
  Crashes write `crashes\crash-<time>.txt` and a minidump.

### Release checks

- Configure each full runtime build with `-DPEGGLE2_VERSION_OVERRIDE=vX.Y.Z` matching the GitHub release tag. Confirm the version in About. The runtime verification jobs use stubs and cannot supply playable releases.
- Keep the v0.5.3 package layout for existing updaters. The Windows x64 ZIP contains `Peggle2.exe`, `dxcompiler.dll` and `dxil.dll`. The Linux x64 tar.gz contains executable `Peggle2` and `libdxcompiler.so` in one folder. Both packages include `LICENSE` and `THIRD_PARTY_LICENSES.md`. Put the signed `Peggle2.app` at the root of the macOS arm64 ZIP and verify the extracted bundle with `codesign --verify --deep --strict`.
- Never package game data, saves, settings or controller assignments. Test each release over a copy of a previous install. Load an existing level, save, restart, verify progress and compare the first-launch backup against the original files. Clients running v0.5.3 still run its old installer until they restart.

## Status

| Phase | State |
|---|---|
| 1a. Extract package (STFS) | Done. All 225,176 blocks SHA-1 verified. |
| 1b. Decrypt/parse `Default.xex` | Done. Base `0x82000000`, entry `0x823186D0`, `.text` 7.3 MB, 1.95M PPC instructions. |
| 1c. Jump tables | Done. 197/197 bounds-checked tables resolved; 0 switch errors in the recompile. |
| 1d. Function boundaries | Done. 25,066 `.pdata` functions, 17 leaf functions with tables bounded explicitly, exception-handler records skipped. |
| 1e. PPC → C++ | Done. 33,820 functions in 134 files in `ppc/`. 0 unrecognized instructions, 0 error markers. (An earlier count of 34,268 included stale files from previous runs; always regenerate into an empty `ppc/`.) |
| 2. Missing opcodes in XenonRecomp | Done. 48 opcodes added, plus four upstream fixes (see below). `lib/` compiles all generated code into `Peggle2Recomp.lib` (53 MB) with 0 errors and 0 warnings. Instruction semantics **reviewed**: the C++ emitted for every added opcode was checked against the PowerPC/VMX definitions (lane order under byte-reversed vector storage, saturation, operand order of the packs, sign extension, update forms, carries, branch conditions); no errors found. Not executed as unit tests: Xenia's PPC tests need a PowerPC assembler (the Windows LLVM build has no PowerPC target). |
| 3. Shaders (XenosRecomp) | Done for everything seen so far. Shaders are captured as raw microcode from the GPU command stream (`IM_LOAD` / `IM_LOAD_IMMEDIATE`) and translated at runtime: **9/9** (5 vertex, 4 pixel) cover the title, menus and the first level, and all compile. See 4h. |
| 4a. Runtime skeleton | Done. `build/runtime/Peggle2.exe` boots the recompiled code natively: CRT init, XAM module lookups, file I/O, and into D3D/GPU initialisation. |
| 4b. Threads + sync objects | Done. Real host threads per `ExCreateThread` (6 guest threads run: main, Wwise `AK::IOThread`/`AK::BankManager`, audio, 2 D3D workers), events, semaphores, mutants, timers, waits, spinlocks, object manager. |
| 4c. Audio driver | Done. Render-driver callback ticks every 5.33 ms on a guest audio thread, XMA contexts allocated, notification listeners implemented; Wwise now initialises fully (`AK::EventManager` thread starts). Frames from all clients are summed per tick, downmixed from 6 channels to stereo and played through WASAPI (`audio.cpp`); the log reports the peak level every 10 s. The audio thread is paced by the sound card, as the console's driver is by its output: a frame is generated only while under ~50 ms is queued for the device (before, our 5.33 ms timer ran slightly fast against the device's clock and the queue crept from 9 to 64 ms in 90 s toward its 200 ms cap, where audio is dropped); now it holds 5-50 ms. The title mixes 5.1 (centre up to 0.8) and the downmix passed full scale on loud moments (peaks to 1.22, hard-clipped): a limiter now holds peaks at 0.98 and leaves everything below untouched. Every 10 s the log reports underruns, dropped frames, queue depth, clipped samples and each client's per-channel peaks. Soak: 0 underruns in play (a few of 3-8 ms while loading at boot), 0 dropped. |
| 4d. Profiles / sign-in / network | Done. One signed-in offline profile ("Player", XUID `0xE000000000000001`), profile settings read/write (persisted to `userdata/profile/settings.bin`), license mask, offline network (no link, no address). |
| 4e. App object init | Done. Root cause was networking: RakNet (`RakPeer::Startup`) failed, the app object was destroyed right after construction, and later code used the dangling pointer. Startup requires a MAC address in `XNADDR` and a successful guest bind. RakNet binds guest port 1000 in memory without opening a Windows socket. The PC updater uses a separate connection. |
| 4f. Intro / main loop | Done. The game reaches its frame loop and presents 2 frames (`VdSwap`), 19 guest threads, no crash. Fixed on the way: voice engine (XHV) profile query for user `0xFF`, achievement/stats enumerators (an unwritten buffer size caused a 1 GB `new` and `std::bad_alloc`). |
| 4g. GPU command processor | Done. The frame loop runs continuously: ~30 presents/s, ~300k PM4 packets and ~16k fences per minute, 60 Hz vblank. See "GPU notes". |
| 4h. Renderer | **Working for the title, menus and the first level.** Approach: translate the GPU command stream. **Shaders** (`xenos_shader.cpp`): microcode from `IM_LOAD*` packets is wrapped in a synthetic container (no constant table; one vertex element per vfetch as `TEXCOORDn`; interpolators 0-15), translated by XenosRecomp in-process and compiled by `dxcompiler.dll` at runtime; HLSL and microcode are saved to `build/runtime/microcode/`. Constants come from the raw register file, texture fetch slot N is descriptor N. (Earlier attempts captured shader *containers* from memory: only the 3 Bink movie shaders go through the creation hook, and the frame-300/1200 memory scan found headers whose microcode had been overwritten, which is why "19 of 28 failed"; the scan now writes to `shaders_scan/`.) **Draws** (`gpu.cpp` records, `draw.cpp` executes): auto-indexed triangle lists/strips, fans and quads via generated indices, rectangle lists expanded on the CPU; vertex streams byte-swapped per fetch constant; textures decoded on the CPU (8, 8_8, 565, 8888, DXT1/3/5) with the fetch swizzle; samplers, blending, colour mask, scissor, simple alpha test. **EDRAM**: each surface (colour base + pitch) is a host render target at native-resolution scale; `RB_MODECONTROL` mode 6 draws are resolves (scissor rectangle copied to a host texture keyed by `RB_COPY_DEST_BASE`, sampled by later fetches with the resolve's R/B swap); the texture `VdSwap` names is presented. The first level draws its playfield to a 960-wide surface and resolves it, which now works. **Not done**: depth (mode 5 draws are skipped), indexed draws, MSAA, other surface formats, resolves to memory for CPU readback. Debugging: `PEGGLE2_DUMP_FRAME=<n>` logs every draw's state for host frame n; `PEGGLE2_PREVIEW=1` shows the old texture preview instead of draws. |
| 4i. Saves / content | Done (`content.cpp`). Device selector picks the one hard drive (device 1), `XamContentGetDeviceData`, `XamContentCreateEx/Close/Delete` with packages in `userdata/content/<type>/<file name>/` mounted at their root name (`savegame:`). A missing package returns `X_ERROR_PATH_NOT_FOUND`, and overlapped extended errors are `HRESULT_FROM_WIN32` (as in Xenia): with `FILE_NOT_FOUND` the game retried opening `PROFILE` forever. The game now creates and reloads its `PROFILE` save and reaches the main menu. |
| 4j. Input | Done (`input.cpp`). Guest controller 1 merges its assigned SDL2 controllers (same `XINPUT_GAMEPAD` layout), the keyboard and `PEGGLE2_AUTOPRESS`. Keys come from the game window's own `WM_KEYDOWN/UP` (render.cpp), so they follow focus and work with injected input; a press is latched until the next poll so taps shorter than a frame still count. Keys: arrows = D-pad, Space/Z = A, Esc/X = B, C = X, V = Y, Enter/P = Start, Tab/Backspace = Back, Q/E = LB/RB, Shift/Ctrl = LT/RT, WASD = left stick, IJKL = right stick. Verified: key presses reach the game as buttons; the menus and levels are playable by keyboard and controller. Bindings, controller remapping, deadzone and inversion come from the settings (`settings_overlay.cpp`). |
| 4l. Display | Done (`render.cpp`). Resizable window; F11 or Alt+Enter toggles borderless fullscreen (these keys are not passed to the game); F12 saves a screenshot to `build/runtime/screenshots/` (`PEGGLE2_SCREENSHOT_FRAME=n,m,...` captures given frames); the 1280x720 frame is letterboxed and rendered at the window's resolution. |
| 4m. Frame rate | **30 fps is the game's own target**, as on the console: every flip request is `0x205` (swap interval 2, 5% tear threshold), and the title's vblank handler (`0x8261EF88`) flips every second 60 Hz vblank. A frame that misses its 33 ms slot waits for the next vblank (20 fps for that frame). Profiling (`PEGGLE2_PROFILE=<start s>,<seconds>`: samples every thread about once a millisecond and logs each thread's time per function; threads are named) showed the main thread waiting on that flip, the GPU thread mostly idle and no CPU-bound thread. The logic itself runs at a fixed 60 updates/s: the frame step (`0x8242F8A8`) runs two updates per drawn frame. **Optional 60 fps:** `PEGGLE2_60FPS=1` skips the second update of each frame step and flips at interval 1, so the game draws every update: measured 59-60 fps at 59.6 updates/s (30 fps at 59.7 updates/s without it), same game speed. On by default for new settings files (existing `peggle2_settings.ini` files keep their choice); a frame slower than 16.7 ms then slows the game down, as on a 60 fps console game. Checked with timed screenshot sequences in a level: the pause-menu slide (0.2 s per step) and the badge animation (1.0 s from appearing to full size) take the same time in both modes (`PEGGLE2_AUTOPRESS=A` presses only A, so it plays without pausing). Now also a setting; on screen it holds 601 of 601 frames one refresh apart in play (see 4n). Dips fixed on the way: the movie-texture retry slept 0.5 ms, which on Windows lasts a timer tick (up to 15.6 ms) and made intro frames miss their vblank (22 fps when the unicorn hits the logo); it now spins. The old shader memory scan at frames 300/1200 (~0.3 s stall) now runs only with `PEGGLE2_SHADER_SCAN=1`. Menu-switch hitches were render-thread work: DXT atlases up to 4096x4096 decoded on the CPU into RGBA8 (40-100 ms each) are now uploaded as BC1/2/3 with the fetch swizzle as the view's component mapping; one-texel formats (the movie's 8-bit planes) have a direct decode path (checked texel-for-texel against the general loop over 1,000+ textures); DXC output is cached in `build/runtime/shadercache/` by a hash of the HLSL (first sight of a shader cost 10-65 ms), and a shader starts compiling on a background thread as soon as the title loads it (`IM_LOAD`), about a frame before its first draw. Compiling at build time instead is not practical: the executable holds only the Bink containers and D3D's built-in clear/resolve microcode, the title's own shaders come packed in its data archive. Whole game: 9 shaders; first launch, empty cache: the renderer waited 6, 11 and 32 ms once each; later launches: 0.6-1.6 ms per shader from the cache. Intro and menus: slowest render frame 94 ms before, 15.6 ms after (second run, cache filled). Loading (e.g. choosing Single Player): `PEGGLE2_PROFILE=spikes` breaks every game frame over 40 ms down per thread; early profiles attributed 100-200 ms frames to asset loading with its zlib 1.1.3 decompressor (`0x82500300`) on thread 11 while the main thread polls for the loads. Tried: XenonRecomp's CR/XER/reservation-as-local options (about 10% on those frames, left off) and non-argument registers as locals (deadlocked at boot, left off); the Windows timer resolution makes no difference. The old packet/draw statistics at swap 600 (a 143 ms stall) now need `PEGGLE2_GPU_STATS=1`. |
| 4k. XMA decoding | Done, confirmed by ear in the menus and a level (`xma.cpp`, FFmpeg's xma2 decoder). Each audio tick, before the render-driver clients mix, every live context (Xenia's documented `XMA_CONTEXT_DATA` layout) with a valid output ring and input buffer is decoded: 2 KB XMA2 packets to 16-bit big-endian PCM in 256-byte blocks, write offset advanced, finished input buffers invalidated and the other buffer taken; a read offset moved by the title restarts the decoder there. The title reads the output: its read offset follows ours. In the menus, ~1,200 packets/min decode (music: 48 kHz stereo, streamed in ~8-packet buffers, decoded peak ~0.4); a test tone (`PEGGLE2_XMA_TEST=1`) confirms decoded audio reaches the mix, the menu mix peaks at ~0.04, which sounds right in practice. Needs FFmpeg from vcpkg (see Setup). The log reports per-context packets and decoded peak every 10 s. Hardware loops (loop count 255 with loop start/end) are sample-accurate, with the hardware's loop subframes (as xenia-canary's XmaContextNew models them): `loop_end` is where the loop's last frame starts, and only its first `loop_subframe_end` + 1 subframes (128 samples each) are output; each later pass leaves out `loop_subframe_skip` subframes at `loop_start` (3 here: the XMA encoder's 384-sample delay), and a decode position the title sets leaves out `output_buffer_padding` subframes, after which the field is cleared. Checked against the sound files' own headers: a pass now lasts exactly the sound's `PlayLength` (before, 128-384 samples off per pass whenever `loop_subframe_end` was not 2). An XMA2 frame map per buffer, passes cut to the exact sample count, the decoder drained at the loop end; the reported read offset is the next frame to decode (like Xenia). XMA registers (`0x7FEA0000`): this title never writes the per-context Kick/Lock/Clear registers; it reads the context array address (`0x600`), writes `0x601`, and its sound engine waits at `0x8260BC70` (polling CurrentContextIndex, `0x606`) until the hardware has moved past a context before changing it. That wait now waits for the decoder tick (`XmaDecoderLock`), the same sync point; before, it returned at once (33,200 calls in 90 s) even mid-tick. Contexts are decoded every audio tick. The read offset advances per packet: at packet boundaries that is the hardware's value; with a full output ring the hardware stops mid-packet where we finish the packet into a host buffer, so ours can be up to one packet ahead (those frames are already decoded). The intermittent main-menu crash in the sound engine (about 1 run in 3 when the intro was skipped) was a recompiler bug in the game's `memset`, not an audio bug: see the `bdzlr` fix below. 20 runs after the fix: 0 of those crashes (9 of 20 before). **Sound-heap crash, fixed:** a crash in the sound engine's heap allocator (free-list corruption, write to `0x0000000C` at `0x82502A60`, thread 5) happened only with XMA decoding on (2 of 9 runs; 0 of 17 with XMA off). The audio tick decoded into contexts without the lock `XMAReleaseContext` takes, so a context released during a tick, with its buffers already freed, could still be written. Release now waits for the tick, and the decoder re-checks the output buffer before each block: 38 of 38 runs survived since (32 menu, 6 two-minute level runs). **Sound effects dying in long sessions, fixed:** finished voices never looked finished (the last partial 256-byte block of each sound was never written, so the ring never drained and the output buffer stayed valid); the title never freed them, live contexts climbed to ~160 in a level and new effects stopped while music went on. The last partial block is now padded with silence and written, and the output buffer's valid bit is cleared once the title has read everything, as the hardware does: 3-minute level runs hold 18-36 voices. **Music "cutting out" at the last orange peg (issue #2) is the game's design:** with one orange peg left (`OrangePegsLeft` = 1, `MusicStep` 7) the title stops the melody segments and plays looping tension layers plus random one-shots (`Play_Ambient_Tense_Trigger`, every ~2 s, some picking silence); traced with `PEGGLE2_XMA_DUMP` over several sessions, every voice it asked for was decoded and looped correctly. |
| 4n. Frame pacing | Done. Frames reach the screen on the title's own flips: its flip counter (D3D device +16976) is watched in the vblank and flip-request handlers, and each flip presents the next submitted draw list, so the title's swap interval spaces frames even when it finishes them in bursts. The guest vblank follows the display's real vblank (`WaitForVBlank` thread; 60 Hz displays, else a drift-free timer), the render thread presents only new frames, the title's 5% tear window is widened to 100% (our output is always vsynced), and the process runs with 1 ms timer resolution. Smoothness is measured on screen with DXGI frame statistics (`[frames] on screen` lines, F3 overlay): in play, 300 of 300 frames per 10 s two refreshes apart at 30 fps, 601 of 601 one refresh apart at 60 fps. (An earlier "movie judder" was a CPU-side metric artifact: the intro plays at a locked 30 fps.) |
| 4o. Loading and render cost | Mostly done. Texture uploads reuse a texture whose content changed (same size and format) and stage through the frame's upload ring, and 8-bit textures (the movies' planes) upload as R8: the intro's render thread went from 7.8 ms to under 2 ms per frame. The title's `memcpy` (`0x825F0AE0`) and `memmove` (`0x825EEB90`) are native, and its zlib `inflate()` runs on native zlib. Level load at 60 fps (`tools/bench_load.ps1`): frames shown late 601 -> 227 ms per load, worst frame about 245 -> 125 ms. These early measurements predate the archive, audio and animation changes described in [Loading and texture lifetime](#loading-and-texture-lifetime). |
| 4p. Launcher, settings, extras | Done. See "Launcher and settings": settings file, display/graphics/gameplay/controls options, achievements from the game's XDBF (unlocks arrive as XGI message `0x000B0008`; confirmed in play), install from package (STFS), GitHub updater, crash dumps, title art and icon from the player's copy. |

## Layout

```
recomp/
  game/                    extracted package (Default.xex, main.rsb 875 MB, icons, ArcadeInfo.xml)
  config/
    peggle2.base.toml      hand-maintained recompiler config (edit this)
    peggle2.toml           GENERATED = base + peggle2_functions.toml
    peggle2_switch_tables.toml   GENERATED jump tables
    peggle2_functions.toml       GENERATED leaf-function bounds
  ppc/                     GENERATED C++ (ppc_recomp.*.cpp, ppc_config.h, ppc_func_mapping.cpp)
  tools/
    stfs_extract.py        STFS (CON/LIVE/PIRS) extractor with hash verification
    xexdump/               section dump, save/restore helper finder, bctr survey, --disasm
    jumptables/            jump-table finder (concrete interpretation) + leaf bounds
    gen_config.py          merges generated function bounds into peggle2.toml
    build.cmd              MSVC env + clang-cl + Ninja CMake build helper
  third_party/             XenonRecomp, XenosRecomp, Dear ImGui (git clones)
  build/                   tool builds, Default.image.bin (decrypted image), recomp.log
```

## Reproduce

```powershell
$py = "$env:LOCALAPPDATA\Programs\Python\Python312\python.exe"
& $py -I tools\stfs_extract.py "<path to your Peggle 2 package file>" game --verify
cmd /c "tools\build.cmd tools build\tools"
.\build\tools\xexdump.exe game\Default.xex --dump-image build\Default.image.bin
.\build\tools\xexdump.exe game\Default.xex --imports > build\imports.txt
cmd /c "tools\build.cmd third_party\XenonRecomp third_party\XenonRecomp\build"
cmd /c "tools\build.cmd tools build\tools"
.\build\tools\jumptables.exe game\Default.xex config\peggle2_switch_tables.toml config\peggle2_functions.toml
& $py -I tools\gen_config.py .
.\third_party\XenonRecomp\build\XenonRecomp\XenonRecomp.exe config\peggle2.toml third_party\XenonRecomp\XenonUtils\ppc_context.h > build\recomp.log
```

## Findings specific to this binary

- **Jump tables.** XenonAnalyse finds none: this compiler inserts `nop`s and reorders
  `lis/rlwinm/addi`. `tools/jumptables` instead finds `cmplwi crN,rI,N` + `bgt/ble crN`
  ahead of each `mtctr/bctr` and interprets the code between them for every index.
  Kinds seen: absolute word tables, `lhzx` short-offset, `lbzx` byte-offset, and
  `lbzx`+shift computed tables. One table has no bounds check at all (0x821C7328, 28 cases):
  the table sits right after the `bctr` and its size is where the first case begins; the
  detector handles that shape too. Missing it crashed the game at the end of the first
  level (indirect call to 0x821C73B0, not a function start). The other `bctr`s (~594) are
  virtual/indirect calls.
- **Exception records.** 8-byte `{handler, data}` pairs precede functions flagged in
  `.pdata`: handler `0x825F2878` (2,137 functions) and `0x8288447C` (74 functions).
  Without skipping them, XenonRecomp's linear sweep analyses them as code and emits
  large overlapping bogus functions.
- **Save/restore helpers** (`__savegprlr_14` etc.) are at `0x825F0A30`–`0x825F221C`.
- **Third-party code** in its own sections: Bink video (`BINK`) and RAD (`RADCODE`).
  The movies play through the game's own recompiled Bink code; the runtime only uploads the
  decoded planes as textures.
- `setjmp`/`longjmp` are not located yet (`TODO` in `peggle2.base.toml`).

## XenonRecomp changes (`patches/xenonrecomp-peggle2-opcodes.patch`)

Apply to a fresh clone with `git -C third_party\XenonRecomp apply ..\..\patches\xenonrecomp-peggle2-opcodes.patch`.

- **48 new opcodes**, in one marked block at the top of the instruction switch in
  `XenonRecomp/recompiler.cpp`: update-form loads/stores, `addc/addme/subfze/eqv/mulhdu`,
  `frsqrte`, `bso/bns/bdzf/bdnzt`, and halfword/word VMX integer ops. Vector registers are
  stored fully byte-reversed, so lane-wise ops map lane i to lane i; `vpkswss` swaps operands
  like upstream's `vpkshus`.
- **Fix: CTR branches to other functions.** Upstream `bdz/bdnz/bdnzf` always emitted
  `goto loc_X`, which fails to compile when X is another function (a tail call, seen at
  `0x825A63C8`). They now call the function and return, like the other conditional branches.
- **Fix: `bdnzf` condition bit.** Upstream always tested `eq`; it now tests the bit encoded
  in the instruction.
- **Fix: `bdzlr`/`bdnzlr` ended the function.** XenonAnalyse treated any `bclr` with BO bit
  0x10 (ignore the condition) as an unconditional return; it is unconditional only with BO
  0x04 (leave CTR alone) too. The game's `memset` (`0x825F10B0`) ends in `stb; bdzlr; stb;
  bdzlr; stb; blr`, so its last two byte stores became separate functions that were never
  reached: every `memset` of 4n+2 or 4n+3 bytes left the last 1-2 bytes unwritten. One
  victim: the sound engine's random container clears its two 1-byte flag arrays with one
  2-byte `memset`, the second kept old heap data, the item count and the flags disagreed,
  and the pick walked past the item list (null entry at `0x825A5D38`). These are the only
  two `bdzlr` in the binary.
- **Fix: functions that end by falling through.** When a function's last instruction can
  continue to the next address (a conditional branch, or a call that returns), the console
  runs on into the code that follows; the generated function just returned. It now calls the
  function that starts there. A scan of the generated code found 316 such endings: 315 are
  calls that never return (C++ throws, `KeBugCheck`, thread exit: the added call is never
  reached), and one was real: the CTR switch at `0x825A63C8` in the sound engine sent case 3
  nowhere instead of to `0x825A63EC`.

Build the guest-code library:

```powershell
$env:BUILD_ARGS = '-- -k 0'; cmd /c "tools\build.cmd lib build\lib"
```

### Opcodes that were missing (for reference)

Sites per opcode, before the patch:

`bdzf 731, vsrah 477, stfsu 456, vminsw 296, vslh 295, lfsu 290, sthu 179, vpkswss128 115,
lhzu 114, vspltish 97, lfsux 78, eqv 73, vsubuwm 72, vavguh 67, lhzux 57, lwzux 43, dcbst 41,
subfze 29, bso 29, stfdu 22, addme 19, vsrh 18, stfsux 17, addc 15, lfdu 15, lbzux 13,
vmaxuh 12, vminuh 12, stbux 10, sthux 8, vaddsws 6, vsububm 6, vcmpgtsb 6, vcmpgtsw 6, bns 5,
lvehx 4, ldux 4, vsel128 3, vpkswss 3, subfze. 3, lhau 3, bdnzt 2, mulhdu 2, lwaux 2,
vsubshs 1, frsqrte 1, lfdux 1, stdux 1`

## Runtime (`runtime/`)

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File tools\run.ps1 -Seconds 30
```

`run.ps1` regenerates the import stubs, builds `build/runtime/Peggle2.exe`, runs it with
`game/` for a limited time, and prints the end of `build/runtime/peggle2_runtime.log`.

| File | Contents |
|---|---|
| `runtime.h` | Guest memory helpers (big-endian loads/stores), allocators, `IMPORT(Name)` macro, handle table |
| `main.cpp` | Boot: 4 GB reservation, XEX load, indirect-call table, GPU register window, crash reporter (maps host RIP back to the guest function), `_xstart` |
| `memory.cpp` | Guest address space, coalescing virtual and physical free lists, a 16 MiB quarantine for freed physical blocks, and a runtime bump allocator |
| `kernel.cpp` | Thread setup (KPCR/KTHREAD), import slots + kernel variables, memory, critical sections, TLS, strings, XEX header queries, module handles / `XexGetProcedureAddress` |
| `fs.cpp` | Handle table, host file operations and shared read-only mapping of `main.rsb` |
| `threads.cpp` | Threads, events, semaphores, mutants, timers, waits, spinlocks, `Ob*`, DPCs, thread-name exceptions. All waitable state lives in the guest `DISPATCHER_HEADER`, guarded by one global lock + condition variable. |
| `gpu.cpp` | Video driver (`Vd*`) imports, the PM4 command processor, shader microcode capture (`IM_LOAD*`) and per-draw records for the renderer |
| `audio.cpp` | XAudio render driver (client callback every 256-sample frame, called with a pointer to its argument), host output through WASAPI, XMA context allocation, voice/ducker queries |
| `xma.cpp` | XMA decoder emulation on FFmpeg (optional at build time) |
| `xmsg.cpp` | `XMsg*` requests to system apps; the dashboard music player (0xFA) reports idle with the title in control of playback |
| `xam.cpp` | Notification listeners (sign-in notification posted to system listeners), signed-in profile (`XamUserGetSigninInfo/State/XUID/Name`, privileges), profile settings read/write with persistence, license mask, `CompleteOverlapped()` for async XAM calls |
| `net.cpp` | No Xbox Live / no address, but a stable MAC in `XNADDR` (RakNet's GUID) and in-memory datagram handles for offline RakNet. The receive worker waits up to 200 ms for close before checking its stop flag. Most `NetDll_` calls take a leading `caller` argument; `inet_addr`, `WSACreateEvent`, `WSACloseEvent` do not. |
| `content.cpp` | Storage device selector and device data (one hard drive), content packages (`XamContentCreateEx/Close/Delete`) as host directories mounted at their root name |
| `input.cpp` | `XamInputGetState/SetState/GetCapabilities`: two guest players with independently assigned SDL2 controllers, keyboard columns and mouse. Player 2 joins in Local Duel |
| `hooks.cpp` | `TRACE_FUNC(addr, label)` overrides any recompiled function to log arguments and result (XenonRecomp weak-alias mechanism). Also mirrors the game's own formatted messages (`0x82453B78`) into the log as `[game]` lines, traces `RakPeer::Startup`, watches the title's flips (frame pacing), the 60 fps mode, and native `memcpy` / `memmove`. |
| `render.cpp` | Window, D3D12 swap chain, presenting on the title's flips, vblank thread, F2/F3 overlay and achievement pop-ups, on-screen statistics, screenshots, title-art capture |
| `draw.cpp` | Draw translation: EDRAM surfaces, resolves, textures (reused, staged through the frame ring), samplers, FXAA blit |
| `settings.cpp` | `peggle2_settings.ini` (read at start, written when the settings close) |
| `settings_overlay.cpp` | Start screen and F1 settings (Dear ImGui in the game window), title-art capture run, install and update hooks |
| `mouse_aim.cpp` | Mouse aiming (the game's absolute-aim query), screen-space menu hitboxes, hover refresh and click handling across transitions |
| `skip_intro.cpp` | Boot straight to the main menu (no intro video, black until the menu) |
| `achievements.cpp` | Achievements from the game's XDBF resource, unlocks, pop-up chime |
| `install.cpp` | Install from an XBLA package (STFS), with a progress window |
| `updater.cpp`, `update_files.cpp` | GitHub releases, save backups, staged installation and rollback |
| `zlib_native.cpp` | The title's `inflate()` on native zlib (when built with zlib) |
| `frame_stats.h` | Frame-time histograms for the `[frames]` lines |
| `generated/` | From `tools/gen_imports.py`: import slot tables and logging stubs for every import without an `IMPORT()` |

Guest memory map: image `0x82000000`, virtual heap `0x40000000-0x7BFFFFFF`, runtime
structures `0x7C000000-0x7EFFFFFF`, GPU registers `0x7FC80000-0x7FCFFFFF`, physical heap
`0xA0000000-0xBFFFFFFF`, indirect-call table after the image (`PPC_LOOKUP_FUNC`).

File paths: `game:\`, `d:\`, `\Device\Cdrom0\` map to `game/` (read-only); other drives
(`cache:\` etc.) map to `build/runtime/userdata/<drive>/`.

Imports: 212 functions (179 implemented, 33 logging stubs) and 12 kernel variables.
KPCR/KTHREAD/LDR offsets follow Xenia's published layouts and are marked in `kernel.cpp`.

### Debugging aids

Environment switches (set before starting `Peggle2.exe`):

| Variable | Effect |
|---|---|
| `PEGGLE2_NO_LAUNCHER=1` / `PEGGLE2_LAUNCHER=1` | Skip / force the start screen |
| `PEGGLE2_CONSOLE=1` | Also show the log in a console window |
| `PEGGLE2_AUTOPRESS=1` or `A` | Pulse A and Start (walks the menus) or only A (plays a level); skips the start screen |
| `PEGGLE2_60FPS=1` / `0` | Force the 60 fps mode on / off (overrides the setting) |
| `PEGGLE2_PROFILE=spikes` | Per-thread breakdown (leaf and inclusive) of every game frame over 40 ms |
| `PEGGLE2_PROFILE=<start>,<seconds>` | Whole-run profile of every thread |
| `PEGGLE2_LATE_LOG=1` | Log the first 80 game swaps and 80 presentation gaps over 40 ms, including startup |
| `PEGGLE2_FLIP_LOG=1` | Log each of the title's flip requests (target vblank, lateness) |
| `PEGGLE2_IO_LOG=1` | Log the first read, scatter read, write and flush for each path, plus any taking over 2 ms |
| `PEGGLE2_CACHE_STATS=1` | Report cumulative skipped DXT atlas hashes every 600 GPU frames and texture evictions on physical invalidation |
| `PEGGLE2_PRESENT=submit` | Present frames as soon as their draws arrive instead of on the title's flips |
| `PEGGLE2_TEAR_WINDOW=<percent>` | The title's tear window (5 = console; default 100) |
| `PEGGLE2_VBLANK=timer` | Guest vblank from a timer instead of the display |
| `PEGGLE2_NATIVE_ZLIB=0` | Use the title's own zlib |
| `PEGGLE2_XMA_DUMP=1` | Audio debugging: each looping voice's decoded output to `xmadump/<context>_<n>_<rate>_<channels>.pcm` (16-bit LE), its loop jumps, seeks and restarts at their sample position (`[xmadump]`); every voice start and finish with its peak and rejected packets (`[xmavoice]`); the input of a voice that decodes to silence (`xmadump/raw_*.xma`); the sound engine's named commands (`[sndname]`) and parameter values (`[sndrtpc]`), all timestamped on one clock. The log grows large (100+ MB for a level) |
| `PEGGLE2_SCREENSHOT_FRAME=n,m` | Save screenshots of frames n, m (F12 saves one any time) |
| `PEGGLE2_CAPTURE_TITLE=<png>` | Run hidden and muted to the title screen, save it, exit (the start screen's art capture) |

- **Exact guest instructions in crash reports.** The patched XenonRecomp writes the guest
  address in every instruction comment (`// 82145888 lwz r10,0(r3)`), the guest library is
  built with line tables (`/Z7 -gline-tables-only`) and the exe with a PDB; the crash
  reporter maps each frame's host address to its source line via DbgHelp and prints the
  guest instruction, e.g. `#0  guest 82145888 lwz r10,0(r3)  (in function 0x821457C0)`.
- **C++ exceptions** thrown by the game (`RtlRaiseException` code `0xE06D7363`) are decoded:
  type names, `what()` and the throw site. They are not unwound (XenonRecomp has no
  exception support), so a throw is effectively fatal; treat it as a symptom.
- Crash reports include the guest call chain (host stack unwound with `RtlVirtualUnwind`,
  each frame mapped back to its guest function), the faulting guest address, the guest
  thread and the last import it called.
- Every guest stack has a decommitted 64 KB guard page below it.
- `[mem]` lines log the first 40 virtual/physical allocations, commits and frees of each kind and
  every 500th after that. The log is buffered (flushed every 100 ms and on a crash); crashes also
  write `crashes\crash-<time>.txt` and `.dmp`.
- `WatchGuestWrite(addr)` arms an x64 hardware write watchpoint (DR0) on a guest address
  and logs every write with the guest call chain (this found the RakNet failure path).
- Caveat: a hooked function's original body is attributed in call chains to the guest
  function just before it (the function table points at the hook).
- Threads that are not blocked in a kernel wait get a **sampled stack** in the `[watch]`
  output (suspended briefly, unwound without locks, symbolised after resuming).
- The jump-table detector also handles tables bounded by a mask instead of a compare
  (`clrlwi`/`andi.`) and tables indexed through `index + c` (203 tables).
- `[watch]` lines every 10 s list each guest thread's last import and, if it is blocked, the
  object it waits on (type and signal state). Use this for hangs.
- Every function-table slot without a recompiled function holds a trap that reports the
  guest target of the indirect call (taken from CTR). This found two jump tables the
  detector had missed (`ble in_range; b default; ...` at `0x827BE3E8`, and a bounds check 25
  instructions before the table at `0x8248AA3C`); both shapes are handled now (199 tables).

### Runtime bugs found so far (worth knowing for any XenonRecomp runtime)

- `PPCFPSCRRegister::csr` must be seeded from the host (`ctx.fpscr.loadFromHost()`); a
  zero-initialised context writes `MXCSR = 0` on the first FPSCR change, unmasking every
  SSE exception (process dies with `0xC000008F`).
- `NtAllocateVirtualMemory` must write back the page-rounded base and size on commit, and
  honour 64 KB pages for `MEM_LARGE_PAGES` (`0x20000000`); the title's heap depends on both.
- `MEM_DECOMMIT` must really decommit (re-committed pages must read as zero).

### What the game does on boot (from the log)

1. CRT init: critical sections, TLS, heap via `NtAllocateVirtualMemory`/`XamAlloc`.
2. Loads `xam.xex` and asks for newer optional exports (`XamPartyGetUserList`,
   `XamShowPartyUI`, ...); "not found" is the correct answer and the game handles it.
3. Creates events, a worker thread, network startup.
4. Looks for optional `properties\partner.xml` (absent on retail; fine).
5. Starts Wwise threads (`AK::IOThread`, `AK::BankManager`) and the audio render thread;
   registers an XAudio render-driver client.
6. GPU init: `VdInitializeEngines`, ring buffer, interrupt callback, two D3D worker threads,
   display queries, several 3.6 MB physical allocations (render targets / pools).
7. Wwise: memory pools, command queue (needs a notification listener for area `0x20`),
   `AK::EventManager` thread. Bink starts its async thread (`BinkAsy3`). 10 guest threads.
8. Back in top-level init (`0x82195DD0`): sign-in info, XUID, reads 3 profile settings
   (empty profile), sets rich-presence contexts (`XMsgStartIORequest(0xFB, 0x000B0006)`),
   network startup, polls `XNetGetTitleXnAddr` until it reports no network.
9. Builds the app object; its constructor starts RakNet (`RakPeer::Startup`, vtable
   `0x820E8260`): GUID from the MAC address, virtual UDP/VDP socket bound to guest port 1000.
   (Earlier failures: Reason=10 with a zero MAC, Reason=5 when sockets were refused.)
10. Sets up audio (`0x82142F70`): XAudio2 mastering voice, then the voice engine (XHV,
    `0x8230A968`), which reads dashboard voice settings for user `0xFF`.
11. Opens `d:\main.rsb`, polls controllers, looks for `subtitles\wordmark_bjorn_sound.json`,
    starts Bink threads for the intro movie, creates an achievement enumerator.
12. Enters the frame loop: `VdSwap` x2, then waits on the GPU (see 4g).

### Memory model

Physical RAM is one 512 MB shared section mapped three times, at `0xA0000000` (64 KB pages),
`0xC0000000` (16 MB pages) and `0xE0000000` (4 KB pages), as on the console: the game reads
GPU data through the `0xC0000000` alias. Built with placeholder reservations
(`VirtualAlloc2` / `MapViewOfFile3`, Windows 10 1803+). GPU (physical) address P is
`0xA0000000 | P` for the CPU.

### GPU notes (`gpu.cpp`)

- A GPU thread consumes the ring buffer from `CP_RB_WPTR` (MMIO register `0x1C5`) and writes
  the read pointer back. It executes the synchronisation packets (type-0/1 register writes,
  scratch registers mirrored to `SCRATCH_ADDR`, `INDIRECT_BUFFER`, `WAIT_REG_MEM`, `REG_RMW`,
  `COND_WRITE`, `MEM_WRITE`, `EVENT_WRITE_SHD`, `INTERRUPT`) and skips draws/state.
- **D3D's CPU callback handshake** uses the scratch registers: the GPU sets scratch 1 = 1,
  scratch 4/5 = callback + argument, scratch 0 = command, raises an interrupt on CPU 2, and
  waits for scratch 0 and then scratch 1 to return to 0.
- The graphics interrupt handler (`0x82622E88`) needs: the target CPU number in
  `KPCR+0x10C`, and the display interrupt status register `0x1951` reading 1, or it never
  runs its vblank processing (frame pacing, callback thread wake-up) and everything stalls.
  `0x194C` (V counter) and `0x1961` (viewport size) are published as well.
- `VdSwap` fills the 64 dwords D3D reserves in the ring with one NOP packet.
- A stalled `WAIT_REG_MEM` logs the last 40 packets (opcode, position, first arguments).
- **Renderer approach:** the PM4 command stream and Xenos shaders are translated to D3D12 at
  runtime (Unleashed Recompiled's approach; see 4h). The game code stays native.

### Audio notes

- Wwise bring-up chain (traced in `hooks.cpp`): create pool `0x82520E48` -> init step
  `0x82523400` -> command queue `0x82520F08` -> its Init `0x825363A0` -> worker start
  `0x82576028`, which needs `XamNotifyCreateListener` to return a real handle.
- The render-driver callback used to block after its first frame; it was waiting on GPU
  interrupt timing and runs normally since interrupts carry the right CPU number.
- The voice engine (XHV) is created during audio setup and reads dashboard voice settings
  for user `0xFF`.

### Magical Masters DLC & 1080p HD Pack (`runtime/ps4/`, `runtime/dlc/`, `runtime/hd_pack.cpp`)

Optional PS4 content from **Peggle 2: Magical Masters Edition** (PlayStation 4, `CUSA00718` / `CUSA00743` full base fPKG or extracted `game_data/main.rsb`) is built entirely in-process in C++ with zero Python or external tools:

- **fPKG / PFS / RSB / RTON / PTX (`runtime/ps4/`):** `fpkg.cpp` validates `param.sfo` (Title ID, category, patch/entitlement detection), decrypts fake-signed (`0000...0000`) AES-128-XTS PFS images via Windows CNG (`bcrypt.lib`), inflates PFSC via zlib, and extracts `game_data/main.rsb` and `TROPHY00.TRP` trophy icons. `dlc_builder.cpp`, `dlc_convert.cpp`, and `dlc_audio.cpp` build the optional overlay `game/mods/magical_masters/main.rsb` (converting 1080p sprites to 720p atlases, merging RTON/JSON/strings/videos, and decoding PS4 ATRAC9 voices/SFX/music in-process via `libavcodec` to big-endian PCM16 Wwise banks). `hd_builder.cpp` builds `game/hd_textures/peggle2_hd.pack` (`P2HD` v1 LZ4-chunked BC3 atlases keyed by XXH3-64) using polite multi-threading (`THREAD_PRIORITY_BELOW_NORMAL`, leaving at least 2 threads free).
- **CLI build flags:** `Peggle2.exe --build-hd <ps4.pkg|dir>`, `--build-dlc <...>`, and `--build-hd-only <...>`.
- **Runtime DLC hooks (`runtime/dlc/`):** registers Windy's `PurplePegs` and extended Jimmy `MultiBall` reflection classes (`peggle2_dlc_windy.cpp`, `peggle2_dlc_jimmy.cpp`), 2-row 7-master Select a Master layout + Garden/Spooky costume states 5 & 6 (`peggle2_dlc_master_select.cpp`), and the 6 Magical Masters achievements (`peggle2_dlc_achievements.cpp`). Active state is latched once per session (`MagicalMastersSessionActive()` in `fs.cpp`).
- **Async 1080p HD texture streaming (`runtime/hd_pack.cpp`, `runtime/draw.cpp`):** textures render immediately at 720p while a background worker untiles, hashes, and LZ4-decodes matching 1080p BC3 atlases (256 MiB RAM LRU cache); `DrainHdUploads()` streams ready atlases in ≤8 MiB per-frame slices so peg-spawn and stage entry stay at 60 fps.
- **Adventure quick navigation (`runtime/area_nav.cpp`):** bottom world quick-jump bar, click-to-jump, wheel scroll, LB/RB, number keys 1–8, and hold-to-repeat on D-pad / Left Stick / Arrow keys / A & D.

## Next steps

1. **Play further:** a full playthrough has not been done; later levels, modes and menus may use
   shaders and draw types not seen yet. Long sessions should be checked for audio and stability.
2. **Renderer gaps (4h):** depth buffer (mode 5 draws), indexed draws, other surface formats,
   resolves that the CPU reads back.
3. **Loading:** a level load still costs two or three short hitches, in the title's own loader
   logic (see NEXT_STEPS.md for the profiles).
4. **Untested with real hardware or files:** installing from a package on the start screen and
   controller remapping.
5. **Instruction tests (optional):** the added opcodes were reviewed by hand; running Xenia's PPC
   tests through XenonTests would need a PowerPC assembler (binutils or an LLVM build with the PowerPC target).

Detailed handoff notes, measurements and what was tried are in `NEXT_STEPS.md`.

## License and credits

Peggle 2 recompiled is licensed under the GNU General Public License v3.0 (see `LICENSE`). No game files
are included: players provide their own copy, and everything made from it is made on their computer.

"Peggle" is a trademark of PopCap Games / Electronic Arts; this project is not affiliated with them.
