# [S] Consolidate moq-ingest integration test binaries and scope Cargo gate paths

## Goal

Cut `moq-ingest` integration test linking CPU, peak linker RAM, and local `target/`/`mbx` disk footprint by ~3×, stop non-Rust files inside `ingest/` from triggering redundant Cargo gate tasks, and ensure `ts-pack` does not mutate the working tree.

Non-goals: changing `MBX_SHARED_INCREMENTAL` in `.github/workflows/queue-build.yml`, scoping `quest-check` (which validates `.agents/`, `.claude/`, `AGENTS.md`, `flake.nix`, and cross-repo links in ~0.2 s), moving `tokio`'s `test-util` feature into production `[dependencies]`, or changing `moq-ingest` runtime behavior.

## Plan

Measured baseline (Queue runs `52167095240` and `52415443586` on `public-linux-arm64`):
- `ingest/tests/` currently compiles and links 3 separate integration test binaries (`examples.rs`, `integration.rs`, `startup.rs`), each statically linking all 355 crates. In run `52167095240`, `rust-test` spent 37.26 s of 38.4 s (97%) compiling/linking and stored 1,017 MiB locally in `mbx`, while all 47 tests executed in ~1.1 s (0.44 s slowest test).
- In run `52415443586` (PR #193, which touched only docs + 2 comment lines in `ingest/config.example.toml`), `workspace = "cargo"` without `exclude` triggered both `rust-clippy` (8.4 s, 70 misses) and `rust-test` (12.2 s, 401.7 MiB), even though `rust-clippy` reads neither `ingest/README.md` nor `ingest/config.example.toml` and `ingest/` also holds `ingest/demo/`, `ingest/deploy/`, `ingest/Dockerfile`, and `ingest/release.sh`.
- `js/release.sh dry-run` copies `../LICENSE-MIT` and `../LICENSE-APACHE` into `js/` without cleaning them up.

Steps:

1. **Consolidate `ingest/tests/` into one integration test harness.**
   - Move `ingest/tests/{examples,integration,startup}.rs` under `ingest/tests/main/` (or keep them as submodule files) loaded from a single `ingest/tests/main.rs` (`mod examples; mod integration; mod startup;`), preserving every test name/behavior and `CARGO_MANIFEST_DIR` paths.
   - Verify `cargo nextest list --locked` reports all existing integration tests under one binary (`moq-ingest::main`).

2. **Scope Cargo triggers in `quest.toml` and verify `QUEST_WORKERS` propagation.**
   - Add `exclude` globs to `[tests.rust-clippy]` (`ingest/**/*.md`, `ingest/demo/**`, `ingest/deploy/**`, `ingest/Dockerfile`, `ingest/release.sh`, `ingest/config.example.toml`, `ingest/examples/**`) and `[tests.rust-test]` (`ingest/**/*.md`, `ingest/demo/**`, `ingest/deploy/**`, `ingest/Dockerfile`, `ingest/release.sh`) while keeping `ingest/config.example.toml` and `ingest/examples/**` triggering `rust-test`.
   - Leave `[tests.quest-check]` unscoped so changes to `.agents/`, `.claude/`, `AGENTS.md`, `flake.nix`, or files linked from quests remain gated.
   - Verify whether `quest test` already exports `CARGO_BUILD_JOBS` / `NEXTEST_TEST_THREADS` from `QUEST_WORKERS`; if not, pass `${QUEST_WORKERS:+-j "$QUEST_WORKERS"}` and `${QUEST_WORKERS:+--test-threads "$QUEST_WORKERS"}` in `rust-clippy` and `rust-test`.

3. **Make `js/release.sh dry-run` leave the working tree clean.**
   - Add an `EXIT` trap in `js/release.sh` that removes the temporary `js/LICENSE-MIT` and `js/LICENSE-APACHE` copies (and avoids clobbering `js/dist` if `dry-run` can pack from a temp staging dir or clean up safely).

4. **Validation.**
   - Run `just ci --all` and confirm via `quest test --tier gate --json` on a dry diff touching non-Rust files under `ingest/` that `rust-clippy`/`rust-test` are skipped, and record before/after link time and `target/`/`mbx` size.

Public API: none. Wire: none.
