# [S] Replace plugin/src/moq-url.h URL and origin parsing with moq-ffi

## Goal

Delete the hand-rolled C++ URL, JWT query, TLS origin, and URL redaction parser in `plugin/src/moq-url.h` (~416 lines) once `moq-ffi` / `moq-cpp` exposes canonical Rust implementations ([moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950)), eliminating C++/Rust URL parsing drift (IPv6 canonicalization, default port handling, WHATWG whitespace/userinfo rules, `unix:` path-query JWT peeling) and keeping `obs-moq` thin glue over Rust.

Non-goals: expanding `moq-url.h` before `moq-dev/moq#14950` ships (tracked locally in [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md)), or changing the plugin's user-facing settings keys (`insecure_tls`, `insecure_tls_origin`, `bearer_token`).

## Plan

Decided 2026-12-29 (autonomous long-term direction follow-up to `#212`):
- ✅ Track deleting `plugin/src/moq-url.h`'s hand-rolled C++ URL/origin/JWT parser in a dedicated simplification quest waiting on [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950), mirroring `quest/m1/simplify/source-selection-upstream.md` (rejected: filing `#14950` without a follow-up quest in `moq-dev/obs`, which leaves the ~400-line C++ parser in place indefinitely after upstream lands).

Steps:

1. **Bump `moq-ffi` / `moq-cpp` pin.**
   - Update `flake.nix` (or the published `cpp-v*` release pin once [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) has merged) to the `moq-dev/moq` release carrying [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950).

2. **Delegate `plugin/src/moq-url.h` to `moq-ffi` / `moq-cpp`.**
   - Replace `MoQDialScheme`, `MoQNormalizeTlsOrigin`, `MoQExtractTlsOrigin`, `MoQSameRelayOrigin`, `MoQInspectJwt`, `MoQValidateRelayUrl`, and `MoQRedactUrl*` in `plugin/src/moq-url.h` with `moq-ffi`'s canonical Rust inspection/validation/origin/redaction helper (`moq-dev/moq#14961` omits `extract_jwt`/`peel_jwt` per `#14585` and leaves OBS-specific cleartext-credential policy and `?jwt=` peeling as a thin C++ wrapper if still needed).
   - Preserve exact OBS UI error strings and `MoQService` / `MoQDock` / `MoQSource` credential-redaction and `insecure_tls_origin` scoping contracts.

3. **Trim superseded parser tests and validate (`plugin/test/moq-url-test.h`, `plugin/test/moq-unit-test.cpp`).**
   - Replace hand-rolled C++ parser edge-case unit tests with thin integration/contract assertions verifying the plugin's OBS settings/UI glue calls the Rust validator cleanly (including IPv6 canonicalization, default port normalization, cleartext userinfo rejection, and `unix:` JWT peeling).
   - Validate with `just ci`, `just plugin test` (TSan), and on Linux `nix develop .#obs --command just plugin ci`.

Public API: none (user-facing settings keys and behavior remain compatible; IPv6/RFC 3986 edge cases align with `moq-tokio`'s Rust URL parser). Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#14950](https://github.com/moq-dev/moq/issues/14950) (planned in [moq-dev/moq#14961](https://github.com/moq-dev/moq/pull/14961)) exposing canonical relay URL inspection, validation, duplicate/NUL `?jwt=` rejection, TLS origin normalization, and URL redaction in `moq-ffi` / `moq-cpp`, and publish a release carrying it (check with `gh issue view 14950 --repo moq-dev/moq --json state` and `gh release list --repo moq-dev/moq`).

## Related

- [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md) - applies the immediate local `moq-url.h` bugfixes prior to upstream delegation
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - updates how `moq-cpp` is pinned
