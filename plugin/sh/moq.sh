#!/usr/bin/env bash
# Build the moq C++ package from MOQ_LOCAL/cpp/moq and print its prefix.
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
if ! bindgen=$(command -v uniffi-bindgen-cpp); then
    echo "uniffi-bindgen-cpp not on PATH; run inside 'nix develop', which supplies it" >&2
    exit 1
fi

if [[ -n ${MOQ_CPP_PREFIX:-} && -f $MOQ_CPP_PREFIX/lib/pkgconfig/moq-cpp.pc &&
    ${MOQ_LOCAL:-} == "${MOQ_LOCAL_PINNED:-}" &&
    ${MOQ_FFI_DIR:-} == "${MOQ_FFI_DIR_PINNED:-}" ]]; then
    printf '%s\n' "$MOQ_CPP_PREFIX"
    exit 0
fi

cache="$repo_root/.tmp/moq-cpp"
mkdir -p "$cache"
build="$cache/build"
prefix="$cache/prefix"
stamp="$cache/stamp"

fingerprint() {
    local local_repo=$1 ffi_dir=$2
    printf '%s\0%s\0%s\0' "$local_repo" "$ffi_dir" "$bindgen"
    sha256sum "$bindgen" "$repo_root/plugin/cmake/patch-moq-bindings.cmake"
    (
        cd "$local_repo"
        paths=(cpp/moq)
        if [[ -z $ffi_dir ]]; then
            paths+=(rs .cargo Cargo.toml Cargo.lock)
        elif [[ -f rs/moq-ffi/uniffi.toml ]]; then
            paths+=(rs/moq-ffi/uniffi.toml)
        fi
        find -L "${paths[@]}" -type f -print0 | sort -z | xargs -0 -r sha256sum
    )
    if [[ -n $ffi_dir ]]; then
        find -L "$ffi_dir" -type f -print0 | sort -z | xargs -0 -r sha256sum
    fi
}

resolve_ffi_dir() {
    local ffi_dir=${MOQ_FFI_DIR:-}
    if [[ ${MOQ_LOCAL:-} != "${MOQ_LOCAL_PINNED:-}" &&
        $ffi_dir == "${MOQ_FFI_DIR_PINNED:-}" ]]; then
        ffi_dir=
    fi
    printf '%s\n' "$ffi_dir"
}

(
    flock -x 9
    ffi_dir=$(resolve_ffi_dir)
    key=$(fingerprint "$MOQ_LOCAL" "$ffi_dir" | sha256sum)
    if [[ -f "$prefix/lib/pkgconfig/moq-cpp.pc" && -f "$stamp" && $(<"$stamp") == "$key" ]]; then
        exit 0
    fi
    rm -rf "$stamp" "$prefix"

    cmake --fresh -S "$MOQ_LOCAL/cpp/moq" -B "$build" \
        -C "$repo_root/plugin/cmake/moq-inputs.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$build" --config Release

    cmake --install "$build" --config Release --prefix "$prefix"
    cmake -DBINDINGS="$prefix/include/moq/ffi/moq.cpp" -P "$repo_root/plugin/cmake/patch-moq-bindings.cmake"
    printf '%s\n' "$key" >"$stamp"
) 9>"$cache/lock" >&2
echo "$prefix"
