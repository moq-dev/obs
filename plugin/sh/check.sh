#!/usr/bin/env bash
# Lint formatting and the OBS version pins.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."

# Reserve bare MOQ_* names for the CLI. CMake flags such as -DMOQ_FFI_DIR are fine.
awk '
    /^[[:space:]]*#/ { next }
    /(^|[^[:alnum:]_])MOQ_[[:alnum:]_]+/ {
        print "flake.nix:" NR ": use OBS_MOQ_* for dev shell variables: " $0
        exit 1
    }
' ../flake.nix >&2

check_xcode_guard() {
    local output
    if output=$(IN_NIX_SHELL=impure "$@" 2>&1) || [[ $output != "Build the macOS plugin outside 'nix develop' with Xcode." ]]; then
        echo "Expected the Xcode guard to reject $* inside nix develop, got: $output" >&2
        exit 1
    fi
}
check_xcode_guard sh/preset.sh macos
check_xcode_guard ./build.sh --target aarch64-apple-darwin

if grep -Fq '"MOQ_VERSION"' CMakePresets.json; then
    echo "CMakePresets.json must not pin MOQ_VERSION" >&2
    exit 1
fi
# The headers `just plugin compile` type-checks against are a second copy of
# the OBS version this spec downloads, so a bump here has to reach flake.nix
# or the two gates check different libobs.
spec_obs=$(jq -r '.dependencies["obs-studio"].version // ""' buildspec.json)
flake_obs=$(sed -n '/pname = "libobs-headers"/,/}/p' ../flake.nix | sed -n 's/.*version = "\([^"]*\)".*/\1/p')
if [ -z "$spec_obs" ] || [ -z "$flake_obs" ]; then
    echo "couldn't read the obs-studio version: '$spec_obs' from buildspec.json, '$flake_obs' from flake.nix" >&2
    exit 1
fi
if [ "$spec_obs" != "$flake_obs" ]; then
    echo "obs-studio is $spec_obs in buildspec.json but $flake_obs in flake.nix (libobs-headers)" >&2
    exit 1
fi
# @moq/obs names this version when a page finds the plugin missing on an older OBS.
js_obs=$(sed -n 's/^const PLUGIN_OBS = "\([^"]*\)";.*/\1/p' ../js/src/obs.ts)
if [ "$spec_obs" != "$js_obs" ]; then
    echo "obs-studio is $spec_obs in buildspec.json but '$js_obs' as PLUGIN_OBS in js/src/obs.ts" >&2
    exit 1
fi
if [ -z "${OBS_LINKED_VERSION:-}" ]; then
    if [ -n "${CI_STRICT:-}" ]; then
        echo "CI_STRICT is set but OBS_LINKED_VERSION is unset; run inside 'nix develop', which exports it" >&2
        exit 1
    fi
else
    spec_api=$(echo "$spec_obs" | cut -d. -f1,2)
    linked_api=$(echo "$OBS_LINKED_VERSION" | cut -d. -f1,2)
    if [ "$spec_api" != "$linked_api" ]; then
        echo "obs-studio is $spec_obs in buildspec.json but $OBS_LINKED_VERSION in nixpkgs, which is what 'just plugin ci' links" >&2
        echo "bump buildspec.json and flake.nix's libobs-headers to $OBS_LINKED_VERSION, or pin nixpkgs back" >&2
        exit 1
    fi
fi
if command -v cmake >/dev/null; then
    build_dir=$(mktemp -d)
    trap 'rm -rf "$build_dir"' EXIT
    if cmake -S . -B "$build_dir" -DMOQ_LOCAL= >"$build_dir/configure.log" 2>&1; then
        echo "CMake accepted a release build without MOQ_VERSION" >&2
        exit 1
    fi
    if ! grep -Fq "MOQ_VERSION is required when MOQ_LOCAL does not contain cpp/moq" "$build_dir/configure.log"; then
        cat "$build_dir/configure.log" >&2
        exit 1
    fi
    archive="$build_dir/moq-cpp-0.0.0-x86_64-unknown-linux-gnu.tar.gz"
    touch "$archive"
    for scenario in conflict missing mismatch; do
        args=("-DMOQ_ARCHIVE_FILE=$archive" -DMOQ_VERSION=0.0.0 -DMOQ_TARGET=x86_64-unknown-linux-gnu -DMOQ_ARCHIVE=tar.gz)
        case "$scenario" in
            conflict)
                args+=(-DMOQ_LOCAL=/tmp/fake-moq)
                expected="MOQ_ARCHIVE_FILE requires an empty MOQ_LOCAL"
                ;;
            missing)
                args+=(-DMOQ_LOCAL= "-DMOQ_ARCHIVE_FILE=$build_dir/missing.tar.gz")
                expected="moq-cpp archive not found"
                ;;
            mismatch)
                args+=(-DMOQ_LOCAL= -DMOQ_TARGET=aarch64-apple-darwin)
                expected="moq-cpp archive does not match"
                ;;
        esac
        if cmake -S . -B "$build_dir/$scenario" "${args[@]}" >"$build_dir/configure.log" 2>&1; then
            echo "CMake accepted invalid archive input: $scenario" >&2
            exit 1
        fi
        if ! grep -Fq "$expected" "$build_dir/configure.log"; then
            cat "$build_dir/configure.log" >&2
            exit 1
        fi
    done

    # Stop at a known error before OBS discovery. Check both cache entries,
    # including the empty value, after each change in the same build tree.
    pinned="$build_dir/pinned"
    checkout="$build_dir/checkout"
    ffi="$build_dir/prebuilt"
    cache="$build_dir/inputs/CMakeCache.txt"
    unset MOQ_LOCAL MOQ_FFI_DIR
    check_inputs() {
        local source=$1 package=$2 expected="MOQ_ARCHIVE_FILE requires an empty MOQ_LOCAL"
        shift 2
        if [[ -z $source ]]; then expected="moq-cpp archive not found"; fi
        if OBS_MOQ_LOCAL_PINNED="$pinned" OBS_MOQ_FFI_DIR_PINNED="$ffi" \
            cmake -S . -B "$build_dir/inputs" -DMOQ_ARCHIVE_FILE="$build_dir/missing.tar.gz" "$@" >"$build_dir/configure.log" 2>&1 ||
            ! grep -Fq "$expected" "$build_dir/configure.log" ||
            ! grep -Fxq "MOQ_LOCAL:PATH=$source" "$cache" ||
            ! grep -Fxq "MOQ_FFI_DIR:PATH=$package" "$cache"; then
            cat "$build_dir/configure.log" >&2
            echo "Expected MOQ_LOCAL='$source' and MOQ_FFI_DIR='$package'" >&2
            exit 1
        fi
    }
    check_inputs "$pinned" "$ffi"
    MOQ_LOCAL="$checkout" check_inputs "$checkout" ""
    MOQ_LOCAL="$checkout" MOQ_FFI_DIR="$ffi" check_inputs "$checkout" "$ffi"
    MOQ_LOCAL="$checkout" MOQ_FFI_DIR="$build_dir/custom" check_inputs "$checkout" "$build_dir/custom"
    MOQ_LOCAL= check_inputs "" ""
    MOQ_FFI_DIR= check_inputs "$pinned" ""
    check_inputs "$pinned" "$ffi"
    check_inputs "$checkout" "" -DMOQ_LOCAL="$checkout"
    check_inputs "$pinned" "$ffi" -DMOQ_LOCAL="$pinned"
    check_inputs "" "" -DMOQ_LOCAL=
    check_inputs "$pinned" "$ffi" -UMOQ_LOCAL
fi
if command -v clang-format >/dev/null; then
    git ls-files 'src/*.cpp' 'src/*.mm' 'src/*.h' 'test/*.cpp' 'test/*.h' | xargs -r clang-format --dry-run --Werror
fi
if command -v gersemi >/dev/null; then
    gersemi --check CMakeLists.txt cmake
fi
