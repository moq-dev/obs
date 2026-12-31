# [S] Add first-class WHIP destination support to @moq/obs

## Goal

Add `kind: "whip"` to `@moq/obs` `Destination` (`Obs.configure`) so web applications can configure stock OBS Studio's built-in `whip_custom` output for zero-install, low-latency UDP contribution to `moq import webrtc` or any WHIP server.

Non-goals: exposing WHIP `renditions` / simulcast before upstream `moq-webrtc` separates layers by `rid` ([moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065)), adding authentication to the `moq import webrtc` CLI listener, or changing `moq-ingest` (WHIP media gateways live in `moq-dev/moq`).

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` via `claude-opus-5-6` advice):
- ✅ Use `{ kind: "whip", url: string | URL, token?: string }` matching `moq` and `Source`, and omit `renditions` while forcing `Stream1/WHIPSimulcastTotalLayers = "1"` (rejected: `server` field name, which belongs to RTMP's `server`/`key` pair; exposing `renditions` now, because `moq-webrtc/src/session.rs:346-354` keys ingest bridges by `mid` only and drops `rid`, so accepted simulcast layers mix into one track while rejected layers cause OBS `whip_output` to abort—tracked in [moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065)).
- ✅ Have `configure()` explicitly own `SimpleOutput/StreamAudioEncoder` in the reload list: `"opus"` for `whip` and `"aac"` for `rtmp`, while leaving `StreamAudioEncoder` deliberately untouched (inherited) for `moq` because `moq_service` supports both Opus and AAC (rejected: leaving `StreamAudioEncoder` unset on `rtmp`, because all destinations share the default `MoQ` profile and OBS never resets Opus back to AAC after switching from WHIP to RTMP).

Steps:

1. **Extend `Destination` and `Obs.#configure` (`js/src/obs.ts`).**
   - Add `{ kind: "whip"; url: string | URL; token?: string }` to `Destination`.
   - Validate synchronously before any OBS RPC (fail closed):
     - Require `https:` URL, or loopback `http://localhost` / `http://127.0.0.1` / `http://[::1]` when `token` is omitted; require `https:` whenever `token` is set.
     - Reject string inputs with leading/trailing/embedded whitespace or backslashes, URL userinfo (`username`/`password`), and URL fragments (including empty `#`), and reject blank or whitespace-padded `token`.
   - Configure OBS's built-in WHIP service (verified against OBS 33.0.3 `plugins/obs-webrtc/whip-service.cpp`):
     - `SetStreamServiceSettings` with `streamServiceType: "whip_custom"` and `streamServiceSettings: { server: String(destination.url), bearer_token: destination.token ?? "" }`.
     - In the profile reload list: `Stream1/WHIPSimulcastTotalLayers = "1"`, `Stream1/EnableMultitrackVideo = "false"`, `Stream1/MultitrackVideoConfigOverrideEnabled = "false"`, delete `Stream1/MultitrackVideoConfigOverride` (`null`) only when `GetProfileParameter` returns a non-null value (avoiding obs-websocket error `600`), and set `SimpleOutput/StreamAudioEncoder = "opus"` (setting `SimpleOutput/StreamAudioEncoder = "aac"` for `rtmp`, and leaving `StreamAudioEncoder` untouched/inherited for `moq`).
   - Update `ignored("whip", encoder)`: `WHIPService::ApplyEncoderSettings` sets `bf = 0` and `repeat_headers = true` for every video encoder, so never include `"bframes"` in `ignored` for `whip`.

2. **Update `FakeObs`, BFS model checks, and `fast-check` properties (`js/src/fake.test-util.ts`, `js/src/obs.test.ts`).**
   - Add WHIP support to `FakeObs`, verify `whip_custom` service settings and `ignored("whip", ...)`, add both `whip` → `rtmp` (`StreamAudioEncoder` reset `opus` → `aac`) and `whip` → `moq` (`StreamAudioEncoder` inherited) transitions to the BFS lifecycle/profile model check, and cover WHIP URL/token rejection with seeded `fast-check` properties.

3. **Docs & validation (`README.md`, `js/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Document `kind: "whip"` setup in `js/README.md`, `README.md`, `docs/troubleshooting.md`, and `llms.txt`, explicitly noting:
     - OBS's WHIP client follows HTTP redirects with `CURLOPT_UNRESTRICTED_AUTH`, so a `bearer_token` can be forwarded to redirect targets—always pass the final HTTPS WHIP endpoint.
     - The stock `moq import webrtc` listener does not verify bearer tokens; put an authenticating TLS proxy in front of it when requiring `token`.
   - Run `quest gate just ci` (`ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`, `plugin-check`).

Public API: additive `{ kind: "whip", url, token? }` branch on `Destination`. Wire: none.

## Required

- [Add Enhanced Broadcasting Config Override support to @moq/obs](/quest/m1/js-enhanced-broadcasting-override.md) - shares edits to `Destination`, `#configure`, reload parameters, and `FakeObs`
