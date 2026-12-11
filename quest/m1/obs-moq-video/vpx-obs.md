# [M] VP8/VP9 in the OBS source

## Goal

The OBS MoQ source plays VP8 and VP9 (8-bit 4:2:0) on every platform it ships for, through `moq-video`'s `libvpx` backend with `libvpx` statically linked, and no FFmpeg ABI or undeclared system codec library.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/vpx-obs.md`).

- Coordinate with `moq-dev/moq` to enable `moq-video`'s opt-in `vpx` feature (`VPX_STATIC=1`) for the OBS `moq-ffi`/`moq-cpp` build without bloating every other binding artifact.
- On Windows MSVC (without Nix), evaluate vcpkg's `libvpx:x64-windows-static` against an in-tree vendored `libvpx` build.
- Verify decoded pixels in the source, CPU delivery, reconnect, and rendition changes, and inspect the plugin's imports for `libvpx`, `avcodec`, and `avutil` on each platform.

## Required

- [Video source replacement](/quest/m1/obs-moq-video/source.md) - the source decodes through `moq-video` first
