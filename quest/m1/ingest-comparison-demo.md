# [M] Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest

## Goal

An evaluator can start one self-hosted local harness under `ingest/demo/`, stream once from OBS or FFmpeg, and watch MoQ and RTMP/HLS playback side-by-side in a single browser page with live latency, startup time, stall/freeze counters, and one-click `/v1/break-glass` cutover controls—with zero external CDN accounts required—or plug in their own RTMP/HLS provider URL for a direct comparison.

## Plan

Split out of [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md) so the comparison proof lands ahead of provider RTMP(S) examples and optional SRT/WHIP forwarding.

Decided 2026-12-12 (maintainer, `/quest-plan`):

- **Demo shape:** ✅ self-contained local harness + single comparison HTML page + dual-active default config (rejected: CLI/script runbook only without an HTML page; external-provider-only page without a local RTMP→HLS receiver).

Implementation guidance:

- **Dual-active default config:** add a dual-active example config (and update `ingest/config.example.toml` or clearly pair active-active evaluation with active-standby failover in `ingest/README.md`) so streaming to both MoQ and an existing RTMP provider simultaneously is the obvious starting configuration.
- **Self-hosted local harness (`ingest/demo/`):**
  - Provide a single-command local launcher (e.g. `docker compose` / `just ingest demo` script) wiring:
    1. `moq-ingest` configured with dual-active targets (local MoQ relay + local RTMP→HLS/FLV origin such as FFmpeg/MediaMTX or equivalent minimal container/process).
    2. A local MoQ relay (`moq-relay`) serving the converted MoQ broadcast.
    3. Serve the single comparison HTML page and wire `/v1/streams` + `/v1/break-glass` cleanly without adding an unnecessary heavyweight proxy tier (e.g., via a localhost-only demo static/CORS mode on `moq-ingest`'s admin server or a minimal local runner script, keeping the demo admin bearer token localhost-only).
  - Allow overriding the RTMP target URL and comparison playback URL via environment variables so operators can also compare MoQ against their own RTMP/HLS provider without editing code.
- **Side-by-side comparison page (`ingest/demo/`):**
  - Render the MoQ player (`@moq/watch`) beside the RTMP/HLS player (e.g., `hls.js` / native HLS) with synchronized metrics per pane: startup time (time to first video frame), glass-to-glass latency (compatible with a wall-clock burn-in test source or FFmpeg `drawtext` UTC timestamp), stall/freeze count & duration, and audio continuity/mute toggles.
  - Include live target status badges from `GET /v1/streams` and one-click **Disable MoQ**, **Disable RTMP**, and **Restore both** buttons calling `/v1/break-glass` so evaluators can interrupt either leg mid-stream and watch the encoder stay connected.
- **Verification:** add an automated smoke check (or headless test) verifying the demo config validates, FFmpeg publishes through the dual-active harness, and both the MoQ and RTMP/HLS legs deliver playable media while `/v1/break-glass` toggles legs cleanly.
- **Root README:** link the demo from the root `README.md` "Evaluate MoQ side by side" row of the **I want to…** table.
- Keep all docs, configs, and UI copy strictly generic with zero hosted CDN dependencies or customer mentions.

Public API: none. Wire: none.

## Related

- [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md) - RTMP(S) provider tee examples split from this demo
- [Add SRT ingest and forwarding to moq-ingest](/quest/m1/ingest-srt-forwarding.md) - SRT ingest and forwarding split from the original vendor-tee quest
- [Add WHIP ingest and teeing to moq-ingest](/quest/m1/ingest-whip-teeing.md) - WHIP ingest and teeing split from the original vendor-tee quest
