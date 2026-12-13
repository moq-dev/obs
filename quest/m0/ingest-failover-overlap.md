# [M] Make-before-break cutover, shared sink lifecycle, and media-level tests in moq-ingest

## Goal

Switching active destinations on a live `moq-ingest` stream (via `/v1/break-glass` or `PUT /v1/streams/{id}/targets`) overlaps distinct outgoing and incoming targets until replacements connect and flush headers plus their first keyframe (preventing a multi-second playback gap), stops first when replacing the same destination (avoiding upstream publisher collisions), shares the duplicated reconnect/priming loop across RTMP and MoQ sinks, and is verified end-to-end by consuming actual MoQ media frames in integration tests.

## Plan

Decided 2026-12-12 (maintainer, `/quest-plan`):

- **Cutover overlap semantics:** ✅ overlap distinct destinations, stop-first on same destination (rejected: always overlap even on same-destination rotations; keeping immediate stop-then-start with a two-step break-glass runbook).

Implementation guidance:

- **Make-before-break reconciliation (`ingest/src/stream.rs`):**
  - When `reconcile_targets` removes, disables, demotes, or replaces a running target while spawning one or more replacement active targets targeting *distinct* destinations, move the outgoing targets into a separate draining collection (or key active/draining targets by `(target_id, generation)` so replacing a target under the same `target_id` does not overwrite the draining handle) and keep them visible in the stream's status slice until retired.
  - Signal a per-target "primed" health transition once a sink has connected and flushed its cached metadata, sequence headers, and first keyframe (or first audio frame for audio-only streams).
  - Shut down the overlapping outgoing targets once every distinct-destination replacement reaches the primed state, or when a bounded cutover timeout expires (so an unreachable replacement never pins a retiring target forever).
  - Define same-destination identity on **credential-stripped** fields (for MoQ: credential-stripped relay endpoint—scheme, host, port, and normalized path without userinfo or `?jwt=`/query credentials, following `Destination::redacted_endpoint` in `ingest/src/target.rs`—plus broadcast path; for RTMP: resolved scheme, host, port, app, and stream key without query credentials). When a replacement matches the same destination identity (such as rotating an expiring `?jwt=` token), stop the old target before spawning the replacement so the upstream ingest/relay does not kick duplicate publishers.
- **Consolidate sink lifecycle (`ingest/src/sink_moq.rs`, `ingest/src/sink_rtmp.rs`):**
  - Extract the duplicated backoff loop, shutdown watch helper (`wait_for_shutdown`, `backoff_wait`), and keyframe-aligned header-cache priming logic into a shared sink module so RTMP and MoQ sinks cannot drift on reconnect or priming semantics.
- **Media-level integration tests (`ingest/tests/integration.rs`):**
  - Upgrade MoQ assertions beyond `Event::Present` announce checks: subscribe to the announced broadcast, read actual catalog/video/audio frames from the MoQ relay, and verify frame payloads and timestamps match what the RTMP encoder sent.
  - Add cutover tests in both directions (MoQ → RTMP and RTMP → MoQ) asserting the outgoing leg continues forwarding frames while the replacement dials and primes on the next keyframe, plus a same-destination replacement test verifying stop-first behavior and a cutover-timeout test verifying retiring legs still shut down when the replacement fails to dial.

Public API: optional additive cutover timeout field in `ingest` `[failover]` config if needed; existing `/v1/break-glass` and `/v1/streams/{id}/targets` contracts unchanged. Wire: none.

## Related

- [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) - exercises live break-glass cutover visually
