# [S] Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest

## Goal

`moq-ingest` ships documented, Cargo-tested TOML example configs and setup guidance for teeing and failing over RTMP(S) live streams between MoQ and Amazon IVS, Mux, and Cloudflare Stream, with verified stream-key and query-parameter redaction and no new config schema fields.

## Plan

Migrated from `moq-dev/moq-ingest#2`. Comparison demo harness split out into [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) (`Decided 2026-12-12 (maintainer, /quest-plan)`).

Decided 2026-12-13 (maintainer, /quest-run):

- **Config schema:** ✅ keep the existing `url` + `stream_key` schema with tested `ingest/examples/*.toml` configs and `ingest/README.md` docs (rejected: adding a `preset` enum field on `StaticTarget`).
- **SRT in `moq-ingest`:** ✅ drop SRT from `moq-ingest` for now and compose via `moq import srt` / `moq export srt` (rejected: bidirectional SRT; outbound-only SRT).
- **WHIP in `moq-ingest`:** ✅ drop WHIP teeing from `moq-ingest` for now and rely on `moq import webrtc` (rejected: WHIP ingest + teeing; outbound-only WHIP).

Code verification against `ingest/src/config.rs`, `ingest/src/target.rs`, `ingest/src/router.rs`, and `moq-rtmp`'s `Target::parse` shows `Destination::Rtmp { url, stream_key }` and `StaticTarget` already handle every provider's RTMP(S) URL shape—explicit `:443` / `:5222` ports, TLS SNI, `/app` vs `/live` (with or without a trailing `/`), explicit `stream_key`, and query suffixes such as `?priority=N` (in `stream_key` when split, or on `url` when combined).

Implementation guidance:

- **Provider example configs under `ingest/examples/`** (strictly generic, placeholder secrets only; keep each file minimal by relying on `Config`'s `#[serde(default)]` for `[rtmp]`, `[failover]`, and `[moq]` instead of duplicating `ingest/config.example.toml`):
  - `ingest/examples/ivs.toml`: Amazon IVS using a valid-URL host placeholder (`rtmps://REPLACE-WITH-INGEST-ID.global-contribute.live-video.net:443/app` so `url::Url::parse` succeeds without substitution), explicit `stream_key = "sk_REGION_REPLACE_WITH_STREAM_KEY"`, documenting optional `?priority=<N>` stream takeover suffix on `stream_key`, e.g. `stream_key = "sk_REGION_...?priority=10"`, or on a combined `url` when `stream_key` is omitted.
  - `ingest/examples/mux.toml`: Mux (`rtmps://global-live.mux.com:443/app`, documenting regional hosts and optional plaintext `rtmp://global-live.mux.com:5222/app` non-default port).
  - `ingest/examples/cloudflare-stream.toml`: Cloudflare Stream (`rtmps://live.cloudflare.com:443/live`, noting RTMPS-only and the `/live` app segment).
  - In each single-channel `ingest/examples/*.toml`, set a non-wildcard incoming `[[routes]]` `stream_key` placeholder (e.g. `stream_key = "REPLACE_WITH_INGEST_KEY"` rather than `"*"` or omitted) so a static config carrying a fixed provider `stream_key` never acts as an open relay, and keep the MoQ target's `broadcast` path decoupled from both incoming and provider stream keys (never interpolate a secret stream key into a public MoQ `broadcast` path). Leave `ingest/config.example.toml` unchanged and parse-validated as-is.
  - Default each example to dual-active evaluation (`role = "active"` on both MoQ and provider RTMP legs) with a one-line comment for switching the provider leg to `role = "standby"` for zero-cost automatic failover and `/v1/break-glass` make-before-break cutover.
- **Documentation (`ingest/README.md`)**: add a concise **Provider RTMP(S) Tee Examples** section linking the three configs, contrasting single-channel static configs (non-wildcard incoming `stream_key`, fixed public MoQ `broadcast`, and explicit provider `stream_key`) with multi-broadcaster `[webhook].route_url` routing (mapping incoming keys to public MoQ broadcast names and per-channel provider stream keys), and noting `active` vs `standby` + `/v1/break-glass`.
- **Redaction simplification (`ingest/src/target.rs`)**: simplify `Destination::redacted_endpoint()` (`ingest/src/target.rs:72-86`) by removing the `if stream_key.is_none()` branch and always stripping everything after `/<app>` (since `moq-rtmp` only accepts a single app segment anyway). That prevents embedded keys in `url` from leaking into `/v1/streams` or reconnect logs even when `stream_key` is `Some("")` or a nonempty replacement key.
- **Verification (`ingest/src/target/test.rs` and `ingest/tests/`)**:
  - Parse `ingest/config.example.toml` and every `ingest/examples/*.toml` with `toml::from_str::<Config>`, expand their static routes through `Router` using each route's configured `app`/`stream_key` (asserting the single-channel examples reject unmatched incoming keys), and assert every `Destination::Rtmp` resolves cleanly (`resolve_rtmp()`), preserves expected host/port/app/query, and strips secrets in `redacted_endpoint()`.
  - Add unit tests covering IVS (`:443/app` with split `stream_key = "sk_...?priority=10"` and combined `url = ".../app/sk_...?priority=10"`), Mux (`:443/app` and `:5222/app`), Cloudflare Stream (`:443/live/` trailing slash and combined `/live/<key>`), and embedded-key redaction when `stream_key` is `Some("")` or `Some("replacement")`.
- Keep all docs, configs, and examples strictly generic.

Public API: none. Wire: none.

## Related

- [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) - self-hosted side-by-side latency and break-glass comparison harness split from this quest
