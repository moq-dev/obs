# [M] Gate C++/FFI sanitizers and real Linux libobs/Qt dock tests in quest.toml

## Goal

Promote full C++/FFI memory/race safety and real Linux `obs-studio`/Qt6 plugin linking + `moq-dock` testing into `quest.toml`'s merge gate (`just ci` / `queue-build.yml`), closing the gap where `plugin-compile` (`-fsyntax-only`) and `plugin-unit` (`unit.sh plain`) currently allow UAFs, UB, data races, Qt moc/link breaks, and `moq-dock` regressions to merge unverified.

Non-goals: adding macOS/Windows Xcode or Visual Studio native builds to Linux queue runners, running `obs-studio` GUI sessions in CI, or replacing `just plugin unit` for fast local plain runs.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Gate C++ TSan, ASan/UBSan, and Linux real-`libobs` + `moq-dock` linking/testing in `quest.toml` alongside the fast plain unit check (rejected: keeping TSan and `.#obs` manual-only; deferring sanitizer/link gates).

Steps:

1. **Add ASan+UBSan support and clean dock-only execution to `plugin/sh/unit.sh` and `plugin/justfile`.**
   - Extend `plugin/sh/unit.sh` to accept `asan` (`-fsanitize=address,undefined -fno-omit-frame-pointer`, exporting `UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"` and `ASAN_OPTIONS="halt_on_error=1:detect_leaks=0"` on Darwin where LeakSanitizer is unavailable and `ASAN_OPTIONS="halt_on_error=1:detect_leaks=1"` on Linux), and add a `just plugin asan` recipe in `plugin/justfile`.
   - Ensure any `moq-ffi`/Rust or C++ test findings surfaced by ASan/UBSan are fixed at their root cause (adding narrowly justified suppressions only for uninstrumented external runtime leaks if proved unavoidable).
   - Add an optional `dock-only` (or clean `ci` build script using an out-of-tree `mktemp -d` build dir so concurrent `quest test` tasks never race on `plugin/build_x86_64/` or dirty the checkout) so the Linux real-`libobs` gate builds the full `obs-moq.so` against `obs-studio` + `Qt6Widgets` and runs `moq-dock-test.cpp` without duplicating every non-dock unit test.

2. **Expose Linux `devShells.obs` cleanly in `flake.nix`.**
   - Move `obs` from `legacyPackages` to `devShells` under `pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux` in `flake.nix` so `quest.toml`'s `dev_shell = "obs"` resolves cleanly on Linux while `nix develop .#obs` continues working unchanged.
   - Verify `[repo] cache` behavior on both Linux and macOS (do not add a Linux-only devShell to cross-platform `[repo] cache` if `quest cache push` on macOS fails on missing attributes; verify with `quest check` and `nix flake check` / dry-run evaluation).

3. **Wire the new plugin safety gates into `quest.toml`.**
   - Add `[tests.plugin-tsan]` (`tier = "gate"`, `dev_shell = "plugin"`, `paths = ["plugin/"]`, `exclude = ["plugin/**/*.md"]`, `run = "plugin/sh/test.sh"`). Scope `os = ["linux"]` only if macOS Nix Clang cannot build/run `-fsanitize=thread` cleanly against static `libmoq_ffi.a`; otherwise run on both Linux and macOS.
   - Add `[tests.plugin-asan]` (`tier = "gate"`, `dev_shell = "plugin"`, `paths = ["plugin/"]`, `exclude = ["plugin/**/*.md"]`, `run = "plugin/sh/unit.sh asan"`).
   - Add `[tests.plugin-obs-ci]` (`tier = "gate"`, `dev_shell = "obs"`, `os = ["linux"]`, `paths = ["plugin/"]`, `exclude = ["plugin/**/*.md"]`, `run = ...` running out-of-tree Release CMake configure/build against `obs-studio` + `Qt6` and `moq-dock-test.cpp`).
   - Confirm `quest.toml` keeps `plugin-compile` and `plugin-unit` fast while the three new main-phase tasks run in parallel via `QUEST_WORKERS` without exceeding shared-host memory or contending on `plugin/build_*`.

4. **Docs & validation.**
   - Update `AGENTS.md` / `plugin/README.md` if `just ci` now covers TSan, ASan/UBSan, and Linux `.#obs` automatically (removing stale "manual only" wording).
   - Validate with `just ci` on Linux (including `queue-build.yml` `linux/aarch64`) and macOS.

Public API: none. Wire: none.

## Related

- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - future `moq-source.cpp` rewrite will be gated by TSan, ASan/UBSan, and real `libobs` linking
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - changes how `moq-cpp` is fetched in `flake.nix` and `plugin/CMakeLists.txt`
