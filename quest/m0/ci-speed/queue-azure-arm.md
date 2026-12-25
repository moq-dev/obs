# [XS] Move Queue / Check from azure-x64 to azure-arm

## Goal

Eliminate the 3–16 minute `azure-x64` (`public`) queue wait on `Queue / Check` (observed 30-day median 342s, max 981s vs 2s max on `azure-arm`) by routing `.github/workflows/queue-build.yml` to `[self-hosted, public-linux-arm64]`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Move `Queue / Check` from `azure-x64` (`[self-hosted, Linux, X64, public]`) to `azure-arm` (`[self-hosted, public-linux-arm64]`) once `nix-cache.yml` publishes `aarch64-linux` closures and `kixel-ai/dotfiles` admits `obs` on `public-linux-arm64` (rejected: staying on `azure-x64`).

Steps:
- Verify that `nix-cache.yml` has completed at least one successful `ubuntu-24.04-arm` run on `main` (`gh api "repos/moq-dev/obs/actions/workflows/nix-cache.yml/runs?branch=main&status=success&per_page=1"`).
- Update `.github/workflows/queue-build.yml` `runs-on` from `[self-hosted, Linux, X64, public]` to `[self-hosted, public-linux-arm64]` (labels only, matching `moq-dev/moq/.github/workflows/queue-build.yml`; never `group:`). Keep job ID `check`, display name `Check`, and `permissions: contents: read` unchanged.
- Validate with `actionlint`, `zizmor --offline .github`, and `just ci`.
- Once merged, confirm the next `Queue / Check` run executes on an `azure-arm` runner and post a follow-up comment on [kixel-ai/dotfiles#1449](https://github.com/kixel-ai/dotfiles/issues/1449) so the legacy `public.moq-dev` allowlist entry for `obs` can be retired.
- Coverage note: after cutover, `Queue / Check` runs on `aarch64-linux`, while `nix-cache.yml` (`ubuntu-latest`) continues realizing `x86_64-linux` closures (including `moq-cpp-prefix` and `moq-cpp-unit-obj`) and upcoming `release.yml` dry-runs ([Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md)) will cover `x86_64-linux` end-to-end builds.

Public API: none. Wire: none.

## Required

- [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md) - adds `ubuntu-24.04-arm` to `nix-cache.yml` so `aarch64-linux` closures are cached on `nix.kixel.quest` before cutover

## Waiting

- kixel-ai/dotfiles: admit `obs/.github/workflows/queue-build.yml@refs/heads/main` in `public-linux-arm64.moq-dev` (`nixos/modules/ci-public-workflows.nix`) and reconcile the `moq-dev` `public-linux-arm64` GitHub runner group per [kixel-ai/dotfiles#1449](https://github.com/kixel-ai/dotfiles/issues/1449) (verify: `gh api repos/kixel-ai/dotfiles/contents/nixos/modules/ci-public-workflows.nix --jq '.content' | base64 -d | grep -A5 'public-linux-arm64.moq-dev' | grep -q 'obs/.github/workflows/queue-build.yml'` and issue `#1449` closed)
