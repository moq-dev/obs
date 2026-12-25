# [M] Make MoQSource self-healing with reconnect backoff, track recovery, PTS rebasing, and status UX

## Goal

Eliminate permanent silent black-screen and silent-audio states in `MoQSource`: stop auto-dialing an unreachable default URL on creation, add jittered backoff reconnection after initial-connect and terminal session failures, recover failed active video/audio tracks and catalog subscriptions, rebase OBS timestamps across publisher identity switches, read the OBS audio mixer sample rate dynamically, request receive-bandwidth probes via `session->viewers()`, and expose live status plus a Reconnect button in source properties.

Non-goals: replacing FFmpeg video decoding (owned by [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md)) or moving catalog ranking and audio overlap trimming upstream (owned by [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md)). Keep changes focused on session/track lifecycle, timestamps, and properties so both `m1` quests rebase cleanly.

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Default `moq_source`'s `url` property to `""` (empty, keeping `broadcast` defaulting to `"obs/test"` and documenting the `url` change in `plugin/MIGRATE.md`) and retry transient connect/session failures with jittered exponential backoff (`1 s` to `15 s`), stopping retry only on local validation errors or explicit auth refusal (`Unauthorized`/`Forbidden`), paired with a manual Reconnect button and status label in properties (rejected: keeping `http://localhost:4443` default; clearing `broadcast` default; requiring users to edit the URL to force a reconnect).

Steps:

1. **Default URL, status property, and manual Reconnect button (`plugin/src/moq-source.cpp`, `plugin/MIGRATE.md`).**
   - Change `moq_source_get_defaults()` to default `url` to `""` while keeping `broadcast` defaulting to `"obs/test"`: clearing `url` stops fresh MoQ Sources from immediately dialing `localhost:4443`, while preserving saved OBS sources that customized `url` and left `broadcast` at its omitted default. Document the `url` default change in `plugin/MIGRATE.md` for users who relied on the implicit `http://localhost:4443` default.
   - Track a thread-safe status string on `moq_source` (`Disconnected`, `Connecting…`, `Connected (waiting for broadcast)`, `Playing`, or last error including cleartext-token / `?jwt=` validation messages) and display it via a disabled read-only text property in `moq_source_properties()`, refreshed with `obs_source_update_properties(ctx->source)` outside `ctx->mutex`.
   - Add a **Reconnect** button (`obs_properties_add_button`) that resets backoff and calls `moq_source_reconnect(ctx)` even when settings have not changed.
   - Add concise `obs_property_set_long_description()` tooltips to `url`, `bearer_token`, `broadcast`, and `quic_keylog` (explicitly warning on **TLS key log** that enabling it causes connection failure unless `SSLKEYLOGFILE` is set in OBS's environment).

2. **Jittered reconnect backoff for initial-connect and terminal session failures (`plugin/src/moq-source.cpp`).**
   - Because `moq::Client::connect` fails fast on initial dial, schedule a cancellable jittered exponential backoff (`1 s` initial, 2x growth, `15 s` cap, ±15% jitter) when `moq_source_on_connect` or `moq_source_on_state` (`kClosed` / error) fails with a retryable error (network/timeout/transport), cancelling pending retries immediately in `moq_source_disconnect_locked()` / `moq_source_destroy()`.
   - Treat local config errors (cleartext URL + token, `?jwt=` + token, invalid URL, `Client::init` error) and explicit auth refusals (`Unauthorized`, `Forbidden`) as non-retryable and display the error in Status.

3. **Recover failed active video/audio tracks and catalog subscriptions (`plugin/src/moq-source.cpp`).**
   - Cache the latest received `moq::Catalog` on `Connection` per publisher identity.
   - In `moq_source_on_frame` on `!result`: if `track == conn->video`, clear `conn->video`, blank video, and schedule a bounded-backoff resubscribe against the cached catalog instead of leaving `conn->video` populated and permanently frozen. Apply the same bounded-backoff resubscribe on active `conn->audio` failure in `moq_source_on_audio_read`.
   - In `moq_source_on_catalog` on `!result`: clear active/pending video and audio tracks, blank video, and schedule a bounded-backoff catalog resubscribe on `conn->consumer` instead of abandoning catalog updates while leaving stale tracks running.

4. **Rebase OBS timestamps across publisher switches, read audio sample rate dynamically, and declare viewer demand (`plugin/src/moq-source.cpp`).**
   - Track a monotonic OBS timestamp offset per `moq_source`: on a new publisher identity takeover or large backward media-timestamp jump, rebase video and audio output timestamps continuously onto the running timeline so OBS's async A/V resyncer does not glitch or silence audio across broadcaster restarts.
   - Query `obs_get_audio_info(&audio)` inside `moq_source_try_audio()` instead of relying solely on the `ctx->sample_rate` snapshot from `moq_source_create()`, so OBS audio rate changes or late-enabled audio work without recreating the source.
   - When connected, register a `moq::Viewer` via `conn->session->viewers()->watch(...)` sized to the highest selected video+audio rendition ceiling (updating on catalog changes and dropping on disconnect) so relays supporting MoQ `PROBE` estimate downlink capacity.
   - Set BT.709/BT.601 color matrix coefficients on `sws_setColorspaceDetails` when converting YUV to RGBA (until [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) removes `swscale`).

5. **Validation.**
   - Extend `plugin/test/moq-source-test.cpp` with scenarios verifying: source starts before relay is listening and auto-connects once relay opens; non-retryable auth/cleartext error stops retrying and updates status; active video track error clears `conn->video` and recovers; catalog error clears stale playback and recovers; publisher restart jumping PTS backward stays monotonic at OBS output; dynamic `obs_get_audio_info` rate change takes effect; and destroy during active backoff exits cleanly under ThreadSanitizer.
   - Run `just ci` and `just plugin test` (ThreadSanitizer).

Public API: changes `moq_source` default `url` from `"http://localhost:4443"` to `""` (keeping `broadcast` default `"obs/test"`, documented in `plugin/MIGRATE.md`) and adds `Reconnect` / read-only `status` OBS source properties. Wire: none.

## Related

- [Eliminate C/Rust FFI crash hazards, OBS lock inversions, and teardown UAFs in obs-moq](/quest/m0/plugin-ffi-crash-and-lock-safety.md) - fixes `moq_source` timestamp overflow, FFmpeg padding, and video output lock release
- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - replaces FFmpeg decode in `moq-source.cpp`
- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - simplifies catalog ranking and audio overlap trimming in `moq-source.cpp`
