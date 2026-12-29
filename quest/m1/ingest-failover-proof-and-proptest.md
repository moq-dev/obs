# [M] Prove moq-ingest failover state machines with klaw, deterministic simulation, and proptest

## Goal

Verify `moq-ingest`'s core state machines and untrusted-input parsers a second independent way: exhaustively model-check active-standby failover, break-glass override precedence, and overlap cutover against the real Rust transition logic with `klaw`, back it with a seeded deterministic `tokio::time::pause` fault-injection simulation covering Enhanced-RTMP multitrack priming, and add `proptest` invariants (including strict secret non-leakage) over URL, config, template, and GoLiveAPI parsing.

Non-goals: replacing `tokio` with `kio` in `moq-ingest`, adding continuous `cargo-fuzz` cluster infrastructure, or changing `moq-ingest`'s external config/HTTP/RTMP contracts.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Add `klaw` state-machine proofs, seeded `tokio::time::pause` fault-injection simulation, and `proptest` parser/secret-redaction invariants to `moq-ingest` (rejected: skipping formal/property verification and relying only on hand-written example tests).

Steps:

1. **Add `klaw` and `proptest` dev-dependencies (`ingest/Cargo.toml`, `Cargo.lock`).**
   - Add `klaw` (`Apache-2.0`) and `proptest` (`MIT OR Apache-2.0`) under `[dev-dependencies]` in `ingest/Cargo.toml` and verify `cargo deny --locked --offline check licenses bans sources` passes with zero license or ban exceptions.

2. **Model-check failover, break-glass, and cutover transitions with `klaw` (`ingest/src/stream.rs`, `ingest/src/stream/test.rs`).**
   - Factor the pure routing/failover/cutover decision logic in `ingest/src/stream.rs` (`Cutover`, active/standby promotion and step-down, `BreakGlassState` disabled/promoted precedence, and target generation transitions) so both production tasks and `klaw::Machine` drive the exact same Rust transition functions, adding `debug_assert!` invariant checks.
   - Write an exhaustive `klaw::Machine` test in `ingest/src/stream/test.rs` exploring all interleavings of target `Connected`/`Failed`/`Disconnected`, failover timer expiry, `POST`/`DELETE /v1/break-glass`, `PUT /v1/streams/{id}/targets`, `Event::Primed`, and `cutover_timeout_ms`, proving:
     - Break-glass disabled groups are never in the desired active set, any draining disabled publisher retires once replacements prime or `cutover_timeout_ms` fires, promoted groups activate immediately, and clearing break-glass (`DELETE /v1/break-glass`) unwinds cleanly.
     - Active exhaustion with eligible standbys always reaches promotion once `failover_after_ms` elapses (no livelock or orphaned standby).
     - Every overlap `Cutover` retires outgoing targets once all replacements prime or `cutover_timeout_ms` fires, leaving zero duplicate/leaked generations.

3. **Add seeded deterministic simulation for multitrack priming and failure isolation (`ingest/src/sink.rs`, `ingest/src/sink/test.rs`, `ingest/src/stream/test.rs`).**
   - Introduce a small `#[cfg(test)]` in-memory `Output`/dialer seam (backed by `tokio::io::duplex` or an in-memory sink channel driving the real `Worker::pump` and `StreamRegistry` logic without real TCP/UDP sockets, which race under paused Tokio clocks).
   - Build a fast, deterministic `#[tokio::test(start_paused = true)]` simulator driving randomized (seeded) sequences of legacy FLV and Enhanced-RTMP multitrack frames (including timestamp-0 keyframes, multi-track inter-frames, bounded-queue drops/discontinuities, target drops/reconnects, and live break-glass/target swaps).
   - Assert every promoted, hot-attached, or reconnected target receives sequence headers before media, emits zero orphan inter-frames for unprimed video tracks, isolates bad/slow targets without stalling healthy legs, and tears down within `write_timeout_ms` on disconnect or shutdown.

4. **Add `proptest` invariants on untrusted parsers and secret redaction (`ingest/src/target/test.rs`, `ingest/src/config/test.rs`, `ingest/src/multitrack/test.rs`).**
   - **Secret non-leakage**: generate arbitrary high-entropy secret tokens/passwords/stream keys injected into MoQ `?jwt=`, URL userinfo, RTMP target `stream_key`/paths, `admin.token`, `webhook.bearer_token`, and `PostData.authentication`, asserting the secret never appears in redacted endpoints, `TargetView`, error messages, or `ErrorResponse` JSON.
   - **GoLiveAPI generator (`ingest/src/multitrack.rs`)**: generate arbitrary `PostData` dimensions, FPS, GPU lists, bitrates, and track caps, asserting `builtin_config` never panics and every accepted ladder has even dimensions, positive CBR bitrates within `max_aggregate_bitrate_kbps`, and `1..=max_video_tracks` tracks.
   - **Static routes & templates (`ingest/src/config.rs`)**: generate arbitrary route lists and template strings, asserting accepted configs have zero shadowed rules and zero `{stream_key}` interpolation into MoQ URLs or broadcasts, while invalid configs fail closed.

5. **Validation.**
   - Run `just ci` (`cargo clippy`, `cargo nextest`, `cargo deny`, formatting), keeping total `rust-test` runtime fast and deterministic with zero flaky timings.

Public API: none (internal refactoring of pure transition helpers + dev-only tests). Wire: none.

## Required

- [Fix moq-ingest multitrack priming, routing-outage handling, and typed admin validation](/quest/m0/ingest-multitrack-priming-and-validation-fixes.md) - establishes per-track multitrack priming and value-free admin errors verified by the simulation and proptest suites

## Related

- [Replace moq-ingest local E-RTMP track-ID parser with upstream moq-rtmp API](/quest/m1/simplify/ertmp-track-ids-upstream.md) - simulation catches regressions when swapping the local E-RTMP helper for upstream `moq-rtmp`
