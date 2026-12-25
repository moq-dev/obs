# [S] Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features

## Goal

`moq-ingest` links a `moq-dev/moq` revision carrying the `lite-07` video group-span fix and `moq_rtmp::HeaderCache`, drops `clap` in favor of `usage-rs` (already compiled via `moq-tokio`) while preserving all five CLI flags and `MOQ_INGEST_*` environment variables, disables unused `moq-tokio`/`axum`/`toml`/`tracing` default features, and moves test-only `bytes` to `[dev-dependencies]` — cutting ~28 transitive crates and eliminating the Windows `windows-sys` `0.101.0` duplicate without changing runtime behavior, TOML config, or admin/wire contracts.

Non-goals: deleting `ingest/src/cache.rs` (owned by [Replace ingest/src/cache.rs with upstream moq-rtmp HeaderCache](/quest/m1/simplify/ingest-cache-upstream.md)) or deleting `kodecs-rtmp` / dead sink wrappers (owned by [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md)).

## Plan

Decided 2026-12-25 (maintainer, dependency audit):
- ✅ Replace `clap` with `usage-rs` in `ingest/src/main.rs` (rejected: keeping `clap` with `color`/`suggestions` disabled; keeping `clap` defaults).

Steps:

1. **Deduplicate and bump `moq-dev/moq` git pins (`Cargo.toml`, `ingest/Cargo.toml`).**
   - Move `moq-net`, `moq-rtmp`, `moq-tokio`, and `hang` into root `Cargo.toml` `[workspace.dependencies]` so one revision pins all four crates instead of four duplicated `rev = "31f8d02d..."` entries in `ingest/Cargo.toml`.
   - Bump the pinned `moq-dev/moq` revision past `31f8d02d` (which still carries the `rs/moq-mux/src/container/legacy/mod.rs` trailing-timestamp `lite-07` video group-span bug tracked for the plugin in [moq-dev/obs#91](https://github.com/moq-dev/obs/issues/91)) to a release/rev containing both the group-span fix (`6a81615048`+) and `moq_rtmp::HeaderCache` ([moq-dev/moq#13829](https://github.com/moq-dev/moq/issues/13829)).
   - Note: updating `Cargo.lock` may supersede or merge with open Dependabot PR [moq-dev/obs#107](https://github.com/moq-dev/obs/pull/107).

2. **Disable unused default features and move `bytes` (`ingest/Cargo.toml`).**
   - `moq-tokio`: set `default-features = false` (`moq-ingest` uses none of `watch`/`toml`/`env-filter`; drops `notify 9`, Linux `inotify`, macOS `objc2-core-*`, and Windows file-watcher paths — −9 crates).
   - `bytes`: move `bytes = "1"` from `[dependencies]` to `[dev-dependencies]` (zero production uses in `ingest/src/`; only `ingest/src/cache.rs` `#[cfg(test)]` and `ingest/tests/integration.rs`).
   - `axum`: set `default-features = false, features = ["http1", "json", "tokio"]` (`ingest/src/admin.rs` uses no `form`/`query`/`matched-path`/`original-uri`/`tower-log`/`tracing`; drops `serde_urlencoded` + `ryu`).
   - `toml`: set `default-features = false, features = ["parse", "serde"]` (`moq-ingest` only parses via `toml::from_str`; drops `toml_writer`).
   - `tracing`: set `default-features = false, features = ["std"]` (no `#[instrument]` calls in `ingest/`); `tracing-subscriber`: drop the redundant `"fmt"` entry (or use `default-features = false, features = ["env-filter", "fmt", "json", "ansi"]` keeping current human-readable + `--log-json` formatting).

3. **Replace `clap` with `usage-rs` (`ingest/Cargo.toml`, `ingest/src/main.rs`).**
   - Replace `clap = { version = "4", features = ["derive", "env"] }` with `usage-rs` at the exact major/version `moq-tokio` already pulls (`usage-rs = "7"`), dropping 16 crates (`clap*`, `anstream`, `anstyle*`, `colorchoice`, `is_terminal_polyfill`, `utf8parse`, `strsim`, `heck`) and eliminating the `windows-sys 0.101.0` / `windows-link 0.101.0` duplicate on Windows.
   - Port `struct Cli` in `ingest/src/main.rs` to `#[derive(usage_rs::Cli)]` (matching upstream `moq-cli`), preserving exact flags (`-c`/`--config`, `--rtmp-bind`, `--admin-bind`, `--admin-token`, `--log-json`), `--help`/`--version`, and `MOQ_INGEST_{CONFIG,RTMP_BIND,ADMIN_BIND,ADMIN_TOKEN,LOG_JSON}` env vars. Add a unit test in `ingest/src/main.rs` verifying argv and env-var parsing for all five options.

4. **Validation.**
   - Verify `cargo tree --locked --duplicates --target x86_64-pc-windows-msvc` shows no `windows-sys 0.101.0` and `cargo tree --locked -i notify` / `serde_urlencoded` / `toml_writer` / `clap` are absent; report before/after compiled crate counts in the PR body.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint` including `cargo shear`, `cargo sort`, and `cargo deny`).

Upstream follow-ups already filed (non-blocking): [moq-dev/moq#14035](https://github.com/moq-dev/moq/issues/14035) (`moq-mux` container feature gates to drop `syn 1.0` + `thiserror 1.0` + 15 crates) and [moq-dev/moq#14036](https://github.com/moq-dev/moq/issues/14036) (`moq-tokio` `mdns-sd` feature gate).

Public API: none (`moq-ingest` is `publish = false`; CLI flags and `MOQ_INGEST_*` env vars unchanged). Wire: none.

## Related

- [Fix local MOQ_LOCAL FFI override and bump moq-ffi pin past 0.22.3](/quest/m0/plugin-ffi-local-and-pin.md) - bumps the companion `flake.nix` `moq` / `moq-ffi` / `moq-relay` / `moq-cli` pins
- [Replace ingest/src/cache.rs with upstream moq-rtmp HeaderCache](/quest/m1/simplify/ingest-cache-upstream.md) - uses `moq_rtmp::HeaderCache` exposed by the bumped `moq-rtmp` pin
- [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md) - removes `kodecs-rtmp` and the remaining test uses of `bytes`
