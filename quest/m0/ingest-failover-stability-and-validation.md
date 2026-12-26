# [S] Fix moq-ingest standby failover blind spots, flapping-target resets, and target validation

## Goal

Ensure automatic standby failover reliably promotes when active targets are disabled via break-glass, updated live, stalled closing, or flapping (and cleanly steps back when break-glass is cleared), eliminate startup panics and busy-spin loops from unvalidated `FailoverConfig` values, validate runtime target updates before disrupting live streams, keep active and dormant `TargetStatus` metadata accurate across reconciles, and harden the webhook HTTP client against redirects and unbounded responses.

Non-goals: changing RTMP disconnect draining, MoQ linger pooling, or rejection write timeouts (owned by [Fix moq-ingest disconnect/takeover races, stream-key collisions, and unbounded linger/rejection FDs](/quest/m0/ingest-disconnect-takeover-and-fd-bounds.md)).

## Plan

Decided 2026-12-26 (maintainer, `/quest-review`):
- ✅ `PUT /v1/streams/{id}/targets` enforces a 32-target cap per stream and returns `400 Bad Request` on semantic target validation errors (unsupported scheme, missing RTMP stream key, empty/duplicate `id`, >32 targets); malformed JSON/URL syntax continues returning `422` from axum's `Json` extractor (rejected: no cap; keeping `202 Accepted` on invalid updates).
- ✅ Webhook HTTP client disables all redirects (`reqwest::redirect::Policy::none()`, matching `ingest/src/main.rs:50`) and treats any non-2xx response (including 3xx) as a failure on both routing and event webhooks (rejected: following same-origin redirects).

Root causes identified by static audit across `ingest/src/stream.rs`, `ingest/src/sink.rs`, `ingest/src/config.rs`, `ingest/src/admin.rs`, `ingest/src/router.rs`, and `ingest/src/lib.rs`:
1. **Standby failover never fires after `ApplyBreakGlass` or `UpdateTargets`, and clearing break-glass leaves standbys promoted (`ingest/src/stream.rs:413-485`).**
   - `update_failover_timer()` is only called inside the `health_rx.recv()` select arm (`stream.rs:470`), never after `reconcile_targets()`.
   - When `ApplyBreakGlass` disables all active targets (leaving `running.is_empty() == true`, for which `all_running_unhealthy()` returns `true`) while standbys exist in `dormant`, no `health_rx` event arrives, `failover_deadline` stays `None` forever, and standby targets never promote.
   - Conversely, once break-glass triggers auto-promotion, clearing break-glass (`DELETE /v1/break-glass`) leaves `auto_promoted = true`, so both primaries and standbys keep publishing indefinitely.
   - Similarly, `UpdateTargets` resets `failover_deadline = None` (`stream.rs:418`), so keeping an existing target that is already sleeping in a 15 s `Reconnecting` backoff leaves failover unarmed until its next dial finishes.
2. **Awaiting `output.close()` delays `Reconnecting` emission and blocks shutdown (`ingest/src/sink.rs:241-256`).**
   - When `self.pump()` returns `Err`, `Worker::run()` awaits `output.close(false, limit).await` **before** reporting `TargetState::Reconnecting`, leaving the target falsely `Connected` while closing (e.g. an RTMP close/teardown stall) and not selecting `output.close()` against `self.shutdown_rx`.
3. **Flapping targets reset backoff and suppress standby failover indefinitely (`ingest/src/sink.rs:226-243`).**
   - `Worker::run()` calls `backoff.reset()` (`sink.rs:230`) and emits `TargetState::Connected` (`sink.rs:240`) immediately upon connect without tracking whether the connection survived past a minimum healthy dwell window. A target that accepts connections and drops repeatedly within `< failover_after_ms` loops at `reconnect_min_ms` forever and keeps resetting `failover_deadline = None`, starving standby failover.
4. **Config validation panic/spin holes, unvalidated runtime targets, and stale active/dormant target metadata (`ingest/src/config.rs:33-54`, `ingest/src/admin.rs:120-137`, `ingest/src/router.rs:271-290`, `ingest/src/stream.rs:750-822`).**
   - `Config::validate()` accepts `failover.target_queue_capacity == 0` (`mpsc::channel(0)` panics on the first stream), `reconnect_min_ms == 0` (`Backoff::next_delay()` returns `Duration::ZERO` forever, causing a 100% CPU reconnect storm), zero timeouts (`dial_timeout_ms`, `write_timeout_ms`, `cutover_timeout_ms`, `webhook.timeout_ms`), `reconnect_min_ms > reconnect_max_ms`, and duplicate `target.id`s in a `StaticRoute`.
   - `PUT /v1/streams/{id}/targets` (`admin.rs:120-137`) accepts semantically invalid destinations, empty/duplicate target IDs, or unbounded target lists with `202 Accepted`, tearing down healthy live targets before workers fail on `dialer.prepare()`.
   - `reconcile_targets()` retains existing `RunningTarget` (`stream.rs:752`) when `destination` matches even if `group` or `role` changed, and retains existing `DormantTarget` (`stream.rs:818`) via `dormant.entry(id).or_insert_with(...)` even if its URL, `group`, or `role` changed, leaving `GET /v1/streams` and webhook events stale.
5. **Webhook HTTP client allows redirects, treats unfollowed 3xx as success on events, and reads unbounded response bodies (`ingest/src/lib.rs:59-62`, `ingest/src/router.rs:109-125, 271-290`).**
   - `lib.rs` constructs `reqwest::Client` with default 10-hop redirect following (unlike `main.rs:50`'s `Policy::none()`), allowing redirect-based SSRF or `Authorization: Bearer` leakage; `EventQueue` relies only on `error_for_status()` (which passes 3xx as `Ok`); and `call_route_webhook()` buffers `resp.json().await` with no size cap.

Steps:

1. **Close standby failover blind spots, break-glass clear recovery, and flapping-target resets (`ingest/src/stream.rs`, `ingest/src/sink.rs`).**
   - Call `update_failover_timer(...)` after initial `reconcile_targets()` and after every `UpdateTargets` / `ApplyBreakGlass` reconcile so empty `running` or retained unhealthy targets immediately arm `failover_deadline`.
   - In the `ApplyBreakGlass` arm: reset `auto_promoted = false`, `*failover_active.write().await = false`, `unhealthy_since = None`, and `failover_deadline = None` **only on a re-enable transition** — when at least one configured `TargetRole::Active` target was disabled under the previous `break_glass` (`break_glass.effective_role(spec).is_none()`) and is now enabled under `next_bg` (`next_bg.effective_role(spec).is_some()`). Leave `auto_promoted` untouched when an unrelated break-glass update does not re-enable a previously disabled Active target on this stream. Then reconcile and run `update_failover_timer(...)` so clearing break-glass steps standbys back down without dropping working standbys during unrelated global break-glass changes.
   - In `Worker::run()`, when `self.pump()` returns `Err`, emit `TargetState::Failed` (if permanent) or `TargetState::Reconnecting` **before** awaiting `output.close(false, limit)` (always awaiting the close before redialing so an RTMP socket never overlaps a redial, while selecting `output.close` on `self.shutdown_rx`).
   - Track connection start time in `Worker::run()` and only call `backoff.reset()` once a session stays up past a minimum healthy dwell window (e.g. `dwell = failover.failover_after().max(failover.reconnect_min())`). Keep treating a `Connected` target (including one waiting for its next keyframe to prime) as healthy on initial connect and non-flapping recovery so long keyframe intervals never cause false failovers; mark a target as flapping only after repeated drops shorter than `dwell` (e.g. 2+ consecutive short-lived sessions), withholding failover-timer reset for that flapping target until it remains `Connected` for `dwell`.

2. **Tighten `Config::validate()`, runtime target validation, and active/dormant metadata refreshes (`ingest/src/config.rs`, `ingest/src/target.rs`, `ingest/src/admin.rs`, `ingest/src/router.rs`, `ingest/src/stream.rs`).**
   - Add a shared `validate_targets(&[TargetSpec])` helper enforcing: `targets.len() <= 32`, non-empty unique `id`s, and valid `Destination::resolve_rtmp()` / `resolve_moq()`.
   - In `Config::validate()`, enforce `target_queue_capacity > 0`, `reconnect_min_ms > 0`, `reconnect_min_ms <= reconnect_max_ms`, positive `dial_timeout_ms`, `write_timeout_ms`, `cutover_timeout_ms`, `webhook.timeout_ms`, and unique non-empty `target.id`s per `StaticRoute` (and `<= 32` targets per static route).
   - Call `validate_targets(&body.targets)` in `admin::update_stream_targets()` before notifying the registry, returning `400 Bad Request` with `ErrorResponse` on semantic validation errors (invalid scheme, missing RTMP stream key, empty/duplicate `id`, >32 targets) without disturbing active targets (malformed JSON / unparseable URL syntax stays `422` via axum's `Json` extractor).
   - In `router.rs`, preserve per-target failure isolation on webhook `RouteDecision.targets`: drop/log duplicate IDs or entries exceeding 32, let individual invalid target specs fail on their own (or filter with `TargetState::Failed`) while valid sibling targets continue streaming, and reject the publish only when the webhook supplied a **non-empty** target list and zero valid targets remain (preserving deliberate `allow: true, targets: []` admissions for later `PUT /v1/streams/{id}/targets` attachment).
   - In `reconcile_targets()`, refresh observable `group`/`role` metadata on retained `RunningTarget`s whose `destination` is unchanged, **and** rebuild/update any `DormantTarget`'s `TargetStatus` whenever its `TargetSpec` changes (`url`, `group`, `role`, `required`) instead of keeping stale metadata via `or_insert_with`.

3. **Harden the webhook HTTP client (`ingest/src/lib.rs`, `ingest/src/router.rs`).**
   - Configure `.redirect(reqwest::redirect::Policy::none())` on `http` in `ingest/src/lib.rs` (matching `ingest/src/main.rs:50`).
   - Treat any non-2xx HTTP status (`!resp.status().is_success()`, including 3xx redirects) as an error in both `call_route_webhook()` and `EventQueue` (logging and incrementing `webhook_errors_total` instead of silently dropping redirected lifecycle events).
   - Read the `call_route_webhook()` response body incrementally with a strict 1 MiB byte cap before deserializing `RouteDecision` with `serde_json::from_slice`, failing closed on oversized bodies.

4. **Validation.**
   - Add unit/integration tests in `ingest/src/` covering:
     - `ApplyBreakGlass` disabling all active targets promotes standby targets after `failover_after_ms`, `DELETE /v1/break-glass` restores primaries and steps standbys back down (`auto_promoted == false`), and an unrelated break-glass update targeting a different group leaves an already auto-promoted standby connected without interruption.
     - `UpdateTargets` retaining an already-reconnecting target arms failover without waiting for the next backoff wake.
     - Primary reconnect with a 4 s+ keyframe interval (longer than `failover_after_ms`) does **not** falsely promote standby; a flapping target dropping repeatedly within the dwell window escalates backoff and triggers standby failover.
     - Failed target emits `Reconnecting` before awaiting `output.close()`.
     - `Config::validate()` rejects `target_queue_capacity = 0`, `reconnect_min_ms = 0`, `reconnect_min_ms > reconnect_max_ms`, zero timeouts, and duplicate static target IDs.
     - `PUT /v1/streams/{id}/targets` rejects semantic errors (bad scheme, missing RTMP key, duplicate ID, >32 targets) with `400 Bad Request` without disturbing active targets, refreshes `group`/`role` on retained active targets, and refreshes URL/`group` on dormant standby targets in `GET /v1/streams`.
     - Webhook `RouteDecision` with one valid and one invalid target keeps the valid target live, an intentional `allow: true, targets: []` response still succeeds, a non-empty list of all-invalid targets is rejected, both route and event webhooks treat HTTP 307/308 redirects as failures (incrementing `webhook_errors_total`), and route webhook rejects >1 MiB bodies.
   - Run `just ci` (`cargo test`, `cargo clippy`).

Public API: `PUT /v1/streams/{id}/targets` caps streams at 32 targets and returns `400 Bad Request` on semantic target errors (invalid scheme, missing RTMP stream key, empty/duplicate `id`, >32 targets) instead of `202 Accepted` (malformed JSON/URL syntax stays `422`); `Config::validate()` rejects zero queue capacity, zero reconnect/timeout values, duplicate static target IDs, and >32 static targets; webhook HTTP client disables redirects (`Policy::none()`) and treats 3xx as failures on both route and event webhooks. Wire: none.

## Related

- [Fix moq-ingest disconnect/takeover races, stream-key collisions, and unbounded linger/rejection FDs](/quest/m0/ingest-disconnect-takeover-and-fd-bounds.md) - shares `ingest/src/stream.rs`, `ingest/src/sink.rs`, and `ingest/src/lib.rs`
