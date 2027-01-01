#!/usr/bin/env bash
# Check plugin sources and the tests outside unit.sh's portable plain suite.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."

cxx="${CXX:-c++}"
if ! command -v "$cxx" >/dev/null; then
    echo "no C++ compiler at '$cxx'" >&2
    exit 1
fi
for pkgs in "Qt6Widgets Qt6Gui Qt6Core"; do
    # shellcheck disable=SC2086
    if ! pkg-config --exists $pkgs; then
        echo "missing headers for: $pkgs" >&2
        echo "run inside 'nix develop', which supplies Qt6 on every platform" >&2
        exit 1
    fi
done

source "$here/jobs.sh"
init_jobs CHECK_JOBS

includes_raw=$("$here/includes.sh")
includes=()
while IFS= read -r flag; do includes+=("$flag"); done <<<"$includes_raw"

qt=$(pkg-config --cflags Qt6Widgets Qt6Gui Qt6Core)

check_source() {
    local source=$1 name=$1
    shift
    if (($#)); then name="$source $*"; fi
    if ((${#running[@]} >= limit)); then wait_job; fi
    # shellcheck disable=SC2086
    start_job "$name" "$cxx" -std=c++17 -fsyntax-only -Werror -Wno-unused-command-line-argument \
        "${includes[@]}" $qt \
        -DMOQ_FRONTEND_API -DMOQ_FRONTEND_ENABLED -DMOQ_VERSION_STRING='"0.0.0"' "$@" "$source"
}

for source in src/*.cpp test/moq-dock-test.cpp test/moq-video-mac-test.cpp; do
    check_source "$source"
done
# The macOS renderer's half of the source, which the build enables only on Apple.
check_source src/moq-source.cpp -DMOQ_OBS_GRAPHICS
while ((${#running[@]})); do wait_job; done
exit "$status"
