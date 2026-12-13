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

# Run the merge gate (matches .githooks/pre-push's recipe check).
[positional-arguments]
ci *args:
    @just gate "$@"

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

# Compare both active legs locally (nix develop .#demo).
demo:
    bun install --frozen-lockfile
    cargo build --locked -p moq-ingest
    bun ingest/demo/server.ts "$(cargo metadata --no-deps --format-version 1 | bun -e 'console.log((await Bun.stdin.json()).target_directory)')/debug/moq-ingest"
