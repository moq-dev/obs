# moq-dev/obs

Keep OBS Studio, keep your existing provider, and adopt **Media over QUIC (MoQ)** one piece at a time.

This repository ships the client-side and server-side pieces that let broadcasters and platforms move live contribution to MoQ incrementally, with no flag-day cutover: each step runs next to your current RTMP(S) workflow and can be rolled back on its own.

## I want to…

| I want to… | How |
| --- | --- |
| Bring remote guests into my scene with sub-second latency | Add a **MoQ Source** with the [`obs-moq` plugin](https://doc.moq.dev/bin/obs). |
| Try MoQ today with stock OBS and no plugin | Run a local [RTMP-to-MoQ bridge](#local-rtmp-to-moq-bridge) or point OBS's [WHIP output at the MoQ WebRTC gateway](#whip-to-the-moq-webrtc-gateway). |
| Convert my existing RTMP ingest to MoQ at the edge, with no broadcaster software changes | Run [`moq-ingest`](ingest/README.md) as an edge RTMP(S)-to-MoQ gateway. |
| Evaluate MoQ side by side with my current provider | Route streams to both MoQ and RTMP(S) at once with [`moq-ingest`](ingest/README.md)'s per-stream routing, and watch both legs in the local [comparison demo](ingest/demo/README.md). |
| Publish directly over MoQ from OBS | Install the [`obs-moq` plugin](https://doc.moq.dev/bin/obs) and Go Live from its **MoQ** dock. |
| Keep feeding RTMP-only platforms | Send RTMP(S) legs or standby targets from [`moq-ingest`](ingest/README.md), or restream a MoQ broadcast with [`moq export rtmp`](https://doc.moq.dev/bin/rtmp). |
| Configure a broadcaster's OBS in one click from my web page | Use [`@moq/obs`](js/README.md) over OBS's built-in `obs-websocket`, for MoQ or RTMP(S). |
| Move to a MoQ-native studio | Use [`moq-studio`](https://github.com/moq-dev/studio) once you no longer need OBS. |

## Migration path

```
1. Today            OBS ──RTMP──► Existing provider ──► Viewers

2. Edge split       OBS ──RTMP──► moq-ingest ─┬─RTMP──► Existing provider
                                              └─QUIC──► MoQ relay ──► Viewers

3. Direct MoQ       OBS + obs-moq ──QUIC──► MoQ relay ──► Viewers
                                  (switching OBS back to RTMP via moq-ingest stays a rollback)

4. Fully migrated   OBS + obs-moq or moq-studio ──QUIC──► MoQ relay ──► Viewers
```

Each stage solves a different hop:

- **Edge RTMP-to-MoQ conversion** (stage 2) moves the WAN and downstream delivery onto QUIC, with congestion-aware group dropping instead of head-of-line-blocked TCP. The broadcaster's own uplink still carries RTMP over TCP.
- **Direct MoQ publishing** (stage 3), or a [local bridge](#local-rtmp-to-moq-bridge) on the broadcaster's machine, also moves the last mile onto QUIC, so congestion on the broadcaster's own connection drops stale media instead of stalling the stream.

## Try MoQ without installing a plugin

### Local RTMP-to-MoQ bridge

```
OBS ──RTMP──► localhost bridge (moq) ──QUIC──► MoQ relay
```

Install the [`moq` CLI](https://doc.moq.dev/bin/cli) (`curl -fsSL https://moq.sh | sh` on macOS and Linux), then bridge one RTMP push to a relay:

```sh
moq --connect https://relay.example.com/anon --broadcast my-stream.hang import rtmp --listen '127.0.0.1:1935'
```

In OBS, set **Settings → Stream → Service** to **Custom**, server `rtmp://127.0.0.1:1935/live`, and any stream key. Any RTMP encoder works the same way, hardware or software. The bridge ignores the app and stream key and is unauthenticated, so keep it on localhost or behind a firewall; see the [RTMP gateway docs](https://doc.moq.dev/bin/rtmp). Use [`moq-ingest`](ingest/README.md) instead to route several broadcasters by stream key.

Encoder settings trade compression for latency: turning B-frames off and keeping a short keyframe interval (around 2 s) lowers delay and join time, since viewers join at a keyframe, at the cost of more bitrate.

### WHIP to the MoQ WebRTC gateway

OBS 30 and newer ship a built-in **WHIP** output. Run the [MoQ WebRTC gateway](https://doc.moq.dev/bin/webrtc) as a WHIP server:

```sh
moq --connect https://relay.example.com/anon --broadcast my-stream.hang import webrtc --listen '127.0.0.1:8080'
```

In OBS, set **Settings → Stream → Service** to **WHIP** and the server to `http://127.0.0.1:8080/my-stream.hang`. WebRTC contribution sends no B-frames, so it starts low-latency without encoder tuning. This example stays on localhost. For remote publishers, the HTTP listener only carries WHIP signaling: put a TLS-terminating proxy in front of it and make the gateway's UDP media port reachable (`--udp-bind`, plus `--public-addr` behind NAT), as the [gateway docs](https://doc.moq.dev/bin/webrtc) describe.

## Components

| Component | Path | Purpose |
| --- | --- | --- |
| **OBS Studio plugin** (`obs-moq`) | [`plugin/`](plugin/README.md) | Native MoQ output, MoQ Source, and Qt dock for stock OBS Studio 32+ (H.264, HEVC, AV1, AAC, Opus). Install and usage: [OBS plugin docs](https://doc.moq.dev/bin/obs). |
| **Browser setup SDK** (`@moq/obs`) | [`js/`](js/README.md) | Configure a broadcaster's local OBS Studio from a web page over `obs-websocket` for MoQ or RTMP(S), read live stats, and add MoQ sources. |
| **Self-hosted RTMP(S) ingest router** (`moq-ingest`) | [`ingest/`](ingest/README.md) | Edge RTMP(S)-to-MoQ converter and verbatim RTMP(S) splitter with per-stream routing webhooks, active-standby failover, zero-disconnect `/v1/break-glass`, Docker, and AWS CloudFormation templates. |

## Development

Install [Quest](https://github.com/kixel-ai/quest/blob/main/SETUP.md) on `PATH`, then enter the Nix development shell (Rust, Bun, CMake, Qt6, FFmpeg, libobs headers, and prebuilt `moq-ffi`) and run every check:

```sh
nix develop
just ci
```

See [CONTRIBUTING.md](CONTRIBUTING.md) and each component's README for building from source.

## License

Dual-licensed under [MIT](LICENSE-MIT) or [Apache-2.0](LICENSE-APACHE).

**Exception:** the OBS Studio plugin under [`plugin/`](plugin/) is licensed under **GPL-2.0-or-later** ([`plugin/LICENSE`](plugin/LICENSE)), because it links OBS Studio's GPL-2.0 `libobs`. Per GPLv2, its presence alongside `ingest/` and `js/` is mere aggregation and does not affect their MIT/Apache-2.0 licensing.
