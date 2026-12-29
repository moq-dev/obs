# [S] Drop duplicate nixpkgs Rust toolchain from plugin shells and slim format devShell

## Goal

Remove the duplicate nixpkgs `rustc`/`cargo` toolchain from `devShells.default` and `devShells.plugin`, eliminate the duplicate 44 MB copy of `libmoq_ffi.a` in `moq-cpp-prefix`, and shrink `devShells.format` so Nix shell evaluation, cache transfer, and disk footprint drop across every agent worktree and CI run.

Non-goals: dropping the `moq` git flake input or `moq-ffi-prebuilt` before upstream `cpp-v*` releases ship (tracked in `/quest/m1/plugin-cpp-release-archive.md`), or changing `kixel-ai/quest`'s reusable `nix-cache-publish.yml` runner matrix.

## Plan

Measured baseline (`nix-cache` run `52065160648` and `/nix/store` inspection):
- `nix/moq-deps.nix` wraps `${pkgs.cargo}/bin/cargo` inside `bindgen` and `flake.nix` includes `bindgen` in `pluginShell.packages` (inherited by `devShells.default` and `devShells.plugin`). This pulls nixpkgs `rustc-wrapper-1.99.1` and `cargo-1.99.1` into the shell closure **on top of** `rust-toolchain.toml`'s `1.98.1`.
- `plugin/sh/moq.sh` checks `command -v flock` and `command -v uniffi-bindgen-cpp` *before* its pinned `MOQ_CPP_PREFIX` fast path (`exit 0`), forcing `bindgen` onto `PATH` even when `moq-cpp-prefix` is already prebuilt in Nix.
- `moq-cpp-prefix` (45 MB) installs a second full copy of `libmoq_ffi.a` (44 MB) alongside `moq-ffi-prebuilt` (70 MB: 44 MB `.a` + 25 MB `.dylib`/`.so`).
- `devShells.format` uses `inputsFrom = [ lint js rust ]`, dragging the full `rust` devShell (`rustc`, `clippy`, `rust-src`, `rust-analyzer`, `cargo-nextest`, `cargo-deny`, `cargo-shear`, `cargo-sort`) into `[tests.format]` on every PR.

Steps:

1. **Move `flock` and `uniffi-bindgen-cpp` checks below the pinned fast path in `plugin/sh/moq.sh`.**
   - Return `$MOQ_CPP_PREFIX` immediately when `MOQ_LOCAL == MOQ_LOCAL_PINNED` and `MOQ_FFI_DIR == MOQ_FFI_DIR_PINNED`, requiring `flock` and `uniffi-bindgen-cpp` only on the local-override fallback build path.
   - Update `plugin/sh/moq.sh`'s missing-`uniffi-bindgen-cpp` error message (and `docs/troubleshooting.md` / `llms.txt` if they reference it) to direct `MOQ_LOCAL` overrides to `nix develop .#plugin-local`.

2. **Remove `bindgen` from `pluginShell.packages` in `flake.nix` while keeping `.#obs` and cross-platform `MOQ_LOCAL` overrides working.**
   - Keep `bindgen` in `moq-cpp-prefix`'s and `nix/obs-moq.nix`'s `nativeBuildInputs`.
   - Expose a cross-platform opt-in `legacyPackages.plugin-local` shell (on both Linux and macOS, overriding `devShells.default` to add `bindgen`) for local `MOQ_LOCAL` overrides, and add `bindgen` explicitly to Linux's `legacyPackages.obs` alongside `pkgs.obs-studio` (since `plugin/CMakeLists.txt` runs `add_subdirectory("${MOQ_LOCAL}/cpp/moq" moq-cpp)` and requires `uniffi-bindgen-cpp` during `nix develop .#obs` plugin builds).
   - Verify `rustc-wrapper` / `pkgs.cargo` disappear from `devShells.plugin` and `devShells.default` closures.

3. **Avoid copying 44 MB `libmoq_ffi.a` into `moq-cpp-prefix`.**
   - In `flake.nix`'s `moq-cpp-prefix` `postInstall`, replace `$out/lib/libmoq_ffi.a` with a symlink to `${moq-ffi-prebuilt}/lib/libmoq_ffi.a` (preserving `moq-cpp.pc` and CMake target paths).

4. **Slim `devShells.format` in `flake.nix`.**
   - Replace `inputsFrom = [ lint js rust ]` with the minimal formatter package set (`nixfmt`, `shfmt`, `taplo`, `biome`, plus minimal `rustfmt`/`cargo` or `rust`'s formatter component without `clippy`/`rust-analyzer`/`rust-src`/`cargo-nextest`/`cargo-deny`), keeping `quest.toml`'s `[tests.format]` command working identically.

5. **Validation.**
   - Compare `nix path-info -Sh` closure sizes before/after for `devShells.default`, `devShells.plugin`, and `devShells.format`, and run `just ci --all`.
   - Run `nix develop .#plugin-local --command env MOQ_LOCAL=<local-moq-checkout> just plugin unit` to verify the cross-platform `MOQ_LOCAL` override path works cleanly, and verify running it from the default shell fails with the updated `.#plugin-local` hint.
   - On Linux, run `nix develop .#obs --command just plugin ci` to verify the full CMake plugin build still configures, links, and passes dock tests with `bindgen` moved to `.#obs`.

Public API: none. Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - retires `moq-ffi-prebuilt`, `moq-cpp-prefix`, and `bindgen` once `cpp-v*` releases ship
- [Bound plugin check concurrency, switch unit tests to dynamic moq-ffi, and shard serial relay suites](/quest/m0/ci-efficiency/plugin-unit-speed-and-workers.md) - complementary `plugin-unit` speedup
