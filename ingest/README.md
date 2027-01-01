# moq-ingest

Open-source, self-hosted RTMP(S) ingest router and splitter for **Media over QUIC (MoQ)** and **RTMP(S) failover**.

Run `moq-ingest` on your own edge (AWS, bare metal, Kubernetes) to own your contribution ingress, route broadcasters per stream, convert **RTMP → MoQ right at your edge** (so the WAN hop to your MoQ CDN runs over QUIC with congestion-aware group dropping instead of head-of-line-blocked TCP), and keep a zero-disconnect **break-glass** path to any RTMP(S) provider (AWS IVS, Mux, Cloudflare Stream, custom RTMP).

## Architecture

```
Broadcaster (OBS / Mobile / Hardware Encoder)
        │  RTMPS / RTMP
        ▼
┌──────────────────────────────────────────────────────────┐
│                 moq-ingest (your edge)                   │
│                                                          │
│  RTMP(S) Listener ──► Router (HTTP Webhook / Static)     │
│        │                                                 │
│        ├──► HeaderCache (onMetaData + seq headers)       │
│        │                                                 │
│        ├──► MoQ Sink (isolated bounded queue)            │
│        │      RTMP -> MoQ (FLV demux + QUIC publish)     │
│        │      ──► https://cdn.kixel.ai/… (or any relay)  │
│        │                                                 │
│        └──► RTMP(S) Sink (isolated bounded queue)        │
│               Verbatim RTMP forward (metadata, captions, │
│               E-RTMP multitrack, key queries preserved)  │
│               ──► rtmps://ingest.provider.example/app/…  │
│                                                          │
│  Admin / Break-Glass HTTP API (:8080)                    │
│    /healthz  /metrics  /v1/streams  /v1/break-glass      │
└──────────────────────────────────────────────────────────┘
```

### Key capabilities

- **Edge RTMP → MoQ conversion**: converts legacy RTMP (H.264 + AAC) and Enhanced-RTMP (HEVC, AV1, VP9, Opus, multitrack) into MoQ right on your edge using [`moq-rtmp`](https://github.com/moq-dev/moq/tree/main/rs/moq-rtmp), sending QUIC over the WAN instead of TCP.
- **Verbatim RTMP(S) forwarding**: relays audio, video, `onMetaData`, captions (`onCaptionInfo`), cue points, E-RTMP multitrack, and stream key queries (e.g. `?priority=1`) unchanged except for OBS’s reserved `clientConfigId` parameter.
- **Per-broadcaster routing**: choose which broadcasters go to MoQ, RTMP, or both via an HTTP routing webhook or static TOML config.
- **Failure isolation**: every destination runs on its own task with a bounded queue. If MoQ degrades or goes down, the broadcaster's RTMP connection and any RTMP leg keep streaming uninterrupted while MoQ reconnects with jittered exponential backoff.
- **Zero-disconnect break-glass & active-standby failover**: `moq-ingest` caches each stream's latest `onMetaData` and video/audio sequence headers. Standby targets stay dormant (zero duplicate ingest cost) and can be **hot-attached mid-stream** on the next video keyframe (~1-2 s), either automatically after `failover_after_ms` or instantaneously via `POST /v1/break-glass`, without dropping a single broadcaster.

## Install

Each [`ingest-v*` release](https://github.com/moq-dev/obs/releases?q=ingest-v) publishes a container image and prebuilt binaries, so you do not need a Rust toolchain.

First, create a `config.toml` from [`config.example.toml`](config.example.toml) and fill in your ingest key and MoQ relay URL. The release tarballs and container image do not include an example config, so outside a checkout download it directly:

```bash
curl -fsSL https://raw.githubusercontent.com/moq-dev/obs/main/ingest/config.example.toml -o config.toml
```

### Docker

Supports `linux/amd64` and `linux/arm64`. Pin a version such as `:v0.2.0` in production:

```bash
docker pull ghcr.io/moq-dev/moq-ingest:latest
docker run --rm \
  -p 1935:1935 -p 127.0.0.1:8080:8080 \
  -v "$PWD/config.toml:/etc/moq-ingest/config.toml:ro" \
  -e MOQ_INGEST_CONFIG=/etc/moq-ingest/config.toml \
  -e MOQ_INGEST_ADMIN_BIND=0.0.0.0:8080 \
  ghcr.io/moq-dev/moq-ingest:latest
```

The image runs as uid 10001, which must be able to read the mounted config.

### Prebuilt binary

Available for `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu` (both need glibc 2.34 or newer), and `aarch64-apple-darwin`:

```bash
VERSION=0.2.0 TARGET=x86_64-unknown-linux-gnu
curl -fsSL "https://github.com/moq-dev/obs/releases/download/ingest-v$VERSION/moq-ingest-v$VERSION-$TARGET.tar.gz" | tar -xz moq-ingest
./moq-ingest --config ./config.toml
```

### Nix

On Linux or macOS, run `moq-ingest` directly with your `config.toml`:

```bash
nix run github:moq-dev/obs#moq-ingest -- --config ./config.toml
```

For a declarative NixOS install, add `inputs.obs.url = "github:moq-dev/obs";` to your flake and include this module where `inputs` is in scope:

```nix
({ pkgs, ... }: {
  nixpkgs.overlays = [ inputs.obs.overlays.default ];
  environment.systemPackages = [ pkgs.moq-ingest ];
})
```

## Quickstart

Copy and edit the example config, validate it without starting any listeners, then start `moq-ingest` (or substitute `./moq-ingest` if you installed a release binary):

```bash
cp ingest/config.example.toml ingest/config.toml
# Edit ingest/config.toml with your ingest key, MoQ relay URL, and optional RTMP(S) backup
cargo run --release -p moq-ingest -- --config ingest/config.toml --check-config
cargo run --release -p moq-ingest -- --config ingest/config.toml
```

`--check-config` prints `configuration is valid` and exits 0, or prints the problem and exits 1. Do not combine it with `--healthcheck`.

Stream from OBS or FFmpeg to `rtmp://127.0.0.1:1935/live/<stream-key>`, using the route's `stream_key`. The example config serves one channel; for many broadcasters, set `[webhook].route_url` so each key gets its own broadcast name:

```bash
ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=30 -f lavfi -i sine=frequency=440 \
  -c:v libx264 -preset ultrafast -tune zerolatency -g 60 -c:a aac \
  -f flv "rtmp://127.0.0.1:1935/live/$INGEST_KEY"
```

Confirm that media arrives, not only that the encoder connected:

1. `curl -H "Authorization: Bearer $ADMIN_TOKEN" http://127.0.0.1:8080/v1/streams` lists the stream. Every active target should read `"state":"connected"`, with `messages_forwarded` rising.
2. Watch the MoQ broadcast from the relay with the [`moq` CLI](https://doc.moq.dev/bin/cli), using the target's `url` and `broadcast`:

   ```bash
   moq --connect "$MOQ_URL" --broadcast live/channel.hang fetch catalog.json
   ```

To compare MoQ and RTMP → HLS side by side locally with two active legs, run `nix develop .#demo --command just demo` from the repository root (see [demo/README.md](demo/README.md) and [demo/dual-active.toml](demo/dual-active.toml)).

### OBS Studio 33 Enhanced Broadcasting

Stock OBS 33+ can encode multiple resolutions locally and publish them over a single Enhanced-RTMP connection. Viewers can select a rendition in the MoQ catalog. RTMP(S) failover targets **must support Enhanced-RTMP multitrack** because forwarding preserves every tag.

Dashboards can fetch the key-free GoLiveConfig on their backend and pass it to OBS as a Custom Config Override. The configuration listener does not serve CORS. Include the creator's OS, GPU vendor ID (`capabilities.gpu`), and canvas dimensions and frame rate in the GoLiveAPI request. An empty `gpu` list selects multi-track `obs_x264` software encoding on the creator's CPU.

The configuration listener is disabled until you set `multitrack.bind`. Add this section alongside your normal routes and replace the public server address with your RTMPS endpoint.

```toml
[multitrack]
bind = "127.0.0.1:8081"
app = "live"
ingest_urls = ["rtmps://ingest.example.com/live"]
max_video_tracks = 3
max_aggregate_bitrate_kbps = 12000
```

**Terminate HTTPS before this listener.** Bind to loopback or a private interface behind the proxy. Expose only this listener's `POST /v1/multitrack-config` and `GET /healthz`. Keep the admin API private and disable request and response body logging. Both the configuration POST and the subsequent RTMP publish carry a stream key. Use RTMPS for the media connection over the internet.

The endpoint accepts up to 64 KiB of [GoLiveAPI](https://github.com/obsproject/obs-studio/blob/33.0.3/frontend/utility/models/multitrack-video.hpp) JSON. It resolves `authentication` against the configured `app` (default `live`) using the normal routes or routing webhook. Expect two authorizations per stream. The configuration request has `tc_url: null` and the HTTP peer address, often the reverse proxy. A routing webhook may answer this authorization-only request with `{"allow": true}` and no targets because the later RTMP publish supplies the destinations. The RTMP publish still requires a full strict `allow: true` response with at least one target, all of them usable. A denial returns HTTP 200 with `status.result = "error"` so OBS can display the message.

- Set `ingest_urls` to one public base URL per supported scheme, each ending in exactly `/<app>`. OBS supplies the key for `/{stream_key}`. Advertise both `rtmps://` and `rtmp://` only if both are available.
- The built-in generator picks an H.264 encoder from the reported OS and GPU, falling back to x264 for unknown hardware. It uses CBR, a two-second GOP and no B-frames. It scales down from the first output canvas (default 1920×1080 at 30 fps). The limits above are the defaults. OBS can request fewer video tracks (server range 1–10) or a lower total bitrate in Kbps. Each live or requested VOD AAC track reserves 128 Kbps before video allocation.
- To supply your own complete configuration, set `config_webhook_url` to a trusted HTTPS endpoint under `[multitrack]`. Then `ingest_urls` is optional. The webhook receives the full POST after authorization, uses `[webhook].bearer_token` if set and must return a GoLiveAPI configuration within 64 KiB. It owns encoder selection and budgeting. The server checks the response, refuses redirects and waits at most `min(webhook.timeout_ms, 4000)` ms within a four-second total routing and configuration deadline. Failures produce an OBS error. A nonempty `meta.config_id` makes OBS append `clientConfigId` to the key. Ingest removes only that parameter before routing and interpolation, preserving other query parameters.

#### Listed service and automatic configuration

For a platform listed in OBS (`rtmp_common`), configure its `multitrack_video_configuration_url` or launch OBS with the override **every time** you use this profile.

```sh
obs --config-url https://config.example.com/v1/multitrack-config
```

Under **Settings → Stream**, choose **Show All → Amazon IVS** and **Server → Auto (RTMPS, Recommended)** for the example above. For a private plaintext RTMP test, use **Auto (RTMP)** or **Twitch → Auto (Recommended)** with an `rtmp://` endpoint. OBS filters the returned endpoints by the selected scheme. Enable Multitrack Video (called Enhanced Broadcasting on Twitch), then enter your own ingest key.

**Never select a third-party regional server.** A specific server overrides the returned URL and receives your stream key. Without the launch override, the listed service can also receive your key during configuration. Cancel any fallback to regular streaming and use a separate profile for testing.

#### Custom service and one-time configuration

OBS 33 skips the configuration download for `rtmp_custom`, even with `--config-url`. For **Service → Custom**, set **Server** to your own `rtmps://ingest.example.com/live` and enter your key. Fetch the JSON once with Bash, jq and curl. This example requests x264 with the default canvas. Match the canvas and frame rate to your profile. To request hardware encoding, include `capabilities.system.name` and `capabilities.gpu` with the OBS adapter's numeric `vendor_id`.

```bash
read -rs -p 'Ingest key: ' key
printf '%s' "$key" | jq -Rs '{
  service:"Custom", schema_version:"2025-01-25", authentication:.,
  client:{name:"obs-studio",version:"33",supported_codecs:["h264"]},
  capabilities:{system:{name:"Linux"},gpu:[]},
  preferences:{maximum_aggregate_bitrate:8000,audio_channels:2,
    canvases:[{width:1920,height:1080,framerate:{numerator:30,denominator:1}}]}
}' | curl -fsS --json @- https://config.example.com/v1/multitrack-config |
  jq -e 'select(.status.result == "success" and all(.ingest_endpoints[]; .authentication == null))'
unset key
```

Paste the successful JSON into **Settings → Stream → Enable Multitrack Video → Enable Config Override → Config Override (JSON)**. OBS saves and logs custom overrides, so never paste a configuration containing credentials. Fetch a fresh configuration after changing the encoder, resolution, frame rate or bandwidth settings.

#### HEVC and AV1 (experimental)

The built-in generator only produces H.264. OBS 33.0.0 on Linux also publishes three HEVC or AV1 renditions through a Custom Config Override. Both codecs passed playback and promotion to a second `moq-ingest` on a Radeon RX 9070 and Intel Arrow Lake-S graphics. In each `encoder_configurations` entry of the H.264 override, change `type` and keep the other settings, including `"profile": "Main"`:

| Codec | `type` |
| --- | --- |
| HEVC | `hevc_ffmpeg_vaapi_tex` |
| AV1 | `av1_ffmpeg_vaapi_tex` |

- **Every failover target must accept the codec.** Promoting an H.264-only RTMP server leaves viewers with audio and no video, while `GET /v1/streams` still reports the target as `connected` with no drops. Keep H.264 if any standby is H.264-only.
- Use AV1 widths divisible by 8, such as 848×480. The RX 9070 encoded 852×480 as 856×480 with a dark strip on the right edge.

#### Check every rendition

Both setup paths and live promotion to a second `moq-ingest` were [verified with OBS 33.0.0 and 33.0.3](https://github.com/moq-dev/obs/pull/226) on Linux with Intel VAAPI (`ffmpeg_vaapi_tex`) and x264 (`obs_x264`). Before production, smoke-test unverified encoders on your target hardware—NVENC on Linux (`obs_nvenc_h264_tex`) or Windows AMD AMF (`h264_texture_amf`)—and fall back to `obs_x264` via `config_webhook_url` or Custom Config Override if the encoder and driver are incompatible.

On Windows 11, [both setup paths and live promotion passed](https://github.com/moq-dev/obs/pull/238) with OBS 33.0.3 and three H.264 renditions on NVIDIA NVENC (`obs_nvenc_h264_tex`, GeForce RTX 5060 Ti, driver 621.14) and Intel QSV (`obs_qsv11_v2`, Core Ultra 7 260K integrated graphics, driver 32.0.101.9033). NVENC keeps OBS's default `multipass: "qres"` because disabling it saved no more than a fraction of a frame of latency. On a PC with both GPUs, see [how to choose QSV](../docs/troubleshooting.md#enhanced-broadcasting-on-windows-uses-nvenc-instead-of-intel-qsv-or-logs-qsv-failed-to-load).

On Linux, [both setup paths and live promotion also passed](https://github.com/moq-dev/obs/pull/242) with OBS 33.0.0 and three H.264 renditions on AMD VAAPI (`ffmpeg_vaapi_tex`, Radeon RX 9070, Mesa 26.0.8). On a PC with two GPUs, [set `vaapi_device`](../docs/troubleshooting.md#enhanced-broadcasting-on-linux-uses-the-wrong-gpu) so OBS encodes on the GPU it renders with.

On macOS 27.2.1, [both setup paths and live promotion passed](https://github.com/moq-dev/obs/pull/239) with OBS 33.0.3 and three H.264 renditions on Apple Silicon VideoToolbox (`com.apple.videotoolbox.videoencoder.ave.avc`, M5 Pro). For a listed service, start OBS from a terminal with `/Applications/OBS.app/Contents/MacOS/OBS --config-url <URL>`. For a Custom Config Override, request `system.name` `macOS` and `vendor_id` 4203 (Apple), which the OBS log does not show. Each video track should log `session created with hardware encoding`.

Start streaming a moving scene with audio. In the OBS log, check the encoder, CBR bitrate and keyframe interval for each video track. At 30 fps the built-in two-second interval is 60 frames. With the 1080p example above, expect 1920×1080, 1280×720 and 852×480 plus stereo AAC.

Use your target's relay URL and broadcast name. Compare the dimensions in `video.renditions` and the AAC track in `audio.renditions` with the OBS log. Catalog `bitrate` can be absent or reflect a measured peak. Use the log for the configured rates.

```sh
moq --connect "$MOQ_URL" --broadcast "$BROADCAST" fetch catalog.json
moq --connect "$MOQ_URL" --broadcast "$BROADCAST" export ts |
  ffmpeg -v error -xerror -abort_on empty_output_stream -i - \
    -map 0:v:0 -frames:v 60 -f null - \
    -map 0:v:1 -frames:v 60 -f null - \
    -map 0:v:2 -frames:v 60 -f null - \
    -map 0:a:0 -frames:a 60 -f null -
```

Use one output per expected track so each has its own frame limit, even when the tracks start at different times. Naming each stream makes FFmpeg fail if one is missing. When FFmpeg exits at its frame limits, `moq` may report a broken pipe. Also watch for motion in each rendition since black frames can decode successfully.

For AV1, replace `export ts` with `export fmp4` because the TS export rejects AV1. The catalog lists no dimensions for AV1 renditions, so read them with `ffprobe`.

To check [break-glass promotion](#break-glass--admin-api) through a second `moq-ingest`, start the export against its fresh standby broadcast **before** promoting it. A later join can miss errors in the first group. Check its catalog once live. For an RTMP provider, use its own playback instead. In either case, confirm the original stream ID in `GET /v1/streams` stays the same.

If something fails, see [Troubleshooting](../docs/troubleshooting.md#moq-ingest-problems).

## Command Line

Flags override the config file. [`config.example.toml`](config.example.toml) lists the config keys, and an unknown key is an error.

| Flag | Environment variable | Purpose |
| --- | --- | --- |
| `-c`, `--config <FILE>` | `MOQ_INGEST_CONFIG` | TOML config file |
| `--rtmp-bind <ADDR>` | `MOQ_INGEST_RTMP_BIND` | RTMP(S) listener (default `0.0.0.0:1935`) |
| `--admin-bind <ADDR>` | `MOQ_INGEST_ADMIN_BIND` | Admin API listener (default `127.0.0.1:8080`) |
| `--multitrack-bind <ADDR>` | `MOQ_INGEST_MULTITRACK_BIND` | Optional OBS Enhanced Broadcasting config listener |
| `--admin-token <TOKEN>` | `MOQ_INGEST_ADMIN_TOKEN` | Bearer token for `/v1/*` and `/metrics` |
| `--log-json[=true\|false]` | `MOQ_INGEST_LOG_JSON` | Log as JSON |
| `--check-config` | | Validate the config and exit |
| `--healthcheck` | | Request `/healthz` from the server at the configured admin address, then exit 0 if it answers `200` within 2 s |
| | `RUST_LOG` | Log filter (default `info`) |

Startup and `--check-config` require a nonblank, unique `id` for every target within each static route. Set positive queue capacity, timeouts and reconnect delays, with `reconnect_min_ms <= reconnect_max_ms`. For standby routes, keep `reconnect_max_ms` above `failover_after_ms` so repeated short connections can leave enough time for promotion. A connection that lasts the full failover window resets the backoff.

### Static routes and target URLs

- Set `rtmp.max_streams` above zero. Routes match in order. Give each route a nonblank `stream_key` and omit `app` or set it to a nonblank value. Put specific matches before `"*"` fallbacks. Validation rejects duplicates and any rule fully covered by an earlier rule.
- Static target templates accept `{app}`. RTMP(S) targets also accept `{stream_key}` in `url` or `stream_key`. Prefer `stream_key = "{stream_key}"`: inside `url`, a key with whitespace or a backslash rejects the publish for every target. MoQ URLs and broadcast names reject `{stream_key}` because endpoints and broadcast paths are public and logged. Unknown placeholders and unmatched or nested braces fail validation.
- Target URLs reject whitespace, backslashes, empty userinfo and fragments. Use an encrypted scheme for URL userinfo.
- MoQ rejects `jwt` parameters on `http`, `ws` and `tcp`. A request can have at most one `jwt`, with no NUL bytes. Checks ignore case and strip tabs and line breaks from decoded parameter names. Unix sockets use the query inside the first decoded `path` parameter.
- RTMP(S) URLs reject empty path segments. With an explicit nonblank `stream_key`, end the URL at `/<app>` or `/<app>/` and put any query on the key, such as `key?priority=1`. Otherwise embed both key and query in the URL.
- Startup warns when `moq.tls_disable_verify = true` accepts any relay certificate or when a route has only standby targets. Those routes wait `failover_after_ms` for automatic promotion.

## Routing Webhook Contract

Use HTTP(S) URLs with a host for `route_url` and `event_url`. URLs reject whitespace, fragments, and userinfo. Put credentials in `webhook.bearer_token` instead of URL userinfo. A nonblank `bearer_token` requires one of these URLs or `[multitrack].config_webhook_url`. Enabling `fallback_to_static` requires `route_url`.

Set `[webhook].route_url` to authenticate stream keys and pick per-broadcaster destinations dynamically.

**Request (`POST <route_url>`):**
```json
{
  "app": "live",
  "stream_key": "sk_live_...",
  "tc_url": "rtmps://ingest.example.com/live",
  "peer": "203.0.113.10:54321"
}
```

**Response (`200 OK`):**
```json
{
  "allow": true,
  "stream_id": "channel-42",
  "targets": [
    {
      "id": "moq-primary",
      "group": "moq",
      "role": "active",
      "kind": "moq",
      "url": "https://cdn.kixel.ai/my-project?jwt=...",
      "broadcast": "live/channel-42.hang"
    },
    {
      "id": "rtmp-backup",
      "group": "rtmp",
      "role": "standby",
      "kind": "rtmp",
      "url": "rtmps://ingest.backup.example.com/app/sk_backup_..."
    }
  ]
}
```

Return `{"allow": false, "reason": "invalid key"}` or HTTP `401` or `403` to reject the publish. These denials take precedence over static routes even with `fallback_to_static = true`.

Other non-2xx responses, including redirects, count as webhook failures and can trigger static fallback. Configure final URLs for both routing and event webhooks. The server never follows redirects.

Each target takes these fields, here and in `PUT /v1/streams/{id}/targets`:

| Field | Required | Meaning |
| --- | --- | --- |
| `id` | yes | Name of this target, unique within the stream |
| `kind` | yes | `moq` or `rtmp` |
| `url` | yes | Destination URL |
| `group` | no | Name that break-glass disables or promotes. Omitted groups use the target `kind`; a literal `"default"` is a normal group name |
| `role` | no | `active` (default) or `standby` |
| `broadcast` | no | MoQ only: broadcast name under `url` |
| `stream_key` | no | RTMP only: nonblank key to publish with. Omit it to embed the key in `url`; when set, `url` must end at the app |

Webhook and admin target payloads reject unknown fields, blank IDs or groups, duplicate IDs, empty target lists, and fields belonging to the other protocol. A routing webhook `allow: true` response must contain only usable destinations. A malformed standby target fails the whole approval. The optional `stream_id` must be a nonblank single path segment without whitespace or control characters.

Return a stable `stream_id` to let a reconnecting encoder take over a live slot. If the previous publisher has not exited within two seconds, the server closes the replacement connection.

A clean unpublish frees the live slot and gives RTMP outputs up to one second to flush. A reconnect using the same ID or RTMP destination and key interrupts the flush and waits for the old writers to exit before dialing. This also covers static routes with generated IDs. MoQ can keep serving the finished broadcast to late subscribers without delaying the replacement.

Routing and rejection writes share a separate limit of `min(rtmp.max_streams, 128)` pending requests. At that limit the server closes new publish and play requests before spawning work or contacting the webhook.

## Provider RTMP(S) Tee Examples

Each example tees one channel to MoQ and a provider's RTMPS ingest, and is parsed and routed by `cargo test`:

| Provider | Config | Ingest URL |
| --- | --- | --- |
| Amazon IVS | [`examples/ivs.toml`](examples/ivs.toml) | `rtmps://<ingest-id>.global-contribute.live-video.net:443/app` (optional `?priority=<N>` on the key) |
| Mux | [`examples/mux.toml`](examples/mux.toml) | `rtmps://global-live.mux.com:443/app` (plaintext `rtmp://…:5222/app`) |
| Cloudflare Stream | [`examples/cloudflare-stream.toml`](examples/cloudflare-stream.toml) | `rtmps://live.cloudflare.com:443/live/` (RTMPS only) |

Set the provider key with a nonblank `stream_key`, or omit it and append the key to `url` (`…/app/<key>?priority=10`). When `stream_key` is set, append provider query parameters to that key. Either way, `/v1/streams` and logs show only `scheme://host:port/<app>`.

- **Single channel (static config):** each example matches one incoming `stream_key` (never `"*"`, which would relay any publisher with your provider key), publishes a fixed public MoQ `broadcast` unrelated to either key, and forwards with the provider's `stream_key`.
- **Many broadcasters:** use `[webhook].route_url` to map each incoming key to its own public MoQ broadcast and per-channel provider `stream_key`.
- **Active vs. standby:** the examples run both legs `active` for side-by-side evaluation. Set the provider leg to `role = "standby"` to keep it idle until automatic failover or `POST /v1/break-glass` promotes it.

## Break-Glass & Admin API

On the admin listener, all `/v1/*` and `/metrics` endpoints require `Authorization: Bearer <admin.token>` when configured. `/healthz` stays open for load balancer health probes. Stream keys and `?jwt=` query strings are redacted from every response and log line.

| Endpoint | Description |
| --- | --- |
| `GET /healthz` | Health check (`status`, `active_streams`, `break_glass_active`) |
| `GET /metrics` | Prometheus metrics ([every metric](#metrics)) |
| `GET /v1/streams` | List active streams and per-target health/counters |
| `PUT /v1/streams/{id}/targets` | Validate and hot-replace targets on one live stream without disconnecting the encoder |
| `DELETE /v1/streams/{id}` | Disconnect one live stream |
| `GET /v1/break-glass` | Inspect active global break-glass override |
| `POST /v1/break-glass` | Validate and disable/promote target groups across all live and new streams immediately |
| `DELETE /v1/break-glass` | Clear global break-glass override. An empty `POST` is rejected |

For live break-glass and target updates, outgoing destinations keep receiving media until all new publishers send their cached headers and first keyframe (first audio frame for audio-only streams). The overlap ends after `[failover].cutover_timeout_ms` (default 10,000 ms) even if a replacement is unreachable. Rotating credentials for the same destination stops the old publisher first. During overlap, `GET /v1/streams` can show both generations of a target ID.

**Example: immediately fail all live and new streams from MoQ to standby RTMP:**

```bash
curl -X POST http://127.0.0.1:8080/v1/break-glass \
  -H "Authorization: Bearer $ADMIN_TOKEN" \
  -H "Content-Type: application/json" \
  -d '{
    "disabled_groups": ["moq"],
    "promoted_groups": ["rtmp"],
    "reason": "upstream incident"
  }'
```

**Restore normal routing:**

```bash
curl -X DELETE http://127.0.0.1:8080/v1/break-glass \
  -H "Authorization: Bearer $ADMIN_TOKEN"
```

### Response formats

`GET /healthz`:

```json
{"status": "ok", "active_streams": 1, "break_glass_active": false}
```

`GET /v1/streams`:

```json
{
  "streams": [
    {
      "id": "channel-42",
      "app": "live",
      "peer": "203.0.113.10:54321",
      "started_at": 1766700000,
      "uptime_secs": 42,
      "has_video_header": true,
      "has_audio_header": true,
      "has_metadata": true,
      "failover_active": false,
      "targets": [
        {
          "id": "moq-primary",
          "group": "moq",
          "kind": "moq",
          "role": "active",
          "state": "reconnecting",
          "endpoint": "https://cdn.example.com/my-project [broadcast=live/channel-42.hang]",
          "last_error": "target dial timed out",
          "messages_forwarded": 1260,
          "bytes_forwarded": 7340032,
          "messages_dropped": 0,
          "reconnects": 1
        }
      ]
    }
  ]
}
```

`started_at` is Unix time in seconds. `last_error` is left out when there is none. `failover_active` is true only after an automatic failover, not after a break-glass promotion.

| `state` | Meaning |
| --- | --- |
| `standby` | Waiting to be promoted, not connected |
| `connecting` | Dialing or handshaking |
| `connected` | Forwarding media |
| `reconnecting` | The connection failed; waiting to retry |
| `disabled` | Turned off by break-glass |
| `failed` | A configuration or authorization error that will not be retried |

`PUT /v1/streams/{id}/targets` replaces all of the stream's targets, with the [target fields](#routing-webhook-contract) above:

```json
{
  "targets": [
    {"id": "moq-primary", "kind": "moq", "url": "https://cdn.example.com/my-project", "broadcast": "live/channel-42.hang"}
  ]
}
```

It answers `202` with an empty body after synchronous validation. Invalid JSON shapes are `422`, malformed JSON is `400`, wrong content types are `415`, and invalid target sets or destinations are `400`. The live stream is left unchanged. `DELETE /v1/streams/{id}` also answers `202` with an empty body.

`POST` and `DELETE /v1/break-glass` return the new state and how many streams it reached. `GET` returns only the inner `state` object:

```json
{
  "state": {
    "disabled_groups": ["moq"],
    "promoted_groups": ["rtmp"],
    "reason": "upstream incident",
    "updated_at": 1766700000
  },
  "streams_notified": 1
}
```

| Error | Cause |
| --- | --- |
| `401` `{"error": "missing or invalid bearer token"}` | A missing or wrong admin token |
| `404` ``{"error": "stream `x` not found"}`` | No live stream has that ID |
| `400` `{"error": "..."}` | A target set or break-glass group set is empty, blank, duplicated, has an invalid destination URL, or is otherwise invalid |
| `422` | The JSON body has unknown fields, cross-protocol target fields, or another schema error |

### Metrics

| Metric | Type | Counts |
| --- | --- | --- |
| `moq_ingest_streams_active` | gauge | RTMP streams now live |
| `moq_ingest_streams_accepted_total` | counter | Publishes accepted |
| `moq_ingest_streams_rejected_total` | counter | Rejected publishes plus play requests dropped at capacity |
| `moq_ingest_messages_ingested_total` | counter | RTMP messages received |
| `moq_ingest_bytes_ingested_total` | counter | RTMP payload bytes received |
| `moq_ingest_messages_forwarded_total{kind="moq"\|"rtmp"}` | counter | Messages forwarded |
| `moq_ingest_bytes_forwarded_total{kind="moq"\|"rtmp"}` | counter | Payload bytes forwarded |
| `moq_ingest_messages_dropped_total` | counter | Messages dropped because a target's queue was full |
| `moq_ingest_target_reconnects_total` | counter | Target reconnect attempts |
| `moq_ingest_failovers_total` | counter | Automatic failovers to a standby |
| `moq_ingest_break_glass_updates_total` | counter | Break-glass changes |
| `moq_ingest_webhook_errors_total` | counter | Event webhooks that failed or were dropped |

### Event webhooks

Set `[webhook].event_url` to receive a `POST` for each event:

```json
{"event": "target.failed", "timestamp": 1766700000, "stream_id": "channel-42", "target_id": "moq-primary", "group": "moq", "detail": "target dial timed out"}
```

`event` is one of `stream.started`, `stream.ended`, `target.connected`, `target.failed`, `failover.activated`, `break_glass.applied`, or `break_glass.cleared`. Fields that do not apply are left out. For `stream.ended`, `detail` is `unpublished`, `disconnected`, `shutdown`, `terminated`, or the error message.

## AWS CloudFormation Deployment

[`deploy/aws/cloudformation.yaml`](deploy/aws/cloudformation.yaml) deploys a complete self-hosted ingest stack:

- **Network Load Balancer** (`:1935` TCP RTMP, which `EnablePlaintextRtmp=false` removes, plus optional `:443` ACM-terminated TLS RTMPS) with HTTP health checks on `:8080/healthz`
- **EC2 Graviton (`c7g.medium`) Auto Scaling Group** tuned for QUIC UDP egress and TCP BBR ingest, with IMDSv2 enforced and SSM Session Manager access (no SSH port needed)
- **Optional AWS Global Accelerator** (`EnableGlobalAccelerator=true`) for anycast static IPs and AWS backbone last-mile RTMP contribution

```bash
aws cloudformation deploy \
  --stack-name moq-ingest \
  --template-file deploy/aws/cloudformation.yaml \
  --capabilities CAPABILITY_IAM \
  --parameter-overrides \
    InstanceType=c7g.medium \
    BinaryUrl=https://github.com/moq-dev/obs/releases/download/ingest-v0.2.0/moq-ingest-v0.2.0-aarch64-unknown-linux-gnu.tar.gz \
    AdminToken="$ADMIN_TOKEN" \
    IngestStreamKey="$INGEST_KEY" \
    MoqTargetUrl="https://cdn.kixel.ai/my-project?jwt=$PUBLISH_JWT" \
    MoqTargetBroadcast=live/channel.hang \
    RtmpBackupUrl="rtmps://ingest.backup.example.com/app/$BACKUP_STREAM_KEY" \
    RtmpBackupRole=standby \
    EnableGlobalAccelerator=false
```

Every new instance needs a durable `BinaryUrl`, including during scale-out. Use the HTTPS URL of the `aarch64-unknown-linux-gnu` [release tarball](#install) above or a same-account `s3://bucket/key` for an ARM64 binary or `.tar.gz`. For private S3 objects, grant the stack’s `InstanceRoleArn` output `s3:GetObject` on that object in the bucket policy. The stack grants no S3 read access itself. To bootstrap a new stack, start with HTTPS, grant access, then update `BinaryUrl`. Expiring presigned URLs can strand replacement instances.

With `BinaryUrl` empty, each new instance builds `SourceRef` from source on first boot. The default pins the `ingest-v0.2.0` commit. Set it explicitly when updating an existing stack that retained an older pin. Boot runs `moq-ingest --check-config` before enabling the service.

These parameters build one static route for a single channel: only `IngestStreamKey` is accepted, and it publishes to the public `MoqTargetBroadcast` name. To route many broadcasters, set `RouteWebhookUrl` (or a full config with `ConfigTomlBase64`) instead.

### Production secrets (SSM)

The simplified parameters above (and `ConfigTomlBase64`) are `NoEcho`, but CloudFormation still embeds them in the launch template's UserData, readable by anyone with `ec2:DescribeLaunchTemplateVersions`. For production credentials, store the full `config.toml` in SSM Parameter Store instead and require TLS:

```bash
aws ssm put-parameter --name /moq-ingest/config --type SecureString \
  --key-id "$KMS_KEY_ARN" --value file://config.toml

aws cloudformation deploy \
  --stack-name moq-ingest \
  --template-file deploy/aws/cloudformation.yaml \
  --capabilities CAPABILITY_IAM \
  --parameter-overrides \
    ConfigSsmParameter=/moq-ingest/config \
    ConfigSsmKmsKeyArn="$KMS_KEY_ARN" \
    CertificateArn="$ACM_CERTIFICATE_ARN" \
    EnablePlaintextRtmp=false
```

- Each instance fetches `ConfigSsmParameter` at boot and fails to start if it cannot. Standard SSM parameters are capped at 4 KB; pass `--tier Advanced` (up to 8 KB) if your `config.toml` exceeds that.
- Set `[admin] bind = "0.0.0.0:8080"` in that `config.toml` (the example binds `127.0.0.1`), or NLB `/healthz` checks fail and the Auto Scaling Group keeps replacing instances. `AllowedAdminCidr` and the security group still limit who reaches `:8080`.
- The stack rejects every inline config parameter alongside `ConfigSsmParameter` (`ConfigTomlBase64`, `AdminToken`, `RouteWebhookUrl`, `EventWebhookUrl`, `WebhookBearerToken`, `IngestStreamKey`, `MoqTargetUrl`, and `RtmpBackupUrl`); put them in the SSM `config.toml`. When migrating an existing stack, pass each as empty (e.g. `AdminToken=`) since `deploy` otherwise keeps previous values, and rotate them because earlier launch template versions still hold them in UserData.
- The instance role can read only that parameter and decrypt only with `ConfigSsmKmsKeyArn` (via SSM). It gets Session Manager access without `AmazonSSMManagedInstanceCore`'s account-wide parameter reads (add that policy back if you need State Manager, Inventory, or Patch Manager). To keep other principals in the account from decrypting the config, deny `kms:Decrypt` in the key policy to everyone except the `InstanceRoleArn` output and your operators.

### TLS-only mode

`EnablePlaintextRtmp=false` removes the public `:1935` listener (requires `CertificateArn`). Instances accept `:1935` and NLB health checks on `:8080` only from the NLB security group, while `AllowedAdminCidr` controls direct access to the admin API. The target group preserves the encoder's client IP, so `moq-ingest` reports the encoder address as `peer` in routing webhooks and `GET /v1/streams` in both plaintext and TLS-only modes.

### Migrating an existing stack

Adding the NLB security group replaces `IngestNlb` and `RtmpTargetGroup` on older stacks. An in-place update causes an ingest outage from the start of the update because CloudFormation tightens `IngestSecurityGroup` before the replacement NLB exists (and if `AllowedAdminCidr` is outside `10.42.0.0/16`, removing the old VPC-CIDR `:8080` rule can fail the old NLB's health checks). The replacement NLB also gets a new `IngestNlbDns` hostname. For zero-downtime cutover:

1. Deploy a new stack (e.g. `moq-ingest-v2`) from the updated template with the same configuration, SSM parameter, and certificate. If using a locked-down `ConfigSsmKmsKeyArn` key policy, grant `kms:Decrypt` to the new stack's `InstanceRoleArn` (or use a separate key/parameter) before its instances boot; remove the old role only after tearing down the old stack.
2. Verify `/healthz`, publish connectivity, and `peer` IP reporting on the new stack.
3. Point DNS CNAME/ALIAS, or an external Global Accelerator, to the new stack's `IngestNlbDns`. Before teardown, roll back by pointing it back to the old stack's `IngestNlbDns`.
4. Wait out the DNS TTL, verify `GET /v1/streams` is empty on **every** instance in the old Auto Scaling Group, and delete the old stack.

### Zero-downtime config rollouts

A stack update writes a new launch template version but leaves running instances alone. To roll config out without dropping live encoders:

1. Suspend CPU scaling so scale-in cannot terminate either instance mid-handoff: `aws autoscaling suspend-processes --scaling-processes AlarmNotification`.
2. Raise `DesiredCapacity` by one and wait for the new instance to pass `/healthz`.
3. Move the old instance to Standby: `aws autoscaling enter-standby --should-decrement-desired-capacity`. The target group keeps established connections open after deregistration, so broadcasters stay on the old instance until they stop.
4. Resume scaling (`aws autoscaling resume-processes --scaling-processes AlarmNotification`) and terminate the old instance once its `GET /v1/streams` is empty.

When idle, `aws autoscaling start-instance-refresh` does the same with less ceremony.

## License

Dual-licensed under [MIT](../LICENSE-MIT) or [Apache-2.0](../LICENSE-APACHE).
