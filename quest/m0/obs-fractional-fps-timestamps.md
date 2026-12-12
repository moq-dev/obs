# [XS] Fix OBS fractional-FPS video timestamps in MoQOutput

## Goal

`MoQOutput::PacketTimestamp` produces accurate presentation timestamps on the MoQ broadcast timeline at fractional video frame rates (such as `30000/1001` = 29.97 fps and `60000/1001` = 59.94 fps) and with non-1 frame rate divisors, keeping video in sync with audio.

## Plan

Found while verifying OBS 32.2.2 timestamp semantics during review of [moq-dev/obs#68](https://github.com/moq-dev/obs/pull/68).

- In OBS 32.2.2 (`libobs/obs-encoder.c:1225-1226,1473-1474,1634-1637`, `libobs/obs-internal.h:57`, `plugins/obs-outputs/flv-mux.h:52`), `encoder->timebase_num = voi->fps_den` (1001), `encoder->timebase_den = voi->fps_num` (30000), and `encoder->cur_pts` already advances by `timebase_num * frame_rate_divisor` (+1001) per frame, so `packet->pts` is in units of `1 / packet->timebase_den` seconds (`pts / 30000`).
- `MoQOutput::PacketTimestamp` (`plugin/src/moq-output.cpp:714`) currently computes `packet->pts * packet->timebase_num + packet->timebase_den` over `packet->timebase_den`, multiplying by `1001` a second time and spacing 29.97 fps video frames ~33.4 seconds apart on the MoQ timeline while audio advances normally.
- Fix `MoQOutput::PacketTimestamp` to compute `packet->pts + packet->timebase_den` over `packet->timebase_den` (which also preserves audio `1 / sample_rate` and integer-FPS `1 / fps_num` timelines).
- Add a fractional-FPS (`30000/1001`, `pts = 0, 1001, 2002`) regression test in `plugin/test/moq-output-test.cpp` verifying the published video frame timestamps advance by `1001/30000` s alongside audio.

Public API: none. Wire: none.
