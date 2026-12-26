# [M] Fix moq-ingest disconnect/takeover races, stream-key collisions, and unbounded linger/rejection FDs

## Goal

Stop abrupt RTMP disconnects and server shutdowns from hanging on stalled target queues or colliding with immediate publisher reconnects (for both static and webhook routes), close takeover and admin-terminate races during `predecessor` drain and `publish.open()`, bound post-unpublish MoQ linger connections, and add write timeouts to RTMP `reject()` paths so half-open peers or rapid reconnects cannot bypass `max_streams` and exhaust file descriptors or memory.

Non-goals: changing automatic standby failover policy, config validation, or webhook client hardening (owned by [Fix moq-ingest standby failover blind spots, flapping-target resets, and target validation](/quest/m0/ingest-failover-stability-and-validation.md)), or adding `SIGHUP` TLS reload / `/v1/drain` (owned by [Live TLS certificate reload and graceful node drain in moq-ingest](/quest/m1/ingest-tls-reload-and-drain.md)).

## Plan

Decided 2026-12-26 (maintainer, `/quest-review`):
- ✅ When the bounded 30 s MoQ linger pool is full, evict/cancel the oldest lingering MoQ session (FIFO) so the most recent unpublish keeps its 30 s tail while total lingering sessions stay strictly bounded (rejected: closing the newly unpublished broadcast immediately; counting lingering sessions toward `max_streams`).

Root causes identified by static audit across `ingest/src/lib.rs`, `ingest/src/stream.rs`, and `ingest/src/sink.rs`:
1. **Abrupt disconnect / shutdown hangs draining full queues and collides with reconnecting RTMP publishers (`ingest/src/sink.rs:265-307`, `ingest/src/stream.rs:536-573`).**
   - `Worker::pump()` never selects on `self.shutdown_rx`. When an outbound RTMP target's bounded queue (`target_queue_capacity = 512`) is full and the encoder disconnects abruptly (`unpublished == false`) or `SIGTERM` arrives, `handle_publish` blocks on `target.tx.send(SinkInput::Shutdown { unpublished: false }).await` (`stream.rs:561`) while `Worker::pump()` tries to flush up to 512 stale messages (each up to `write_timeout_ms = 10s`), blowing past `lib.rs:184`'s 5-second graceful shutdown budget.
   - `handle_publish` calls `rt.registry.unregister(&stream_id, token)` (`stream.rs:537`) **before** `drains.join_all()` completes, and static routes (`match_static`) generate a fresh UUIDv7 `stream_id` per publish. A broadcaster reconnecting immediately dials the same upstream RTMP key while the previous session's RTMP worker is still connected, causing upstream rejection.
2. **Unbounded post-unpublish MoQ linger connections/tasks bypass `max_streams` (`ingest/src/stream.rs:537-571`, `ingest/src/sink.rs:191-202`).**
   - On clean unpublish (`unpublished == true`), `unregister()` immediately frees the `max_streams` slot while the task continues holding a live `moq_tokio::Connection`, origin, and Tokio task for 30 s (`moq_mux::Linger::DEFAULT`) inside `importer.finish().await`. Rapid publish/unpublish cycles accumulate unbounded lingering MoQ sessions.
3. **Untimed `Play::reject` and `Publish::reject` writes (`ingest/src/lib.rs:163`, `ingest/src/stream.rs:302, 310, 336`).**
   - Unlike `Publish::open()` (which bounds writes and flush with `HANDSHAKE_TIMEOUT` in `moq-rtmp`), `Play::reject()` and `Publish::reject()` write and flush to the peer TCP socket without any write timeout. Half-open or zero-window TCP peers can pin unbounded FDs and Tokio tasks for the OS TCP retransmit window (~15 minutes), bypassing `max_streams`.
4. **Takeover and admin-terminate races during `predecessor` wait and `publish.open()` (`ingest/src/stream.rs:341-379`).**
   - Waiting up to 2 s on `predecessor` and awaiting `publish.open()` neither select on `shutdown_rx` nor drain `cmd_rx`.
   - `DELETE /v1/streams/{id}` sends `StreamCommand::Terminate { abort: false }` without closing `cmd_tx`, so `cmd_rx.is_closed()` (`stream.rs:348`) returns `false`; the session proceeds through `publish.open()`, emits `stream.started`, and spawns all target workers before noticing the termination.
   - If a newer publisher takes over `stream_id` while `publish.open().await` is in flight, the superseded session spawns duplicate outbound target workers before hitting the main loop's `cmd_rx` arm; and if session B is superseded while waiting on predecessor A, exiting drops B's `done_tx` early, letting session C bypass A's teardown.

Steps:

1. **Interrupt `Worker::pump()` on abrupt disconnect / server shutdown and unify teardown deadlines (`ingest/src/sink.rs`, `ingest/src/stream.rs`).**
   - Replace `watch::Sender<Option<bool>>` with an explicit `Option<ShutdownMode>` (`ShutdownMode::Abort` vs `ShutdownMode::Unpublish`).
   - In `Worker::pump()`, add a `biased;` select branch on `self.shutdown_rx.wait_for(|v| matches!(v, Some(ShutdownMode::Abort)))` (and also select `output.send(...)` / `output.close(...)` against `Abort`) so abrupt disconnects and server shutdowns exit immediately without flushing queued stale media.
   - Use one consistent RTMP teardown deadline `teardown_limit = rt.failover.dial_timeout().min(Duration::from_secs(2))` (and a slightly longer predecessor/slot wait of `teardown_limit + Duration::from_millis(500)`) so graceful shutdown stays comfortably within the 5 s Docker budget and replacements never dial before a predecessor's drain finishes.
   - In `handle_publish` teardown: for abrupt disconnects or server shutdown, send `ShutdownMode::Abort` on `target.shutdown_tx` without blocking in `target.tx.send(...).await` and join `target.handle` up to `teardown_limit` before calling `target.stop().await`; for clean unpublish (`unpublished == true`), select `target.tx.send(SinkInput::Shutdown { unpublished: true })` against `shutdown_rx` and `teardown_limit`.

2. **Coordinate RTMP upstream-slot handoff outside `max_streams` and bound MoQ linger with FIFO eviction (`ingest/src/stream.rs`, `ingest/src/sink.rs`, `ingest/src/lib.rs`, `ingest/src/target.rs`).**
   - Keep `rt.registry.unregister(&stream_id, token)` freeing the `max_streams` slot immediately on encoder disconnect (preserving `#86` so a reconnecting publisher at `max_streams` is never rejected as "server at capacity").
   - Add a lightweight draining-slot handoff table keyed by canonical upstream publisher identity (matching `Destination::same_publisher`, e.g. canonical RTMP URL + stream key) rather than `stream_id`, so **both** static-route (`[[routes]]`, fresh UUIDv7 per publish) and webhook-routed reconnects wait (up to `teardown_limit + 500 ms`, racing `shutdown_rx` and `cmd_rx`) for any draining RTMP worker holding that upstream key to close before dialing it again. Do not count draining entries toward `max_streams`.
   - Move clean-unpublish MoQ 30 s `importer.finish().await` + `conn.close()` linger into a dedicated, bounded, `shutdown_rx`-cancellable FIFO linger pool (capacity derived from `max_streams`, e.g. `max_streams.max(64)`). When the pool is full, cancel/evict the oldest lingering MoQ session (incrementing a metric counter) so recent unpublishes keep their 30 s tail while total lingering connections and tasks stay strictly bounded.

3. **Enforce write timeouts on `Play::reject()` and `Publish::reject()` (`ingest/src/lib.rs`, `ingest/src/stream.rs`).**
   - Wrap every `Play::reject()` and `Publish::reject()` call in a bounded timeout (e.g. `failover.dial_timeout().min(Duration::from_secs(5))`) racing `shutdown_rx`, dropping the socket immediately on timeout or server shutdown so half-open/zero-window peers cannot pin tasks or file descriptors indefinitely.

4. **Close takeover and admin-terminate races across `predecessor` wait and `publish.open()` (`ingest/src/stream.rs`).**
   - During the `predecessor` wait (using `teardown_limit + 500 ms`), `tokio::select!` on `shutdown_rx.changed()`, `cmd_rx.recv()`, and `timeout(..., done)`. If superseded or terminated before `done` fires, keep `done_tx` alive until the predecessor's `done` finishes (or forward the predecessor's `done` chain) before unregistering and returning, so a third publisher C cannot skip waiting for session A. Buffer any non-terminate `UpdateTargets` / `ApplyBreakGlass` commands for after `open()`.
   - Race `publish.open()` against `shutdown_rx.changed()` and `cmd_rx.recv()` (stopping on `Terminate` or channel close); also drain pending `cmd_rx` with `try_recv()` right before emitting `stream.started` and calling `reconcile_targets()` so a superseded or terminated session never dials outbound targets or emits a spurious `stream.started`.

5. **Validation.**
   - Add integration/unit tests in `ingest/src/` covering:
     - Abrupt disconnect and server `shutdown()` while an RTMP target's queue is completely full and its peer has stopped reading, asserting teardown completes well under the 5 s shutdown budget.
     - Immediate publisher reconnect after abrupt disconnect and clean unpublish for **both** static `[[routes]]` (fresh UUIDv7 `stream_id`, including when the node is at `max_streams = 1`) and webhook routes, verifying the old RTMP forward socket closes before the replacement dials upstream and reconnect is not refused for capacity.
     - Rapid publish/unpublish loop against a MoQ target exceeding the linger pool cap, verifying the oldest lingering session is evicted while the newest lingers, total lingering sessions stay bounded, and all cancel promptly on server shutdown.
     - Half-open / zero-window peer on `Play::reject` and `Publish::reject` timing out cleanly without leaking tasks or FDs.
     - `DELETE /v1/streams/{id}` and third-publisher takeover (A -> B -> C) arriving during both the `predecessor` wait and `publish.open()`, verifying C still waits for A to finish draining and zero duplicate upstream dials or spurious `stream.started` events occur.
   - Run `just ci` (including `cargo test` and `cargo clippy`).

Public API: none. Wire: none.

## Related

- [Fix moq-ingest standby failover blind spots, flapping-target resets, and target validation](/quest/m0/ingest-failover-stability-and-validation.md) - updates `ingest/src/stream.rs` and `ingest/src/sink.rs` failover and validation paths
- [Live TLS certificate reload and graceful node drain in moq-ingest](/quest/m1/ingest-tls-reload-and-drain.md) - also edits `ingest/src/lib.rs` accept loop and shutdown handling
