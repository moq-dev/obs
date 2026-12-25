# [S] Enforce strict moq-ingest config validation and isolate moq.tls_disable_verify

## Goal

Make `moq-ingest` fail closed and fail loud on configuration mistakes at startup instead of silently accepting open-relay typos or failing only during live failover: reject unknown TOML keys, require explicit non-empty `StaticRoute.stream_key` (no implicit wildcard), validate every static route and standby target at boot, reject empty `admin.token` values, warn when no routes or webhook are configured, and isolate `[moq].tls_disable_verify` so it never disables TLS verification on outbound RTMPS targets or HTTPS webhooks.

Non-goals: adding `--check-config`, constant-time admin auth, or `TargetState::Failed` (owned by [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md)), or deleting the dead `required` field (owned by [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Add `#[serde(deny_unknown_fields)]` across all `ingest/src/config.rs` structs and require an explicit non-empty `StaticRoute.stream_key` (`"*"` for intentional wildcards) instead of defaulting omitted keys to wildcard `None`, making typo-to-open-relay misconfigurations unrepresentable (rejected: keeping permissive serde deserialization and implicit `None` wildcard matching).
- ✅ Decouple `[moq].tls_disable_verify` from outbound `rtmp_tls` and the webhook `reqwest` client in `ingest/src/lib.rs` so local self-signed MoQ relay testing keeps outbound RTMPS and webhook TLS verification strict (rejected: sharing one `tls.insecure` config across all outbound clients).

Steps:

1. **Reject unknown TOML fields and implicit wildcard stream keys (`ingest/src/config.rs`, `ingest/src/router.rs`, `ingest/tests/integration.rs`).**
   - Annotate every config struct (`Config`, `RtmpConfig`, `TlsConfig`, `AdminConfig`, `FailoverConfig`, `MoqConfig`, `WebhookConfig`, `StaticRoute`, `StaticTarget`) with `#[serde(deny_unknown_fields)]` so typos such as `streamkey`, `route-url`, or `failover_after` fail parsing with an actionable error instead of silently falling back to defaults.
   - Change `StaticRoute.stream_key` from `Option<String>` (which defaulted to `None` and matched any incoming stream key in `matches_pattern()`) to required `String` (update `router.rs` to match `route.stream_key == "*" || route.stream_key == stream_key`, and update the two `stream_key: None` fixtures in `ingest/tests/integration.rs` to `stream_key: "*".into()`). All shipped configs (`ingest/config.example.toml`, `ingest/examples/*.toml`, `ingest/demo/dual-active.toml`) already specify `stream_key` explicitly.

2. **Add `Config::validate()` and startup checks (`ingest/src/config.rs`, `ingest/src/lib.rs`, `ingest/src/router.rs`).**
   - Add `Config::validate(&self) -> anyhow::Result<()>` invoked at the top of `moq_ingest::start()` before binding sockets (and shared with `--check-config` once [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md) lands):
     - Reject empty or whitespace-only `admin.token` (`Some(t)` where `t.trim().is_empty()`, including `MOQ_INGEST_ADMIN_TOKEN=""`, which today parses as `Some("")` and causes permanent HTTP `401` lockouts because HTTP trims trailing whitespace after `Bearer`).
     - Validate every `[[routes]]` entry: reject empty `stream_key` or empty `targets`, and expand each `StaticTarget` (both `active` and `standby`) using sample placeholders (`app = "live"`, `stream_key = "test-key"`) through `expand_static_target()`, `Destination::resolve_rtmp()` (for `rtmp`), and `moq_net::Path::new()` (for `moq`), catching `kind = "rtmps"` typos, invalid URLs, invalid MoQ broadcast paths, and conflicting RTMP `url` + `stream_key` combinations at boot rather than at first publish or mid-outage failover.
   - Emit a `tracing::warn!` on startup in `moq_ingest::start()` when `config.webhook.route_url.is_none() && config.routes.is_empty()` explaining that all incoming publishes will be rejected with `"no matching route"`.

3. **Isolate `[moq].tls_disable_verify` to the MoQ client (`ingest/src/lib.rs`).**
   - Construct `rtmp_tls` and the `reqwest` webhook client from a clean default `moq_tokio::connect::Config::default().tls.build()` (always verifying system roots) instead of inheriting `moq_connect.tls.insecure`.
   - Apply `config.moq.tls_disable_verify` solely to `moq_connect.tls` before calling `moq_connect.init(...)`.

4. **Validation.**
   - Add unit and integration tests covering: unknown TOML key rejection (including `streamkey` in `[[routes]]`), omitted or empty `StaticRoute.stream_key` rejection, invalid standby `kind`/`url`/`broadcast` failing `moq_ingest::start()` before bind, empty `admin.token` (`""`) failing startup, and `moq.tls_disable_verify = true` still rejecting untrusted/self-signed TLS certificates on the webhook HTTP and outbound RTMPS clients.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`).

Public API: tightens `moq_ingest::config::StaticRoute::stream_key` from `Option<String>` to required non-empty `String` and enables `deny_unknown_fields` on TOML config structs (`moq-ingest` is `publish = false`). Wire: none.

## Related

- [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md) - adds `--check-config`, which reuses `Config::validate()`
- [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md) - removes unused `StaticTarget.required` (which `deny_unknown_fields` continues to accept until deleted)
