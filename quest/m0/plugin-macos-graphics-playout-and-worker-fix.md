# [M] Fix macOS MoQ Source playout re-anchoring and gate MOQ_OBS_GRAPHICS tests

## Goal

Fix two concrete bugs in `obs-moq`'s source/worker layer and close the CI blind spot where `plugin/src/moq-source.cpp`'s ~90 lines of `#ifdef MOQ_OBS_GRAPHICS` macOS rendering, scheduling, and playout code are never compiled or tested by `just ci`:
1. Fix the A/V playout re-anchoring desync in `moq_source_output_video` (`plugin/src/moq-source.cpp`, `plugin/src/moq-video-mac.h`) where a late or jumping video frame re-anchors the shared `ctx->playout` clock while audio is continuously playing, abruptly shifting subsequent audio `wall_pts()` by > 2 s and causing A/V desync or libobs `MAX_TS_VAR` audio drops.
2. Fix `MoQWorker::Stop()` and `MoQWorker::WakeAt()` (`plugin/src/moq-worker.h`) so `Stop()` clears `state->alarm` outside the lock and `WakeAt()` ignores alarms after `Stop()`, preventing retained captures if an `Executor` copy outlives the worker.
3. Compile and unit-test `plugin/src/moq-source.cpp` with `-DMOQ_OBS_GRAPHICS` in `plugin/sh/compile.sh` and `plugin/sh/unit.sh` (`plain`, `tsan`, `asan`) using portable stubs for `MoQConvertVideo`/`MoQVideoTexture`/`os_gettime_ns`, so the graphics render/scheduling/blanking/fallback/pause-when-hidden paths run under TSan and ASan on every platform.

Non-goals: rewriting `moq-source.cpp`'s catalog ranking or audio overlap trimming (tracked for deletion once `MoqWatchPlayer` ships in `/quest/m1/simplify/source-selection-upstream.md`), or adding Windows/Linux GPU zero-copy decode.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Gate `-DMOQ_OBS_GRAPHICS` testing of `moq-source.cpp` portably across Linux and macOS (stubbing CoreVideo/Metal conversion and OBS graphics calls in the unit harness while keeping `moq-video-mac-test.cpp` exercising real CoreVideo/CoreImage on macOS) so Linux TSan/ASan/UBSan verify every graphics-path lock and scheduling edge (rejected: testing `MOQ_OBS_GRAPHICS` only in manual macOS Xcode builds, which leaves it unverified by `just ci`).
- ✅ Keep `MoQPlayout` anchoring decoupled from video-only late/out-of-bounds resync when audio is active, re-anchoring the shared wall clock only on real timeline discontinuities (`moq_source_pts`), so late or jumping video frames never perturb active audio timestamps (rejected: letting `moq_source_output_video` unconditionally overwrite the shared audio+video anchor).

Steps:

1. **Fix `MoQWorker::Stop()` and `WakeAt()` (`plugin/src/moq-worker.h`).**
   - In `Stop()`, move `state->alarm` out under `state->mutex` alongside `state->tasks` and destroy it after unlocking.
   - In `WakeAt()`, return without storing `alarm` when `!state->accepting`.
   - Add a unit test proving `Stop()` releases captured `std::shared_ptr` state in `alarm` even when an `Executor` copy remains alive, and that `WakeAt()` after `Stop()` drops the task immediately.

2. **Fix `MoQPlayout` re-anchoring while audio is active (`plugin/src/moq-video-mac.h`, `plugin/src/moq-source.cpp`).**
   - Separate the macOS video-presentation clock adjustment from the shared audio wall-clock anchor so an out-of-bounds video frame (`> kObsTimestampVariance`) displays/resyncs video without retroactively shifting `playout.wall_pts()` for an active audio stream.
   - Ensure `moq_source_pts` remains the single place that establishes or resets the shared A/V anchor on true timeline discontinuities, and verify video-first, audio-first, video-stall-with-continuous-audio, video-jump-with-continuous-audio, and video-blanking-while-audio-plays cases.

3. **Gate `-DMOQ_OBS_GRAPHICS` compilation and unit/sanitizer tests (`plugin/src/moq-video-mac.h`, `plugin/test/`, `plugin/sh/compile.sh`, `plugin/sh/unit.sh`).**
   - Isolate the Apple-only `CVPixelBufferRef` field/signature in `moq-video-mac.h` behind `#ifdef __APPLE__` (or a clean platform typedef in the test stub) so `moq-source.cpp` compiles cleanly with `-DMOQ_OBS_GRAPHICS` on both Linux and macOS.
   - Add a `moq-source-graphics-test` target (or `-DMOQ_OBS_GRAPHICS` build of `moq-source-test.cpp` / dedicated graphics test suite) run by `plugin/sh/compile.sh` and `plugin/sh/unit.sh` (`plain`, `tsan`, `asan`), testing:
     - `moq_source_render`, `moq_source_width`, `moq_source_height`, and `picture_generation` stale-upload suppression across blanks/reconnects;
     - `track->waiting` / `track->due` future-frame scheduling in `moq_source_arm` and clean cancellation on `pause_when_hidden` / `moq_source_hide` / destroy;
     - GPU-to-CPU fallback attribution and properties refresh;
     - A/V playout monotonicity across video stalls and jumps with active audio.

4. **Validation.**
   - Run `just ci` (`plugin-check`, `plugin-compile`, `plugin-unit`, `plugin-tsan`, `plugin-asan`, and on Linux `plugin-obs-ci`).

Public API: none. Wire: none.

## Related

- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - removes catalog ranking/trimming later while keeping the OBS-specific graphics/playout layer owned here
