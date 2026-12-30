#!/usr/bin/env bash
# Build the moq C++ package from MOQ_LOCAL/cpp/moq and print its prefix.
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cache_root="${XDG_CACHE_HOME:-$HOME/.cache}/obs-moq/moq-cpp"
if [[ -n ${MOQ_CPP_PREFIX:-} && -f $MOQ_CPP_PREFIX/lib/pkgconfig/moq-cpp.pc &&
    ${MOQ_LOCAL:-} == "${MOQ_LOCAL_PINNED:-}" &&
    ${MOQ_FFI_DIR:-} == "${MOQ_FFI_DIR_PINNED:-}" ]]; then
    printf '%s\n' "$MOQ_CPP_PREFIX"
    exit 0
fi

if [[ -z "${MOQ_LOCAL:-}" || ! -f "$MOQ_LOCAL/cpp/moq/CMakeLists.txt" ]]; then
    echo "MOQ_LOCAL must point to a moq checkout containing cpp/moq (run inside 'nix develop')" >&2
    exit 1
fi
if ! command -v flock >/dev/null 2>&1; then
    echo "flock not on PATH; run inside 'nix develop .#plugin-local', which supplies it on every platform" >&2
    exit 1
fi
if ! bindgen=$(command -v uniffi-bindgen-cpp); then
    echo "uniffi-bindgen-cpp not on PATH; run inside 'nix develop .#plugin-local', which supplies it" >&2
    exit 1
fi

fingerprint() {
    # Command substitutions normally clear errexit. Never cache a partial fingerprint.
    set -e
    local local_repo=$1 ffi_dir=$2
    command -v "${CXX:-c++}"
    printf '%s\0' "${CXXFLAGS:-}" "${RUSTFLAGS:-}"
    sha256sum <"$bindgen"
    sha256sum <"$repo_root/plugin/cmake/moq-inputs.cmake"
    (
        cd "$local_repo"
        paths=(cpp/moq)
        if [[ -z $ffi_dir ]]; then
            rustc -vV
            paths+=(rs .cargo Cargo.toml Cargo.lock)
        elif [[ -f rs/moq-ffi/uniffi.toml ]]; then
            paths+=(rs/moq-ffi/uniffi.toml)
        fi
        # An unpacked source tree may itself be inside another checkout.
        if [[ -e .git ]]; then
            git rev-parse HEAD
            git diff --binary --no-ext-diff --no-textconv HEAD -- "${paths[@]}"
            git ls-files -z --others --exclude-standard -- "${paths[@]}" | xargs -0 -r sha256sum
        else
            find -L "${paths[@]}" -type f -print0 | sort -z | xargs -0 -r sha256sum
        fi
    )
    if [[ -n $ffi_dir ]]; then
        printf 'prebuilt\0'
        (
            cd "$ffi_dir"
            find -L . -type f -print0 | sort -z | xargs -0 -r sha256sum
        )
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

ffi_dir=$(resolve_ffi_dir)
digest=$(fingerprint "$MOQ_LOCAL" "$ffi_dir" | sha256sum)
key=${digest%% *}
cache="${XDG_CACHE_HOME:-$HOME/.cache}/obs-moq/moq-cpp/$key"
mkdir -p "$cache"
build="$cache/build"
prefix="$cache/prefix"
stamp="$cache/stamp"
(
    flock -x 9
    if [[ -f "$prefix/lib/pkgconfig/moq-cpp.pc" && -f "$stamp" && $(<"$stamp") == "$key" ]]; then
        touch "$stamp" "$cache"
        exit 0
    fi
    rm -rf "$stamp" "$prefix" "$build"

    cmake --fresh -S "$MOQ_LOCAL/cpp/moq" -B "$build" \
        -C "$repo_root/plugin/cmake/moq-inputs.cmake" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_LIBDIR=lib
    cmake --build "$build" --config Release

    cmake --install "$build" --config Release --prefix "$prefix"
    rm -rf "$build"
    # The lock protects this cache entry, not the developer's checkout.
    built=$(fingerprint "$MOQ_LOCAL" "$ffi_dir" | sha256sum)
    if [[ $built != "$digest" ]]; then
        echo "moq-cpp inputs changed during the build, discarding the result" >&2
        rm -rf "$prefix"
        exit 1
    fi
    printf '%s\n' "$key" >"$stamp"
    touch "$cache"

    # Keep a few recently used prefixes for quick switches between checkouts. A
    # lock held by another build and a stamp touched in the last day are retained
    # even when they fall outside the cap. Only generated payloads are removed so
    # the per-entry lock remains available to future callers.
    prune_entry() {
        local entry=$1 lock_fd
        exec {lock_fd}>"$entry/lock"
        if ! flock -n "$lock_fd"; then
            exec {lock_fd}>&-
            return
        fi
        # Remove the stamp first while holding the lock. A concurrent caller
        # then rebuilds instead of receiving a prefix being deleted below.
        if [[ -f "$entry/stamp" ]] && find "$entry/stamp" -mmin -1440 -print -quit | grep -q .; then
            flock -u "$lock_fd"
            exec {lock_fd}>&-
            return
        fi
        rm -f "$entry/stamp"
        rm -rf "$entry/build" "$entry/prefix"
        flock -u "$lock_fd"
        exec {lock_fd}>&-
    }

    # Rank valid prefixes by their stamp, so pruned directories do not consume
    # the cap. Stampless leftovers from interrupted builds are cleaned separately.
    mapfile -t entries < <(find "$cache_root" -mindepth 2 -maxdepth 2 -type f -name stamp -printf '%T@ %h\n' |
        sort -rn | cut -d' ' -f2-)
    index=0
    for entry in "${entries[@]}"; do
        index=$((index + 1))
        if ((index > 3)); then
            prune_entry "$entry"
        fi
    done
    while IFS= read -r entry; do
        prune_entry "$entry"
    done < <(find "$cache_root" -mindepth 1 -maxdepth 1 -type d ! -exec test -f '{}/stamp' \; -print)
) 9>"$cache/lock" >&2
echo "$prefix"
