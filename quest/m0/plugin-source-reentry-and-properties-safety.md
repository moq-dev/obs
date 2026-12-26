# [S] Fix moq_source mutex-unlock re-entry races, reconnect button UAF, and create-time property refresh

## Goal

Prevent stale connection/retry resurrection after unlocked OBS frame callbacks, eliminate a raw-pointer use-after-free and unguarded C++ exception in the `moq_source` `"reconnect"` properties button, and stop dispatching `obs_source_update_properties()` before `moq_source_create()` finishes attaching `ctx` to the OBS source.

Non-goals: replacing FFmpeg video decoding with `moq-video` (owned by [Decode MoQ source video through moq-video and remove plugin FFmpeg](/quest/m1/obs-moq-video/source.md)); the fixes here operate on the source lifecycle, generation tracking, and properties callbacks that remain in `plugin/src/moq-source.cpp`.

## Plan

Root causes identified by static audit in `plugin/src/moq-source.cpp`:
1. **Unlocked re-entry clobbers new connections or schedules stale dials (`moq-source.cpp:554-583`, `804-820`, `1022-1043`, `1168-1174`).**
   - `moq_source_present_locked()` (`moq-source.cpp:1066-1071`) releases `ctx->mutex` around `obs_source_output_video()` so OBS can re-enter `moq_source_update()`.
   - Four callers invoke `moq_source_blank_video()` / `moq_source_drain_video()` and fail to revalidate state after reacquiring `ctx->mutex`:
     - `moq_source_fail_locked()` (`moq-source.cpp:554-567`) disconnects `ctx->connection` before calling `moq_source_blank_video(ctx)`. If `moq_source_update()` runs during the unlock and establishes a new live `ctx->connection` (or clears `ctx->url = ""`), `moq_source_fail_locked()` resumes, overwrites `ctx->status` with the old error, schedules `ctx->reconnect`, and arms `WakeAt`. One second later, `moq_source_dial(ctx)` overwrites the live `ctx->connection` without disconnecting it (or dials an empty URL).
     - `moq_source_on_catalog()` error path (`moq-source.cpp:804-820`) and `moq_source_track_failed()` (`moq-source.cpp:1022-1043`) do not check `ctx->connection == conn` after `moq_source_blank_video(ctx)`, overwriting status and arming timers for a superseded connection.
     - `moq_source_on_frame()` EOF path (`moq-source.cpp:1168-1174`) does not check `ctx->connection == conn` after `moq_source_drain_video(ctx, conn, track)` before calling `moq_source_track_failed()`.
     - `moq_source_reconnect()` (`moq-source.cpp:571-583`) only checks `if (ctx->connection) return;` after `moq_source_blank_video(ctx)`, missing an interleaved update that set an invalid or empty URL (`ctx->connection == nullptr`).
2. **Use-after-free and unguarded exception in `"reconnect"` properties button (`moq-source.cpp:502-512`).**
   - `moq_source_properties()` passes raw `void *ctx` to `obs_properties_add_button2()`. If the source is destroyed (e.g. scene collection switch or source deletion) while `obs_properties_t *` is still open or being torn down, invoking the button dereferences freed `ctx`.
   - Even while alive, the button calls `moq_source_reconnect(ctx)` which unlocks `ctx->mutex` inside `moq_source_blank_video(ctx)` without holding a strong `OBSSource` reference, and the lambda is not wrapped in `MoQGuard`, allowing C++ exceptions to unwind across the libobs/Qt C ABI (`std::terminate`).
3. **Premature `obs_source_update_properties()` during `moq_source_create()` (`moq-source.cpp:382-391`, `519-524`).**
   - `moq_source_create()` calls `moq_source_update()` -> `moq_source_dial()` -> `moq_source_status()`, posting `obs_source_update_properties(ctx->source)` onto `ctx->worker` before `moq_source_create()` returns `ctx` to `obs_source_create_internal()` (while `source->context.data` is still `NULL`).

Steps:

1. **Add a monotonic generation counter and revalidate after every mutex unlock (`plugin/src/moq-source.cpp`).**
   - Add `uint64_t generation = 0` to `struct moq_source`, incremented on every `moq_source_update()` settings change, `moq_source_reconnect()`, and `moq_source_disconnect_locked()`.
   - Snapshot `const uint64_t gen = ctx->generation;` before calling `moq_source_blank_video(ctx)` in `moq_source_fail_locked()` and `moq_source_reconnect()`, returning immediately if `ctx->generation != gen` after re-acquiring `ctx->mutex`.
   - Check `if (ctx->connection != conn) return;` immediately after `moq_source_blank_video(ctx)` in `moq_source_on_catalog()` and `moq_source_track_failed()`, and immediately after `moq_source_drain_video(ctx, conn, track)` in `moq_source_on_frame()`.
   - Guard `moq_source_dial(ctx)` so it checks `ctx->url` is non-empty and disconnects any stale `ctx->connection` rather than silently overwriting a live session.

2. **Eliminate the raw `ctx` UAF and unguarded exception in `moq_source_properties()` (`plugin/src/moq-source.cpp`).**
   - Allocate a small param struct holding `OBSWeakSource weak = OBSGetWeakRef(ctx->source)` (plus `ctx` pointer verified only after locking the strong `OBSSource` and confirming `obs_obj_get_data(strong) == ctx`), owned by `obs_properties_create_param(param, deleter)`.
   - Pass that param to `obs_properties_add_button2()` and wrap the callback body in `MoQGuard`.
   - Keep the strong `OBSSource` alive across the entire `moq_source_reconnect(ctx)` call (including the unlocked `moq_source_blank_video(ctx)` window) so concurrent source destruction cannot free `ctx` while the callback is executing.

3. **Defer property refreshes until `moq_source_create()` completes (`plugin/src/moq-source.cpp`).**
   - Track a `bool created = false` flag on `moq_source` so `moq_source_status()` skips posting `obs_source_update_properties()` while `moq_source_create()` is running; set `created = true` only after `moq_source_update()` returns in `moq_source_create()`.

4. **Validation.**
   - Extend `plugin/test/moq-source-test.cpp` (including `obs_properties_create_param` and `OBSWeakSource` / `obs_weak_source_*` stubs) to cover:
     - Re-entering `moq_source_update()` with a new URL (and separately with an empty URL `""`) during `moq_source_blank_video()` inside `moq_source_fail_locked()`, `moq_source_on_catalog()`, `moq_source_track_failed()`, `moq_source_reconnect()`, and `moq_source_on_frame()` EOF drain, verifying the new connection is preserved and no stale retry fires.
     - Destroying the source while `obs_properties_t *` is alive, then invoking the `"reconnect"` button callback and destroying `obs_properties_t *`, verifying zero UAF under TSan/ASan.
     - Verifying zero `obs_source_update_properties()` calls are dispatched while `moq_source_create()` is still on the stack.
   - Run `just ci`, `just plugin test`, and `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.

## Related

- [Decode MoQ source video through moq-video and remove plugin FFmpeg](/quest/m1/obs-moq-video/source.md) - replaces FFmpeg video decoding in `plugin/src/moq-source.cpp`
- [Share one libobs test stub header across plugin unit tests](/quest/m1/simplify/plugin-test-stubs.md) - shares stub infrastructure across `plugin/test/`
