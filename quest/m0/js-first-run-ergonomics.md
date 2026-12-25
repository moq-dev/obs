# [S] Fix @moq/obs first-run encoder inheritance, single-profile reload, and setup errors

## Goal

Remove first-hour setup cliffs in `@moq/obs` (`js/`): inherit the broadcaster's existing `SimpleOutput.StreamEncoder` into newly created profiles (and never misreport an unset Simple encoder as ignoring low-latency tuning), reload single-profile OBS setups transparently via a temporary scratch profile, match `libobs`'s `major.minor` plugin-loader floor in `#requirePlugin()`, validate MoQ broadcast paths in `configure()`, format friendly running-output names, and support safe opt-in `upsert` in `addSource()`.

Non-goals: cleartext URL / `?jwt=` validation in `configure()` (owned by [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md)), changing `PLUGIN_OBS`'s version pin (owned by [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md)), or changing `session.ts`'s `unreachable` classification for browsers without loopback permission APIs (which avoids misclassifying OBS-closed Firefox ESR / older Chromium as `blocked`).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Copy `SimpleOutput.StreamEncoder` from the source profile when `configure()` creates a new profile (persisted alongside `INHERITED` so a dropped mid-create retry preserves it) and treat an empty/null Simple encoder as `"x264"` in `ignored()` (rejected: leaving fresh `"MoQ"` profiles on CPU `x264` and misreporting all latency controls ignored when unset).
- ✅ Reload single-profile OBS setups transparently by creating and deleting a temporary scratch profile via `CreateProfile` / `RemoveProfile` inside `try/finally` instead of throwing an error asking the user to add a second profile in OBS's Profile menu (rejected: keeping the manual second-profile error).
- ✅ Compare only `major.minor` against `PLUGIN_OBS` in `#requirePlugin()` (ignoring patch version, matching `libobs/obs-module.c`'s `MODULE_INCOMPATIBLE_VER` check `ver & 0xFFFF0000 > LIBOBS_API_VER`) so patch releases like `32.2.0`/`32.2.1` are not falsely flagged while older minor/major OBS versions that `libobs` actually rejects still get told to upgrade OBS (rejected: hardcoding `32.0.0`, which tells OBS `32.0`/`32.1` users to install a plugin `libobs` refuses to load; comparing patch version).
- ✅ Keep `addSource()` failing on duplicate names by default for backwards compatibility and add an opt-in `upsert?: boolean` option that verifies `inputKind === "moq_source"`, updates settings, and ensures the input is present in the target scene (rejected: silently overwriting existing OBS sources by default; overwriting without checking `inputKind`).

Steps:

1. **Inherit `SimpleOutput.StreamEncoder` and handle unset defaults (`js/src/obs.ts`, `js/src/fake.test-util.ts`).**
   - Extend `Parameter` (`js/src/obs.ts:154`) to parse optional `defaultParameterValue: z.nullable(z.string())`, and read the effective parameter value (`parameterValue ?? defaultParameterValue`).
   - When `configure()` creates a new profile (`created === true`), capture the source profile's effective `SimpleOutput.StreamEncoder` before `CreateProfile` (storing it alongside the copied video settings in `INHERITED` so interrupted-create retries keep it) and write `SimpleOutput.StreamEncoder` onto the new profile when it differs from the default.
   - In `ignored()` (`js/src/obs.ts:678`), treat `""` (OBS's implicit Simple default) identically to `"x264"`, and return `encoder || "x264"` in `Configured.encoder`.

2. **Transparent single-profile reload (`js/src/obs.ts`, `js/src/fake.test-util.ts`).**
   - When `stale.length > 0 && other === undefined`, create a unique scratch profile (e.g., `__moq_reload_<random>`), switch to it and back to `profile` via `#activate`, and delete it with `RemoveProfile` inside a `finally` block (re-checking active profile before removing so `RemoveProfile` never targets the active profile).
   - Add `RemoveProfile` support to `FakeObs` in `js/src/fake.test-util.ts` and update the single-profile test in `js/src/obs.test.ts` to assert successful reload with zero leftover scratch profiles.

3. **Broadcast path validation, `major.minor` loader floor, friendly output names, and safe `upsert` (`js/src/obs.ts`, `js/README.md`).**
   - In `configure()` for `destination.kind === "moq"`: reject non-empty `destination.broadcast` containing leading, trailing, or doubled `/` (matching `MoQOutput::Start()`'s route refusal) before touching OBS.
   - In `#requirePlugin()`: compare only `major.minor` of `this.version.obs` against `major.minor` of `PLUGIN_OBS` (matching `libobs/obs-module.c`'s `MODULE_INCOMPATIBLE_VER` mask `0xFFFF0000`, which ignores only the patch version) and name `${major}.${minor}` (e.g. `OBS 32.2 or newer`) in the upgrade error while keeping `const PLUGIN_OBS = "32.2.2";` intact for `plugin/sh/check.sh:25`.
   - Format known OBS internal output names (`virtualcam_output` → `Virtual Camera`, `replay_buffer` → `Replay Buffer`, `simple_stream` / `adv_stream` → `Stream`, `simple_file_output` / `adv_file_output` → `Recording`) in `configure()`'s active-output error message (keeping the raw ID in parentheses for logs).
   - Add optional `upsert?: boolean` to `Source` in `js/src/obs.ts`: when `true` and `CreateInput` throws `RequestError` with `code === 601` (`ResourceAlreadyExists`):
     - First call `GetInputSettings({ inputName })` and verify `inputKind === "moq_source"`; if the existing OBS input is any other kind (e.g. a webcam or capture source), rethrow an error refusing to overwrite a non-MoQ source.
     - Update the MoQ source via `SetInputSettings({ inputName, inputSettings, overlay: false })`.
     - Ensure the source exists in the resolved target `sceneName`: call `GetSceneItemId({ sceneName, sourceName: inputName })`; if missing (`RequestError` `code === 600`, because OBS input names are global and the source only existed in another scene), add it via `CreateSceneItem({ sceneName, sourceName: inputName, sceneItemEnabled: source.enabled ?? false })`; if already present and `source.enabled !== undefined`, apply visibility via `SetSceneItemEnabled`.

4. **Validation.**
   - Extend `js/src/obs.test.ts` (and `FakeObs` in `js/src/fake.test-util.ts`) covering: hardware encoder inheritance on new profile creation (including interrupted-create retry), `parameterValue: null` + `defaultParameterValue: "x264"`, single-profile scratch reload + cleanup on success and failure, `major.minor` floor allowing `32.2.0` while flagging `32.1.0` / `31.1.0`, invalid broadcast path rejection, friendly running-output error formatting, and `addSource({ upsert: true })` (updating an existing `moq_source` in the same scene, attaching it to a different target scene via `CreateSceneItem`, and refusing to overwrite a non-`moq_source` input).
   - Run `just ci` (`js-check`, `js-test`, `js-lint`, `plugin-check`).

Public API: adds optional `upsert?: boolean` field on `Source` in `@moq/obs` and makes `configure()` throw on invalid MoQ broadcast paths with empty segments. Wire: none.

## Related

- [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md) - adds cleartext-URL and `?jwt=` validation to `Obs.configure()`
- [Bump OBS Studio pin to 33.0.3 and obs-deps to 2026-10-23](/quest/m0/obs-33-pin-bump.md) - advances `PLUGIN_OBS` in `js/src/obs.ts`
- [Ship <2-minute cross-platform install quickstarts, troubleshooting runbook, and agent-first llms.txt](/quest/m1/install-troubleshooting-and-agent-docs.md) - update `js/README.md` once the single-profile reload constraint is gone
