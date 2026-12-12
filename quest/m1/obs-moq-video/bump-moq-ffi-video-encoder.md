# [XS] Bump moq-ffi for video encoder presets, color, and applied stats

## Goal

`moq-dev/obs` pins a `moq-ffi` (or published `moq-cpp`) release whose `moq::VideoEncoder` exposes encoder presets (`LowLatency`/`Balanced`/`Quality`), input color space (`matrix`/`range`/`primaries`/`transfer`), and active backend / `Applied` reporting, unblocking the OBS MoQ video encoder adapter.

## Plan

- Once [moq-dev/moq#11391](https://github.com/moq-dev/moq/issues/11391) lands and a `moq-ffi-v*` release (or `cpp-v*`, if [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) has already merged) publishes with those symbols, update `flake.nix` (`moq` rev, `moqFfiVersion`, and the three target SHA-256 hashes, or the `moq-cpp` release pin once migrated).
- Verify `just ci` passes (`moq-cpp` binding render, `plugin compile`, and `plugin unit`) and confirm the generated `moq/ffi/moq.hpp` exposes preset, color, and applied/name on `moq::VideoEncoder`.

Public API: none. Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#11391](https://github.com/moq-dev/moq/issues/11391) (expose preset, color space, and applied/name on `MoqVideoEncoder`) and publish a `moq-ffi-v*` release carrying it. Check with `gh issue view 11391 --repo moq-dev/moq --json state` and `gh release list --repo moq-dev/moq | grep moq-ffi-v`.

## Related

- [Back an internal OBS video encoder with moq-video](/quest/m1/obs-moq-video/adapter.md) - consumes the exposed video encoder controls
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - replaces the `flake.nix` `moq` + `moq-ffi` pin once `cpp-v*` archives publish
