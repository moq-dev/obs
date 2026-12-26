# [S] Fix moq-ingest standby failover blind spots, disconnect hangs, config panics, and webhook redirects

## Goal

Fix the real reliability, hang, and security bugs in `moq-ingest`: ensure automatic standby failover arms after `ApplyBreakGlass`/`UpdateTargets` and steps back when break-glass is cleared, abort stalled RTMP targets promptly on abrupt disconnect/shutdown instead of flushing stale queues, add a write timeout to unauthenticated RTMP `reject()` calls, reject panicking/spinning `FailoverConfig` values at startup, and disable redirects on the webhook HTTP client.

## Plan

Decided 2026-12-26 (`quest-plan/w8-p7-prune-and-decide`, pruning `#155`):
- ✅ Keep only concrete crash, hang, broken-failover, and token-leak fixes; cut the speculative 32-target cap, webhook partial-invalid filtering matrix, `DormantTarget` metadata rebuilds, 1 MiB streaming webhook body reader, multi-state flapping detector, bounded MoQ linger FIFO pool, canonical-identity draining-slot table, and A->B->C `done_tx` chaining (rejected: building extra state machines and defensive knobs beyond observed failure modes).
- ✅ Fix flapping targets by resetting `Backoff` only after a connection stays up past `failover.failover_after()` (so repeated quick drops escalate backoff past `failover_after` and naturally promote standby whenever `reconnect_max_ms > failover_after_ms`, which holds under the `15_000 ms` / `3_000 ms` defaults, with zero extra flapping state machine).
- ✅ Disable all redirects (`reqwest::redirect::Policy::none()`, matching `ingest/src/main.rs:50`) and treat non-2xx (including 3xx) as errors on both routing and event webhooks so `Authorization: Bearer` tokens never leak across redirects.

Steps:

1. **Fix standby failover blind spots and stalled close/flapping backoff (`ingest/src/stream.rs`, `ingest/src/sink.rs`).**
   - Call `update_failover_timer(...)` after initial `reconcile_targets()` and after `UpdateTargets` / `ApplyBreakGlass` reconciles so empty `running` or retained unhealthy targets immediately arm `failover_deadline`.
   - In the `ApplyBreakGlass` arm, reset `auto_promoted = false`, `*failover_active.write().await = false`, `unhealthy_since = None`, and `failover_deadline = None` when clearing/updating break-glass re-enables a previously disabled `TargetRole::Active` target, then reconcile and call `update_failover_timer(...)` (leave `auto_promoted` untouched when an unrelated break-glass change does not re-enable an active target on this stream).
   - In `Worker::run()`, when `self.pump()` returns `Err`, emit `TargetState::Failed` (if permanent) or `TargetState::Reconnecting` **before** awaiting `output.close(false, limit)` (selecting `output.close` on `self.shutdown_rx`).
   - Track connection start time in `Worker::run()` and call `backoff.reset()` only once a session stays up past `self.failover.failover_after()` (instead of resetting immediately on connect).

2. **Abort stalled RTMP targets on abrupt disconnect/shutdown and bound `reject()` writes (`ingest/src/stream.rs`, `ingest/src/lib.rs`).**
   - In `handle_publish` teardown (`ingest/src/stream.rs`), when `terminated || !unpublished || *shutdown.borrow()`, call `target.stop().await` directly instead of blocking in `target.tx.send(SinkInput::Shutdown { unpublished: false }).await` and flushing up to 512 stale frames on a stalled outbound RTMP socket. Keep clean-unpublish draining (`unpublished == true`) for graceful tail flush and MoQ linger (already cancelled on `shutdown.changed()`).
   - Wrap every unauthenticated `Play::reject()` (`ingest/src/lib.rs`) and `Publish::reject()` (`ingest/src/stream.rs`) in `tokio::time::timeout(Duration::from_secs(5), ...)` so half-open/zero-window TCP peers cannot pin FDs indefinitely.

3. **Reject panicking/spinning `FailoverConfig` values, duplicate static target IDs, and webhook redirects (`ingest/src/config.rs`, `ingest/src/lib.rs`, `ingest/src/router.rs`).**
   - In `Config::validate()`, enforce `target_queue_capacity > 0` (`mpsc::channel(0)` panics on first stream), `reconnect_min_ms > 0` (`Backoff` spins at 0 ms), `reconnect_min_ms <= reconnect_max_ms`, positive `dial_timeout_ms`, `write_timeout_ms`, `cutover_timeout_ms`, and `webhook.timeout_ms`, and unique non-empty `target.id` per `StaticRoute` (preventing silent `HashMap` overwrites in `reconcile_targets()`). Warn at startup when any static route configures a standby target with `reconnect_max_ms <= failover_after_ms`.
   - Configure `.redirect(reqwest::redirect::Policy::none())` on the webhook `reqwest::Client` in `ingest/src/lib.rs` and treat `!resp.status().is_success()` (including 3xx) as an error in both `call_route_webhook()` and `EventQueue`.

4. **Validation.**
   - Add targeted tests in `ingest/` covering: break-glass disabling active targets triggers standby promotion and clearing break-glass steps standbys back down; `UpdateTargets` retaining an unhealthy target arms failover; failed target emits `Reconnecting` before `output.close()` and flapping drops escalate backoff past `failover_after`; abrupt disconnect with a full/stalled RTMP queue finishes promptly; `Play::reject`/`Publish::reject` times out on a stalled peer; `Config::validate()` rejects zero queue capacity / reconnect / timeouts and empty/duplicate static `target.id`s; route and event webhooks fail on 307/308 redirects.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`).

Public API: `Config::validate()` rejects zero `target_queue_capacity`, zero reconnect/timeout values, `reconnect_min_ms > reconnect_max_ms`, and empty/duplicate static `target.id`s; webhook HTTP client disables redirects (`Policy::none()`) and treats 3xx as failures. Wire: none.
