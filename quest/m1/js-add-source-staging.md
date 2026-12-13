# [S] Support off-air staging, preview scene, and optional broadcast in @moq/obs addSource()

## Goal

`@moq/obs`'s `addSource()` stages newly added MoQ sources off-air by default (`enabled: false`), targets OBS Studio Mode's preview scene when Studio Mode is active (or an explicit `"program"`, `"preview"`, or named scene), and accepts an optional `broadcast` path matching `moq-source`, so web dashboards can add remote guests or cameras into OBS without flashing unpreviewed video live on program.

## Plan

Decided 2026-12-12 (maintainer, `/quest-plan`):

- **`addSource()` staging & scene defaults:** ✅ off-air by default (`enabled?: boolean`, default `false`) + `scene?: string | "program" | "preview"` defaulting to Studio Mode's preview scene when active, else program + optional `broadcast?: string` (rejected: keeping `enabled` defaulting to `true`; setting `enabled: true` when Studio Mode is active and `false` otherwise). `@moq/obs` is `0.22.0` with no external callers of `addSource()` in sibling repos.

Implementation guidance:

- Update `Source` in `js/src/obs.ts`:
  - Change `broadcast: string` to `broadcast?: string` (passing `source.broadcast ?? ""` to `moq_source`'s `broadcast` input setting). When `name` is omitted and `broadcast` is empty/omitted, fall back to a host-only or generic name (e.g., `MoQ <host>` or `MoQ`)—never derive it from the relay URL path or query string, matching `plugin/src/moq-url.h`'s redaction rule so embedded path/query tokens cannot leak into OBS's Sources list, screenshots, or saved scene collections.
  - Add `enabled?: boolean` (default `false`), passed as `sceneItemEnabled` to `CreateInput`.
  - Document and support `scene?: string | "program" | "preview"`:
    - When `scene` is omitted: query `GetStudioModeEnabled`; if enabled, resolve `GetCurrentPreviewScene`, otherwise `GetCurrentProgramScene`.
    - When `scene === "preview"`: verify Studio Mode is enabled and resolve `GetCurrentPreviewScene` (failing loudly with an actionable error if Studio Mode is disabled, never silently falling back to program).
    - When `scene === "program"`: resolve `GetCurrentProgramScene`.
    - Otherwise treat `scene` as a literal OBS scene name.
- Update `js/README.md` with an example of staging a source off-air and opting into immediate live visibility (`enabled: true`).
- Cover every branch in `js/src/obs.test.ts` (Studio Mode on/off default, explicit `"preview"` with Studio Mode on and off, explicit `"program"`, literal scene name, `enabled` default `false` and explicit `true`, omitted/empty `broadcast` and default input name).

Public API: updates `Source` in `@moq/obs` (`broadcast` optional; new `enabled` defaulting to `false`; `scene` supports `"program"` / `"preview"` and defaults to preview in Studio Mode). Wire: none.

## Required

- [Allow empty broadcast name in moq-source](/quest/m0/moq-source-empty-broadcast.md) - ensures `moq_source` connects when `addSource()` omits `broadcast`
