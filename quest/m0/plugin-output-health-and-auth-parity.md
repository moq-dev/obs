# [S] Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants

## Goal

Make OBS Studio's status bar, Stats dialog, and `@moq/obs` report truthful MoQ streaming health (real dropped-frame counts, congestion, and wire-active bytes instead of permanent green / 0 drops / fake full bitrate while offline), bound `MoQOutput`'s origin cache memory, stop silent `Start()` / `write_frame` / simulcast failures, harden `PacketTimestamp`, and enforce cleartext-URL / `?jwt=` auth validation consistently across `MoQOutput` and `@moq/obs`.

Non-goals: modifying `moq-error.h` or `MoQDock` error scraping (deleted by [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md)), changing vendor-encoder rate capping (owned by [Strip OBS vendor-encoder rate-control and latency reverse-engineering](/quest/m1/obs-moq-video/strip-obs-encoder-tuning.md)), or forwarding Rust `tracing` logs into `blog()` (tracked upstream in [moq-dev/moq#14074](https://github.com/moq-dev/moq/issues/14074)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Implement OBS `get_dropped_frames` and `get_congestion` on `moq_output` and gate `total_bytes_sent` on live transport state so OBS's native status bar and `@moq/obs` reflect real outages and bandwidth reductions (rejected: reporting health only in `MoQDock`).
- ✅ Cap `MoQOutput`'s origin cache at 64 MiB via `OriginConfig::cache_capacity_bytes` so multi-track simulcast outages cannot grow RAM unboundedly over the 30 s default expiry (rejected: keeping `OriginConfig::cache_capacity_bytes` unset/unbounded).
- ✅ Reject cleartext relay URLs (`http://`, `ws://`, `tcp://`) and conflicting `?jwt=` query parameters whenever `bearer_token` is set in both `MoQOutput::Start()` and `@moq/obs` `Obs.configure()` (rejected: keeping validation only in `MoQDock` and `addSource()`).

Steps:

1. **Wire truthful OBS output health counters (`plugin/src/moq-output.cpp`, `plugin/src/moq-output.h`).**
   - Register `info.get_dropped_frames` and `info.get_congestion` in `register_moq_output()`.
   - Maintain an atomic `dropped_frames` counter (reset on `Start()`) that stays comparable with OBS's output video frame total (`obs_output_get_total_frames()` / `js/src/obs.ts:630-631`): count lost video frames once on the output video timeline (incrementing on the primary/lowest video rendition when packets are discarded while `link == Link::kLost`, dropped for invalid timestamps, or fail `write_frame`), and do **not** inflate `dropped_frames` with intentional rate-control disables of upper simulcast rungs or audio packet write failures (track/log per-rendition skips and audio failures separately).
   - Implement `GetCongestion()` returning a `float` in `[0.0f, 1.0f]`: `1.0f` while `link == Link::kLost` (reconnecting); otherwise the max of recent QUIC packet loss fraction (from cached/sampled session stats) and bandwidth grant reduction (`1.0 - target_bps / configured_bps` when rate control is active), and `0.0f` when healthy.
   - Stop incrementing `total_bytes_sent` when `link != Link::kLive` (or read live transport `bytes_sent` monotonically) so OBS and `@moq/obs` report `0 kb/s` while disconnected rather than synthetic full encoder bitrate.

2. **Bound origin cache and eliminate silent publish failures (`plugin/src/moq-output.cpp`).**
   - Set a bounded `OriginConfig::cache_capacity_bytes` (64 MiB default) when creating `next_origin` in `MoQOutput::Start()` so multi-track simulcast outages cannot grow RAM unboundedly over the 30 s default cache expiry.
   - Call `obs_output_set_last_error()` on every `Start()` failure path (`!obs_output_can_begin_data_capture`, `!obs_output_initialize_encoders`, `!found_encoder`, `!next_route`, `server.empty()`) so OBS and the dock surface exact errors such as invalid broadcast paths.
   - Rate-limit repeated `write_frame` error logs per track (log the first error immediately, then summarize periodically instead of flooding OBS logs at frame rate).
   - Fail loud when `VideoInit` fails for the primary/only video encoder or `AudioInit` fails (unsupported codec or `MediaTrackProducer::{video,audio}` error): record an actionable message via `obs_output_set_last_error()` and dispatch output stop (`OBS_OUTPUT_ENCODE_ERROR` / `OBS_OUTPUT_ERROR`) onto `worker` (off the encoder thread, avoiding lock inversions) instead of storing a null `Track{}` and leaving OBS reporting a healthy live stream sending black video or silence.
   - Log rung disable/enable transitions in `Retarget()`, and ensure a higher simulcast rung is not permanently starved if a lower encoder initializes without `extra_data` (allow opening once the lower encoder has emitted its first packet or is already registered in `video_tracks`).

3. **Harden `PacketTimestamp` (`plugin/src/moq-output.cpp`).**
   - Reject `packet->timebase_den <= 0` and guard against signed overflow when offsetting PTS.
   - Anchor a shared A/V timestamp origin dynamically if an initial packet arrives below `-1 s` (e.g. negative OBS audio sync offset) instead of dropping frames permanently.
   - Track the last written decode timestamp (`packet->dts`, which stays non-decreasing in decode order even when B-frames reorder `packet->pts`) per track and call `track.producer->discontinuity()` only when `dts` moves backward (never on normal B-frame PTS reordering).

4. **Enforce uniform cleartext-token and `?jwt=` validation (`plugin/src/moq-output.cpp`, `js/src/obs.ts`).**
   - In `MoQOutput::Start()`: when `bearer_token` is non-empty, refuse cleartext schemes (`MoQDial::IsCleartext`) and URLs carrying `?jwt=` (matching `moq-source.cpp`'s `MoQQueryValue(target, "jwt")` check, including `unix://` `path` query decoding), setting `obs_output_set_last_error()` and signalling `OBS_OUTPUT_CONNECT_FAILED`.
   - In `js/src/obs.ts` `Obs.configure()` (`destination.kind === "moq"` with `destination.token`): apply the same secure-scheme and no-`jwt` check already enforced in `addSource()`.

5. **Validation.**
   - Extend `plugin/test/moq-output-test.cpp` to assert `get_dropped_frames` (stays comparable to video frame totals when upper simulcast rungs disable or audio writes fail), `get_congestion`, `total_bytes_sent` staying flat while offline, `obs_output_set_last_error` on bad broadcast path / cleartext token / conflicting `?jwt=` / unsupported codec init failure (signalling stop instead of staying live), backward-DTS `discontinuity()`, and a B-frame sequence (`PTS 0, 3, 1, 2` with monotonic `DTS`) emitting zero spurious discontinuities.
   - Extend `js/src/obs.test.ts` to assert `configure()` rejects cleartext URLs and `?jwt=` when `destination.token` is set.
   - Run `just ci` and `just plugin test` (ThreadSanitizer).

Public API: `Obs.configure()` in `@moq/obs` now throws on `moq` destinations that combine `token` with a cleartext URL or `?jwt=` (matching `addSource()`). Wire: none.

## Related

- [Eliminate C/Rust FFI crash hazards, OBS lock inversions, and teardown UAFs in obs-moq](/quest/m0/plugin-ffi-crash-and-lock-safety.md) - also touches `plugin/src/moq-output.cpp`
- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - removes `moq-error.h` and surfaces `moq::Error::to_string()` verbatim
