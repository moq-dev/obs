# [S] Bump uniffi-bindgen-cpp to .9 and delete plugin/cmake/patch-moq-bindings.cmake

## Goal

Bump `uniffi-bindgen-cpp` in `nix/moq-deps.nix` from `0.11.0-kixelated.8+v0.32.2` to `0.11.0-kixelated.9+v0.32.2` (which landed bulk-copy `FfiConverterBytes` for [moq-dev/moq#14504](https://github.com/moq-dev/moq/issues/14504)) and delete the temporary 95-line `plugin/cmake/patch-moq-bindings.cmake` monkey-patch and every Nix/CMake/shell hook that invokes it.

Non-goals: removing the 5-line `libobs_VERSION VERSION_LESS "33.0.0"` Nix overlay install-dir guard in `plugin/CMakeLists.txt`, bumping `moq-ffi-prebuilt` beyond `0.22.11`, or waiting on published `cpp-v*` release archives.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Bump `uniffi-bindgen-cpp` to `v0.11.0-kixelated.9+v0.32.2` and delete `plugin/cmake/patch-moq-bindings.cmake` now while keeping the 5-line Nix overlay pre-OBS-33 install-dir guard (rejected: also deleting the Nix overlay OBS<33 guard; keeping the local bindings patch until `cpp-v*` archives ship).

Steps:

1. **Bump `uniffi-bindgen-cpp` and remove wrapper patching (`nix/moq-deps.nix`).**
   - Update `uniffi-bindgen-cpp` in `nix/moq-deps.nix` to `version = "0.11.0-kixelated.9+v0.32.2"` with its updated source `hash` and `cargoHash`.
   - Remove the post-generation `cmake -DBINDINGS=... -P patch-moq-bindings.cmake` step from the `bindgen` wrapper script in `nix/moq-deps.nix` (keeping the offline `CARGO` metadata shim).

2. **Delete `plugin/cmake/patch-moq-bindings.cmake` and guard native builds against older generators (`flake.nix`, `quest.toml`, `plugin/CMakeLists.txt`, `plugin/sh/moq.sh`, `plugin/README.md`).**
   - Delete `plugin/cmake/patch-moq-bindings.cmake`.
   - Remove its invocation from `flake.nix` (`moq-cpp-prefix` `postInstall`), its entry from `[repo] shell` in `quest.toml`, the `obs-moq-bindings` patching target + `patched` include shadowing from `plugin/CMakeLists.txt`, and its `sha256sum` + post-install patch call from `plugin/sh/moq.sh`.
   - Guard native macOS/Windows source builds so a hand-installed `.8` generator cannot silently reintroduce the per-byte `FfiConverterBytes` loop: state the minimum `v0.11.0-kixelated.9+v0.32.2` tag explicitly in `plugin/README.md`, and fail closed in `plugin/CMakeLists.txt` during local builds if `uniffi-bindgen-cpp` is older than `0.11.0-kixelated.9` (or if generated `moq.cpp` lacks the bulk-copy converter).
   - Leave `plugin/CMakeLists.txt`'s `libobs_VERSION VERSION_LESS "33.0.0"` install-dir branch untouched.

3. **Keep bulk-copy tests verifying the bumped generator (`plugin/test/moq-ffi-bytes-test.cpp`).**
   - Keep `plugin/test/moq-ffi-bytes-test.cpp` in `plugin/sh/unit.sh` (updating any comment that references the deleted CMake patch) so negative-length, truncated-buffer, oversized-buffer, and bulk round-trip invariants stay tested against the generated `FfiConverterBytes`.

4. **Validation.**
   - Run `just ci`, `just plugin test` (TSan), and on Linux `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - retires `nix/moq-deps.nix`'s bindgen default path once `cpp-v*` ships, and no longer needs `patch-moq-bindings.cmake` when consuming release archives
