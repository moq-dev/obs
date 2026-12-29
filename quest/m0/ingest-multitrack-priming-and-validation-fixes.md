# [S] Fix moq-ingest multitrack priming, routing-outage handling, and typed admin validation

## Goal

Fix the correctness, observability, and API-validation defects surfaced across `moq-ingest` after PRs `#200`, `#207`, and `#210`:

1. Prime Enhanced-RTMP multitrack streams per video track ID in `ingest/src/sink.rs` so hot-attached / standby targets never emit orphan inter-frames for unprimed sibling tracks or retire outgoing `Cutover` publishers before every cached video track has sent a keyframe.
2. Separate routing webhook outages from malformed `allow: true` payloads in `ingest/src/router.rs`: keep static fallback (`webhook.fallback_to_static = true`) for outages (including non-JSON / non-object / missing-or-non-boolean `allow` responses), fail closed on malformed `allow: true` payloads (rejecting RTMP publishes with `routing error`), bound `call_route_webhook` response bodies at 64 KiB, clamp `Router::authorize`'s webhook timeout below `POST /v1/multitrack-config`'s 4 s deadline, and surface routing outages cleanly as `"Routing service unavailable."` (instead of `"Stream key rejected."`) on `POST /v1/multitrack-config`.
3. Log value-free `tracing::warn!` diagnostics on `config_webhook_url` failures and invalid `GoLiveConfig` rejections in `ingest/src/multitrack.rs`.
4. Replace English error-substring matching in `ingest/src/admin.rs` and `ingest/src/router.rs` with a typed JSON object validator in `ingest/src/target.rs` (plus `JsonRejection` mapping on both `PUT /v1/streams/{id}/targets` and `POST /v1/break-glass`) so `422` vs. `400` classification is structural, value-free field/protocol names are preserved in JSON `ErrorResponse` without ever quoting untrusted input, and unify HTTP(S) webhook URL validation (rejecting whitespace, userinfo with guidance to use `webhook.bearer_token`, and `#fragment`) across `webhook.route_url`, `webhook.event_url`, and `multitrack.config_webhook_url` in `ingest/src/config.rs`.

Non-goals: expanding the built-in Enhanced Broadcasting ladder (HEVC/AV1, multi-canvas), adding CloudFormation `[multitrack]` templates, enforcing `admin.token` on non-loopback binds, single-track FLV/RTMP downgrade, or cutting `moq-ingest` `v0.2.0`.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Separate transport/5xx routing outages from malformed `allow: true` payloads: keep static fallback only for outages, fail closed on malformed `allow: true`, and report outages as `"Routing service unavailable."` in `/v1/multitrack-config` (rejected: keeping static fallback on malformed `allow: true` and only patching `multitrack.rs`'s dead error path plus docs).
- ✅ Defer cutting `moq-ingest` `v0.2.0` until after these audit fixes land (rejected: bundling a release quest in this plan).

Steps:

1. **Per-track video priming in `ingest/src/sink.rs` (`Worker::pump`).**
   - Add a small local helper extracting video track IDs from FLV / Enhanced-RTMP video tag headers (`moq_rtmp::Message` exposes `kind` and raw `data` bytes, while `moq-rtmp`'s internal `flv::Tracks` is private; parsing locally avoids blocking this `m0` fix on an upstream `moq-rtmp` release): legacy and single-track E-RTMP video packets use track `0`; E-RTMP `ExHeader` (`data[0] & 0x80 != 0`) multitrack (`packet_type == 6`) `OneTrack` carries the track ID at byte `6`, and `ManyTracks` / `ManyTracksManyCodecs` carry per-subpacket track IDs. Keep the framing parser aligned with `HeaderCache`'s track keys and cover all three multitrack types in unit tests.
   - Track priming state cleanly (resetting it whenever `needs_prime` becomes `true` on initial connect, reconnect, or receiver `discontinuity`):
     - Before the first video keyframe (while `video_seen`), drop frames until a video keyframe arrives with `cache.has_video_header()`. Replay `HeaderCache::snapshot()` anchored to that keyframe's timestamp and record the set of cached video track IDs from the snapshot's video sequence headers as needing a keyframe.
     - For each video packet while any cached video track ID remains unprimed: if it is a keyframe, mark its track ID(s) primed and forward it; otherwise drop non-keyframe packets belonging to any unprimed track ID (for `ManyTracks` / `ManyTracksManyCodecs`, drop if any included track ID is still unprimed) so verbatim RTMP backups never receive orphan inter-frames for unprimed sibling renditions. Forward audio, data, and sequence-header messages normally once the header snapshot has been replayed.
     - Emit `Event::Primed` (allowing `Cutover` in `ingest/src/stream.rs` to retire outgoing publishers) only once every cached video track ID has emitted a keyframe (keeping audio-only priming unchanged).
   - Keep `Cutover`'s existing `cutover_timeout_ms` deadline as the safety bound if a cached video track stops emitting frames mid-cutover.

2. **Separate routing outages from malformed `allow: true` payloads & add `multitrack.rs` diagnostics (`ingest/src/router.rs`, `ingest/src/multitrack.rs`).**
   - Cap `call_route_webhook` response body reads to 64 KiB via chunked reading (matching `multitrack::Service::delegate`'s `BODY_LIMIT`).
   - Split `call_route_webhook` failures into two internal error variants (leaving 401/403 and explicit `allow: false` as denials returning `Ok(RouteDecision { allow: false, .. })`, which never fall back to static routes):
     - `Unavailable` — HTTP send/read failure, timeout, redirect, non-2xx status other than 401/403, body > 64 KiB, invalid JSON (such as a proxy/load-balancer HTTP 200 HTML maintenance page), non-object JSON, or missing/non-boolean `allow`: eligible for `webhook.fallback_to_static = true`; when fallback is disabled, RTMP `resolve()` returns `Ok(RouteDecision { allow: false, reason: Some("routing service unavailable"), .. })` and `Router::authorize()` returns `Err` so `POST /v1/multitrack-config` returns `"Routing service unavailable."`.
     - `InvalidResponse` — `allow: true` with an unaddressable or non-string `stream_id`, non-string `reason`, non-array `targets`, empty `targets` when required (`!allow_empty_targets`), or invalid target schema/destination: never falls back to `[[routes]]`; both RTMP `resolve()` and `Router::authorize()` return `Err` (rejecting RTMP publishes with `routing error`, and returning `"Routing service unavailable."` on `POST /v1/multitrack-config` without leaking internal details to OBS).
   - Clamp `Router::authorize`'s webhook timeout below `POST /v1/multitrack-config`'s 4 s `DEADLINE` (e.g. `timeout.min(DEADLINE.saturating_sub(Duration::from_millis(500)))`) so `webhook.timeout_ms >= 4000` still resolves to `fallback_to_static` or `"Routing service unavailable."` instead of being preempted by `"Configuration request timed out."`.
   - In `multitrack::Service::delegate` and `GoLiveConfig::valid`: log value-free `tracing::warn!` messages naming the transport error (`err.without_url()`), non-2xx status/redirect, body-size limit, JSON syntax failure, or failed `GoLiveConfig` validation check (never logging stream keys, URLs, or response values).

3. **Typed JSON target validation, consistent JSON admin errors & unified webhook URL validation (`ingest/src/target.rs`, `ingest/src/admin.rs`, `ingest/src/router.rs`, `ingest/src/config.rs`).**
   - Add a `pub(crate)` typed JSON parser in `ingest/src/target.rs` that walks each target's `serde_json::Value` object directly (keeping `#[derive(Deserialize)]` on `TargetSpec` for TOML config) and returns a typed error enum separating schema errors (`422`: unknown/missing/wrong-type field names, unsupported `kind`, cross-protocol `stream_key`/`broadcast` — always value-free so invalid inputs like `"role": "<secret>"` are never echoed) from URL parse failures (`400`, value-free without quoting raw URLs).
   - Remove the English `.contains(...)` error-string classifiers from `ingest/src/admin.rs` (`parse_update_targets`) and `ingest/src/router.rs` (`call_route_webhook`).
   - Accept `Result<Json<Value>, JsonRejection>` (or a shared JSON extractor helper) on both `PUT /v1/streams/{id}/targets` and `POST /v1/break-glass` (validating `BreakGlassRequest` fields without quoting input values) so malformed JSON syntax, wrong content types, `422` schema errors, and `400` validation errors all return JSON `ErrorResponse` consistently without leaking credential values.
   - Extract one shared `parse_http_webhook_url` deserializer/validator in `ingest/src/config.rs` (rejecting whitespace, credentials `username`/`password` with an error pointing operators to `webhook.bearer_token`, and `#fragment`, and requiring `http`/`https` with a host) and apply it to `webhook.route_url`, `webhook.event_url`, and `multitrack.config_webhook_url`.

4. **Tests & docs (`ingest/tests/main/integration.rs`, `ingest/src/multitrack/test.rs`, `ingest/src/config/test.rs`, `ingest/src/target/test.rs`, `docs/troubleshooting.md`, `ingest/README.md`, `llms.txt`).**
   - Add a multitrack hot-attach / cutover integration test with interleaved Track 0 inter-frames arriving between Track 1's keyframe and Track 0's keyframe, asserting zero orphan P-frames reach the RTMP backup and `Cutover` waits until both video tracks prime before retiring the old target, plus unit tests for `OneTrack`, `ManyTracks`, and `ManyTracksManyCodecs` track-ID extraction.
   - Add tests covering:
     - Routing webhook timeout/5xx (including `webhook.timeout_ms = 5000`), non-JSON `200` HTML maintenance page, and missing/non-boolean `allow` falling back to `[[routes]]` when `fallback_to_static = true` and surfacing `"Routing service unavailable."` on `POST /v1/multitrack-config` when fallback is off.
     - Malformed `allow: true` routing webhook failing closed (`routing error`) even when `fallback_to_static = true`.
     - Routing webhook response > 64 KiB rejected cleanly.
     - Value-free `tracing::warn!` logs on `config_webhook_url` failures/invalid configs (asserting no secrets appear in logs).
     - Consistent JSON `ErrorResponse` on syntax/content-type `JsonRejection`, `422` schema errors (with value-free field/protocol names and no leaked values), and `400` errors on both `PUT /v1/streams/{id}/targets` and `POST /v1/break-glass`.
     - Whitespace, userinfo (checking guidance to use `webhook.bearer_token`), and `#fragment` rejected on `webhook.route_url` and `webhook.event_url`.
   - Update `docs/troubleshooting.md` (explicitly rewriting line 218–220 so `routing service unavailable` covers outages/non-JSON/missing-`allow` with `fallback_to_static`, while `routing error` covers malformed `allow: true` failing closed), `ingest/README.md` (noting `webhook.bearer_token` in place of URL userinfo and consistent admin JSON errors), and `llms.txt`.
   - Validate with `just ci`.

Public API: minor breaking on misconfigured inputs (`webhook.route_url` and `webhook.event_url` reject whitespace, userinfo in favor of `webhook.bearer_token`, and `#fragment`; malformed `allow: true` routing webhook responses fail closed with `routing error` instead of falling back to `[[routes]]`; `PUT /v1/streams/{id}/targets` and `POST /v1/break-glass` return JSON `ErrorResponse` for `JsonRejection` and `422` errors). Wire: none for valid payloads.

## Related

- [Verify OBS Studio 33 Enhanced Broadcasting end-to-end against moq-ingest](/quest/m1/ingest-enhanced-broadcasting-obs33-verification.md) - exercises multitrack priming and failover against a real OBS 33 publisher
