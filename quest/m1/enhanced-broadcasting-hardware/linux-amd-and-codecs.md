# [S] Verify Linux AMD VAAPI and probe HEVC/AV1 Enhanced Broadcasting on OBS 33

## Goal

Verify stock OBS Studio 33 Enhanced Broadcasting (`ffmpeg_vaapi_tex` H.264) on Linux AMD hardware (Radeon RX 9070) with explicit render-node selection, and probe HEVC (`h265`) and AV1 multitrack publishing, playback, and live break-glass failover via Custom Config Override on both AMD and Intel GPUs so any future HEVC/AV1 built-in ladder is grounded in real OBS 33 behavior.

Non-goals: adding an automatic HEVC/AV1 built-in ladder to `ingest/src/multitrack.rs` in this quest (H.264 stays the built-in default; any future HEVC/AV1 ladder must be an explicit operator opt-in planned from these measurements), or testing Windows/macOS encoders.

## Hosts

- linux - requires the Linux GPU host with AMD Radeon RX 9070 and Intel Arrow Lake-S GPUs

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` via `claude-opus-5-6` advice):
- ✅ Defer building the `ingest/src/multitrack.rs` HEVC/AV1 ladder until stock OBS 33 evidence exists, and test AMD VAAPI H.264 + HEVC/AV1 first using Custom Config Override (rejected: auto-upgrading to HEVC/AV1 in `multitrack.rs` now, because OBS lists software AV1 in `client.supported_codecs`, sends `"h265"` rather than `"hevc"`, and break-glass forwards FLV/E-RTMP tags unchanged—breaking zero-disconnect rollback onto H.264-only RTMP standbys).
- ✅ Require explicit `vaapi_device` verification on dual-GPU Linux hosts so the AMD run cannot silently fall back to Intel's first render node as in `#226`.

Steps:

1. **Verify AMD VAAPI H.264 (`ffmpeg_vaapi_tex`) on OBS 33.**
   - On the Linux host with AMD Radeon RX 9070 (`1002:7550`) and Intel Arrow Lake-S (`8086:7d67`), confirm from OBS logs that OBS both composites and encodes on the AMD render node (passing explicit `vaapi_device` in Custom Config Override / config webhook if OBS's default node picks Intel).
   - Exercise both `--config-url` (where possible) and Custom Config Override with 3-rendition H.264 + AAC, verify every rendition's dimensions, motion, keyframes, and zero B-frames with `moq fetch catalog.json` and `moq export ts | ffmpeg`, and verify live zero-disconnect `POST /v1/break-glass` promotion to a second `moq-ingest` E-RTMP standby.
   - Record whether dual-GPU Linux hosts need a documented `vaapi_device` / `config_webhook_url` workaround (since OBS's GoLiveAPI POST does not transmit `/dev/dri/renderD*` paths).

2. **Probe HEVC (`h265`) and AV1 multitrack via Custom Config Override.**
   - Hand-craft Custom Config Override JSONs (no `moq-ingest` ladder code changes required) for HEVC and AV1 VAAPI texture encoders on both the RX 9070 and Intel GPU against `moq-ingest` (`moq-rtmp` already accepts `hvc1` and `av01`).
   - Record exact OBS 33 encoder IDs, required settings keys, `catalog.json` output, `moq export ts | ffmpeg` decodeability, and live E-RTMP break-glass cutover behavior for HEVC and AV1 (noting what happens when an RTMP standby is H.264-only vs. E-RTMP-capable).

3. **Fix any verified bugs, update docs, and validate (`ingest/src/multitrack.rs`, `ingest/README.md`, `docs/troubleshooting.md`).**
   - Fix any verified `moq-ingest` interop bug discovered during AMD VAAPI or HEVC/AV1 testing with matching unit/proptest regressions.
   - Update `ingest/README.md` (recording AMD RX 9070 GPU/driver/OBS versions and any dual-GPU `vaapi_device` guidance) and `docs/troubleshooting.md`.
   - Run `quest gate just ci`.

Public API: none (unless live testing exposes a concrete `multitrack.rs` bug). Wire: none.

## Related

- [#230](https://github.com/moq-dev/obs/issues/230) - covers the Linux AMD VAAPI portion of the hardware encoder verification matrix
