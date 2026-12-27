# Simplify obs

## Goal

Cut low-value boilerplate, duplicated upstream logic, and parallel OBS frontend machinery from `plugin/` and `ingest/` while keeping native OBS Studio MoQ publishing, MoQ Source playback, `@moq/obs` setup, and `moq-ingest` RTMP(S)-to-MoQ bridging intact.

## Plan

Scoped from the 2026-12-24 LoC deletion audit and updated 2026-12-27 after dropping custom `moq-video` OBS video encoders. Independent sweeps run in parallel with no cross-quest blockers except where an upstream `moq-dev/moq` release must land first.
