# obs-moq

An OBS Studio plugin for publishing to and subscribing from MoQ relays.

It loads into a stock OBS Studio install (no OBS source build required) and links
the `moq-cpp` C++ package from [`moq-dev/moq`](https://github.com/moq-dev/moq)
(`cpp/moq` over `rs/moq-ffi`). Usage, feature details, and prebuilt install
links live in the [OBS plugin documentation](https://moq.dev/bin/obs/).

## Building from source

Run all commands from the repository root.

```bash
# Linux: `.#obs` supplies obs-studio, Qt6, FFmpeg, and the pinned moq source
nix develop .#obs
just plugin setup
just plugin build

# macOS (run outside `nix develop`; needs full Xcode) / Windows (Visual Studio 2022, Git Bash):
# `just plugin setup` downloads libobs, Qt6, and FFmpeg via buildspec.json (obs-deps)
MOQ_LOCAL=/path/to/moq just plugin setup
just plugin build
```

Inside `nix develop` (the default shell, without full `obs-studio`), you can
type-check and run unit tests with `just plugin compile`, `just plugin unit`,
and `just plugin test`.

Outside Nix (or to override the flake's pinned `moq` source), point `MOQ_LOCAL`
at a local `moq-dev/moq` checkout, or pass it to `setup` as the second
positional argument (`just plugin setup "" /path/to/moq`, replacing `""` with a
preset name when needed).

## Packaging

Release dry runs use `just plugin package --target TARGET --moq-archive FILE` to
link a local `moq-cpp` release archive. Tag builds use `--moq-release VERSION`
to download the published archive. The two inputs are mutually exclusive;
neither changes the plugin version in `VERSION`.

## License

Licensed under GPL-2.0-or-later (see [LICENSE](LICENSE)), separate from the rest
of the repository, because it links OBS.
