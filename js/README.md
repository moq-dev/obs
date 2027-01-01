<p align="center">
	<img height="128px" src="https://github.com/moq-dev/moq/blob/main/.github/logo.svg" alt="Media over QUIC">
</p>

# @moq/obs

[![npm version](https://img.shields.io/npm/v/@moq/obs)](https://www.npmjs.com/package/@moq/obs)

Set up the OBS Studio on the user's own machine from a web page, through OBS's built-in
obs-websocket server (OBS 28 or newer), so a page that hands out a
[Media over QUIC](https://moq.dev/) relay URL configures OBS in one click.

## Install

```sh
npm install @moq/obs
```

## Set up OBS

The user does this once:

1. In OBS, open **Tools → WebSocket Server Settings** and check **Enable WebSocket server**. Keep **Server Port** at 4455, or pass `port` to `connect`.
2. Keep **Enable Authentication** on. Click **Show Connect Info** and copy **Server Password** into your page.
3. For MoQ destinations and native MoQ sources, [install the MoQ plugin](https://github.com/moq-dev/obs/blob/main/plugin/README.md#install). Browser Sources and RTMP(S) destinations work with stock OBS.

## Use it

```ts
import * as Obs from "@moq/obs";

// The password from OBS's Tools > WebSocket Server Settings. It stays in memory.
const obs = await Obs.connect({ password });
console.log(obs.version.obs, obs.plugin); // "33.0.3", true when the MoQ plugin is loaded

// A dedicated "MoQ" profile, tuned for low latency, with three simulcast renditions.
const { ignored } = await obs.configure({
	destination: { kind: "moq", url: "https://relay.example.com/anon", broadcast: "me.hang", renditions: 3 },
	video: { size: { width: 1920, height: 1080 }, fps: 30, bitrate: 6_000_000 },
});
if (ignored.length > 0) console.warn("this encoder keeps its own", ignored);

await obs.start();
obs.stats.subscribe((stats) => console.log(stats?.bitrate, stats?.frames.dropped));
await obs.stop();

// Stage a broadcast off-air: hidden, in Studio Mode's preview scene when it is on, else on program.
await obs.addSource({ url: "https://relay.example.com/anon", broadcast: "guest.hang" });
// Or show it live right away, in the scene on program.
await obs.addSource({ url: "https://relay.example.com/anon", broadcast: "cam.hang", scene: "program", enabled: true });
obs.close();
```

### Errors

`connect` fails with a `ConnectError` whose `reason` tells the page what to say:

- `denied`: the browser was not allowed to reach apps on this device. Chrome 147+ and Firefox ask
  first when a public page opens a WebSocket to loopback ([how to allow it](https://github.com/moq-dev/obs/blob/main/docs/troubleshooting.md#a-web-page-cannot-connect-to-obs)).
- `unreachable`: OBS is not running, or its WebSocket server is off.
- `refused`: the password is wrong, or OBS needs one.
- `blocked` or `unsupported`: the browser refused the socket, or the server is not obs-websocket 5.

Safari cannot reach OBS from an HTTPS page: it blocks `ws://` to loopback as mixed content.

A rejected OBS request throws a `RequestError` with the obs-websocket `request` and `code`. Code 601 from
`addSource` means the source name is taken. A `BrowserStallError` from `addSource` means the source was added but
[OBS must be restarted](#sources) to play it.

### Stream lifecycle

For MoQ, `start()` waits for the relay to accept the session. If the initial connection fails,
`start()` rejects and `obs.stream` returns to `stopped`. Continue watching `obs.stream` and
[check playback](https://github.com/moq-dev/obs/blob/main/README.md#check-playback) before telling the user they are live.

`start()` waits up to 30 seconds for OBS to report live; if a slow initial dial finishes after that
deadline, OBS can still connect on its own.

### Profiles and destinations

`configure` refuses while any OBS output runs, and keeps the user's other profiles as they were. It also
refuses to change an existing profile with a connected streaming account (`Auth/Type` set). Disconnect
that account or choose a separate profile. A new `MoQ` profile can still be created while another
profile has an account. New profiles inherit the active profile's video, audio format, and Simple stream
encoder. With only one profile, OBS reloads it through a temporary profile. A non-empty MoQ broadcast
path cannot contain whitespace or empty slash-separated segments.

An RTMP(S) destination (`{ kind: "rtmp", server, key }`) works with a stock OBS; `moq` destinations
and native MoQ sources need the [MoQ plugin](https://github.com/moq-dev/obs/blob/main/plugin/README.md#install).
MoQ relay and RTMP(S) server URL strings reject whitespace, backslashes, empty userinfo and fragments
before any OBS request. Use an encrypted scheme for URL userinfo. RTMP(S) server paths can end with
one slash, as in `rtmps://live.cloudflare.com:443/live/`, but cannot contain `//`.

A WHIP destination (`{ kind: "whip", url, token? }`) also works with stock OBS and configures its
built-in `whip_custom` service. Use HTTPS for remote endpoints. Loopback `http://localhost`,
`http://127.0.0.1`, and `http://[::1]` are allowed without a token. A token always requires HTTPS.
Pass the final HTTPS endpoint because OBS follows redirects with `CURLOPT_UNRESTRICTED_AUTH`, which
can forward the bearer token to a redirect target. The stock `moq import webrtc` listener does not
verify bearer tokens, so put an authenticating TLS proxy in front of it when using `token`.

```ts
await obs.configure({
	destination: { kind: "whip", url: "https://whip.example/live", token },
});
```

OBS 33 Enhanced Broadcasting can use a key-free GoLiveConfig fetched by your backend and passed as
`multitrack` on an RTMP destination. Fetch the JSON server-side because the ingest config listener
does not serve CORS, and populate the GoLiveAPI request with the creator's OS, GPU vendor ID
(`capabilities.gpu`), and canvas dimensions and frame rate. Sending `gpu: []` selects multi-track
`obs_x264` software encoding on the creator's CPU. `video.fps` may still be supplied, while output
size and bitrate options are taken from the override. OBS saves and logs the override, so it must be
key-free and its ingest endpoints cannot contain credentials, queries, or fragments.

```ts
await obs.configure({
	destination: { kind: "rtmp", server: "rtmps://ingest.example/live", key, multitrack: goLiveConfig },
	video: { fps: 30 },
});
```

If OBS cannot initialize a requested encoder, it prompts to continue without multitrack. Accepting
that prompt lets `start()` resolve on a single-track stream.

### Sources

To stage a remote guest in stock OBS, use a Browser Source. The equivalent manual URL is
`https://moq.watch/anon/live/guest.hang?obs=1&relay=https%3A%2F%2Fcdn.moq.dev`. Tick **Control audio via OBS** when adding it manually.

```ts
await obs.addSource({
	kind: "browser",
	page: "https://moq.watch",
	url: "https://cdn.moq.dev/anon",
	broadcast: "live/guest.hang",
});
```

On macOS, OBS's browser engine [does not start](../docs/troubleshooting.md#a-browser-source-guest-is-blank) when the
first Browser Source since launch is added this way. `addSource` then rejects with a `BrowserStallError`, whose `source`
is the source's name. The source stays in OBS and plays after the user quits and reopens OBS. Pass `upsert: true` to
add it again.

To find out, `addSource` briefly adds a small page named `MoQ browser check (temporary)` outside the canvas of the
scene being shown (the preview scene in Studio Mode), for up to 5 seconds. It never does so while OBS streams, records,
or runs the replay buffer, virtual camera or any other output, and it stops if one starts or the scene changes.
**A guest added while OBS is live is therefore not checked: `addSource` succeeds, but the guest can still be blank.**
Add guests before going live, or check their picture.

Choose the trusted watch page origin explicitly. Its JavaScript can read the relay URL and the
optional watch `token`. OBS saves the full URL, including the token. The SDK builds
`<page>/<project>/<broadcast>?obs=1&relay=<encoded-base>#jwt=<encoded-token>`, omitting the
fragment without a token. The fragment stays out of the page server's HTTP request. The last
segment of `url` supplies the project, and any preceding path stays in the relay base.

Use HTTPS for both URLs. Loopback HTTP is allowed on `localhost`, `127.0.0.1` and `[::1]`,
but a token always requires an HTTPS relay. Omit userinfo, query strings and fragments from both
URLs. Supply a nonempty broadcast path without whitespace, empty segments, `.` or `..`.

Browser Sources default to `width: 1920`, `height: 1080` (each an integer from 8 to 4096),
`rerouteAudio: true` for mixer audio and `shutdown: true` to stop playback when hidden.
OBS must include Browser Source support. Omitting `kind` or passing `kind: "moq"` always
selects the native plugin, even when it is missing.

On macOS with OBS 33.1.0, start with the main window shown to keep mixer audio and avoid a
[crash on quit](../docs/troubleshooting.md#obs-crashes-on-quit-with-browser-source-audio).
If you need to start minimized to the system tray, `rerouteAudio: false` sends guest audio to the system output instead.

`Source.scene` accepts the `"program"` and `"preview"` targets, or `{ name: string }` for a literal
scene name. The object form lets a scene literally named `program` or `preview` be addressed and
rejects blank names. `scene: "preview"` fails unless Studio Mode is on.

For native sources, `addSource` passes `token` through the source's bearer-token setting, so it stays out of the visible
source URL. Relay URLs must use `http`, `https`, `ws`, `wss`, `moqt`, `moql`, `tcp`, `tls`, or `unix`,
with the required host, port, or path. The SDK rejects `?jwt=` in every URL, even without `token`,
including mixed-case and percent-encoded keys.
Pass a non-empty, unpadded `token` separately for authenticated sources, and use a secure relay scheme.
Broadcast paths cannot contain whitespace or empty segments. Explicit source names cannot be blank. Without a
`name` or `broadcast`, the source is named after the relay host alone, never its path or query, so pass
`name` when several sources share a relay (OBS rejects a duplicate name).

Pass `upsert: true` to replace a same-named source's settings across all scenes, including any
scene already live; a different input kind is left alone and throws an error. A new scene item starts hidden,
and an existing item keeps its visibility unless you pass `enabled`.

Whoever holds the obs-websocket password controls that OBS, so keep it only as long as the page needs it.
