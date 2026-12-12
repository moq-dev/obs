# [M] Back an internal OBS video encoder with moq-video

## Goal

One opt-in **Use MoQ encoders** choice publishes OBS video and audio through `moq-video`/`moq-audio`. OBS keeps composition, mixing, A/V timing, and the encoded output lifecycle. Existing OBS encoders remain selectable.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/adapter.md`).

Decided 2026-12-12 (maintainer, /quest-run): apply the pre-start advisor's revision: build a synchronous adapter twinning `moq_opus` over `moq::VideoEncoder`, pin the output/rate/keyframe/header/dock contracts, and cut GPU texture input, device loss, and runtime resize into a separate follow-up quest.

1. **Upstream status & pin bump (verified 2026-12-12 against pinned `moq-dev/moq` `31f8d02d` / `moq-ffi-default 0.22.3` and `main`).**
   - `moq::VideoEncoder` (`rs/moq-ffi/src/video.rs`) is already exposed with `open(VideoEncoderInput, VideoEncoderOutput)`, `encode(VideoFrame)`, `receive()`, `cut()`, `set_bitrate(uint64_t)`, and `flush()`.
   - `moq-ffi-default 0.22.3` builds with `cargo build-ffi` (`--features openh264`) plus `moq-video` features `mediacodec, nvidia, v4l2, vaapi`, shipping: VideoToolbox (H.264, H.265) + OpenH264 (H.264) on macOS; Media Foundation (H.264, H.265) + OpenH264 (H.264) on Windows; NVENC and VA-API (H.264, H.265, dlopen'd at runtime), V4L2 (H.264), and OpenH264 (H.264) on Linux. Because OpenH264 software H.264 is statically linked on every target, Linux CI runs H.264 tests without a GPU (no `## Hosts` constraint needed). Bundle OpenH264's BSD-2-Clause notice (`plugin/LICENSE-OPENH264`) in `plugin/build.sh` alongside `LICENSE-OPUS`.
   - Remaining upstream gaps ([moq-dev/moq#11391](https://github.com/moq-dev/moq/issues/11391)): `moq-video` already implements `Preset` (`LowLatency`/`Balanced`/`Quality`), `Color` (matrix/range/primaries/transfer), and `Sink::applied()`/`name()` in Rust, but `moq-ffi` does not yet expose them on `MoqVideoEncoderOutput`/`MoqVideoEncoderInput`/`MoqVideoEncoder`. Once `#11391` ships in a `moq-ffi-v*` (or `cpp-v*`) release, bump the pin in `flake.nix` (`moq` rev, `moqFfiVersion`, and the three target hashes, or the `moq-cpp` release pin if [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) has merged) as the first step of this PR.
   - `moq::VideoPixelFormat` exposes tightly-packed `i420()` (`width * height * 3 / 2`) and `rgba()` (not NV12), so the adapter requests `VIDEO_FORMAT_I420` via `get_video_info` and packs strided planes; no upstream pixel-format change is needed.

2. **Synchronous adapter (`plugin/src/moq-video-encoder.cpp`, `.h`, registered in `plugin/src/obs-moq.cpp` and `plugin/CMakeLists.txt`).**
   - Twin `plugin/src/moq-audio-encoder.cpp`: register `moq_h264` (`codec = "h264"`) and `moq_hevc` (`codec = "hevc"`) with `OBS_ENCODER_VIDEO` and `OBS_ENCODER_CAP_INTERNAL | OBS_ENCODER_CAP_DYN_BITRATE`. `moq_hevc` fails cleanly in `create` on hosts without a hardware HEVC backend.
   - Request CPU planar `VIDEO_FORMAT_I420` in `get_video_info` and pack strided `frame->data[0..2]` rows into contiguous I420 for `moq::VideoPixelFormat::i420()`. Reject odd/zero dimensions, zero framerate, unknown presets, unsupported formats, and HDR colour spaces (`VIDEO_CS_2100_PQ`, `VIDEO_CS_2100_HLG`) in `create`/`encode` while input is 8-bit I420.
   - Block synchronously on `open(...).get()`, `encode(...).get()`, and `set_bitrate(...).get()` inside OBS's encoder callbacks (which run on OBS's video encode thread, off the graphics thread and off the moq executor). After `encode`, drain `receive()` into a small per-instance FIFO; hand OBS the oldest packet (`*received_packet = true`, buffer owned until the next `encode`), or set `*received_packet = false` when the codec holds a frame. No adapter-owned worker threads, submission queues, or cancellation (`moq_video::encode::Sink` inside `moq-ffi` already confines the backend thread).
   - Packets flow through OBS into the existing `MoQOutput::Data` -> `MoQOutput::VideoData` -> `write_frame` path (`plugin/src/moq-output.cpp`), keeping bandwidth-grant following, simulcast, and catalog hints intact.

3. **Output contract.**
   - Annex-B with inline parameter sets (`SPS`/`PPS` for H.264, `VPS`/`SPS`/`PPS` for H.265) on every keyframe (emitted by every `moq-video` backend). Cache the leading parameter-set NAL units from the first keyframe and serve them from `get_extra_data` so `MoQOutput::VideoInit` and simulcast's `obs_encoder_get_extra_data(lower, ...)` gate (`plugin/src/moq-output.cpp`) succeed without warnings.
   - Presentation-order output with `dts == pts`: require a backend configuration that confirms frame reordering is off (`applied().preset` confirmed, rejecting or falling back past unconfirmed reordering backends so `dts` never moves backward). OBS passes `frame->pts` in units of `1 / fps_num` (`1 / timebase_den`) seconds (advancing by `fps_den * frame_rate_divisor` per frame, e.g. `+1001` at `30000/1001` fps; `libobs/obs-encoder.c:1634-1637`). Convert `frame->pts` into `moq::Timestamp` as `{ pts - pts_origin, fps_num }` (never multiplying by `fps_den`), map each emitted `VideoPacket::timestamp` back to the exact original OBS `frame->pts` (preserving held-frame PTS), set `packet->pts` and `packet->dts = packet->pts`, `packet->type = OBS_ENCODER_VIDEO`, `packet->keyframe = ready.keyframe`, and leave `packet->timebase_num`/`timebase_den` as libobs populates them.
   - Settings keys match `moq_opus`: `bitrate` in kbps (int; **Use MoQ encoders** requires a positive bitrate so `CapEncoders` and `VideoInit` advertise a cap and enable grant-following, while a direct caller passing `0` lets the codec derive a default and opts out of rate following) and `preset` in `"low_latency"` | `"balanced"` (default) | `"quality"`. Tolerate `rate_control = "CBR"` written by `EnforceCap` (`plugin/src/moq-encoder-rate.h`) without rejecting or overriding settings.
   - `update` retunes `bitrate` live via `set_bitrate(kbps * 1000).get()` so `MoQOutput::Retarget` follows bandwidth grants (`OBS_ENCODER_CAP_DYN_BITRATE`). Treat a backend bitrate refusal (such as OpenH264 rejecting a raise above its opening rate) as non-fatal: log once and return `true` while keeping the encoder running rather than failing every grant tick. `preset` changes apply from the next start.
   - Keyframe interval at most `kMoQKeyintSec` (`plugin/src/moq-encoder-latency.h`), owned by the adapter via `VideoEncoderOutput.join = std::chrono::seconds(kMoQKeyintSec)` (clamping any shorter positive `keyint_sec`), since `ApplyEncoderLatency` skips unknown encoder ids.
   - Colour metadata: read SDR `colorspace` and `range` from `video_output_get_info(obs_encoder_video(encoder))` and pass the mapped `moq::VideoColor` into `moq::VideoEncoder::open`.
   - No drain on `destroy`: drop any held/queued tail without calling `flush()`, matching `moq_opus`.

4. **Dock (`plugin/src/moq-dock.cpp`, `.h`).**
   - Add **Use MoQ encoders** as a third `encodingMode` entry that creates `moq_h264`/`moq_hevc` and `moq_opus` by id (`bitrate` + `preset` for video; `preset` + audio bitrate for `moq_opus`).
   - Show only video codec (`H.264`, plus `HEVC` when probed), preset (`Low latency`, `Balanced`, `Quality`), and an explicit positive video bitrate field (kbps); hide `latencyMode` and `encodingBox` (Profile / Encoder path / OBS Video codec / Video encoder / Audio codec) so preset names do not collide with `Profile: Quality` or `Encoder latency`.
   - Enable **Use MoQ encoders** whenever `moq_opus` and `moq_h264` are registered, without eagerly probing encoders on OBS's Qt UI thread during dock startup; probe `moq_h264` and `moq_hevc` (to gate the `HEVC` codec choice) only once **Use MoQ encoders** is selected.
   - Surface any encoder creation failure as a visible start error in the dock `status` label; never silently fall back to OBS encoders.
   - Update the `"Both options use OBS encoders..."` note, persist the new mode/codec/preset/bitrate settings, surface `Applied` (active backend and applied preset/controls) in Stats, and stay compatible with the simulcast ladder work in [moq-dev/obs#67](https://github.com/moq-dev/obs/pull/67) (skip `ApplyEncoderLatency` for `moq_*` ids in `MoQDock::CreateVideoEncoder` while preserving scaled layer creation and per-layer bitrate stepping).

5. **Tests (`plugin/test/moq-video-encoder-test.cpp`, added to `plugin/sh/unit.sh`; `plugin/sh/compile.sh` already globs `test/*.cpp`).**
   - Drive `moq_h264` / `moq_hevc` through stubbed libobs against real `moq-ffi`, following `plugin/test/moq-audio-encoder-test.cpp`:
     - create rejection (unknown preset, unsupported codec, odd/zero size, unsupported format, HDR colour space);
     - published H.264 packets decode through a real `moq-video` subscriber with matching timestamps (including fractional frame rates such as `30000/1001`);
     - `moq_hevc` publish/decode when a hardware HEVC backend opens, or clean `create` rejection on hosts without one (such as GPU-less Linux CI);
     - held-packet PTS mapping;
     - keyframe cadence (`<= kMoQKeyintSec`), inline Annex-B parameter sets, and `get_extra_data`;
     - live bitrate `update` (including tolerating `rate_control="CBR"` and non-fatal refusal above OpenH264's opening ceiling);
     - destroy with packets pending;
     - repeated create/destroy.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#11391](https://github.com/moq-dev/moq/issues/11391) (expose preset, color space, and applied/name on `MoqVideoEncoder`) and publish a `moq-ffi-v*` release carrying it. Check with `gh issue view 11391 --repo moq-dev/moq --json state` and `gh release list --repo moq-dev/moq | grep moq-ffi-v`.

## Related

- [GPU texture input and device-loss recovery for the MoQ video encoder](/quest/m1/obs-moq-video/adapter-gpu.md) - follow-up for zero-copy `encode_texture2` and device-loss recovery
- [Fix OBS fractional-FPS video timestamps in MoQOutput](/quest/m0/obs-fractional-fps-timestamps.md) - fixes `MoQOutput::PacketTimestamp` multiplying `packet->pts` by `timebase_num` at fractional frame rates
- [The MoQ dock's Go Live publishes OBS simulcast layers](/quest/m1/obs-multitrack-dock.md) - shares `MoQDock::CreateVideoEncoder`
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - replaces the `flake.nix` `moq` + `moq-ffi` pin once `cpp-v*` archives publish
