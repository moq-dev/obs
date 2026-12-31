# [S] Guard nix dev-shell MOQ_ env exports and macOS Xcode builds

## Goal

Replace two recurring dev-shell prose traps with mechanical guards:
1. Stop `flake.nix` dev shells from exporting `MOQ_*` environment variables so the `moq` CLI (which rejects unknown `MOQ_*` variables via `unknown_env(prefix = "MOQ_")`) works inside `nix develop` and `nix develop .#demo`, and fail closed in `plugin/sh/check.sh` if a `MOQ_*` dev-shell export is reintroduced.
2. Fail fast when native macOS Xcode plugin builds (`just plugin setup`, `just plugin build`, `plugin/build.sh` for macOS) run inside `nix develop` (whose toolchain breaks Xcode), removing any need to carry macOS-nix build warnings in `AGENTS.md`.

Non-goals: renaming CMake cache variables or CLI flags (`-DMOQ_LOCAL`, `-DMOQ_FFI_DIR`, `-DMOQ_VERSION`, `-DMOQ_ARCHIVE_FILE`), breaking explicit one-off `MOQ_LOCAL=/path/to/moq` or `MOQ_FFI_DIR=...` command overrides, or replacing the pinned `moq` flake input with published `moq-cpp` archives (tracked in `/quest/m1/plugin-cpp-release-archive.md`).

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` context and dev-shell audit):
- ✅ Rename `flake.nix`'s exported plugin build environment variables from `MOQ_*` to `OBS_MOQ_*` and drop the default-shell `MOQ_LOCAL`/`MOQ_FFI_DIR` exports while keeping explicit caller-set `MOQ_LOCAL`/`MOQ_FFI_DIR` env overrides and CMake `-DMOQ_*` flags working cleanly (rejected: documenting an `env -u` / exit-shell workaround in `AGENTS.md` while leaving `nix develop` and `nix develop .#demo` broken for `moq` CLI; renaming CMake `-DMOQ_LOCAL` across `plugin/CMakeLists.txt` and `nix/obs-moq.nix`).
- ✅ Enforce the macOS Xcode-outside-`nix develop` rule mechanically in `plugin/sh/preset.sh` (or `plugin/justfile` + `plugin/build.sh`) instead of carrying prose warnings in `AGENTS.md` (rejected: repeating the macOS Xcode caveat in `AGENTS.md`).

Steps:

1. **Rename dev-shell environment exports in `flake.nix`.**
   - In `pluginShell.env` (`flake.nix`), replace the 9 `MOQ_*` exports (`MOQ_LOCAL`, `MOQ_LOCAL_PINNED`, `MOQ_FFI_DIR`, `MOQ_FFI_DIR_PINNED`, `MOQ_CPP_PREFIX`, `MOQ_CPP_UNIT_OBJ`, `MOQ_CPP_CXX`, plus Darwin `MOQ_SANITIZER_CXX`, `MOQ_SANITIZER_SYMBOLIZER`) with 7 `OBS_MOQ_*` exports:
     - `OBS_MOQ_LOCAL_PINNED`
     - `OBS_MOQ_FFI_DIR_PINNED`
     - `OBS_MOQ_CPP_PREFIX`
     - `OBS_MOQ_CPP_UNIT_OBJ`
     - `OBS_MOQ_CPP_CXX`
     - Darwin only: `OBS_MOQ_SANITIZER_CXX`, `OBS_MOQ_SANITIZER_SYMBOLIZER`
   - Do not export `MOQ_LOCAL` or `MOQ_FFI_DIR` from `flake.nix`, so `devShells.default`, `devShells.plugin`, `devShells.obs`, `legacyPackages.demo`, and `legacyPackages.plugin-local` export zero `MOQ_*` variables.

2. **Update plugin CMake and shell scripts to default from `OBS_MOQ_*` while honoring explicit `MOQ_LOCAL` / `MOQ_FFI_DIR` overrides.**
   - `plugin/cmake/moq-inputs.cmake`:
     - Default `MOQ_LOCAL` to `$ENV{MOQ_LOCAL}` when `DEFINED ENV{MOQ_LOCAL}`, otherwise `$ENV{OBS_MOQ_LOCAL_PINNED}`.
     - Default `MOQ_FFI_DIR` to `$ENV{MOQ_FFI_DIR}` when `DEFINED ENV{MOQ_FFI_DIR}`; otherwise `$ENV{OBS_MOQ_FFI_DIR_PINNED}` only when `DEFINED ENV{OBS_MOQ_LOCAL_PINNED}` and `MOQ_LOCAL STREQUAL "$ENV{OBS_MOQ_LOCAL_PINNED}"` (otherwise `""`, preventing stale pinned prebuilt FFI packages from pairing with a local `MOQ_LOCAL` checkout or `-DMOQ_LOCAL=...` override).
   - `plugin/sh/moq.sh`:
     - Resolve `local_repo=${MOQ_LOCAL-${OBS_MOQ_LOCAL_PINNED:-}}` and `ffi_dir` from `MOQ_FFI_DIR` when explicitly set, else `OBS_MOQ_FFI_DIR_PINNED` only when `$local_repo == "${OBS_MOQ_LOCAL_PINNED:-}"`.
     - Check `OBS_MOQ_CPP_PREFIX` on the pinned fast path and pass `local_repo` into `fingerprint` and `cmake`.
   - `plugin/sh/unit.sh`, `plugin/sh/test.sh`, `plugin/sh/includes.sh`:
     - Read `OBS_MOQ_SANITIZER_CXX`, `OBS_MOQ_SANITIZER_SYMBOLIZER`, `OBS_MOQ_CPP_PREFIX`, `OBS_MOQ_CPP_UNIT_OBJ`, `OBS_MOQ_CPP_CXX`, `OBS_MOQ_FFI_DIR_PINNED` (on the `$pinned` Linux shared-library path), and `OBS_MOQ_PREFIX` (between `unit.sh` and `includes.sh`).
     - Update the `test.sh` unsupported-compiler message to reference `OBS_MOQ_SANITIZER_CXX`.
   - `plugin/build.sh`:
     - Default the local checkout passed via `-DMOQ_LOCAL=` to `${MOQ_LOCAL-${OBS_MOQ_LOCAL_PINNED:-}}` so `nix develop .#obs --command just plugin package` still uses the pinned checkout while explicit `MOQ_LOCAL=/path/to/moq` and `--moq-release` (`-DMOQ_LOCAL=`) overrides continue to work identically.

3. **Fail fast when macOS Xcode plugin builds run inside `nix develop`.**
   - In `plugin/sh/preset.sh` (used by `just plugin setup` and `just plugin build`) and `plugin/build.sh` (when `KIND == macos`), detect a Nix dev shell on macOS (`IN_NIX_SHELL` set, or `DEVELOPER_DIR` / `CC` pointing into `/nix/store/`) and exit non-zero immediately with a clear one-line message directing the caller to run outside `nix develop` with Xcode.
   - Update `plugin/justfile`'s `setup` and `build` recipes to capture `preset="$(sh/preset.sh '{{ preset }}')" && cmake ... --preset "$preset" ...` so a non-zero exit from `preset.sh` aborts immediately instead of invoking `cmake --preset ""`.
   - Keep `just plugin compile`, `unit`, `test`, `asan`, and `check` unaffected (they run inside `nix develop` without Xcode).

4. **Gate both invariants mechanically in `plugin/sh/check.sh` and clean up `llms.txt`.**
   - Update the `moq-inputs.cmake` cache-refresh test matrix in `plugin/sh/check.sh` to exercise `OBS_MOQ_LOCAL_PINNED` / `OBS_MOQ_FFI_DIR_PINNED` defaults, explicit `MOQ_LOCAL` / `MOQ_FFI_DIR` overrides, explicit empty `MOQ_LOCAL=`, and `-DMOQ_LOCAL=...` switching back and forth without stale `MOQ_FFI_DIR` entries.
   - Add a check in `plugin/sh/check.sh` that fails if `flake.nix` defines any `MOQ_*` environment export, and unit-test the macOS-in-Nix guard (`IN_NIX_SHELL=impure plugin/sh/preset.sh macos` and `IN_NIX_SHELL=impure plugin/build.sh --target aarch64-apple-darwin` fail fast with the expected message).
   - Remove the obsolete workaround sentence *"Run it outside this repository's `nix develop` shell, whose `MOQ_*` variables it rejects."* from `llms.txt`.

5. **Validation.**
   - Run `just ci` (`format`, `quest-check`, `plugin-check`, `plugin-compile`, `plugin-unit`, `plugin-tsan`, `plugin-asan`, and on Linux `plugin-obs-ci`).
   - Verify `env | grep '^MOQ_'` exits 1 (zero matches) inside both `nix develop` and `nix develop .#demo`, and confirm a non-`--help` `moq` CLI invocation (e.g., `nix develop .#demo --command moq --connect http://127.0.0.1:1 --broadcast test.hang fetch catalog.json`) gets past `unknown_env(prefix = "MOQ_")` parsing rather than rejecting `MOQ_*` variables (unlike on the base shell).

Public API: none (internal dev-shell env vars and build-script guardrails only; explicit `MOQ_LOCAL` / `MOQ_FFI_DIR` and CMake `-DMOQ_*` inputs remain supported). Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - removes the pinned `moq` flake input later while keeping `MOQ_LOCAL` overrides working
- [Trim agent context, de-state VISION.md, and condense llms.txt](/quest/m0/trim-agent-context-and-docs.md) - drops the replaced prose once this guard lands
