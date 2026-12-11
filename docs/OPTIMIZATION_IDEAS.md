# Future Optimization Ideas

Notes on remaining optimization opportunities with measurable payoff, post-v0.3.4 (after the ~80–88% CPU reduction, ~35–49% memory reduction, and ~0.6 ms/frame render thread work).

## 1. Level-load hitches (~100–200 ms stalls)
The largest remaining frame-time spike is entering a level or switching major screens (`tools/bench_load.ps1` still shows ~125 ms worst frames).
- [ ] **Memory-map `main.rsb` (`runtime/fs.cpp`):** `NtReadFile` and `NtReadFileScatter` currently issue synchronous Win32 `ReadFile` calls (with a per-page loop for scatter reads) against the read-only 875 MB `main.rsb` archive. Mapping `main.rsb` read-only via `CreateFileMapping` / `MapViewOfFile` turns asset reads into direct `memcpy` from the OS page cache.
- [ ] **Spike-profile the remaining main-thread load work:** Run `PEGGLE2_PROFILE=spikes` with `tools/bench_load.ps1` to identify what is still taking ~100 ms on the main thread after native zlib (e.g., guest hashing/CRC, Wwise soundbank parsing, or texture untiling) and hook the top hotspot natively.

## 2. Clang PGO (Profile-Guided Optimization) on recompiled PPC code
- [ ] **PGO build for `Peggle2Recomp.lib` + `runtime` (`lib/CMakeLists.txt`, `runtime/CMakeLists.txt`):** The 33,820 recompiled PowerPC functions are currently built with plain `/O2`. Most functions are cold while hot loops (physics, Bink2 decode, Wwise audio, PopAnim UI) are branch-heavy. Recording a 2-minute playthrough with `-fprofile-instr-generate` and rebuilding with `-fprofile-instr-use` typically yields 10–25% faster guest CPU execution and better I-cache locality with zero runtime code complexity — improving 60 fps headroom on weaker CPUs/laptops and shortening level loads.

## 3. Target `haswell` (AVX2 + FMA3) instead of `sandybridge`
- [ ] **Evaluate `-march=haswell` (`lib/CMakeLists.txt`, `runtime/CMakeLists.txt`):** PowerPC relies heavily on fused multiply-add (`fmadd`/`fnmsub`) in physics, audio, and UI math. Switching from `-march=sandybridge` (2011, no FMA3/AVX2) to `haswell` (2013) maps PPC FMA directly to single `vfmadd` instructions and enables AVX2 vectorization.
  - *Trade-off:* Drops pre-2013 Sandy/Ivy Bridge CPUs (rare on DX12 Windows 10/11 systems, but worth verifying before changing the release baseline).

## 4. Immediate GPU VRAM eviction on level unload
- [ ] **Release D3D12 textures when backing physical memory is freed (`runtime/draw.cpp`, `runtime/memory.cpp`):** Cached D3D12 textures from an unloaded level currently stay resident in VRAM until the guest reuses that exact physical address range. Evicting/releasing GPU textures immediately on `PhysicalAllocator` free (or adding an LRU VRAM cap) keeps GPU memory flat across multi-hour sessions through all worlds.

## 5. Avoid re-hashing static textures in `runtime/gpu.cpp`
- [ ] **Audit per-draw texture dirty checks (`runtime/gpu.cpp`):** Verify whether static DXT atlases are still being hashed/checked on draws after upload, and guard them with a lightweight physical-allocation generation check to trim steady-state CPU during heavy Fever/particle scenes.
