# [M] Build and release obs-moq against published moq-cpp archives

## Goal

`plugin/` builds and releases portable `obs-moq` archives from `moq-dev/obs` against published `cpp-v*` (`moq-cpp`) release archives from `moq-dev/moq` on macOS, Windows, and Linux, removing the temporary `moq` source flake input and prebuilt `moq-ffi` workaround from `flake.nix`.

Non-goals: flat archive staging, third-party notice bundling, and Linux target-triple cleanup in `plugin/build.sh` (split into `/quest/m1/plugin-flat-archive-staging.md` so it lands immediately without waiting on `cpp-v*`), or macOS `.pkg`/notarization and Windows Authenticode signing (tracked in `/quest/m2/plugin-signing.md`).

## Plan

Decided 2026-12-26 (`quest-plan/w8-p7-prune-and-decide`, pruning `#114`):
- ✅ Ship flat portable `.zip` archives only (`obs-moq/obs-moq.dll` on Windows, `obs-moq.plugin` on macOS, plus `LICENSE` and required third-party notices: `LICENSE-OPUS`, `LICENSE-IJG`, and `LICENSE-OPENH264`) without macOS `.pkg` / notarization, Windows Inno Setup `.exe`, `SHA256SUMS`, or generated `INSTALL.txt` ceremony (rejected: building and maintaining native installers and release provenance ceremony pre-1.0; keeping the versioned wrapper directory that breaks direct extraction into OBS's plugins folder).

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Split the unblocked `plugin/build.sh` flat-archive staging, required third-party notice bundling (`LICENSE-OPUS`, `LICENSE-IJG`, `LICENSE-OPENH264`), and Linux target-triple fix into `/quest/m1/plugin-flat-archive-staging.md` while keeping `.github/workflows/release.yml` and the `flake.nix` pin swap here waiting on `cpp-v*`; drop the stale "(once FFmpeg is removed)" wording (rejected: unblocking `release.yml` with temporary CI `uniffi-bindgen-cpp` plumbing; keeping flat-archive cleanup blocked on `cpp-v*`).

- Once `moq-dev/moq` publishes `cpp-v*` (`moq-cpp`) archives for all four targets, pin the `moq-cpp` release version and SHA-256 hashes in `moq-dev/obs` and pass `URL_HASH "SHA256=..."` on remote `FetchContent_Declare(moq-cpp ...)` downloads in `plugin/CMakeLists.txt`.
- Drop the `moq` git source flake input and default-path `uniffi-bindgen-cpp` render step from `flake.nix` and `plugin/sh/moq.sh`, consuming the published `moq-cpp` archive by default while keeping `just plugin setup "" <path>` and `MOQ_LOCAL=<path>` working cleanly without stale `MOQ_FFI_DIR` cache entries.
- Add `.github/workflows/release.yml` (triggered on `v*` tags and `workflow_dispatch` dry-runs, never on `pull_request`; register it under `High` in `RISK.md`) to build and attach portable `obs-moq` `.zip` archives for macOS (`arm64`) and Windows (`x64`). (`@moq/obs` npm publishing stays in `release-js.yml`.)
- Verify release dry-runs on macOS, Windows, and Linux (confirming every third-party notice from the `moq-cpp` archive — `LICENSE-OPUS`, `LICENSE-IJG`, `LICENSE-OPENH264` — is staged at archive root) and update `plugin/README.md` and `llms.txt` with release links once the first `v*` release publishes.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: publish `cpp-v*` (`moq-cpp`) release archives for all four targets (`gh release list --repo moq-dev/moq | grep cpp-v`).

## Required

- [Clean up obs-moq flat archive staging and Linux target matching](/quest/m1/plugin-flat-archive-staging.md) - ensures `plugin/build.sh` stages flat archives with required third-party notices and clean Linux target matching before the first `v*` release publishes

## Related

- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/plugin-linux-bundle.md) - adds the Linux tarball matrix row to `.github/workflows/release.yml`
