# [M] Build and release obs-moq against published moq-cpp archives

## Goal

`plugin/` builds and releases portable `obs-moq` archives from `moq-dev/obs` against published `cpp-v*` (`moq-cpp`) release archives from `moq-dev/moq` on macOS, Windows, and (once FFmpeg is removed) Linux, removing the temporary `moq` source flake input and prebuilt `moq-ffi` workaround from `flake.nix`.

## Plan

Decided 2026-12-26 (`quest-plan/w8-p7-prune-and-decide`, pruning `#114`):
- ✅ Ship flat portable `.zip` archives only (`obs-moq/obs-moq.dll` on Windows, `obs-moq.plugin` on macOS, plus `LICENSE`, `LICENSE-OPUS`, and `LICENSE-OPENH264`) without macOS `.pkg` / notarization, Windows Inno Setup `.exe`, `SHA256SUMS`, or generated `INSTALL.txt` ceremony (rejected: building and maintaining native installers and release provenance ceremony pre-1.0; keeping the versioned wrapper directory that breaks direct extraction into OBS's plugins folder).

- Once `moq-dev/moq` publishes `cpp-v*` (`moq-cpp`) archives for all four targets, pin the `moq-cpp` release version and SHA-256 hashes in `moq-dev/obs` and pass `URL_HASH "SHA256=..."` on remote `FetchContent_Declare(moq-cpp ...)` downloads in `plugin/CMakeLists.txt`.
- Drop the `moq` git source flake input and default-path `uniffi-bindgen-cpp` render step from `flake.nix` and `plugin/sh/moq.sh`, consuming the published `moq-cpp` archive by default while keeping `just plugin setup "" <path>` and `MOQ_LOCAL=<path>` working cleanly without stale `MOQ_FFI_DIR` cache entries. Restore `KBR` in `plugin/src/moq-settings.cpp` if `moq-settings.cpp` still exists and `moq-cpp` includes `CongestionControl::kbr()`.
- Clean up `plugin/build.sh`:
  - Stage portable archives flat at the archive root (`obs-moq/obs-moq.{dll,so}` on Windows/Linux in OBS 33's non-legacy layout, `obs-moq.plugin` on macOS) so extracting directly into OBS's plugins folder works on the first try.
  - Bundle OpenH264's BSD-2-Clause notice (`plugin/LICENSE-OPENH264`) alongside `LICENSE` and `LICENSE-OPUS`, and stop copying developer `plugin/README.md` into release archives.
  - Keep `plugin/build.sh`'s `*-linux-*` matching working for both `x86_64` and `aarch64` local Linux builds (per `plugin/README.md`).
- Add `.github/workflows/release.yml` (triggered on `v*` tags and `workflow_dispatch` dry-runs, never on `pull_request`) to build and attach portable `obs-moq` `.zip` archives for macOS (`arm64`) and Windows (`x64`). (`@moq/obs` npm publishing stays in `release-js.yml`.)
- Verify release dry-runs on macOS, Windows, and Linux and update `plugin/README.md` with release links and flat-archive extract instructions (rewriting install step 3 to drop the old versioned top-level folder).

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: publish `cpp-v*` (`moq-cpp`) release archives for all four targets (`gh release list --repo moq-dev/moq | grep cpp-v`).

## Required

- [Package and install obs-moq in OBS 33's non-legacy plugin layout](/quest/m1/obs-33-plugin-layout.md) - switches `plugin/build.sh` and CMake install paths to OBS 33's `obs-moq/obs-moq.{dll,so}` layout (and requires the OBS 33 pin bump)

## Related

- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - adds the Linux tarball once FFmpeg linkage is removed
