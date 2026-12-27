# [M] Defer obs_output_begin_data_capture until initial MoQ relay connect

## Goal

Defer `obs_output_begin_data_capture()` in `MoQOutput` until the MoQ session reaches its first live relay connection, matching OBS's built-in RTMP and WHIP outputs so OBS's live state, `MoQDock`, and `@moq/obs`'s `obs.start()` only transition to live once the relay accepts the session and stop/reject cleanly on initial connect failure or force-stop/teardown cancellation.

Non-goals: changing in-session `moq-ffi` reconnect behavior after a stream has gone live, polling `outputBytes > 0` as a workaround in `@moq/obs`, or rewriting `MoQDock` (owned by [Replace MoQDock's parallel streaming engine with OBS's native streaming service](https://github.com/moq-dev/obs/pull/131)).

## Plan

`MoQOutput::Start()` (`plugin/src/moq-output.cpp:259-349`) currently calls `obs_output_begin_data_capture(output, 0)` synchronously immediately after launching async `connect()`. In `libobs/obs-output.c:2758-2804` (OBS 33.0.3), `obs_output_begin_data_capture()` sets `output->active = true` and emits `"start"` → `OBS_FRONTEND_EVENT_STREAMING_STARTED` → `OBS_WEBSOCKET_OUTPUT_STARTED`, causing `@moq/obs`'s `obs.start()` (`js/src/obs.ts:439-441,546-581`) to resolve before the relay answers. OBS's built-in `rtmp-stream.c:218-224,1088` and `whip-output.cpp:61-91,591-611` validate, initialize encoders, launch async connect, return `true` from `info.start` (emitting `"starting"` / `OBS_WEBSOCKET_OUTPUT_STARTING`), and only call `obs_output_begin_data_capture(output, 0)` from their async worker once connected.

Steps:

1. **Defer capture start until first live connection (`plugin/src/moq-output.h`, `plugin/src/moq-output.cpp`).**
   - Add `bool capture_started = false` to `MoQOutput::Attempt` (`plugin/src/moq-output.h:84-101`).
   - Remove the synchronous `obs_output_begin_data_capture(output, 0)` call from `MoQOutput::Start()` (`plugin/src/moq-output.cpp:343-347`) and return `true` after launching async `connect()` while holding `signal_mutex` across installing `attempt`, `mutex`, and `media_mutex` state (updating the `signal_mutex` comment in `plugin/src/moq-output.h:170-182`).
   - In `MoQOutput::OnState()` (`plugin/src/moq-output.cpp:376-412`), trigger capture on the first live state where `!current->capture_started` (i.e. `live && !current->capture_started`, regardless of whether an earlier state already transitioned `link` from `kPending` to `kLost` before the worker ran):
     - Pin a strong `OBSOutput` reference (released after `signal_mutex` unlocks, matching `Fail()`'s `current->signalling` pattern) so a re-entrant `Stop()` or frontend output release inside OBS's `"start"` signal handler cannot destroy `MoQOutput` while `signal_mutex` is held.
     - Release `mutex` (and never hold `media_mutex`) before calling `obs_output_begin_data_capture(output, 0)` under `signal_mutex`, verifying lock ordering against OBS's `obs_output_begin_data_capture()` and re-entrant callbacks (`Stop()`, encoder thread `Data()` taking `media_mutex`, UI reads taking `mutex`).
     - Set `current->capture_started = true` on success so subsequent in-session reconnects within the same `Attempt` never call `obs_output_begin_data_capture()` a second time.
     - If `obs_output_begin_data_capture(output, 0)` returns `false`, call `obs_output_set_last_error(output, "Failed to begin data capture")`, `Reset()`, and `obs_output_signal_stop(output, OBS_OUTPUT_ERROR)` on `MoQWorker` (keeping the strong `OBSOutput` ref alive past unlock) and return without calling `WatchState(current)`, so OBS never hangs in `STARTING`.
   - In `MoQOutput::Fail()` (`plugin/src/moq-output.cpp:415-452`), choose `OBS_OUTPUT_DISCONNECTED` vs `OBS_OUTPUT_CONNECT_FAILED` from `current->capture_started` rather than `link != Link::kPending`, so a session that accepted and dropped before `obs_output_begin_data_capture()` ever ran still fails terminally with `OBS_OUTPUT_CONNECT_FAILED` instead of kicking off an OBS reconnect loop for a stream that never started.

2. **Handle cancellation, OBS-driven reconnects, and `MoQDock` compatibility (`plugin/src/moq-output.cpp`, `plugin/src/moq-dock.cpp`).**
   - Cancellation while connecting (`!attempt->capture_started`): in OBS 33.0.3 `libobs/obs-output.c:530-537`, ordinary `obs_output_stop()` (and OBS's Stop button / `StopStream`) returns early when the output is neither active nor reconnecting, so a pending connect is only cancelled by `obs_output_force_stop()` or output destruction (and otherwise ends when `moq`'s connect timeout fires, 30 s by default matching `@moq/obs`'s `START_TIMEOUT`; note in docs/comments that setting `connect_timeout_ms` above 30 s or to 0 can let `obs.start()` time out while the dial is still running). Verify `MoQOutput::Stop()` under `obs_output_force_stop()` and teardown cancels the pending connect cleanly without leaking initialized encoders or sticking OBS in `STARTING`/`STOPPING`.
   - Initial connect failure: `Fail()` signals `OBS_OUTPUT_CONNECT_FAILED` while `capture_started == false`, emitting `OBS_WEBSOCKET_OUTPUT_STOPPED` so `@moq/obs`'s `obs.start()` rejects promptly instead of resolving and then stopping.
   - Reconnects:
     - In-session `moq-ffi` reconnects stay inside the same `Attempt` (`capture_started == true`), so `obs_output_begin_data_capture()` is never called twice.
     - OBS-driven reconnects (after `Fail()` signals `OBS_OUTPUT_DISCONNECTED`): OBS only clears `output->reconnecting` inside `obs_output_begin_data_capture()`, so an OBS-driven redial that fails before connecting will be retried by OBS's `can_reconnect()` (`libobs/obs-output.c:3008-3017`, which retries every non-`SUCCESS` code). This intentionally matches OBS's built-in RTMP/WHIP outputs; update the stale `"CONNECT_FAILED is terminal"` comment at `plugin/src/moq-output.cpp:447` and verify the behavior in tests.
   - `MoQDock`: if [Replace MoQDock's parallel streaming engine with OBS's native streaming service](https://github.com/moq-dev/obs/pull/131) has already landed, ensure its `STARTING` 1 Hz poll does not reset the dock to idle while `obs_frontend_streaming_active()` is `false` during a pending connect, and keep Stop disabled until `STARTED`.

3. **Update unit tests and documentation (`plugin/test/moq-output-test.cpp`, `js/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Update existing `plugin/test/moq-output-test.cpp` assertions that expect synchronous `begin_capture_at == 1` on `BAD_URL`, failing first dial, and OBS-driven `BAD_URL` restart (they must now assert `begin_capture_at == 0`), and adapt the `g_capture_ok = false` test to connect to `TestRelay` so async capture failure on `MoQWorker` is tested and asserts `OBS_OUTPUT_ERROR` + rollback.
   - Add/verify tests in `plugin/test/moq-output-test.cpp` for: deferred capture (`g_begin_capture == 0` while connecting, `1` once `IsLiveSession()`), connect failure before capture (`g_begin_capture == 0` + `OBS_OUTPUT_CONNECT_FAILED`), first observed state already dropped (`connects == 1`, not live → `Fail()` signals `OBS_OUTPUT_CONNECT_FAILED` if never live, or subsequent live reconnect calls `begin_data_capture` once), `Stop()` during connect (`g_begin_capture == 0` + `OBS_OUTPUT_SUCCESS`), `obs_output_begin_data_capture` returning `false` on connect (`Reset()` + `OBS_OUTPUT_ERROR`), and in-session reconnect (`relay.DropSessions()` → `relay.Accepted() == 2`) keeping `g_begin_capture == 1`.
   - Remove the premature-resolve caveat from `js/README.md:59-61`, `docs/troubleshooting.md:148`, and `llms.txt:55` (keeping the separate guidance to verify viewer playback).

4. **Validation.**
   - Run `just plugin test` (ThreadSanitizer), `just plugin unit`, `just ci`, and `nix develop .#obs --command just plugin ci`.
   - Run a live OBS 33 + `@moq/obs` `obs.start()` check against both an unreachable relay (confirming `obs.start()` rejects cleanly and OBS returns to idle) and a live local relay (confirming `obs.start()` resolves only after the relay handshake succeeds), plus an OBS-driven reconnect cycle verifying OBS's reconnect state transitions cleanly.

Public API: `@moq/obs` callers will now see `obs.start()` reject on unreachable or refused MoQ relays instead of resolving and then stopping (matching its documented contract at `js/src/obs.ts:439`). Wire: none.

## Closes

- https://github.com/moq-dev/obs/issues/148

## Related

- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](https://github.com/moq-dev/obs/pull/131) - also edits `plugin/src/moq-output.{h,cpp}` and `plugin/src/moq-dock.cpp`
