# [S] Validate OBS following its grant on a shaped uplink

## Goal

Real hardware validation confirms that a stock OBS Studio build running `obs-moq` follows its bandwidth grant across a shaped uplink (`plugin/src/moq-output.cpp`): narrowing the link makes the Stats tab's video target drop at once, reopening makes it climb back over a few seconds, and the encoder output bitrate tracks the target, fixing any defect the run uncovers.

## Plan

Moved from `moq-dev/moq`'s video hardware validation quest (`quest/m5/video-hardware.md`) when the OBS plugin was extracted in [moq-dev/moq#11347](https://github.com/moq-dev/moq/pull/11347).

- Stream from a real OBS build with `obs-moq` loaded through `tc netem` (or `moq-shaper`), narrow the uplink below the configured video bitrate, then reopen it.
- Verify the Stats tab (`Video target ... of ... configured` in `plugin/src/moq-dock.cpp`) drops immediately on narrowing, recovers over a few seconds on reopening, and the actual encoder output follows.
- Fix only defects reproduced by the hardware run (unit tests in `plugin/test/moq-output-test.cpp` already cover stubbed encoder retargeting).

Public API: none. Wire: none.

## Waiting

- Maintainer (PC): Run a real OBS Studio build with `obs-moq` over a shaped uplink (`tc netem` or `moq-shaper`) on a physical machine and confirm the Stats tab video target and encoder output follow narrowing and reopening (cannot run headlessly because OBS requires a real GUI, encoder, and shaped network).

## Closes

- [#57](https://github.com/moq-dev/obs/issues/57)
