#!/usr/bin/env bash
# Compile and run the unit tests: plugin/sh/unit.sh [plain|tsan]
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."
mode=${1:-plain}

cxx="${CXX:-c++}"
if ! command -v "$cxx" >/dev/null; then
    echo "no C++ compiler at '$cxx'" >&2
    exit 1
fi
if ! pkg-config --exists libavcodec libavutil libswscale; then
    echo "missing ffmpeg headers" >&2
    echo "run inside 'nix develop', which supplies ffmpeg on every platform" >&2
    exit 1
fi

includes_raw=$("$here/includes.sh")
includes=()
while IFS= read -r flag; do includes+=("$flag"); done <<<"$includes_raw"

ffmpeg=$(pkg-config --cflags libavcodec libavutil libswscale)

moq_prefix=$("$here/moq.sh")
moq_pc="$moq_prefix/lib/pkgconfig/moq-cpp.pc"
moq_sources=$(pkg-config --variable=sources "$moq_pc")
moq_libs=$(pkg-config --libs "$moq_pc")

flags=(-std=c++17 -g -O0 -pthread -Werror)
if [ "$mode" = "tsan" ]; then
    flags+=(-fsanitize=thread)
fi

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

"$cxx" "${flags[@]}" "${includes[@]}" -c "$moq_sources" -o "$out/moq.o"

for name in moq-audio-encoder moq-output moq-settings moq-source obs-moq; do
    sources=("test/$name-test.cpp")
    if [ "$name" != moq-source ]; then sources+=("src/$name.cpp"); fi
    # shellcheck disable=SC2086
    "$cxx" "${flags[@]}" "${includes[@]}" $ffmpeg \
        -o "$out/$name-test" "${sources[@]}" "$out/moq.o" $moq_libs
    TSAN_OPTIONS="halt_on_error=1 suppressions=$PWD/test/tsan.supp" "$out/$name-test"
done
for name in moq-quality-defaults moq-dock-stop moq-error moq-encoder-latency moq-encoder-rate moq-dial moq-spark moq-token-refusal; do
    "$cxx" "${flags[@]}" "${includes[@]}" \
        -o "$out/$name-test" "test/$name-test.cpp"
    TSAN_OPTIONS="halt_on_error=1 suppressions=$PWD/test/tsan.supp" "$out/$name-test"
done
