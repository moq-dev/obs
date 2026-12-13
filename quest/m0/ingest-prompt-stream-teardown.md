# [S] Free a moq-ingest stream slot as soon as its publisher leaves

## Goal

When an RTMP(S) publisher unpublishes or disconnects, `moq-ingest` unregisters the stream and frees its `max_streams` slot within about a second, even if its MoQ broadcast had subscribers, so a reconnecting encoder is never refused with "server at capacity".

## Plan

Evidence from [moq-dev/obs#77](https://github.com/moq-dev/obs/pull/77): with the `ingest/demo` launcher (`max_streams = 1`), `bun ingest/demo/smoke.ts` passes, but the stream stays in `GET /v1/streams` for 30 s after its encoder exits. An encoder republishing during that window gets `max_streams capacity reached; rejecting publish`. The relay logs the ingest's publisher session closing exactly 30 s later, then ingest logs `RTMP ingest session finished`. This happens with both `https://` + `tls_disable_verify` and `http://` fingerprint relay URLs. Stopping a source whose broadcast had no MoQ subscribers, with or without break-glass cutovers, unregisters in 0.2 s.

- Reproduce in `ingest/tests/` with a subscriber reading the MoQ broadcast before the publisher leaves, asserting the stream unregisters promptly.
- Find why the MoQ sink's `conn.close().await` (`ingest/src/sink_moq.rs`, `PumpOutcome::Shutdown`) waits for the relay's 30 s timeout after serving subscriptions. If the cause is in `moq-tokio` / `moq-net` session close, file it upstream in `moq-dev/moq` and bound the wait here meanwhile.
- Unregister the stream and free its slot before waiting on sink teardown, or drain targets concurrently instead of one after another (`handle_publish` in `ingest/src/stream.rs`), so one slow sink never holds the slot or idles its siblings.

Public API: none. Wire: none.

## Related

- [Make-before-break cutover, shared sink lifecycle, and media-level tests in moq-ingest](/quest/m0/ingest-failover-overlap.md) - reshapes the same sink shutdown path
