# [M] Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata

## Goal

`plugin/cmake/` and `plugin/CMakeLists.txt` drop all unused `obs-plugintemplate` installer, CPack, ccache, Xcode ObjC/Swift, in-tree OBS, CI-preset, and empty-locale boilerplate (~2,300 LoC removed), collapsing to minimal `buildspec` dependency fetching plus `CMakeLists.txt` while keeping macOS, Windows, and Linux plugin builds working and updating `plugin/buildspec.json` metadata to `moq.dev` / `dev.moq.obs-moq`.

Non-goals: removing `plugin/cmake/common/FindFFmpeg.cmake` (owned by [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md)) or `plugin/sh/moq.sh` (owned by [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md)).

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Collapse `plugin/cmake/` to minimal `buildspec` + `CMakeLists.txt` (preserving macOS notarization/rpath flags) and update `plugin/buildspec.json` metadata to `moq.dev` / `dev.moq.obs-moq` (rejected: keeping `dev.montevideotech.obs-moq` bundleId; deleting only strictly unused files while preserving `obs-plugintemplate` layout).

Steps:
- Delete unused template files:
  - `plugin/cmake/macos/resources/installer-macos.pkgproj.in` (unreferenced 920-line Packages.app XML).
  - `plugin/cmake/macos/resources/create-package.cmake.in` and `plugin/cmake/macos/resources/distribution.in` (`.pkg` install hooks never invoked by `plugin/build.sh`).
  - `plugin/cmake/common/helpers_common.cmake` (`check_uuid` and nonexistent `plugin-support.c.in`), `plugin/cmake/common/buildnumber.cmake` (mutates tracked tree and checks `GITLAB_RUN_ID`), `plugin/cmake/common/ccache.cmake`, and `plugin/cmake/macos/resources/ccache-launcher-{c,cxx}.in`.
  - `plugin/cmake/macos/xcode.cmake` Swift 5.0, ObjC ARC/`msg_send`, and duplicated clang warning boilerplate, carrying forward only the real macOS signing/notarization/rpath Xcode attributes (`CODESIGN_STYLE`, `CODE_SIGN_IDENTITY`, `DEVELOPMENT_TEAM`, `ENABLE_HARDENED_RUNTIME`, `OTHER_CODE_SIGN_FLAGS="--timestamp"`, `CODE_SIGN_INJECT_BASE_ENTITLEMENTS=NO`, `LD_RUNPATH_SEARCH_PATHS="@executable_path/../Frameworks"`, and bundle metadata using `${PLUGIN_VERSION}`).
  - Unused CPack `DEB`/`TXZ` config and OBS <28 `FindLibObs` macro-override shim in `plugin/cmake/linux/defaults.cmake` (plugin pins OBS 32.2.2).
- Fold the remaining compiler/target rules directly into `plugin/CMakeLists.txt` and keep only the `obs-deps` download helper (`buildspec` fetching for macOS/Windows) and `plugin/cmake/windows/resources/resource.rc.in` under `plugin/cmake/`.
- Remove the dead `BUILD_PLUGIN=OFF` branch in `plugin/CMakeLists.txt` (calls undefined `set_target_properties_obs`) and drop redundant `*-ci` presets in `plugin/CMakePresets.json` (plus the `ci` variant in `plugin/sh/preset.sh` and `plugin/justfile`), keeping warnings-as-errors enabled by default.
- Drop `OBS_MODULE_USE_DEFAULT_LOCALE("obs-moq", "en-US")` (`plugin/src/obs-moq.cpp`), the empty 0-byte `plugin/data/locale/en-US.ini`, the locale stubs in `plugin/test/obs-moq-test.cpp`, and empty `data/` staging in `plugin/build.sh` (nothing calls `obs_module_text`).
- Update `plugin/buildspec.json` (`author`, `website`, `email`, and `platformConfig.macos.bundleId` to `dev.moq.obs-moq`).
- Validate with `just ci`, `nix develop .#obs --command just plugin ci`, and `gersemi --check` (updating `plugin/sh/check.sh` if `cmake/` shrinks). Verify macOS Xcode / Windows MSVC configure behavior where available or note platform checks.

Public API: none. Wire: none.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - removes `FindFFmpeg.cmake` separately
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - removes `plugin/sh/moq.sh` once `cpp-v*` archives publish
