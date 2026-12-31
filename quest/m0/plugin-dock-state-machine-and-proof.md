# [M] Extract MoQDock lifecycle reducer and prove state transitions with BFS

## Goal

Eliminate the bug-prone 9-boolean flag soup in `plugin/src/moq-dock.{h,cpp}` (`running`, `pendingMoqStart`, `frontendReady`, `callbackRegistered`, `stopRequested`, `tokenEdited`, `foreignStreamPending`, `streamingPreparing`, `startupServicePending`) by extracting a pure, header-only C++ lifecycle state machine (`plugin/src/moq-dock-state.h`), fixing concrete deferred-dial visibility and re-entrancy edge cases, and exhaustively model-checking every reachable state and event interleaving with a BFS test in `plugin/test/moq-unit-test.cpp` (running on every OS under plain, TSan, and ASan, not only Linux `plugin-obs-ci`).

Non-goals: redesigning the dock UI layout, changing `PeelJwtFromRelayUrl()`'s tested token-clearing behavior on `?jwt=` (which prevents leaking one relay's token to another), adding QUIC knob controls, or changing `dock.json` or `moq_service` settings keys.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Replace `MoQDock`'s 9 interacting booleans with an explicit pure C++ state enum + transition reducer tested exhaustively via BFS in `plugin/test/moq-unit-test.cpp`, mirroring the `klaw` proof in `ingest/src/stream/test.rs` and the BFS reducer check in `js/src/obs.test.ts` (rejected: adding more ad-hoc boolean guards and scenario-by-scenario Qt tests in `moq-dock-test.cpp`, which only runs on Linux).

Steps:

1. **Design and extract the pure lifecycle reducer (`plugin/src/moq-dock-state.h`).**
   - Replace the overlapping booleans with explicit sum/enum states:
     - Stream lifecycle: `Idle`, `Preparing`, `Starting` (deferred dial), `Live`, `Stopping`, `ForeignActive`.
     - Startup-service ownership: `None`, `Pending`, `Committed`, `Restoring` (making it unrepresentable to leak or double-restore `startupPreviousSettings`, or to treat a foreign stream as a MoQ start).
   - Model every input event (`FinishedLoading`, `StartRequested`, `StartConfirmCancelled`, `ServiceActivated`, `ServiceRefused`, `StreamingPreparing`, `StreamingStarting { isMoq }`, `StreamingStarted`, `StreamingStopping`, `StreamingStopped`, `QtStreamingStopped { withDelay }`, `PollTick { active, isMoq, connected, hasFailure }`, `ProfileChanging`, `ProfileChanged`, `Exit`) and return explicit side-effect actions (`SaveDraft`, `SetRunningUi`, `CommitStartupService`, `RestoreStartupService`, `DiscardStartupService`, `ShowError`, `StartPoll`, `StopPoll`).

2. **Fix concrete edge cases uncovered in `MoQDock` (`plugin/src/moq-dock.cpp`, `plugin/src/moq-dock-state.h`).**
   - During `Starting` (deferred dial, formerly `pendingMoqStart`), let `UpdateStatus()` surface transient connection failures (`CopyLastFailure`) in the status/stats labels instead of returning early silently while the relay dial is failing/redialing.
   - Ensure `QMessageBox` re-entrancy (profile change, foreign stream start, or exit while confirmation dialog is open) cleanly aborts `StartStream` without mutating or stranding `startupPreviousSettings`.

3. **Add an exhaustive BFS model checker (`plugin/test/moq-dock-state-test.h`, `plugin/test/moq-unit-test.cpp`).**
   - Explore every reachable state from `Idle` across all valid event sequences (including out-of-order `StreamingStopped(false)` without `OBS_FRONTEND_EVENT_STREAMING_STOPPED`, profile switch during `Preparing`/`Starting`/`Live`, foreign stream start/stop, modal cancellation, and exit).
   - Assert core invariants at every state and edge:
     - `StopStream` is never authorized while `ForeignActive` or `Idle`;
     - `StartStream` is never authorized while `Preparing`, `Starting`, `Live`, `Stopping`, or `ForeignActive`;
     - `startupPreviousSettings` is never stranded (always committed, restored, or discarded before returning to `Idle` or exiting);
     - draft fields (`draftRelay`, `draftPath`, `draftToken`) are never overwritten by redacted live fields and are always restored upon leaving `Starting`/`Live`.

4. **Rewire `MoQDock` as a thin Qt/OBS shell over the reducer (`plugin/src/moq-dock.{h,cpp}`, `plugin/test/moq-dock-test.cpp`).**
   - Keep `moq-dock-test.cpp` verifying the Qt widget bindings, `OBS` frontend event hooks, `dock.json` persistence, `?jwt=` peeling/clearing, and live token renewal against the reducer.

5. **Validation.**
   - Run `just ci` (`plugin-check`, `plugin-compile`, `plugin-unit`, `plugin-tsan`, `plugin-asan`, and on Linux `plugin-obs-ci`).

Public API: none. Wire: none.
