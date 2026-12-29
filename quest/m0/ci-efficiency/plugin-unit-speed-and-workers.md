# [M] Bound plugin check concurrency, switch unit tests to dynamic moq-ffi, and shard serial relay suites

## Goal

Stop `plugin-compile` and `plugin-unit` from oversubscribing shared multi-agent hosts, eliminate redundant C++ parsing and 5× static linking of the 44 MB `libmoq_ffi.a` archive per gate run, and cut `plugin-unit`'s 19–22 s single-core critical path in both plain and ThreadSanitizer runs.

Non-goals: changing how the shippable `obs-moq` plugin links `libmoq_ffi.a` statically in `plugin/CMakeLists.txt`, weakening test coverage, or adding retries/sleeps to mask timing issues.

## Plan

Measured baseline (Queue runs `52065049486`, `52158339467`, `52167095240` on `public-linux-arm64`):
- `plugin-unit` takes 19.3–22.4 s on every plugin change (`moq-source-test` ~20.2 s across 53 sequential `TestRelay` instances; `moq-output-test` ~22.3 s across 36 sequential `TestRelay` instances), and `plugin-compile` takes 3.3–4.0 s concurrently.
- `plugin/sh/jobs.sh` ignores `QUEST_WORKERS` and spawns up to `nproc`/`hw.ncpu` workers in both `plugin-compile` and `plugin-unit` at the same time `rust-clippy` and `rust-test` run.
- `plugin/sh/unit.sh` compiles and statically links 44 MB `libmoq_ffi.a` into 5 binaries from scratch in an ephemeral `mktemp -d`, while `moq-ffi-prebuilt` already ships the 25 MB shared library `libmoq_ffi.{so,dylib}` beside it.
- `plugin/sh/compile.sh` syntax-checks all 14 `src/*.cpp test/*.cpp` files (including `test/moq-source-test.cpp`, which `#include`s `../src/moq-source.cpp`), parsing `moq-source.cpp` and 536 KB of generated UniFFI headers (`moq.hpp`, `moq_scaffolding.hpp`, `uniffi_expected.hpp`) repeatedly while `unit.sh` compiles the same test TUs concurrently.

Steps:

1. **Honor `QUEST_WORKERS` in `plugin/sh/jobs.sh`.**
   - Update `init_jobs()` to resolve `limit=${!1:-${QUEST_WORKERS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}}` so `CHECK_JOBS` / `UNIT_JOBS` still override explicitly, `QUEST_WORKERS` bounds gate/multi-agent concurrency, and standalone local runs keep the host CPU default.

2. **Dynamically link Linux `plain` `plugin/sh/unit.sh` tests against pinned `libmoq_ffi.so`.**
   - Use the shared library **only** when `[[ $(uname -s) == Linux && $mode == plain && $moq_prefix == "${MOQ_CPP_PREFIX:-}" && -f "${MOQ_FFI_DIR:-}/lib/libmoq_ffi.so" ]]` (the same pinned fast-path check `unit.sh` already uses for `MOQ_CPP_UNIT_OBJ`), linking against `$MOQ_FFI_DIR/lib/libmoq_ffi.so` with `-Wl,-rpath,$MOQ_FFI_DIR/lib` (preserving platform/system libs from `moq-cpp.pc`).
   - Keep `pkg-config --libs "$moq_pc"` static linking for:
     - Any `MOQ_LOCAL` / `MOQ_FFI_DIR` override (so local `rs/moq-ffi` edits are always tested, never shadowed by the pinned store package).
     - `tsan` mode (so `plugin/test/tsan.supp`'s internal Rust/AWS-LC symbol-name suppressions keep matching unstripped static archive symbols).
     - macOS (the prebuilt `libmoq_ffi.dylib` carries an absolute runner build-path install name rather than `@rpath/libmoq_ffi.dylib`, so linking it without rewriting/re-signing the dylib would fail at `dyld` startup).
   - Keep `plugin/CMakeLists.txt` static linking of `libmoq_ffi.a` unchanged for release plugin builds.

3. **Drop duplicate test TU syntax checks from `plugin/sh/compile.sh`.**
   - Keep `src/*.cpp` plus tests not compiled by `plugin/sh/unit.sh plain` (`test/moq-dock-test.cpp` and `test/moq-video-mac-test.cpp`) in `plugin/sh/compile.sh`; omit the `unit.sh` test `.cpp` files so `moq-source.cpp` and the 536 KB UniFFI headers are not parsed redundantly across `plugin-compile` and `plugin-unit`.

4. **Break the serial 20–22 s critical path in `moq-source-test.cpp` and `moq-output-test.cpp`.**
   - Add a lightweight shard selector (e.g. `--shard <k>/<n>` or named section groups) to `moq-source-test.cpp` and `moq-output-test.cpp` so `plugin/sh/unit.sh` compiles each binary once and runs its shards in parallel within `limit`, reusing a shared `TestRelay` / generated self-signed cert across independent non-destructive cases where test isolation is preserved.
   - Verify no port contention (`127.0.0.1:0` with `BindFingerprint` retry) or global stub cross-talk when shards run in parallel processes.

5. **Validation.**
   - Run `just ci --all` and `just plugin test` (TSan), verifying all plugin tests pass with zero warnings/leaks and recording before/after wall-clock and peak-RSS measurements in the PR summary.

Public API: none. Wire: none.

## Related

- [Drop duplicate nixpkgs Rust toolchain from plugin shells and slim format devShell](/quest/m0/ci-efficiency/slim-nix-devshells.md) - complementary Nix closure reduction for `devShells.plugin`
