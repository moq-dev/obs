# [M] Benchmark current obs-moq MoQ Source vs Browser Source with multiple guests

## Goal

Measure the current `obs-moq` `MoQ Source` (macOS VideoToolbox IOSurface zero-copy and Windows/Linux CPU RGBA delivery) against the hosted Browser Source (`moq.watch?obs=1`) in OBS 33 across **1, 2, and 4 simultaneous 1080p guests**, updating `docs/browser-source-cef-benchmark.md` with hard latency, CPU, GPU, A/V sync, and hide/show numbers so we know where native `MoQ Source` wins and whether Windows D3D11 / Linux DMA-BUF zero-copy decode ([moq-dev/moq#15168](https://github.com/moq-dev/moq/issues/15168)) is justified.

Non-goals: implementing Windows D3D11 or Linux DMA-BUF zero-copy decode in `obs-moq` (blocked on [moq-dev/moq#15168](https://github.com/moq-dev/moq/issues/15168)), modifying `moq.watch`, or repeating OBS 32.2.2 / `obs-moq 0.6.28` measurements.

## Hosts

- macos - measures current `obs-moq` VideoToolbox IOSurface zero-copy decode against Browser Source
- windows - measures current `obs-moq` CPU RGBA path against Browser Source hardware decode on the primary creator OS
- linux - measures current `obs-moq` CPU RGBA path against Browser Source on Linux OBS 33

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Measure current `obs-moq` vs `moq.watch?obs=1` across 1/2/4 simultaneous guests and file [moq-dev/moq#15168](https://github.com/moq-dev/moq/issues/15168) for Windows D3D11 / Linux DMA-BUF surfaces before committing to desktop GPU zero-copy decode glue (rejected: building speculative Windows/Linux GPU glue without multi-guest numbers; leaving `docs/browser-source-cef-benchmark.md` anchored only on obsolete `obs-moq 0.6.28` single-guest data).

Steps:

1. **Set up reproducible 1 / 2 / 4 guest 1080p30 (and 1080p60 where practical) feeds on a publicly trusted relay.**
   - Publish 1, 2, and 4 independent 1080p H.264 + AAC test broadcasts carrying burned-in frame clocks and 1 Hz flash/beep sync markers to `https://cdn.moq.dev/anon` (or another relay with a publicly trusted TLS certificate, matching `docs/browser-source-cef-benchmark.md` so hosted `moq.watch?obs=1` does not hit Chromium's HTTPS-to-loopback local-network permission gate).
   - Build current `obs-moq` on each tested host and load it into stock OBS 33 alongside the hosted `moq.watch?obs=1` Browser Source. On Linux, build `obs-moq` against the distribution's own OBS and Qt packages (or use the `/quest/m1/plugin-linux-bundle.md` tarball once shipped) rather than a Nix-store build, which does not load into stock distro OBS per `plugin/README.md`.

2. **Collect apples-to-apples native vs Browser Source metrics.**
   - For 1, 2, and 4 active guests on each tested OS, measure:
     - **Glass-to-glass latency** (median and range across joins, checking whether the current `MoQ Source` eliminated `0.6.28`'s 7x join-to-join spread).
     - **Total CPU %** (`obs` + `obs-browser-page` minus baseline) and **GPU VideoDecode / 3D %** (noting GPU clock caveats).
     - **OBS skipped/lagged render frames** and **A/V sync** (including macOS `MoQPlayout` graphics path).
     - **Hide/show resume latency** (`pause_when_hidden: true` on `MoQ Source` vs `shutdown: true` on Browser Source).

3. **Record results and verdict (`docs/browser-source-cef-benchmark.md`).**
   - Append a dated current-`obs-moq` multi-guest section to `docs/browser-source-cef-benchmark.md` with raw numbers, hardware specs, and an explicit engineering recommendation:
     - At what guest count / platform does native `MoQ Source` beat Browser Source?
     - Comment the Windows/Linux CPU-readback delta onto [moq-dev/moq#15168](https://github.com/moq-dev/moq/issues/15168) to prioritize (or close) Windows D3D11 and Linux DMA-BUF zero-copy decode.

4. **Validation.**
   - Run `just ci` (`format`, `quest-check`, `contracts`).

Public API: none (benchmark measurements and documentation only). Wire: none.
