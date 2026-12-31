# [S] Report a stuck macOS Browser Source when adding a guest

## Goal

On macOS, `obs.addSource({ kind: "browser", ... })` rejects with a typed error telling the user to restart OBS when OBS's browser engine never started, instead of succeeding with a guest that stays blank and silent. After that restart, the saved guest plays.

Non-goals: fixing `obs-browser`, detecting a wrong relay, broadcast or offline guest, and changing Windows or Linux behavior.

## Hosts

- macos - confirm on stock OBS in an unlocked GUI session

## Plan

Decided 2026-12-31 (Maintainer approved returning an error; the design is the Orchestrator's):

- ✅ **Add the guest first, then check, and keep the guest when the check fails.** OBS starts its browser engine when it loads a scene collection containing a Browser Source, so the saved guest is what makes the restart work. Rejected: checking first or removing the guest on failure, because the next `addSource` after the restart would be the first Browser Source again and get stuck forever.
- ✅ **Check with a temporary probe source, not the guest.** A `moq.watch` guest is transparent until video arrives and has no page while hidden, so a blank screenshot of it proves nothing. Rejected: a fixed warning on every macOS call, and guessing from the source list, which cannot tell a source loaded at launch from one added later.

Steps:

1. **Probe the browser engine (`js/src/obs.ts`).**
   - Keep `platform` from the `GetVersion` response. Probe only when it is `macos`, only for `kind: "browser"`, and on both the create and `upsert` paths, once the guest's scene item is in place.
   - Create a small, hidden `browser_source` with `shutdown: false`, no audio reroute and an opaque solid-color local page that needs no network. Poll `GetSourceScreenshot` until that color appears. OBS 33 creates the page for a hidden source when `shutdown` is false, and a screenshot renders sources that are not on air.
   - Always remove the probe, including on failure, and replace one left behind by a dropped connection. Never touch a source the SDK did not create.
   - Remember the result for the life of the connection, share one probe between concurrent calls, and stop when the connection closes. A probe request that fails for another reason must surface as itself, not as a stuck engine.
   - The control in [#250](https://github.com/moq-dev/obs/issues/250) drew a page within 0.4 s. Measure cold and busy starts on the Mac and set the deadline well above the slowest, citing the measurement.
2. **Add the error (`js/src/error.ts`, `js/src/index.ts`).** Export a dedicated error class with the guest's source name. Its message says the source was added and will play after OBS is quit and reopened. Document that calling again needs `upsert: true`.
3. **Test.** Extend the fake OBS to cover: engine running, engine stuck, probe cleanup on every path, a leftover probe, one shared probe, connection loss mid-probe, and no probe on Windows, Linux or native MoQ sources.
4. **Confirm on macOS with stock OBS.** With no saved Browser Source, `addSource` must reject, and the guest must play after a restart. With one saved, `addSource` must succeed. Check that the probe is never visible on air and leaves nothing in the scene collection.
5. **Update the docs that say `addSource` succeeds:** `README.md`, `js/README.md`, `docs/troubleshooting.md` and `llms.txt`. Run `quest gate just ci`.

Public API: additive error class; on macOS `addSource` can now reject after adding the source. Wire: none.

If a fixed `obs-browser` ships in stock OBS, limit the probe to the affected versions, and delete it once the oldest supported OBS has the fix.

## Closes

- [#250](https://github.com/moq-dev/obs/issues/250) - reports the stall to the user; the engine bug itself is in OBS
