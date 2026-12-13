# [M] Prototype and benchmark a zero-install @moq/watch OBS Browser Source in CEF

## Goal

A minimal standalone `@moq/watch` OBS Browser Source page (configurable by URL query parameters and OBS drag-and-drop hints) is built and benchmarked inside stock OBS Studio 32.2.2's embedded Chromium (CEF), producing a checked-in empirical report measuring WebTransport vs WebSocket transport, WebCodecs codec support, audio routing, latency, and CPU/GPU overhead versus native `moq-source` so follow-up zero-install guest work is grounded in real CEF behavior.

## Plan

Decided 2026-12-12 (maintainer, `/quest-plan`):

- **Spike deliverable:** ✅ minimal `@moq/watch` Browser Source prototype + CEF benchmark report (rejected: zero-code test against existing watch pages; building a full phone-publish + Browser Source product flow before measuring CEF).

Implementation guidance:

- **Minimal Browser Source prototype (kept outside published `@moq/obs` package deps):**
  - Keep the throwaway prototype in its own unpublished directory/package (never adding `@moq/watch` to `js/package.json`'s published `dependencies` or `files`, so `js-v*` releases of `@moq/obs` do not pull in the watch player stack).
  - Accept URL parameters for `url` (relay URL), optional `broadcast`, optional `token` (preferring URL fragment `#token=...` so tokens stay out of HTTP logs where supported), `muted`, and OBS's native drag-and-drop URL parameters (`layer-name`, `layer-width`, `layer-height`).
  - Render edge-to-edge transparent-background video via `@moq/watch` with automatic reconnect and a minimal optional `?debug=1` stats overlay (active transport, codec, decoded FPS, jitter/latency, dropped frames) for benchmarking; defer extensive UI/reconnect test machinery until the CEF benchmark confirms viability.
- **Stock OBS 32.2.2 CEF benchmark:**
  - Load the prototype page as an OBS Browser Source (and verify dragging the URL directly onto an OBS scene creates a properly named and sized source).
  - Measure against a local MoQ publisher at 1080p30 and 1080p60:
    1. Transport negotiated inside OBS CEF (whether WebTransport/QUIC works out of the box or falls back to WebSocket, and why).
    2. Codec decode support and hardware acceleration in CEF WebCodecs (H.264, HEVC, AV1, Opus/AAC).
    3. Audio routing via OBS's "Control audio via OBS" Browser Source setting and A/V sync drift over a sustained run.
    4. Glass-to-glass latency, CPU%, and GPU% compared directly against native `moq_source` receiving the same broadcast on the same machine.
- **Report:** check in the benchmark methodology, rerunnable capture/measurement steps, raw numbers, and a clear recommendation (including whether a follow-up phone-to-OBS guest flow should reuse `join.studio.moq.dev` / `@moq/publish`) in `docs/browser-source-cef-benchmark.md`. If stock OBS with CEF is unavailable in the agent environment, pause on a `Maintainer (PC):` wait with exact copy-paste measurement instructions after landing the minimal prototype.

Public API: none (experimental prototype page; not exported from `@moq/obs` npm API yet). Wire: none.
