# [L] Back an internal OBS video encoder with moq-video

## Goal

One opt-in **Use MoQ encoders** choice publishes OBS video and audio through `moq-video`/`moq-audio`. OBS keeps composition, mixing, A/V timing, and the encoded output lifecycle. Existing OBS encoders remain selectable.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/adapter.md`).

- Register an internal OBS video encoder backed by `moq_video::encode::Sink` through `moq-cpp`. Retain `MoQOutput::EncodedPacket` and existing catalog handling.
- Drive the codec-only `video.Encoder` rather than adding an encoder type here. Start with H.264 by default and HEVC where supported, with reordering disabled; resolve Annex-B headers/decoder configuration, DTS/PTS, and drain semantics explicitly.
- Expose the shared Low latency, Balanced (default), and Quality presets with bitrate separate (`Preset` in, `Applied` out for Stats once exposed through `moq-ffi` / `moq-cpp`).
- Expose a single **Use MoQ encoders** option only once both audio (`kodecs-opus`) and video adapters work, retaining existing OBS encoders as an explicit alternative.
- Establish bounded submission/packet queues, explicit raw-frame drop behavior, thread confinement, cancellation, late completion, device loss, resize, and color metadata without blocking OBS's graphics thread on network backpressure.
- Test rejection, saturation, drain, stop during encode, delayed completion, and repeated start/stop.
