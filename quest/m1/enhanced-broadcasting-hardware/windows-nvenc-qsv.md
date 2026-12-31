# [S] Verify Windows NVENC and Intel QSV Enhanced Broadcasting on OBS 33

## Goal

Verify stock OBS Studio 33.0.3+ Enhanced Broadcasting against `moq-ingest` on Windows with NVIDIA NVENC (`obs_nvenc_h264_tex`) and—if an Intel iGPU is active on the host—Intel QSV (`obs_qsv11_v2`), fixing any verified encoder setting mismatch in `ingest/src/multitrack.rs` and updating `ingest/README.md`.

Non-goals: testing Windows AMD AMF (`h264_texture_amf`, no AMD Windows host available), changing NVENC `multipass` preemptively without runtime evidence, or adding HEVC/AV1 to the built-in ladder.

## Hosts

- windows - requires a Windows GPU host (RTX 5060 Ti, plus Intel iGPU if enabled) with an interactive GUI session

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-import` triage of `#230` via `claude-opus-5-6` advice):
- ✅ Measure NVENC `tune: "ull"` with OBS's inherited default `multipass: "qres"` on real Windows hardware before deciding whether `ingest/src/multitrack.rs` should explicitly pass `multipass: "disabled"` (rejected: setting `multipass: "disabled"` blindly before measuring).

Steps:

1. **Run stock OBS 33.0.3+ on Windows against `moq-ingest`.**
   - Use installed OBS 33.0.3+ or extract the official portable `OBS-Studio-33.0.3-Windows-x64.zip` under `.tmp/` (with `portable_mode.txt`, never a global install).
   - Reuse the `#226` verification matrix (`ingest/README.md#check-every-rendition`): test both listed-service `--config-url` and `Service → Custom` Config Override with a moving test pattern and 440 Hz tone.

2. **Verify NVENC (`obs_nvenc_h264_tex`) and Intel QSV (`obs_qsv11_v2`).**
   - **NVENC:** confirm 3-track simulcast initializes cleanly under `obs_nvenc_h264_tex` without fallback, observe how `tune: "ull"` interacts with OBS's default `multipass: "qres"` in OBS logs and output latency/quality, and verify every rendition's dimensions, motion, 2 s keyframes, zero B-frames, AAC audio, and live `POST /v1/break-glass` promotion to a second `moq-ingest` E-RTMP standby.
   - **QSV:** check whether the host exposes an active Intel iGPU; if so, run the same matrix against `obs_qsv11_v2` (verifying multi-session `LowPower` stability and `latency: "ultra-low"`). If no Intel iGPU is active, record that explicitly so `ingest/README.md` keeps QSV listed as unverified.

3. **Fix verified mismatches and update docs (`ingest/src/multitrack.rs`, `ingest/README.md`, `docs/troubleshooting.md`).**
   - Fix any concrete NVENC/QSV setting bug proven on hardware (with regression tests in `ingest/src/multitrack/test.rs`).
   - Update `ingest/README.md` with tested Windows/OBS/GPU/driver versions and results, and run `quest gate just ci`.

Public API: none (unless hardware testing proves an encoder setting fix in `ingest/src/multitrack.rs`). Wire: none.

## Related

- [#230](https://github.com/moq-dev/obs/issues/230) - covers the Windows NVENC and Intel QSV portions of the hardware encoder verification matrix
