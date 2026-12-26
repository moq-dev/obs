# Troubleshooting

Find your symptom, then try its fixes in order.

| Symptom | Section |
| --- | --- |
| No MoQ dock, service, or source in OBS | [The plugin does not appear in OBS](#the-plugin-does-not-appear-in-obs) |
| Connecting fails, times out, or repeats | [The connection fails or keeps reconnecting](#the-connection-fails-or-keeps-reconnecting) |
| `Unauthorized`, `Forbidden`, or a token is refused | [The relay refuses the token](#the-relay-refuses-the-token) |
| OBS says it is live, but nobody can watch | [OBS is live but nothing plays](#obs-is-live-but-nothing-plays) |
| `already running without a bitrate cap` | [Streaming fails while recording](#streaming-fails-while-recording) |
| MoQ Source is black or silent | [A MoQ Source is black or silent](#a-moq-source-is-black-or-silent) |
| A web page cannot set up OBS | [A web page cannot connect to OBS](#a-web-page-cannot-connect-to-obs) |
| `moq-ingest` rejects an encoder or does not fail over | [`moq-ingest` problems](#moq-ingest-problems) |

None of these? [Capture detailed logs](#capture-detailed-logs) and [open an issue](https://github.com/moq-dev/obs/issues). Remove tokens, stream keys, and private URLs from anything you share.

## The plugin does not appear in OBS

First open **Docks** and check **MoQ**: the dock stays hidden until you enable it.

If it is not listed there, open **Help → Log Files → View Current Log** and search for `obs-moq`:

| The log says | Fix |
| --- | --- |
| `obs-moq` under **Loaded Modules** | The plugin loaded. Enable **Docks → MoQ**. |
| `compiled with newer libobs` | OBS is older than the plugin needs. Update OBS to the [required version](../plugin/README.md#install). |
| `Module '…' not loaded` | A library is missing or the build is for another system. See the list below. |
| `Skipping module '…', is disabled` | Enable it in OBS's **Plugin Manager**, then restart OBS. |
| `… not on safe list` | OBS is in Safe Mode, which turns plugins off. Restart it normally. |
| Nothing | The files are in the wrong place. Compare them with the [install paths](../plugin/README.md#install). |

- **Wrong folder:** copy the inner `obs-moq` folder (`obs-moq.plugin` on macOS), not the versioned folder around it. On Windows the result is `C:\ProgramData\obs-studio\plugins\obs-moq\bin\64bit\obs-moq.dll`.
- **Intel Mac:** the plugin supports Apple silicon only.
- **macOS quarantine:** clear the flag from a build you trust with the [`xattr` command](../plugin/README.md#install).
- **Windows SmartScreen:** open the zip's **Properties**, check **Unblock**, and extract it again.
- **Linux:** a plugin built in this repository's Nix shell needs that shell's OBS. A distribution or Flatpak OBS has different libraries and is not expected to load it.
- **Flatpak:** it does not read `~/.config/obs-studio`. See its [plugin directory](../plugin/README.md#install).

## The connection fails or keeps reconnecting

| Dock status | Meaning and fix |
| --- | --- |
| `Relay URL is required` | Enter the relay URL, such as `https://cdn.moq.dev/anon`. |
| `Could not reach the relay` | Wrong host or port, DNS failure, or a relay that is down. For an `http://` URL, the relay's certificate fingerprint could not be fetched. |
| `Timed out reaching the relay` | A firewall is dropping traffic, or the port is wrong. See [UDP is blocked](#udp-is-blocked). |
| `Could not trust the relay certificate` | See [Self-signed certificates](#self-signed-certificates). |
| `Connect failed · the relay did not accept the session` | The server answered but did not start a MoQ session. Check that the URL is a MoQ relay, and set **Protocol version** back to automatic if you changed it. |
| `Relay request limit reached` | Publish fewer tracks, or ask the relay's operator to raise the limit. |
| `Unauthorized` or `Forbidden` | See [The relay refuses the token](#the-relay-refuses-the-token). |

If the first connection fails, the stream stops: fix the cause and go live again. After a drop, the plugin keeps retrying until you stop it.

### UDP is blocked

MoQ runs over QUIC, which uses UDP on the port in the relay URL (443 by default). If UDP is blocked, the plugin falls back to WebSocket over TCP. That keeps working but handles congestion less well.

The dock's `Dial` line shows only the URL's scheme, not the transport in use. To see the transport, [capture detailed logs](#capture-detailed-logs) or connect from a terminal with the [`moq` CLI](https://doc.moq.dev/bin/cli), then look for:

| Log text | Meaning |
| --- | --- |
| `transport=webtransport` | QUIC works |
| `using WebSocket fallback`, `transport=websocket` | UDP is blocked or slow to answer |
| `QUIC reachable again; leaving the WebSocket fallback` | Recovered |

Allow outbound UDP to the relay's port to restore QUIC. If neither transport connects, check that **WebSocket fallback** is still on in the advanced settings and that the relay accepts WebSocket.

### Self-signed certificates

- **Local relay:** use `http://localhost:4443`. The `http://` scheme fetches the generated certificate's fingerprint and trusts it. `https://` to the same relay fails.
- **Another relay with its own certificate:** in the advanced settings, set **Certificate fingerprint** or **Root certificate**.
- **Skip certificate verification** accepts any certificate. Use it only for development.

### TLS key log is on

With **TLS key log** on, connecting fails unless OBS was started with `SSLKEYLOGFILE` set to a file path. Turn the option off, or set the variable and restart OBS.

## The relay refuses the token

| Message | Fix |
| --- | --- |
| `Unauthorized` | The token is missing, wrong, or expired. Get a new one. The dock shows expired tokens this way too; detailed logs say `authorization token expired`. |
| `Forbidden` | The token is valid but does not cover this path. Compare the [full broadcast path](../README.md#broadcast-names) with what the token allows, including permission to publish or watch. |
| `Publish token requires an encrypted relay URL` or `Bearer token requires a secure relay URL` | Over `http://`, `ws://`, or `tcp://`, others could read the token. Use `https://`. For a local relay, allow anonymous access and leave the token empty. |
| `Remove the URL's jwt parameter before setting a bearer token` | Give the token once: in the token field or as `?jwt=` in the URL, not both. |

Not every path makes this check, so scripts must use an encrypted URL themselves. Prefer the token field, because URLs end up in screenshots and logs. The dock moves a pasted `?jwt=` into **Publish token** for you.

## OBS is live but nothing plays

OBS reports live once it is sending. [Check playback](../README.md#check-playback) with the `moq` CLI to find where media stops:

- **The catalog command prints nothing:** the names differ, or nothing reached the relay. Compare the full paths. `.hang` is part of the name, and nothing adds it for you.
- **The catalog prints, but no video plays:** the player may not support the codec. Try H.264 and AAC.
- **Playback starts late:** viewers join at a keyframe. Set the keyframe interval to 2 s or less.

## Streaming fails while recording

> Video encoder … is already running without a bitrate cap (rate control …). Stop the recording first, or give it its own encoder.

The stream needs a bitrate limit, but the recording already started the shared encoder without one. Either stop the recording and go live first, or separate them: in **Settings → Output**, set **Output Mode** to **Advanced**, and on the **Recording** tab choose a **Video Encoder** other than **(Use stream encoder)**.

## A MoQ Source is black or silent

Open the source's properties and read **Status**:

| Status | Fix |
| --- | --- |
| `Disconnected` | Enter the relay **URL**. It is empty by default. |
| `Connecting…` | See [connection problems](#the-connection-fails-or-keeps-reconnecting). |
| `Connected (waiting for broadcast)` | The relay works, but nobody is publishing that name. Compare it with the publisher's, `.hang` included. |
| An error ending in `(retrying…)` | It retries by itself. Click **Reconnect** to try now. |
| Any other error | It will not retry. Fix the URL, token, or setting it names. |
| `OBS has no audio output` | Choose a sample rate and channels in **Settings → Audio**, then restart OBS. |
| `Playing` | Media is arriving. Check the source's visibility, volume, and mute, then the log. |

These lines in **Help → Log Files** explain the rest:

| Log line | Meaning |
| --- | --- |
| `Unknown or unsupported codec` | Publish H.264, HEVC, or AV1 video with AAC or Opus audio. |
| `Waiting for keyframe...` | Normal while joining. If it repeats, shorten the publisher's keyframe interval. |
| `Unsupported audio channel count` | Publish a channel layout OBS supports, such as stereo. |

## A web page cannot connect to OBS

[`@moq/obs`](../js/README.md) reports why in `ConnectError.reason`:

| Reason | Fix |
| --- | --- |
| `unreachable` | Start OBS and check **Enable WebSocket server** in **Tools → WebSocket Server Settings**. The port must match, 4455 by default. Safe Mode does not start the server. |
| `refused` | Copy the password again from **Show Connect Info**. |
| `denied` | The browser blocked access to apps on this device. In the site's permissions, allow access to local apps or the local network (Chrome calls the permission `loopback-network`, and `local-network-access` in versions 142 to 144), then reload. |
| `blocked` | The browser refused to open the socket. Try Chrome or Firefox. |
| `unsupported` | Something other than obs-websocket 5 is on that port. Check the port, and use OBS 28 or newer. |

**Safari** cannot connect from an HTTPS page, because it blocks `ws://` to the same computer. Use Chrome or Firefox.

Once connected:

| Error | Fix |
| --- | --- |
| `the MoQ plugin is not loaded` | [Install the plugin](../plugin/README.md#install), or update OBS if the message names a version. |
| `stop OBS's running outputs first` | Stop the stream, recording, replay buffer, and virtual camera before `configure`. |
| `RequestError` with code 601 | A source with that name exists. Pass another `name`, or `upsert: true`. |
| `Turn on Studio Mode in OBS` | Turn it on, or add the source to the program scene. |
| `OBS stopped the stream before it went live`, `OBS did not go live within 30 s` | The stream failed inside OBS. Check **Help → Log Files** and [connection problems](#the-connection-fails-or-keeps-reconnecting). |

`start()` can succeed even when the relay is unreachable, because OBS starts its output first. Watch `obs.stream` for `stopped`.

## `moq-ingest` problems

Check the config first. This starts no listeners:

```bash
moq-ingest --config config.toml --check-config
```

### The encoder is rejected

The reason goes to the encoder and to the `moq-ingest` log:

| Reason | Fix |
| --- | --- |
| `no matching route` | No `[[routes]]` entry matches the app and stream key. For `rtmp://host/live`, the app is `live`. |
| `unauthorized` | The routing webhook answered 401 or 403. Check `[webhook].bearer_token` and the stream key. |
| `publish denied`, or your own text | The routing webhook answered `"allow": false`. |
| `routing service unavailable` | The webhook failed or timed out (`timeout_ms`, 3 s by default). Set `fallback_to_static = true` to use `[[routes]]` instead. |
| `server at capacity` | `max_streams` was reached. Raise it or add another server. |
| `routing error` | The routing result was unusable. The log has the cause. |
| `moq-ingest accepts publishes only` | A player connected. Watch from the MoQ relay instead. |

### A target does not receive media

`GET /v1/streams` shows each target's [`state`](../ingest/README.md#response-formats) and `last_error`. `failed` means a bad URL or token, which is not retried: fix it with `PUT /v1/streams/{id}/targets`. A rising `messages_dropped` means that target cannot keep up.

### Failover is slower than `failover_after_ms`

`failover_after_ms` (3 s by default) starts only once every active target is known to be unhealthy. A target that closes its connection is noticed at once. One that goes silent, such as a dead network path, is noticed only when the connection's idle timeout ends: 10 s for QUIC, 30 s for WebSocket. Expect about 13 s and 33 s before the standby is promoted, plus the wait for the next keyframe.

If you already know the primary is down, do not wait: use [break-glass](../ingest/README.md#break-glass--admin-api).

### Check that break-glass worked

After `POST /v1/break-glass`:

1. In the response, `streams_notified` should match the number of live streams.
2. In `GET /v1/streams`, targets in the disabled group become `disabled` and the promoted ones `connected`, with `messages_forwarded` rising. During the switch both can be connected.
3. Watch the backup at its provider.

`failover_active` stays `false`: it reports automatic failover only. If nothing was promoted, compare `promoted_groups` with each target's `group`. Clear the override with `DELETE /v1/break-glass`, because it also applies to new streams.

### `/readyz` answers `503`

`status` in the response gives the reason. `draining` lasts until `DELETE /v1/drain` or a restart. `full` means `max_streams` was reached: raise it or add another server.

### A renewed certificate is not served

Send `SIGHUP` after replacing the files, then check the log. `reloaded RTMPS certificate` means new connections get the new one. `failed to reload RTMPS certificate` names the cause, and the previous certificate stays in use: check that both files are readable, valid PEM, and belong together, then send `SIGHUP` again.

## Capture detailed logs

The plugin's own `[obs-moq]` messages are in **Help → Log Files**. Connection details from the MoQ library go to standard error instead, until [moq-dev/moq#14074](https://github.com/moq-dev/moq/issues/14074) is fixed. Quit OBS, then start it from a terminal with `RUST_LOG` set:

**Linux**

```bash
RUST_LOG=debug obs 2> obs-moq.log
```

**Linux (Flatpak)**

```bash
flatpak run --env=RUST_LOG=debug com.obsproject.Studio 2> obs-moq.log
```

**macOS**

```bash
RUST_LOG=debug /Applications/OBS.app/Contents/MacOS/OBS 2> ~/obs-moq.log
```

**Windows (PowerShell)**

```powershell
$env:RUST_LOG = "debug"
$obs = "C:\Program Files\obs-studio\bin\64bit"
Start-Process "$obs\obs64.exe" -WorkingDirectory $obs -RedirectStandardError "$env:TEMP\obs-moq.log"
```

Reproduce the problem, quit OBS, and read the file. `moq-ingest` and the `moq` CLI log to the terminal; set `RUST_LOG=debug` for `moq-ingest` the same way.
