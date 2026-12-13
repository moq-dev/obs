# [S] Benchmark the zero-install @moq/watch OBS Browser Source in CEF

## Goal

`docs/browser-source-cef-benchmark.md` holds measured results from stock OBS Studio 32.2.2's embedded Chromium (CEF) playing the `browser-source/` `@moq/watch` page against native `moq_source` at 1080p30 and 1080p60: transport negotiated (WebTransport vs WebSocket, and why), WebCodecs codec and hardware decode support, audio routing and A/V sync drift, and glass-to-glass latency, CPU, and GPU, ending in a clear recommendation (including whether a follow-up phone-to-OBS guest flow should reuse `join.studio.moq.dev` / `@moq/publish`) so zero-install guest work is grounded in real CEF behavior.

## Plan

Decided 2026-12-12 (maintainer, `/quest-plan`):

- **Spike deliverable:** ✅ minimal `@moq/watch` Browser Source prototype + CEF benchmark report (rejected: zero-code test against existing watch pages; building a full phone-publish + Browser Source product flow before measuring CEF).

The prototype page (`browser-source/`), the wall-clock page, the CPU/GPU sampler (`browser-source/bench/usage.ps1`), and the copy-paste methodology landed in [moq-dev/obs#76](https://github.com/moq-dev/obs/pull/76). What remains:

- Fill the report's Results tables from the maintainer's raw outputs, explain each number (why CEF lands where it does against native), and write the recommendation. Prototype or methodology fixes the run exposes land in the same PR.
- Keep the prototype outside `@moq/obs`'s published `dependencies` and `files`.

Public API: none (experimental prototype page; not exported from `@moq/obs` npm API yet). Wire: none.

## Waiting

- Maintainer (PC): on a Windows PC with stock OBS Studio 32.2.2, follow `docs/browser-source-cef-benchmark.md` Steps 1-4 (install, page server and publisher, scene, then measurements at 30 and 60 fps), paste every raw output (overlay text, `usage.ps1` outputs, per-screenshot latency readings, `ffmpeg` sync output) into its Raw results section in a PR, and delete this item; an agent then completes the analysis in that PR.
