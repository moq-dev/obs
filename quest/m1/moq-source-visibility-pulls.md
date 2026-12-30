# [S] Add opt-in visibility-driven pausing to MoQ Source

## Goal

Add an opt-in **"Pause when not visible"** (`pause_when_hidden`, default `false`) property and OBS `show` / `hide` lifecycle hooks on `MoQ Source` (`plugin/src/moq-source.cpp`). When enabled, hidden or off-air sources—such as inactive scenes in Studio Mode or multi-guest setups—stop pulling video/audio tracks, decoding frames, and advertising `conn->viewer` bitrate demand while keeping already-connected sessions and catalogs warm for 1-RTT resubscribe on `show()`. Keeping `pause_when_hidden` off by default preserves instant, gap-free live cuts for broadcasters who switch scenes without Studio Mode.

Non-goals: enabling pausing unconditionally on every source (which would introduce black/silent cut-in gaps waiting for a keyframe when switching scenes without Studio Mode), adding QUIC-knob properties, implementing low-res multiview rendition caps in C++ (rendition selection moves upstream in [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md)), or changing `MoQ Output` / `MoQ Dock`.

## Plan

Decided 2026-12-29 (autonomous long-term direction follow-up to `#212`, refined after `#213` review):
- ✅ Expose a standard OBS opt-in **"Pause when not visible"** (`pause_when_hidden`, default `false`, matching OBS's `obs-browser` `shutdown` and `ffmpeg_source` `close_when_inactive` conventions) that pauses video/audio track subscriptions and releases `conn->viewer` demand while hidden (`!obs_source_showing(source)`), keeps already-connected MoQ sessions and catalogs warm for 1-RTT resume on `show()`, and defers initial dials/reconnects while hidden (rejected: pausing unconditionally with no opt-out, which causes black/silent gaps on every live scene cut without Studio Mode; tearing down QUIC completely on every `hide()`, which adds full handshake + catalog latency on scene transitions).

Steps:

1. **Add `pause_when_hidden` setting and register OBS `show` / `hide` hooks (`plugin/src/moq-source.cpp`).**
   - Add `bool pause_when_hidden = false;` and `bool visible = false;` to `struct moq_source`, plus helper `moq_source_should_pull(const moq_source &ctx)` returning `!ctx.pause_when_hidden || ctx.visible`.
   - Default `pause_when_hidden` to `false` in `moq_source_get_defaults()`, expose a boolean `"Pause when not visible"` (`pause_when_hidden`) checkbox with a clear description in `moq_source_properties()`, and read it in `moq_source_update()`.
   - Initialize `ctx->visible = obs_source_showing(source);` in `moq_source_create()` before calling `moq_source_update()` (in OBS Studio 33 `libobs/obs-source.c`, `obs_source_activate(..., MAIN_VIEW)` increments `show_refs` as well as `activate_refs`, so `obs_source_showing()` is `true` whenever a source is on Program, Preview, a projector, Multiview, a global output channel, or the Properties preview dialog, and `false` only when hidden everywhere).
   - Register `info.show = MoQCallback<moq_source_show>;` and `info.hide = MoQCallback<moq_source_hide>;` in `register_moq_source()`.

2. **Implement unified pause/resume transitions driven by `moq_source_should_pull()` (`plugin/src/moq-source.cpp`).**
   - **`moq_source_pause_locked(ctx)`** (called when `moq_source_should_pull(*ctx)` transitions `true -> false`, via `moq_source_hide` or `moq_source_update` toggling `pause_when_hidden` on while hidden):
     - Cancel `ctx->reconnect` (`ctx->reconnect = {}`).
     - If `ctx->connection` exists and `!conn->session` (still dialing), tear down via `moq_source_disconnect_locked(ctx)` so hidden paused sources never keep dialing unused relays.
     - Otherwise keep `conn->session`, `conn->announced`, and `conn->catalog` warm: drop `conn->video`, `conn->pending_video`, `conn->audio`, `conn->pending_audio`, and `conn->viewer`, clear `conn->retry_video`, `conn->retry_audio`, `conn->video_error`, `conn->audio_error`, reset per-rendition `failed` flags, reset `conn->audio_end`, and allocate a fresh `conn->timeline` so the next resume starts cleanly without stale overlap trimming or `kObsTimestampVariance` skew.
     - Call `moq_source_arm(ctx)` and `moq_source_blank_video(ctx)` (guarding with `ctx->generation` against synchronous re-entrancy during `obs_source_output_video(nullptr)`), and set status to `"Paused (hidden)"` when warm (or `"Disconnected"` when disconnected).
   - **`moq_source_resume_locked(ctx)`** (called when `moq_source_should_pull(*ctx)` transitions `false -> true`, via `moq_source_show` or `moq_source_update` toggling `pause_when_hidden` off while hidden):
     - If `ctx->connection && ctx->connection->catalog_snapshot`: register `conn->viewer` demand from `*conn->catalog_snapshot`, call `moq_source_subscribe_video` and `moq_source_subscribe_audio`, and update status.
     - Else if `ctx->connection`: keep waiting for the warm session/broadcast/catalog (updating status out of `"Paused (hidden)"`).
     - Else if `!ctx->url.empty()`: call `moq_source_reconnect(ctx)` to dial on demand.
   - **Update `moq_source_update()`**: if only `pause_when_hidden` changed (connection settings unchanged), apply `moq_source_pause_locked` / `moq_source_resume_locked` without tearing down a warm session; if connection settings changed, update and call `moq_source_reconnect(ctx)`.
   - **Guard background paths while `!moq_source_should_pull(*ctx)`**:
     - In `moq_source_reconnect()`: disconnect and blank as today; if `!moq_source_should_pull(*ctx)`, set status to `ctx->url.empty() ? "Disconnected" : "Paused (hidden)"` and return without calling `moq_source_dial(ctx)`.
     - In `moq_source_on_catalog()`: always update `conn->catalog_snapshot` and continue `moq_source_next_catalog(ctx, conn)` so the cached catalog stays fresh while warm; only register `conn->viewer` demand and subscribe video/audio tracks when `moq_source_should_pull(*ctx)` is `true`.
     - In `moq_source_on_state()`: keep status `"Paused (hidden)"` when `kConnected` fires while `!moq_source_should_pull(*ctx)`.
     - In `moq_source_fail_locked()`: include `moq_source_should_pull(*ctx)` in the `retry` boolean itself so when paused we neither schedule `ctx->reconnect` nor append `" (retrying…)"` to the status (deferring reconnect until the next resume).
     - In `moq_source_arm()`: exclude `conn->retry_video.due` and `conn->retry_audio.due` from `due` (alongside clearing them in `moq_source_pause_locked()`) whenever `!moq_source_should_pull(*ctx)` so paused sources can never wake or spin on a stale track retry deadline.

3. **Tests & docs (`plugin/test/obs-stub.h`, `plugin/test/moq-source-test.cpp`, `plugin/README.md`, `llms.txt`).**
   - Stub `bool obs_source_showing(const obs_source_t *)` in `plugin/test/obs-stub.h` backed by an `ObsStub::source_showing` flag defaulting to `true` so existing unit tests stay unchanged while new tests can toggle visibility.
   - Add tests in `plugin/test/moq-source-test.cpp` (run under plain and TSan) covering:
     - Default (`pause_when_hidden == false`): source created hidden or hidden via `g_info.hide` keeps pulling video/audio so live cuts remain gap-free.
     - Opt-in (`pause_when_hidden == true`) created hidden: does not dial or output frames until `g_info.show` is called.
     - Opt-in `g_info.hide` on a live playing source drops video/audio tracks and `conn->viewer`, blanks video, retains the warm session/catalog, and `g_info.show` resumes video/audio playback and viewer demand without redialing.
     - Toggling `pause_when_hidden` via `moq_source_update` while hidden pauses/resumes without reconnecting a warm session.
     - Session failure while paused does not retry in the background, and reconnects on the next resume.
     - Connection settings update while paused tears down the stale warm session and dials the new settings on resume.
   - Document `pause_when_hidden` (`"Pause when not visible"`) in `plugin/README.md` and `llms.txt`.
   - Validate with `just ci`, `just plugin test` (TSan), and on Linux `nix develop .#obs --command just plugin ci`.

Public API: additive (`moq_source` gains an optional boolean setting `pause_when_hidden`, defaulting to `false`). Wire: none.

## Related

- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - `show`/`hide` and `pause_when_hidden` lifecycle glue stays needed to pause/resume `MoqWatchPlayer` once catalog ranking moves upstream
