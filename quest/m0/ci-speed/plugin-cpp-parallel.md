# [M] Prebuild moq-cpp/moq.o in Nix and parallelize plugin C++ checks and tests

## Goal

Cut `plugin-unit` from ~115s CI / ~98s local to ~15–20s and `plugin-compile` from ~14–24s to ~5s — removing `plugin-unit` as the 76–82% wall-time bottleneck in `just ci` and `Queue / Check` — by prebuilding `moq-cpp` and `moq.o` as Nix derivations exported by `devShells.plugin` (preserving `MOQ_LOCAL` / `MOQ_FFI_DIR` local-checkout overrides), isolating a slim `clang-format` wrapper and `gersemi` into `devShells.plugin-lint` (and gating `pkgs.flock` to Darwin), pipelining all 13 unit tests in `plugin/sh/unit.sh` against static `libmoq_ffi.a`, raising `plugin/sh/compile.sh`'s `CHECK_JOBS` default to the host CPU count, and dropping `[setup.moq-cpp]` and raw `flake.nix`/`flake.lock` inputs from `quest.toml`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Prebuild `moq-cpp` + `moq.o` as Nix derivations (with explicit `MOQ_LOCAL` local-checkout override fallback) + pipeline-parallelize `plugin/sh/unit.sh` keeping static `libmoq_ffi.a` + raise `plugin/sh/compile.sh`'s `CHECK_JOBS` default to host CPU count (rejected: dynamic `libmoq_ffi.so` linking in unit tests; `.tmp/`-only cache without Nix derivations).

Decided 2026-12-25 (maintainer, dependency audit):
- ✅ Replace `pkgs.clang-tools` (2.0 GiB) with a slim `clang-format`-only wrapper (~600 MiB smaller), isolate `clang-format` and `gersemi` (223.8 MiB) into a dedicated `devShells.plugin-lint` shell for `plugin-check` (~2.2 GiB lighter `devShells.plugin` for `plugin-compile`/`plugin-unit`), and gate `pkgs.flock` (36.5 MiB) to Darwin only (Linux already has `flock` via `util-linux`) (rejected: isolating full `clang-tools` without slimming; leaving formatters in `devShells.plugin`).

Baseline measurements (`azure-x64`, 64 vCPUs):
- `plugin-unit`: 109.8–118.6s in CI (median 114.6s); 98.1s local serial (`moq.o` compile 28.52s, 5 `moq`-linked tests 64.81s, 8 standalone tests 4.76s, `moq.sh` 2.56s cold / 0.67s warm invoked 4× per `just ci`). Prototyped pipelined parallel `unit.sh` + prebuilt `moq.o` with static `libmoq_ffi.a` and `-g -O0`: median 18.91s `[14.78s, 24.31s]` (6.1× vs CI).
- `plugin-compile`: 18.6–24.0s in CI; local alternating A/B trials `CHECK_JOBS=3` median 14.34s `[13.98s, 19.79s]` vs `CHECK_JOBS=64` median 4.98s `[4.72s, 5.58s]` (2.88× faster).

Steps:

1. **Prebuild `moq-cpp` and `moq.o` derivations and export `devShells.plugin` + `devShells.plugin-lint` (`flake.nix`).**
   - Add a `moq-cpp-prefix` Nix derivation that configures, builds, and installs `${moq}/cpp/moq` against `${moq-ffi-prebuilt}` using `cmake`, `uniffi-bindgen-cpp`, and `pkg-config` into `$out` (`include/`, `lib/`, `lib/pkgconfig/moq-cpp.pc`), so `nix.kixel.quest` caches the rendered C++ bindings once per `moq` + `moq-ffi` pin.
   - Add a `moq-cpp-unit-obj` Nix derivation that compiles `moq-cpp-prefix`'s `moq.cpp` (`pkg-config --variable=sources`) with the exact plain unit-test flags (`-std=c++17 -g -O0 -pthread -Werror`, `hardeningDisable = [ "fortify" ]`) against `obs-headers`, `simde`, and `${moq-cpp-prefix}/include` into `$out/moq.o`. Keep `-g` for clean stack traces and do not add a `.gch` precompiled header (measured 3.49s build for 0.55s gain).
   - Replace `pkgs.clang-tools` (2.0 GiB — pulls `clang-wrapper`, `clang-python`, `clangd`, `clang-tidy` solely to run `clang-format`) with a thin `clang-format` derivation linking only `clang-format` from `pkgs.llvmPackages.clang-unwrapped` (dropping `clang-wrapper`/`clang-python`/`clangd`/`clang-tidy`, ~600 MiB saved).
   - Gate `pkgs.flock` (36.5 MiB) behind `lib.optionals stdenv.hostPlatform.isDarwin [ flock ]` everywhere in `flake.nix` (`util-linux` already supplies `flock` on Linux and shadows `pkgs.flock`).
   - Add `devShells.plugin` providing only the C++/OBS plugin compile and test toolchain (`obs-headers`, `simde`, `qt6.qtbase`, `ffmpeg-headless`, `cmake`, `pkg-config`, `uniffi-bindgen-cpp`, `ninja` on non-Darwin, `flock` on Darwin only, `moq-cpp-prefix`, `moq-cpp-unit-obj`, `git`, and `util-linux` on Linux — no `clang-format` or `gersemi`), `hardeningDisable = [ "fortify" ]`, and env exports:
     - `OBS_INCLUDE_DIR`, `OBS_LINKED_VERSION`
     - `MOQ_LOCAL = "${moq}"`, `MOQ_LOCAL_PINNED = "${moq}"`
     - `MOQ_FFI_DIR = "${moq-ffi-prebuilt}"`, `MOQ_FFI_DIR_PINNED = "${moq-ffi-prebuilt}"`
     - `MOQ_CPP_PREFIX = "${moq-cpp-prefix}"`, `MOQ_CPP_UNIT_OBJ = "${moq-cpp-unit-obj}/moq.o"`
   - Add `devShells.plugin-lint` (built with `pkgs.mkShell` so stdenv C/C++ compilers remain available for `plugin/sh/check.sh`'s CMake `project()` configure tests, including `plugin-ffi-local-and-pin.md`'s `MOQ_FFI_DIR` cache checks) carrying `cmake`, `jq`, `git`, `clang-format` (the slim derivation above), `gersemi`, and `OBS_LINKED_VERSION` for `[tests.plugin-check]` (keeping `plugin-compile` and `plugin-unit` closures ~2.2 GiB lighter).
   - Keep `devShells.default` providing the combined developer tools (using the slim `clang-format` and Darwin-only `flock`) and `legacyPackages.obs` unchanged.

2. **Add fast path + stamp cache in `plugin/sh/moq.sh` and avoid redundant invocations (`plugin/sh/includes.sh`).**
   - In `plugin/sh/moq.sh`: when `MOQ_CPP_PREFIX` points to a valid prefix (`$MOQ_CPP_PREFIX/lib/pkgconfig/moq-cpp.pc`) AND `${MOQ_LOCAL:-}` equals `${MOQ_LOCAL_PINNED:-}` AND `${MOQ_FFI_DIR:-}` equals `${MOQ_FFI_DIR_PINNED:-}`, print `$MOQ_CPP_PREFIX` and exit immediately (zero `flock`, zero `cmake`).
   - Preserve the `MOQ_LOCAL` / `MOQ_FFI_DIR` local-checkout override contract (coordinating with [Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3](/quest/m0/plugin-ffi-local-and-pin.md) / [#91](https://github.com/moq-dev/obs/issues/91)): whenever either variable differs from its pinned Nix store path, fall back to building from `$MOQ_LOCAL/cpp/moq` into `.tmp/moq-cpp/` under `flock`, adding a stamp file keying `MOQ_LOCAL` source state, `MOQ_FFI_DIR`, and `uniffi-bindgen-cpp --version` so repeated local invocations skip unchanged CMake runs.
   - Let `plugin/sh/includes.sh` reuse an already-resolved `MOQ_PREFIX` (when exported by `unit.sh`) so `unit.sh` never invokes `moq.sh` twice.

3. **Reuse prebuilt `moq.o` and pipeline-parallelize all 13 unit tests (`plugin/sh/unit.sh`).**
   - In `plain` mode, when `MOQ_CPP_UNIT_OBJ` exists, `MOQ_LOCAL`/`MOQ_FFI_DIR` match their pinned store paths, and `CXX` is the default Nix C++ compiler, link `$MOQ_CPP_UNIT_OBJ` directly instead of compiling `moq.o` (~28.5s saved).
   - In `tsan` mode (or on a local `MOQ_LOCAL`/`CXX` override), compile `$out/moq.o` concurrently with building and running the 8 standalone header tests (`moq-quality-defaults`, `moq-dock-stop`, `moq-error`, `moq-encoder-latency`, `moq-encoder-rate`, `moq-dial`, `moq-spark`, `moq-token-refusal`), then fan out the 5 `moq`-linked tests (`moq-audio-encoder`, `moq-output`, `moq-settings`, `moq-source`, `obs-moq`) once `moq.o` finishes.
   - Keep static `libmoq_ffi.a` linkage and `-std=c++17 -g -O0 -pthread -Werror` (plus `-fsanitize=thread` in `tsan` mode).
   - Cap worker concurrency via `UNIT_JOBS` defaulting to host CPU count (`nproc` on Linux, `sysctl -n hw.ncpu` on macOS, fallback `4`), using per-test buffered logs and `INT`/`TERM` process-group cleanup matching `plugin/sh/compile.sh`.

4. **Raise `CHECK_JOBS` default to host CPU count (`plugin/sh/compile.sh`).**
   - Replace `limit=${CHECK_JOBS:-3}` (`plugin/sh/compile.sh:24`) with host CPU detection (`nproc` / `sysctl -n hw.ncpu`, fallback `4`), keeping `CHECK_JOBS` override support and positive-integer validation.

5. **Wire `devShells.plugin` + `devShells.plugin-lint` and drop `[setup.moq-cpp]` (`quest.toml`).**
   - Add `"devShells.plugin"` and `"devShells.plugin-lint"` to `[repo] cache` so `nix-cache.yml` publishes them (`moq-cpp-prefix`, `moq-cpp-unit-obj`, and the lint tools) to `nix.kixel.quest`.
   - Delete `[setup.moq-cpp]` and remove `after = ["moq-cpp"]` from `[tests.plugin-compile]` and `[tests.plugin-unit]`.
   - Set `dev_shell = "plugin-lint"` on `[tests.plugin-check]` and `dev_shell = "plugin"` on `[tests.plugin-compile]` and `[tests.plugin-unit]`.
   - Drop `"flake.nix"` and `"flake.lock"` from `paths` on `plugin-compile` and `plugin-unit` (Quest already hashes `devShells.plugin`'s derivation); keep `"flake.nix"` on `plugin-check` because `plugin/sh/check.sh` reads `libobs-headers`'s version directly from `../flake.nix`.
   - Ensure `exclude = ["plugin/**/*.md"]` is set on `plugin-check`, `plugin-compile`, and `plugin-unit`.

6. **Validation & coordination.**
   - Run `just ci --all`, `just plugin test` (TSan), `nix develop .#obs --command just plugin ci`, and verify a `MOQ_LOCAL` override test confirming fallback builds from the local checkout instead of `MOQ_CPP_PREFIX` / `MOQ_CPP_UNIT_OBJ`.
   - Verify with a synthetic `flake.nix` `moq` rev / `moqFfiVersion` edit that `quest test --tier gate --base origin/main` still selects `plugin-compile` and `plugin-unit` via `[repo] shell` / `devShells.plugin` derivation tracking (keeping `"flake.nix"` in `paths` only if it does not).
   - Verify `nix eval .#devShells.aarch64-linux.plugin.drvPath` and `nix eval .#devShells.aarch64-linux.plugin-lint.drvPath` succeed so `aarch64-linux` stays green, and verify `nix path-info -Sh` shows `clang-format` dropped `clang-wrapper`/`clang-python` and `devShells.plugin` omits `clang-format`, `gersemi`, and `flock` on Linux.
   - Coordination (non-blocking): [Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3](/quest/m0/plugin-ffi-local-and-pin.md) also touches `flake.nix` and `plugin/sh/moq.sh`; [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) also touches `flake.nix` and `plugin/sh/{compile,unit}.sh`; [Deduplicate libobs unit-test stubs into one shared header](/quest/m1/simplify/plugin-test-stubs.md) consolidates pure-header tests in `plugin/sh/unit.sh` and should preserve parallel execution.

Public API: none. Wire: none.

## Related

- [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md) - publishes per-language dev shells and enables remote task-cache reads
- [Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3](/quest/m0/plugin-ffi-local-and-pin.md) - also edits `flake.nix` and `plugin/sh/moq.sh` (bumping `moq-ffi` past `0.22.3`)
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - will swap `moq-cpp-prefix` from rendering `moq` source to unpacking published `cpp-v*` archives while keeping prebuilt `moq.o` and `MOQ_LOCAL` fallback
