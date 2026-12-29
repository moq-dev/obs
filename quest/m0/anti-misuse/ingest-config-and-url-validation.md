# [S] Enforce fail-closed moq-ingest static config, template interpolation, and target URL rules

## Goal

Turn documented prose warnings and silent configuration traps in `moq-ingest` (`ingest/`) into parse-time, `--check-config`, and startup errors:

1. Enforce the documented `{stream_key}` ban on `kind = "moq"` static targets and reject unknown or malformed `{...}` placeholders in all static target templates.
2. Reject cleartext MoQ target URLs carrying credentials (`?jwt=` or userinfo over `http://`, `ws://`, `tcp://`), reject duplicate/NUL `?jwt=`, and stop silently dropping RTMP target URL query strings, fragments, or blank `stream_key` values.
3. Fail closed in `Config::validate()` on dead or broken static/webhook/capacity configs (`rtmp.max_streams = 0`, blank `webhook.bearer_token`, non-HTTP(S) webhook URLs, `fallback_to_static = true` without `route_url`, `bearer_token` without webhook URLs, blank `routes[].app`, and duplicate or shadowed `[[routes]]`), reject mutually exclusive `--healthcheck --check-config` CLI flags, and log startup warnings when `moq.tls_disable_verify = true` or a static route has only `standby` targets.

Non-goals: changing HTTP admin or routing webhook JSON schemas (handled in parallel by `/quest/m0/anti-misuse/ingest-admin-and-webhook-validation.md`), requiring `admin.token` on non-loopback binds, or editing `ingest/deploy/aws/cloudformation.yaml`.

## Plan

Decided 2026-12-28 (afk, /quest-afk):
- ✅ Reject `{stream_key}` in `kind = "moq"` `broadcast` and `url` templates and reject unknown/unmatched `{...}` placeholders at `--check-config`/startup time (rejected: leaving `{stream_key}` exposure as a comment-only rule in `config.rs`, `config.example.toml`, and `README.md`, or silently sending literal `"{key}"` on placeholder typos).
- ✅ Reject cleartext MoQ URLs (`http`, `ws`, `tcp`) carrying `?jwt=` or userinfo (including `unix:` `path` duplicate/NUL `?jwt=`) while keeping anonymous local `http://127.0.0.1:14443` working, and reject RTMP URL query/fragment with explicit `stream_key` plus empty/whitespace `stream_key` (rejected: silently stripping `?priority=1` from `url` when `stream_key` is set or falling back to URL path parsing on `stream_key = ""`).
- ✅ Reject unreachable/duplicate static routes via exact `(app, stream_key)` subsumption (`(A.app == * || A.app == B.app) && (A.key == * || A.key == B.key)`), while allowing specific routes before a fallback wildcard, and emit a startup warning (not a hard error) when a static route has only `standby` targets so backup-only CloudFormation stacks (`RtmpBackupUrl` without `MoqTargetUrl`, where `RtmpBackupRole` defaults to `standby`) continue booting without CloudFormation churn (rejected: silently ignoring dead shadowed routes; hard-rejecting standby-only static routes, which would crash-loop backup-only CloudFormation deployments).
- ✅ Keep `moq.tls_disable_verify = true` allowed for local/LAN dev relays while logging a startup warning, and reject `--healthcheck` combined with `--check-config` instead of silently ignoring `--check-config` (rejected: restricting `tls_disable_verify` to loopback, which breaks LAN/self-signed relay testing).

Steps:

1. **Template placeholder validation & `{stream_key}` ban on MoQ targets (`ingest/src/router.rs`, `ingest/src/config.rs`).**
   - Add a template validator called from `expand_static_target` (which runs both during `Config::validate()` and at route resolution):
     - Scan `tmpl.url`, `tmpl.broadcast`, and `tmpl.stream_key` for `{` and `}`: reject unmatched/nested braces (e.g. `live/{app`, `live/app}`).
     - For `kind = "moq"`: reject `{stream_key}` in both `url` and `broadcast` with a clear error explaining that MoQ endpoints and broadcast paths are public and logged (use a fixed broadcast name or `[webhook].route_url`); reject any placeholder other than `{app}`.
     - For `kind = "rtmp"`: allow only `{app}` and `{stream_key}`; reject any other placeholder name (e.g. `{key}`, `{streamKey}`) with an error listing the allowed placeholders.

2. **Harden `Destination::resolve_moq()` and `Destination::resolve_rtmp()` (`ingest/src/target.rs`).**
   - In `resolve_moq()`:
     - Inspect `?jwt=` parameters via `url.query_pairs()` (or, for `unix:`, the query portion of the form-decoded `path` query parameter, matching `plugin/src/moq-url.h` and `js/src/obs.ts`):
       - Reject duplicate `jwt` keys or NUL bytes (`\0`) in a `jwt` value (`"MoQ target URL contains an invalid or duplicate jwt parameter"`).
       - On cleartext schemes (`http`, `ws`, `tcp`), reject any `jwt` parameter or non-empty `username()`/`password()` (`"MoQ target URL must use an encrypted scheme when carrying credentials"`). Anonymous `http://127.0.0.1:14443` without credentials remains valid.
   - In `resolve_rtmp()`:
     - Reject any `#fragment` on `url` (`"RTMP target URL must not include a fragment"`).
     - When `stream_key` is `Some(raw)`:
       - Reject empty or whitespace-only `raw` (`"RTMP target stream_key must not be empty; omit stream_key to embed it in url"`) instead of silently falling through to URL path splitting.
       - Reject `url.query().is_some()` (`"RTMP target URL must not include a query string when stream_key is set; append query parameters to stream_key instead"`) instead of silently dropping `?priority=1`.
     - Preserve `Destination::redacted_endpoint()`'s defense-in-depth redaction even on unvalidated structs (`ingest/src/target/test.rs`).

3. **Tighten `Config::validate()`, CLI flags, and startup warning (`ingest/src/config.rs`, `ingest/src/main.rs`, `ingest/src/lib.rs`).**
   - In `Config::validate()`:
     - Require `self.rtmp.max_streams > 0` (`"rtmp.max_streams must be greater than zero"`).
     - Validate `[webhook]`:
       - Reject `webhook.bearer_token.as_deref().is_some_and(|t| t.trim().is_empty())`.
       - For `route_url` and `event_url`, require `matches!(url.scheme(), "http" | "https") && url.has_host()`.
       - Reject `webhook.fallback_to_static && webhook.route_url.is_none()`.
       - Reject `webhook.bearer_token.is_some() && webhook.route_url.is_none() && webhook.event_url.is_none()`.
     - Validate `[[routes]]`:
       - Reject `route.app.as_deref().is_some_and(|a| a.trim().is_empty())`.
       - Check pairwise subsumption against earlier routes (`app_pat` normalized so `None` and `Some("*")` are wildcard; `key_pat` wildcard when `"*"`): reject any later route `j` shadowed by an earlier route `i` where `(i.app is * || i.app == j.app) && (i.key is * || i.key == j.key)`, naming both indices in the error.
   - In `ingest/src/main.rs`: reject `cli.healthcheck && cli.check_config` before running either mode (`anyhow::bail!("--healthcheck and --check-config cannot be used together")`).
   - In `ingest/src/lib.rs`:
     - Log `tracing::warn!("moq.tls_disable_verify is enabled: accepting any MoQ relay certificate")` when `config.moq.tls_disable_verify` is `true`.
     - Log a startup warning when any static route has no `TargetRole::Active` target (noting that matching publishes will wait `failover_after_ms` before auto-promoting standby targets, matching the existing `reconnect_max_ms <= failover_after_ms` startup warning without breaking backup-only CloudFormation stacks).

4. **Tests & docs (`ingest/src/config/test.rs`, `ingest/src/target/test.rs`, `ingest/tests/main/integration.rs`, `ingest/tests/main/startup.rs`, `ingest/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Update the three legacy static-route test fixtures in `ingest/tests/main/integration.rs` (around lines 221, 367, 809) that currently place `{stream_key}` in a MoQ target `broadcast` to use fixed broadcast names (matching `config.example.toml` and PR #85).
   - Verify all shipped configs (`config.example.toml`, `examples/*.toml`, `demo/dual-active.toml`) continue to pass `examples.rs`.
   - Add tests covering:
     - `{stream_key}` rejected in MoQ `broadcast` and `url`, allowed in RTMP `url`/`stream_key`; unknown placeholders (`{key}`, `{streamKey}`) and unmatched braces rejected in all target fields.
     - Cleartext `http://`/`ws://`/`tcp://` MoQ URLs with `?jwt=` or userinfo rejected; duplicate/NUL `?jwt=` rejected (including `unix:` `path`); anonymous `http://127.0.0.1:14443` still accepted.
     - RTMP `url` with `?priority=1` + explicit `stream_key`, `#fragment`, and `stream_key = Some("")` / `"  "` rejected.
     - `max_streams = 0`, blank `webhook.bearer_token`, `ftp://` webhook URL, `fallback_to_static = true` without `route_url`, `bearer_token` without webhook URLs, blank `routes[].app`, duplicate/shadowed routes (and specific-before-wildcard allowed), standby-only static route still accepted by `Config::validate()`, and `--healthcheck --check-config` CLI refusal.
   - Update `ingest/README.md`, `ingest/config.example.toml` (noting `{stream_key}` in MoQ targets is rejected rather than just discouraged), `docs/troubleshooting.md`, and `llms.txt`.
   - Validate with `just ci` (`rust-clippy`, `rust-test`, `rust-lint`, `format`).

Public API: breaking (stricter `Config::validate()`, `Destination::resolve_moq()`, `Destination::resolve_rtmp()`, and CLI flag mutual exclusion: `{stream_key}` in MoQ static targets, unknown `{...}` placeholders, cleartext MoQ credentials, RTMP URL query/fragment with explicit `stream_key` or blank `stream_key`, `max_streams = 0`, misconfigured `[webhook]`, duplicate/shadowed static routes, and `--healthcheck --check-config` now fail loudly). Wire: none.

## Related

- [Make moq-ingest admin API and routing webhook fail closed on invalid payloads](/quest/m0/anti-misuse/ingest-admin-and-webhook-validation.md) - parallel `ingest/` quest covering HTTP admin and webhook JSON validation
- [Serve OBS Enhanced Broadcasting (Multitrack Video) config from moq-ingest](/quest/m1/ingest-enhanced-broadcasting.md) - active PR #200 touches `ingest/src/config.rs`, `lib.rs`, and `main.rs`
