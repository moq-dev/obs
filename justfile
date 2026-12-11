set shell := ["bash", "-euo", "pipefail", "-c"]

# OBS Studio C++ plugin recipes (`just plugin ...`).
mod plugin 'plugin'

# List available recipes.
default:
    @just --list

# Run the merge gate (defaults to --all before origin/main exists).
[positional-arguments]
gate *args:
    #!/usr/bin/env bash
    set -euo pipefail
    if (($# == 0)) && ! git rev-parse --verify origin/main >/dev/null 2>&1; then
        exec quest test --tier gate --all
    fi
    exec quest test --tier gate "$@"

# Alias for the merge gate.
alias ci := gate

# Run formatting, lint, and static checks.
[positional-arguments]
check *args:
    @just gate "$@"

# Run tests.
[positional-arguments]
test *args:
    @just gate "$@"

# Run moq-ingest from the development checkout.
ingest *args:
    cargo run --locked -p moq-ingest -- {{ args }}

# Apply formatters.
fix:
    quest fmt
    plugin/sh/fix.sh
