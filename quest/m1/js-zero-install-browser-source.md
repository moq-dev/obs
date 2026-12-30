# [S] Add zero-install Browser Source guest support to @moq/obs and docs

## Goal

Turn the validated OBS Browser Source benchmark (`docs/browser-source-cef-benchmark.md`, PR `#211`) and the live transparent, control-free OBS watch page ([moq-dev/demos#77](https://github.com/moq-dev/demos/pull/77), live at `https://moq.watch/<project>/<broadcast>?obs=1`) into a zero-install guest playback workflow: make the hosted Browser Source URL the default zero-install guest path in `README.md`, and extend `@moq/obs`'s `Obs.addSource()` with an explicit `kind: "browser"` option (taking an explicit `page` origin URL so callers control which origin's JavaScript sees their relay URL and `#jwt=` fragment token) that adds an OBS `browser_source` without requiring the `obs-moq` plugin.

Non-goals: hosting or bundling a Browser Source web app inside `moq-dev/obs` (owned by `moq-dev/demos`), silently falling back from `kind: "moq"` to a Browser Source when `obs-moq` is missing, hardcoding a default third-party `page` URL inside `@moq/obs`, deprecating native `MoQ Source`, or cutting a release (bumped in a subsequent release once merged).

## Plan

Decided 2026-12-30 (maintainer, `/quest-plan` updating `#213` after [moq-dev/demos#77](https://github.com/moq-dev/demos/pull/77) shipped live `moq.watch?obs=1`):
- ✅ Add explicit `kind?: "moq" | "browser"` to `@moq/obs`'s `Source` (defaulting to `"moq"` for backwards compatibility), **require callers to pass `page: string | URL` explicitly on `kind: "browser"`** so `@moq/obs` never silently sends a private relay URL or `#jwt=` token to an external hosted origin's JavaScript, target the live `moq.watch/<project>/<broadcast>?obs=1&relay=<http(s)-base>#jwt=<token>` contract (`http:`/`https:` relay only, no `ws:`/`wss:`), and document the hosted `moq.watch` Browser Source URL directly in `README.md` and `js/README.md` now that `moq-dev/demos#39` is shipped (rejected: defaulting `page` to a hosted `moq.watch` URL in the SDK, which exposes `#jwt=` tokens to external JavaScript and couples the npm library to an external host; defaulting `page` only when `token` is omitted; silently falling back from `moq_source` to `browser_source`; accepting `ws:`/`wss:` relay URLs that `moq.watch?obs=1` rejects).

Steps:

1. **Extend `Obs.addSource()` with explicit `kind: "browser"` support (`js/src/obs.ts`).**
   - Record whether OBS advertises `"browser_source"` from the existing `GetInputKindList` response in `connect()` so `addSource({ kind: "browser", ... })` fails with a clear error on minimal Linux OBS builds shipped without CEF.
   - Extend `Source` into a discriminated union preserving backwards compatibility when `kind` is omitted or `"moq"`, and adding `kind: "browser"`:
     - `page: string | URL` — **required** watch page origin URL (for example `https://moq.watch`, or a self-hosted `@moq-demos/sites` watch deployment). Accept only `https:` (or loopback `http://localhost` / `http://127.0.0.1` / `http://[::1]`); reject leading/trailing/embedded whitespace on string inputs before `new URL()`, embedded userinfo, query string, fragment, or non-root pathname (`pathname !== "/"`) so `<pageOrigin>/<project>/<broadcast>` always maps cleanly to `moq.watch`'s path router.
     - `url: string | URL` — **required** relay URL including its project segment (for example `https://cdn.moq.dev/anon`, `https://cdn.kixel.ai/my-project`, or `http://localhost:4443/anon`). Restrict `url` to `https:` plus loopback `http://localhost` / `http://127.0.0.1` / `http://[::1]` (rejecting non-loopback `http:` and rejecting `ws:`, `wss:`, `tcp:`, `tls:`, `unix:`, `moqt:`, `moql:` because `moq.watch?obs=1`'s `?relay=` strictly requires `http:`/`https:`), reject whitespace on string inputs, userinfo (`username`/`password`), query string (`?jwt=` or any `?key=...` query param), or fragment so credentials inside `url` can never reach the watch page server's HTTP access logs, require `https:` whenever `token` is set (matching `validateRelayUrl`), and require at least one non-empty path segment on `url` (after stripping trailing slashes, rejecting empty `//` segments) for `<project>`.
     - `broadcast: string` — **required** non-empty broadcast path validated with `validateBroadcast` (no empty segments or whitespace), because `moq.watch`'s `Broadcast.parse()` requires both `/<project>/<broadcast>`.
     - `token?: string` — optional watch JWT (non-blank, no leading/trailing whitespace).
     - `width?: number`, `height?: number` — positive integer dimensions (`8..=4096` matching `fits()`, default `1920` × `1080`).
     - `rerouteAudio?: boolean` — defaults to `true` (maps to OBS `browser_source` `reroute_audio` so guest audio routes into the OBS Audio Mixer automatically).
     - `shutdown?: boolean` — defaults to `true` (maps to OBS `browser_source` `shutdown` for visibility-driven on-demand pull).
     - Shared `name?`, `scene?` (`SceneTarget`), `enabled?` (defaults `false`), and `upsert?`.
   - Build the watch page URL matching `moq-dev/demos`'s live `sites/watch/src/obs-config.ts` and `sites/lib/broadcast.ts` contract:
     - Split `url.pathname` (after stripping trailing `/`) into `[...prefix, rawProject]` and decode `project = decodeURIComponent(rawProject)` (failing closed on malformed percent-encoding or empty `project`).
     - Set `relayBase` to `url.origin + "/" + prefix.join("/")` when `prefix` is non-empty, else `url.origin` (since `obs-config.ts` appends `/${encodeURIComponent(project)}` to `?relay=`).
     - Assemble `${page.origin}/${encodeURIComponent(project)}/${broadcast.split("/").map(encodeURIComponent).join("/")}?obs=1&relay=${encodeURIComponent(relayBase)}`, appending `#jwt=${encodeURIComponent(token)}` strictly in the URL fragment when `token` is set so credentials never leave the local OBS CEF instance in an HTTP request to the watch page server.
   - Skip `#requirePlugin()` for `kind: "browser"` so it works on stock OBS. Use the same broadcast-only default `inputName` rule (`MoQ ${broadcast}`, never leaking tokens or query strings into scene item names).
   - Pass `{ url: watchUrl, width, height, reroute_audio: rerouteAudio, shutdown }` as `inputSettings` with `inputKind: "browser_source"`.
   - For `upsert: true`, verify `inputKind === "browser_source"` before calling `SetInputSettings` (refusing to overwrite non-`browser_source` inputs such as `moq_source`).

2. **Tests (`js/src/obs.test.ts`, `js/src/fake.test-util.ts`).**
   - Cover `addSource({ kind: "browser", page: "https://moq.watch", url: "https://cdn.kixel.ai/my-project", broadcast: "live/guest.hang", ... })` on stock OBS (`plugin: false`) asserting the exact generated `https://moq.watch/my-project/live/guest.hang?obs=1&relay=https%3A%2F%2Fcdn.kixel.ai` URL (including multi-segment relay prefixes like `https://relay.example.com/prefix/my-project`), default `reroute_audio: true`, `shutdown: true`, `1920x1080`, off-air `enabled: false`, and `upsert: true`.
   - Assert missing/non-HTTPS non-loopback `page` URLs (and `page` URLs with userinfo/query/fragments/non-root paths/whitespace) are rejected synchronously, unsupported relay schemes (`ws:`, `wss:`, `tls:`, `tcp:`, `unix:`, `moqt:`, `moql:`, non-loopback `http:`), missing `<project>` path segment, empty `broadcast`, and relay URLs carrying userinfo, query parameters, or fragments are rejected on `kind: "browser"`, `token` appears strictly as `#jwt=` in the URL fragment (never in query parameters or `inputName`), `http://localhost` relay + `token` is rejected, missing `browser_source` input kind throws clearly, and `upsert: true` refuses to overwrite a `moq_source` or other input kind.

3. **Docs (`README.md`, `js/README.md`, `llms.txt`).**
   - Update `README.md`'s "I want to…" table, quickstarts, and the stale `moq-dev/demos#39` note to recommend the live `https://moq.watch/<project>/<broadcast>?obs=1` Browser Source URL (paste or drag-and-drop with `layer-name`/`layer-width`/`layer-height`, `#jwt=` fragment auth, and ticking **Control audio via OBS** for manual/dropped sources) as the default zero-install way to bring remote guests into stock OBS, keeping native `MoQ Source` for users already running `obs-moq` or multi-guest low-CPU workflows.
   - Document `Source` `kind: "browser"` (with an example using `page: "https://moq.watch"`, explicit `page` rationale, `/<project>/<broadcast>?obs=1&relay=...#jwt=...` contract, and `rerouteAudio`/`shutdown` defaults) in `js/README.md` and `llms.txt`.
   - Validate with `just ci`.

Public API: additive (`@moq/obs` `Source` gains an optional `kind?: "moq" | "browser"` discriminator and browser-source options with required `page` and `broadcast`; existing callers omitting `kind` stay unchanged). Wire: none.

## Related

- [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md) - finishes `@moq/obs` `validateRelayUrl()` and `SceneTarget` runtime validation shared with `kind: "browser"`
- [Release @moq/obs v0.24.0 with type-safe SceneTarget and fail-closed validation](/quest/m1/release-js-v0.24.0.md) - ships `0.24.0` before this additive feature lands for a subsequent release
