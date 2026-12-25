# [S] Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23

## Goal

`plugin/buildspec.json`, `flake.nix` (`libobs-headers` and locked `quest` / `nixpkgs`), and `js/src/obs.ts` (`PLUGIN_OBS`) advance together from OBS Studio `32.2.2` / `obs-deps 2026-07-15` to OBS Studio `33.0.3` / `obs-deps 2026-10-23`, removing dead `qt6.debugSymbols` metadata and re-verifying the macOS `AGL.framework` stub so `just plugin check` stays green when `quest` bumps `nixpkgs` (whose `main` already ships `obs-studio 33.0.3`).

Non-goals: dropping OBS 32 runtime compatibility unless OBS 33 headers introduce a breaking API change (document any ABI floor change in `plugin/MIGRATE.md` and `plugin/README.md` if required).

## Plan

Decided 2026-12-25 (maintainer, dependency audit):
- ✅ Plan the coordinated OBS `33.0.3` + `obs-deps 2026-10-23` bump now rather than waiting for a `quest` flake bump to break `plugin/sh/check.sh:34-42` (rejected: deferring until `quest` bumps `nixpkgs`).

Steps:

1. **Bump the three OBS version pins and `obs-deps` (`flake.nix`, `flake.lock`, `plugin/buildspec.json`, `js/src/obs.ts`).**
   - Update `flake.lock`'s `quest` input (bringing `nixpkgs` onto `obs-studio 33.0.3` so `OBS_LINKED_VERSION` matches `33.0.3`) and run `quest check --fix` if needed.
   - Update `libobs-headers` in `flake.nix` to `version = "33.0.3"` with its new `fetchzip` SRI hash.
   - Update `plugin/buildspec.json`:
     - `obs-studio`: `33.0.3` with the official `.tar.gz` (`macos`) and `.zip` (`windows-x64`) SHA-256 hashes.
     - `prebuilt` and `qt6`: `2026-10-23` with the matching official `obsproject/obs-deps` SHA-256 hashes (matching whichever macOS slice — `universal` or `arm64` — is active on `main` if [Skip redundant obs-studio rebuilds, use arm64 macOS obs-deps, and parallelize plugin/build.sh](/quest/m1/plugin-buildspec-speed.md) has landed).
     - Delete the unread `qt6.debugSymbols` block (`plugin/buildspec.json:29-31`, never referenced by `buildspec_common.cmake`).
   - Update `PLUGIN_OBS = "33.0.3"` in `js/src/obs.ts` (and any unit test fixtures referencing `32.2.2` in `js/src/obs.test.ts` if affected).

2. **Check OBS 33 API compatibility and macOS `AGL.framework` stub (`plugin/CMakeLists.txt`, `plugin/src/`).**
   - Compile and link `obs-moq` against OBS 33.0.3 (`nix develop .#obs --command just plugin ci` on Linux, native Xcode on macOS, native MSVC on Windows), fixing any deprecated/changed `libobs`, `obs-frontend-api`, or Qt6 symbols.
   - Test removing the macOS `AGL.framework` linker stub (`plugin/CMakeLists.txt:117-146`) against `obs-deps 2026-10-23` Qt6 on a current macOS SDK; delete it if Qt6 links cleanly without it, or keep it with an updated comment if `WrapOpenGL` still references `AGL`.

3. **Validation.**
   - Run `just ci --all`, `just plugin test` (TSan), and `nix develop .#obs --command just plugin ci` on Linux.
   - Verify native configure, build, and `just plugin package` on macOS and Windows against `obs-studio 33.0.3` and `obs-deps 2026-10-23`.

Public API: updates `@moq/obs`'s `PLUGIN_OBS` diagnostic string from `32.2.2` to `33.0.3`. Wire: none.

## Hosts

- macos - verifies `obs-deps 2026-10-23`, OBS 33.0.3 Xcode build, and whether the `AGL.framework` stub is still needed
- windows - verifies `obs-deps 2026-10-23` and OBS 33.0.3 MSVC build

## Related

- [Skip redundant obs-studio rebuilds, use arm64 macOS obs-deps, and parallelize plugin/build.sh](/quest/m1/plugin-buildspec-speed.md) - also edits `plugin/buildspec.json` macOS hashes
- [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md) - also edits `plugin/buildspec.json` metadata and `plugin/CMakeLists.txt`
