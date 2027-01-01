# Simplify obs

## Goal

Cut low-value boilerplate, duplicated upstream logic, and parallel OBS frontend machinery from `plugin/` and `ingest/` while keeping native OBS Studio MoQ publishing, MoQ Source playback, `@moq/obs` setup, and `moq-ingest` RTMP(S)-to-MoQ bridging intact.

## Plan

Scoped from the 2026-12-24 LoC deletion audit, updated 2026-12-27 after dropping custom `moq-video` OBS video encoders, and moved from `m1/` to `m2/` on 2027-01-01 (maintainer decision) because every remaining quest waits on upstream `moq-dev/moq` `0.23.x`/`0.24` minors while `m1` stays focused on shipping initial releases. Independent sweeps run in parallel with no cross-quest blockers except where an upstream `moq-dev/moq` release must land first.
