# [XS] Drop deprecated BrowserStallError stub on next @moq/* minor

## Goal

Delete the deprecated `BrowserStallError` class from `js/src/error.ts` and `js/src/index.ts` (and its stub test) when `@moq/obs` bumps its minor version alongside upstream `@moq/*`, completing the revert of `#253` without breaking `0.22.x` semver.

Non-goals: bumping `@moq/obs`'s minor independently of `@moq/*` (forbidden by `AGENTS.md` and `js/release.sh`).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`):
- ✅ Remove the `#253` runtime probe immediately on `0.22.x` (`/quest/m0/js-remove-browser-stall-probe.md`) and track deleting the `BrowserStallError` public export for the next `@moq/*` minor release (rejected: keeping the breaking export removal in `0.22.x`; keeping `#253` as-is).

Steps:

1. **Delete `BrowserStallError` (`js/src/error.ts`, `js/src/index.ts`, `js/src/obs.test.ts`).**
   - Remove `export class BrowserStallError` from `js/src/error.ts`, drop its re-export from `js/src/index.ts`, and delete any remaining stub test or docs mention.
   - Ensure the PR lands alongside (or after) the `@moq/*` minor dependency bump and matching `@moq/obs` minor version bump (starting at `.1` for `0.23` and `0.24` per `CONTRIBUTING.md`).

2. **Validation.**
   - Run `just ci` (`ts-tsc`, `ts-test`, `ts-biome`, `ts-pack`, `contracts`).

Public API: breaking (`BrowserStallError` removed from `@moq/obs`; lands only on a new `@moq/*` minor). Wire: none.

## Waiting

- moq-dev/moq: publish a new `@moq/clock` and `@moq/signals` minor version past `0.22.x` so `@moq/obs` can move minors with them (check with `npm view @moq/clock version` and `npm view @moq/signals version`).

## Required

- [Remove macOS Browser Source runtime probe and deprecate BrowserStallError](/quest/m0/js-remove-browser-stall-probe.md) - removes the runtime probe first on `0.22.x`
