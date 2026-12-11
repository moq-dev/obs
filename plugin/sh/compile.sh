#!/usr/bin/env bash
# Type-check every plugin source and unit test, without linking the plugin or an
# obs-deps download.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."

cxx="${CXX:-c++}"
if ! command -v "$cxx" >/dev/null; then
    echo "no C++ compiler at '$cxx'" >&2
    exit 1
fi
for pkgs in "Qt6Widgets Qt6Gui Qt6Core" "libavcodec libavutil libswscale libswresample"; do
    # shellcheck disable=SC2086
    if ! pkg-config --exists $pkgs; then
        echo "missing headers for: $pkgs" >&2
        echo "run inside 'nix develop', which supplies Qt6 and ffmpeg on every platform" >&2
        exit 1
    fi
done

limit=${CHECK_JOBS:-3}
if [[ ! "$limit" =~ ^[1-9][0-9]*$ ]]; then
    echo "error: CHECK_JOBS must be a positive integer, not '$limit'" >&2
    exit 2
fi

includes_raw=$("$here/includes.sh")
includes=()
while IFS= read -r flag; do includes+=("$flag"); done <<<"$includes_raw"

qt=$(pkg-config --cflags Qt6Widgets Qt6Gui Qt6Core)
ffmpeg=$(pkg-config --cflags libavcodec libavutil libswscale libswresample)

logs=$(mktemp -d)
declare -A running=()
trap 'for pid in "${!running[@]}"; do kill -TERM -- "-$pid" 2>/dev/null || true; done; wait; rm -rf "$logs"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

sources=(src/*.cpp test/*.cpp)
next=0
status=0
while true; do
    while ((next < ${#sources[@]} && ${#running[@]} < limit)); do
        set -m
        # shellcheck disable=SC2086
        (
            "$cxx" -std=c++17 -fsyntax-only -Werror -Wno-unused-command-line-argument \
                "${includes[@]}" $qt $ffmpeg \
                -DMOQ_FRONTEND_API -DMOQ_FRONTEND_ENABLED -DMOQ_VERSION_STRING='"0.0.0"' "${sources[next]}"
            exit
        ) </dev/null >"$logs/$next" 2>&1 &
        set +m
        running[$!]=$next
        next=$((next + 1))
    done
    ((${#running[@]})) || break

    result=0
    wait -n -p pid "${!running[@]}" || result=$?
    index=${running[$pid]}
    unset "running[$pid]"
    cat "$logs/$index" >&2
    if ((result)); then
        echo "error: ${sources[index]} failed with status $result" >&2
        status=1
    fi
done
exit $status
