# moq-dev/obs

Keep OBS Studio, keep your existing provider, and adopt **Media over QUIC (MoQ)** one piece at a time.

This repository ships the client-side and server-side pieces that let broadcasters and platforms move live contribution to MoQ incrementally, with no flag-day cutover: each step runs next to your current RTMP(S) workflow and can be rolled back on its own.

**[Quickstarts](#quickstarts)** · **[Troubleshooting](docs/troubleshooting.md)** · **[`llms.txt`](llms.txt)** for coding agents

## I want to…

| I want to… | How |
| --- | --- |
| Bring a remote guest into stock OBS | Paste a [Browser Source URL](#bring-in-a-guest) into OBS. No MoQ plugin required. |
| Publish from stock OBS without a plugin | Run a local [RTMP-to-MoQ bridge](#local-rtmp-to-moq-bridge) or point OBS's [WHIP output at the MoQ WebRTC gateway](#whip-to-the-moq-webrtc-gateway). |
| Convert my existing RTMP ingest to MoQ at the edge, with no broadcaster software changes | Run [`moq-ingest`](ingest/README.md) as an edge RTMP(S)-to-MoQ gateway. |
| Evaluate MoQ side by side with my current provider | Route streams to both MoQ and RTMP(S) at once with [`moq-ingest`](ingest/README.md)'s per-stream routing, and watch both legs in the local [comparison demo](ingest/demo/README.md). |
| Publish directly over MoQ from OBS | Install the [`obs-moq` plugin](plugin/README.md#install) and [Go Live from its **MoQ** dock](plugin/README.md#publish). |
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

## Quickstarts

Finish a publishing quickstart by [checking that viewers receive the stream](#check-playback). If a step fails, look up the symptom in [Troubleshooting](docs/troubleshooting.md). Coding agents: start at [`llms.txt`](llms.txt).

| Path | Start here |
| --- | --- |
| Guest playback | [Add a Browser Source](#bring-in-a-guest) |
| Publish from stock OBS | [Local RTMP-to-MoQ bridge](#local-rtmp-to-moq-bridge) or [WHIP](#whip-to-the-moq-webrtc-gateway), below |
| OBS plugin | [Install `obs-moq`](plugin/README.md#install), then [Go Live from the dock](plugin/README.md#publish) |
| Your web page sets up OBS | [`@moq/obs`](js/README.md#set-up-obs) |
| Self-hosted RTMP(S) ingest | [`moq-ingest`](ingest/README.md#quickstart) |
| Multiple renditions from stock OBS 33+ | [Enhanced Broadcasting](#enhanced-broadcasting) |

### Bring in a guest

1. In **Sources → + → Browser**, paste `https://moq.watch/<project>/<broadcast>?obs=1&relay=<URL-encoded relay>`. For a guest publishing `live/guest.hang` on `https://cdn.moq.dev/anon`, use `https://moq.watch/anon/live/guest.hang?obs=1&relay=https%3A%2F%2Fcdn.moq.dev`. The page is transparent and hides playback controls.
2. Set **Width** and **Height** to match the guest. For drag-and-drop, drag [this example link](https://moq.watch/anon/live/guest.hang?obs=1&relay=https%3A%2F%2Fcdn.moq.dev&layer-name=Guest&layer-width=1920&layer-height=1080) onto the OBS canvas. Change `layer-name`, `layer-width` and `layer-height` in your own link.
3. For both pasted and dropped sources, open **Properties** and tick **Control audio via OBS**. Show the source and check the guest's picture and **Audio Mixer** meter. Tick **Shutdown source when not visible** to stop pulling while hidden.

On macOS with OBS 33.1.0, start OBS with the main window shown. Starting minimized to the system tray can cause a [crash on quit](docs/troubleshooting.md#obs-crashes-on-quit-with-browser-source-audio) while guest audio plays through the mixer.

Always set `relay` to the relay the guest publishes to: the URL-encoded base without the project, such as `https%3A%2F%2Frelay.example.com`. Without it, `moq.watch` connects to its own default, `https://cdn.kixel.ai`, and the source stays blank for guests on any other relay. If authentication is required, append `#jwt=<URL-encoded-watch-token>` last. The fragment stays out of the HTTP request to the page server, but page scripts can read it and OBS saves the URL. Only use a page you trust and keep authenticated links private.

Checked on stock OBS 33.0.3 on Windows, Ubuntu and macOS. On macOS, the first guest added over obs-websocket [stays blank until OBS restarts](docs/troubleshooting.md#a-browser-source-guest-is-blank); `@moq/obs` reports this unless OBS is live. See the [results](docs/browser-source-cef-benchmark.md#obs-33-check) and the [Windows benchmark](docs/browser-source-cef-benchmark.md). Already running `obs-moq`, or working with several guests on a tight CPU budget? Try the native [MoQ Source](plugin/README.md#watch).

### Publish from stock OBS

The two paths below need the [`moq` CLI](https://doc.moq.dev/bin/cli):

```sh
curl -fsSL https://moq.sh | sh    # macOS (Apple silicon) and Linux
winget install moq-dev.moq        # Windows
```

They publish through `https://cdn.moq.dev/anon`, a public relay for testing. Anyone who knows a broadcast's name can watch it or publish under it, so replace `CHANGE-ME` with something unique and do not send anything private.

### Local RTMP-to-MoQ bridge

```
OBS ──RTMP──► localhost bridge (moq) ──QUIC──► MoQ relay
```

1. Start the bridge and leave it running:

   ```sh
   moq --connect https://cdn.moq.dev/anon --broadcast obs-CHANGE-ME.hang import rtmp --listen 127.0.0.1:1935
   ```

2. In OBS, set **Settings → Stream → Service** to **Custom**, the server to `rtmp://127.0.0.1:1935/live`, and any stream key. Click **Start Streaming**.
3. [Check playback](#check-playback).

Any RTMP encoder works the same way, hardware or software. The bridge ignores the app and stream key and is unauthenticated, so keep it on localhost or behind a firewall; see the [RTMP gateway docs](https://doc.moq.dev/bin/rtmp). Use [`moq-ingest`](ingest/README.md) instead to route several broadcasters by stream key.

Encoder settings trade compression for latency: turning B-frames off and keeping a short keyframe interval (around 2 s) lowers delay and join time, since viewers join at a keyframe, at the cost of more bitrate.

### WHIP to the MoQ WebRTC gateway

OBS 30 and newer ship a built-in **WHIP** output.

1. Run the [MoQ WebRTC gateway](https://doc.moq.dev/bin/webrtc) as a WHIP server and leave it running:

   ```sh
   moq --connect https://cdn.moq.dev/anon --broadcast obs-CHANGE-ME.hang import webrtc --listen 127.0.0.1:8080
   ```

2. In OBS, set **Settings → Stream → Service** to **WHIP** and the server to `http://127.0.0.1:8080/obs-CHANGE-ME.hang`. Click **Start Streaming**.
3. [Check playback](#check-playback).

WebRTC contribution sends no B-frames, so it starts low-latency without encoder tuning. This example stays on localhost. For remote publishers, the HTTP listener only carries WHIP signaling: put a TLS-terminating proxy in front of it and make the gateway's UDP media port reachable (`--udp-bind`, plus `--public-addr` behind NAT), as the [gateway docs](https://doc.moq.dev/bin/webrtc) describe.

Web applications can configure the same stock OBS output with `@moq/obs` using
`destination: { kind: "whip", url, token? }`. Use the final HTTPS endpoint. OBS follows HTTP
redirects with `CURLOPT_UNRESTRICTED_AUTH`, so a bearer token can be forwarded to a redirect
target. The stock `moq import webrtc` listener does not verify bearer tokens. Put an authenticating
TLS proxy in front of it when requiring a token.

### Enhanced Broadcasting

OBS 33+ can encode several resolutions and send them over one Enhanced-RTMP connection. [Enable the dedicated `moq-ingest` listener](ingest/README.md#obs-studio-33-enhanced-broadcasting) behind HTTPS. Keep the admin API private.

- For a listed service (`rtmp_common`), launch OBS with `--config-url https://config.example.com/v1/multitrack-config` every time. Choose **Amazon IVS → Auto (RTMPS, Recommended)** for an advertised `rtmps://` endpoint, or **Auto (RTMP)** for `rtmp://`. Enable Multitrack Video. A specific regional server overrides the endpoint and receives your key. Cancel any prompt to fall back to ordinary streaming.
- For **Service → Custom**, enter your ingest server and key, then [fetch the configuration once with curl](ingest/README.md#obs-studio-33-enhanced-broadcasting). Paste the key-free JSON under **Settings → Stream → Enable Multitrack Video → Config Override**. OBS skips the download for Custom.

### Check playback

OBS showing a live stream only proves that OBS is sending. While it streams, check from the viewer's side:

- **Browser:** open `https://moq.watch/anon/obs-CHANGE-ME.hang?relay=https%3A%2F%2Fcdn.moq.dev`. For another relay, set `relay` to its URL-encoded address without the project.
- **Terminal:** print the catalog, which lists the video and audio tracks:

  ```sh
  moq --connect https://cdn.moq.dev/anon --broadcast obs-CHANGE-ME.hang fetch catalog.json
  ```

- **Terminal, with frames:** decode 60 video frames with [FFmpeg](https://ffmpeg.org/). It exits 0 once they arrive (macOS and Linux):

  ```sh
  moq --connect https://cdn.moq.dev/anon --broadcast obs-CHANGE-ME.hang export ts | ffmpeg -v error -i - -frames:v 60 -f null -
  ```

The terminal commands wait for a broadcast that is not live, so no output means the name is wrong or nothing is being published. Scripts should set a timeout.

### Broadcast names

A relay URL and a broadcast name join into one path. These two are the same broadcast:

| Relay URL | Broadcast name |
| --- | --- |
| `https://cdn.moq.dev/anon` | `obs-CHANGE-ME.hang` |
| `https://cdn.moq.dev/anon/obs-CHANGE-ME.hang` | *(empty)* |

- Publisher and viewer must use the same full path. Nothing adds or removes `.hang`: `me` and `me.hang` are different broadcasts.
- End names in `.hang`. It is the convention that marks a broadcast as [hang media](https://doc.moq.dev/concept/hang), and every example here follows it.
- A name can contain slashes (`room/cam.hang`), but not a leading, trailing, or doubled one.

### Use a local relay

To keep everything on your machine, install [`moq-relay`](https://doc.moq.dev/bin/relay/) and save this as `relay.toml`:

```toml
[listen]
bind = "127.0.0.1:4443"
tls.generate = ["localhost"]

[web.http]
listen = "127.0.0.1:4443" # serves the generated certificate's fingerprint

[auth]
public = "" # anyone who can reach it may publish and watch: development only
```

Run `moq-relay relay.toml`, then use `http://localhost:4443` in place of `https://cdn.moq.dev/anon` and check playback from the terminal. The `http://` scheme makes clients fetch and trust the generated certificate; `https://localhost:4443` fails because no authority signed it.

## Components

| Component | Path | Purpose |
| --- | --- | --- |
| **OBS Studio plugin** (`obs-moq`) | [`plugin/`](plugin/README.md) | Native MoQ output, MoQ Source, MoQ Opus encoder, and Qt dock for stock OBS Studio 33.0 or newer (H.264, HEVC, AV1, AAC, Opus). See also the [OBS plugin docs](https://doc.moq.dev/bin/obs). |
| **Browser setup SDK** (`@moq/obs`) | [`js/`](js/README.md) | Configure a broadcaster's local OBS Studio from a web page over `obs-websocket` for MoQ or RTMP(S), read live stats, and add MoQ sources. |
| **Self-hosted RTMP(S) ingest router** (`moq-ingest`) | [`ingest/`](ingest/README.md) | Edge RTMP(S)-to-MoQ converter and verbatim RTMP(S) splitter with per-stream routing webhooks, active-standby failover, zero-disconnect `/v1/break-glass`, Docker, and AWS CloudFormation templates. |

## Development

Install [Quest](https://github.com/kixel-ai/quest/blob/main/SETUP.md) on `PATH`, then enter the Nix development shell (Rust, Bun, CMake, Qt6, libobs headers, and prebuilt `moq-ffi`) and run every check:

```sh
nix develop
just ci
```

See [CONTRIBUTING.md](CONTRIBUTING.md) and each component's README for building from source.

## License

Dual-licensed under [MIT](LICENSE-MIT) or [Apache-2.0](LICENSE-APACHE).

**Exception:** the OBS Studio plugin under [`plugin/`](plugin/) is licensed under **GPL-2.0-or-later** ([`plugin/LICENSE`](plugin/LICENSE)), because it links OBS Studio's GPL-2.0 `libobs`. Per GPLv2, its presence alongside `ingest/` and `js/` is mere aggregation and does not affect their MIT/Apache-2.0 licensing.
