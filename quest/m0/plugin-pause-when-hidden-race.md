# [S] Fix MoQ Source pause-when-hidden lock-drop races and status label

## Goal

Eliminate status clobbering and stray reconnect scheduling when `pause_when_hidden` visibility transitions race with `moq_source_blank_video`'s mutex release on Windows/Linux in `plugin/src/moq-source.cpp`, and report `"Paused (hidden)"` consistently whenever a configured source is paused while hidden.

Non-goals: exposing `pause_when_hidden` in `@moq/obs` (keep `obs-moq` feature accretion frozen until `moq-dev/moq` `cpp-v*` archives unblock prebuilt plugin releases), changing the default `pause_when_hidden = false`, or refactoring catalog/track selection ahead of `MoqWatchPlayer`.

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` via `claude-opus-5-6` advice):
- ✅ Bump `ctx->generation` in both `moq_source_pause_locked` and `moq_source_resume_locked` so every pull transition supersedes older work across `moq_source_blank_video`'s mutex drop (rejected: a one-off `moq_source_should_pull(*ctx)` check in `moq_source_pause_locked` alone, which leaves the third race in `moq_source_fail_locked` where `hide()` during blanking lets the outer call overwrite `"Paused (hidden)"` with `"(retrying…)"` and arm a dead reconnect timer).
- ✅ Report `ctx->url.empty() ? "Disconnected" : "Paused (hidden)"` uniformly when paused, updating `docs/troubleshooting.md:114` to match (rejected: keeping `"Disconnected"` when hidden while in reconnect backoff at `plugin/src/moq-source.cpp:1912`).
- ✅ Keep `obs-moq` surface frozen and do not wire `pauseWhenHidden` into `@moq/obs` until prebuilt plugin binaries ship (rejected: exposing it in `@moq/obs` before `cpp-v*` unblocks plugin releases).

Steps:

1. **Supersede stale work on every pull transition and keep paused status consistent (`plugin/src/moq-source.cpp`).**
   - Increment `++ctx->generation` at the start of both `moq_source_pause_locked` and `moq_source_resume_locked` so any outer call (`moq_source_pause_locked`, `moq_source_fail_locked`, `moq_source_reconnect`) whose `moq_source_blank_video(ctx)` unlocked `ctx->mutex` via `moq_source_present_locked` exits cleanly on `ctx->generation != generation` without clobbering status or arming a reconnect timer.
   - In `moq_source_on_catalog`'s error path (`plugin/src/moq-source.cpp:869-875`), capture `const auto generation = ctx->generation;` before `moq_source_blank_video(ctx)`. After blanking, still return if `ctx->connection != conn`; if `!moq::error_is_auth(error)` schedule `conn->retry_catalog` and re-arm so a warm paused session still refreshes its catalog, and only write `"Catalog: " + error.to_string()` when `ctx->generation == generation && moq_source_should_pull(*ctx)`.
   - In `moq_source_resume_locked`, if `ctx->connection` is null and `ctx->url.empty()`, explicitly set status to `"Disconnected"` (otherwise a `show()` during `moq_source_reconnect`'s blank after clearing the URL would bump `generation`, suppress the outer `"Disconnected"` write, and leave `"Paused (hidden)"` stuck on a visible source).
   - Normalize the paused status at `plugin/src/moq-source.cpp:1912` to `ctx->url.empty() ? "Disconnected" : "Paused (hidden)"` (matching lines `618` and `1887`), and in `moq_source_on_state` (`plugin/src/moq-source.cpp:804-807`) keep `"Paused (hidden)"` during `kDisconnected` and `kConnecting` whenever `!moq_source_should_pull(*ctx)` instead of overwriting with `"Connecting…"`.
   - Verify no other path assumes `ctx->generation` only changes on connection settings updates.

2. **Add deterministic re-entrancy tests (`plugin/test/moq-source-test.cpp`).**
   - This is a logic race under a properly locked mutex, so TSan alone cannot catch it. Use the existing `g_on_blank` hook to trigger `g_info.show`, `g_info.hide`, and `moq_source_update` synchronously inside `obs_source_output_video(nullptr)` for:
     - `hide()` calling `moq_source_blank_video` while `show()` (or `update` turning `pause_when_hidden` off) resumes concurrently — assert final status is not `"Paused (hidden)"` and subscriptions remain active.
     - `moq_source_fail_locked` calling `moq_source_blank_video` while `hide()` pauses concurrently — assert final status stays `"Paused (hidden)"` (not `"(retrying…)"`) and no reconnect timer is armed.
     - `moq_source_on_catalog`'s error path calling `moq_source_blank_video` while `hide()` pauses concurrently on a warm session — assert final status stays `"Paused (hidden)"` (not `"Catalog: …"`) and catalog retry stays armed for the warm session.
     - `moq_source_reconnect` calling `moq_source_blank_video` after clearing the URL of a hidden, paused source while `show()` runs concurrently — assert final status becomes `"Disconnected"` (not `"Paused (hidden)"`).
     - Hiding a configured source while in reconnect backoff (`ctx->connection == nullptr`) and receiving `kDisconnected`/`kConnecting` on a warm paused session — assert status stays `"Paused (hidden)"` and no dial retry fires while hidden.

3. **Docs & validation (`docs/troubleshooting.md`).**
   - Update `docs/troubleshooting.md:114` so the `Disconnected` and `Paused (hidden)` rows match the consistent status rule.
   - Run `quest gate just ci` (covering `plugin-compile`, `plugin-unit`, `plugin-tsan`, `plugin-asan`, and on Linux `plugin-obs-ci`).

Public API: none (fixes `MoQ Source` status transitions). Wire: none.

## Related

- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - `show`/`hide` and `pause_when_hidden` lifecycle glue remains after `MoqWatchPlayer` lands
