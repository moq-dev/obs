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
│    /healthz  /metrics  /v1/streams  /v1/break-glass      │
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

## Deployment quickstarts

### Prebuilt binary

Each `ingest-v*` release includes a binary archive and `SHA256SUMS` for Linux x86_64,
Linux ARM64, and macOS ARM64. Download the archive for the host and install the
`moq-ingest` executable wherever services on that host can read it.

```bash
VERSION=0.1.0
TARGET=x86_64-unknown-linux-gnu
BASE=https://github.com/moq-dev/obs/releases/download/ingest-v${VERSION}
curl -fLO "$BASE/moq-ingest-${VERSION}-${TARGET}.tar.gz"
curl -fLO "$BASE/SHA256SUMS"
grep "moq-ingest-${VERSION}-${TARGET}.tar.gz$" SHA256SUMS | sha256sum -c -
sudo install -Dm755 "moq-ingest-${VERSION}-${TARGET}.tar.gz" /tmp/moq-ingest.archive
mkdir -p /tmp/moq-ingest
tar -xzf /tmp/moq-ingest.archive -C /tmp/moq-ingest
sudo install -Dm755 /tmp/moq-ingest/moq-ingest /usr/local/bin/moq-ingest
rm -rf /tmp/moq-ingest /tmp/moq-ingest.archive
```

The archive contains one executable at its root. Keep `config.toml` outside the
release archive so credentials can be rotated without replacing the binary.

### Docker and Compose

The published image supports `linux/amd64` and `linux/arm64`. The Compose file
mounts a read-only configuration, binds the admin API to all container interfaces
for the host port mapping, and passes the admin token through an environment
variable.

```bash
cd ingest/deploy/docker
cp ../../config.example.toml config.toml
MOQ_INGEST_ADMIN_TOKEN="$(openssl rand -hex 32)" \
  docker compose -f docker-compose.yml up -d
```

For direct RTMPS termination in Compose, set `[rtmp].bind` to `0.0.0.0:443`,
configure `[rtmp.tls]` with paths under `/etc/moq-ingest/certs`, then uncomment
the `443:443` port, certificate mount, and either `NET_BIND_SERVICE` or the
`net.ipv4.ip_unprivileged_port_start=0` sysctl in the Compose file. The container
already runs as the unprivileged `moq` user.

Set `MOQ_INGEST_CONFIG`, `MOQ_INGEST_RTMP_PORT`, and `MOQ_INGEST_ADMIN_PORT` to
override the mounted file or host ports. The container listens on RTMP `1935`
and the admin API `8080` by default. Put a TLS terminator in front of it for
RTMPS, or use the systemd setup below when `moq-ingest` should terminate TLS
itself.

### systemd

Create the service account and install the configuration and unit on a Linux host.

```bash
cd ingest
sudo useradd --system --user-group --no-create-home moq
sudo install -d -o root -g moq -m 0750 /etc/moq-ingest
sudo install -o root -g moq -m 0640 config.toml /etc/moq-ingest/config.toml
sudo install -m 0644 deploy/systemd/moq-ingest.service \
  /etc/systemd/system/moq-ingest.service
sudo systemctl daemon-reload
sudo systemctl enable --now moq-ingest.service
```

The unit runs as the unprivileged `moq` user, keeps the configuration read-only,
and applies a strict systemd filesystem sandbox. For direct RTMPS on port `443`,
set `[rtmp].bind` and `[rtmp.tls]` in `config.toml`, then uncomment the
`CAP_NET_BIND_SERVICE` lines in the unit. On distributions that allow unprivileged
low ports, `sudo sysctl -w net.ipv4.ip_unprivileged_port_start=0` is an alternative.
The certificate and key paths must be readable by the `moq` group.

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

All `/v1/*` and `/metrics` endpoints require `Authorization: Bearer <admin.token>` when configured. `/healthz` stays open for load balancer health probes. Stream keys and `?jwt=` query strings are redacted from every response and log line.

| Endpoint | Description |
| --- | --- |
| `GET /healthz` | Health check (`status`, `active_streams`, `break_glass_active`) |
| `GET /metrics` | Prometheus metrics (active streams, bytes/messages per kind, drops, reconnects, failovers) |
| `GET /v1/streams` | List active streams and per-target health/counters |
| `PUT /v1/streams/{id}/targets` | Hot-replace targets on one live stream without disconnecting the encoder |
| `DELETE /v1/streams/{id}` | Disconnect one live stream |
| `GET /v1/break-glass` | Inspect active global break-glass override |
| `POST /v1/break-glass` | Disable/promote target groups across all live and new streams immediately |
| `DELETE /v1/break-glass` | Clear global break-glass override |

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
