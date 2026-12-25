# [S] Deduplicate libobs unit-test stubs into one shared header

## Goal

Consolidate the seven incompatible copies of `struct obs_data` and `extern "C"` `libobs` stubs across `plugin/test/*-test.cpp` into one shared `plugin/test/obs-stub.h` (~580 LoC removed net) and combine the pure-header micro-tests in `plugin/sh/unit.sh` into one compiled binary, without touching FFmpeg stubs owned by [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md).

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Include the `libobs` test-stub deduplication alongside the CMake and dead-code cleanups (rejected: skipping test-stub refactor).

Steps:
- Add `plugin/test/obs-stub.h` providing a single map-backed `struct obs_data` (strings, ints, bools, and defaults, supporting `obs_data_has_user_value`, `obs_data_create`, `obs_data_release`, `obs_data_erase`, getters/setters) plus shared `blog`, `bmalloc`/`brealloc`/`bfree`/`bmemdup` allocation tracking, and `obs_properties_*` no-op stubs.
- Migrate `moq-output-test.cpp`, `moq-source-test.cpp`, `moq-settings-test.cpp` (if still present), `moq-audio-encoder-test.cpp`, `moq-encoder-rate-test.cpp`, `moq-encoder-latency-test.cpp`, and `obs-moq-test.cpp` to `#include "obs-stub.h"`, keeping only test-specific hooks (such as `obs_output_signal_stop` capture or `obs_source_output_video` recording) local to each test file.
- Keep `moq-source-test.cpp`'s FFmpeg stubs untouched so this quest stays parallel and conflict-light with [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md).
- Collapse the pure-header test binaries in `plugin/sh/unit.sh` into a single test binary (or single TU list) so `just plugin unit` and `just plugin test` compile fewer redundant clang++ invocations.
- Validate with `just ci` and `just plugin test` (TSan).

Public API: none. Wire: none.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - removes FFmpeg stubs in `moq-source-test.cpp`
- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - removes dock-only test binaries
- [Replace 21-knob MoQSettings DSL and MoQAdvancedDialog with 3 direct service properties](/quest/m1/simplify/slim-moq-settings.md) - removes `moq-settings-test.cpp`
