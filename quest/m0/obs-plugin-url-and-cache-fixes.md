# [S] Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts

## Goal

Fix the remaining runtime fail-closed gaps, C++ URL/origin parser defects, and release/cache hygiene bugs surfaced across PRs `#199`, `#201`, `#208`, and `#209`:

1. In `@moq/obs` (`js/src/obs.ts`): remove the legacy string pass-through in `Obs.#scene()` so untyped/JS callers cannot bypass `SceneTarget` at runtime, reject cleartext URL userinfo (`http://user:pass@...`, `ws://...`, `tcp://...`) in `validateRelayUrl()`, and validate all synchronous `configure()` inputs (`renditions`, `fps`, `video.bitrate`, `audio.bitrate`, `video.size`) inside `validateConfig()` before bumping `#configuringCount`.
2. In `obs-moq` (`plugin/src/moq-url.h`): keep origin-scoped `insecure_tls_origin`, fix `MoQInspectJwt` so `\t`/`\r`/`\n` in non-`jwt` query parameter keys does not report a bogus JWT error, reject cleartext userinfo in `MoQValidateRelayUrl`, and reject backslashes + normalize default port `:80` on cleartext `http`/`ws` origins in `MoQSameRelayOrigin`.
3. In `js/release.sh`, `.gitignore`, `biome.jsonc`, and `plugin/sh/moq.sh`: stop `js/release.sh` from leaking unignored `.release.*` staging directories or creating dangling `node_modules` symlinks in hoisted Bun workspaces, and add bounded LRU pruning to `${XDG_CACHE_HOME:-$HOME/.cache}/obs-moq/moq-cpp/` without breaking concurrent builds using recently touched prefixes.

Non-goals: reverting `insecure_tls_origin` back to boolean `insecure_tls`, adding a throwaway C++ RFC 4291/5952 IPv6 parser/canonicalizer or full RFC 3986 parser to `moq-url.h` (malformed literals already fail safe by keeping TLS verification enabled, and canonical validation moves to Rust in [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950)), re-merging `ingest/demo` into root `workspaces`, or bumping/publishing `@moq/obs`.

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Keep origin-scoped `insecure_tls_origin`, fix the concrete `plugin/src/moq-url.h` parser bugs locally now, and track canonical URL/origin validation upstream in [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950) so C++ can delete its hand-rolled parser once `moq-ffi` exposes it (rejected: local fix without an upstream issue; partially reverting `insecure_tls_origin` back to boolean `insecure_tls`).
- ✅ Defer cutting `@moq/obs` `v0.24.0` until after these audit fixes land (rejected: bundling a release quest in this plan).

Steps:

1. **Close runtime fail-closed gaps in `@moq/obs` (`js/src/obs.ts`, `js/src/obs.test.ts`).**
   - Validate `source.scene` strictly in `validateSource()` (accepting only `undefined`, `"program"`, `"preview"`, or `{ name: string }` with a nonblank `name` string) and delete the legacy `if (scene !== undefined && scene !== "program" && scene !== "preview") return scene;` pass-through in `Obs.#scene()`, throwing `RangeError` for any unexpected runtime value.
   - In `validateRelayUrl()`: reject non-empty `url.username` or `url.password` on cleartext schemes (`http:`, `ws:`, `tcp:`) with `RangeError` (matching `moq-ingest`'s `Destination::resolve_moq()`).
   - Move `renditions`, `fps`, `video.bitrate`, `audio.bitrate`, and `video.size` validation into `validateConfig()` so all invalid `configure()` inputs fail synchronously before incrementing `#configuringCount` or queuing behind an in-flight `configure()`.
   - Add unit tests in `js/src/obs.test.ts` covering untyped string `scene` values (`"prevew"`, `""`), cleartext userinfo URLs, and synchronous rejection of invalid `fps`/`bitrate`/`renditions`/`size` while another `configure()` is pending.

2. **Fix C++ URL/origin parser edge cases in `obs-moq` (`plugin/src/moq-url.h`, `plugin/test/moq-url-test.h`).**
   - In `MoQInspectJwt()`: only mark `result.malformed = true` when a query key containing `\t`/`\r`/`\n` strips down to `"jwt"` (so unrelated query parameters like `?note%0A=1` are not rejected as malformed `jwt` parameters).
   - In `MoQValidateRelayUrl()`: reject cleartext schemes (`http`, `ws`, `tcp`) carrying URL userinfo (`@` in the authority before `/`, `?`, `#`), matching `moq-ingest` and `@moq/obs`.
   - In `MoQSameRelayOrigin()`: for cleartext schemes (`http`, `ws`, `tcp`), reject backslashes and strip default `:80` on `http`/`ws` (matching `:443` normalization on TLS origins; leading whitespace is already stripped by `MoQDialScheme` + authority slicing after `://`).
   - Expand `plugin/test/moq-url-test.h` for all three fixes.

3. **Bound release staging and local `moq-cpp` cache artifacts (`js/release.sh`, `.gitignore`, `biome.jsonc`, `plugin/sh/moq.sh`).**
   - Add `/.release.*` to `.gitignore` and `"!!.release.*"` to `biome.jsonc` so `js/release.sh`'s repo-root staging directory never appears as untracked files to concurrent `git ls-files --others` or `biome` runs (or after an interrupted run).
   - In `js/release.sh`: only run `ln -s "$PWD/node_modules" "$stage/node_modules"` when `[[ -e "$PWD/node_modules" ]]`, avoiding a dangling symlink when Bun hoists all dependencies to the root `node_modules/`.
   - In `plugin/sh/moq.sh`: touch `$cache/stamp` on cache hits; after installing a new cache entry, prune older `$key` directories under `${XDG_CACHE_HOME:-$HOME/.cache}/obs-moq/moq-cpp/` beyond a small cap (e.g. keep the 3 most recently used entries), skipping any entry whose `lock` is currently held (`flock -n`) or whose `stamp` was touched within the last 24 hours (so active builds compiling/linking against a previously printed prefix never lose their headers or libraries), and remove only `$entry/build`, `$entry/prefix`, and `$entry/stamp` while leaving `lock` intact.

4. **Docs & validation (`docs/troubleshooting.md`, `llms.txt`).**
   - Note cleartext userinfo rejection in `llms.txt` / `docs/troubleshooting.md` if needed to keep all three components aligned.
   - Validate with `just ci`, `just plugin test` (TSan), and on Linux `nix develop .#obs --command just plugin ci`.

Public API: minor breaking on invalid inputs (`@moq/obs` rejects non-`SceneTarget` strings at runtime and rejects cleartext URL userinfo; `obs-moq` rejects cleartext URL userinfo). Wire: none.

## Related

- [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950) - upstream issue to expose canonical MoQ URL/origin validation via `moq-ffi` so `plugin/src/moq-url.h` can eventually delete its hand-rolled parser
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - retires `moq.sh`'s default build path once `cpp-v*` releases ship
