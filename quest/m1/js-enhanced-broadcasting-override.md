# [S] Add Enhanced Broadcasting Config Override support to @moq/obs

## Goal

Extend `@moq/obs` (`Obs.configure`) to configure stock OBS Studio 33 Enhanced Broadcasting Custom Config Override over `obs-websocket`, letting dashboards whose backend fetches a `GoLiveConfig` from `moq-ingest` set up multi-rendition RTMP(S) streaming in one click instead of manual JSON copy-paste.

Non-goals: adding CORS headers to `moq-ingest`'s `/v1/multitrack-config` listener (dashboards fetch the JSON server-side), validating or duplicating the full GoLiveAPI schema in TypeScript, or configuring listed-service `--config-url` launches.

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` via `claude-opus-5-6` advice):
- ✅ Expose `multitrack?: Record<string, unknown>` directly on `{ kind: "rtmp", server, key, multitrack? }` as an object-only option (rejected: a separate `Destination` `kind`, because OBS still configures `rtmp_custom` with the same `server` and `key`; `string | object`, because callers already parse `await res.json()` and one type keeps one validation path; `{ config }` wrapper with no second field).
- ✅ Reject `video.size`, `video.bitrate`, and `audio.bitrate` when `multitrack` is set while allowing `video.fps` (OBS uses canvas FPS to compute frame-rate divisors, whereas `encoder_configurations` and `audio_configurations` override sizes and bitrates).
- ✅ Always force a profile reload when `multitrack` is set, omit `Configured.encoder` (`encoder?: string`) and return `ignored: []` (because OBS decides multitrack at output build from both `EnableMultitrackVideo` and service type, so skipping reload when `EnableMultitrackVideo` was already `true` under another service silently streams one track, and the Simple encoder is unused under multitrack).

Steps:

1. **Extend `Destination` and `Configured` (`js/src/obs.ts`).**
   - Add `multitrack?: Record<string, unknown>` to the `rtmp` branch of `Destination` and make `Configured.encoder` optional (`encoder?: string`, omitted when `multitrack` is set, with `ignored: []`).
   - Validate synchronously before any OBS RPC (fail closed):
     - Reject non-plain-object `multitrack` (null, arrays, primitives) and reject `config.video?.size`, `config.video?.bitrate`, or `config.audio?.bitrate` when `multitrack` is present (`video.fps` stays allowed).
     - Validate minimal GoLiveConfig invariants without cloning the full schema: `status?.result !== "error"`, `encoder_configurations` is an array of 1 to 10 objects, `audio_configurations?.live` is a nonempty array of objects, and no `ingest_endpoints` entry has a nonempty `authentication` field or URL userinfo/credentials (OBS saves and logs `MultitrackVideoConfigOverride` uncensored).
   - Write OBS 33's exact `[Stream1]` profile parameters (verified against OBS 33.0.3 `OBSBasicSettings_Stream.cpp:170-175`, `OBSBasicSettings.cpp:1004-1008`, `BasicOutputHandler.cpp:473-479`):
     - When `multitrack` is set: `EnableMultitrackVideo = "true"`, `MultitrackVideoConfigOverrideEnabled = "true"`, `MultitrackVideoConfigOverride = JSON.stringify({ text: JSON.stringify(multitrack) })` (matching OBS's `DeserializeConfigText` `{"text": ...}` wrapper), and set `stale = true` unconditionally so OBS always reloads and rebuilds its multitrack output.
     - On all non-multitrack `configure()` calls (`moq`, plain `rtmp`): write `EnableMultitrackVideo = "false"`, `MultitrackVideoConfigOverrideEnabled = "false"`, and delete `MultitrackVideoConfigOverride` (`null`) **only when `GetProfileParameter` currently returns a non-null value** (obs-websocket rejects deleting an absent profile parameter with error `600`, as modeled in `js/src/fake.test-util.ts`).

2. **Update `FakeObs`, BFS model checks, and `fast-check` properties (`js/src/fake.test-util.ts`, `js/src/obs.test.ts`).**
   - Cover multitrack `configure()` in `FakeObs` (including `DeserializeConfigText` round-trip check), always-reload behavior when `EnableMultitrackVideo` was already `true` under another service, stale-override cleanup when switching back to `moq` or plain `rtmp`, and `fast-check` rejection of invalid `multitrack` payloads, embedded `authentication`/userinfo credentials, and conflicting `video`/`audio` options.

3. **Docs & validation (`js/README.md`, `ingest/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Document `rtmp` `multitrack` Config Override setup accurately:
     - Dashboards fetch the key-free GoLiveConfig JSON on their backend (the config listener does not serve CORS), and the backend must populate the creator's OS, GPU vendor ID (`capabilities.gpu`), and canvas dimensions/FPS in the GoLiveAPI request—sending `gpu: []` causes `moq-ingest` to fall back to multi-track `obs_x264` software encoding on the creator's CPU.
     - If OBS cannot initialize a requested encoder it prompts to continue without multitrack (accepting causes `start()` to resolve on a single-track stream).
   - Run `quest gate just ci` (`ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`, `plugin-check`).

Public API: additive `multitrack?: Record<string, unknown>` on `rtmp` `Destination`; breaking pre-1.0 tightening of `Configured.encoder` to optional (`encoder?: string`) when `multitrack` is active. Wire: none.
