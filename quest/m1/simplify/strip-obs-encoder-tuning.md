# [M] Strip OBS vendor-encoder rate-control and latency reverse-engineering

## Goal

Remove OBS vendor-encoder rate-control reverse-engineering (`plugin/src/moq-encoder-rate.h`, `CapEncoders`, free-form `x264opts`/`opts`/`ffmpeg_opts` parsing, and `moq-encoder-rate-test.cpp`) and collapse `plugin/src/moq-encoder-latency.h` (~900 LoC removed net): keep plain low-latency keys across Simple and Advanced modes (`repeat_headers = true`, `keyint_sec = 2`, no B-frames/lookahead, without parsing `x264opts`), keep simulcast ladder ranking and drop-counting working for all encoders, and restrict catalog `hint.bitrate` + bandwidth-grant following (`moq::RateControl`) strictly to encoders with empty or `"CBR"` `rate_control`.

Non-goals: removing bandwidth-grant following (`moq::RateControl`) for CBR encoders, regressing Simple- or Advanced-mode encoder latency (with or without `@moq/obs`), or adding custom `moq-video` OBS video encoders.

## Plan

Decided 2026-12-27 (`quest-plan/first-principles-roadmap`, superseding the 2026-12-24 gate on `obs-moq-video/adapter.md`):
- ✅ Drop custom `moq_h264`/`moq_hevc` OBS video encoders (`obs-moq-video/adapter.md`) and unblock stripping OBS vendor-encoder reverse-engineering immediately: OBS already provides GPU zero-copy hardware encoders (NVENC, VideoToolbox, QSV, AMF, x264) across Simple and Advanced modes, and stock OBS RTMP/WHIP outputs apply basic latency defaults without rewriting `rate_control` or parsing `x264opts` (rejected: keeping `adapter.md` to build CPU-copied `I420` Advanced-only encoders; keeping vendor-encoder rate-control rewriting permanently).

Steps:
- Delete `plugin/src/moq-encoder-rate.h`, `plugin/test/moq-encoder-rate-test.cpp`, `plugin/src/moq-encoder-latency.h`, and `plugin/test/moq-encoder-latency-test.cpp`, removing them from `plugin/sh/unit.sh`. Move `kMoQKeyintSec` to `plugin/src/moq-service.h`.
- In `plugin/src/moq-service.cpp`:
  - Simplify `MoQService::ApplyEncoderSettings` to set `repeat_headers = true`, cap `keyint_sec` at `2` when unset or `> 2`, and inline ~25 lines keeping today's plain low-latency keys for both Simple and Advanced encoders resolved by `ProfileStreamEncoderId()` (without parsing `x264opts` or computing FPS-based `keyint=` flags): x264 `tune=zerolatency`; NVENC `tune=ull`, `bf=0`, `lookahead=false`; Quick Sync `latency=ultra-low`, `bf=0`, erasing the legacy `async_depth`/`la_depth`; AMF `bf=0`, `pre_analysis=false`; VA-API `bf=0`; VideoToolbox `bframes=false`.
- In `plugin/src/moq-output.cpp`:
  - Delete `CapEncoders`, `PeakOf`, `EncoderCapKbps`, `BitrateDriven`, and NVENC `max_bitrate`/`average_kbps` special cases.
  - Keep simulcast rendition ranking (`VideoInit`'s `config.lower` parent-priority linking at `plugin/src/moq-output.cpp:1095-1112`) and drop-counting selection (`Start()`'s `lowest` encoder at `plugin/src/moq-output.cpp:246-258`) working for non-CBR encoders without `PeakOf`/`EncoderCapKbps`: rank by positive configured `bitrate` (`obs_data_get_int(settings, "bitrate")`), falling back to coded pixel count (`obs_encoder_get_width * obs_encoder_get_height`) when bitrate is unset/zero, breaking ties by output slot. That keeps MoQ's track-priority fallback intact for non-CBR simulcast ladders even when individual encoders are not retuned.
  - In `VideoInit`, advertise `hint.bitrate`, reserve bandwidth, and attach `moq::RateControl` (retuning plain `"bitrate"`) **only** when the encoder has a positive `"bitrate"` and holds it as a real peak (`rate_control` is empty or `"CBR"`, case-insensitive). Quality-mode encoders (`CQP`, `CRF`, `ICQ`, `CQVBR`) and NVENC `VBR` (whose peak lives in `max_bitrate`) leave `hint.bitrate` unset and do not reserve or pretend to follow grants.
  - Update `plugin/test/moq-output-test.cpp` to drop the VBR/CQVBR/cap-rewriting cases, verify that CQP/VBR stock encoders skip catalog bitrate hints and grant retuning while CBR encoders keep them, and verify that a multi-rendition non-CBR simulcast ladder still links `config.lower` and selects the lowest drop-counting rendition.
- Keep `js/src/obs.ts` Simple-mode low-latency behavior aligned with `ApplyEncoderSettings` (so `@moq/obs`'s `Configured.ignored` stays accurate).
- Update docs:
  - Document the breaking change in `plugin/MIGRATE.md` (stock OBS encoders keep their configured rate control without silent rewriting, and only CBR encoders advertise catalog bitrates / follow grants).
  - Remove the deleted `already running without a bitrate cap` start-failure entry from `docs/troubleshooting.md` (symptom table and `Streaming fails while recording` section) and verify `llms.txt` needs no updates.
  - File a follow-up on `moq-dev/moq` to update `doc/bin/obs.md`.
- Validate with `just ci` and `just plugin test` (TSan).

Public API: plugin stops rewriting stock OBS encoders' `rate_control` and removes the `already running without a bitrate cap` start error (documented in `plugin/MIGRATE.md` and `docs/troubleshooting.md`). Wire: none.
