# [M] Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms

## Goal

Fix live reliability, backpressure, shutdown, and auth-resilience hazards in `moq-ingest`: eliminate the infinite busy-loop spin and registry clobbering when a duplicate `stream_id` connects, gracefully drain active RTMP/MoQ sessions on `SIGTERM`, cap shared MoQ origin cache memory across streams, recover cleanly from target queue drops without forwarding corrupt mid-GOP fragments, stop retry storms on permanent auth/config errors, and harden admin authentication and CLI config validation.

Non-goals: deleting `ingest/src/cache.rs` (owned by [Replace ingest/src/cache.rs with upstream moq-rtmp HeaderCache](/quest/m1/simplify/ingest-cache-upstream.md)), deleting dead `sink_moq`/`sink_rtmp`/`required` code (owned by [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md)), or migrating `clap` to `usage-rs` (owned by [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ On duplicate `stream_id`, terminate the stale predecessor (awaiting its target teardown up to a short bounded timeout before the replacement dials) and guard `unregister` by a monotonic registration token so reconnecting encoders take over cleanly without breaking `/v1/break-glass` (rejected: rejecting duplicate `stream_id` and forcing broadcasters to wait out stale TCP timeouts; allowing duplicate concurrent registrations).
- ✅ Add `TargetState::Failed` for permanent non-retryable target errors (invalid spec, HTTP 401/403, `MoqError::Unauthorized`/`Forbidden`, explicit RTMP auth denial) while keeping transient RTMP publish rejections such as `NetStream.Publish.BadName` retryable, so workers stop retrying permanent auth/config errors while still triggering standby auto-failover (rejected: continuing indefinite 15 s reconnect loops on auth failures).
- ✅ Cap shared MoQ origin cache memory across streams at 256 MiB by default via `[moq].cache_capacity_bytes` (`0` disables the cap) instead of leaving every stream's origin cache unbounded (rejected: staying unbounded by default; per-stream static budgets).

Steps:

1. **Fix duplicate `stream_id` takeover and `cmd_rx` busy-loop spin (`ingest/src/stream.rs`).**
   - Assign each `RegisteredStream` a unique monotonic `u64` registration token and a completion watch/notify signal. In `StreamRegistry::register()`, if `id` already exists, send `StreamCommand::Terminate` to the existing entry and replace it without double-counting against `max_streams`; have the replacement await the predecessor's target teardown up to a short bounded deadline (e.g. 2 s) before dialing upstream targets so RTMP providers do not reject the replacement with transient `NetStream.Publish.BadName`. Change `StreamRegistry::unregister(id, token)` to remove the entry only when the stored token matches.
   - In `handle_publish`'s `biased;` `tokio::select!`, track `cmd_closed` and guard `cmd = cmd_rx.recv(), if !cmd_closed` (setting `cmd_closed = true` on `None`) so a dropped `cmd_tx` can never spin the biased `select!` loop and starve `health_rx`, `failover_deadline`, or `published.next()`.

2. **Drain active streams and lifecycle webhooks cleanly on `SIGTERM` (`ingest/src/lib.rs`, `ingest/src/stream.rs`, `ingest/src/router.rs`).**
   - Track spawned `handle_publish` tasks and pass a shutdown watch/token into `handle_publish`. On server shutdown, break the RTMP accept loop, signal all active sessions to finish (`ended_reason = "shutdown"`), emit `stream.ended`, await active session drains, and flush the event-webhook delivery queue within a bounded shutdown deadline before calling `moq_client.close().await`.

3. **Bound shared MoQ origin cache and recover cleanly from queue drops (`ingest/src/config.rs`, `ingest/src/lib.rs`, `ingest/src/sink.rs`, `ingest/src/stream.rs`).**
   - Add `[moq].cache_capacity_bytes` (default 256 MiB; `0` leaves capacity unbounded) and construct one shared `moq_net::cache::Pool` in `ingest/src/lib.rs` passed via `Runtime` and `moq_tokio::origin::spawn_config` (assigning `config.pool = pool.clone()` on `moq_net::origin::Config::default()`, since `Config` is `#[non_exhaustive]`) instead of unbounded `moq_tokio::origin::spawn()` per stream.
   - Associate drop recovery with the exact position of the gap in the target queue: track `dropped_since_last_send: bool` per `RunningTarget` in `handle_publish` and carry an in-band `discontinuity: bool` marker on `SinkInput::Message` (set on the first message that successfully enqueues after one or more `try_send` drops) so the sink finishes or skips pre-drop queued messages and enters keyframe-aligned priming (`needs_prime = true`, re-sending cached sequence headers on the next video keyframe) strictly at the gap rather than prematurely on an older queued keyframe. Log drops with rate-limiting (`tracing::warn!`).
   - Guard audio-only hot-attach priming in `ingest/src/sink.rs` (`let ready = if cache.has_video_header()`) so a stream that has already received any video tag waits for its video header + keyframe rather than priming on audio mid-startup.

4. **Stop auth retry storms and bound event webhooks (`ingest/src/target.rs`, `ingest/src/sink.rs`, `ingest/src/router.rs`, `ingest/src/metrics.rs`).**
   - Add `TargetState::Failed` (serialized as `"failed"`). Transition permanently rejected targets (`dialer.prepare` errors, HTTP 401/403, `MoqError::Unauthorized`/`Forbidden`, explicit RTMP auth denials such as auth-rejected connect/publish codes) to `TargetState::Failed` and stop reconnecting while still notifying the supervisor so `all_running_unhealthy` promotes standby legs. Keep generic or transient RTMP publish rejections (such as `NetStream.Publish.BadName` while a prior session releases its key) retryable with backoff.
   - Replace detached `tokio::spawn` fan-out in `Router::emit_event()` with a bounded FIFO event queue (sized generously relative to `max_streams`, e.g. at least `max_streams.max(4096)` slots) drained by a bounded worker pool (e.g. 64 concurrent HTTP deliveries), exposing a flush/shutdown handle awaited by step 2 within the shutdown deadline. Only drop events if the queue itself overflows under sustained overload, logging a warning and incrementing a new `moq_ingest_webhook_errors_total` Prometheus counter (also incremented on failed HTTP deliveries).

5. **Harden admin authentication and add `--check-config` (`ingest/src/admin.rs`, `ingest/src/lib.rs`, `ingest/src/main.rs`).**
   - Replace `provided == Some(expected)` in `check_auth` with a constant-time byte comparison.
   - Emit a `tracing::warn!` on startup when `admin.bind` is non-loopback and `admin.token` is `None`.
   - Add `--check-config` to `Cli` in `ingest/src/main.rs` (parsing `config.toml` and validating all static route URLs/targets, exiting `0` on valid config or non-zero with error details without binding sockets). Coordinate with `usage-rs` if [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) has landed.

6. **Validation.**
   - Add integration/unit tests in `ingest/tests/integration.rs` and `ingest/src/` covering: duplicate `stream_id` takeover (predecessor stops its targets before replacement dials without spinning, replacement stays visible in `/v1/streams` and receives `/v1/break-glass`), `SIGTERM` graceful drain flushing `stream.ended` webhooks across concurrent streams, permanent auth failure stopping retries in `TargetState::Failed` while transient RTMP `BadName` remains retryable, queue-full drop with a pre-drop keyframe already queued still re-priming strictly after the gap, and `--check-config` pass/fail exit codes.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`).

Public API: adds `"failed"` variant to `TargetState` JSON in `GET /v1/streams`, optional `[moq].cache_capacity_bytes` config key, `moq_ingest_webhook_errors_total` metric, and `--check-config` CLI flag (`moq-ingest` is `publish = false`). Wire: none.

## Related

- [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) - also edits `ingest/src/main.rs`
- [Replace ingest/src/cache.rs with upstream moq-rtmp HeaderCache](/quest/m1/simplify/ingest-cache-upstream.md) - replaces `ingest/src/cache.rs`
- [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md) - removes unused `TargetSpec.required` and dead sink modules
- [Drop curl from ingest/Dockerfile, add --healthcheck, and pin CloudFormation source fallback](/quest/m1/dep-trim/ingest-docker-and-aws-deps.md) - adds `--healthcheck` to `ingest/src/main.rs`
