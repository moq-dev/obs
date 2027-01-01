# Troubleshooting

Find your symptom, then try its fixes in order.

| Symptom | Section |
| --- | --- |
| No MoQ dock, service, or source in OBS | [The plugin does not appear in OBS](#the-plugin-does-not-appear-in-obs) |
| Connecting fails, times out, or repeats | [The connection fails or keeps reconnecting](#the-connection-fails-or-keeps-reconnecting) |
| `Unauthorized`, `Forbidden`, or a token is refused | [The relay refuses the token](#the-relay-refuses-the-token) |
| OBS says it is live, but nobody can watch | [OBS is live but nothing plays](#obs-is-live-but-nothing-plays) |
| MoQ Source is black or silent | [A MoQ Source is black or silent](#a-moq-source-is-black-or-silent) |
| OBS crashes on quit while a Browser Source plays audio on macOS | [OBS crashes on quit with Browser Source audio](#obs-crashes-on-quit-with-browser-source-audio) |
| A web page cannot set up OBS | [A web page cannot connect to OBS](#a-web-page-cannot-connect-to-obs) |
| `moq-ingest` rejects an encoder or does not fail over | [`moq-ingest` problems](#moq-ingest-problems) |

None of these? [Capture detailed logs](#capture-detailed-logs) and [open an issue](https://github.com/moq-dev/obs/issues). Remove tokens, stream keys, and private URLs from anything you share.

## The plugin does not appear in OBS

First open **Docks** and check **MoQ**: the dock stays hidden until you enable it.

If it is not listed there, open **Help → Log Files → View Current Log** and search for `obs-moq`:

| The log says | Fix |
| --- | --- |
| `obs-moq` under **Loaded Modules** | The plugin loaded. Enable **Docks → MoQ**. |
| `compiled with newer libobs 33.0` | Update to [OBS Studio 33.0 or newer](../plugin/README.md#install). |
| `Module '…' not loaded` | A library is missing or the build is for another system. See the list below. |
| `Skipping module '…', is disabled` | Enable it in OBS's **Plugin Manager**, then restart OBS. |
| `… not on safe list` | OBS is in Safe Mode, which turns plugins off. Restart it normally. |
| Nothing | The files are in the wrong place. Compare them with the [install paths](../plugin/README.md#install). |

- **Wrong folder:** copy the inner `obs-moq` folder (`obs-moq.plugin` on macOS), not the versioned folder around it. On Windows the result is `C:\ProgramData\obs-studio\plugins\obs-moq\obs-moq.dll`.
- **Mac compatibility:** the plugin requires Apple silicon and macOS 13 or newer.
- **macOS quarantine:** clear the flag from a build you trust with the [`xattr` command](../plugin/README.md#install).
- **Windows SmartScreen:** open the zip's **Properties**, check **Unblock**, and extract it again.
- **Linux:** a plugin built in this repository's Nix shell needs that shell's OBS. A distribution or Flatpak OBS has different libraries and is not expected to load it.
- **Flatpak:** it does not read `~/.local/share/obs-studio`. See its [plugin directory](../plugin/README.md#install).

## The connection fails or keeps reconnecting

| Dock message | Meaning and fix |
| --- | --- |
| `A valid relay URL is required` | Include the scheme, for example `https://cdn.moq.dev/anon`. |
| `Unsupported relay URL scheme` | Start the URL with `https://`. The plugin also accepts `http`, `ws`, `wss`, `moqt`, `moql`, `tcp`, `tls`, and `unix`. |
| `Disconnect streaming account` | The profile has a connected account (`Auth/Type` is set). Create a new profile under **Profile → New** or disconnect the account in **Settings → Stream**. |
| `Disable Enhanced Broadcasting in Settings → Stream or use a separate OBS Profile` | Turn off **Enhanced Broadcasting** (`Stream1/EnableMultitrackVideo`) in **Settings → Stream** and apply the change, or use a separate profile. OBS can otherwise log the full relay URL during RTMP setup. |
| `Stop recording, replay buffer and virtual camera before switching to MoQ` | Stop those outputs before going live so OBS can apply MoQ's encoder settings. |
| `Replace streaming service` | **Go Live** saves MoQ over the current service. Choose **No** and create a new profile to keep the old service and key. |
| `Another streaming service is active` | Stop the current stream in OBS before using the MoQ dock. |
| `OBS did not activate the MoQ output` | Check the relay URL, service, and encoders under **Settings → Output**. Open **Help → Log Files → View Current Log** for the OBS error. |
| `Reconnecting…` | The relay connection dropped. Check the network and the error shown alongside the status. |

The dock displays the error from OBS or the relay directly. For a timeout, check the host, port, DNS and [UDP access](#udp-is-blocked). For a certificate error, see [Self-signed certificates](#self-signed-certificates). For an authorization error, see [The relay refuses the token](#the-relay-refuses-the-token).

If the first connection fails, fix the cause and go live again. After a drop, the plugin retries until you stop it by default.

### UDP is blocked

MoQ runs over QUIC, which uses UDP on the port in the relay URL (443 by default). If UDP is blocked, the plugin falls back to WebSocket over TCP. That keeps working but handles congestion less well.

The dock's `Dial` line shows only the URL's scheme, not the transport in use. To see the transport, [capture detailed logs](#capture-detailed-logs) or connect from a terminal with the [`moq` CLI](https://doc.moq.dev/bin/cli), then look for:

| Log text | Meaning |
| --- | --- |
| `transport=webtransport` | QUIC works |
| `using WebSocket fallback`, `transport=websocket` | UDP is blocked or slow to answer |
| `QUIC reachable again; leaving the WebSocket fallback` | Recovered |

Allow outbound UDP to the relay's port to restore QUIC. If neither transport connects, check that the relay accepts WebSocket.

### Self-signed certificates

- **Local relay:** use `http://localhost:4443`. The `http://` scheme fetches the generated certificate's fingerprint and trusts it. `https://` to the same relay fails.
- **Another relay with its own certificate:** give the relay a certificate from a public CA, or add its CA to the trusted certificates of the computer running OBS.
- **Development only:** set `insecure_tls_origin` to the exact TLS origin, such as `https://localhost:4443`, on the MoQ service. It accepts any certificate only for that origin, so anyone on the network path can read the stream and its token. A malformed value fails before dialing, and a different relay keeps verification enabled. The dock shows `TLS verification disabled` while active and clears the setting when you switch origins. Configure it with obs-websocket's `SetStreamServiceSettings`, or edit the profile's `service.json` while OBS is closed.

### TLS key log is on

With **TLS key log** on (`keylog: true` on the MoQ service, or **TLS key log** in source properties), connecting fails unless OBS was started with `SSLKEYLOGFILE` set to a file path. Turn the option off, or set the variable and restart OBS.

## The relay refuses the token

| Message | Fix |
| --- | --- |
| `Unauthorized` or `authorization token expired` | The token is missing, wrong, or expired. Get a new one. |
| `Connected · new token not in use` | Check the reason in the dock's stats. Enter a valid replacement in **Publish token** and press Enter to renew it while live. |
| `Forbidden` | The token is valid but does not cover this path. Compare the [full broadcast path](../README.md#broadcast-names) with what the token allows, including permission to publish or watch. |
| `Bearer token requires a secure relay URL` | Over `http://`, `ws://`, or `tcp://`, others could read the token. Use `https://`. For a local relay, allow anonymous access and leave the token empty. |
| `Cleartext relay URL must not contain userinfo` | Remove the `user:password@` authority from an `http://`, `ws://`, or `tcp://` relay URL. Cleartext credentials are rejected before dialing. |
| `Remove the URL's jwt parameter before setting a bearer token` | Give the token in the explicit token field. The `@moq/obs` SDK rejects `?jwt=` in every relay URL, including a URL without a token field. |
| `Relay URL contains an invalid or duplicate jwt parameter` | Keep at most one `?jwt=` parameter in the URL, with no embedded NUL bytes, or move it to **Publish token**. |
| `Invalid insecure_tls_origin: expected a TLS relay origin (scheme://host[:port])` | Use only a TLS origin with no path, query, fragment, wildcard, or userinfo. `tls://` also requires an explicit port. |
| `Stream destination changed. Restart before renewing the token.` | Stop and start the stream after changing the relay URL or broadcast name before presenting a new token. |

The dock, MoQ output, and MoQ Source enforce the secure-URL check, including an unpeeled `?jwt=` in a source URL. Prefer the token field, because URLs end up in screenshots and logs. The dock moves a pasted `?jwt=` into **Publish token** for you.

The `@moq/obs` SDK validates every relay URL before sending an OBS request and rejects `?jwt=`
unconditionally. Prefer its token field, because URLs end up in screenshots and logs.

## OBS is live but nothing plays

OBS reports live once it is sending. [Check playback](../README.md#check-playback) with the `moq` CLI to find where media stops:

- **The catalog command prints nothing:** the names differ, or nothing reached the relay. Compare the full paths. `.hang` is part of the name, and nothing adds it for you.
- **The catalog prints, but no video plays:** the player may not support the codec. Try H.264 and AAC.
- **Playback starts late:** viewers join at a keyframe. Set the keyframe interval to 2 s or less.

## A MoQ Source is black or silent

Open the source's properties and read **Status**:

| Status | Fix |
| --- | --- |
| `Disconnected` | Enter the relay **URL**. It is empty by default. A source with no URL stays disconnected even when it is shown. |
| `Paused (hidden)` | The source has a configured relay URL and **Pause when not visible** is enabled. Show the source to resume media and viewer demand. |
| `Connecting…` | See [connection problems](#the-connection-fails-or-keeps-reconnecting). |
| `Connected (waiting for broadcast)` | The relay works, but nobody is publishing that name. Compare it with the publisher's, `.hang` included. |
| An error ending in `(retrying…)` | It retries by itself. Click **Reconnect** to try now. |
| Any other error | It will not retry. Fix the URL, token, or setting it names. |
| `Video: no supported rendition`, `Audio: no supported rendition` | No enabled track in the catalog could be decoded. Publish H.264, HEVC, or AV1 video with AAC or Opus audio, and a supported audio channel count (1–8 channels). |
| `Video: <codec> · <error>`, `Audio: <error>`, `Catalog: <error>` | Subscribing or decoding failed. Check the error text and **Help → Log Files**. |
| `OBS has no audio output` | Choose a sample rate and channels in **Settings → Audio**, then restart OBS. |
| `Playing` | Media is arriving. Check the source's visibility, volume, and mute, then the log. On macOS, the line below **Status** also notes `VideoToolbox · IOSurface` or a `CPU` fallback reason. |

These lines in **Help → Log Files** explain the rest:

| Log line | Meaning |
| --- | --- |
| `Video track error:` / `Audio track error:` / `Catalog subscription error:` | Track decode or subscription failed. Publish H.264, HEVC, or AV1 video with AAC or Opus audio. |
| `Unsupported audio channel count` | Publish a channel layout OBS supports (1–8 channels, such as mono or stereo). |
| `Using CPU video delivery:` | macOS hardware decode or GPU conversion fell back to CPU for the reason shown. |

## A Browser Source guest is blank

A `moq.watch?obs=1` page is transparent until video arrives, so a wrong address looks like an empty source with no error.

- **No `relay` in the URL:** the page connects to `https://cdn.kixel.ai`. Add `&relay=` with the relay the guest publishes to, such as `&relay=https%3A%2F%2Fcdn.moq.dev`. `@moq/obs` adds it for you.
- **Added over obs-websocket on macOS, including with `@moq/obs`:** the first Browser Source since OBS started stays blank and silent, because OBS's browser engine never starts. `@moq/obs` reports it as a `BrowserStallError`, but only when OBS is not live: a guest added while OBS streams, records or runs any other output is not checked, so adding it succeeds and it can still be blank. Other clients always see the request succeed. Quit and reopen OBS; the saved source then plays. This does not happen if the scene collection already had a Browser Source when OBS started. See [moq-dev/obs#250](https://github.com/moq-dev/obs/issues/250).
- **The relay is right:** compare the project and broadcast name with the publisher's, `.hang` included, then [check playback](../README.md#check-playback).
- **Picture but no mixer meter:** tick **Control audio via OBS** in the source's properties.

## OBS crashes on quit with Browser Source audio

On macOS, stock OBS 33.1.0 can crash on a normal quit if it started minimized to the system tray and a Browser Source is playing through **Control audio via OBS**. This happened with both a `moq.watch` guest and a plain page playing a tone. The macOS crash report shows `EXC_BAD_ACCESS` on the `AudioInputDevice` thread.

- **To keep mixer audio**, start OBS with its main window shown. Clear **Settings → General → System Tray → Minimize to system tray when started** and remove the [tray startup flag](browser-source-cef-benchmark.md#macos-quit-test-on-obs-3310) from any launch command.
- **If you need to start minimized**, untick **Control audio via OBS** in the Browser Source properties (`rerouteAudio: false` in `@moq/obs`). The page plays through the system audio output. Check your stream or recording separately because the guest no longer feeds its OBS mixer channel.

A last-second scene item lock change survived all six normal quit crashes. Other edits were not tested.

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
| `connected streaming account` | The target profile has `Auth/Type` set. Disconnect the account in **Settings → Stream**, or configure a separate profile. |
| `invalid relay URL`, `unsupported relay URL scheme`, or `relay URL must include` | Use a complete MoQ URL with one of `http`, `https`, `ws`, `wss`, `moqt`, `moql`, `tcp`, `tls`, or `unix`. Include a host for network schemes, a port for `tcp` and `tls`, and a path for `unix`. |
| `relay URL must not contain` or `relay URL must not include a fragment` | Remove whitespace, backslashes, an empty `@` userinfo, and any `#fragment`. A username or password needs an encrypted scheme. |
| `WHIP URL` or `Bearer token requires a secure WHIP URL` | WHIP endpoints must use HTTPS. Loopback HTTP is allowed only without a token. Pass the final HTTPS endpoint because OBS can forward a bearer token across redirects. |
| `remove the jwt parameter` | Remove `?jwt=` from the URL and pass the credential as `token`. The SDK rejects mixed-case and encoded JWT keys too, even when no token field is set. |
| `token must not be blank or padded` | Pass a non-empty token without leading or trailing whitespace. Cleartext relay schemes cannot carry bearer tokens. |
| `invalid MoQ broadcast path` | Remove whitespace and leading, trailing, or doubled slashes. Native sources and destinations also allow an empty broadcast. |
| `RTMP server URL` | Use an `rtmp:` or `rtmps:` URL with a hostname. Remove whitespace, backslashes, an empty `@` userinfo, any `#fragment`, and `//` in the path. Only `rtmps:` can carry a username or password. |
| `RequestError` with code 601 | A source with that name exists. Pass another `name`, or `upsert: true`. |
| `OBS Browser Source (browser_source) is unavailable` | Install an OBS build with browser support (CEF). Some Linux packages omit it. See [guest setup](../README.md#bring-in-a-guest). |
| `OBS's browser engine did not start` (`BrowserStallError`) | The source was added. Quit and reopen OBS to play it. Pass `upsert: true` to add it again. See [a blank guest](#a-browser-source-guest-is-blank). |
| `rename the OBS source "MoQ browser check (temporary)"` | `@moq/obs` needs that name for a short check on macOS, and a source of yours has it. Rename yours. |
| `refusing to overwrite non-MoQ source` or `refusing to overwrite non-Browser source` | `upsert: true` matched a different input kind. Pass another `name`. |
| `Turn on Studio Mode in OBS to add a source to the preview scene` | Turn on Studio Mode, or add the source to the program scene. |
| `OBS stopped the stream before it went live`, `OBS did not go live within 30 s` | The stream failed inside OBS. Check **Help → Log Files** and [connection problems](#the-connection-fails-or-keeps-reconnecting). |

`start()` resolves after the relay accepts the MoQ session and rejects when the initial connection fails. Watch `obs.stream` and [check playback](../README.md#check-playback) before telling the user they are live.

The stock `moq import webrtc` WHIP listener does not verify bearer tokens. When a WHIP destination
uses `token`, put an authenticating TLS proxy in front of the listener and configure the SDK with
the proxy's final HTTPS URL.

While the first connection is pending, OBS 33 rejects ordinary Stop and `StopStream` with code 501 because the output is inactive. The dock enables Stop once streaming starts; force-stopping or destroying the output cancels the dial. `start()` waits 30 seconds for OBS to go live—if a slow dial finishes after that deadline, OBS can still connect on its own.

If `configure` is interrupted while reloading OBS's only profile, a temporary `__moq_reload_<uuid>` profile can stay in the **Profile** menu. The SDK never deletes one left by an earlier session, because it cannot tell whether you have since put settings in it. To remove it:

1. Rerun `configure()` with the same `profile`, so your own profile finishes reloading.
2. Stop all outputs, select the `__moq_reload_<uuid>` profile in the **Profile** menu, and check that it has no settings you want to keep.
3. Choose **Profile → Remove**. OBS removes the *selected* profile, so confirm only if the prompt names `__moq_reload_<uuid>`.
4. Select your own profile again. OBS switches to the first one left, which may be a different one.

## `moq-ingest` problems

Check the config first. This starts no listeners:

```bash
moq-ingest --config config.toml --check-config
```

At startup, `moq.tls_disable_verify = true` logs a warning because any MoQ relay certificate is accepted. A static route containing only `standby` targets is accepted for backup-only deployments and logs that matching publishes wait `failover_after_ms` before promotion.

Each static route needs a nonblank `stream_key`, at least one target, and nonblank, unique target IDs. `rtmp.max_streams` must be positive. When `admin.token` or `webhook.bearer_token` is set, it must not be blank. Webhook URLs must be HTTP(S) URLs with hosts. Use a positive `target_queue_capacity`, positive dial, write, cutover, and webhook timeouts, and `0 < reconnect_min_ms <= reconnect_max_ms`. Zero is valid for `failover_after_ms` to request immediate promotion.

Admin target updates validate the complete replacement before changing a live stream. `400` means an empty, duplicate, blank, or unusable target set. `422` means an unknown or cross-protocol request field. Break-glass `POST` requires at least one nonblank group and rejects `updated_at` or a group listed as both disabled and promoted. Use `DELETE /v1/break-glass` to clear the override.

### The configuration is rejected

Use the zero-based indices in `invalid routes[i].targets[j]` to find the affected `[[routes.targets]]` entry. Remove the misplaced field even if its value is empty.

| Error | Fix |
| --- | --- |
| `stream_key is only valid for kind = "rtmp"` | Remove `stream_key` from the MoQ target. Keep the incoming key on `[[routes]]`. |
| `broadcast is only valid for kind = "moq"` | Remove `broadcast` from the RTMP target. |
| `MoQ target ... must not contain {stream_key}` | Use a fixed public broadcast name. Map per-broadcaster public names in the routing webhook. |
| `invalid ... template placeholder` | Use only `{app}`, or `{app}` and `{stream_key}` for RTMP targets. |
| `target URL must not contain whitespace or backslashes` | Check the expanded URL, including values substituted for placeholders. Remove padding and use forward slashes. |
| `target URL must not contain empty userinfo` | Remove the empty `@` or `:@` before the hostname. |
| `MoQ target URL must use an encrypted scheme when carrying credentials` | Move `?jwt=` or URL userinfo to an HTTPS, WSS, or other encrypted relay URL. |
| `RTMP target URL must use rtmps:// when carrying userinfo` | Remove URL userinfo or use the provider's RTMPS endpoint. |
| `RTMP target URL must not contain empty path segments` | Use `/<app>/<key>` or set `stream_key` separately and end the URL at `/<app>` or `/<app>/`. |
| `RTMP target URL must not include a query string when stream_key is set` | Append provider query parameters to the explicit `stream_key`, or omit it and embed the key in the URL path. |
| `routes[j] is shadowed by routes[i]` | Remove duplicate rules and put specific matches before wildcard fallbacks. Omit `app` to match every app. Blank values are invalid. |
| `MoQ target URL contains an invalid or duplicate jwt parameter` | Keep a single `jwt` without NUL bytes. Checks ignore case, tabs and line breaks in decoded keys. For Unix sockets, check the first decoded `path` query. |
| `MoQ target URL must not include a fragment` or `RTMP target URL must not include a fragment` | Remove the `#` and fragment, even if the fragment is empty. |
| `--healthcheck and --check-config cannot be used together` | Run the config check separately from the probe against the running server. |

Set `webhook.route_url` before enabling `fallback_to_static`. A `webhook.bearer_token` requires `webhook.route_url`, `webhook.event_url`, or `[multitrack].config_webhook_url`.

### OBS Enhanced Broadcasting cannot download a config

When using `@moq/obs`'s RTMP `multitrack` option, fetch the key-free GoLiveConfig from the backend because the ingest listener does not provide CORS. If OBS cannot initialize a requested encoder, it prompts to continue without multitrack. Accepting that prompt starts a single-track stream.

1. Check `[multitrack].bind`, `--multitrack-bind` or `MOQ_INGEST_MULTITRACK_BIND`. With no bind address the feature stays off. Probe `GET /healthz` on that listener and route `POST /v1/multitrack-config` there. Keep it on loopback or a private interface behind HTTPS because the request carries the stream key. Never proxy the admin listener publicly.
2. Run `--check-config`. Set `ingest_urls` to one base per RTMP(S) scheme with a single path segment matching `app` (default `live`), or configure `config_webhook_url`. Set `max_video_tracks` to 1–10 and `max_aggregate_bitrate_kbps` to a positive Kbps value. Allow 128 Kbps per AAC track plus video.
3. An HTTP 200 with `status.result = "error"` means OBS received a refusal. Check the key and app, then the routing and config webhooks. Allow both calls to complete within four seconds. HTTP 413 means the request exceeded 64 KiB.
4. With `--config-url`, use **Amazon IVS → Auto (RTMPS, Recommended)** for RTMPS. A specific regional server overrides the returned endpoint and receives the key. For **Service → Custom**, follow the [curl and Config Override instructions](../ingest/README.md#custom-service-and-one-time-configuration). OBS skips the download.

### Enhanced Broadcasting on Windows uses NVENC instead of Intel QSV, or logs `qsv failed to load`

The built-in config picks the encoder for the GPU OBS renders on, which is `Adapter 0` under `Available Video Adapters` in the OBS log. To use QSV on a PC that lists another GPU first, open Windows **Settings → System → Display → Graphics**, add `obs64.exe`, choose **Power saving** and restart OBS. Check that the log now lists the Intel GPU as `Adapter 0`. For **Service → Custom**, also [fetch a Config Override](../ingest/README.md#custom-service-and-one-time-configuration) with `system.name` set to `Windows` and the Intel `vendor_id` (32902).

Do not select the Intel GPU by editing `AdapterIdx` in `user.ini`. With another vendor's GPU listed first, OBS 33.0.3 then fails with `MFX_ERR_NOT_FOUND` and `qsv failed to load`, even for ordinary QSV recording. If you already changed it, set it back to 0 before using the steps above.

### Enhanced Broadcasting on Linux shows black video or falls back from VAAPI textures

Check the OBS log for the OpenGL adapter and each VAAPI encoder's device. OBS needs access to the render node (such as `/dev/dri/renderD128`) and a GPU-backed display for texture sharing. On a software-rendered display (`llvmpipe`), OBS can switch from `ffmpeg_vaapi_tex` to `ffmpeg_vaapi` and still encode multiple tracks in hardware. Check the picture on [every rendition](../ingest/README.md#check-every-rendition). To isolate the GPU path, try the [x264 Config Override](../ingest/README.md#custom-service-and-one-time-configuration).

### Enhanced Broadcasting on Linux uses the wrong GPU

Without `vaapi_device`, OBS encodes on the lowest-numbered render node that supports the codec, even when it renders on another GPU. The log then shows `Failed to import VA surface texture` and `Falling back to ffmpeg_vaapi encoder`. The stream still works, but OBS copies every frame between GPUs through system memory.

1. Run `ls -l /dev/dri/by-path` and match the PCI address from `lspci` to find the node for the GPU named in the log's `Loading up OpenGL on adapter` line.
2. Add `"vaapi_device": "/dev/dri/renderD129"` (your node) to the `settings` of every `encoder_configurations` entry in the Config Override.
3. For a listed service, return the same setting from [`config_webhook_url`](../ingest/README.md#obs-studio-33-enhanced-broadcasting). OBS does not send its render nodes, so the built-in configuration cannot choose one.
4. Check that each encoder's `device:` line in the log names your node.

### Enhanced Broadcasting failover drops renditions

RTMP(S) failover targets must support Enhanced-RTMP multitrack. The splitter replays each track’s sequence header and forwards all renditions verbatim. Check the destination’s multitrack support before promoting a standby.

If viewers hear audio but see no video after promotion, the destination probably does not support the stream's codec. This happens when [HEVC or AV1](../ingest/README.md#hevc-and-av1-experimental) reaches an H.264-only server, and `moq-ingest` still reports the target as `connected`. Publish H.264 instead.

### The encoder is rejected

If the connection closes without a rejection message, check the [rejection counter](../ingest/README.md#metrics) and routing webhook latency. At `min(rtmp.max_streams, 128)` pending requests, the server closes new publish and play requests before routing. On reconnect, `previous publisher still draining at takeover deadline` means the old RTMP writers did not exit within two seconds. Reconnect after they exit.

For explicit rejections, check the encoder and the `moq-ingest` log.

| Reason | Fix |
| --- | --- |
| `no matching route` | No `[[routes]]` entry matches the app and stream key. For `rtmp://host/live`, the app is `live`. |
| `unauthorized` | The routing webhook answered 401 or 403. Check `[webhook].bearer_token` and the stream key. Static fallback never overrides a denial. |
| `publish denied`, or your own text | The routing webhook answered `"allow": false`. |
| `routing service unavailable` | The routing webhook is unavailable, timed out, redirected, returned a non-2xx status other than 401 or 403, or returned non-JSON, a non-object, or a missing/non-boolean `allow` response. Use the final URL because redirects are never followed. Set `fallback_to_static = true` to use `[[routes]]` for these outages. |
| `server at capacity` | `max_streams` was reached. Raise it or add another server. |
| `routing error` | The routing webhook returned malformed `allow: true` data. It fails closed even with `fallback_to_static = true`. Every target must have strict protocol fields and a usable destination, with an addressable `stream_id` when present. |
| `moq-ingest accepts publishes only` | A player connected. Watch from the MoQ relay instead. |

### A target does not receive media

`GET /v1/streams` shows each target's [`state`](../ingest/README.md#response-formats) and `last_error`. `failed` means a bad URL or token, which is not retried: fix it with `PUT /v1/streams/{id}/targets`. A rising `messages_dropped` means that target cannot keep up.

### Failover is slower than `failover_after_ms`

`failover_after_ms` (3 s by default) starts only once every active target is known to be unhealthy. A target that closes its connection is noticed at once. One that goes silent, such as a dead network path, is noticed only when the connection's idle timeout ends: 10 s for QUIC, 30 s for WebSocket. Expect about 13 s and 33 s before the standby is promoted, plus the wait for the next keyframe.

If the primary connects and drops repeatedly, keep `reconnect_max_ms` above `failover_after_ms` so the retry delay can grow past the promotion window. A connection that lasts the full window resets the delay.

If you already know the primary is down, use [break-glass](../ingest/README.md#break-glass--admin-api).

### Check that break-glass worked

After `POST /v1/break-glass`:

1. In the response, `streams_notified` should match the number of live streams.
2. In `GET /v1/streams`, targets in the disabled group become `disabled` and the promoted ones `connected`, with `messages_forwarded` rising. During the switch both can be connected.
3. Watch the backup at its provider.

`failover_active` reports automatic promotion only. Disabling all active targets starts the automatic failover timer for eligible standbys. Clearing the override with `DELETE /v1/break-glass` resets automatic promotion when it restores an active target, and the standby steps back down after cutover.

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
