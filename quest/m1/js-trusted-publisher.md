# [XS] Configure npm trusted publisher for @moq/obs

## Goal

npm's OIDC trusted publisher for `@moq/obs` points at `moq-dev/obs`'s `.github/workflows/release-js.yml` (`npm` environment) instead of `moq-dev/moq`'s `release-js.yml`, and a `workflow_dispatch` dry-run plus the next `js-v*` tag publish succeeds with provenance.

## Plan

- Create the `npm` GitHub Environment on `moq-dev/obs` (restricted to `js-v*` tags) if it does not already exist.
- In npmjs.com package settings for `@moq/obs`, replace the `moq-dev/moq` trusted publisher with repository `moq-dev/obs`, workflow `release-js.yml`, and environment `npm`.
- Verify with a `workflow_dispatch` dry-run of `release-js.yml` (and confirm provenance on the next `@moq/obs` tag release).

Public API: none. Wire: none.

## Waiting

- Maintainer (action): Configure the `npm` GitHub Environment (restricted to `js-v*` tags) on `moq-dev/obs` and update `@moq/obs`'s Trusted Publisher settings on npmjs.com to `moq-dev/obs` / `release-js.yml` / `npm` (requires maintainer npm login and 2FA, so no agent can automate it). Verify by checking the npmjs.com Trusted Publishers panel and running a `workflow_dispatch` dry-run of `release-js.yml`.

## Required

- [Add @moq/obs npm packaging and release workflow](/quest/m1/js-release-workflow.md) - lands `.github/workflows/release-js.yml` so npm trusted publishing points at an existing workflow

## Closes

- [#61](https://github.com/moq-dev/obs/issues/61)
