# [S] Drop dead MoQOutput FFI polling and unify plugin relay URL/token validation

## Goal

Stop publish-only `MoQOutput` sessions from requesting receive-bandwidth probing on the wire (`session->recv_bandwidth()`), remove redundant and unused `MoQOutput` FFI calls (`GetReconnectCount()`'s `session->state()` round-trip and `GetIdentity()`'s `route->identity()->text()`), and collapse the duplicated C++ relay URL scheme, cleartext-token, and `unix://` `?jwt=` validation paths (`moq-output.cpp`, `moq-source.cpp`, `moq-dock.cpp`, `moq-dial.h`) into one shared helper in `plugin/src/moq-url.h`.

Non-goals: introducing a shared C++ session-runner abstraction across `MoQOutput` and `moq_source`, changing `MoQWorker`'s threading model, or modifying `moq-ffi` signatures.

## Plan

Decided 2026-12-26 (W8-P6 audit, post-prune):
- Remove `MoQOutput::recv_bandwidth` and `GetIdentity()` outright once `thin-moq-dock` lands: holding `session->recv_bandwidth()` on a publish-only output actively holds receive-estimate probe demand on the MoQ connection (`rs/moq-ffi/src/session.rs`) and polls `receive->rate()` every second for `estimated_recv_rate_*` fields whose only consumer (`recvSpark`) is deleted by `thin-moq-dock`.
- Cache `connects` from `MoQOutput::OnState()` instead of calling `current->state()` again inside `TryGetConnectionStats()` via `GetReconnectCount()` (while continuing to read `raw.version` from `current->stats()` alongside RTT and byte counters so stats remain from one coherent snapshot), eliminating both a redundant FFI `RustBuffer` round-trip and a mutex-release race where stats and reconnect count could come from different sessions.
- Consolidate C++ relay URL validation and redaction into `plugin/src/moq-url.h` (folding `moq-dial.h` if still present) instead of maintaining separate copies across output, source, and `MoQDock`.

Steps:

1. **Unify relay URL validation, scheme labeling, and redaction (`plugin/src/moq-url.h`, `plugin/src/moq-output.cpp`, `plugin/src/moq-source.cpp`, `plugin/src/moq-dock.cpp`).**
   - Add `MoQDialScheme(std::string_view url)`, `MoQIsCleartextScheme(std::string_view scheme)`, and `MoQValidateRelayUrl(std::string_view url, std::string_view token)` (returning an empty string when valid, or an actionable error message) to `plugin/src/moq-url.h`:
     - Enforce one normalized scheme allowlist (`http`, `https`, `ws`, `wss`, `moqt`, `moql`, `tcp`, `tls`, `unix`).
     - When `token` is non-empty, refuse missing/malformed schemes, cleartext schemes (`http`, `ws`, `tcp`), and any `?jwt=` query parameter (including `unix://`'s `path` query target decoded via `MoQQueryValue`).
   - Replace the duplicated scheme/token checks in `MoQOutput::Start()` and `moq_source_dial()`, replace `MoQOutput`'s local `DialSchemeLabel`, and replace `MoQDock`'s `QUrl` cleartext check (plus any `RedactRelay`/`RedactBroadcast` helpers introduced when `thin-moq-dock` lands, adding `MoQRedactBroadcast` in `moq-url.h` only if `thin-moq-dock` introduces a caller) with `moq-url.h`.
   - Delete `plugin/src/moq-dial.h` and `plugin/test/moq-dial-test.cpp` if not already removed by [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md).

2. **Drop dead and redundant `MoQOutput` FFI calls (`plugin/src/moq-output.h`, `plugin/src/moq-output.cpp`).**
   - Remove `MoQOutput::recv_bandwidth` (`session->recv_bandwidth()`), `ConnectionStats::estimated_recv_rate_valid`, and `ConnectionStats::estimated_recv_rate_bps`.
   - Store `uint64_t connects = 0` under `MoQOutput::mutex`, updated from `state.connects` in `OnState()` and cleared in `Reset()`/`Fail()`; read `connects > 1 ? static_cast<int>(connects - 1) : 0` directly in `GetReconnectCount()` and `TryGetConnectionStats()` under the same `mutex` snapshot as `session` (zero extra `current->state()` FFI call).
   - Remove `MoQOutput::identity`, `GetIdentity()`, and the `(*next_route)->identity()->text()` FFI calls in `MoQOutput::Start()`.

3. **Validation.**
   - Extend `plugin/test/moq-output-test.cpp` and `plugin/test/moq-source-test.cpp` (plus unit tests for `moq-url.h`) to verify uniform scheme, cleartext-token, `unix://` `?jwt=`, and redaction behavior across output, source, and dock, and verify cached `GetReconnectCount()` / `TryGetConnectionStats()` across reconnects.
   - Run `just ci`, `just plugin test` (TSan), and `nix develop .#obs --command just plugin ci`.

Public API: none (internal plugin C++ helpers and `MoQOutput` methods). Wire: publish-only `MoQOutput` sessions stop holding `session->recv_bandwidth()` probe demand.

## Required

- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - removes `recvSpark` and `GetIdentity()` callers and rewrites `plugin/src/moq-dock.cpp`

## Related

- [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md) - may already fold `moq-dial.h` into `moq-url.h`
- [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md) - adds cleartext/`?jwt=` validation in `moq-output.cpp` consolidated here
