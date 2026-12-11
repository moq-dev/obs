# [S] The OBS source's audio-candidate tests pass again

## Goal

`failed audio candidate preserves playback` and `failed active audio keeps pending replacement` (`plugin/test/moq-source-test.cpp`) pass reliably under `just plugin unit`, fixed at the cause rather than by a longer wait.

## Plan

Migrated from `moq-dev/moq` ([moq-dev/moq#10623](https://github.com/moq-dev/moq/issues/10623)). Both tests wait for a replacement audio rendition's consumer to subscribe, which timed out after [moq-dev/moq#10576](https://github.com/moq-dev/moq/pull/10576) switched the OBS source's audio join to the live edge (`DecodeStart::kLatest` in `plugin/src/moq-source.cpp`).

1. Reproduce under `just plugin unit` and `just plugin test`.
2. Fix the source or the test publisher if it never writes the group a Latest join needs.

Public API: none. Wire: none.

## Related

- [OBS restarted sibling rendition audio](/quest/m0/obs-restarted-sibling-audio.md) - sibling `moq-source-test.cpp` audio test failure
