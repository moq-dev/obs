# [S] Verify hosted Browser Source guests on OBS 33 across Windows, macOS, and Linux

## Goal

Verify the default zero-install `moq.watch?obs=1` Browser Source guest workflow (promoted in `#222`) on stock OBS Studio 33.0.3+ across Windows, macOS, and Linux so every platform gets a real pass/fail check before creators rely on it.

Non-goals: repeating the 30-minute latency/CPU benchmark from `docs/browser-source-cef-benchmark.md`, changing `moq.watch` (owned by `moq-dev/demos`), or building/shipping a bundled Browser Source page in `moq-dev/obs`.

## Hosts

- windows - interactive GUI session with stock OBS Studio 33.0.3+
- macos - interactive GUI session with stock OBS Studio 33.0.3+
- linux - interactive GUI session with an official H.264-capable OBS Studio 33.0.3+ package

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` via `claude-opus-5-6` advice):
- ✅ Run a concise pass/fail verification checklist on stock OBS Studio 33 across **Windows, macOS, and Linux** rather than Linux-only or a full latency study (rejected: skipping Windows, because `docs/browser-source-cef-benchmark.md` only tested OBS 32.2.2 and OBS 33 is this repo's floor; repeating the 30-minute benchmark, which adds little signal over a focused functional pass/fail).

Steps:

1. **Prepare stock OBS Studio 33.0.3+ with H.264-capable CEF on each tested OS.**
   - Use official OBS Studio 33.0.3+ builds (Windows `OBS-Studio-33.0.3-Windows-x64.zip` portable archive or installed OBS 33, macOS `OBS-Studio-33.0.3-macOS-Apple.dmg`, and an official Linux OBS package—confirm Linux CEF includes H.264 decode rather than a stripped Nixpkgs CEF build).
   - Publish a live H.264 + AAC/Opus moving test pattern with 440 Hz tone to a fresh broadcast on `https://cdn.moq.dev/anon` (or a local relay with trusted/loopback setup).

2. **Run the pass/fail Browser Source checklist on each host.**
   - Add a `browser_source` pointing at `https://moq.watch/<project>/<broadcast>?obs=1` (exercising both manual paste and `@moq/obs` `addSource({ kind: "browser", ... })` if convenient).
   - Confirm pass/fail for:
     - WebTransport connection and transparent, control-free video playback (actual motion, not black/frozen frames).
     - H.264 decode (noting HW vs. SW decode from OBS/CEF logs if visible).
     - **Control audio via OBS** (`reroute_audio: true`) routes audible 440 Hz tone into the OBS Audio Mixer.
     - **Shutdown source when not visible** (`shutdown: true`) stops pulling when hidden and resumes cleanly when shown again.
     - Short A/V sync sanity check (no obvious drift or stutter over a 1–2 minute run).

3. **Record findings and fix any doc/SDK mismatches (`docs/browser-source-cef-benchmark.md`, `VISION.md`, `README.md`, `docs/troubleshooting.md`).**
   - Append an OBS 33 cross-platform verification summary table (OS, OBS version, GPU, pass/fail per check, and any platform caveats such as Linux Wayland/CEF H.264 packaging) to `docs/browser-source-cef-benchmark.md`.
   - Update `VISION.md`, `README.md`, and `docs/troubleshooting.md` for any verified platform caveat or mismatch discovered.
   - Run `quest gate just ci`.

Public API: none. Wire: none.
