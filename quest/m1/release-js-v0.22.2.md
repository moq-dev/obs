# [XS] Release @moq/obs v0.22.2

## Goal

Bump `@moq/obs` from `0.22.1` to `0.22.2` and publish `js-v0.22.2` to npm via `.github/workflows/release-js.yml`, shipping the removal of `#253`'s macOS Browser Source runtime probe (currently live in `0.22.1`), `#268` + unified URL validation, and `MoqSource.pauseWhenHidden`.

Non-goals: bumping `@moq/obs`'s minor past `0.22.x` (must stay pinned to `@moq/clock` / `@moq/signals` `0.22.x` per `AGENTS.md` and `js/release.sh`), or removing the deprecated `BrowserStallError` export (tracked in `/quest/m2/simplify/js-drop-browser-stall-error.md`).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Plan a `@moq/obs v0.22.2` patch release gated on the `m0` JS fixes so npm users are not left on `0.22.1` with `#253`'s off-canvas macOS Browser Source probe (rejected: holding fixes unreleased on `main`).

Follow "Releasing `@moq/obs`" in `CONTRIBUTING.md`:

1. **Bump `@moq/obs` to `0.22.2` on `main`.**
   - Update `version` in `js/package.json` from `0.22.1` to `0.22.2` (refreshing `bun.lock` if needed).
   - Run `just ci` (including `ts-pack` / `js/release.sh dry-run`) and land the version-bump PR on `main` (rewriting this quest to step 2 if tagging runs after merge).

2. **Tag `js-v0.22.2` on `main` and verify npm publication.**
   - Push tag `js-v0.22.2` pointing to the `0.22.2` commit on `main` and wait for `.github/workflows/release-js.yml` to finish.
   - Confirm `npm view @moq/obs version` reports `0.22.2` with provenance and delete this quest.

Public API: none beyond the non-breaking `0.22.2` patch changes already landed on `main`. Wire: none.

## Required

- [Remove macOS Browser Source runtime probe and deprecate BrowserStallError](/quest/m0/js-remove-browser-stall-probe.md) - removes `#253`'s runtime probe before releasing `0.22.2`
- [Unify @moq/obs URL validation and close WHIP and multitrack bypasses](/quest/m0/js-unify-url-validation.md) - closes WHIP and multitrack URL validation bypasses before releasing `0.22.2`
- [Expose pauseWhenHidden on @moq/obs MoqSource](/quest/m0/js-moq-source-pause-when-hidden.md) - adds `MoqSource.pauseWhenHidden` parity before releasing `0.22.2`
