# [M] Build and release obs-moq against published moq-cpp archives

## Goal

`plugin/` builds and releases `obs-moq` archives from `moq-dev/obs` against published `cpp-v*` (`moq-cpp`) release archives from `moq-dev/moq` on macOS, Windows, and (once FFmpeg is removed) Linux, removing the temporary `moq` source flake input and prebuilt `moq-ffi` workaround from `flake.nix`.

## Plan

- Once `moq-dev/moq` publishes `cpp-v*` (`moq-cpp`) archives for all four targets, pin the `moq-cpp` release version and SHA-256 hashes in `moq-dev/obs` and enforce `URL_HASH "SHA256=..."` on remote `FetchContent_Declare(moq-cpp ...)` downloads in `plugin/CMakeLists.txt` (today only local `MOQ_ARCHIVE_FILE` passes `URL_HASH`).
- Drop the `moq` git source flake input and the default-path `uniffi-bindgen-cpp` render step from `flake.nix` and `plugin/sh/moq.sh`, consuming the published `moq-cpp` archive by default, while keeping `uniffi-bindgen-cpp` available so the `MOQ_LOCAL` local-checkout override continues to work for local `moq` development. Restore the `KBR` congestion control option in `plugin/src/moq-settings.cpp` once `moq-cpp` includes `CongestionControl::kbr()`.
- Add `.github/workflows/release.yml` (triggered on `v*` tags and `workflow_dispatch` dry-runs, never on `pull_request`) to build and attach signed/checksummed `obs-moq` archives (with SHA-256 checksums, notarized macOS `.pkg` / bundle where signing secrets are configured, and explicit macOS `arm64`-only release notes) for macOS and Windows, plus `moq-ingest` release binaries (`@moq/obs` npm publishing is decoupled into its own `release-js.yml` workflow).
- Bundle OpenH264's BSD-2-Clause license notice (`plugin/LICENSE-OPENH264`) in `plugin/build.sh` alongside `LICENSE-OPUS`, since `moq-ffi` statically links `openh264` in shipped plugin archives.
- Fix `plugin/build.sh` matching all `*-linux-*` targets to `ubuntu-x86_64` (match `x86_64-linux-*|x86_64-*-linux-*` explicitly so vendorless `cc -dumpmachine` triples like `x86_64-linux-gnu` keep working, and either add an `aarch64` Linux preset or reject unsupported Linux architectures instead of silently building x86_64).
- Verify release dry-runs on macOS, Windows, and Linux and update `plugin/README.md` with install links.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: publish `cpp-v*` (`moq-cpp`) release archives for all four targets (`gh release list --repo moq-dev/moq | grep cpp-v`).

## Related

- [Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3](/quest/m0/plugin-ffi-local-and-pin.md) - establishes the `MOQ_LOCAL` local-override and `MOQ_FFI_DIR` cache-clearing contract that this archive migration must preserve
- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - adds the Linux tarball once FFmpeg linkage is removed
