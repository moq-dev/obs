# [M] Replace moq-source.cpp catalog ranking and audio-switch trimming with moq-ffi

## Goal

Delete `plugin/src/moq-source.cpp`'s C++ re-implementation of `hang` catalog ranking, hardcoded `kDelayMax` / `kResumeReach` audio overlap trimming, and manual candidate/stall-deadline switching (~950 LoC across `moq-source.cpp` and `moq-source-test.cpp`) once `moq-ffi` / `moq-cpp` exposes decoder-level audio resume trimming ([moq-dev/moq#10629](https://github.com/moq-dev/moq/issues/10629)) and ranked/self-switching track selection ([moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830)).

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Track upstream [moq-dev/moq#10629](https://github.com/moq-dev/moq/issues/10629) and file [moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830), then delete the C++ ranking, resume-trim, and candidate-switch machinery in `moq-source.cpp` once released (rejected: leaving `moq-source.cpp` to `#10629` only; dropping).

Steps:
- Bump `flake.nix` (or the `moq-cpp` release pin if [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) has merged) to the `moq-ffi` / `moq-cpp` version carrying both `#10629` and `#13830`.
- In `plugin/src/moq-source.cpp`:
  - Replace `moq_source_ranked`, `moq_source_ranked_video`, `moq_source_ranked_audio`, `moq_source_candidates`, and `moq_source_same_{video,audio,container}` with `moq-ffi`'s ranked/self-switching API.
  - Delete `kDelayMax`, `kResumeReach`, `Connection::AudioEnd`, `Track::{decoding, resume, latest, deadline}`, `AudioSelection`, `moq_source_audio_delay`, `moq_source_audio_own_broadcast`, `moq_source_audio_warmup`, and the manual overlap-skip/stall-deadline logic in `moq_source_on_audio_read` and `moq_source_try_audio`.
- Trim the superseded C++ ranking/trim/stall unit tests in `plugin/test/moq-source-test.cpp`, keeping end-to-end OBS source playback, rendition switch, identity takeover, reconnect, and teardown tests.
- Validate with `just ci` and `just plugin test` (TSan).

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#10629](https://github.com/moq-dev/moq/issues/10629) (decoder-level audio resume trim in `moq-audio` / `moq-ffi`) and [moq-dev/moq#13830](https://github.com/moq-dev/moq/issues/13830) (`moq-ffi` ranked catalog renditions and self-switching track selection) and publish a `moq-ffi-v*` / `cpp-v*` release carrying both. Check with `gh issue view 10629 --repo moq-dev/moq --json state` and `gh issue view 13830 --repo moq-dev/moq --json state`.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - touches `moq-source.cpp` video decode path
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - updates how `moq-cpp` is pinned
