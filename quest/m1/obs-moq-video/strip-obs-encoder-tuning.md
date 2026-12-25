# [M] Strip OBS vendor-encoder rate-control and latency reverse-engineering

## Goal

Remove OBS vendor-encoder rate-control reverse-engineering (`plugin/src/moq-encoder-rate.h`, `CapEncoders`, free-form `x264opts`/`opts`/`ffmpeg_opts` parsing, and `moq-encoder-rate-test.cpp`) and collapse `plugin/src/moq-encoder-latency.h` (~900 LoC removed net) once `moq_h264` and `moq_hevc` ship native low-latency presets and rate control via `moq-video` / `kodecs`: keep only minimal Simple-mode low-latency defaults (since OBS Simple mode has a fixed encoder list that excludes `moq_*`), `repeat_headers = true`, `keyint_sec = 2`, and plain `bitrate` catalog hints + grant-following strictly for `moq_*` and CBR encoders.

Non-goals: removing bandwidth-grant following (`moq::RateControl`) for CBR or `moq_*` encoders, regressing Simple-mode encoder latency (with or without `@moq/obs`), or weakening `moq_h264` / `moq_hevc` low-latency presets.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Gate deleting `moq-encoder-rate.h`, `CapEncoders`, and `moq-encoder-latency.h`'s option-parsing layer on [Back OBS video encoders with moq-video](/quest/m1/obs-moq-video/adapter.md) so users have native `moq_h264`/`moq_hevc` (`kodecs` / `moq-video`) in Advanced mode before OBS vendor-encoder reverse-engineering is stripped (rejected: stripping immediately before `moq_h264`/`moq_hevc` ship; keeping OBS vendor-encoder rate capping permanently).

Steps:
- Delete `plugin/src/moq-encoder-rate.h`, `plugin/test/moq-encoder-rate-test.cpp`, `plugin/src/moq-encoder-latency.h`, and `plugin/test/moq-encoder-latency-test.cpp`, removing them from `plugin/sh/unit.sh`. Move `kMoQKeyintSec` to `plugin/src/moq-service.h` for `moq-video-encoder.cpp`.
- In `plugin/src/moq-service.cpp`:
  - Simplify `MoQService::ApplyEncoderSettings` to set `repeat_headers = true`, cap `keyint_sec` at `2` when unset or `> 2`, and—only when `Output/Mode` is Simple (where OBS's fixed `SimpleOutput/StreamEncoder` dropdown cannot pick `moq_h264`/`moq_hevc`)—inline ~25 lines keeping today's plain low-latency keys for Simple's built-in encoders, without parsing `x264opts`: x264 `tune=zerolatency`; NVENC `tune=ull`, `bf=0`, `lookahead=false`; Quick Sync `latency=ultra-low`, `bf=0`, erasing the legacy `async_depth`/`la_depth`; AMF `bf=0`, `pre_analysis=false`; VideoToolbox `bframes=false`. Leave Advanced-mode OBS encoders untouched (`moq_h264`/`moq_hevc` own their own low-latency presets).
- In `plugin/src/moq-output.cpp`:
  - Delete `CapEncoders`, `PeakOf`, `EncoderCapKbps`, `BitrateDriven`, and NVENC `max_bitrate`/`average_kbps` special cases.
  - In `VideoInit`, advertise `hint.bitrate`, reserve bandwidth, and attach `moq::RateControl` (retuning plain `"bitrate"`) **only** when the encoder holds its `"bitrate"` as a real peak: either `strncmp(id, "moq_", 4) == 0`, or `rate_control` is empty / `"CBR"` (case-insensitive). Quality-mode encoders (`CQP`, `CRF`, `ICQ`, `CQVBR`) and NVENC `VBR` (whose peak lives in `max_bitrate`) leave `hint.bitrate` unset and do not reserve or pretend to follow grants.
  - Update `plugin/test/moq-output-test.cpp` to drop the VBR/CQVBR/cap-rewriting cases and add assertions verifying that CQP/VBR stock encoders skip catalog bitrate hints and grant retuning while CBR and `moq_*` encoders keep them.
- Keep `js/src/obs.ts` Simple-mode low-latency behavior aligned with `ApplyEncoderSettings` (so `@moq/obs`'s `Configured.ignored` stays accurate).
- Document the breaking change in `plugin/MIGRATE.md` (stock OBS encoders keep their configured rate control without silent rewriting, and only CBR or `moq_*` encoders advertise catalog bitrates / follow grants; pick `moq_h264` / `moq_hevc` in Advanced Output mode for managed MoQ presets and rate control) and file a follow-up on `moq-dev/moq` to update `doc/bin/obs.md`.
- Validate with `just ci` and `just plugin test` (TSan).

Public API: plugin stops rewriting stock OBS encoders' `rate_control` (documented in `plugin/MIGRATE.md`). Wire: none.

## Required

- [Back OBS video encoders with moq-video](/quest/m1/obs-moq-video/adapter.md) - ships `moq_h264` and `moq_hevc` with native low-latency presets and rate control first
- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - removes the dock's uses of `moq-encoder-rate.h` and `moq-encoder-latency.h`
