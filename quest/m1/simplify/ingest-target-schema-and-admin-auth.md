# [S] Reject cross-protocol TOML target fields and enforce moq-ingest admin auth via router middleware

## Goal

Eliminate two concrete fail-open / silent-misconfiguration gaps in `moq-ingest` while shrinking boilerplate: reject cross-protocol TOML target fields (`stream_key` on `kind = "moq"`, `broadcast` on `kind = "rtmp"`) in `StaticTarget::validate()` / `expand_static_target` while keeping exact TOML line-number reporting intact, and move per-handler `check_auth` calls in `ingest/src/admin.rs` onto an Axum `route_layer` so every non-probe route is bearer-authenticated by construction.

Non-goals: refactoring `ingest/src/stream.rs`, `ingest/src/sink.rs`, `EventQueue`, or lock types; changing runtime JSON target payloads or HTTP route paths/responses.

## Plan

Decided 2026-12-26 (W8-P6 audit, post-prune):
- Keep `StaticTarget` deserializing as a flat `#[serde(deny_unknown_fields)]` struct (changing `broadcast` to `Option<String>` so even an explicit `broadcast = ""` on `kind = "rtmp"` is caught) and reject cross-protocol fields in `StaticTarget::validate()` / `expand_static_target` with exact `routes[i].targets[j]` context rather than switching to an internally tagged serde enum (`#[serde(tag = "kind")]`): serde buffers internally tagged tables after `toml`'s span tracking ends, which would regress line numbers on typos in later `[[routes.targets]]` entries and break `unknown_keys_are_errors_at_every_level` when `kind` is absent. Deduplicate `default_group()` into `ingest/src/target.rs`.
- Move bearer authentication in `ingest/src/admin.rs` from repeated per-handler `check_auth(&headers, ...)` guards onto a protected Axum sub-router with `.route_layer(axum::middleware::from_fn_with_state(state.clone(), require_bearer_auth))` (zero new Cargo dependencies; `axum` 0.8 already includes `tower`) so future `/v1/*` routes cannot default to unauthenticated.

Steps:

1. **Reject cross-protocol `StaticTarget` fields and deduplicate `default_group()` (`ingest/src/config.rs`, `ingest/src/target.rs`, `ingest/src/router.rs`).**
   - Deduplicate `default_group()` into `ingest/src/target.rs` (removing the copy in `ingest/src/config.rs`).
   - Change `StaticTarget::broadcast` from `String` to `#[serde(default)] pub broadcast: Option<String>` while keeping `#[serde(deny_unknown_fields)]` on `StaticTarget` so `toml::de::Error` keeps exact per-key line numbers and `unknown_keys_are_errors_at_every_level` passes unchanged.
   - In `router::expand_static_target` (called by both `StaticTarget::validate()` with `routes[i].targets[j]` context and `Router::match_static()`):
     - For `kind = "moq"`: reject `tmpl.stream_key.is_some()` (`stream_key is only valid for kind = "rtmp"`) and interpolate `tmpl.broadcast.as_deref().unwrap_or_default()`.
     - For `kind = "rtmp"`: reject `tmpl.broadcast.is_some()` (`broadcast is only valid for kind = "moq"`).

2. **Enforce admin bearer auth structurally via Axum router middleware (`ingest/src/admin.rs`).**
   - Split `admin::router(state)` into:
     - Public routes: `/healthz` (and `/readyz` once [Add live RTMPS TLS certificate reload (SIGHUP) and graceful /readyz drain mode to moq-ingest](/quest/m1/ingest-tls-reload-and-drain.md) lands).
     - Protected routes: `/metrics`, `/v1/streams`, `/v1/streams/{id}/targets`, `/v1/streams/{id}`, `/v1/break-glass` (and `/v1/drain` if present), wrapped with `.route_layer(axum::middleware::from_fn_with_state(state.clone(), require_bearer_auth))`.
   - Remove `headers: HeaderMap` and the repeated `if let Err(resp) = check_auth(...)` blocks from every protected handler, and deduplicate the shared metric-increment + registry-notify + JSON response tail of `set_break_glass` / `clear_break_glass`.

3. **Validation.**
   - Extend `ingest/src/config/test.rs` and `ingest/tests/startup.rs` to verify `kind = "moq"` rejects `stream_key`, `kind = "rtmp"` rejects `broadcast` (including `broadcast = ""`), unknown `kind` fails cleanly, a typo in a second `[[routes.targets]]` entry still reports that key's exact line, and all shipped configs (`ingest/config.example.toml`, `ingest/examples/*.toml`) pass `ingest/tests/examples.rs`.
   - Verify bearer auth middleware rejects missing/wrong tokens with `401 Unauthorized` across `/metrics` and all `/v1/*` routes while keeping `/healthz` (and `/readyz` if present) accessible without a token.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`).

Public API: `Config::validate()` rejects cross-protocol keys (`stream_key` on `kind = "moq"`, `broadcast` on `kind = "rtmp"`) on TOML `[[routes.targets]]` instead of silently ignoring them (`moq-ingest` is `publish = false`). Wire: none.

## Related

- [Delete dead ingest sink wrappers, unimplemented required flag, and hand-rolled TestEncoder](/quest/m1/simplify/dead-code-and-test-encoder.md) - removes unused `required: bool` from `StaticTarget` and `TargetSpec`
- [Add live RTMPS TLS certificate reload (SIGHUP) and graceful /readyz drain mode to moq-ingest](/quest/m1/ingest-tls-reload-and-drain.md) - adds `/readyz` (public) and `/v1/drain` (protected) in `ingest/src/admin.rs`
