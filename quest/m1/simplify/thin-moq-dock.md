# [L] Replace MoQDock's parallel streaming engine with OBS's native streaming service

## Goal

Replace `MoQDock`'s private `obs_output_t`/encoder/simulcast/sparkline/error-scraping frontend (~1,451 LoC plus 4 sidecar headers and tests) with a ~180-line dock that configures OBS's real streaming service (`obs_frontend_set_streaming_service` + `obs_frontend_save_streaming_service`) and drives OBS's native streaming lifecycle (`obs_frontend_streaming_start` / `obs_frontend_streaming_stop` / `OBS_FRONTEND_EVENT_STREAMING_*`), keeping URL, Publish token (with `?jwt=` peeling and live in-band renewal via `obs_frontend_get_streaming_output`), optional Broadcast name, Go Live/Stop, and plain-text status/stats, and making `moq_opus` selectable directly in OBS Settings → Output.

Non-goals: running a hidden second MoQ output simultaneously alongside OBS's RTMP Start Streaming button (use OBS Profiles or `moq-ingest` instead).

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Rewrite `MoQDock` as a thin launcher/status panel driving OBS's native streaming service via `obs_frontend_set_streaming_service` + `obs_frontend_streaming_start` (rejected: keeping a private `obs_output_t` and only trimming Custom Encoding/sparklines/MoQError; brainstorming first; dropping).
- ✅ Keep URL, Publish token (with `?jwt=` peeling and live in-band renewal via `obs_frontend_get_streaming_output`), optional Broadcast name, Go Live/Stop button, and plain-text status/stats; retire `quest/m1/obs-multitrack-dock.md` and close superseded PR [moq-dev/obs#67](https://github.com/moq-dev/obs/pull/67) while retaining its `g_ladder` per-rendition catalog bitrate assertion in `plugin/test/moq-output-test.cpp` (rejected: dropping live token renewal).
- ✅ Drop `OBS_ENCODER_CAP_INTERNAL` on `moq_opus` (and on `moq_h264`/`moq_hevc` in [Back OBS video encoders with moq-video](/quest/m1/obs-moq-video/adapter.md)) so MoQ encoders are selectable directly in OBS Settings → Output (rejected: keeping `OBS_ENCODER_CAP_INTERNAL` with a dock toggle).

Steps:
- Rewrite `plugin/src/moq-dock.h` and `plugin/src/moq-dock.cpp` (~180 LoC single-pane widget, no `QTabWidget`):
  - Fields: Relay URL (with `?jwt=` peeling into token), Publish token (`Password` echo mode; editing while live checks `MoQDial::IsCleartext`, calls `MoQOutput::PresentToken` on the active `moq_output`, updates + saves `bearer_token` on `obs_frontend_get_streaming_service()` so a reconnect or subsequent start does not reuse the expired token, and surfaces brief accepted/refused feedback in status), Broadcast name (optional), Go Live / Stop button, plain-text status label, and compact selectable/copyable plain-text stats label (including the active relay target and broadcast while connected, strictly redacted to strip userinfo, `?query`, and `#fragment` — never displaying `?jwt=` or embedded credentials from externally configured services — so streamers can safely copy or show it on stream).
  - Output ownership guard: add a helper `ActiveMoQOutput(OBSOutputAutoRelease &out)` that calls `obs_frontend_get_streaming_output()`, verifies `out && strcmp(obs_output_get_id(out), "moq_output") == 0`, and returns `static_cast<MoQOutput *>(obs_obj_get_data(out))` only on match. Gate every `MoQOutput*` cast, status/stats poll, live token edit, and Stop action on `ActiveMoQOutput` so streaming another service (e.g. RTMP via OBS's Start Streaming button) never casts a foreign output's private data, never shows the MoQ dock as live, and never lets the dock's Stop button kill a non-MoQ broadcast (show idle / disable Go Live while another output is active).
  - On Go Live: validate non-empty URL and encrypted scheme when token is set. Inspect `obs_frontend_get_streaming_service()`: if the current profile's service is not already `moq_service` and has a configured server/key, prompt with a `QMessageBox` confirmation explaining that Go Live replaces this profile's streaming service with MoQ (suggesting a separate OBS Profile to keep an existing RTMP service/key intact), and abort Go Live if cancelled. When already `moq_service`, preserve its existing debug properties (`insecure_tls`, `keylog`, `protocol_version`, or the legacy keys if `slim-moq-settings.md` has not landed yet). Then call `obs_frontend_set_streaming_service(service)`, `obs_frontend_save_streaming_service()`, and `obs_frontend_streaming_start()`.
  - On Stop: call `obs_frontend_streaming_stop()` only when `ActiveMoQOutput` (or a pending MoQ start) is active.
  - Subscribe to `obs_frontend_add_event_callback` (`OBS_FRONTEND_EVENT_STREAMING_STARTING`, `STARTED`, `STOPPING`, `STOPPED`, `EXIT`) and remove the callback in `~MoQDock()`—OBS fires frontend events on the Qt UI thread, eliminating `OnOutputStopped` cross-thread marshaling and `MoQDockStopBridge`. Because OBS emits `STARTING` with no `STOPPED` event when a stream fails before connecting (see `js/src/obs.ts` `#startTimedOut`), start the 1 Hz poll timer on `STARTING` too: if `obs_frontend_streaming_active()` is false and no `moq_output` is active, reset the dock to idle and surface `obs_output_get_last_error` if present.
  - Keep `dock.json` persistence for `url`, `token`, and `path` (still peeling legacy `?jwt=` on load).
- Delete retired sidecar modules and tests (removing them from `plugin/CMakeLists.txt` and `plugin/sh/unit.sh`):
  - `plugin/src/moq-quality-defaults.h` and `plugin/test/moq-quality-defaults-test.cpp`
  - `plugin/src/moq-dock-stop.h` and `plugin/test/moq-dock-stop-test.cpp`
  - `plugin/src/moq-spark-data.h` and `plugin/test/moq-spark-test.cpp`
  - `plugin/src/moq-error.h` and `plugin/test/moq-error-test.cpp` (in `moq-output.cpp`, drop `FailureCode` and `last_failure_code`, exposing `last_failure_reason` verbatim from `moq::Error::to_string()` instead of scraping error text in `ExplainFailure` / `ExtractTimeout`).
- In `plugin/src/moq-audio-encoder.cpp` and `plugin/test/moq-audio-encoder-test.cpp`: remove `OBS_ENCODER_CAP_INTERNAL` so `MoQ Opus` appears directly in OBS Settings → Output.
- In `plugin/src/moq-service.cpp`: rename the `moq_service` display name from `"MoQ (Debug)"` to `"MoQ"`.
- In `plugin/src/moq-dock.cpp`: check the `bool` return value of `obs_frontend_add_dock_by_id()` in `register_moq_dock()` and `delete dock` on failure instead of leaking the widget.
- In `plugin/test/moq-output-test.cpp`: extend `g_ladder` to assert that each rendition's catalog entry advertises its own encoder's bitrate (8 Mbps and 2 Mbps), preserving the test coverage from superseded PR [moq-dev/obs#67](https://github.com/moq-dev/obs/pull/67).
- Document breaking removal of the dock's Custom Encoding tab, Quality & Performance profiles, and private background output (noting the profile-service replacement confirmation) in `plugin/MIGRATE.md`, and file a follow-up issue on `moq-dev/moq` in PR `## Follow-ups` to update `doc/bin/obs.md` once this merges (replacing closed [moq-dev/moq#13831](https://github.com/moq-dev/moq/issues/13831)).
- Validate with `just ci`, `just plugin test` (TSan), and a live OBS 32.2.2 run confirming: (1) Go Live starts OBS's native streaming button and `obs-websocket` reports `outputActive: true`, (2) with `Stream1/WHIPSimulcastTotalLayers=3` in the profile, OBS publishes 3 scaled renditions watched in `<moq-watch>`, (3) editing the token while live renews authorization in band, and (4) `MoQ Opus` is selectable in Settings → Output.

Public API: changes `moq_opus` encoder capability (drops `OBS_ENCODER_CAP_INTERNAL`) and dock UI behavior (documented in `plugin/MIGRATE.md`). Wire: none.

## Related

- [Replace 21-knob MoQSettings DSL and MoQAdvancedDialog with 3 direct service properties](/quest/m1/simplify/slim-moq-settings.md) - removes `advancedButton` and `MoQAdvancedDialog`
- [Back OBS video encoders with moq-video](/quest/m1/obs-moq-video/adapter.md) - registers `moq_h264`/`moq_hevc` directly in OBS Settings → Output instead of a dock mode
- [Deduplicate libobs unit-test stubs into one shared header](/quest/m1/simplify/plugin-test-stubs.md) - simplifies unit test scaffolding
