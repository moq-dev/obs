# [S] Slim sh/check-contracts.sh by removing troubleshooting message scraping

## Goal

Cut the brittle 3-language source-interpolation regex emulator (`messages()`, the `upstream[...]` allowlist, and the `docs/troubleshooting.md` table-message matcher) out of `sh/check-contracts.sh`, keeping only the durable, low-churn gates: `RISK.md` high-risk workflow coverage and public name verification (`moq-ingest` CLI flags, `MOQ_INGEST_*` env vars, HTTP routes, OBS IDs, and plugin settings) across `llms.txt` and `docs/troubleshooting.md`.

Non-goals: reverting `RISK.md`'s High workflow list, deleting `sh/check-contracts.sh` entirely, or weakening the public CLI/route/OBS-ID/settings or `RISK.md` checks.

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`):
- ✅ Slim `sh/check-contracts.sh` to `RISK.md` workflow coverage and `llms.txt` / `docs/troubleshooting.md` public name validation while deleting the `messages()` source-interpolation regex emulator and `upstream[...]` allowlist (rejected: reverting `#267` and `#276` completely; keeping all 296 lines as-is). Error-message and TOML-key sync is intentionally left to the concise `AGENTS.md` doc-sync rule (already retained in PR `#273`) rather than regex-scraping internal variable names across TS/Rust/C++.

Steps:

1. **Delete troubleshooting message scraping (`sh/check-contracts.sh`).**
   - Remove `messages()`, the `BEGIN` `tracks`/`upstream` allowlist, the `FILENAME == "docs/troubleshooting.md" && /^\|/` table-cell message lookup, and `js/src/*.ts` from the `gawk` input list (only `ingest/src/**/*.rs` and `plugin/src/*.{cpp,h,mm}` define the checked public names).
   - Keep:
     - Public name extraction (`cli`, `routes`, `plugin`) and mention/completeness checks for `llms.txt` and `docs/troubleshooting.md` (preserving `#276`'s section scoping for `--long-flags` and plugin-setting contexts).
     - The `llms.txt` size budget check if `#273` (`quest/m0/trim-agent-context-and-docs.md`) has already merged.
     - The `RISK.md` high-risk workflow coverage check unchanged.
   - Update the inline fixture harness in `sh/check-contracts.sh` to drop `js/src` setup and verify the remaining public-name checks and `RISK.md` check cleanly.

2. **Trim unnecessary gate trigger paths (`quest.toml`).**
   - Remove `"js/src/"` from `[tests.contracts]` `paths` in `quest.toml` since `sh/check-contracts.sh` no longer reads `js/src/`.

3. **Validation.**
   - Run `just ci` (`contracts`, `format`, `quest-check`).
   - Confirm in scratch mutations that a stale CLI flag, env var, route, OBS ID, plugin setting, or unlisted High workflow still fails `sh/check-contracts.sh`, while renaming internal JS/C++/Rust variables or formatting strings no longer breaks it.

Public API: none. Wire: none.

## Related

- [Remove macOS Browser Source runtime probe and deprecate BrowserStallError](/quest/m0/js-remove-browser-stall-probe.md) - removes `const PROBE` in `js/src/obs.ts` that `messages()` previously scraped
- [Trim agent context, de-state VISION.md, and condense llms.txt](/quest/m0/trim-agent-context-and-docs.md) - adds a byte budget for `llms.txt` in `sh/check-contracts.sh` (preserve it if already merged)
