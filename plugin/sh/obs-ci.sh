#!/usr/bin/env bash
# Build the complete plugin against real OBS and Qt, then run the dock test.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT

# A module link normally permits unresolved symbols until OBS loads it.
cmake -S "$here/.." -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    ${QUEST_WORKERS:+-DCMAKE_AUTOGEN_PARALLEL="$QUEST_WORKERS"} \
    -DENABLE_FRONTEND_API=ON -DENABLE_QT=ON -DCMAKE_MODULE_LINKER_FLAGS=-Wl,-z,defs
cmake --build "$build" --target obs-moq ${QUEST_WORKERS:+--parallel "$QUEST_WORKERS"}
"$here/unit.sh" dock-only
