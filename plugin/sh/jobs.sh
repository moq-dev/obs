#!/usr/bin/env bash
# Shared by compile.sh and unit.sh. Each worker owns a process group and a log.
init_jobs() {
    limit=${!1:-${QUEST_WORKERS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}}
    if [[ ! "$limit" =~ ^[1-9][0-9]*$ ]]; then
        echo "error: $1 must be a positive integer, not '$limit'" >&2
        exit 2
    fi
    out=$(mktemp -d)
    declare -gA running=()
    status=0
    trap 'for pid in "${!running[@]}"; do kill -TERM -- "-$pid" 2>/dev/null || true; done; wait; rm -rf "$out"' EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
}

start_job() {
    local name=$1
    shift
    set -m
    (
        "$@"
        exit
    ) </dev/null >"$out/${name##*/}.log" 2>&1 &
    running[$!]=$name
    set +m
}

wait_job() {
    local pid result=0
    wait -n -p pid "${!running[@]}" || result=$?
    finished=${running[$pid]}
    unset "running[$pid]"
    cat "$out/${finished##*/}.log" >&2
    if ((result)); then
        echo "error: $finished failed with status $result" >&2
        status=1
        finished=""
    fi
}
