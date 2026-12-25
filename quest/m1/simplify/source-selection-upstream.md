# [M] Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi

## Goal

Delete `plugin/src/moq-source.cpp`'s C++ re-implementation of `hang` catalog ranking, hardcoded `kDelayMax` / `kResumeReach` audio overlap trimming, and manual candidate/stall-deadline switching once `moq-ffi` / `moq-cpp` exposes the headless `MoqWatchPlayer` (`moq::Watch*`) playback layer ([moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830)).

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Track upstream [moq-dev/moq#10629](https://github.com/moq-dev/moq/issues/10629) and file [moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830), then delete the C++ ranking, resume-trim, and candidate-switch machinery in `moq-source.cpp` once released (rejected: leaving `moq-source.cpp` to `#10629` only; dropping).

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan` reconciliation; supersedes the `#10629` requirement above):
- ✅ Align this quest solely on [moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830) (`MoqWatchPlayer` in `moq-dev/moq`'s `quest/0.24/mobile-sdk/ffi-watch-publish.md`, folded via [moq-dev/moq#13848](https://github.com/moq-dev/moq/pull/13848)) and drop closed-as-not-planned [moq-dev/moq#10629](https://github.com/moq-dev/moq/issues/10629) from `## Waiting` so `quest next` does not falsely mark this quest ready while `#13830` remains open (rejected: dropping this quest; keeping closed `#10629` in `## Waiting`).

Steps:
- Bump `flake.nix` (or the `moq-cpp` release pin if [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) has merged) to the `moq-ffi` / `moq-cpp` version shipping `MoqWatchPlayer` ([moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830)), confirming that `MoqWatchPlayer`'s pulled PCM is gapless and non-overlapping across same-publisher rendition switches (retaining the local audio overlap trim otherwise).
- In `plugin/src/moq-source.cpp`:
  - Replace `moq_source_ranked`, `moq_source_ranked_video`, `moq_source_ranked_audio`, `moq_source_candidates`, and `moq_source_same_{video,audio,container}` with `moq::Watch*` (`MoqWatchPlayer`'s headless decoded frames, pulled PCM, automatic rendition ranking/switching, decode fallback, and stall recovery).
  - Delete `kDelayMax`, `kResumeReach`, `Connection::AudioEnd`, `Track::{decoding, resume, latest, deadline}`, `AudioSelection`, `moq_source_audio_delay`, `moq_source_audio_own_broadcast`, `moq_source_audio_warmup`, and the manual overlap-skip/stall-deadline logic in `moq_source_on_audio_read` and `moq_source_try_audio` once `MoqWatchPlayer`'s non-overlapping PCM switch behavior is verified.
- Trim the superseded C++ ranking/trim/stall unit tests in `plugin/test/moq-source-test.cpp`, keeping end-to-end OBS source playback, rendition switch, identity takeover, reconnect, and teardown tests.
- Validate with `just ci` and `just plugin test` (TSan).

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830) (`quest/0.24/mobile-sdk/ffi-watch-publish.md`, exposing headless `MoqWatchPlayer` with decoded frames, non-overlapping pulled PCM across rendition switches, and automatic rendition ranking/switching/stall recovery) and publish a `moq-ffi-v*` / `cpp-v*` release carrying it. Check with `gh issue view 13830 --repo moq-dev/moq --json state` and `gh release list --repo moq-dev/moq`.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - touches `moq-source.cpp` video decode path
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - updates how `moq-cpp` is pinned
