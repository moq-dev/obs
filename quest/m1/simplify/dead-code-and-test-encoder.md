# [S] Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder

## Goal

Remove dead code across `ingest/` and `plugin/` with zero runtime behavior change: delete the unused `sink_moq` and `sink_rtmp` wrapper modules, remove the unimplemented `TargetSpec.required` / `StaticTarget.required` field, clean stale `TODO`s and template headers in `plugin/src/`, and replace `ingest/tests/integration.rs`'s hand-rolled `TestEncoder` with `moq_rtmp::Client` so `ingest/Cargo.toml` drops its direct `kodecs-rtmp` dev-dependency.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Include all clean dead-weight sweeps in parallel quests (rejected: skipping test refactors; dropping).

Steps:
- Delete `ingest/src/sink_moq.rs`, `ingest/src/sink_rtmp.rs`, their `pub mod` exports in `ingest/src/lib.rs`, and the unused `Events::External` variant in `ingest/src/sink.rs` (`stream.rs` constructs `Worker` directly; zero callers remain).
- Remove the never-read `required: bool` field from `TargetSpec` (`ingest/src/target.rs`), `StaticTarget` (`ingest/src/config.rs`), `expand_static_target` / tests (`ingest/src/router.rs`), `ingest/config.example.toml`, and `ingest/tests/integration.rs`.
- Replace `TestEncoder` (`ingest/tests/integration.rs`, ~130 LoC hand-rolling `kodecs_rtmp::handshake::Handshake` + `ClientSession`) with `moq_rtmp::Client::connect` + `forward` (matching `ingest/src/sink.rs`), and replace the two `kodecs_rtmp::amf0::serialize` test fixtures (`on_metadata_bytes`, `on_caption_bytes`) with pre-encoded AMF0 byte helpers or raw literals so `kodecs-rtmp` can be removed from `ingest/Cargo.toml` `[dev-dependencies]` (superseding Dependabot PR [moq-dev/obs#92](https://github.com/moq-dev/obs/pull/92)). Verify `cargo shear` and `cargo nextest` pass.
- Clean minor dead boilerplate in `plugin/src/`: stale `TODO` comments in `moq-service.h` and `moq-service.cpp`, the unfilled `Plugin Name / Copyright (C) <Year> <Developer>` header in `obs-moq.cpp`, and inline `moq-dial.h` (`IsCleartext`) if still warranted alongside `moq-url.h` (moving its test into the consolidated unit suite).
- Validate with `just ci` (`rust-clippy`, `rust-test`, `rust-lint`, `plugin-check`, `plugin-compile`, `plugin-unit`).

Public API: removes unused `moq_ingest::{sink_moq, sink_rtmp}` modules and unimplemented `TargetSpec.required` / `StaticTarget.required` config field (`moq-ingest` is `publish = false`). Wire: none.
