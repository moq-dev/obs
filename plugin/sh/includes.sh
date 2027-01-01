#!/usr/bin/env bash
# Print the -I flags for libobs and the moq C++ package, shared by compile.sh
# and unit.sh.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$here/.."

obs_include=""
obs_candidates=("${OBS_INCLUDE_DIR:-}")
simde_candidates=()
if [ -n "${OBS_DEPS_DIR:-}" ]; then
    digest=$(cmake -E sha256sum buildspec.json)
    shared="$OBS_DEPS_DIR/${digest%% *}"
    obs_candidates+=("$shared/Frameworks/libobs.framework/Versions/A/Headers" "$shared"/obs-studio-*/libobs)
    simde_candidates+=("$shared"/obs-deps-*/include)
fi
obs_candidates+=(.deps/Frameworks/libobs.framework/Versions/A/Headers .deps/obs-studio-*/libobs)
for candidate in "${obs_candidates[@]}"; do
    if [ -n "$candidate" ] && [ -f "$candidate/obs.h" ]; then
        obs_include="$candidate"
        break
    fi
done
if [ -z "$obs_include" ] && command -v pkg-config >/dev/null && pkg-config --exists libobs; then
    obs_include=$(pkg-config --variable=includedir libobs)/obs
fi
if [ -z "$obs_include" ]; then
    echo "libobs headers not found; run inside 'nix develop' (or set OBS_INCLUDE_DIR)" >&2
    exit 1
fi

simde_include=""
if command -v pkg-config >/dev/null && pkg-config --exists simde; then
    simde_include=$(pkg-config --variable=includedir simde)
else
    simde_candidates+=(.deps/obs-deps-*/include)
    for candidate in "${simde_candidates[@]}"; do
        if [ -f "$candidate/simde/x86/sse2.h" ]; then
            simde_include="$candidate"
            break
        fi
    done
fi
if [ -z "$simde_include" ]; then
    echo "simde headers not found; run inside 'nix develop', which supplies them" >&2
    exit 1
fi

moq_prefix=${OBS_MOQ_PREFIX:-$("$here/moq.sh")}
moq_include="$moq_prefix/include"

printf -- '-I%s\n' src "$obs_include" "$simde_include" "$moq_include"
