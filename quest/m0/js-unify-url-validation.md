# [S] Unify @moq/obs URL validation and close WHIP and multitrack bypasses

## Goal

Consolidate the four separate URL parsers in `js/src/obs.ts` (`parseEndpoint`, `browserEndpoint`, `validateWhipUrl`, and inline `new URL` inside `validateMultitrack`) onto one shared strict endpoint parser (`parseEndpoint`), closing verified validation bypasses in WHIP (`https:/@example.com/whip`, `\u0085`) and Enhanced Broadcasting `ingest_endpoints` (missing `rtmp:`/`rtmps:` scheme check, missing whitespace/backslash rejection, single-slash empty userinfo), and remove the `""` → `null` `MultitrackVideoConfigOverride` sentinel hack in `#configure`.

Non-goals: touching `plugin/src/moq-url.h` (tracked in `/quest/m1/simplify/url-validation-upstream.md`), changing `@moq/obs` public TypeScript types, or rejecting valid GoLiveAPI `url_template` placeholders such as `rtmps://live.example/app/{stream_key}`.

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`):
- ✅ Unify `@moq/obs` URL validation on `parseEndpoint`, close the verified WHIP and multitrack bypasses, and clean up `#configure`'s `MultitrackVideoConfigOverride` sentinel (rejected: leaving four ad-hoc URL parsers in `js/src/obs.ts`).

Steps:

1. **Route all endpoint URL validators through `parseEndpoint` (`js/src/obs.ts`).**
   - Generalize `parseEndpoint(value, field)` so every endpoint validator (`validateRelayUrl`, `validateRtmpServer`, `validateWhipUrl`, `browserEndpoint`, and `validateMultitrack`'s `endpoint.url_template`) shares the same raw-string checks for whitespace/backslashes/`\u0085`, `URL.parse`, empty userinfo (`/^[^:]+:\/*:?@/`), and fragments.
   - Update `validateWhipUrl` to use `parseEndpoint`, closing single-slash empty-userinfo (`https:/@example.com/whip`) and `\u0085` bypasses while preserving HTTPS / loopback HTTP and bearer-token rules.
   - Update `browserEndpoint` to reuse `parseEndpoint` for whitespace/backslash/`\u0085`, empty-userinfo, and fragment checks while preserving its HTTPS / loopback HTTP and no-userinfo/no-query rules.
   - Update `validateMultitrack` `ingest_endpoints[].url_template` validation to use `parseEndpoint`, require `rtmp:` or `rtmps:` with a non-empty hostname (matching `ingest/src/multitrack.rs`), and reject userinfo, query strings, fragments, whitespace, backslashes, and empty userinfo while continuing to accept valid `{stream_key}` templates like `rtmps://live.example/app/{stream_key}`.

2. **Remove the `MultitrackVideoConfigOverride` sentinel hack (`js/src/obs.ts`).**
   - Type `reload` in `#configure` as `[string, string, string | null][]` so clearing `MultitrackVideoConfigOverride` pushes `null` directly instead of pushing `""` and special-casing `name === "MultitrackVideoConfigOverride" && !multitrack` when writing parameters.

3. **Add property and unit test coverage (`js/src/obs.test.ts`).**
   - Extend `fast-check` property tests and unit tests to cover:
     - WHIP URLs with single-slash empty userinfo (`https:/@example.com/whip`), `:@`, whitespace, backslashes, `\u0085`, and fragments.
     - Multitrack `ingest_endpoints[].url_template` with non-RTMP schemes (`file:///etc/passwd`, `https://...`, `http://...`), leading/trailing/embedded whitespace or backslashes, single-slash empty userinfo (`rtmps:/@live.example/app/{stream_key}`), and valid `rtmp://`/`rtmps://` templates with `{stream_key}`.
     - Existing `#configure` multitrack clear/set reload behavior.
   - Sync `js/README.md` / `llms.txt` only if any documented validation rule wording needs tightening.

4. **Validation.**
   - Run `just ci` (`ts-tsc`, `ts-test`, `ts-biome`, `ts-pack`, `contracts`, `format`).

Public API: minor validation tightening only (rejects malformed WHIP URLs and non-RTMP/whitespace/empty-userinfo `multitrack.ingest_endpoints` URLs before OBS RPCs). Wire: none.
