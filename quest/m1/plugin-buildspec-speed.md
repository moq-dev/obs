# [S] Skip redundant obs-studio rebuilds, use arm64 macOS obs-deps, and parallelize plugin/build.sh

## Goal

Cut macOS and Windows OBS plugin configure and build times by ~2x–4x on warm `.deps` and ~2x on cold builds (ready before `.github/workflows/release.yml` ships) by skipping `obs-studio` rebuilds when `buildspec.json` hashes and installed `libobs` match, building only `Release` `libobs`/`obs-frontend-api` by default, switching macOS `obs-deps` from `universal` to `arm64`, and parallelizing `plugin/build.sh`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Include cross-platform CMake/buildspec optimizations as an independent `m1` quest alongside `ingest/Dockerfile` caching (rejected: deferring both).

Steps:

1. **Skip cached `obs-studio` rebuilds and default to Release-only `libobs` (`plugin/cmake/common/buildspec_common.cmake`).**
   - Extend the hash-match skip check (`buildspec_common.cmake:152-160`, currently restricted to `prebuilt` and `qt6`) to `obs-studio`: when `.dependency_obs-studio_${arch}.sha256` matches `hash` AND the installed `libobs` / `obs-frontend-api` development outputs already exist under `${dependencies_dir}`, skip extraction AND gate `_setup_obs_studio()` (`buildspec_common.cmake:225`, currently unconditional) so it is skipped too, while STILL appending `${dependencies_dir}` to `CMAKE_PREFIX_PATH` before `continue()` (since a restored `.deps` with a fresh build directory has no cached `CMAKE_PREFIX_PATH` yet).
   - Add an `OBS_DEPS_BUILD_DEBUG` CMake option defaulting to `OFF` and guard the `Debug` `--build` (`buildspec_common.cmake:77-84`) and `Debug` `--install` (`buildspec_common.cmake:97-105`) calls behind `if(OBS_DEPS_BUILD_DEBUG)` (and fix the `"Reelase"` typo on line 94). All presets build `RelWithDebInfo`/`Release`, so skipping the unused `Debug` `obs-studio` pass roughly halves cold `_setup_obs_studio()` compile time.

2. **Switch macOS `obs-deps` from `universal` to `arm64` (`plugin/cmake/macos/buildspec.cmake`, `plugin/buildspec.json`).**
   - Change `set(arch universal)` (`plugin/cmake/macos/buildspec.cmake:9`) to `set(arch arm64)`, matching `plugin/CMakePresets.json:38` (`CMAKE_OSX_ARCHITECTURES: "arm64"`) and `buildspec_common.cmake:59`.
   - Update `prebuilt.hashes.macos` and `qt6.hashes.macos` in `plugin/buildspec.json` to the official `obsproject/obs-deps` `arm64` tarball SHA-256 hashes matching whichever `obs-deps` version is currently pinned in `plugin/buildspec.json` (e.g. `2026-07-15` or `2026-10-23` if [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md) has landed; cutting download and extraction by ~46%, e.g. 45 MB vs 83 MB on `2026-07-15`).

3. **Parallelize CMake builds in `plugin/build.sh`.**
   - Add `--parallel` to `cmake --build --preset "$PRESET"` (`plugin/build.sh:137`) so Xcode and MSBuild use all available cores during release packaging.

4. **Coordination note.**
   - [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md) plans to delete `plugin/cmake/common/ccache.cmake` and `plugin/cmake/macos/resources/ccache-launcher-{c,cxx}.in` and collapse `plugin/cmake/` down to minimal `buildspec` fetching + `CMakeLists.txt` while updating `plugin/buildspec.json` metadata. Do not edit `ccache-launcher-{c,cxx}.in` here, and apply the `buildspec` skip/Release-only/arm64 changes against whichever `buildspec` helper layout is on `main` when claimed.

5. **Validation.**
   - Run `just ci` (`plugin-check` and `gersemi --check`).
   - Verify native configure and build on macOS (`cmake --preset macos` / `just plugin package`) and Windows (`cmake --preset windows-x64`), testing all three scenarios: cold `.deps`, warm `.deps` re-configure, and warm `.deps` with a deleted `build_*` directory (confirming `${dependencies_dir}` reaches `CMAKE_PREFIX_PATH`, `_setup_obs_studio()` is skipped, and Release-only `libobs`/`obs-frontend-api` satisfies `RelWithDebInfo` linking).

Public API: none. Wire: none.

## Hosts

- macos - verifies `arm64` `obs-deps` download, warm `.deps` skip, and Release-only `libobs` Xcode build
- windows - verifies warm `.deps` skip and Release-only `libobs` MSVC build

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - upcoming `.github/workflows/release.yml` should cache `plugin/.deps` keyed on `plugin/buildspec.json` to realize the warm-cache skip
