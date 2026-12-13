# Optimization work after v0.3.4

See [Load profiling and CPU builds](DEVELOPMENT.md#load-profiling-and-cpu-builds)
for the build and benchmark commands.

## Status as of [6e32bcf](https://github.com/Tacitts/Peggle2Recomp/commit/6e32bcf68aa839fcc35928f744eb9f0bf056a612)

The stable changes are on `main`. Loading hitches remain. Prioritize testing
transitions across worlds before adding more parallel work.

## Next steps

- [ ] **Test texture lifetime across worlds.** Run several hours of world
  changes, movie playback, retries and returns to the menu. Check for stale
  textures when addresses are reused with GPU work pending. Compare dedicated
  GPU memory, private memory and handle counts at the same menu after each cycle.
- [ ] **Measure level entry separately from startup.** Repeat the same route
  with identical saves, settings and shader caches. Record time to the first
  playable frame and the longest game frame in each phase. Use separate runs
  for profiling and screenshots. Check visible frame pacing during foreground play.
- [ ] **Verify archive reads.** Compare mapped and ordinary reads with cold
  and warm caches. Exercise partial reads at EOF, scatter reads and recovery
  after mapping or paging errors. The copy tests cover only the transfer routine.
- [ ] **Check native hooks against guest behavior.** Compare audio reference
  counts on hits and misses. Check empty, 15-byte, 16-byte, truncated and
  unaligned animation strings, including the final read position.
- [ ] **Check mouse input** on pause, retry and results screens after the
  hitbox changes in `cd4bd1e`.

## Loading changes on main

- [x] Compare resource names and look up signed PopAnim frame indices in
  native code. The comparator returns -1, 0 or 1. The lookup returns the
  leftmost matching node or the tree sentinel.
- [x] Share a read-only mapping of `main.rsb` across concurrent opens. Normal
  and scatter reads clip at EOF and fall back to Win32 reads if mapping fails.
  The caller and up to three workers finish each mapped read synchronously.

  | Mapped transfer size | Copy strategy |
  | --- | --- |
  | Below 2 MiB | Calling thread only |
  | 2 MiB to below 8 MiB | 512 KiB chunks |
  | 8 MiB and above | 2 MiB chunks |

- [x] Speed up audio bank lookup (`825441C0`) while preserving the guest
  critical section and reference count. This lookup accounted for 8 of 36
  samples in a 76.7 ms startup frame.
- [x] Copy short, byte-aligned PopAnim strings directly in `82428428`.
  Longer, truncated and unaligned inputs still use the guest reader.
  The parent parser (`82404ED8`) appeared in a 49.8 ms loading frame.

## CPU builds

- [x] Add Clang instrumentation and profile use to both the guest library and
  runtime. The training build flushes its profile after two minutes.
- [x] Evaluate `PEGGLE2_CPU=haswell` separately. The Haswell build emitted FMA
  instructions in guest code. Sandy Bridge remains the default for compatibility.
  An AVX2/FMA build must only be distributed to compatible systems.

## Texture lifetime and dirty checks

- [x] Invalidate physical ranges on both free and reuse. The GPU thread drops
  snapshots, and the render thread removes overlapping textures from its cache.
  The D3D12 resources remain alive until their frame fence completes.
- [x] Audit DXT atlases. The GPU already checked content once per frame, and the
  renderer already used snapshot IDs. For static DXT atlases larger than 256 KiB,
  compare the original 64 sample locations directly with a 1 KiB reference from
  the uploaded copy. This avoids the serial hash while still detecting sampled
  changes inside a live allocation. Small textures retain full checks. Dynamic
  textures retain their refresh path.

## Validation and limits

| Build | Coverage | Observations |
| --- | --- | --- |
| Stable code in `6e32bcf` | 15 archive-copy cases and a 65-second hidden, muted run into gameplay | All cases passed. Seven game frames exceeded 50 ms. The longest took 75.1 ms. |
| Local parallel upload experiment | 11 minutes of replaying one board, including master changes | No crash or hang. Dedicated GPU memory peaked at 198 MiB and ended at 156 MiB. Handle counts stayed between 504 and 512 after warmup. |

One 133.7 ms game frame during the experimental run coincided with a build.
An isolated replay peaked at 25.2 ms in the same 10-second interval. The
cause remains uncertain. The longer run covered a single layout, so
multi-world stability remains open.

## Earlier hitch investigation

Use `PEGGLE2_LATE_LOG=1` for frame numbers and `bench_load.ps1 -Spikes` in a
separate run for call stacks. Sampling suspends threads. On `main`,
`PEGGLE2_IO_LOG=1` covers writes and flushes. The read timings below came
from a locally instrumented build.

With sampling enabled, a 35,815,424-byte archive read went from 25.82 to
13.79 ms and a 16,097,280-byte read went from 13.07 to 3.99 ms in one run
each. Storage and page residency affect these measurements.

Four 34-second fresh-save runs without sampling tested the default CPU target,
alternating the previous optimization build and the revised build in ABBA order.
Only the first three complete 10-second reporting intervals count. The late
column sums time above 34.5 ms, not all time beyond the 60 fps budget.

| Run | Total late (ms) | Swap 1085 (ms) | Worst game frame (ms) |
| --- | ---: | ---: | ---: |
| A1 | 143 | 57.1 | 75.6 |
| B1 | 114 | 49.6 | 76.9 |
| B2 | 95 | 54.0 | 76.2 |
| A2 | 106 | 52.7 | 76.2 |

The rebuilt Haswell + PGO executable used a new profile with no mismatch warnings.
In its separate hidden playtest, swap 8 took 74.0 ms, swap 1085 took 50.8 ms,
and swap 1332 took 40.8 ms. The 35.8 MB and 16.1 MB reads took 9.16 ms and
4.39 ms. The sampler was off, so those durations exclude profiler overhead.

In the four runs above, the worst frame was in the first interval. A separate startup profile
showed the audio worker busy for 34 of 41 samples during an 85 ms frame.
The bank lookup still walks a linked list in one of 193 buckets. Measure chain lengths
and lock waits before changing the guest index. Caching node addresses without
tracking insertions and removal risks retaining released objects.

Later spikes included PopAnim frame parsing (`82404ED8`), guest heap operations
and matrix multiplication (`82151898`). The resource update (`82422D50`) runs
up to five passes. A follow-up experiment could limit work between completed
passes on the regular update path. Keep synchronous wait loops and callback
ordering intact, and measure time to the playable board as well as frame gaps.

## Parallel texture uploads (local experiment only)

**Keep the existing upload path on `main`.** The experimental
switch `PEGGLE2_PARALLEL_UPLOADS=1` is available only in the local build.
It splits uploads of at least 512 KiB at
`8245E8F0` into 128 KiB chunks. The caller and up to three pool workers finish
the copy before the guest unlocks the texture. Only disjoint virtual heap to
physical memory transfers qualify. Other callers and physical aliases retain
the original memmove path. The stable archive reader uses its own chunk sizes
and retains its storage error fallback.

Two instrumented runs with the same Adventure save each uploaded 167,393,536
bytes in 182 eligible calls. Cumulative time in those calls fell from 82.1 ms
to 59.6 ms. The copies span many frames. Across three control and four
experimental runs on the optimized build, the slowest game swap during level
entry ranged from 63.3 to 76.2 ms for the control and 63.4 to 70.1 ms with
parallel uploads. This includes background activity. Leave the option off
by default until there is a repeatable improvement in frame times.

## Earlier build comparison

On a Ryzen 5 5600, one 43-second hidden, muted run per build used the same copied
Adventure save, shader cache and 60 fps settings. The control used the pre-change
runtime with the hidden test harness. These figures cover startup and menus.
They do not measure time to clear a level or establish a repeatable speedup.

| Build | Process CPU seconds | Worst game frame (ms) | Game frames over 50 ms |
| --- | ---: | ---: | ---: |
| Control | 17.9 | 82.3 | 37 |
| Default | 19.3 | 106.1 | 44 |
| Haswell | 18.6 | 100.0 | 22 |
| Haswell with PGO | 17.4 | 84.6 | 26 |

The original training run covered boot through the first aiming tutorial. Clang
ignored five changed runtime functions when applying that profile. The later
review used a fresh two-minute profile covering shots and scoring. It recorded
22,773,941 calls to the native byte comparator and 473,092 calls to the frame
lookup. The table above predates these changes.

Multi-hour VRAM stability and performance across other worlds still need longer
play sessions. Hidden runs are useful for measuring game swaps and process CPU
time, but cannot establish visible presentation smoothness.

## Adventure menu stalls

With the Mountain Highs trials locked, the mouse hover probe ran every 100 ms
even when the pointer was stationary. Sampling the swap thread in system calls
revealed repeated VirtualQuery calls under OverlapsSibling. Include Peggle2.pdb
beside the test executable for readable stack names in the spike log.

The original fix combined three target checks in one traversal. As of
`cd4bd1e`, the game uses screen-space hitboxes and refreshes hover after
32 ms or when a click arrives. The remaining target search reuses checked
words only within a single tree walk. Guest widget calls can replace the tree,
so cached values must never outlive that walk.

In a pair of 48-second hidden runs with spike sampling, the 30-40 second
interval on the same Adventure prompt went from 70 game swaps above 34.5 ms
to zero out of 600. This measures guest swap timing. Verify pointer behavior
on the pause, retry and results screens separately when changing hit regions.
