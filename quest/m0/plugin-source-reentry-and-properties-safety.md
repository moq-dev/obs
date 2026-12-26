# [XS] Fix moq_source mutex-unlock re-entry races, reconnect button guard, and create-time property refresh

## Goal

Fix three concrete lifecycle bugs in `plugin/src/moq-source.cpp`: prevent stale error/retry callbacks from clobbering a newer connection after `moq_source_blank_video()` releases `ctx->mutex`, guard the `"reconnect"` properties button with `MoQGuard` and a strong `OBSSource` reference across the unlocked blanking window, and stop posting `obs_source_update_properties()` before `moq_source_create()` finishes attaching `ctx`.

Non-goals: replacing FFmpeg video decoding with `moq-video` (owned by [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md)).

## Plan

1. **Revalidate generation/connection after mutex unlock (`plugin/src/moq-source.cpp`).**
   - Add a monotonic `uint64_t generation = 0` to `struct moq_source`, incremented on settings updates, reconnects, and disconnects.
   - Snapshot `generation` before `moq_source_blank_video(ctx)` in `moq_source_fail_locked()` and `moq_source_reconnect()`, returning if `ctx->generation != gen` after reacquiring `ctx->mutex`.
   - Re-check `if (ctx->connection != conn) return;` after `moq_source_blank_video(ctx)` in `moq_source_on_catalog()` and `moq_source_track_failed()`, and after `moq_source_drain_video()` in `moq_source_on_frame()` (if still present before `source.md` lands). Guard `moq_source_dial(ctx)` against empty `ctx->url` or an existing live `ctx->connection`.

2. **Guard the `"reconnect"` properties button and defer create-time property refresh (`plugin/src/moq-source.cpp`).**
   - Wrap the `"reconnect"` button callback in `MoQGuard` and pass a weak-source param via `obs_properties_create_param` (locking a strong `OBSSource` across `moq_source_reconnect(ctx)` and checking `obs_obj_get_data(strong) == ctx`) so C++ exceptions never cross the libobs C ABI and source destruction cannot race the unlocked blanking window.
   - Add `bool created = false` on `moq_source` so `moq_source_status()` skips posting `obs_source_update_properties()` until `moq_source_update()` returns inside `moq_source_create()`.

3. **Validation.**
   - Extend `plugin/test/moq-source-test.cpp` to cover re-entrant `moq_source_update()` during `moq_source_blank_video()`, clicking `"reconnect"` after source destruction, and zero `obs_source_update_properties()` calls during `moq_source_create()`.
   - Run `just ci`, `just plugin test`, and `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - replaces FFmpeg video decoding in `plugin/src/moq-source.cpp`
- [Deduplicate libobs unit-test stubs into one shared header](/quest/m1/simplify/plugin-test-stubs.md) - shares stub infrastructure across `plugin/test/`
