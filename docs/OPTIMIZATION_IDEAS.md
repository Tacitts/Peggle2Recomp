# Optimization work after v0.3.4

See [Load profiling and CPU builds](DEVELOPMENT.md#load-profiling-and-cpu-builds)
for the build and benchmark commands.

## Loading

- [x] Use native byte comparison for resource names and native signed
  frame-index lookup for PopAnim. The comparison returns -1, 0 or 1. The
  lookup returns the leftmost matching node or the tree sentinel.
- [ ] Compare read-only mapping of `main.rsb` against file reads with cold
  and warm caches. Check partial reads, scatter reads and fallback on errors.
- [ ] Profile startup and world transitions separately with `-Spikes`.
  Samples point to audio bank lookup and animation string parsing. Verify
  reference counts and parser edge cases before replacing these routines.
  Measure timing again without sampling or screenshots.

## CPU builds

- [x] Add Clang instrumentation and profile use to both the guest library and
  runtime. The training build flushes its profile after two minutes.
- [x] Evaluate `PEGGLE2_CPU=haswell` separately. The Haswell build emitted FMA
  instructions in guest code. Sandy Bridge remains the default for compatibility.
  An AVX2/FMA build must only be distributed to compatible systems.

## Texture lifetime and dirty checks

- [ ] Test texture eviction on free across repeated world changes, including
  movie playback, address reuse and pending GPU work. Track VRAM over time.
- [x] Audit DXT atlases. The GPU already checked content once per frame, and the
  renderer already used snapshot IDs. For static DXT atlases larger than 256 KiB,
  compare the original 64 sample locations directly with a 1 KiB reference from
  the uploaded copy. This avoids the serial hash while still detecting sampled
  changes inside a live allocation. Small textures retain full checks. Dynamic
  textures retain their refresh path.
