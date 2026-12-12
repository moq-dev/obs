# [XS] Serialize the shared moq-cpp build on macOS

## Goal

`plugin-compile` and `plugin-unit` never race on `.tmp/moq-cpp/build` when run in parallel by the gate on macOS, so neither fails on a cold first run.

## Plan

Found while gating [moq-dev/obs#69](https://github.com/moq-dev/obs/pull/69): on a cold macOS run, `plugin-unit` failed in 0.5s with `Error removing directory ".../.tmp/moq-cpp/build/render"` / `make[2]: *** [CMakeFiles/moq_ffi.dir/build.make:71: CMakeFiles/moq_ffi] Error 1` while `plugin-compile` rendered the same bindings; a rerun passed.

- `plugin/sh/moq.sh` serializes `build_moq_cpp` with `flock`, but falls back to an unlocked build where `flock` is missing (stock macOS), so the two gate tests (`after = ["moq-cpp"]`) both rebuild into the shared directory.
- Supply `flock` in the dev shell on every platform (nixpkgs `flock`) and make `moq.sh` require it instead of falling back, or drop the fallback by building once in the `moq-cpp` setup step and having the tests only read the prefix.
