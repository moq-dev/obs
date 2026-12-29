# [S] Make @moq/obs scene targeting type-safe and fail closed before mutating OBS

## Goal

Eliminate compile-time and runtime misuse hazards in `@moq/obs` (`js/`):

1. Replace the string-sentinel `Source.scene?: string` API with a discriminated `SceneTarget` type (`"program" | "preview" | { name: string }`) so typos fail at TypeScript compile time and literal OBS scenes named `"program"` or `"preview"` are unambiguously addressable.
2. Validate all MoQ relay URLs, tokens, broadcast paths, RTMP server URLs, profile names, and source/scene names unconditionally before issuing any mutating obs-websocket request—rejecting `?jwt=` inside URLs unconditionally so callers always use `token`.
3. Refuse `configure()` on an existing profile with a connected streaming account (`Auth/Type` set), reset hidden `moq_service` debug flags on every `configure()`, pass explicit `bearer_token` on `addSource()`, and reject `start()`/`stop()` while `configure()` is in flight.

Non-goals: bumping `js/package.json` or publishing a release (handled separately on release), adding `AbortSignal` to `start()`/`stop()`, or adding Enhanced Broadcasting Config Override wiring.

## Plan

Decided 2026-12-28 (afk, /quest-afk):
- ✅ Change `Source.scene` to exported `SceneTarget = "program" | "preview" | { name: string }` (rejected: keeping `scene?: string` with sentinel collisions and silent typos; verbose `{ kind: "program" }` wrapper objects for the common cases).
- ✅ Reject `?jwt=` in `url` unconditionally in both `configure()` and `addSource()` (including inside `unix:` `path`) and enforce the 9-scheme MoQ relay allowlist + RTMP(S) server validation before any OBS RPC (rejected: validating URLs only when `token` is provided; passing unparseable strings through to OBS; auto-peeling `?jwt=` in JS which hides the caller's secret-in-URL bug).
- ✅ Clear `insecure_tls: false`, `insecure_tls_origin: ""`, `keylog: false`, and `protocol_version: ""` in `SetStreamServiceSettings` for `moq_service` so `@moq/obs` never silently inherits hidden dev overrides regardless of installed plugin version (rejected: clearing only `bearer_token`; gating on a plugin version check).
- ✅ Refuse `configure()` when the target existing profile has `Auth/Type` set (restoring the previous active profile if switched to inspect it) and refuse `start()`/`stop()` while `configure()` is in flight (rejected: checking `Auth/Type` on the user's original profile when creating a separate `"MoQ"` profile; silently queuing `start()` behind a `configure()` that might fail and stream to the old destination).

Steps:

1. **Discriminated `SceneTarget` type (`js/src/obs.ts`, `js/src/index.ts`).**
   - Export `export type SceneTarget = "program" | "preview" | { name: string };` from `js/src/obs.ts` and re-export it from `js/src/index.ts`.
   - Change `Source.scene` from `string` to `SceneTarget`.
   - Update `Obs.#scene(scene?: SceneTarget)`: validate `{ name }` is non-empty and non-whitespace (`RangeError`) before calling OBS, and return `scene.name` directly when an object is passed (allowing literal scenes named `"program"` or `"preview"` without sentinel collision).

2. **Fail-closed input validation before any OBS request (`js/src/obs.ts`).**
   - Replace `validateTokenUrl` with a shared `validateRelayUrl(relay: string | URL, token: string | undefined)`:
     - Parse with `new URL(relay)` (catching invalid URLs with a clear `RangeError`).
     - Enforce the exact 9-scheme allowlist matching `plugin/src/moq-url.h`: `http:`, `https:`, `ws:`, `wss:`, `moqt:`, `moql:`, `tcp:`, `tls:`, `unix:`.
     - Require non-empty `hostname` for network schemes, non-empty `port` for `tcp:`/`tls:`, and non-empty `pathname` for `unix:`.
     - Inspect query parameters (`url.searchParams`, or `unix:`'s `path` query string preserving `#`-embedded edge cases) unconditionally—even when `token` is `undefined`—and throw an error whenever `jwt` is present (instructing callers to pass `token` instead of `?jwt=`).
     - If `token !== undefined`, reject empty or whitespace-padded strings (`token.length === 0 || token !== token.trim()`) with `RangeError`, and reject cleartext schemes (`http:`, `ws:`, `tcp:`).
   - Extract `validateBroadcast(broadcast: string)` (rejecting non-empty paths with empty segments via `broadcast.split("/").includes("")`) and call it in both `configure()` (`kind: "moq"`) and `addSource()` (for `source.broadcast ?? ""`).
   - Validate `destination.kind === "rtmp"` `server` in `configure()`: must parse as `rtmp:` or `rtmps:` with non-empty `hostname` and empty `hash` (`#fragment`).
   - Reject empty or whitespace-only `config.profile` (when provided) and `source.name` (when provided) with `RangeError` before touching OBS.

3. **Protect OBS profile state and stream lifecycle (`js/src/obs.ts`).**
   - In `Obs.#configure()`:
     - For an existing target profile (`!created`), after switching to `profile` (if not already active) and before writing any service, video, or profile parameter, read `this.#parameter("Auth", "Type")`. If non-empty, switch back to `before.currentProfileName` (if switched) and throw an `Error` instructing the caller to disconnect the streaming account or use a separate profile. (Newly created profiles have no `Auth/Type`, so creating a separate `"MoQ"` profile while a streaming account is active on another profile continues to work.)
     - In `SetStreamServiceSettings` for `moq_service`, always send `{ server: String(destination.url), key: destination.broadcast, bearer_token: destination.token ?? "", insecure_tls: false, insecure_tls_origin: "", keylog: false, protocol_version: "" }`.
   - In `Obs.addSource()`: always send explicit `bearer_token: source.token ?? ""` in `inputSettings` (keeping `overlay: false` on `SetInputSettings` so plugin debug flags reset to defaults).
   - Track active `configure()` calls (`#configuringCount`) and reject `start()` and `stop()` immediately if `#configuringCount > 0` (`"cannot start/stop while configure() is in progress"`), keeping existing sequential queuing for concurrent `configure()` calls intact.

4. **Tests & docs (`js/src/obs.test.ts`, `js/src/fake.test-util.ts`, `js/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - Update existing `obs.test.ts` cases for `SceneTarget` (`scene: { name: "Other" }`), explicit `bearer_token: ""` in `addSource`, and the removal of permissive unparseable/`?jwt=` URL pass-through (keeping host-only auto-naming coverage with non-`jwt` userinfo/query/fragment URLs).
   - Add tests covering:
     - `SceneTarget`: `"program"`, `"preview"`, `{ name: "preview" }` targeting literal `"preview"` even with Studio Mode off, and blank `{ name: " " }` rejection.
     - Unconditional `?jwt=` rejection (HTTPS, HTTP, `unix:` `path`) with and without `token`; unsupported scheme (`ftp:`, `rtmp:` on MoQ, `https:` on RTMP); unparseable URL; blank/whitespace `token`, `profile`, `source.name`; invalid `source.broadcast` segments — verifying zero OBS RPCs are sent on rejection.
     - `Auth/Type` refusal on an existing profile (restoring the prior active profile without mutating settings) vs. succeeding when creating a new `"MoQ"` profile from a profile that has `Auth/Type`.
     - Resetting `insecure_tls`, `insecure_tls_origin`, `keylog`, and `protocol_version` on `configure()`.
     - Rejecting `start()` and `stop()` while `configure()` is in flight.
   - Update `js/README.md`, `docs/troubleshooting.md`, and `llms.txt` to document `SceneTarget`, unconditional URL/token validation, and `Auth/Type` refusal.
   - Validate with `just ci` (`ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`, `format`).

Public API: breaking (`Source.scene` changes from `string` to `SceneTarget = "program" | "preview" | { name: string }`; `configure()` and `addSource()` reject `?jwt=` in URLs, invalid/unsupported URLs, invalid RTMP servers, invalid `addSource` broadcast paths, blank names/tokens, `Auth/Type`-bound target profiles, and `start()`/`stop()` during an active `configure()`). Wire: `SetStreamServiceSettings` for `moq_service` also sends `insecure_tls: false`, `insecure_tls_origin: ""`, `keylog: false`, and `protocol_version: ""`, and `addSource` always sends explicit `bearer_token: ""` when no token is passed.

## Related

- [Enforce MoQ Source URL token security, origin-scoped insecure TLS, and consistent plugin defaults](/quest/m0/anti-misuse/plugin-relay-auth-and-settings.md) - pairs with this quest on `insecure_tls_origin` and plugin-side URL/token enforcement; both land independently in any order
