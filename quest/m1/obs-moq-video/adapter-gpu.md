# [L] GPU texture input and device-loss recovery for the MoQ video encoder

## Goal

`moq_h264` and `moq_hevc` accept GPU textures directly from OBS (`OBS_ENCODER_CAP_PASS_TEXTURE` / `encode_texture2`) on Windows D3D11 (and on macOS/Linux once OBS exposes `encode_texture2` there), avoiding per-frame CPU readback and I420 packing, with clean graphics device-loss recovery. When GPU surface import is unavailable, the adapter uses the CPU I420 path and reports the active delivery path in Stats.

## Plan

Cut from [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) (`Decided 2026-12-12 (maintainer, /quest-run)`), which ships the CPU `VIDEO_FORMAT_I420` path first. (OBS fixes encoder dimensions per instance via `obs_encoder_get_width`/`height`, so output resolution changes recreate the encoder and simulcast uses separate GPU-scaled encoder instances rather than in-place runtime resize.)

- Scope the first `encode_texture2` (`struct encoder_texture`) and `OBS_ENCODER_CAP_PASS_TEXTURE` path in `plugin/src/moq-video-encoder.cpp` to **Windows D3D11** (`ID3D11Texture2D` shared handle): OBS 32.2.2 only dispatches `encode_texture2` when the graphics backend advertises NV12/P010 texture encode (`gs_nv12_available()` / `gs_p010_available()`), which only `libobs-d3d11` implements.
- Gate macOS (`libobs-metal` / `CVPixelBuffer`) and Linux (`libobs-opengl` / Vulkan / DMA-BUF) GPU texture encode on verified OBS-side `encode_texture2` support in addition to `moq-ffi` surface encode input.
- Detect and recover cleanly from graphics device loss/reset (tearing down and reopening the hardware encoder session or switching to the CPU I420 path with an explicit Stats reason, without stalling OBS's graphics thread).
- Report the active delivery path (GPU vs CPU) and any fallback reason in the dock's Stats tab.
- Validate on real GPU hardware (GPU texture submission, device-loss recovery, CPU fallback reporting, and scaled simulcast layers).

Public API: none. Wire: none.

## Required

- [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) - establishes `moq_h264`/`moq_hevc` and the CPU I420 path

## Waiting

- moq-dev/moq: expose zero-copy native D3D11 GPU surface input on `MoqVideoEncoder` in `moq-ffi` (plus Apple `CVPixelBuffer` / Linux DMA-BUF once OBS delivers textures on those backends) and publish a `moq-ffi-v*` release carrying it. Check `rs/moq-ffi/src/video.rs` on `moq-dev/moq` `main` for surface encode methods on `MoqVideoEncoder`.
