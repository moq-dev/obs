# [M] Ship a prebuilt Linux obs-moq bundle

## Goal

Every `obs-moq` release attaches a Linux x86_64 tarball that loads into a stock distro's OBS matching the `major.minor` floor of `plugin/buildspec.json`'s `obs-studio` pin (`33.0+` today), so Linux users install the plugin the same way macOS and Windows users do instead of building from source.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/linux-bundle.md`).

- The only reason release builds skip Linux is FFmpeg: the source links nix/distro `libavcodec` for video, which is not portable. Once [Video source replacement](/quest/m1/obs-moq-video/source.md) removes FFmpeg linkage, a Linux build has no extra runtime dependency that OBS itself does not already carry.
- Build on `ubuntu-24.04` (glibc 2.39, the floor OBS's own Linux packages target) against the `libobs` and Qt6 headers OBS's plugin template uses. Ship `obs-moq-*-x86_64-unknown-linux-gnu.tar.gz` staged flat at archive root (`obs-moq/obs-moq.so` in OBS 33's non-legacy layout, plus `obs-moq/data/` if still present, with no versioned wrapper directory) so extracting directly into `~/.local/share/obs-studio/plugins/` (`$XDG_DATA_HOME/obs-studio/plugins/`) works on the first try.
- Verify Flatpak OBS and support it only if the sandbox's runtime ABI matches, documenting `~/.var/app/com.obsproject.Studio/data/obs-studio/plugins/` or stating plainly that Flatpak is unsupported.
- `plugin/build.sh --target x86_64-unknown-linux-gnu` produces the tarball (ensuring `plugin/build.sh` matches `x86_64-linux-*|x86_64-*-linux-*` explicitly so vendorless `cc -dumpmachine` triples like `x86_64-linux-gnu` work while non-x86_64 Linux targets are not silently aliased to `ubuntu-x86_64`), and the release workflow adds the Linux matrix row.
- Verify by loading the tarball into the oldest OBS release matching `plugin/buildspec.json`'s `major.minor` (`33.0.0` today) and current stable on Ubuntu 24.04 and Fedora, publishing and subscribing against a relay, and inspecting the `.so` with `ldd` for nothing beyond `libobs`, Qt6, glibc, and OS libraries.

## Closes

- [#48](https://github.com/moq-dev/obs/issues/48)

## Required

- [Video source replacement](/quest/m1/obs-moq-video/source.md) - removes the FFmpeg video linkage that makes a Linux binary non-portable
- [Package and install obs-moq in OBS 33's non-legacy plugin layout](/quest/m1/obs-33-plugin-layout.md) - switches Linux and Flatpak plugin paths to OBS 33's non-legacy layout
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - establishes the release workflow in `moq-dev/obs`
