# [S] Remove macOS Browser Source runtime probe and deprecate BrowserStallError

## Goal

Revert PR `#253`'s runtime macOS off-canvas magenta Browser Source probe in `@moq/obs` (`js/src/obs.ts`, `js/src/session.ts`) so `addSource({ kind: "browser", ... })` stops mutating user OBS scene collections with a temporary source, flashing in the Sources dock, polling `GetSourceScreenshot` in raw PPM for up to 5 seconds, or orphaning `"MoQ browser check (temporary)"` on scene-collection switches or dropped connections. Keep `BrowserStallError` exported from `js/src/error.ts` and `js/src/index.ts` as a `@deprecated` stub so `0.22.x` remains non-breaking until upstream `moq` cuts its next minor.

Non-goals: removing `BrowserStallError` from the public package export on `0.22.x` (tracked in `/quest/m2/simplify/js-drop-browser-stall-error.md`), or filing/commenting upstream on `obsproject/obs-browser` (maintainer owns upstream outreach per `VISION.md`).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`):
- ✅ Remove `#253`'s runtime probe now while keeping `BrowserStallError` exported as a deprecated stub until `@moq/*` cuts its next minor (rejected: queueing the full revert until the next `@moq/*` minor; keeping `#253` as-is).

Steps:

1. **Remove runtime probe orchestration (`js/src/obs.ts`, `js/src/session.ts`).**
   - Delete `PROBE`, `PROBE_SIDE`, `PROBE_SETTINGS`, `PROBE_POSITION`, `PROBE_ENDS`, `PROBE_POLL`, `PROBE_TIMEOUT`, `Screenshot`, `SourceActive`, `Scenes`, `SceneRef`, `SceneItemRef`, `NOT_READY`, `sceneRef`, `isGone`, `#macos`, `#engine`, `#probe`, `#engineDraws`, `#checkEngine`, `#watchProbe`, `#outputActive`, `#createProbe`, `#removeLeftover`, `#scenes`, `#removeItem`, and `#probeDrawn` from `js/src/obs.ts`.
   - Remove `platform` from `VersionResponse` / `makeObs` / `Obs` constructor if no longer used, and remove the `if (this.#probe)` cleanup line from `Obs.close()`.
   - Have `addSource` place the Browser Source directly without calling `#engineDraws()` or throwing `BrowserStallError`.
   - Revert `SUBSCRIPTIONS` in `js/src/session.ts` back to `1 | 2 | 64` (dropping the `Scenes` `4` and `Ui` `1024` bits added solely for `PROBE_ENDS`).

2. **Deprecate `BrowserStallError` without breaking `0.22.x` (`js/src/error.ts`, `js/src/index.ts`).**
   - Keep `export class BrowserStallError` in `js/src/error.ts` and re-exported in `js/src/index.ts`, adding a `@deprecated` JSDoc note stating that `@moq/obs` no longer throws it and that it will be removed in the next minor release matching `@moq/*`.

3. **Trim probe test harness and update docs (`js/src/fake.test-util.ts`, `js/src/obs.test.ts`, `js/README.md`, `README.md`, `llms.txt`, `docs/troubleshooting.md`, `sh/check-contracts.sh`).**
   - Remove the probe-only fake OBS handlers (`GetSourceScreenshot`, `GetSourceActive`, `GetSceneList`, `SetSceneItemTransform`, `RemoveSceneItem` if unused elsewhere) and probe unit tests from `js/src/fake.test-util.ts` and `js/src/obs.test.ts`; keep a lightweight check that `BrowserStallError` remains constructible/exported.
   - Update `js/README.md`, `README.md`, `llms.txt`, and `docs/troubleshooting.md` to document the macOS upstream OBS workaround concisely (quit and reopen OBS if the first Browser Source added over obs-websocket stays blank) without promising `BrowserStallError` or describing active probing. Keep a single-line note in `docs/troubleshooting.md` that any leftover `MoQ browser check (temporary)` Browser Source came from `@moq/obs@0.22.1` and is safe to delete.
   - If `sh/check-contracts.sh` still contains the `const PROBE` rewrite (i.e. `/quest/m0/slim-contract-checks.md` has not landed yet), remove that obsolete rule so `just ci` passes.

4. **Validation.**
   - Run `just ci` (`ts-tsc`, `ts-test`, `ts-biome`, `ts-pack`, `contracts`, `format`).

Public API: non-breaking on `0.22.x` (`BrowserStallError` stays exported as a `@deprecated` stub; `addSource` no longer throws it). Wire: none (`obs-websocket` subscription bitmask narrows back to `1 | 2 | 64`).

## Related

- [Drop deprecated BrowserStallError stub on next @moq/* minor](/quest/m2/simplify/js-drop-browser-stall-error.md) - removes the deprecated export once `@moq/*` cuts a new minor
- [Release @moq/obs v0.22.2](/quest/m1/release-js-v0.22.2.md) - ships the probe removal to npm users
- [Slim sh/check-contracts.sh by removing troubleshooting message scraping](/quest/m0/slim-contract-checks.md) - also deletes the `PROBE` regex in `sh/check-contracts.sh`
