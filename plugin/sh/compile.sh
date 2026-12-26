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

source "$here/jobs.sh"
init_jobs CHECK_JOBS

includes_raw=$("$here/includes.sh")
includes=()
while IFS= read -r flag; do includes+=("$flag"); done <<<"$includes_raw"

qt=$(pkg-config --cflags Qt6Widgets Qt6Gui Qt6Core)
ffmpeg=$(pkg-config --cflags libavcodec libavutil libswscale libswresample)

for source in src/*.cpp test/*.cpp; do
    if ((${#running[@]} >= limit)); then wait_job; fi
    # shellcheck disable=SC2086
    start_job "$source" "$cxx" -std=c++17 -fsyntax-only -Werror -Wno-unused-command-line-argument \
        "${includes[@]}" $qt $ffmpeg \
        -DMOQ_FRONTEND_API -DMOQ_FRONTEND_ENABLED -DMOQ_VERSION_STRING='"0.0.0"' "$source"
done
while ((${#running[@]})); do wait_job; done
exit "$status"
