#!/usr/bin/env bash
# Build the moq C++ package from MOQ_LOCAL/cpp/moq (using prebuilt MOQ_FFI_DIR
# when set by flake.nix), install it to a prefix under .tmp/, and print the prefix.
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
if [[ -z "${MOQ_LOCAL:-}" || ! -f "$MOQ_LOCAL/cpp/moq/CMakeLists.txt" ]]; then
    echo "MOQ_LOCAL must point to a moq checkout containing cpp/moq (run inside 'nix develop')" >&2
    exit 1
fi
if ! command -v flock >/dev/null 2>&1; then
    echo "flock not on PATH; run inside 'nix develop', which supplies it on every platform" >&2
    exit 1
fi
if ! command -v uniffi-bindgen-cpp >/dev/null 2>&1; then
    echo "uniffi-bindgen-cpp not on PATH; run inside 'nix develop', which supplies it" >&2
    exit 1
fi
mkdir -p "$repo_root/.tmp/moq-cpp"
build="$repo_root/.tmp/moq-cpp/build"
prefix="$repo_root/.tmp/moq-cpp/prefix"
build_moq_cpp() {
    # CMake binds the cache to a source directory, which can change between calls.
    cmake --fresh -S "$MOQ_LOCAL/cpp/moq" -B "$build" \
        -C "$repo_root/plugin/cmake/moq-inputs.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$build" --config Release
    ffi_dir=$(sed -n 's/^MOQ_FFI_DIR:PATH=//p' "$build/CMakeCache.txt")
    stamp="$prefix/.moq-inputs"
    inputs="MOQ_LOCAL=$MOQ_LOCAL"$'\n'"MOQ_FFI_DIR=$ffi_dir"
    if [[ ! -f "$stamp" ]] || [[ "$(cat "$stamp")" != "$inputs" ]]; then
        rm -rf "$prefix"
    fi
    cmake --install "$build" --config Release --prefix "$prefix"
    printf '%s\n' "$inputs" >"$stamp"
}
# plugin-compile and plugin-unit run concurrently and both call this script; the
# lock keeps them from rendering into the shared build directory at once.
(
    flock -x 9
    build_moq_cpp
) 9>"$repo_root/.tmp/moq-cpp/lock" >&2
echo "$prefix"
