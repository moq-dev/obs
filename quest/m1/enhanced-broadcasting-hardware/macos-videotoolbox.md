# [S] Verify macOS Apple Silicon VideoToolbox Enhanced Broadcasting on OBS 33

## Goal

Verify stock OBS Studio 33.0.3+ Enhanced Broadcasting against `moq-ingest` on macOS Apple Silicon (`com.apple.videotoolbox.videoencoder.ave.avc`), proving 3 concurrent CBR VideoToolbox streams with `bframes: false` publish cleanly to MoQ and survive live E-RTMP break-glass promotion, and update `ingest/README.md`.

Non-goals: testing Intel macOS, adding HEVC/AV1 to the built-in ladder, or modifying `obs-moq` plugin code.

## Hosts

- macos - requires an Apple Silicon macOS host with an interactive GUI session

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-import` triage of `#230` via `claude-opus-5-6` advice):
- ✅ Verify `com.apple.videotoolbox.videoencoder.ave.avc` natively on Apple Silicon in its own parallel quest so Windows or Linux host availability never blocks macOS verification (rejected: bundling all OS encoders into one quest).

Steps:

1. **Run stock OBS 33.0.3+ on Apple Silicon macOS against `moq-ingest`.**
   - Use installed OBS 33.0.3+ or mount/extract the official `OBS-Studio-33.0.3-macOS-Apple.dmg` into `.tmp/` (never a global install).
   - Reuse the `#226` verification matrix (`ingest/README.md#check-every-rendition`): test both listed-service `--config-url` and `Service → Custom` Config Override with a moving test pattern and 440 Hz tone.

2. **Verify 3-track VideoToolbox simulcast and live failover.**
   - Confirm OBS reports the Apple GPU and `moq-ingest` selects `com.apple.videotoolbox.videoencoder.ave.avc` with `bframes: false` and 2 s keyframes across 3 concurrent `VTCompressionSession` CBR encoders without falling back to `obs_x264` or single-track streaming.
   - Verify all 3 video renditions and stereo AAC audio with `moq fetch catalog.json` and `moq export ts | ffmpeg` (distinct moving frames, zero B-frames, zero decode errors), and verify live `POST /v1/break-glass` promotion to a second `moq-ingest` E-RTMP standby with zero orphan inter-frame errors.

3. **Fix verified mismatches and update docs (`ingest/src/multitrack.rs`, `ingest/README.md`, `docs/troubleshooting.md`).**
   - Fix any concrete VideoToolbox setting bug proven on hardware (with regression tests in `ingest/src/multitrack/test.rs`).
   - Update `ingest/README.md` with tested macOS/OBS/Apple Silicon hardware versions and results, and run `quest gate just ci`.

Public API: none (unless hardware testing proves an encoder setting fix in `ingest/src/multitrack.rs`). Wire: none.

## Related

- [#230](https://github.com/moq-dev/obs/issues/230) - covers the macOS Apple Silicon VideoToolbox portion of the hardware encoder verification matrix
