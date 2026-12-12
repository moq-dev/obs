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

## Quickstart

```bash
cp ingest/config.example.toml ingest/config.toml
# Edit ingest/config.toml with your MoQ relay URL and optional RTMP(S) backup URL
cargo run --release -p moq-ingest -- --config ingest/config.toml
```

Stream from OBS or FFmpeg to `rtmp://127.0.0.1:1935/live/<stream-key>`:

```bash
ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=30 -f lavfi -i sine=frequency=440 \
  -c:v libx264 -preset ultrafast -tune zerolatency -g 60 -c:a aac \
  -f flv rtmp://127.0.0.1:1935/live/test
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
    AdminToken="$ADMIN_TOKEN" \
    MoqTargetUrl="https://cdn.moq.pro/my-project?jwt=$PUBLISH_JWT" \
    RtmpBackupUrl="rtmps://ingest.backup.example.com/app/{stream_key}" \
    RtmpBackupRole=standby \
    EnableGlobalAccelerator=false
```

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

- **`ConfigSsmParameter`**: each instance fetches the parameter at boot and fails to start if it can't. Set `[admin] bind = "0.0.0.0:8080"` in that `config.toml` (the example binds `127.0.0.1`), or the NLB's `/healthz` checks fail and the Auto Scaling Group keeps replacing instances; `AllowedAdminCidr` and the security group still limit who reaches `:8080`. The stack rejects every inline config parameter alongside it (`AdminToken`, `RouteWebhookUrl`, `EventWebhookUrl`, `WebhookBearerToken`, `MoqTargetUrl`, and `RtmpBackupUrl`), so put them in the `config.toml`. When migrating an existing stack, pass each as empty (e.g. `AdminToken=`), since `deploy` otherwise keeps previous values, and rotate them: earlier launch template versions still hold them in UserData. The instance role may read only that parameter and decrypt only with `ConfigSsmKmsKeyArn` (via SSM). It gets Session Manager access without `AmazonSSMManagedInstanceCore`'s account-wide parameter reads; other SSM features (State Manager, Inventory, Patch Manager) need that policy added back. To keep other principals in the account from decrypting the config, deny `kms:Decrypt` in the key policy to everyone except the `InstanceRoleArn` output and your operators.
- **`EnablePlaintextRtmp=false`**: removes the public `:1935` listener. Instances accept `:1935` only from inside the VPC, so stream keys reach the stack only over RTMPS on `:443`. The NLB then forwards from its private addresses, so moq-ingest sees the NLB's address as the peer rather than the encoder's.
- **Config changes and rotation**: a stack update writes a new launch template version but leaves running instances alone. Roll config out without dropping live encoders: suspend CPU scaling (`aws autoscaling suspend-processes --scaling-processes AlarmNotification`), so scale-in cannot terminate either instance mid-handoff; raise `DesiredCapacity` by one, wait for the new instance to pass `/healthz`, move the old instance to Standby with `aws autoscaling enter-standby --should-decrement-desired-capacity`, then resume scaling (`aws autoscaling resume-processes --scaling-processes AlarmNotification`). The target group keeps established connections open after deregistration, so broadcasters stay on the old instance until they stop. Terminate the old instance once `GET /v1/streams` on it is empty. When idle, `aws autoscaling start-instance-refresh` does the same with less ceremony.

## License

Dual-licensed under [MIT](../LICENSE-MIT) or [Apache-2.0](../LICENSE-APACHE).
