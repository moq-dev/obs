# [M] Enforce MoQ Source URL token security, origin-scoped insecure TLS, and consistent plugin defaults

## Goal

Eliminate four silent security and configuration traps in `obs-moq` (`plugin/`) by changing plugin settings contracts to fail closed before the first prebuilt binary release ships:

1. Reject cleartext and malformed `?jwt=` parameters unconditionally in `MoQValidateRelayUrl` even when `token` is empty (closing the documented MoQ Source cleartext-JWT bypass without mutating persisted source settings).
2. Replace boolean `insecure_tls` on `moq_service` with origin-scoped `insecure_tls_origin`, clear hidden debug overrides when switching relay origins in `MoQDock`, and display active TLS verification bypasses in the dock.
3. Default `moq_source`'s `broadcast` property to `""` instead of `"obs/test"`, and rename `moq_source`'s `quic_keylog` property to `keylog` to match `moq_service`.

Non-goals: modifying `moq-source.cpp`'s catalog ranking or audio-switch logic (tracked in `/quest/m1/simplify/source-selection-upstream.md`), changing OBS's standard `server`/`key` service keys, peeling `?jwt=` into `moq_source`'s persisted `bearer_token` (which would break in-place `?jwt=` renewal and leak tokens across `SetInputSettings` URL updates), or attempting to infer omitted `bearer_token` keys across `obs_data_apply` merges inside `MoQService::Update`.

## Plan

Decided 2026-12-28 (afk, /quest-afk):
- ✅ Replace boolean `insecure_tls` on `moq_service` with `insecure_tls_origin` (`scheme://host[:port]` string, default `""`) that fails closed on malformed values and leaves TLS verification enabled whenever `server`'s normalized origin does not match, plus clear `insecure_tls_origin`/`keylog`/`protocol_version` on origin change in `MoQDock` and display active `insecure_tls_origin` in the dock UI (rejected: keeping boolean `insecure_tls` with prose warnings to remember turning it off; refusing startup on a non-matching origin, which would break switching back to a production relay via `SetStreamServiceSettings` or `service.json`).
- ✅ Have `MoQValidateRelayUrl` inspect unpeeled `?jwt=` even when `token` is empty (rejecting cleartext `http`/`ws`/`tcp` URLs carrying `?jwt=` and rejecting duplicate/NUL `?jwt=`) without peeling `moq_source`'s `url` into persisted `bearer_token` (rejected: leaving MoQ Source URL-token security as a prose rule in `docs/troubleshooting.md` and `llms.txt`; peeling `moq_source` `?jwt=` into `bearer_token`, because `moq_source` has no in-band token renewal and persisting a peeled token would block pasting a renewed `https://a/?jwt=B` and leak token A on `SetInputSettings { url: "https://b/room" }`).
- ✅ Change `moq_source` default `broadcast` from `"obs/test"` to `""` and rename `quic_keylog` to `keylog`, ignoring legacy `quic_keylog` and `insecure_tls` keys on upgrade so stale dev overrides fail closed (rejected: keeping `"obs/test"` which silently breaks URL-only `CreateInput` and UI pastes; carrying over legacy `insecure_tls`/`quic_keylog` values).

Steps:

1. **Unify unpeeled `?jwt=` checks and add strict origin normalization (`plugin/src/moq-url.h`, `plugin/test/moq-url-test.h`).**
   - Update `MoQValidateRelayUrl(url, token)` so it inspects the query target (`url` before `#`, or `unix:`'s form-decoded `path` query parameter) even when `token` is empty:
     - Return `"Relay URL contains an invalid or duplicate jwt parameter"` whenever a duplicate `jwt` key or an embedded NUL byte in a `jwt` value appears (whether `token` is empty or not).
     - Keep returning `"Remove the URL's jwt parameter before setting a bearer token"` when `token` is non-empty and any `jwt` parameter appears.
     - Return `"Bearer token requires a secure relay URL"` when `MoQIsCleartextScheme(scheme)` (`http`, `ws`, `tcp`) and either `token` is non-empty or an unpeeled `jwt` parameter is present.
   - Add origin helpers in `plugin/src/moq-url.h`:
     - `MoQNormalizeTlsOrigin(std::string_view origin) -> std::optional<std::string>`: accepts only a strict TLS origin (`https`, `wss`, `moqt`, `moql`, or `tls` + `://` + non-empty host + optional numeric port `1..65535`; rejects userinfo `@`, path `/`, query `?`, fragment `#`, wildcards, or whitespace/control chars; requires explicit port for `tls`; lowercases ASCII scheme/host and strips default `:443` for `https`/`wss`/`moqt`/`moql`).
     - `MoQExtractTlsOrigin(std::string_view url) -> std::optional<std::string>`: extracts and normalizes the TLS origin from a full relay URL (stripping userinfo, path, query, fragment), returning `std::nullopt` for cleartext, `unix`, or malformed URLs.
     - `MoQSameRelayOrigin(std::string_view a, std::string_view b) -> bool`: compares normalized origins across all supported schemes (including `unix:` socket path) for `MoQDock` origin-change detection.

2. **Origin-scope `insecure_tls_origin` on `moq_service`, `moq_output`, and `moq_dock` (`plugin/src/moq-service.cpp`, `plugin/src/moq-output.h`, `plugin/src/moq-output.cpp`, `plugin/src/moq-dock.cpp`).**
   - In `MoQService::Properties` and `MoQService::Defaults`: replace `insecure_tls` (bool) with `insecure_tls_origin` (string, default `""`, description noting development-only `scheme://host[:port]` scope). Ignore any leftover legacy `insecure_tls` boolean.
   - In `MoQOutput::Start()`: read `insecure_tls_origin` from `service_settings`:
     - If non-empty, validate with `MoQNormalizeTlsOrigin`. If invalid, fail closed (`reject("Invalid insecure_tls_origin: expected a TLS relay origin (scheme://host[:port])", OBS_OUTPUT_CONNECT_FAILED)`).
     - Enable `config.tls.insecure = true` only when `MoQExtractTlsOrigin(server)` equals the normalized `insecure_tls_origin`, logging `LOG_WARNING("insecure_tls_origin matches %s: accepting any relay certificate", ...)`.
     - If valid but non-matching, keep `config.tls.insecure = false` and log an informational note naming the non-matching origin so typos are immediately diagnosable while production switches stay verified.
   - Expose active `insecure_tls` (and `keylog`) state on `MoQOutput::ConnectionStats` (or a thread-safe accessor) so `MoQDock::UpdateStatus()` shows `TLS verification disabled` (and sets warning styling in the status summary) whenever `insecure_tls_origin` matches the live session.
   - In `MoQDock::StartStream()`: when copying settings from a previous `moq_service`, preserve `insecure_tls_origin`, `keylog`, and `protocol_version` only when `MoQSameRelayOrigin(relay, previous_server)` is true; otherwise reset all three to their safe defaults (`""`, `false`, `""`).

3. **Fix `MoQ Source` default `broadcast` and `keylog` naming (`plugin/src/moq-source.cpp`).**
   - In `moq_source_get_defaults`: set `"broadcast"` default to `""` (not `"obs/test"`) and `"keylog"` default to `false` (replacing `"quic_keylog"`).
   - In `moq_source_properties` and `moq_source_update`: read/expose `"keylog"` instead of `"quic_keylog"` (ignoring legacy `"quic_keylog"` so stale saved settings fail closed to `false`).
   - Keep `url` and `bearer_token` separate without rewriting `settings` in `moq_source_update`: `moq_source_dial` already calls `MoQValidateRelayUrl(ctx->url, ctx->token)` (without retry on failure), which now enforces cleartext and malformed/duplicate `?jwt=` rejection even when `bearer_token` is empty while allowing in-place `?jwt=` renewal and safe `SetInputSettings` URL switches.

4. **Tests & docs (`plugin/test/*`, `plugin/MIGRATE.md`, `plugin/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Update and expand unit tests:
     - `plugin/test/moq-url-test.h`: unpeeled cleartext `?jwt=`, duplicate/NUL `?jwt=` with empty token, `MoQNormalizeTlsOrigin`, `MoQExtractTlsOrigin`, and `MoQSameRelayOrigin` (IPv6, case folding, default `:443`, explicit ports, wildcards/paths/userinfo/cleartext rejection).
     - `plugin/test/moq-output-test.cpp`: `insecure_tls_origin` matching connects to self-signed relay, non-matching origin keeps verification enabled and fails self-signed handshake, malformed `insecure_tls_origin` fails closed before dial, and legacy `insecure_tls: true` is ignored.
     - `plugin/test/moq-source-test.cpp`: empty default `broadcast` follows the URL's own broadcast, `keylog` replaces `quic_keylog` (legacy `quic_keylog` ignored), cleartext `?jwt=` and duplicate/NUL `?jwt=` fail without retry when `bearer_token` is empty, and replacing `https://a/?jwt=A` with `https://a/?jwt=B` or `https://b/room` leaves `bearer_token` empty.
     - `plugin/test/moq-dock-test.cpp` and `plugin/test/obs-moq-test.cpp`: `MoQDock` clears `insecure_tls_origin`/`keylog`/`protocol_version` on relay origin change, keeps them on same-origin path change, and shows the TLS verification disabled warning when active.
   - Document the breaking settings changes in `plugin/MIGRATE.md` and update `plugin/README.md`, `docs/troubleshooting.md` (removing the MoQ Source `?jwt=` bypass caveat and sticky `insecure_tls` warning), and `llms.txt`.
   - Validate with `just ci`, `just plugin test` (TSan), and (on Linux) `nix develop .#obs --command just plugin ci`.

Public API: breaking (`moq_service` replaces `insecure_tls` with `insecure_tls_origin`; `moq_source` defaults `broadcast` to `""`, renames `quic_keylog` to `keylog`, and enforces cleartext/malformed `?jwt=` rejection on `url` even when `bearer_token` is empty). Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - landing these breaking plugin settings changes before the first prebuilt binary release avoids migrating binary users
- [Make @moq/obs scene targeting type-safe and fail closed before mutating OBS](/quest/m0/anti-misuse/js-obs-fail-closed-api.md) - `@moq/obs` resets both `insecure_tls` and `insecure_tls_origin` so the two quests land independently in any order
- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - orthogonal playback cleanup in `moq-source.cpp`
