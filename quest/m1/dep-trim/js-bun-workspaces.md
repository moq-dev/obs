# [XS] Deduplicate Bun workspace devDependencies, add browser-source to Dependabot, and sync @moq/* 0.22.1

## Goal

Workspace children `js/package.json` and `ingest/demo/package.json` inherit `@types/bun` and `typescript` from root `package.json`, `.github/dependabot.yml` monitors `browser-source/bun.lock`, and `@moq/{clock,signals,watch}` plus `@types/bun` are synced to current compatible releases (`0.22.1` and `1.5.0`) across both lockfiles while intentionally keeping `typescript` pinned at `7.0.2`.

Non-goals: adding `browser-source/` to root `package.json` `workspaces` (`AGENTS.md` requires keeping it isolated from `@moq/obs`), or bumping `typescript` to `7.1.x` (held at `7.0.2` to match `flake.nix` and upstream `moq`'s DOM-lib hold on `7.1.x`).

## Plan

- **Deduplicate workspace `devDependencies` (`js/package.json`, `ingest/demo/package.json`, `package.json`).**
  - Remove duplicated `@types/bun` and `typescript` from `js/package.json` and `ingest/demo/package.json` (both are workspace members of root `package.json`, which already declares them; keep `publint` in `js/package.json` and keep standalone `browser-source/package.json` self-contained).
- **Add `browser-source` to `.github/dependabot.yml`.**
  - Add a `bun` update entry for `directory: /browser-source` with the same weekly schedule, 7-day cooldown, and `bun` group so `browser-source/bun.lock` receives updates alongside root `bun.lock`.
- **Align `@moq/*` and `@types/bun` pins (`package.json`, `js/package.json`, `ingest/demo/package.json`, `browser-source/package.json`, `bun.lock`, `browser-source/bun.lock`).**
  - Bump `@moq/clock`, `@moq/signals`, and `@moq/watch` to `^0.22.1` (replacing the exact `"0.22.0"` pin in `ingest/demo/package.json` and aligning with transitive `@moq/{net,json}@0.22.1` already in both lockfiles).
  - Bump `@types/bun` to `^1.5.0` in root `package.json` and `browser-source/package.json`; keep `typescript` at `"7.0.2"`.
  - Regenerate `bun.lock` and `browser-source/bun.lock` with `bun install`.
- **Validation.**
  - Run `just ci` (`ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`, `browser-source`, `actionlint`).

Public API: widens `@moq/obs` dependency ranges `@moq/clock` and `@moq/signals` from `^0.22.0` to `^0.22.1`. Wire: none.

## Related

- [Diff-scope queue builds, cache task/Nix shells, and drop Nix from release-js](/quest/m0/ci-speed/queue-and-nix-cache.md) - also edits root `package.json` (`packageManager`)
