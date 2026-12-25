# [XS] Adopt kixel-ai/quest reusable nix-cache-publish.yml workflow

## Goal

Replace `.github/workflows/nix-cache.yml`'s custom Nix/Quest checkout-and-build job with `kixel-ai/quest/.github/workflows/nix-cache-publish.yml` pinned to a release tag's commit SHA, publishing both `x86_64-linux` and `aarch64-linux` closures listed in `quest.toml` `[repo] cache` to `nix.kixel.quest` and confirming the first migrated run with `verify: true`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan` in [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md)):
- ✅ Publish both `x86_64-linux` and `aarch64-linux` closures (`ubuntu-24.04` and `ubuntu-24.04-arm`, matching `nix-cache-publish.yml`'s default `runners`) ahead of moving `Queue / Check` onto `azure-arm` (rejected: staying `x86_64-linux`-only).

Steps:

1. **Resolve the pinned `kixel-ai/quest` release commit.**
   - Look up the latest `kixel-ai/quest` release tag that includes [kixel-ai/quest#2582](https://github.com/kixel-ai/quest/pull/2582) (`12183fe09094daade7257d99a96b078cc99403f1`) and resolve its full 40-character commit SHA (`gh api repos/kixel-ai/quest/releases/latest --jq .tag_name` and `gh api repos/kixel-ai/quest/commits/<tag> --jq .sha`).

2. **Switch `.github/workflows/nix-cache.yml` to the reusable caller.**
   - Replace the custom `push` job (removing `actions/checkout`, `cachix/install-nix-action`, `jq` `flake.lock` parsing / `nix build` of `quest`, and `nix develop --command quest cache push`) with a `publish` job calling `kixel-ai/quest/.github/workflows/nix-cache-publish.yml@<40-char-sha> # <tag>` (caller docs in `kixel-ai/quest/docs/github-actions.md`).
   - Keep `name: nix-cache` (exact case — `.github/workflows/alert.yml` watches `workflows: [nix-cache]`).
   - Keep `on.push.branches: [main]` and all existing `paths:` (`flake.nix`, `flake.lock`, `quest.toml`, `rust-toolchain.toml`, `.github/workflows/nix-cache.yml`, plus any new shell input files added to `flake.nix`), the weekly `schedule` (`cron: "17 6 * * 1"`), and `concurrency` (`group: nix-cache-${{ github.ref }}`, `cancel-in-progress: false`).
   - Keep top-level `permissions: contents: read`, and on `publish` keep `if: github.ref == 'refs/heads/main'` and `permissions: { contents: read, id-token: write }`.
   - Omit `runners` (using the reusable workflow's `'["ubuntu-24.04", "ubuntu-24.04-arm"]'` default) and `submodules` (default `"false"`).
   - Add a `workflow_dispatch` boolean `verify` input (`default: false`) and pass `with: { verify: ${{ github.event_name == 'workflow_dispatch' && inputs.verify == true }} }` so fresh-store substitution verification runs on demand without a follow-up PR to disable `verify`.

3. **Validation and first-run verification.**
   - Run `actionlint`, `zizmor --offline .github`, and `just ci`.
   - After merge to `main`, trigger one manual run with `verify=true` (`gh workflow run nix-cache.yml --ref main -f verify=true`) and confirm both `ubuntu-24.04` (`x86_64-linux`) and `ubuntu-24.04-arm` (`aarch64-linux`) jobs publish cleanly and substitute every published output from `nix.kixel.quest` into a fresh store.

Coordination (non-blocking):
- If [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md) lands first, this quest replaces its custom matrix job with the reusable workflow while keeping both architectures published.
- If this quest lands first, its default `["ubuntu-24.04", "ubuntu-24.04-arm"]` publish already covers Step 3 of `queue-and-nix-cache.md`, so that quest can leave `.github/workflows/nix-cache.yml` unchanged.

Public API: none. Wire: none.

## Waiting

- kixel-ai/dotfiles: deploy the `packages/cache` Worker from `kixel-ai/quest` `main` with [kixel-ai/quest#2582](https://github.com/kixel-ai/quest/pull/2582) (tracked in [kixel-ai/dotfiles#1580](https://github.com/kixel-ai/dotfiles/issues/1580)) so `nix.kixel.quest` accepts `nix-cache-publish.yml`'s `job_workflow_ref` instead of returning HTTP 403. Check with `gh api repos/kixel-ai/dotfiles/issues/1580 --jq .state`.
- kixel-ai/quest: publish a release tag containing [kixel-ai/quest#2582](https://github.com/kixel-ai/quest/pull/2582) (newer than `v0.39.33`) so `.github/workflows/nix-cache.yml` can pin a release tag's full commit SHA. Check with `gh api repos/kixel-ai/quest/releases/latest --jq '{tag_name, target_commitish}'`.

## Closes

- [#112](https://github.com/moq-dev/obs/issues/112)

## Related

- [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md) - also edits `.github/workflows/nix-cache.yml` to add `ubuntu-24.04-arm` and drop redundant `nix develop`
- [Move Queue / Check from azure-x64 to azure-arm](/quest/m0/ci-speed/queue-azure-arm.md) - relies on `nix-cache.yml` publishing `aarch64-linux` closures to `nix.kixel.quest`
