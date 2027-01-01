#!/usr/bin/env bash
# Unit-test the plugin sources against stubbed libobs and the real
# moq-ffi, under ThreadSanitizer.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."

cxx="${OBS_MOQ_SANITIZER_CXX:-${CXX:-c++}}"
unsupported="'$cxx' cannot build and run -fsanitize=thread binaries. These tests need a
Clang or GCC whose ThreadSanitizer runtime works on this host: set OBS_MOQ_SANITIZER_CXX, or on Windows run
them from WSL, since neither MSVC nor Clang on Windows implements ThreadSanitizer.
They also run without the sanitizer as part of 'just plugin unit'."
if ! command -v "$cxx" >/dev/null; then
    echo "no C++ compiler at '$cxx'." >&2
    echo "$unsupported" >&2
    exit 1
fi

probe=$(mktemp -d)
trap 'rm -rf "$probe"' EXIT

if ! printf 'int main(){}\n' | "$cxx" -x c++ -fsanitize=thread -o "$probe/probe" - >/dev/null 2>&1 ||
    ! ("$probe/probe" >/dev/null 2>&1) 2>/dev/null; then
    echo "$unsupported" >&2
    exit 1
fi

"$here/unit.sh" tsan
