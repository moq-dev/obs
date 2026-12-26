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
│        │      ──► https://cdn.moq.pro/... (or any relay) │
│        │                                                 │
│        └──► RTMP(S) Sink (isolated bounded queue)        │
│               Verbatim RTMP forward (metadata, captions, │
│               E-RTMP multitrack, key queries preserved)  │
│               ──► rtmps://ingest.provider.example/app/…  │
│                                                          │
│  Admin / Break-Glass HTTP API (:8080)                    │
│    /healthz  /readyz  /metrics                           │
│    /v1/streams  /v1/break-glass  /v1/drain               │
└──────────────────────────────────────────────────────────┘
```

### Key capabilities

- **Edge RTMP → MoQ conversion**: converts legacy RTMP (H.264 + AAC) and Enhanced-RTMP (HEVC, AV1, VP9, Opus, multitrack) into MoQ right on your edge using [`moq-rtmp`](https://github.com/moq-dev/moq/tree/main/rs/moq-rtmp), sending QUIC over the WAN instead of TCP.
- **Verbatim RTMP(S) forwarding**: relays audio, video, `onMetaData`, captions (`onCaptionInfo`), cue points, E-RTMP multitrack, and stream key queries (e.g. `?priority=1`) untouched (no remuxing or transcoding).
- **Per-broadcaster routing**: choose which broadcasters go to MoQ, RTMP, or both via an HTTP routing webhook or static TOML config.
- **Failure isolation**: every destination runs on its own task with a bounded queue. If MoQ degrades or goes down, the broadcaster's RTMP connection and any RTMP leg keep streaming uninterrupted while MoQ reconnects with jittered exponential backoff.
- **Zero-disconnect break-glass & active-standby failover**: `moq-ingest` caches each stream's latest `onMetaData` and video/audio sequence headers. Standby targets stay dormant (zero duplicate ingest cost) and can be **hot-attached mid-stream** on the next video keyframe (~1-2 s), either automatically after `failover_after_ms` or instantaneously via `POST /v1/break-glass`, without dropping a single broadcaster.

## Compare both paths locally

Run `nix develop .#demo --command just demo` from the repository root. The [comparison demo](demo/) sends one stream to **two active targets** so you can watch MoQ and RTMP → HLS side by side and interrupt either leg. Start with its [dual-active config](demo/dual-active.toml) to evaluate both continuously. For **active-standby** failover, the [example below](config.example.toml) keeps RTMP idle until promotion.

## Quickstart

```bash
cp ingest/config.example.toml ingest/config.toml
# Edit ingest/config.toml with your ingest key, MoQ relay URL, and optional RTMP(S) backup
cargo run --release -p moq-ingest -- --config ingest/config.toml
```

Stream from OBS or FFmpeg to `rtmp://127.0.0.1:1935/live/<stream-key>`, using the route's `stream_key`. The example config serves one channel; for many broadcasters, set `[webhook].route_url` so each key gets its own broadcast name:

```bash
ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=30 -f lavfi -i sine=frequency=440 \
  -c:v libx264 -preset ultrafast -tune zerolatency -g 60 -c:a aac \
  -f flv "rtmp://127.0.0.1:1935/live/$INGEST_KEY"
```

## Routing Webhook Contract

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
      "url": "https://cdn.moq.pro/my-project?jwt=...",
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

Return `{"allow": false, "reason": "invalid key"}` (or HTTP `401`/`403`) to reject the publish.

## Provider RTMP(S) Tee Examples

Each example tees one channel to MoQ and a provider's RTMPS ingest, and is parsed and routed by `cargo test`:

| Provider | Config | Ingest URL |
| --- | --- | --- |
| Amazon IVS | [`examples/ivs.toml`](examples/ivs.toml) | `rtmps://<ingest-id>.global-contribute.live-video.net:443/app` (optional `?priority=<N>` on the key) |
| Mux | [`examples/mux.toml`](examples/mux.toml) | `rtmps://global-live.mux.com:443/app` (plaintext `rtmp://…:5222/app`) |
| Cloudflare Stream | [`examples/cloudflare-stream.toml`](examples/cloudflare-stream.toml) | `rtmps://live.cloudflare.com:443/live/` (RTMPS only) |

Set the provider key with `stream_key`, or omit it and append the key to `url` (`…/app/<key>?priority=10`). Either way, `/v1/streams` and logs show only `scheme://host:port/<app>`.

- **Single channel (static config):** each example matches one incoming `stream_key` (never `"*"`, which would relay any publisher with your provider key), publishes a fixed public MoQ `broadcast` unrelated to either key, and forwards with the provider's `stream_key`.
- **Many broadcasters:** use `[webhook].route_url` to map each incoming key to its own public MoQ broadcast and per-channel provider `stream_key`.
- **Active vs. standby:** the examples run both legs `active` for side-by-side evaluation. Set the provider leg to `role = "standby"` to keep it idle until automatic failover or `POST /v1/break-glass` promotes it.

## Break-Glass & Admin API

All `/v1/*` and `/metrics` endpoints require `Authorization: Bearer <admin.token>` when configured. `/healthz` and `/readyz` stay open for probes. Stream keys and `?jwt=` query strings are redacted from every response and log line.

| Endpoint | Description |
| --- | --- |
| `GET /healthz` | Liveness: `200` while the process runs, even when draining or full (`status`, `active_streams`, `break_glass_active`, `draining`) |
| `GET /readyz` | Readiness: `200` (`ok`), or `503` when `draining` or `full` (`status`, `active_streams`, `max_streams`, `draining`) |
| `GET /metrics` | Prometheus metrics (active streams, bytes/messages per kind, drops, reconnects, failovers) |
| `GET /v1/streams` | List active streams and per-target health/counters |
| `PUT /v1/streams/{id}/targets` | Hot-replace targets on one live stream without disconnecting the encoder |
| `DELETE /v1/streams/{id}` | Disconnect one live stream |
| `GET /v1/break-glass` | Inspect active global break-glass override |
| `POST /v1/break-glass` | Disable/promote target groups across all live and new streams immediately |
| `DELETE /v1/break-glass` | Clear global break-glass override |
| `POST /v1/drain` | Fail `/readyz` so load balancers stop sending new streams; live streams continue |
| `DELETE /v1/drain` | Stop draining |

**Example: immediately fail all live and new streams from MoQ to standby RTMP:**

For live break-glass and target updates, outgoing destinations keep receiving media until all new publishers send their cached headers and first keyframe (first audio frame for audio-only streams). The overlap ends after `[failover].cutover_timeout_ms` (default 10,000 ms) even if a replacement is unreachable. Rotating credentials for the same destination stops the old publisher first. During overlap, `GET /v1/streams` can show both generations of a target ID.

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

## Drain a Node

Before maintenance, take a node out of rotation and let its broadcasts end on their own:

```bash
curl -X POST http://127.0.0.1:8080/v1/drain -H "Authorization: Bearer $ADMIN_TOKEN"
# {"draining":true,"active_streams":3}
```

`/readyz` returns `503` until `DELETE /v1/drain` or a restart. Wait for `active_streams` to reach `0`, then stop the process. Draining refuses nobody: an encoder that still reaches the node is served.

Point each probe at the right endpoint:

- **Routing** (Kubernetes `readinessProbe`, HAProxy, NGINX, Envoy): `/readyz`.
- **Restart or replace** (Kubernetes `livenessProbe`, Docker `HEALTHCHECK`, AWS NLB with an Auto Scaling Group): `/healthz`. These act on a failure by killing the node or its connections, so `/readyz` there would cut live streams.

## Reload the RTMPS Certificate

With `[rtmp.tls]` set, replace the `cert` and `key` files and send `SIGHUP`, for example from a Certbot deploy hook:

```bash
pkill -HUP -x moq-ingest
```

New RTMPS connections get the new certificate and live streams stay connected. If the files are missing, malformed, or do not match each other, `moq-ingest` logs an error and keeps serving the previous certificate. `SIGHUP` reloads only the certificate, not the rest of the config. It never stops the process, even without `[rtmp.tls]`.

## AWS CloudFormation Deployment

[`deploy/aws/cloudformation.yaml`](deploy/aws/cloudformation.yaml) deploys a complete self-hosted ingest stack:

- **Network Load Balancer** (`:1935` TCP RTMP + optional `:443` ACM-terminated TLS RTMPS) with HTTP health checks on `:8080/healthz`
- **EC2 Graviton (`c7g.medium`) Auto Scaling Group** tuned for QUIC UDP egress and TCP BBR ingest, with IMDSv2 enforced and SSM Session Manager access (no SSH port needed)
- **Optional AWS Global Accelerator** (`EnableGlobalAccelerator=true`) for anycast static IPs and AWS backbone last-mile RTMP contribution

```bash
aws cloudformation deploy \
  --stack-name moq-ingest \
  --template-file deploy/aws/cloudformation.yaml \
  --capabilities CAPABILITY_IAM \
  --parameter-overrides \
    InstanceType=c7g.medium \
    AdminToken="$ADMIN_TOKEN" \
    IngestStreamKey="$INGEST_KEY" \
    MoqTargetUrl="https://cdn.moq.pro/my-project?jwt=$PUBLISH_JWT" \
    MoqTargetBroadcast=live/channel.hang \
    RtmpBackupUrl="rtmps://ingest.backup.example.com/app/$BACKUP_STREAM_KEY" \
    RtmpBackupRole=standby \
    EnableGlobalAccelerator=false
```

These parameters build one static route for a single channel: only `IngestStreamKey` is accepted, and it publishes to the public `MoqTargetBroadcast` name. To route many broadcasters, set `RouteWebhookUrl` (or a full config with `ConfigTomlBase64`) instead.

## License

Dual-licensed under [MIT](../LICENSE-MIT) or [Apache-2.0](../LICENSE-APACHE).
