# [S] Replace ingest/src/cache.rs with upstream moq-rtmp HeaderCache

## Goal

Delete `ingest/src/cache.rs` (336 LoC of duplicated FLV, Enhanced-RTMP, and AMF0 header/keyframe parsing) once `moq-rtmp` exposes `HeaderCache` and `Message::is_video_keyframe()` / `is_sequence_header()`, switching `ingest/src/stream.rs` and `ingest/src/sink.rs` to the upstream types.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ File on `moq-dev/moq` ([moq-dev/moq#13829](https://github.com/moq-dev/moq/issues/13829)) noting [moq-dev/kodecs#542](https://github.com/moq-dev/kodecs/issues/542) (`kodecs-flv`) and replace `ingest/src/cache.rs` once `moq-rtmp` ships it (rejected: filing only on `moq-dev/kodecs`; keeping duplicate FLV parsing in `ingest/`).

Steps:
- Bump the `moq-rtmp` (and companion `moq-*`) pin in `Cargo.toml` / `ingest/Cargo.toml` (if not already bumped by [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md)) to a revision/release carrying [moq-dev/moq#13954](https://github.com/moq-dev/moq/pull/13954) (which implemented [moq-dev/moq#13829](https://github.com/moq-dev/moq/issues/13829) and landed `rs/moq-rtmp/src/cache.rs` on `moq-dev/moq` `main`), confirming upstream preserves the `MAX_CACHED_HEADERS` (32) bound against hostile FourCC/track-ID proliferation, excludes transient captions/cue points (`onCaptionInfo`/`onCuePoint`) from `onMetaData` caching, and carries unit test coverage for legacy AVC/AAC and Enhanced-RTMP sequence headers.
- Replace `crate::cache::{HeaderCache, is_sequence_header, is_video_keyframe}` imports in `ingest/src/stream.rs` and `ingest/src/sink.rs` with `moq_rtmp`'s helpers.
- Delete `ingest/src/cache.rs` and its `pub mod cache;` export in `ingest/src/lib.rs`.
- Validate with `just ci` (`rust-clippy`, `rust-test`, `rust-lint`), ensuring mid-stream hot-attach, failover priming, and Enhanced-RTMP integration tests still pass.

Public API: removes `moq_ingest::cache` (`moq-ingest` is `publish = false`). Wire: none.

## Related

- [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) - advances the `moq-*` pin past `31f8d02d` into `m0` so `moq_rtmp::HeaderCache` is already in `Cargo.lock`
