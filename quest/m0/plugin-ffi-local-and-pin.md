# [S] Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3

## Goal

`just plugin setup "" <path>` and `MOQ_LOCAL` env-var builds link the Release FFI built from that local checkout (clearing stale CMake `MOQ_FFI_DIR` cache values in both directions, fixing `plugin/sh/moq.sh`'s `Debug`/`Release` mismatch, verifying the resolved `MOQ_FFI_DIR` in `plugin/sh/check.sh`, and verifying the linked FFI end-to-end via `plugin/sh/moq.sh` / `just plugin ci`), the dev shells bump `flake.nix`'s `moq` source, `moq-ffi`, `moq-relay`, and `moq-cli` pins past `0.22.3` to releases containing the `lite-07` group-span fix (updating `plugin/test/moq-source-test.cpp` for 0.22.5+'s drop-refused-audio-packet behavior), and [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) specifies preserving the local override.

## Plan

1. **Fix `MOQ_LOCAL` vs `MOQ_FFI_DIR` selection, cache transitions, and `moq.sh` build type (`flake.nix`, `plugin/justfile`, `plugin/CMakeLists.txt`, `plugin/sh/moq.sh`, `plugin/build.sh`).**
   - `flake.nix` exports both `MOQ_LOCAL` (pinned Nix store `moq` source) and `MOQ_FFI_DIR` (prebuilt `moq-ffi` archive). Today, overriding `MOQ_LOCAL` via `just plugin setup "" <path>` (`plugin/justfile`) or exporting `MOQ_LOCAL=<path>` (`plugin/CMakeLists.txt`, `plugin/sh/moq.sh`, `plugin/build.sh`) leaves the shell's `MOQ_FFI_DIR` set or cached in `CMakeCache.txt`, so upstream `cpp/moq/cmake/moq-ffi.cmake` still links the prebuilt Nix store FFI instead of building from the local checkout.
   - Pass `-DMOQ_FFI_DIR=` from `just plugin setup` when a local path is given, and distinguish the dev shell's pinned `MOQ_LOCAL` from a user-overridden `MOQ_LOCAL` (for example by exporting the pinned path alongside `MOQ_LOCAL` in `flake.nix` and clearing the inherited dev-shell `MOQ_FFI_DIR` in `CMakeLists.txt`, `plugin/sh/moq.sh`, and `plugin/build.sh` whenever `MOQ_LOCAL` differs from the pinned source and `MOQ_FFI_DIR` was not explicitly overridden).
   - Ensure `plugin/CMakeLists.txt` updates or clears the cached `MOQ_FFI_DIR` in `CMakeCache.txt` in both directions when reconfiguring an existing build directory (prebuilt -> local checkout and local checkout -> prebuilt).
   - Fix `plugin/sh/moq.sh:22` passing `-DCMAKE_BUILD_TYPE=Debug` while invoking `--config Release`: upstream `cpp/moq/cmake/moq-ffi.cmake:107-111` checks `CMAKE_BUILD_TYPE STREQUAL "Debug"` and builds an unoptimized Debug `moq-ffi` staticlib on local `MOQ_LOCAL` source overrides (`MOQ_FFI_DIR=""`); pass `-DCMAKE_BUILD_TYPE=Release` instead.

2. **Add CMake configure checks in `plugin/sh/check.sh`.**
   - Extend the existing CMake configure checks in `plugin/sh/check.sh` to assert the resolved `MOQ_FFI_DIR` cache value in `CMakeCache.txt` (settled before `find_package(libobs)` so it runs in the default `nix develop` shell without `obs-studio`) for both local-override and prebuilt modes, including cache-switch transitions on a reused build directory in both directions; verify actual FFI library selection end-to-end via `plugin/sh/moq.sh` / `just plugin ci`.

3. **Bump `flake.nix`'s `moq` source, `moq-ffi`, `moq-relay`, and `moq-cli` pins past 0.22.3 (`flake.nix`, `flake.lock`).**
   - `moq-ffi` 0.22.3 (pinned with `moq` rev `31f8d02d`) had `finish_group` in `rs/moq-mux/src/container/legacy/mod.rs` emit a trailing legacy timestamp marker that broke `lite-07` video group spans; upstream removed it in `moq-dev/moq` commit `6a81615048` (shipped in `0.22.5` through `0.22.9`).
   - Bump `flake.nix`'s `moq` source rev, `moqFfiVersion`, and all target hashes (`x86_64-linux`, `aarch64-linux`, `aarch64-darwin`, matching upstream `cpp/moq/FFI_SHA256.json`) to a release carrying the fix (latest compatible `0.22.x`, e.g. `0.22.9`), and advance the stale `demo` shell tool pins in `flake.nix` (`moq-relay` `0.22.2` -> `0.22.6`+, `moq-cli` `0.22.3` -> `0.22.9`+) with their matching SHA-256 hashes at the same time.

4. **Update `plugin/test/moq-source-test.cpp` for 0.22.5+ audio-packet refusal behavior.**
   - In `plugin/test/moq-source-test.cpp` (`failed audio candidate preserves playback` and `failed active audio keeps pending replacement`), the existing test comments already state that packets `moq-audio` refuses are dropped while a track failure drops/stops that track. On 0.22.3, `BAD_OPUS` happened to fail the track; in 0.22.5+, `moq-audio` drops refused packets as documented.
   - Keep coverage that refused packets (`BAD_OPUS`) are dropped without breaking playback, and trigger a real track failure for the failure assertions in both tests.

5. **Coordination note.**
   - [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) also touches `flake.nix`, `plugin/CMakeLists.txt`, `plugin/justfile`, and `plugin/test/moq-source-test.cpp` (non-blocking).

Public API: none. Wire: none.

## Closes

- [#91](https://github.com/moq-dev/obs/issues/91)

## Related

- [Prebuild moq-cpp/moq.o in Nix and parallelize plugin C++ checks and tests](/quest/m0/ci-speed/plugin-cpp-parallel.md) - also edits `flake.nix` and `plugin/sh/moq.sh` (preserving the `MOQ_LOCAL` override contract)
- [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) - bumps the companion `ingest/Cargo.toml` `moq-*` pin past the same `lite-07` bug
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - must preserve the `MOQ_LOCAL` local override when migrating to `cpp-v*` release archives
- [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) - will bump the pin further once `moq-dev/moq#11391` ships
