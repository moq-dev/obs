# [M] Serve OBS Enhanced Broadcasting (Multitrack Video) config from moq-ingest

## Goal

`moq-ingest` exposes an optional, dedicated public HTTP endpoint (`POST /v1/multitrack-config`) implementing OBS Studio's Enhanced Broadcasting (Multitrack Video / GoLiveAPI `2025-01-25`) configuration handshake so stock OBS Studio 33+ can publish zero-plugin GPU simulcast (Enhanced-RTMP multitrack) directly into multi-rendition MoQ broadcasts.

Non-goals:
- Adding Enhanced Broadcasting Config Override wiring to `@moq/obs` (separate follow-up if needed).
- Rewriting or downgrading Enhanced-RTMP multitrack tags into legacy single-track FLV/RTMP for non-E-RTMP backup providers (RTMP forwarding stays verbatim; failover legs for multitrack streams must support E-RTMP multitrack).
- Modifying `moq-dev/moq` (`moq-rtmp` already advertises `CAPS_EX_MULTITRACK`, caches per-track sequence headers in `HeaderCache`, and demuxes E-RTMP multitrack into MoQ catalog renditions).
- Running a separate sidecar binary or exposing the private `admin` listener to public broadcaster traffic.

## Plan

Decided 2026-12-28 (maintainer, `/quest-plan`):
- ✅ Plan Enhanced Broadcasting → `moq-ingest` as the sole quest from the rewrite-spike audit (rejected: planning Rust `obs-moq-core`, `MoQDock` rewrite, `@moq/obs` production controller, NV12/IOSurface `MoQ Source`, or `stream.rs`/CloudFormation trim quests right now).
- ✅ Expose the GoLiveAPI endpoint on a dedicated public HTTP listener (`[multitrack]` with optional `bind`, disabled by default) authenticating broadcasters via `PostData.authentication` (stream key) through `Router::resolve` (rejected: mounting unauthenticated on the private `admin` listener; splitting out a separate binary/service).
- ✅ Ship a built-in GPU-aware MoQ ladder generator (H.264 default, `bframes=0`, 2 s GOP, mapping `PostData.capabilities` to OBS hardware/software encoder IDs + configured public `ingest_url`) with an optional webhook override (rejected: pure proxy to `[webhook]`; static-only ladder in `config.toml`).
- ✅ Keep RTMP forwarding verbatim, verify E-RTMP multitrack → MoQ and `HeaderCache` priming end-to-end, and document that RTMP failover legs must support E-RTMP multitrack (rejected: single-track FLV/RTMP downgrade on legacy backup legs).
- ✅ Keep scope strictly in `moq-ingest` + docs/quickstart (covering `--config-url`, `rtmp_common` services, and `Service: Custom` Config Override); defer `@moq/obs` Config Override integration (rejected: adding a companion `@moq/obs` quest in this plan).

Steps:

1. **Configuration & CLI surface (`ingest/src/config.rs`, `ingest/src/main.rs`).**
   - Add an optional `[multitrack]` section to `Config` (with `#[serde(deny_unknown_fields)]`), disabled unless `multitrack.bind` is set:
     - `bind: Option<SocketAddr>` (CLI `--multitrack-bind`, env `MOQ_INGEST_MULTITRACK_BIND`).
     - `ingest_urls: Vec<Url>` — one or more public RTMP(S) base URLs advertised in `ingest_endpoints[].url_template` (e.g. `["rtmps://ingest.example.com/live"]`, or both `rtmps://` and `rtmp://` so OBS services whose `Server` implies either scheme match an endpoint); required non-empty when `bind` is set unless `config_webhook_url` is set.
     - `app: String` (default `"live"`) — RTMP app name passed to `Router::resolve` when authenticating `PostData.authentication` (must align with each `ingest_urls` entry's app segment when `ingest_urls` is configured).
     - `max_video_tracks: u32` (default `3`, bounded to `1..=10`), `max_aggregate_bitrate_kbps: u64` (default `12_000` kbps, positive) — server-side ceilings intersected with OBS's `preferences` (matching OBS's Kbps units directly).
     - `config_webhook_url: Option<Url>` — optional HTTP endpoint to delegate full `GoLiveApi::Config` generation to (reuses `[webhook].bearer_token`, no redirects, timeout capped below OBS's 5 s `GetRemoteFile` budget).
   - Validate `[multitrack]` in `Config::validate()` (`--check-config`): require each `ingest_urls` entry to use `rtmp://` or `rtmps://` with host and single app segment matching `app` (and no duplicate schemes), require either non-empty `ingest_urls` or `config_webhook_url` when `bind` is set, require positive `max_video_tracks` (`<= 10`) and `max_aggregate_bitrate_kbps`, and reject invalid/whitespace fields.

2. **OBS GoLiveAPI endpoint & GPU-aware ladder generator (`ingest/src/multitrack.rs`, `ingest/src/stream.rs`).**
   - Define serde models matching OBS Studio 33's `GoLiveApi` (`schema_version = "2025-01-25"`):
     - Request `PostData`: `service`, `schema_version`, `authentication` (stream key), `client` (`name`, `version`, `supported_codecs`), `capabilities` (`cpu`, `memory`, `system`, `gpu`), `preferences` (`maximum_aggregate_bitrate` in **Kbps**, `maximum_video_tracks`, `vod_track_audio`, `audio_samples_per_sec`, `audio_channels`, `canvases`). Ignore unknown fields on deserialization so newer OBS releases do not break parsing.
     - Response `Config`: `meta` (`service`, `schema_version`, `config_id`), `status` (`result`: `"success" | "warning" | "error"`, optional `html_en_us`), `ingest_endpoints` (`protocol`: `"RTMP" | "RTMPS"`, `url_template` ending in `/{stream_key}`, optional `authentication`), `encoder_configurations` (`type`, `width`, `height`, `framerate`, `settings`, `canvas_index`), `audio_configurations` (`live`, optional `vod`).
   - Serve `POST /v1/multitrack-config` (plus `GET /healthz`) on the dedicated Axum router with a tight request body limit (e.g. 64 KiB) to bound unauthenticated public traffic. Never log `PostData.authentication` or any returned stream key.
   - Authenticate every request by resolving `(multitrack.app, post_data.authentication)` through `Router::resolve`:
     - On `allow == false` or empty stream key, return HTTP 200 with `status = { result: "error", html_en_us: ... }` (matching OBS's `HandleGoLiveApiErrors` contract so OBS surfaces a clear message rather than a generic network error).
     - On webhook/router error, return `status = { result: "error", ... }` without falling back past explicit denials.
   - Handle OBS's `clientConfigId` query suffix cleanly:
     - Emit an empty `meta.config_id` (`""`) from the built-in generator so OBS does not append `?clientConfigId=...` to the RTMP stream key.
     - In `ingest/src/stream.rs` (`handle_publish`), strip only any `clientConfigId` query parameter from the incoming RTMP `stream_key` before `Router::resolve` (preserving any other query parameters) so webhook-supplied `config_id` values also route cleanly and never leak into `{stream_key}` interpolation.
   - If `config_webhook_url` is configured, forward `PostData` (with `[webhook].bearer_token`, timeout capped at `min(webhook.timeout_ms, 4_000)` ms, no redirects) and return its validated `GoLiveApi::Config`.
   - Otherwise, run the built-in MoQ ladder generator:
     - Select the H.264 OBS encoder ID using an **OS-aware** mapping from `capabilities.system.name` and `capabilities.gpu`:
       - **macOS:** `com.apple.videotoolbox.videoencoder.ave.avc` (fallback `obs_x264`).
       - **Windows:** NVIDIA (`0x10DE`) → `obs_nvenc_h264_tex`, AMD (`0x1002`) → `h264_texture_amf`, Intel (`0x8086`) → `obs_qsv11_v2`, fallback → `obs_x264`.
       - **Linux (and other OSes):** NVIDIA (`0x10DE`) → `obs_nvenc_h264_tex`, AMD (`0x1002`) or Intel (`0x8086`) → `ffmpeg_vaapi_tex`, fallback → `obs_x264` (never Windows-only `h264_texture_amf` or `obs_qsv11_v2`).
     - Apply low-latency MoQ encoder settings per encoder family (`rate_control: "CBR"`, `keyint_sec: 2`, `bf: 0` / `bframes: false`, `repeat_headers: true`, and zero-latency/ULL tune where applicable; `bitrate` in Kbps).
     - Build a descending ABR ladder from `preferences.canvases[0]` (defaulting to `1920x1080@30` if absent), stepping down standard aspect-preserving heights (e.g. source → 720p → 480p/360p) capped by `min(preferences.maximum_video_tracks, config.max_video_tracks)` and fitting within `min(preferences.maximum_aggregate_bitrate, config.max_aggregate_bitrate_kbps)` (both in Kbps, after reserving audio bitrate).
     - Populate `audio_configurations.live` with one AAC track (`track_id: 0`, `channels` clamped to `1..=2`, `bitrate: 128` kbps) and emit one `ingest_endpoints` entry per `multitrack.ingest_urls` item (`protocol`: `"RTMPS"` or `"RTMP"`, omitting `authentication` so OBS injects the broadcaster's stream key into `{stream_key}`).

3. **Server wiring & lifecycle (`ingest/src/lib.rs`).**
   - When `config.multitrack.bind` is set, bind the dedicated TCP listener, spawn the multitrack Axum server in `sessions` with graceful shutdown via `shutdown_rx`, expose `multitrack_addr: Option<SocketAddr>` on `RunningServer`, and log its bound address on startup.
   - Log a prominent warning when `multitrack_addr` binds outside loopback (matching `admin_addr`), since `POST /v1/multitrack-config` carries `PostData.authentication` stream keys over plain HTTP and requires an HTTPS-terminating reverse proxy/load balancer in front of it outside local testing.
   - Keep `admin` listener routes and auth completely unchanged.

4. **End-to-end E-RTMP multitrack & GoLiveAPI verification (`ingest/tests/integration.rs` + unit tests).**
   - Unit tests for `PostData` deserialization (including unknown fields), stream-key auth allow/deny, OS-aware GPU encoder selection (Windows NVIDIA/AMD/Intel, macOS VideoToolbox, Linux NVIDIA/AMD/Intel, and no-GPU `obs_x264` fallback), track/bitrate budgeting in Kbps (including a realistic `maximum_aggregate_bitrate: Some(8000)` case), `clientConfigId` stripping while preserving other query parameters, webhook override (timeout, redirect refusal, error propagation), body-size limit, and secret-free logging.
   - Integration test pushing a multi-rendition Enhanced-RTMP multitrack stream (two video tracks + audio, including a stream key carrying `?clientConfigId=test-id`) into `moq-ingest` and verifying:
     - Routing matches the base stream key cleanly without leaking `clientConfigId` into `{stream_key}`.
     - Both video renditions and audio appear in the published MoQ broadcast catalog.
     - Hot-attach / standby promotion replays all track sequence headers from `HeaderCache` cleanly (and if `ingest/src/sink.rs` priming needs adjustment so multi-track priming does not drop a sibling track's first keyframe before priming settles, fix it cleanly in `sink.rs`).

5. **Docs & agent index (`ingest/config.example.toml`, `ingest/README.md`, `README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Document `[multitrack]` config keys, CLI flags, env vars, `POST /v1/multitrack-config`, and the requirement to terminate HTTPS in front of `multitrack.bind` (binding to loopback or a private interface behind TLS) so stream keys never traverse the internet in cleartext.
   - Document both OBS Studio 33 setup paths in `ingest/README.md` and `README.md`:
     - Platform / `--config-url` flow: explain which listed service + **Server: Auto** setting to select so OBS's `use_rtmps` filter matches the advertised `ingest_urls` scheme (or advertise both `rtmps://` and `rtmp://` in `ingest_urls`), and warn **not** to select a specific third-party regional server (which makes OBS override `ingest_endpoints` and send the stream key to that server).
     - Stock OBS `Service: Custom` flow: fetch the JSON once with `curl` and paste into **Settings → Stream → Enable Multitrack Video → Multitrack Video Config Override**, since OBS 33 skips `DownloadGoLiveConfig` for `rtmp_custom`.
   - Note in `ingest/README.md` and `docs/troubleshooting.md` that RTMP(S) failover targets for Enhanced Broadcasting streams must support Enhanced-RTMP multitrack.
   - Validate with `just ci`.

Public API: additive (`[multitrack]` config section, `--multitrack-bind` / `MOQ_INGEST_MULTITRACK_BIND`, `RunningServer::multitrack_addr`, and `POST /v1/multitrack-config` on the optional multitrack listener). Wire: implements OBS Studio's `GoLiveApi` `2025-01-25` JSON schema over HTTP, and strips OBS's `clientConfigId` stream-key query parameter before routing.
