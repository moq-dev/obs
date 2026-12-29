# [S] Make moq-ingest admin API and routing webhook fail closed on invalid payloads

## Goal

Eliminate silent payload corruption, incident-response misfires, and blackholed streams on `moq-ingest`'s JSON API boundaries (`POST /v1/break-glass`, `PUT /v1/streams/{id}/targets`, and the routing webhook `RouteDecision`) without weakening failure isolation or secret redaction:

1. Reject unknown fields, empty overrides, blank group names, caller-supplied `updated_at`, and contradictory disabled+promoted groups on `POST /v1/break-glass`.
2. Reject unknown fields, cross-protocol target fields (`stream_key` on `moq`, `broadcast` on `rtmp`), empty/duplicate/blank-ID target sets, blank groups, and invalid destinations synchronously with HTTP `400`/`422` on `PUT /v1/streams/{id}/targets` before mutating a live stream.
3. Enforce addressable `stream_id`, strict target schemas, and at least one usable destination on `allow: true` routing webhook responses—isolating individual invalid backup legs so a broken backup never takes a healthy primary off air, keeping all parse/validation error messages and logs strictly value-free (never logging raw URLs, `?jwt=`, or stream keys), and strictly preserving terminal denial semantics whenever `"allow": false` is returned.
4. Replace `TargetSpec.group`'s magic `"default"` string sentinel with `Option<String>` so a literal group named `"default"` works and blank group names are rejected.

Non-goals: changing static TOML interpolation or URL credential rules (handled in parallel by `/quest/m0/anti-misuse/ingest-config-and-url-validation.md`), requiring `admin.token` on non-loopback binds, or altering the Enhanced Broadcasting endpoint (`/quest/m1/ingest-enhanced-broadcasting.md`).

## Plan

Decided 2026-12-28 (afk, /quest-afk):
- ✅ Require at least one group in `POST /v1/break-glass` (directing callers to `DELETE /v1/break-glass` to clear) and reject unknown fields, `updated_at`, blank group names, and overlapping `disabled_groups`/`promoted_groups` with `400`/`422` (rejected: continuing to accept typoed or empty `POST` bodies with `200 OK`, which silently wipes active break-glass overrides during incidents).
- ✅ Validate `PUT /v1/streams/{id}/targets` synchronously before sending `StreamCommand::UpdateTargets`, requiring non-empty targets, unique nonblank IDs, nonblank groups, valid destinations, and no unknown/cross-protocol fields (rejected: returning `202 Accepted` and tearing down healthy legs or silently overwriting duplicate IDs in `reconcile_targets`; hard-rejecting standby-only target sets, which conflicts with backup-only deployments).
- ✅ On routing webhooks: (a) inspect `"allow": false` before strict parsing so an explicit denial with extra fields or stray targets is never downgraded into a fallback-eligible error when `fallback_to_static = true`; (b) on `allow: true`, warn (key names only, value-free) on unknown top-level keys rather than hard-rejecting so webhook-first rollouts and metadata fields keep working, while still failing closed on empty `targets` (catching `"target"` typos), invalid `stream_id`, duplicate/blank IDs, and strict `TargetSpec` schemas; (c) isolate per-target destination errors (`resolve_moq()`/`resolve_rtmp()`) by rejecting the publish only when zero usable targets remain, keeping invalid sibling/backup legs for `Worker::run` to report as `failed`; and (d) parse target URLs from `String` with value-free errors so malformed URLs carrying `?jwt=` or RTMP stream keys never reach logs or HTTP responses (rejected: hard-rejecting unknown top-level webhook keys; rejecting the whole publish on a single invalid backup leg, which violates `ingest/README.md`'s failure-isolation guarantee; using `url::Url`'s `Deserialize` error which embeds raw URL strings in logs).
- ✅ Replace `TargetSpec.group: String` (`"default"` sentinel) and `StaticTarget.group: String` with `Option<String>` (`None` falls back to `destination.kind_name()`) (rejected: keeping `"default"` magic aliasing, which makes break-glass targeting `"default"` silently fail).

Steps:

1. **Strict `TargetSpec` schema, value-free URL parsing, `Option<String>` group, and target validators (`ingest/src/target.rs`, `ingest/src/config.rs`, `ingest/src/router.rs`).**
   - Change `TargetSpec.group` (and `StaticTarget.group` in `ingest/src/config.rs`) from `String` (default `"default"`) to `#[serde(default, skip_serializing_if = "Option::is_none")] pub group: Option<String>`. Update `TargetSpec::effective_group()` to return `self.group.as_deref().unwrap_or(self.destination.kind_name())` and delete `default_group()`.
   - Implement strict deserialization for `TargetSpec` via `#[serde(try_from = "RawTargetSpec")]` over a private flat `#[serde(deny_unknown_fields)]` struct (`id: String`, `group: Option<String>`, `role: TargetRole`, `kind: String`, `url: String`, `broadcast: Option<String>`, `stream_key: Option<String>`):
     - Deserialize `url` as `String` (never `url::Url` directly) and parse with `Url::parse(&raw.url).map_err(|err| format!("invalid target url: {err}"))` so `url::Url`'s `Deserialize` error can never quote a secret-bearing URL string into logs or HTTP responses.
     - Reject unknown fields on JSON targets.
     - Reject `stream_key.is_some()` for `kind = "moq"` and `broadcast.is_some()` for `kind = "rtmp"` (even when empty), matching TOML `StaticTarget`'s error text.
     - Reject unknown `kind` values cleanly (without echoing secrets).
   - Add target-list validation helpers in `ingest/src/target.rs`:
     - `validate_target_structure(targets: &[TargetSpec]) -> anyhow::Result<()>`: requires `!targets.is_empty()`, nonblank unique `target.id` across `targets` (eliminating silent `HashMap` overwrite in `stream.rs`'s `reconcile_targets`), and nonblank `target.group` when `Some`.
     - `validate_targets_strict(targets: &[TargetSpec]) -> anyhow::Result<()>`: runs `validate_target_structure` and requires every target's destination to pass `resolve_moq()` / `resolve_rtmp()` (used by `PUT /v1/streams/{id}/targets`).
   - Reject blank `StaticTarget.group` in `Config::validate()` as well.

2. **Strict `POST /v1/break-glass` and `PUT /v1/streams/{id}/targets` (`ingest/src/admin.rs`, `ingest/src/router.rs`).**
   - Add `BreakGlassRequest` (`#[serde(deny_unknown_fields)]`) with `disabled_groups`, `promoted_groups`, and `reason` (omitting `updated_at`), plus `BreakGlassRequest::validate(&self) -> anyhow::Result<()>`:
     - Require `!disabled_groups.is_empty() || !promoted_groups.is_empty()` (error directs callers to `DELETE /v1/break-glass` to clear).
     - Reject empty or whitespace-only group names in either set.
     - Reject any group present in both `disabled_groups` and `promoted_groups`.
   - Use `BreakGlassRequest` on `POST /v1/break-glass`, returning `400 Bad Request` with `Json(ErrorResponse { error })` on validation failure before calling `router.set_break_glass(...)`. Keep `BreakGlassState` for `GET /v1/break-glass`, responses, and `Router` storage.
   - Add `#[serde(deny_unknown_fields)]` to `UpdateTargetsRequest`. In `update_stream_targets`, call `validate_targets_strict(&body.targets)` before `state.registry.update_targets(...)`, returning `400 Bad Request` with `Json(ErrorResponse { error })` on failure without disrupting the live stream.

3. **Failure-isolated, secret-safe routing webhook validation (`ingest/src/router.rs`).**
   - In `call_route_webhook`:
     - Use `err.without_url()` on HTTP send/body errors (matching `EventQueue`).
     - Parse the HTTP 200 body as `serde_json::Value` (mapping JSON syntax errors to a value-free message without quoting the response body):
       - Require a JSON object. If `"allow"` is boolean `false`, honor the terminal denial immediately (never returning a fallback-eligible `Err`!). Extract optional string `"reason"` (logging a value-free warning if non-empty `"targets"` was included) and return `Ok(RouteDecision { allow: false, stream_id: None, reason, targets: Vec::new() })`.
       - Otherwise verify `"allow"` is boolean `true` (rejecting missing/non-boolean `"allow"`). Log a value-free warning naming any unknown top-level keys (keys only, never values) while still allowing them so webhook-first rollouts and metadata fields stay compatible.
       - Parse `stream_id`, `reason`, and `targets` (deserializing each target via strict `TargetSpec` while tagging any parse failure with its target index and a value-free reason, never embedding raw URLs/tokens/keys in the error or log!).
       - Validate `stream_id` (if `Some`): reject empty/whitespace, `"."`, `".."`, or any `/`, whitespace, or control character so every accepted stream is addressable via `/v1/streams/{id}` and `/v1/streams/{id}/targets`.
       - Run `validate_target_structure(&decision.targets)?` (rejects empty `targets` — catching `"target"` typos — plus duplicate/blank IDs and blank groups).
       - Check per-target destinations (`resolve_moq()` / `resolve_rtmp()`): count usable targets and log a value-free warning (naming only `target.id` and the validator reason) for any invalid leg. If **zero** usable targets remain, fail closed by returning `Err("routing webhook returned no usable targets")` so the publish is never accepted into `/dev/null`; otherwise keep all legs in `decision.targets` so healthy legs stream immediately and `Worker::run` reports any invalid backup leg as `TargetState::Failed`, preserving failure isolation.

4. **Tests & docs (`ingest/src/target/test.rs`, `ingest/src/router.rs`, `ingest/tests/main/integration.rs`, `ingest/tests/main/startup.rs`, `ingest/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Update internal Rust test literals constructing `TargetSpec` for `group: Option<String>` and verify literal `group: Some("default".into())` stays `"default"` in `effective_group()` and break-glass matching.
   - Add unit and HTTP integration tests covering:
     - `POST /v1/break-glass`: unknown field (`disable_groups`, `updated_at`) -> `422`, empty `{}` / blank group / overlapping disabled+promoted -> `400` without mutating existing break-glass state.
     - `PUT /v1/streams/{id}/targets`: unknown field / cross-protocol `stream_key` on `moq` / `broadcast` on `rtmp` -> `422`, empty targets / duplicate IDs / blank ID / blank group / invalid URL -> `400` while existing live stream targets keep forwarding uninterrupted.
     - Routing webhook:
       - `allow: true` with typoed `"target"` (empty `targets`), duplicate target IDs, cross-protocol target field, slash/blank `stream_id`, or zero usable targets is rejected (never blackholed).
       - `allow: true` with unknown top-level metadata key (e.g. `"request_id"`) succeeds (with warning).
       - `allow: true` with one valid active target and one invalid standby backup target accepts the publish, streams on the primary, and marks the broken backup `failed` when dialed (failure isolation preserved).
       - `allow: false` with extra fields or stray targets remains a terminal denial even when `fallback_to_static = true`.
       - Secret-redaction test: a malformed webhook target URL carrying `?jwt=SECRET_TOKEN` or `rtmps://host/app/sk_secret_key` fails with a value-free error and neither secret appears in the error or captured tracing logs.
   - Update `ingest/README.md` (documenting `400` validation errors, `DELETE /v1/break-glass` vs `POST`, and strict target/webhook validation), `docs/troubleshooting.md`, and `llms.txt`.
   - Validate with `just ci` (`rust-clippy`, `rust-test`, `rust-lint`, `format`).

Public API: breaking (HTTP `POST /v1/break-glass` rejects unknown fields, `updated_at`, empty bodies, blank groups, and overlapping groups; `PUT /v1/streams/{id}/targets` rejects unknown/cross-protocol fields and invalid/empty/duplicate target sets synchronously with `400`/`422`; routing webhook `allow: true` responses reject empty/duplicate-ID/cross-protocol targets, zero usable targets, and unaddressable `stream_id`; Rust `TargetSpec.group` and `StaticTarget.group` change from `String` to `Option<String>`). Wire: stricter JSON validation on existing admin HTTP and routing webhook payloads; no wire format changes for valid requests.

## Related

- [Enforce fail-closed moq-ingest static config, template interpolation, and target URL rules](/quest/m0/anti-misuse/ingest-config-and-url-validation.md) - parallel `ingest/` quest covering TOML static routes, interpolation, and URL credential validation
- [Serve OBS Enhanced Broadcasting (Multitrack Video) config from moq-ingest](/quest/m1/ingest-enhanced-broadcasting.md) - active PR #200 calls `Router::resolve`; strict `RouteDecision` validation protects it automatically
