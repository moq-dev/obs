# [S] Replace moq-ingest local E-RTMP track-ID parser with upstream moq-rtmp API

## Goal

Delete the local FLV / Enhanced-RTMP video track-ID framing parser planned in `ingest/src/sink.rs` (`quest/m0/ingest-multitrack-priming-and-validation-fixes.md`) once `moq-rtmp` exposes video track IDs publicly on `Message` and `HeaderCache` ([moq-dev/moq#14955](https://github.com/moq-dev/moq/issues/14955)), keeping FLV/E-RTMP wire parsing owned in one place upstream so `moq-ingest` and `moq-rtmp` cannot drift on multitrack packets.

Non-goals: delaying `m0` multitrack priming fixes for upstream, or changing `moq-ingest`'s multitrack priming/cutover behavior.

## Plan

Decided 2026-12-29 (`/quest-plan`, closing the upstream deletion-trigger gap flagged in `VISION.md` review):
- ✅ Track deleting `ingest/src/sink.rs`'s local FLV/E-RTMP track-ID framing helper in a dedicated `m1/simplify` quest waiting on [moq-dev/moq#14955](https://github.com/moq-dev/moq/issues/14955), mirroring `quest/m1/simplify/source-selection-upstream.md` (rejected: leaving `#14955` with no tracked cleanup quest in `moq-dev/obs`).

Steps:

1. **Bump the `moq-dev/moq` Cargo pin (`Cargo.toml`, `Cargo.lock`, `nix/moq-ingest.nix`).**
   - Update `moq-rtmp` (and matching `moq-dev/moq` workspace crates in `Cargo.toml`, `Cargo.lock`, and `nix/moq-ingest.nix`'s `outputHashes`) to a revision shipping [moq-dev/moq#14955](https://github.com/moq-dev/moq/issues/14955).

2. **Delete the local E-RTMP track-ID helper (`ingest/src/sink.rs`).**
   - Replace `ingest/src/sink.rs`'s local FLV/E-RTMP `ExHeader` (`OneTrack`, `ManyTracks`, `ManyTracksManyCodecs`) track-ID extraction helper with `moq-rtmp`'s public `Message` and `HeaderCache` track-ID APIs.
   - Keep the multitrack priming, orphan inter-frame, and cutover tests in `ingest/src/sink/test.rs` and `ingest/tests/main/integration.rs`, trimming only unit tests that targeted the deleted private helper directly.

3. **Validation.**
   - Run `just ci` (`cargo clippy`, `cargo nextest`, `cargo deny`).

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#14955](https://github.com/moq-dev/moq/issues/14955) exposing video track IDs on `moq_rtmp::Message` and `HeaderCache` (check with `gh issue view 14955 --repo moq-dev/moq --json state`).

## Required

- [Fix moq-ingest multitrack priming, routing-outage handling, and typed admin validation](/quest/m0/ingest-multitrack-priming-and-validation-fixes.md) - introduces the temporary local E-RTMP track-ID helper that this quest deletes

## Related

- [Prove moq-ingest failover state machines with klaw, deterministic simulation, and proptest](/quest/m1/ingest-failover-proof-and-proptest.md) - deterministic multitrack simulation guards this refactor
