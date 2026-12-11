# MoQ in obs-studio

## Goal

A MoQ output and service ship inside `obs-studio` itself, native rather than a plugin, and are configurable through `obs-websocket` like the other streaming services. Until that merges, the plugin (`plugin/`) remains the vehicle and keeps shipping.

## Plan

Migrated from `moq-dev/moq` (`quest/m5/obs-studio/`).

Carry the plugin's output and service into `obs-studio`'s tree in the shape its maintainers ask for, then land it upstream. Shape it around their answer to [obs-studio maintainers agree to a MoQ output](/quest/m2/obs-studio/maintainers.md), not ahead of it.

Agents may prepare the proposal and the code, but never post to `obs-studio` (issues, PRs, comments, forums) without the maintainer's explicit approval for that post. The maintainer does the outreach.

Open, for when the port starts:

- How `obs-studio` takes the Rust-built library: a prebuilt dependency like its other media libraries is the likely shape, through `moq-cpp` rather than hand-written `libmoq`.
- What stays in the plugin: the MoQ Source and the dock may remain a plugin even once the output is native.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - consumes the published C++ package the upstream port would build on
- [OBS native codecs](/quest/m1/obs-moq-video/README.md) - plugin-side codec work
