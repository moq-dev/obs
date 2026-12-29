# Migrating the obs-moq plugin

How to update your OBS setup for each breaking change, newest first.

## Relay and source settings are scoped and renamed

The MoQ service keeps three connection settings, under new names, and ignores
every other one that `advanced` used to turn on:

| Old key, with `advanced: true` | New key |
| --- | --- |
| `insecure_tls` (boolean) | `insecure_tls_origin` (`scheme://host[:port]`) |
| `tls_disable_verify` | ignored |
| `quic_keylog` | `keylog` |
| `version` | `protocol_version` |

The certificate bypass is development-only and applies only when its normalized
origin matches the current relay. A malformed origin fails before dialing, and a
different relay keeps certificate verification enabled. The dock clears
`insecure_tls_origin`, `keylog`, and `protocol_version` when changing relay
origins, while a path-only change keeps them. OBS shows no control for these, so
use obs-websocket's `SetStreamServiceSettings` or edit the profile's
`service.json` while OBS is closed. Legacy `insecure_tls` and `quic_keylog`
values are ignored.

The bind address, timeout, reconnect, congestion control, QUIC, qlog, and WebSocket
settings now always use the library's defaults. `tls_fingerprint`, `tls_root`, and
`tls_host_name` are gone too: use `http://` for a local relay with a generated
certificate, and a certificate the computer trusts for any other. A stream that
relied on one of them fails to connect rather than skipping verification.

## Stock OBS encoders keep their rate control

Going live now keeps the rate control you selected in **Settings → Output**.
A shared encoder already recording without a bitrate cap no longer blocks
streaming. The MoQ service still requests low latency and a keyframe interval
of at most two seconds. It leaves custom encoder options alone, so remove any
options that override the tune or keyframe interval if you see extra latency.

Choose **CBR** and set a positive video bitrate to have MoQ advertise it in
the catalog and reserve bandwidth. Encoders without a rate-control setting
get the same treatment. If the encoder supports live bitrate changes, MoQ
also adjusts the bitrate to follow bandwidth grants. This affects recordings
that share the encoder. Use a separate recording encoder to keep its rate fixed.

Other modes, including VBR, CQP, CRF, ICQ and CQVBR, publish without a
configured bitrate hint, reservation or automatic bitrate changes. Simulcast
renditions still have fallback priorities in every mode.

## Thin MoQ dock

The MoQ dock now configures OBS's native streaming service and uses OBS's Start
Streaming lifecycle. Its Custom Encoding tab, Quality and Performance profiles,
and private background output were removed. Configure encoders in OBS Settings →
Output instead. Go Live may ask to replace the current profile's streaming
service. Use a separate OBS Profile when you need to keep an existing service or
stream key. If the profile has a connected streaming account, Go Live requires
you to disconnect it or switch to a separate profile first. Before switching
from another service to MoQ, stop recording, the replay buffer, and the virtual
camera so OBS can apply the MoQ encoder settings. Turn off Enhanced Broadcasting
in Settings → Stream before using Go Live. OBS can otherwise reuse its RTMP
setup and log the full relay URL.

For services configured through obs-websocket or service.json, the plugin moves
a URL `?jwt=` into an empty `bearer_token` field before connecting. OBS saves
the normalized settings. The same encrypted relay requirement applies to URL
tokens, including MoQ Source URLs. Pasting an empty `?jwt=` in the dock clears
the previous token.

The dock's Advanced dialog and encoder latency selector were removed. The MoQ
service applies its normal low-latency encoder settings.

## 0.6 -> 0.22

### OBS Studio 33.0 or newer is required ([#120](https://github.com/moq-dev/obs/pull/120))

The plugin is built against OBS Studio 33.0.3. An older OBS skips it at startup, logging `compiled with newer libobs 33.0`, and the MoQ service, dock, and source are missing. Update OBS Studio to 33.0 or newer before updating the plugin.

On Apple silicon, the plugin now requires macOS 13 or newer to match OBS 33 and its Qt libraries.

OBS 33 also changed the plugin layout. Remove the old `obs-moq` folder before copying the update so a legacy `bin/64bit/obs-moq.dll`, Linux copy under `~/.config/obs-studio/plugins`, or Flatpak copy under `~/.var/app/com.obsproject.Studio/config/obs-studio/plugins` cannot be loaded accidentally. Install the new folder under the paths in [the install instructions](README.md#install).

### MoQ Sources start disconnected

The default **URL** and **Broadcast name** are now empty. If your source relied
on the old defaults, enter the relay URL and broadcast in its properties. An
empty broadcast follows the URL's own path. Saved URLs keep working and
**TLS key log** is now stored as `keylog` instead of `quic_keylog`. Sources retry
connection failures automatically. Check **Status** for errors or click
**Reconnect** to try immediately.

### Going live fails at once when the relay is unreachable ([#8478](https://github.com/moq-dev/moq/pull/8478))

When the first connection reaches no server, Start Streaming fails right away with a connect failure instead of retrying. Start again once the relay is reachable.

### Reconnecting after a drop never gives up by default ([#8265](https://github.com/moq-dev/moq/pull/8265))

A dropped stream stays live in OBS, reconnecting, until you stop it, instead of failing after 10 s.

### The MoQ service tunes the stream encoder for low latency ([#8775](https://github.com/moq-dev/moq/pull/8775))

Start Streaming with the MoQ service now turns off B-frames and caps the keyframe interval at 2 s on x264, NVENC, Quick Sync, AMF, VA-API, and VideoToolbox, keeping a shorter interval you chose. x264 and NVENC also turn off lookahead and pick their low-latency tune, Quick Sync runs its ultra-low latency mode, and AMF turns off pre-analysis. Other encoder-specific settings are left unchanged.

### The audio-only and video-only outputs are gone ([#6762](https://github.com/moq-dev/moq/pull/6762))

The plugin registers only `moq_output`; `moq_output_audio` and `moq_output_video` no longer exist.
If an obs-websocket request or script creates either by id, create `moq_output` instead, and attach both a video and an audio encoder: `moq_output` does not start without both, so video-only streaming is no longer possible.
The audio-only output never worked: it failed to start without a video encoder.

### Broadcast names with an empty segment are refused ([#6648](https://github.com/moq-dev/moq/pull/6648))

A broadcast name with a leading, trailing, or doubled `/` fails to publish or play instead of being collapsed. Use the canonical name, such as `room/cam`.

### moq-transport drafts 14 to 17, 19, and 21 are gone ([#6753](https://github.com/moq-dev/moq/pull/6753), [#6754](https://github.com/moq-dev/moq/pull/6754))

A relay that speaks only `moq-transport-14` through `moq-transport-17`, `moq-transport-19`, or `moq-transport-21` can no longer be reached. Update the relay.

### Key logging is opt-in ([#5907](https://github.com/moq-dev/moq/pull/5907))

`SSLKEYLOGFILE` alone no longer writes TLS session secrets.
For publishing, set `keylog: true` in the profile's
`service.json` settings or through obs-websocket. For playback, turn on **TLS
key log** in the MoQ Source's properties. Without `SSLKEYLOGFILE` set, going
live fails or the source does not connect.
