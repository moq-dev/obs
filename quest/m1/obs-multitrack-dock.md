# [S] The MoQ dock's Go Live publishes OBS simulcast layers

## Goal

A live OBS 32.2.2 run, recorded in the PR, shows the MoQ dock's Go Live honoring the profile's `WHIPSimulcastTotalLayers` count instead of creating a single encoder: two or more scaled video encoders attach to `moq_output`, each published as its own rendition and watched in `<moq-watch>`.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-multitrack-check.md`).

- Dock: `MoQDock::CreateVideoEncoder` (`plugin/src/moq-dock.cpp`) creates one encoder and attaches it with `obs_output_set_video_encoder`, ignoring `Stream1/WHIPSimulcastTotalLayers`. Read the count from the profile and create the scaled layers with OBS's ladder math (layer `i` at `i/N` of the output size and bitrate), attached with `obs_output_set_video_encoder2`. This gives a GUI path to simulcast, since stock Settings > Stream cannot select `moq_service`.
- Cover the dock's layers with `just plugin test`; verify with `just plugin compile` and a live run on OBS 32.2.2 (the version `plugin/buildspec.json` pins).
- Extend `g_ladder` in `plugin/test/moq-output-test.cpp` to assert each rendition advertises its own bitrate in the catalog.

Public API: none. Wire: none.
