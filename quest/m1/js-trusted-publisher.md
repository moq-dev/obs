# [XS] Configure npm trusted publisher for @moq/obs

## Goal

npm's OIDC trusted publisher for `@moq/obs` points at `moq-dev/obs`'s `.github/workflows/release-js.yml` (`npm` environment) instead of `moq-dev/moq`'s `release-js.yml`, and a `workflow_dispatch` dry-run plus the next `js-v*` tag publish succeeds with provenance.

## Plan

Done 2026-12-26 (agent, with the maintainer's npm login):
- Created the `npm` GitHub Environment on `moq-dev/obs`, deployable only from `js-v*` tags.
- Added the trusted publisher `moq-dev/obs` / `release-js.yml` / `npm` (npm publish allowed) on npmjs.com and deleted the `moq-dev/moq` one. npm locks the repository on an existing connection, so changing it means adding a new one.
- `release-js.yml`'s `workflow_dispatch` [dry run](https://github.com/moq-dev/obs/actions/runs/51993400348) passed on `main`.

Decided 2026-12-26 (`quest-plan/w8-p7-prune-and-decide`):
- ✅ Publish `@moq/obs@0.23.0` directly from `main` now (minor bump on `0.x` covering `#80`'s changed `addSource()` defaults — `enabled` defaults to `false` and Studio Mode targets the preview scene — plus `#125`'s first-run setup fixes and `#135`'s `@moq/* 0.22.1` sync) so the pending npm OIDC trusted publisher validates immediately with >40 hours of margin before `2026-12-28 18:56 UTC` without shipping breaking defaults under `0.22.1` or blocking on [PR #130](https://github.com/moq-dev/obs/pull/130) (rejected: letting the trusted publisher lapse; publishing `main` as `0.22.1`; holding validation behind `#130`). Ship `#130`'s breaking `Obs.configure()` token check in `@moq/obs@0.24.0` once it lands.

Remaining:
- Bump `version` in `js/package.json` from `0.22.0` to `0.23.0`, merge to `main`, and push the matching `js-v0.23.0` tag (`@moq/obs@0.22.0` is already on npm, and `js/release.sh` skips already-published versions).
- Confirm `.github/workflows/release-js.yml` publishes with provenance and the npm trusted publisher status switches from "Pending validation" to valid, then delete this quest.

Public API: none. Wire: none.
