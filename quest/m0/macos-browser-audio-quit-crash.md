# [S] Verify macOS OBS 33.1.0 Browser Source audio quit crash

## Goal

Determine on stock macOS OBS 33.1.0 whether the `AudioInputDevice` quit crash reproduces on normal app quit (`⌘Q` / Apple Event) with `rerouteAudio` on/off and a plain audio page, document any confirmed user-facing caveat and safe workaround in `docs/troubleshooting.md` and `docs/browser-source-cef-benchmark.md`, and leave verified facts for a human upstream OBS report if stock OBS reproduces.

Non-goals: adding `@moq/obs` teardown hacks, silently flipping `rerouteAudio`'s default (`true`), patching or forking OBS, or filing or drafting upstream OBS issue prose.

## Hosts

- macos - reproduces on stock macOS OBS 33.1.0

## Plan

Verified on `main` (`b3befcc`, PR #253):

- Quitting stock OBS 33.1.0 on macOS via `SIGINT` while a `moq.watch?obs=1` Browser Source guest plays audio crashed 12/12 runs (6/6 with `@moq/obs`'s stall probe and 6/6 without it) vs 0/18 with a silent Browser Source, with `EXC_BAD_ACCESS` on the `AudioInputDevice` thread (`copy_audio_data` ← `obs_source_output_audio` ← browser engine).
- `js/src/obs.ts:747-758` already avoids a separate `RemoveInput` quit crash by using `RemoveSceneItem`; `js/src/obs.ts:1219-1253` defaults `rerouteAudio` to `true` (**Control audio via OBS**); `js/src/obs.ts:609-618` runs the macOS stall probe in `addSource`.
- No upstream `obsproject/obs-browser` or `obsproject/obs-studio` issue matches `copy_audio_data` / `AudioInputDevice` / `obs_source_output_audio`.

Decisions:

- ✅ **Measure normal macOS quit before editing docs or SDK.** Rejected: closing immediately as upstream-only before knowing whether users hit it on normal quit, adding a speculative `@moq/obs` teardown barrier, or silently flipping `rerouteAudio`'s default.

Steps:

1. **Run a bounded control matrix on stock macOS OBS 33.1.0 (no `@moq/obs` code changes):**
   - **Preconditions:** start OBS with the test Browser Source already saved in the scene collection (avoiding the [#250](https://github.com/moq-dev/obs/issues/250) blank/silent stall when the first Browser Source is added over obs-websocket on macOS), and confirm audio is actively playing before every quit (OBS mixer meter moving when `rerouteAudio: true`; active playback when `rerouteAudio: false`).
   - **Quit path:** normal macOS quit (`osascript -e 'tell application "OBS" to quit'` or menu quit `⌘Q` — verify it exercises AppKit/Qt's normal close path rather than falling back to `SIGINT`) vs a crashing `SIGINT` control in the same session to confirm the setup reproduces the crash.
   - **Page:** plain local HTML page playing audio vs `moq.watch?obs=1`.
   - **Audio routing:** `rerouteAudio: true` (**Control audio via OBS** on) vs `false` (off).
   - **Sample size:** at least 6 runs per normal-quit cell (matching the 6-run `SIGINT` baseline) before concluding a cell is 0/N; stop a cell early once it reproduces consistently.
   - **Data durability:** check whether unsaved scene edits survive across quit when the crash occurs.
2. **Apply the verified outcome:**
   - **If normal macOS quit is 0/N (SIGINT-only harness artifact, with a crashing `SIGINT` control in the same session):** make no doc or code changes, record the control matrix measurements in PR `## Validation`, and delete this quest to close [#254](https://github.com/moq-dev/obs/issues/254).
   - **If normal macOS quit reproduces:** document the exact verified symptom and safe workaround (`rerouteAudio` and/or saving scene edits before quitting, matching the measured results) in `docs/troubleshooting.md` (around `docs/troubleshooting.md#a-browser-source-guest-is-blank`, lines 133–140, or a new Browser Source quit-crash entry beside it) and `docs/browser-source-cef-benchmark.md` (lines 11–45), plus `README.md`, `js/README.md`, and `llms.txt` (line 58) if any guidance or entry they reference changes. Do not add `@moq/obs` teardown hacks or silently flip `rerouteAudio`'s default.
3. **Follow upstream policy:** per `obsproject/obs-studio`'s AI policy and `VISION.md`, never post upstream or draft upstream OBS issue prose. Leave the verified reproduction facts and matrix results in the PR and [#254](https://github.com/moq-dev/obs/issues/254) for the human maintainer to file upstream if warranted.

Public API: none. Wire: none.

## Closes

- [#254](https://github.com/moq-dev/obs/issues/254)
