# [S] Fix flaky RTMP rotation race test and Windows healthcheck test

## Goal

Eliminate the cross-socket loopback race in `rotating_credentials_stops_the_old_publisher_before_republishing` (`ingest/tests/main/integration.rs`, [#237](https://github.com/moq-dev/obs/issues/237)) by proving the "old worker dropped and joined before replacement dial starts" invariant deterministically in `ingest/src/stream/test.rs`, and fix the Windows Winsock failure (`os error 10106`) in `healthcheck_cli_reports_healthy_and_unhealthy_admin_endpoints` ([#244](https://github.com/moq-dev/obs/issues/244)).

Non-goals: changing runtime teardown ordering, adding sleeps or retries to mask the flake, or relaxing assertions before deterministic proof exists.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Prove teardown-before-dial directly via a synchronizing in-memory dialer in `ingest/src/stream/test.rs` while keeping a race-free loopback smoke test in `ingest/tests/main/integration.rs`, and preserve `SystemRoot` on Windows in the healthcheck CLI test (rejected: adding a sleep in the loopback test; leaving `#237` and `#244` bundled behind production runtime changes).

Steps:

1. **Prove single-active-publisher teardown ordering deterministically (`ingest/src/stream/test.rs`).**
   - Add a synchronizing in-memory dialer test (using a shared active-slot counter / drop-barrier per publisher slot) that asserts the previous worker's output/handle is dropped and joined *before* the replacement dial is invoked.
   - Add regressions for: cancellation during connect, failed replacement dial, repeated credential rotation, duplicate credentials, and concurrent `Targets::sync` / `StreamRegistry::update_targets` calls—asserting at most one active publisher per slot and that retired workers never write after replacement.

2. **Remove the cross-socket EOF/accept race from the loopback integration test (`ingest/tests/main/integration.rs`).**
   - Keep `rotating_credentials_stops_the_old_publisher_before_republishing` as an end-to-end loopback reconnect smoke test verifying the replacement handshake, header replay, media delivery, and that the old connection reaches EOF cleanly—without asserting cross-socket TCP FIN vs. `server.accept()` wakeup ordering.

3. **Fix Windows Winsock initialization in the healthcheck CLI test (`ingest/tests/main/integration.rs`).**
   - In `healthcheck_cli_reports_healthy_and_unhealthy_admin_endpoints`, preserve `SystemRoot` (when `#[cfg(windows)]`) across `cmd.env_clear()` alongside `SSL_CERT_FILE` so Winsock loads its provider on Windows without leaking `MOQ_INGEST_*` environment variables.

4. **Validation.**
   - Run `just ci` (`cargo clippy`, `cargo nextest`, `cargo deny`). Verify the healthcheck CLI test on Windows if a Windows host is available, and stress-run the new deterministic rotation tests.

Public API: none. Wire: none.

## Closes

- [#237](https://github.com/moq-dev/obs/issues/237) - replace cross-socket EOF/accept race with deterministic teardown-before-dial proof
- [#244](https://github.com/moq-dev/obs/issues/244) - preserve `SystemRoot` on Windows in the healthcheck CLI test

## Related

- [Harden moq-ingest publish admission, takeover, and RTMP drain](/quest/m0/ingest-publish-lifecycle-and-drain.md) - hardens the production publish/takeover/drain lifecycle alongside these deterministic tests
