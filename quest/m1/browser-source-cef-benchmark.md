# [S] Measure OBS Browser Source (CEF) against native MoQ Source and retire the spike

## Goal

Record the Windows OBS Studio benchmark measurements specified in `docs/browser-source-cef-benchmark.md` (CEF `@moq/watch` vs. native `MoQ Source`), publish a clear recommendation on whether a zero-install Browser Source is viable for OBS guest playback, and retire the temporary `browser-source/` spike directory from `moq-dev/obs` along with its CI gate and Dependabot wiring.

Non-goals: hosting or shipping a production Browser Source web app inside `moq-dev/obs` (if CEF passes, file a follow-up issue in the web app repo and link it from `README.md`), blocking this benchmark on future native plugin releases (the CEF transport/WebCodecs/CPU/A/V sync measurements stand on their own and `0.6.28` is accepted as the final native baseline for retiring the spike—use a current Windows build instead if `/quest/m1/plugin-cpp-release-archive.md` has already shipped), or keeping an unpublished spike package permanently in CI.

## Plan

Decided 2026-12-27 (`quest-plan/first-principles-roadmap`):
- ✅ Capture the Windows OBS CEF benchmark measurements first, then retire the `browser-source/` spike—either graduating it to a hosted watch URL via a follow-up issue or archiving the negative findings and committing to native `MoQ Source` (rejected: deleting `browser-source/` unmeasured; keeping the unmeasured spike wired into CI and Dependabot indefinitely).

Steps:

1. **Record benchmark results and recommendation (`docs/browser-source-cef-benchmark.md`).**
   - Populate `Results`, `Raw results`, and `Recommendation` from the Windows OBS run (transport, drag-and-drop behavior, 1080p30/1080p60 latency, CPU/GPU usage, WebCodecs hardware/software table, and 30-minute A/V drift).
   - Remove the `Status: methodology ready, measurements pending` banner, note the exact OBS and plugin versions measured, and mark the spike measurements final (removing the open "rerun once a current Windows build exists" obligation).

2. **Act on the recommendation and retire `browser-source/`.**
   - If CEF meets the bar (WebTransport or acceptable fallback, hardware decode, competitive CPU/latency/A/V sync), file a follow-up GitHub issue to host the zero-install OBS Browser Source watch page on the web playback property (e.g. `moq.watch` / `studio.moq.dev`) and note the path in `docs/browser-source-cef-benchmark.md`.
   - Delete `browser-source/` and remove its references from `quest.toml` (`[tests.browser-source]` and `[tests.ts-biome]` paths), `.github/dependabot.yml`, `.github/workflows/queue-build.yml`, `AGENTS.md`, and `docs/browser-source-cef-benchmark.md` (replacing relative links to `../browser-source/...` with archival notes).

3. **Validation.**
   - Run `just ci` and verify no dangling references to `browser-source/` remain in active configs or docs.

Public API: none (`browser-source/` is private and unpublished). Wire: none.

## Waiting

- Maintainer (PC): run the Windows OBS Studio CEF vs. native benchmark in `docs/browser-source-cef-benchmark.md` (1080p30 and 1080p60) and provide the raw overlay, `usage.ps1`, latency, and A/V sync outputs (verify: `docs/browser-source-cef-benchmark.md` `Results` and `Raw results` are ready to populate).

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - if a current Windows build is already published when running the benchmark, measure against it instead of `0.6.28`
- [Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi](/quest/m1/simplify/source-selection-upstream.md) - native `MoQ Source` simplification whose priority depends on these measurements
