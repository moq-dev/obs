# [XL] Replace OBS source FFmpeg video decoding with moq-video

## Goal

The MoQ source loads and plays supported video without FFmpeg's video libraries (`libswscale`, and `libavcodec`/`libavutil` for video). Attempt macOS GPU delivery in the first implementation; automatically fall back to CPU delivery when native presentation is unavailable. Windows and Linux initially retain a portable CPU path.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/source.md`; original PR [moq-dev/moq#10319](https://github.com/moq-dev/moq/pull/10319)).

- Replace `plugin/src/moq-source.cpp` video decode and conversion with `moq-video` through `moq-cpp`: the `moq-ffi` video consumer for the CPU path, including frame ownership and cancellation semantics. Support H.264, HEVC, and available AV1 decoding; report unsupported VP8/VP9 explicitly until their follow-up lands.
- Decode with `MoqVideoDecoderOutput.surface` set: each `MoqVideoDecodedFrame` retains the decoder's surface, `surface()` borrows it (`MoqVideoSurface::PixelBuffer` on macOS) for as long as the frame lives, and `pixels(format)` is the CPU fallback. Hold the frame until OBS's GPU work reading it completes; held frames hold decoder pool slots.
- Implement the macOS presentation probe: retain VideoToolbox PixelBuffer/IOSurface storage, inspect OBS graphics import and rendering support, and convert to OBS's expected color format on the GPU if necessary.
- Bound decoded frames retained by the render thread. On import failure, switch to CPU delivery and show the reason in Stats.
- Preserve timestamps, range/primaries, stride and plane layout, catalog/rendition changes, reconnect, visibility/deactivation behavior, and existing source settings. Carry frame-generation identity so late callbacks cannot display frames from a replaced source.
- Remove FFmpeg includes, CMake discovery/linkage (including unused `swresample`), unit stubs, and compile recipe requirements.
- Validate decoded pixels and moving timestamps, exercise CPU fallback, unsupported codec, GPU import failure, device loss, repeated start/stop, rendition change, and delayed terminal completion, and verify no SWScale, AVCodec, AVUtil, or SWResample imports via platform binary inspection.

## Hosts

- macos - the native VideoToolbox presentation probe needs OBS and a GPU on macOS

## Related

- [VP8/VP9 in OBS](/quest/m1/obs-moq-video/vpx-obs.md) - restores deferred codec coverage once this lands
