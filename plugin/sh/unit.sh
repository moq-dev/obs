#!/usr/bin/env bash
# Compile and run the unit tests: plugin/sh/unit.sh [plain|tsan]
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."
mode=${1:-plain}
flags=(-std=c++17 -g -O0 -pthread -Werror)
case "$mode" in
    plain) ;;
    tsan) flags+=(-fsanitize=thread) ;;
    *)
        echo "expected plain or tsan" >&2
        exit 2
        ;;
esac

source "$here/jobs.sh"
init_jobs UNIT_JOBS
cxx="${CXX:-c++}"
if ! command -v "$cxx" >/dev/null; then
    echo "no C++ compiler at '$cxx'" >&2
    exit 1
fi
moq_prefix=$("$here/moq.sh")
includes_raw=$(MOQ_PREFIX="$moq_prefix" "$here/includes.sh")
includes=()
while IFS= read -r flag; do includes+=("$flag"); done <<<"$includes_raw"
moq_pc="$moq_prefix/lib/pkgconfig/moq-cpp.pc"
libs=$(pkg-config --libs "$moq_pc")
read -ra moq_libs <<<"$libs"
# Only moq.sh's pinned fast path returns the store prefix. Keep local builds
# static, as well as TSan (symbol suppressions) and macOS (dylib install name).
platform=$(uname -s)
if [[ $platform == Linux && $mode == plain && $moq_prefix == "${MOQ_CPP_PREFIX:-}" &&
    -f "${MOQ_FFI_DIR:-}/lib/libmoq_ffi.so" ]]; then
    moq_libs=("${moq_libs[@]/#-lmoq_ffi/$MOQ_FFI_DIR/lib/libmoq_ffi.so}" "-Wl,-rpath,$MOQ_FFI_DIR/lib")
fi

run_binary() {
    local name=$1
    shift
    TSAN_OPTIONS="halt_on_error=1 suppressions=$PWD/test/tsan.supp" "$out/$name-test" "$@"
}

run_test() {
    local name=$1
    shift
    "$cxx" "${flags[@]}" "${includes[@]}" -o "$out/$name-test" "test/$name-test.cpp" "$@"
    if [[ $name != moq-output && $name != moq-source ]]; then run_binary "$name"; fi
}

standalone=(moq-unit)
linked=(moq-output moq-source moq-audio-encoder moq-ffi-bytes obs-moq)
if [[ $platform == Darwin ]]; then
    start_job moq-video-mac run_test moq-video-mac -fobjc-arc src/moq-video-mac.mm \
        -framework CoreVideo -framework CoreImage -framework CoreFoundation -framework CoreGraphics -framework Metal -framework Foundation
fi

# Check compiler identity too: the shell sets CXX to g++ or clang++, aliases of c++.
if [[ $mode == plain && $moq_prefix == "${MOQ_CPP_PREFIX:-}" && -f "${MOQ_CPP_UNIT_OBJ:-}" &&
    -n "${MOQ_CPP_CXX:-}" && $(command -v "$cxx") -ef "$MOQ_CPP_CXX" ]]; then
    obj=$MOQ_CPP_UNIT_OBJ
    ready=true
else
    obj="$out/moq.o"
    ready=false
    moq_sources=$(pkg-config --variable=sources "$moq_pc")
    if ((${#running[@]} >= limit)); then wait_job; fi
    start_job moq.o "$cxx" "${flags[@]}" "${includes[@]}" -c "$moq_sources" -o "$obj"
fi

# Start the expensive linked tests as soon as their object is available.
i=0
j=0
groups=()
k=0
while true; do
    while ((${#running[@]} < limit)); do
        if $ready && ((i < ${#linked[@]})); then
            name=${linked[i++]}
            sources=()
            if [[ $name != moq-source && $name != moq-ffi-bytes ]]; then sources+=("src/$name.cpp"); fi
            start_job "$name" run_test "$name" "${sources[@]}" "$obj" "${moq_libs[@]}"
        elif ((j < ${#standalone[@]})); then
            name=${standalone[j++]}
            start_job "$name" run_test "$name"
        elif ((k < ${#groups[@]})); then
            job=${groups[k++]}
            start_job "$job" run_binary "${job%:*}" "${job#*:}"
        else
            break
        fi
    done
    ((${#running[@]})) || break
    wait_job
    case "$finished" in
        moq.o) ready=true ;;
        moq-source | moq-output)
            # A process per group isolates OBS globals. Use the same slots as
            # compiles, only after the binary was successfully linked.
            tests=$(run_binary "$finished" --list)
            [[ -n $tests ]] || exit 1
            while IFS= read -r group; do groups+=("$finished:$group"); done <<<"$tests"
            ;;
    esac
done
# The OBS shell provides real libobs settings and the Qt offscreen platform.
if [[ ${2:-} == dock && $status == 0 ]]; then
    moc="$(pkg-config --variable=libexecdir Qt6Core)/moc"
    "$moc" src/moq-dock.h -o "$out/moc-dock.cpp"
    "$moc" test/moq-dock-window.h -o "$out/moc-window.cpp"
    # shellcheck disable=SC2046
    QT_QPA_PLATFORM=offscreen run_test moq-dock -DMOQ_FRONTEND_API src/moq-{dock,service}.cpp "$out/moc-dock.cpp" "$out/moc-window.cpp" \
        "$obj" "${moq_libs[@]}" $(pkg-config --cflags --libs Qt6Widgets) $(pkg-config --libs libobs)
fi
exit "$status"
