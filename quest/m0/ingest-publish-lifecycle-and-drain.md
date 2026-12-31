# [M] Harden moq-ingest publish admission, takeover, and RTMP drain

## Goal

Close three lifecycle, DoS, and race bugs in `moq-ingest`'s RTMP publish path (`ingest/src/lib.rs`, `ingest/src/stream.rs`) and verify each invariant with deterministic tests:
1. Bound pre-registration `Publish` and `Play` tasks so an unauthenticated connection flood cannot bypass `rtmp.max_streams` or exhaust outbound webhook concurrency.
2. Cancel `publish.open()` immediately on shutdown or stream-ID takeover (while preserving non-terminate admin commands arriving during `open()`), so a superseded session never emits `stream.started` or dials targets after a replacement has taken over its `stream_id`.
3. Bound clean-unpublish RTMP drains and let takeover abort a draining RTMP leg before the replacement dials, preventing upstream RTMP stream-key collisions on rapid reconnect without letting MoQ's 30 s subscriber linger block reconnecting publishers.

Non-goals: adding a redundant timeout wrapper around `publish.open()` (`moq-rtmp`'s `Publish::open` already applies `HANDSHAKE_TIMEOUT`), modifying `ingest/src/sink.rs`'s E-RTMP parser (tracked for upstream replacement in `/quest/m1/simplify/ertmp-track-ids-upstream.md`), changing the public Admin API schema, or altering `moq_mux::Linger::DEFAULT`.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Keep RTMP target drain on clean unpublish abortable by takeover and strictly bounded below the 2 s takeover wait (so a reconnecting publisher aborts and joins any still-draining RTMP leg before dialing, eliminating duplicate upstream publishers), while letting MoQ's 30 s linger finish asynchronously after `StreamRegistry::unregister` (rejected: holding `StreamRegistry` across MoQ's 30 s linger, which blocks reconnecting encoders; using a 5–10 s RTMP drain bound that outlives the 2 s takeover wait; aborting RTMP tail flush on clean unpublish when no replacement connects).
- ✅ Cap in-flight pre-registration RTMP accept/reject/route tasks with a bounded semaphore derived from `rtmp.max_streams` rather than leaving `sessions: JoinSet` unbounded (rejected: leaving `Play` rejection and pre-auth `Publish` routing tasks uncapped).

Steps:

1. **Bound pre-auth RTMP accept tasks (`ingest/src/lib.rs`).**
   - Add a bounded concurrency semaphore (sized from `config.rtmp.max_streams`, capped reasonably for pre-auth handshakes/rejections) around spawned `Request::Play` rejections and pre-registration `handle_publish` tasks, rejecting excess connections fail-closed and incrementing `streams_rejected_total` when saturated.

2. **Cancel `publish.open()` on takeover or shutdown without dropping admin updates (`ingest/src/stream.rs`).**
   - While awaiting `publish.open()`, `tokio::select!` against `shutdown_rx.changed()` and `cmd_rx.recv()`:
     - On shutdown, `StreamCommand::Terminate`, or channel close, unregister `(stream_id, token)`, signal `done_tx`, and return immediately—never incrementing `streams_active`, emitting `stream.started`, or calling `targets.sync(...)` for a superseded session.
     - Buffer any non-terminate commands (`UpdateTargets`, `ApplyBreakGlass`) received during `open()` (and drain `cmd_rx` via `try_recv()` right after `open()` completes) so admin updates issued during `open()` are applied to `Routing` before the initial `targets.sync(...)` instead of being silently lost.

3. **Bound clean-unpublish RTMP drains and prevent RTMP key collisions on reconnect (`ingest/src/stream.rs`).**
   - Bound `RunningTarget::finish()` with a finite drain deadline strictly shorter than the 2 s takeover wait (e.g., 1 s, aborting on expiry) so a slow link with a full 512-message queue cannot hold a finished stream task open for minutes or outlive a takeover.
   - On clean `unpublished` teardown, drain RTMP targets while still cancellable by a takeover `Terminate { abort: true }` (or before `StreamRegistry::unregister` / `done_tx`), so an immediate encoder reconnect aborts and joins any still-draining RTMP worker before dialing the same upstream stream key; let MoQ targets' 30 s linger (`importer.finish()`) run asynchronously after `StreamRegistry::unregister` since MoQ mints fresh origin identities and does not collide on an RTMP key.

4. **Deterministic tests and validation (`ingest/src/stream/test.rs`).**
   - Add deterministic paused-time tests covering:
     - takeover (`Terminate { abort: true }`) and shutdown arriving while `publish.open()` is in flight (proving the superseded session never emits `stream.started` or dials targets);
     - `UpdateTargets` / `ApplyBreakGlass` arriving while `publish.open()` is in flight (proving the update is buffered and applied instead of dropped);
     - rapid clean-unpublish reconnect with a slow/full-queue RTMP target (proving bounded drain, takeover abort-and-join, and zero concurrent RTMP publishers on the same key) alongside a MoQ linger reconnect;
     - pre-auth flood admission cap.
   - Run `just ci` (`cargo clippy`, `cargo nextest`, `cargo deny`).

Public API: none. Wire: none.

## Related

- [Fix flaky RTMP rotation race test and Windows healthcheck test](/quest/m0/ingest-deterministic-lifecycle-and-windows-tests.md) - adds the deterministic synchronizing-dialer harness in `ingest/src/stream/test.rs`
- [Replace moq-ingest local E-RTMP track-ID parser with upstream moq-rtmp API](/quest/m1/simplify/ertmp-track-ids-upstream.md) - deletes local E-RTMP framing once upstream ships
