# [S] Close URL and publisher-identity validation gaps in moq-ingest and @moq/obs

## Goal

Close verified URL validation and publisher-identity comparison gaps in `moq-ingest` (`ingest/src/target.rs`, `ingest/src/router.rs`) and `@moq/obs` (`js/src/obs.ts`) so invalid inputs fail closed consistently across every entry point and property tests cover them.

Non-goals: modifying `plugin/src/moq-url.h` (tracked for upstream replacement in `/quest/m1/simplify/url-validation-upstream.md`), creating a cross-language `test/url-vectors.json` harness (dropped in `#218`), or breaking valid documented provider URL shapes such as Cloudflare Stream's optional trailing slash (`rtmps://live.cloudflare.com:443/live/` with an explicit `stream_key`).

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Close the verified Rust and TypeScript URL-validation and publisher-identity gaps directly in each package's validator and property test suite while preserving valid provider RTMP URL shapes (`rtmps://host/<app>/` with explicit `stream_key`) and leaving `plugin/src/moq-url.h` untouched for `moq-dev/moq#14950` (rejected: duplicating cross-language vector files dropped in `#218`; rejecting optional trailing slashes on explicit-key RTMP URLs, which breaks `ingest/examples/cloudflare-stream.toml`).

Steps:

1. **Harden target URL parsing and publisher identity in `moq-ingest` (`ingest/src/target.rs`, `ingest/src/router.rs`).**
   - Reject ASCII/Unicode whitespace in target URLs in `parse_target_json`, `RawTargetSpec::try_from`, and `expand_static_target` (matching `config.rs::parse_url` so `Url::parse` never silently strips tabs, spaces, or newlines).
   - In `Destination::resolve_moq`: reject URL fragments, and match `jwt` query keys after stripping `\t\r\n` and lowercasing (matching `@moq/obs` so `?JWT=` or `?j%09wt=` cannot bypass cleartext or duplicate-JWT checks).
   - In `Destination::resolve_rtmp`:
     - Reject userinfo on cleartext `rtmp://` URLs (matching `resolve_moq`'s cleartext credential rule).
     - Keep accepting at most one optional trailing slash after `<app>` when `stream_key` is set (matching `ingest/examples/cloudflare-stream.toml` and `resolves_provider_rtmp_url_shapes`), while rejecting empty path segments (such as `rtmps://host//app` or `rtmps://host/app//key` where `trim_matches('/')` currently produces a leading-slash key).
   - In `Destination::same_publisher`:
     - For `unix:` MoQ URLs, compare the decoded `path` query target (stripped of `jwt`) alongside the socket path instead of letting `clean_url` drop `?path=...` and collide distinct broadcasts on the same socket.
     - Normalize default port `:443` for non-special `moqt://` and `moql://` schemes (which `url::Url` does not normalize automatically) so `moqt://relay:443/live` and `moqt://relay/live` resolve to the same publisher slot.
   - Add `proptest` coverage in `ingest/src/target/test.rs` for `same_publisher` equivalence/distinctness (`unix:` paths, `moqt`/`moql` default ports, credential rotation) and whitespace/fragment/cleartext-RTMP/empty-segment/obfuscated-JWT rejection.

2. **Harden URL validation in `@moq/obs` (`js/src/obs.ts`).**
   - Apply the same raw-string whitespace/backslash and empty-userinfo (`@` in authority) guards already enforced by `browserEndpoint` and `validateWhipUrl` to `validateRelayUrl` and `validateRtmpServer`, and reject fragments on MoQ relay URLs and cleartext userinfo on `rtmp:` URLs—so malformed inputs reject before any OBS RPC instead of passing raw unnormalized strings (`String(url)`) to OBS.
   - Extend `fast-check` property tests in `js/src/obs.test.ts` covering raw-string whitespace/backslash/empty-userinfo/fragment/cleartext-RTMP inputs on `moq` and `rtmp` destinations.

3. **Validation.**
   - Update `llms.txt` if any documented URL rule changes.
   - Run `just ci` (`rust-clippy`, `rust-test`, `ts-biome`, `ts-tsc`, `ts-test`, `ts-pack`).

Public API: fail-closed validation rejects malformed target/relay URLs containing whitespace, backslashes, empty userinfo, fragments, empty path segments (`//`), or cleartext RTMP userinfo (preserving valid provider URLs including a single trailing slash after `<app>` when `stream_key` is set). Wire: none.

## Related

- [Replace plugin/src/moq-url.h URL and origin parsing with moq-ffi](/quest/m1/simplify/url-validation-upstream.md) - tracks the C++ plugin side upstream
