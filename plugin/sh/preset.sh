#!/usr/bin/env bash
# Detect the CMake preset for the current platform (or use the override).
set -euo pipefail

preset=${1:-}

if [[ -z "$preset" ]]; then
    case "$OSTYPE" in
        darwin*) preset=macos ;;
        linux-gnu*) preset=ubuntu-x86_64 ;;
        msys | cygwin) preset=windows-x64 ;;
        *)
            echo "Unknown platform: $OSTYPE" >&2
            exit 1
            ;;
    esac
fi
if [[ $preset == macos && (${IN_NIX_SHELL+x} || ${DEVELOPER_DIR:-} == /nix/store/* || ${CC:-} == /nix/store/*) ]]; then
    echo "Build the macOS plugin outside 'nix develop' with Xcode." >&2
    exit 1
fi
echo "$preset"
