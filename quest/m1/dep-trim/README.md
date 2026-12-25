# Dependency trims and packaging hygiene

## Goal

Trim unused, duplicated, and bloated dependencies across `plugin/`, `ingest/` Docker/AWS packaging, and JS/Bun workspaces to reduce build times, container/closure sizes, and cross-platform drift without adding new dependencies or changing wire formats.

## Plan

Scoped from the 2026-12-25 dependency and upstream audit. Higher-priority pin bumps and Cargo trims live in `m0` ([Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md), [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md), and updated [Prebuild moq-cpp/moq.o in Nix and parallelize plugin C++ checks and tests](/quest/m0/ci-speed/plugin-cpp-parallel.md)); every child here lands independently in parallel.
