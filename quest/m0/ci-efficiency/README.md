# Cut CI, build, and worktree resource waste

## Goal

Reduce CPU, RAM, and per-worktree disk overhead across `plugin/`, `ingest/`, `js/`, Nix development shells, and release CI so more agents can work and run merge gates concurrently on shared hosts without hitting `quest admit`/`quest gate` CPU or memory floors or bloating worktrees.

## Plan

Scoped from the 2026-12-28 resource-waste and concurrency audit (`quest-plan/resource-efficiency-and-concurrency`). Every child quest lands independently in parallel with no cross-quest blockers.

- Deferred or dropped from this sweep:
  - Moving `tokio`'s `test-util` feature from `[dev-dependencies]` into production `[dependencies]` (rejected: shipping test-only code in production `moq-ingest` binaries is not worth avoiding rare local `just ingest` vs. `just ci` rebuilds).
  - Changing `MBX_SHARED_INCREMENTAL: "false"` in `.github/workflows/queue-build.yml` (deliberate CI hygiene replacing `CARGO_INCREMENTAL=0`).
  - Publishing `aarch64-darwin` closures from `.github/workflows/nix-cache.yml` (lives in upstream `kixel-ai/quest`'s reusable workflow).
  - Retiring `browser-source/` (already tracked in `/quest/m1/browser-source-cef-benchmark.md`).
  - Restoring mutable `actions/cache` artifacts into tag-triggered release builds (rejected: cache-poisoning supply-chain risk matching `release-js.yml`'s `no-cache` posture and `zizmor` policy).
  - Scoping `quest-check` to `quest/` and `quest.toml` (rejected: `quest check` also validates `.agents/`, `.claude/`, `AGENTS.md`, `flake.nix`, and repo file links, and takes only ~0.2 s).
