# [XS] Configure npm trusted publisher for @moq/obs

## Goal

npm's OIDC trusted publisher for `@moq/obs` points at `moq-dev/obs`'s `.github/workflows/release-js.yml` (`npm` environment) instead of `moq-dev/moq`'s `release-js.yml`, and a `workflow_dispatch` dry-run plus the next `js-v*` tag publish succeeds with provenance.

## Plan

Done 2026-12-26 (agent, with the maintainer's npm login):
- Created the `npm` GitHub Environment on `moq-dev/obs`, deployable only from `js-v*` tags.
- Added the trusted publisher `moq-dev/obs` / `release-js.yml` / `npm` (npm publish allowed) on npmjs.com and deleted the `moq-dev/moq` one. npm locks the repository on an existing connection, so changing it means adding a new one.
- `release-js.yml`'s `workflow_dispatch` [dry run](https://github.com/moq-dev/obs/actions/runs/51993400348) passed on `main`.

Remaining:
- npm shows the new publisher as "Pending validation" and requires one publish before 2026-12-28 18:56 UTC to keep it. If that passes unused, add it again.
- `@moq/obs@0.22.0` is already on npm, so bump `js/package.json` first; `js/release.sh` skips a version that is already published.
- Confirm the publish carries provenance and the publisher's status turns valid, then delete this quest.

Public API: none. Wire: none.

## Waiting

- Maintainer: publish the next `@moq/obs` version from `moq-dev/obs` before 2026-12-28 18:56 UTC?
  - Release after https://github.com/moq-dev/obs/pull/125 and https://github.com/moq-dev/obs/pull/130 land (Recommended) - validates the publisher in time and ships the setup fixes; falls back to releasing `main` as it is if they are late
  - Let the publisher lapse - no release now, but the npm setup must be repeated, which needs an npm one-time code
