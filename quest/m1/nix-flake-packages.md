# [S] Export declarative obs-moq and moq-ingest Nix flake packages

## Goal

Export `overlays.default` (building `obs-moq` and `moq-ingest` via `callPackage` against the consumer's own `nixpkgs` OBS/Qt/glibc) alongside `packages.moq-ingest` (Linux and macOS) and `packages.obs-moq` (Linux) from `flake.nix`, so Nix and NixOS users can install both components declaratively without ABI mismatches or manual dev-shell source builds.

Non-goals: macOS `packages.obs-moq` (macOS plugin builds require native Xcode outside Nix) or publishing non-Nix Linux tarballs (owned by [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Export `overlays.default` (providing `final.obs-moq` and `final.moq-ingest` built against the consumer's own `nixpkgs` `obs-studio`, `qt6`, `ffmpeg-headless`, and `glibc` via `callPackage`) as the primary NixOS `programs.obs-studio.plugins` path, alongside `packages.${system}.{obs-moq,moq-ingest}` for direct `nix build` / `nix run` (rejected: exporting only `packages.obs-moq` built against `quest/nixpkgs`, which breaks on NixOS channels with different `obs-studio`/`qt6`/`glibc` ABIs).

Steps:

1. **Factor reusable `callPackage`-able derivations and export `overlays.default` (`flake.nix`, `nix/`).**
   - Define `moq-ingest` (`pkgs.rustPlatform.buildRustPackage` using `./Cargo.lock` and explicit `cargoLock.outputHashes` for the pinned `moq-dev/moq` git revision, installing `$out/bin/moq-ingest`) and Linux `obs-moq` (`stdenv.mkDerivation` building `plugin/` against the passed-in `obs-studio`, `qt6.qtbase`, `ffmpeg-headless`, plus this flake's pinned `moq`, `moq-ffi-prebuilt`, and `uniffi-bindgen-cpp`, with `dontWrapQtApps = true`).
   - Install `obs-moq` into nixpkgs's standard OBS plugin layout (`$out/lib/obs-plugins/obs-moq.so` and `$out/share/obs/obs-plugins/obs-moq/`, matching `pkgs.obs-studio-plugins.*`) so `pkgs.wrapOBS { plugins = [ pkgs.obs-moq ]; }` and NixOS `programs.obs-studio.plugins = [ pkgs.obs-moq ]` load cleanly against the user's own OBS/Qt/glibc ABI.
   - Export `overlays.default` (adding `obs-moq` on Linux and `moq-ingest` on Linux/macOS to `final`) and expose `packages.${system}.moq-ingest` and Linux `packages.${system}.obs-moq` from the same derivations.

2. **Document Nix and NixOS installation (`plugin/README.md`, `ingest/README.md`).**
   - Document `overlays.default` (or `inputs.obs.inputs.nixpkgs.follows = "nixpkgs"`) with `programs.obs-studio.plugins` / `pkgs.wrapOBS` as the recommended NixOS path (warning against mixing `packages.${system}.obs-moq` with a different nixpkgs channel's `obs-studio`), plus `nix run github:moq-dev/obs#moq-ingest`.

3. **Validation.**
   - Run `nix build .#moq-ingest` and verify `./result/bin/moq-ingest --version`.
   - On Linux, run `nix build .#obs-moq` and also instantiate `overlays.default` against a `pkgs.wrapOBS { plugins = [ pkgs.obs-moq ]; }` expression to verify `$out/lib/obs-plugins/obs-moq.so` builds and resolves cleanly against nixpkgs `obs-studio` (no missing `ldd` symbols).
   - Run `just ci` (`format`, `nix-lint`, `quest-check`).

Public API: adds `overlays.default`, `packages.moq-ingest`, and Linux `packages.obs-moq` outputs to `flake.nix`. Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - will switch `packages.obs-moq` from `MOQ_LOCAL` + `MOQ_FFI_DIR` to the pinned `moq-cpp` archive once `cpp-v*` publishes
- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - will drop `ffmpeg-headless` from `packages.obs-moq`
- [Ship <2-minute cross-platform install quickstarts, troubleshooting runbook, and agent-first llms.txt](/quest/m1/install-troubleshooting-and-agent-docs.md) - cross-links Linux/Nix installation options
