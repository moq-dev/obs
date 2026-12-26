# [S] Hide leaked staticlib symbols and harden cross-platform plugin/dock guards

## Goal

Stop `obs-moq.{so,plugin,dll}` from exporting thousands of statically linked `libmoq_ffi.a` / OpenH264 / UniFFI / Rust symbols that can collide with OBS Studio's FFmpeg, CEF, or sibling plugins, prevent `SIGABRT` when loading `obs-moq` in headless `libobs` hosts without a `QApplication`, switch `dock.json` persistence to atomic writes, and clean up `logger.h`'s header guard and raw integer log levels.

Non-goals: replacing `MoQDock`'s private streaming engine or frontend event lifecycle (owned by [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md)), collapsing vendored `obs-plugintemplate` CMake files (owned by [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md)), or raising `CMAKE_OSX_DEPLOYMENT_TARGET` from `12.0` to `13.0` (deferred to [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md) when Qt6 `obs-deps` require macOS 13+).

## Plan

Decided 2026-12-26 (maintainer, `/quest-review`):
- ✅ Keep `CMAKE_OSX_DEPLOYMENT_TARGET` at `12.0` on `main` and defer the macOS `13.0` bump to OBS 33 / `obs-deps 2026-10-23` rather than dropping macOS 12 early or gating symbol-visibility fixes on `#120` (rejected: adding `## Required` on `/quest/m0/obs-33-pin-bump.md` or raising to `13.0` immediately).

Root causes identified by static audit:
1. **3,821 leaked global symbols from `libmoq_ffi.a` in `obs-moq` (`plugin/CMakeLists.txt`).**
   - `CMAKE_C_VISIBILITY_PRESET hidden` / `CMAKE_CXX_VISIBILITY_PRESET hidden` only hide CMake-compiled C/C++ translation units, not static archives linked via `moq::cpp`.
   - Inspecting the pinned `libmoq_ffi.a` with `nm -g --defined-only` shows 3,821 global defined symbols, including ~1,815 non-Rust C/C++ symbols — predominantly OpenH264 (`WelsEnc::*`, `WelsDec::*`, `WelsCommon::CWelsThreadPool::m_pThreadPoolSelf`, `Wels*`, `ExpandReferencingPicture`) — plus `rust_eh_personality`, `moq_ffi_shutdown`, `uniffi_*`, and `ffi_moq_ffi_*`.
   - On Linux ELF, exporting these symbols risks PLT interposition and global-state corruption (`m_pThreadPoolSelf`) against OBS's FFmpeg `libopenh264`, `obs-browser`, `obs-webrtc`, or other Rust/UniFFI plugins. On macOS Mach-O, missing `-exported_symbols_list` bloats the export trie and inhibits dead-stripping. On Windows PE, any `__declspec(dllexport)` in static dependencies can leak into the DLL export table unless verified/constrained.
2. **Headless `libobs` `SIGABRT` and non-atomic `dock.json` persistence (`plugin/src/moq-dock.cpp`).**
   - `register_moq_dock()` (`moq-dock.cpp:1445`) unconditionally invokes `new MoQDock()` inside `obs_module_load()` without verifying `QCoreApplication::instance()` or `obs_frontend_get_main_window()`. Loading `obs-moq` in a headless `libobs` host triggers `qFatal("QWidget: Must construct a QApplication before a QWidget")` (`SIGABRT`).
   - `MoQDock::SaveSettings()` (`moq-dock.cpp:1367`) calls `obs_data_save_json()`, truncating `dock.json` in place instead of using atomic `obs_data_save_json_safe(data, path, "tmp", "bak")`.
3. **Missing header guard and raw integer log levels in `plugin/src/logger.h`.**
   - `plugin/src/logger.h` lacks `#pragma once` and hardcodes raw OBS log level integers (`100..400`) instead of using libobs's `<util/base.h>` `LOG_*` constants.

Steps:

1. **Restrict plugin exports to OBS module entrypoints on Linux, macOS, and Windows (`plugin/CMakeLists.txt`, `plugin/cmake/`).**
   - Add a Linux linker version script (e.g. `plugin/cmake/linux/obs-moq.version`: `{ global: obs_module_*; local: *; };`) together with `-Wl,--exclude-libs,ALL` and `-Wl,--version-script,...` on `obs-moq`.
   - Add a macOS exported-symbols list (e.g. `plugin/cmake/macos/obs-moq.exports`) using the wildcard `_obs_module_*` (matching Linux's version script so removing `OBS_MODULE_USE_DEFAULT_LOCALE` in [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md) never causes undefined-symbol link errors), passed via `-Wl,-exported_symbols_list,...` and `-Wl,-dead_strip`.
   - Add an automated post-link / CI symbol-visibility check (Linux `nm -D --defined-only`, macOS `nm -gU`, Windows `dumpbin /EXPORTS` or `llvm-readobj --coff-exports`) that fails if `obs-moq.{so,plugin,dll}` exports any symbol outside `obs_module_*` (and standard platform runtime glue where applicable).

2. **Guard headless dock registration and use atomic `dock.json` saves (`plugin/src/moq-dock.cpp`).**
   - In `register_moq_dock()`: check `QCoreApplication::instance() != nullptr` and `obs_frontend_get_main_window() != nullptr` before constructing `MoQDock`; log an info message and skip dock registration cleanly in headless hosts instead of aborting.
   - Replace `obs_data_save_json(data, path.c_str())` with `obs_data_save_json_safe(data, path.c_str(), "tmp", "bak")` in `MoQDock::SaveSettings()`.

3. **Clean up `plugin/src/logger.h`.**
   - Add `#pragma once`, include `<util/base.h>` (removing `<iostream>` if not already removed by [Trim plugin CMake configuration and unused headers](/quest/m1/dep-trim/plugin-cmake-and-headers.md)), and pass libobs's `LOG_ERROR` / `LOG_WARNING` / `LOG_INFO` / `LOG_DEBUG` constants inside the existing function-like `LOG_*` macros instead of raw integers `100..400` (keeping existing call sites untouched to avoid merge conflicts).

4. **Validation.**
   - Verify with `nm -D --defined-only` on Linux (`nix develop .#obs --command just plugin ci`), `nm -gU` on macOS, and `dumpbin /EXPORTS` on Windows that only `obs_module_*` symbols are exported and zero `Wels*` / `uniffi_*` / `moq_ffi_*` / `rust_eh_personality` symbols leak.
   - Verify loading `obs-moq` with `obs_module_load()` in a headless test harness (no `QApplication`) succeeds without `SIGABRT`.
   - Run `just ci`, `just plugin test`, and native macOS/Windows preset builds.

Public API: none. Wire: none.

## Hosts

- linux - verifies ELF `--version-script` / `--exclude-libs,ALL` symbol audit via `nix develop .#obs --command just plugin ci`
- macos - verifies Mach-O `-exported_symbols_list` wildcard symbol audit
- windows - verifies PE DLL export audit under MSVC

## Related

- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - rewrites `plugin/src/moq-dock.cpp`; owns `OBS_FRONTEND_EVENT_EXIT` / profile-change teardown and preserves headless guard + `obs_data_save_json_safe`
- [Trim plugin CMake configuration and unused headers](/quest/m1/dep-trim/plugin-cmake-and-headers.md) - also edits `plugin/src/logger.h` and `plugin/CMakeLists.txt`
- [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md) - removes `OBS_MODULE_USE_DEFAULT_LOCALE` (covered by the `_obs_module_*` wildcard)
- [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md) - bumps Qt6 `obs-deps` to macOS 13.0+ (where any `CMAKE_OSX_DEPLOYMENT_TARGET` raise belongs)
