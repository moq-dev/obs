# [S] Add @moq/obs npm packaging and release workflow

## Goal

`js/` packages `@moq/obs` cleanly into `dist/` (passing `publint` and `npm pack --dry-run`) and `.github/workflows/release-js.yml` publishes `@moq/obs` to npm with OIDC provenance on `js-v*` tags (with `workflow_dispatch` dry-runs and no `pull_request` trigger), decoupled from the blocked `moq-cpp` plugin release workflow and without maintaining a separate TypeDoc API-diff pipeline.

## Plan

Decided 2026-12-11 (maintainer, `/quest-import` on [#61](https://github.com/moq-dev/obs/issues/61)): ✅ standalone `@moq/obs` release on `js-v*` tags with npm OIDC trusted publishing and no TypeDoc API-diff pipeline (rejected: bundling `@moq/obs` inside [plugin-cpp-release-archive](/quest/m1/plugin-cpp-release-archive.md), porting `moq-dev/moq`'s TypeDoc API-diff renderer for one small package).

- Update `js/package.json` for publishing: add `publishConfig` (`access: "public"`, `provenance: true`), `files` / `dist/` `exports` (or a small build packaging script modeled on `moq-dev/moq`'s `js/common/package.ts` + `release.ts` that rewrites `dist/package.json`, copies `README.md`, runs `publint`, and skips publishing if the version is already on npm).
- Remove the unmaintained `js/api/index.api.md` report (copied from `moq-dev/moq` without a generator here) and drop the `js/api/` entry from `RISK.md`.
- Add `.github/workflows/release-js.yml` triggered on `js-v*` tag pushes and `workflow_dispatch` dry-runs (never on `pull_request`), with `permissions: { contents: read, id-token: write }`, pinned action SHAs, `environment: npm` on real tag publishes only, and `DRY_RUN=true` (`npm pack --dry-run`) on `workflow_dispatch`.
- Verify `bun run --cwd js build`, `publint`, `npm pack --dry-run`, `actionlint`, and `zizmor --offline .github` under `just ci`.

Public API: none (restores publishing of the existing `@moq/obs` package surface). Wire: none.

## Related

- [Configure npm trusted publisher for @moq/obs](/quest/m1/js-trusted-publisher.md) - points npmjs.com OIDC trusted publishing at `release-js.yml` and closes `#61`
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - owns plugin and `moq-ingest` releases separately
