# [XS] Release @moq/obs v0.24.0 with type-safe SceneTarget and fail-closed validation

## Goal

Bump `@moq/obs` to `0.24.0` (pre-1.0 minor bump for the breaking `Source.scene: SceneTarget` and fail-closed validation changes in `#209` and `m0/obs-plugin-url-and-cache-fixes.md`) and publish `js-v0.24.0` to npm via `.github/workflows/release-js.yml` with provenance.

Non-goals: waiting on zero-install Browser Source support ([Add zero-install Browser Source guest support to @moq/obs and docs](/quest/m1/js-zero-install-browser-source.md), which is additive and ships in a later release) or adding new `@moq/obs` API surface.

## Plan

Decided 2026-12-30 (maintainer, `/quest-plan` confirming `#213`):
- ✅ Queue a dedicated `@moq/obs v0.24.0` release quest gated on `quest/m0/obs-plugin-url-and-cache-fixes.md` so the breaking `SceneTarget` and fail-closed validation fixes publish to npm promptly without holding `0.24.0` for additive Browser Source guest support (rejected: leaving `#209` unreleased indefinitely; holding `0.24.0` for `js-zero-install-browser-source.md`).

Follow "Releasing `@moq/obs`" in `CONTRIBUTING.md` (`.github/workflows/release-js.yml` enforces `Require the tag on main`, so the version bump lands on `main` before tagging):

1. **Bump `@moq/obs` to `0.24.0` on `main`.**
   - Update `version` in `js/package.json` from `0.23.0` to `0.24.0` and refresh `bun.lock` (`bun install`).
   - Run `just ci` (including `js/release.sh dry-run` with `publint --strict` and `npm pack --dry-run`), and land the bump PR on `main` (rewriting this quest to step 2 if tagging runs after merge).

2. **Tag `js-v0.24.0` on `main` and verify npm publication.**
   - Push tag `js-v0.24.0` pointing to the `0.24.0` commit on `main` and wait for `.github/workflows/release-js.yml` to succeed via npm OIDC trusted publishing.
   - Verify `npm view @moq/obs@0.24.0 version` reports `0.24.0` with provenance, then delete this quest.

Public API: none (version bump and npm publication of changes already landed on `main`). Wire: none.

## Required

- [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md) - closes the remaining `@moq/obs` runtime fail-closed edge cases and `js/release.sh` staging hygiene before publishing `0.24.0`

## Related

- [Add zero-install Browser Source guest support to @moq/obs and docs](/quest/m1/js-zero-install-browser-source.md) - additive follow-up for a subsequent release
