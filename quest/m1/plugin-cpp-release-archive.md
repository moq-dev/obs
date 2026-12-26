# [M] Build and release obs-moq against published moq-cpp archives

## Goal

`plugin/` builds and releases `obs-moq` archives from `moq-dev/obs` against published `cpp-v*` (`moq-cpp`) release archives from `moq-dev/moq` on macOS, Windows, and (once FFmpeg is removed) Linux, removing the temporary `moq` source flake input and prebuilt `moq-ffi` workaround from `flake.nix`.

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Stage portable plugin archives flat at the archive root (`obs-moq/bin/64bit/obs-moq.{dll,so}` on Windows/Linux, `obs-moq.plugin` on macOS) with a concise end-user `INSTALL.txt` instead of wrapping inside a versioned directory with developer `plugin/README.md`, and attach native macOS `.pkg` + Windows installer packages alongside portable archives in `.github/workflows/release.yml` (rejected: keeping the versioned wrapper directory that silently breaks direct extraction into OBS's plugins folder; shipping developer build instructions in user zips).
- ✅ Split `moq-ingest` binary and GHCR container publishing out of this `cpp-v*`-blocked quest into [Ship moq-ingest releases, GHCR image, Docker Compose, systemd unit, and CloudFormation fixes](/quest/m1/ingest-release-and-deploy.md) (rejected: holding `moq-ingest` releases behind `moq-cpp` `cpp-v*` archives).

- Once `moq-dev/moq` publishes `cpp-v*` (`moq-cpp`) archives for all four targets, pin the `moq-cpp` release version and SHA-256 hashes in `moq-dev/obs` and enforce `URL_HASH "SHA256=..."` on remote `FetchContent_Declare(moq-cpp ...)` downloads in `plugin/CMakeLists.txt` (today only local `MOQ_ARCHIVE_FILE` passes `URL_HASH`).
- Drop the `moq` git source flake input and the default-path `uniffi-bindgen-cpp` render step from `flake.nix` and `plugin/sh/moq.sh`, consuming the published `moq-cpp` archive by default, while keeping `uniffi-bindgen-cpp` available so the `MOQ_LOCAL` local-checkout override continues to work for local `moq` development. Restore the `KBR` congestion control option in `plugin/src/moq-settings.cpp` once `moq-cpp` includes `CongestionControl::kbr()`.
- Preserve both `just plugin setup "" <path>` and `MOQ_LOCAL=<path>` for local builds. Build the checkout's Release FFI unless an explicit package is selected, and test switching between local and published builds in both directions without stale `MOQ_FFI_DIR` cache entries.
- Fix `plugin/build.sh` packaging UX cliffs:
  - Stage portable archives flat at the archive root (`obs-moq/bin/64bit/obs-moq.{dll,so}` on Windows/Linux, `obs-moq.plugin` on macOS) so extracting directly into OBS's plugins folder loads on the first try without silent double-nesting.
  - Bundle a concise end-user `INSTALL.txt` (exact per-OS plugin path, minimum OBS `major.minor` derived by `plugin/build.sh` from `plugin/buildspec.json`'s `obs-studio` version, **Docks → MoQ** enable step, Gatekeeper/SmartScreen note) instead of copying developer `plugin/README.md` (`nix develop .#obs` / Xcode build commands).
  - Bundle OpenH264's BSD-2-Clause license notice (`plugin/LICENSE-OPENH264`) alongside `LICENSE-OPUS`, since `moq-ffi` statically links `openh264` in shipped plugin archives.
  - Match `x86_64-linux-*|x86_64-*-linux-*` explicitly instead of aliasing all `*-linux-*` targets to `ubuntu-x86_64` (so vendorless `cc -dumpmachine` triples like `x86_64-linux-gnu` keep working while unsupported Linux architectures fail loud instead of silently building x86_64).
- Add `.github/workflows/release.yml` (triggered on `v*` tags and `workflow_dispatch` dry-runs, never on `pull_request`) to build and attach checksummed (`SHA256SUMS`) `obs-moq` packages for macOS and Windows: flat portable `.zip` archives plus a direct `pkgbuild`/`productbuild` macOS `.pkg` installer (installing `obs-moq.plugin` into `~/Library/Application Support/obs-studio/plugins`, notarized where signing secrets are configured, with explicit macOS `arm64`-only release notes) and a Windows Inno Setup `.exe` installer (installing into `C:\ProgramData\obs-studio\plugins\obs-moq`). (`@moq/obs` npm publishing stays in `release-js.yml`; `moq-ingest` releases live in `release-ingest.yml`.)
- Verify release dry-runs on macOS, Windows, and Linux and update `plugin/README.md` with install links.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: publish `cpp-v*` (`moq-cpp`) release archives for all four targets (`gh release list --repo moq-dev/moq | grep cpp-v`).

## Related

- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - adds the Linux tarball once FFmpeg linkage is removed
- [Ship moq-ingest releases, GHCR image, Docker Compose, systemd unit, and CloudFormation fixes](/quest/m1/ingest-release-and-deploy.md) - publishes `moq-ingest` binaries and GHCR images independently of `cpp-v*`
