# [S] Verify OBS Studio 33 Enhanced Broadcasting end-to-end against moq-ingest

## Goal

Verify `moq-ingest`'s Enhanced Broadcasting endpoint (`POST /v1/multitrack-config`, landed in `#200` without an actual OBS GUI run) end-to-end against a real stock OBS Studio 33 client on hardware-accelerated hosts, proving both documented setup paths publish multi-rendition MoQ broadcasts and survive live failover, and fixing any real OBS 33 encoder, schema, or documentation mismatch discovered.

Non-goals: expanding the built-in ladder beyond H.264/CBR/2 s GOP, adding HEVC/AV1 or multi-canvas heuristics, wiring Enhanced Broadcasting Config Override into `@moq/obs`, adding CloudFormation `[multitrack]` IaC templates, or blocking completion on Linux AMD/Intel VAAPI (`ffmpeg_vaapi_tex`) if no Linux AMD/Intel GPU host is available.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Plan a dedicated `[S]` end-to-end verification quest against real OBS Studio 33 to close the live-client gap noted in PR `#200` (rejected: skipping live OBS 33 verification).

Steps:

1. **Exercise the listed-service `--config-url` flow with stock OBS Studio 33.**
   - Run `moq-ingest` with `[multitrack]` enabled (behind a local HTTPS proxy for `rtmps://`, or loopback `rtmp://` with `Amazon IVS → Auto (RTMP)`) against stock OBS Studio `33.0.3`+ on a real GPU host (a Windows host with an NVIDIA/AMD/Intel GPU, macOS Apple Silicon for VideoToolbox `com.apple.videotoolbox.videoencoder.ave.avc`, and Linux AMD/Intel for `ffmpeg_vaapi_tex` when available).
   - Launch OBS with `--config-url <endpoint>/v1/multitrack-config`, enable Multitrack Video, and start streaming.
   - Verify from the OBS log that:
     - `POST /v1/multitrack-config` succeeds with HTTP 200 and `status.result == "success"`.
     - The hardware encoder returned by `builtin_config` for the tested host (`obs_nvenc_h264_tex` / `h264_texture_amf` / `obs_qsv11_v2` / `com.apple.videotoolbox.videoencoder.ave.avc` / `ffmpeg_vaapi_tex`) and the `obs_x264` software fallback each initialize cleanly in OBS without falling back to single-track streaming.
     - OBS connects to `moq-ingest` and publishes all requested renditions plus AAC audio.

2. **Exercise the `Service → Custom` Config Override flow.**
   - Run the documented `jq`/`curl` command from `ingest/README.md` (`Custom service and one-time configuration`), paste the returned JSON into OBS **Settings → Stream → Enable Multitrack Video → Enable Config Override → Config Override (JSON)**, and confirm OBS 33 accepts the JSON verbatim and publishes multiple renditions.

3. **Verify MoQ playback and live failover/cutover.**
   - Inspect the published MoQ broadcast with `moq fetch catalog.json` and confirm all video renditions (expected dimensions, CBR bitrates, 2 s keyframes, zero B-frames) and AAC audio are present and decodable (`moq export ts | ffmpeg -v error -i - -frames:v 60 -f null -`).
   - Configure a multitrack-capable Enhanced-RTMP standby target (for example, a second local `moq-ingest` instance forwarding to a separate MoQ broadcast) so the verbatim E-RTMP standby priming path fixed in `/quest/m0/ingest-multitrack-priming-and-validation-fixes.md` is exercised end-to-end; trigger live break-glass promotion (`POST /v1/break-glass`) while OBS 33 is actively publishing multiple renditions and confirm every rendition recovers cleanly with zero orphan inter-frame decode errors on the promoted target. (Optionally also verify promoting a MoQ standby target.)

4. **Fix any verified interop or doc mismatches and record results.**
   - Fix any concrete OBS 33 encoder setting, schema, or documentation discrepancy discovered during live testing in `ingest/src/multitrack.rs`, `README.md`, `ingest/README.md`, or `docs/troubleshooting.md`, adding a matching regression test where applicable.
   - Record the tested OBS Studio version, OS, GPU/encoder ID (noting any unexercised encoders such as `ffmpeg_vaapi_tex` if no matching GPU was available), rendition ladder, and catalog/playback outputs in the PR's `## Validation` section.
   - Run `just ci` on any code or doc edits.

Public API: none (unless live OBS 33 verification uncovers a concrete bug in `ingest/src/multitrack.rs`). Wire: none.

## Required

- [Fix moq-ingest multitrack priming, routing-outage handling, and typed admin validation](/quest/m0/ingest-multitrack-priming-and-validation-fixes.md) - fixes per-track multitrack priming and routing-outage handling exercised during live failover
