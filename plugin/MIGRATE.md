# Migrating the obs-moq plugin

How to update your OBS setup for each breaking change, newest first.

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
the normalized settings. The same encrypted relay requirement now applies to
URL tokens. Pasting an empty `?jwt=` in the dock clears the previous token.

The dock's Advanced dialog and its saved TLS, protocol, reconnect,
and QUIC overrides are no longer read. Configure those options through
obs-websocket's stream-service settings or by editing the profile's service.json.
The dock's encoder latency selector was removed as well. The MoQ service applies its normal
low-latency encoder settings.

## 0.6 -> 0.22

### OBS Studio 33.0 or newer is required ([#120](https://github.com/moq-dev/obs/pull/120))

The plugin is built against OBS Studio 33.0.3. An older OBS skips it at startup, logging `compiled with newer libobs 33.0`, and the MoQ service, dock, and source are missing. Update OBS Studio to 33.0 or newer before updating the plugin.

On Apple silicon, the plugin now requires macOS 13 or newer to match OBS 33 and its Qt libraries.

OBS 33 also changed the plugin layout. Remove the old `obs-moq` folder before copying the update so a legacy `bin/64bit/obs-moq.dll`, Linux copy under `~/.config/obs-studio/plugins`, or Flatpak copy under `~/.var/app/com.obsproject.Studio/config/obs-studio/plugins` cannot be loaded accidentally. Install the new folder under the paths in [the install instructions](README.md#install).

### MoQ Sources start disconnected

The default **URL** is now empty. If your source relied on the old default, enter `http://localhost:4443` in its properties. Saved URLs keep working and **Broadcast name** still defaults to `obs/test`. Sources retry connection failures automatically. Check **Status** for errors or click **Reconnect** to try immediately.

### Going live fails at once when the relay is unreachable ([#8478](https://github.com/moq-dev/moq/pull/8478))

When the first connection reaches no server, Start Streaming fails right away with a connect failure instead of retrying for up to **Give up after (ms)**, which now applies only to reconnecting after a drop. Start again once the relay is reachable.

### Reconnecting after a drop never gives up by default ([#8265](https://github.com/moq-dev/moq/pull/8265))

**Give up after (ms)** defaults to 0, retrying forever, instead of 10000, and the output retries forever with **Advanced** off too. A dropped stream stays live in OBS, reconnecting, until you stop it. To fail the stream after 10 s as before, check **Advanced** and set **Give up after (ms)** to 10000.

### The MoQ output holds the video bitrate as a hard cap ([#9025](https://github.com/moq-dev/moq/pull/9025))

Going live rewrites each video encoder's rate control so its configured bitrate is a hard peak: x264 on ABR, CRF, or CQP runs capped VBR, NVENC on CQP runs CQVBR (CBR stays, with `bitrate` at the cap, and VBR stays, with `max_bitrate` at the cap), and every other encoder on a non-CBR mode runs CBR. Each replacement is logged as a warning. Rate options in `x264opts`, NVENC `opts`, or VA-API `ffmpeg_opts` stay as written and log a warning, since they can override the cap. An encoder already running uncapped for a recording makes the stream refuse to start: stop the recording first, or give the recording its own encoder. An encoder whose settings name no bitrate is left alone.

### The video bitrate follows the bandwidth estimate ([#5845](https://github.com/moq-dev/moq/pull/5845))

The configured video bitrate is now a ceiling: an encoder that can change its bitrate while live drops below it when the uplink narrows, with no opt-out. One that can't stays at its configured bitrate and logs why.
An encoder shared with a recording follows too, so give the recording its own encoder to keep it at the full rate.

### The MoQ service tunes the stream encoder for low latency ([#8775](https://github.com/moq-dev/moq/pull/8775))

Start Streaming with the MoQ service now turns off B-frames and caps the keyframe interval at 2 s on x264, NVENC, Quick Sync, AMF, VA-API, and VideoToolbox, keeping a shorter interval you chose. x264 and NVENC also turn off lookahead and pick their low-latency tune, Quick Sync runs its ultra-low latency mode, and AMF turns off pre-analysis. Other encoders are left unchanged. The dock's **Low latency** mode also caps the keyframe interval at 2 s.

### The audio-only and video-only outputs are gone ([#6762](https://github.com/moq-dev/moq/pull/6762))

The plugin registers only `moq_output`; `moq_output_audio` and `moq_output_video` no longer exist.
If an obs-websocket request or script creates either by id, create `moq_output` instead, and attach both a video and an audio encoder: `moq_output` does not start without both, so video-only streaming is no longer possible.
The audio-only output never worked: it failed to start without a video encoder.

### Broadcast names with an empty segment are refused ([#6648](https://github.com/moq-dev/moq/pull/6648))

A broadcast name with a leading, trailing, or doubled `/` fails to publish or play instead of being collapsed. Use the canonical name, such as `room/cam`.

### Congestion control choices are BBR and CUBIC ([#8850](https://github.com/moq-dev/moq/pull/8850), [#8944](https://github.com/moq-dev/moq/pull/8944))

The advanced **Congestion control** setting (`quic_congestion_control`) stores `bbr` or `cubic` instead of `delay` or `loss`. A service or scene collection saved with `delay` or `loss` refuses to go live with "congestion control 'delay' is not supported: pick BBR or CUBIC for Congestion control in the output's Advanced settings". Pick **BBR** (the old Delay-based), **CUBIC** (the old Loss-based), or **Automatic**, which is BBR.

### The idle timeout is per transport unless set to Custom ([#10367](https://github.com/moq-dev/moq/pull/10367), [#10130](https://github.com/moq-dev/moq/pull/10130))

The advanced **Idle timeout** is a menu: **Per transport**, the default, keeps 10 s over QUIC and 30 s over the WebSocket fallback, and **Custom** applies **Custom idle timeout (ms)** (stored as `quic_idle_timeout_ms`) to both. A value of 0 disables the local idle timeout. The relay can still enforce its own limit. A saved `quic_idle_timeout_ms` of 10000, the old default, becomes **Per transport**. Any other saved value, including 0, becomes **Custom** with that value.

### The keep-alive interval is the PING interval, and 0 is automatic ([#7449](https://github.com/moq-dev/moq/pull/7449), [#9876](https://github.com/moq-dev/moq/pull/9876))

The advanced **Keep-alive interval (ms)** is **PING interval (ms)**, still stored as `quic_keep_alive_ms`, so a saved value carries over. The new default is 0, which derives the interval from the effective idle timeout. QUIC also derives the cadence when the configured interval is at least as long as the effective idle timeout. Over the WebSocket fallback, select **Custom** for **Idle timeout** and set both **Custom idle timeout (ms)** and **PING interval (ms)** to 0. The connection then sends no pings if the relay also has no idle timeout and leaves `quic.ping_interval` unset.

### moq-transport drafts 14 to 17, 19, and 21 are gone ([#6753](https://github.com/moq-dev/moq/pull/6753), [#6754](https://github.com/moq-dev/moq/pull/6754))

A **Protocol version** pinned in the Advanced settings to `moq-transport-14` through `moq-transport-17`, `moq-transport-19`, or `moq-transport-21` no longer connects. Pick a listed version, or **Automatic (offer all)**.

### Key logging is opt-in ([#5907](https://github.com/moq-dev/moq/pull/5907))

`SSLKEYLOGFILE` alone no longer writes TLS session secrets.
For publishing, set `advanced: true` and `quic_keylog: true` in the profile's
`service.json` settings or through obs-websocket. For playback, turn on **TLS
key log** in the MoQ Source's properties. Without `SSLKEYLOGFILE` set, going
live fails or the source does not connect.
