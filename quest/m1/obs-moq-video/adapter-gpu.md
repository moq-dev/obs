# [L] GPU texture input, device loss, and resize for the MoQ video encoder

## Goal

`moq_h264` and `moq_hevc` accept GPU textures directly from OBS (`OBS_ENCODER_CAP_PASS_TEXTURE` / `encode_texture2`) on supported graphics backends (macOS Metal/IOSurface, Windows D3D11, Linux Vulkan/DMA-BUF), avoiding per-frame CPU readback and I420 packing, with clean device-loss recovery and GPU-scaled/reconfigured resolution handling. When GPU surface import is unavailable, the adapter falls back to the CPU I420 path and reports the active delivery path in Stats.

## Plan

Cut from [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) (`Decided 2026-12-12 (maintainer, /quest-run)`), which ships the CPU `VIDEO_FORMAT_I420` path first.

- Add `encode_texture2` (`struct encoder_texture`) and `OBS_ENCODER_CAP_PASS_TEXTURE` support in `plugin/src/moq-video-encoder.cpp`, passing native OBS textures straight into `moq::VideoEncoder` on macOS (`CVPixelBuffer`/IOSurface), Windows (`ID3D11Texture2D` shared handle), and Linux (Vulkan/DMA-BUF) once `moq-ffi` exposes zero-copy surface encode input.
- Detect and recover cleanly from graphics device loss/reset (tearing down and reopening the hardware encoder session or switching to the CPU I420 path with an explicit Stats reason, without stalling OBS's graphics thread).
- Handle GPU-scaled outputs (such as simulcast rungs) and resolution changes across output reconfigurations without leaking surfaces or passing mismatched dimensions (`obs_encoder_get_width`/`height` are fixed per encoder instance, so validate texture dimensions against the opened session and fail loud on mismatch).
- Report the active delivery path (GPU vs CPU) and any fallback reason in the dock's Stats tab.
- Validate on real GPU hardware (GPU texture submission, device-loss recovery, CPU fallback reporting, and resolution reconfiguration).

Public API: none. Wire: none.

## Required

- [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) - establishes `moq_h264`/`moq_hevc` and the CPU I420 path

## Waiting

- moq-dev/moq: expose zero-copy native GPU surface input on `MoqVideoEncoder` in `moq-ffi` (Apple `CVPixelBuffer`, Windows D3D11, Linux Vulkan/DMA-BUF; Apple `CVPixelBuffer` is tracked upstream in `quest/0.24/mobile-sdk/ffi-surfaces-and-aec.md`) and publish a `moq-ffi-v*` release carrying it. Check `rs/moq-ffi/src/video.rs` on `moq-dev/moq` `main` for surface encode methods on `MoqVideoEncoder`.
