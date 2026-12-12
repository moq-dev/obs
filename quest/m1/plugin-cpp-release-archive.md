# [M] Build and release obs-moq against published moq-cpp archives

## Goal

`plugin/` builds and releases `obs-moq` archives from `moq-dev/obs` against published `cpp-v*` (`moq-cpp`) release archives from `moq-dev/moq` on macOS, Windows, and (once FFmpeg is removed) Linux, removing the temporary `moq` source flake input and prebuilt `moq-ffi` workaround from `flake.nix`.

## Plan

- Once `moq-dev/moq` publishes `cpp-v*` (`moq-cpp`) archives for all four targets, pin the `moq-cpp` release version and SHA-256 hashes in `moq-dev/obs`.
- Drop the `moq` git source flake input and `uniffi-bindgen-cpp` render step from `flake.nix` and `plugin/sh/moq.sh`, consuming the published `moq-cpp` archive directly, and restore the `KBR` congestion control option in `plugin/src/moq-settings.cpp` once `moq-cpp` includes `CongestionControl::kbr()`.
- Add `.github/workflows/release.yml` (triggered on `v*` tags and `workflow_dispatch` dry-runs, never on `pull_request`) to build and attach signed/checksummed `obs-moq` archives for macOS and Windows, plus `moq-ingest` release binaries (`@moq/obs` npm publishing is decoupled into its own `release-js.yml` workflow).
- Verify release dry-runs on macOS, Windows, and Linux and update `plugin/README.md` with install links.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: publish `cpp-v*` (`moq-cpp`) release archives for all four targets (`gh release list --repo moq-dev/moq | grep cpp-v`).

## Related

- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - adds the Linux tarball once FFmpeg linkage is removed
- [Add @moq/obs npm packaging and release workflow](/quest/m1/js-release-workflow.md) - handles `@moq/obs` npm releases independently of `moq-cpp` archives
