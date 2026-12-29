# [S] Model-check @moq/obs state machine and add fast-check property tests

## Goal

Verify `@moq/obs`'s profile/reload/configure/start/stop/close state machine (`js/src/obs.ts`) as a pure breadth-first reducer and add `fast-check` property tests over its URL, broadcast, scene, and config validators (per `quest context ts`), catching serialization races, stuck reload state, non-idempotent teardown, and validation bypasses mechanically.

Non-goals: changing `@moq/obs`'s public API or adding runtime dependencies to `js/package.json`.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Add an exhaustive BFS state-machine model check and `fast-check` property tests to `@moq/obs` (rejected: relying solely on hand-picked unit cases in `js/src/obs.test.ts`).

Steps:

1. **Add `fast-check` devDependency (`js/package.json`, `bun.lock`).**
   - Add `fast-check` to `devDependencies` in `js/package.json` and update `bun.lock`, verifying `js/release.sh dry-run` (`publint` + tarball inspection) adds zero runtime dependencies or test files to the published package.

2. **Factor and breadth-first model-check the `Obs` lifecycle state machine (`js/src/obs.ts`, `js/src/obs.test.ts`).**
   - Extract or drive the pure transition logic governing `configure()` serialization (`#configuringCount`), `PENDING` reload persistence and single-profile temp-profile hops, `INHERITED` profile bootstrapping, `stream` state (`stopped`, `starting`, `live`, `reconnecting`, `stopping`), and `close()` teardown.
   - Write an exhaustive BFS reducer check in `js/src/obs.test.ts` over reachable interleavings of `configure()` (succeeding or failing at each RPC step), concurrent `start()`/`stop()`, OBS stream/profile events, and `close()`, proving:
     - `start()` and `stop()` never mutate OBS while any `configure()` is in flight.
     - Failed/aborted `configure()` calls always decrement `#configuringCount` back to `0` and keep `PENDING` recoverable on retry; whenever the connection remains open and OBS successfully switches off a temporary `__moq_reload_*` scratch profile, that scratch profile is removed (while disconnects or failed switch-backs avoid unsafe `RemoveProfile` calls, matching `js/src/obs.test.ts`).
     - `close()` is idempotent from every reachable state and leaves zero pending waiters, timers, or event listeners.
   - Cross-check concrete counterexample/trace sequences from the reducer against the real `Obs` class + `FakeObs` harness (`js/src/fake.test-util.ts`) so the model cannot drift from production code.

3. **Add `fast-check` property tests for fail-closed input validation (`js/src/obs.test.ts`).**
   - Generate arbitrary relay URLs (including `?jwt=` with mixed casing/encoding, cleartext userinfo, unsupported schemes, missing hosts/ports/paths), RTMP URLs (with fragments/missing hosts), broadcast paths (leading/trailing/doubled slashes, whitespace), tokens (blank/padded), numeric configs (`fps`, `bitrate`, `renditions`, `size`), and untyped runtime `scene` values.
   - Assert every invalid input rejects synchronously before issuing any `obs-websocket` RPC, and every valid `addSource` call produces a default `inputName` containing zero URL query strings, userinfo, or bearer tokens.

4. **Validation.**
   - Run `just ci` (`ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`), ensuring test execution stays deterministic (fixed seeds or bounded runs) and fast under `CI=true bun run --cwd js test`.

Public API: none. Wire: none.

## Required

- [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md) - closes the remaining synchronous `configure()` / runtime `SceneTarget` / cleartext userinfo validation gaps exercised by `fast-check`

## Related

- [Add shared cross-language URL oracle and mechanical infra/doc gates](/quest/m1/verification-url-oracle-and-infra-gates.md) - shares URL/security differential test vectors across C++, Rust, and `@moq/obs`
