# [S] Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js

## Goal

Cut `Queue / Check` wall time by 3x–10x on diff-scoped and warm-cache candidates (where 48% of commits skip `plugin/`, 55% skip `ingest/`, and 31% touch only docs/quests/workflows), publish `aarch64-linux` Nix closures alongside `x86_64-linux` without a redundant `nix develop` step, and cut `@moq/obs` `release-js.yml` runs from ~100–130s to ~15–25s by dropping Nix on `ubuntu-latest`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Keep `Queue / Check` read-only (`permissions: contents: read`, honoring `kixel-ai/dotfiles`'s `kixel-queue-everywhere`) + enable `task_cache = "public"` in `quest.toml` for anonymous remote reads (rejected: granting `id-token: write` on `Queue / Check`; skipping `task_cache`).
- ✅ Publish `aarch64-linux` closures from `nix-cache.yml` (`ubuntu-24.04-arm`) ahead of moving `Queue / Check` onto `azure-arm` (rejected: staying on `azure-x64` without `aarch64-linux` cache publishing).
- ✅ Drop Nix in `release-js.yml` and use pinned `oven-sh/setup-bun` + preinstalled `ubuntu-latest` Node/npm (rejected: lean `devShells.js-release` Nix shell; keeping full `nix develop`).

Steps:

1. **Diff-scope `.github/workflows/queue-build.yml`, preserve warm caches, and avoid entering `devShells.default` unnecessarily.**
   - Keep `permissions: contents: read`, job ID `check`, display name `Check` (required check context `Queue / Check` in ruleset `29581271`), and the existing repository/event/ref guards intact.
   - Set `fetch-depth: 0` and `clean: false` on `actions/checkout` (keeping `persist-credentials: false`), then run selective cleanup (`git clean -ffdx -e /target -e node_modules -e /browser-source/node_modules && rm -rf target/doc`, matching `moq-dev/moq/.github/workflows/queue-build.yml`) so persistent runner `target/` (~50s → ~1.5s on unchanged Rust, eliminating 660–995 MiB cold `mbx` uploads per run) and `node_modules` survive across queue candidates while stale outputs and `.tmp/` are cleared.
   - Add a `Resolve base` step that ensures `refs/remotes/origin/main` exists (`git rev-parse --quiet --verify refs/remotes/origin/main >/dev/null || git fetch --no-tags origin +refs/heads/main:refs/remotes/origin/main`), computes `base=$(git merge-base refs/remotes/origin/main HEAD)`, validates a 40-hex SHA, and exports `BASE` to `$GITHUB_ENV` (preventing `justfile:15`'s silent `--all` fallback).
   - Set `MBX_SHARED_INCREMENTAL: "false"` (unrecorded by Quest task-cache digests) and drop `CARGO_INCREMENTAL: 0` (matching `moq` and `kodecs`, which rely on `mbx` + persistent `target/`, and preventing `CARGO_INCREMENTAL` from splitting task-cache digests between CI and local hosts; verify with `quest test --explain-key rust-test`).
   - Replace `nix develop --command just ci --all` with `exec quest test --tier gate --base "$BASE" --fail-fast` using the self-hosted runner's host `quest` binary so `quest test` evaluates/reuses ONLY the `dev_shell`s needed by affected tasks instead of realizing `devShells.default` on docs-only, JS-only, or Rust-only candidates.

2. **Enable `task_cache`, `ci = false`, per-language `dev_shell`s, and `phase = "fast"` (`quest.toml`, `flake.nix`).**
   - In `flake.nix`:
     - Add `devShells.js-pack = pkgs.mkShell { inputsFrom = [ self.devShells.${system}.js ]; packages = [ pkgs.nodejs ]; };` (since `js/release.sh` invokes `node` and `npm`), isolating `ts-pack` from `devShells.default`'s Rust/Qt6/FFmpeg/OBS inputs.
     - Add `devShells.format = pkgs.mkShell { inputsFrom = [ self.devShells.${system}.lint self.devShells.${system}.js self.devShells.${system}.rust ]; };` (or a minimal shell carrying `nixfmt`, `shfmt`, `taplo`, `biome`, and `rustfmt`/`cargo`) so `[tests.format]` (which has no `paths` and runs on every commit) never forces docs-only, JS-only, or Rust-only candidates to realize `devShells.default`'s Qt6/FFmpeg/OBS/`moq-cpp` closure.
   - In `quest.toml` `[repo]`:
     - Set `task_cache = "public"` (anonymous reads from `kixel.quest` without granting OIDC write tokens to `Queue / Check`).
     - Set `ci = false` so local and CI passes share identical digests, and prefix `bun` test commands with `CI=true` inside the `run` scripts of `ts-test` (`CI=true bun run --cwd js test`) and `browser-source` (`CI=true bun run test`) — `quest` disallows naming `CI` in `environment` when `ci = false`, and setting `CI=true` in `run` keeps `bun test` strict against stray `test.only` and accidental snapshot writes on both local hosts and CI while sharing one cache digest.
     - Expand `cache = ["devShells.default", "devShells.lint", "devShells.format", "devShells.rust", "devShells.js", "devShells.js-pack"]` (preserving `"devShells.plugin"` and `"devShells.plugin-lint"` if `plugin-cpp-parallel.md` lands first).
   - Assign narrow `dev_shell`s on tasks and setup steps:
     - `dev_shell = "lint"` on `quest-check` and `actionlint`.
     - `dev_shell = "format"` on `format`.
     - `dev_shell = "rust"` on `rust-clippy`, `rust-test`, and `rust-lint`.
     - `dev_shell = "js"` on `[setup.bun-install]`, `ts-biome`, `ts-tsc`, `ts-test`, and `browser-source`.
     - `dev_shell = "js-pack"` on `ts-pack`.
     - Leave `plugin-*` on `default` unless `devShells.plugin` / `devShells.plugin-lint` from `plugin-cpp-parallel.md` are already present (if present, keep `dev_shell = "plugin-lint"` on `plugin-check` and `dev_shell = "plugin"` on `plugin-compile` / `plugin-unit`).
   - Mark `phase = "fast"` on `format`, `quest-check`, `actionlint`, `ts-biome`, `ts-tsc`, `ts-test`, `rust-lint`, and `plugin-check` so `--fail-fast` aborts quickly on lint/type/unit failures.
   - Remove raw `"flake.nix"` from `ts-pack`'s `paths` (covered by `devShells.js-pack`'s derivation) and add `exclude = ["plugin/**/*.md"]` on `plugin-check`, `plugin-compile`, and `plugin-unit`.

3. **Drop redundant `nix develop` and add `ubuntu-24.04-arm` matrix in `.github/workflows/nix-cache.yml`.**
   - Change `run: nix develop --command quest cache push` (`nix-cache.yml:49`) to `run: quest cache push` (the preceding step already installs locked `quest` onto `$GITHUB_PATH`, and `quest cache push` itself builds every output in `[repo] cache`).
   - Add `strategy.fail-fast: false` and `matrix.runner: [ubuntu-latest, ubuntu-24.04-arm]` (`runs-on: ${{ matrix.runner }}`) so both `x86_64-linux` and `aarch64-linux` closures publish to `nix.kixel.quest`.

4. **Drop Nix from `.github/workflows/release-js.yml` and pin Bun (`package.json`).**
   - Add `"packageManager": "bun@1.4.4"` (matching the Bun version in the locked `flake.nix`, updating if bumped) to root `package.json`.
   - Remove `cachix/install-nix-action` and every `nix develop --command` prefix from `.github/workflows/release-js.yml`; add `oven-sh/setup-bun@0c5077e51419868618aeaa5fe8019c62421857d6 # v2.2.0` with `bun-version-file: package.json`, and run `bun install --frozen-lockfile` and `js/release.sh` directly using `ubuntu-latest`'s preinstalled Node/npm (checking that preinstalled `npm` meets npm OIDC trusted-publishing requirements `>= 11.5.1`, or upgrading `npm` explicitly if older).

5. **Validation.**
   - Run `actionlint`, `zizmor --offline .github`, `quest test --explain-key rust-test` and `quest test --explain-key ts-test` (confirming identical digests with `CI=true` vs `CI` unset), `nix eval .#devShells.aarch64-linux.js-pack.drvPath`, `nix eval .#devShells.aarch64-linux.format.drvPath`, and `just ci --all`.
   - After merge, verify `nix-cache.yml` succeeds on both `ubuntu-latest` and `ubuntu-24.04-arm` and run a `workflow_dispatch` dry-run of `release-js.yml`.

Public API: none. Wire: none.

## Related

- [Prebuild moq-cpp/moq.o in Nix and parallelize plugin C++ checks and tests](/quest/m0/ci-speed/plugin-cpp-parallel.md) - adds `devShells.plugin` and eliminates the `plugin-unit` bottleneck
- [Move Queue / Check from azure-x64 to azure-arm](/quest/m0/ci-speed/queue-azure-arm.md) - cuts queue wait from ~342–981s to ~2s once `aarch64-linux` closures publish
