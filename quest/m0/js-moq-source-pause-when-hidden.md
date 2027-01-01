# [XS] Expose pauseWhenHidden on @moq/obs MoqSource

## Goal

Add optional `pauseWhenHidden?: boolean` to `MoqSource` in `@moq/obs` (`js/src/obs.ts`), forwarding `pause_when_hidden` in `obs-moq`'s `CreateInput` / `SetInputSettings` payload so callers using native MoQ Sources get visibility-driven pull pausing (`#221`) alongside `BrowserSource.shutdown`.

Non-goals: changing `obs-moq`'s default (`pause_when_hidden: false`), changing `BrowserSource`, or breaking `0.22.x` semver (strictly additive).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Expose additive `pauseWhenHidden?: boolean` on `MoqSource` in `0.22.x` before cutting `@moq/obs v0.22.2` (rejected: leaving `obs-moq`'s `#221` `pause_when_hidden` setting inaccessible from `@moq/obs`).

Steps:

1. **Extend `MoqSource` and `addSource` (`js/src/obs.ts`).**
   - Add `/** Stop pulling media while hidden; after connecting once, the MoQ session stays warm, while a source added hidden connects when first shown. Defaults to false. */ pauseWhenHidden?: boolean;` to `MoqSource` (matching `plugin/README.md`).
   - Reject non-boolean `pauseWhenHidden` when provided.
   - When `source.pauseWhenHidden === true`, verify `pause_when_hidden` is present in `GetInputDefaultSettings` (extending `SourceDefaults` in `js/src/obs.ts` alongside the existing `bearer_token` check) and throw an actionable `"Update the MoQ Source plugin..."` error on older plugin builds (such as `obs-moq 0.6.28`) instead of silently storing an ignored key.
   - Pass `pause_when_hidden: source.pauseWhenHidden ?? false` (matching `obs-moq`'s default and ensuring `upsert: true` explicitly clears a previously enabled `pause_when_hidden: true` when omitted, just as `bearer_token: ""` clears omitted tokens).

2. **Add tests and sync docs (`js/src/obs.test.ts`, `js/README.md`, `llms.txt`).**
   - Cover default (`false`), `true`, explicit `false`, `upsert: true` clearing `pause_when_hidden`, and rejecting `pauseWhenHidden: true` when `GetInputDefaultSettings` lacks `pause_when_hidden` in `js/src/obs.test.ts`.
   - Document `pauseWhenHidden` (including that a source added hidden connects when first shown, and stays warm only after connecting once) concisely in `js/README.md` and `llms.txt` (keeping `llms.txt` within its size budget).

3. **Validation.**
   - Run `just ci` (`ts-tsc`, `ts-test`, `ts-biome`, `ts-pack`, `contracts`, `format`).

Public API: additive (`MoqSource.pauseWhenHidden?: boolean` on `@moq/obs` `0.22.x`). Wire: none (passes existing `obs-moq` `pause_when_hidden` input setting).

## Related

- [Release @moq/obs v0.22.2](/quest/m1/release-js-v0.22.2.md) - publishes this additive option alongside the `#277` fixes
