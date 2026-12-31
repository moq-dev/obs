# [S] Trim agent context, de-state VISION.md, and condense llms.txt

## Goal

Once mechanical guards replace the dev-shell, macOS-Xcode, doc-sync, and `RISK.md` prose rules, cut `AGENTS.md` down to only non-mechanical, high-signal facts (~12 lines), strip stale and stateful status tracking from `VISION.md`, condense `llms.txt` back to a compact contract index with a size budget in `sh/check-contracts.sh`, and move niche dev-shell pointers to `CONTRIBUTING.md` and `plugin/justfile`.

Non-goals: modifying Quest-managed `.agents/skills/` or `.claude/skills/` stubs, adding a `CLAUDE.md` shim, adding subdirectory `AGENTS.md` files, or duplicating rules already enforced by `quest context`, `quest hook`, or `just ci`.

## Required

- [Guard nix dev-shell MOQ_ env exports and macOS Xcode builds](/quest/m0/dev-shell-obs-moq-env-prefix.md) - replaces the `MOQ_*` dev-shell and macOS-Xcode prose mechanically before removing prose
- [Gate llms.txt, troubleshooting.md, and RISK.md workflow coverage in just ci](/quest/m0/docs-and-risk-contract-guards.md) - replaces the `llms.txt` and `docs/troubleshooting.md` sync prose in `AGENTS.md` mechanically before removing it

## Waiting

- Maintainer: approve the planned slimming of `AGENTS.md` and `VISION.md` before implementation
  - Apply the full slimming pass below (Recommended) - deletes every rule now enforced mechanically by `just ci` / build scripts, trims `AGENTS.md` to ~12 lines, strips stale/stateful tracking from `VISION.md` (`obsproject/obs-studio#12911` merged, `#246` closed), condenses `llms.txt` with a mechanical size budget, and moves `.#plugin-local` to `CONTRIBUTING.md`
  - Trim `VISION.md`, `llms.txt`, and `CONTRIBUTING.md` only, leaving `AGENTS.md` untouched - removes doc bloat and staleness without changing always-loaded agent rules

## Plan

Decided 2026-12-31 (audit of repo context, PRs `#178`–`#262`, cross-host Claude/Codex transcripts, and mechanical-guards-over-prose direction):
- ✅ Delete prose rules from `AGENTS.md` once mechanical guards replace them (`llms.txt`/`docs/troubleshooting.md` sync via `sh/check-contracts.sh`, macOS Xcode-outside-nix via `plugin/sh/preset.sh` & `plugin/build.sh`, `MOQ_*` dev-shell collision via `OBS_MOQ_*` + `plugin/sh/check.sh`, `.#plugin-local` via `plugin/sh/moq.sh`'s existing error) rather than duplicating guarded behavior in always-loaded context (rejected: keeping prose rules alongside mechanical guards).
- ✅ Keep `AGENTS.md` as a single root file without subdirectory `AGENTS.md` files (rejected: splitting three small components across multiple `AGENTS.md` files).
- ✅ Keep only the non-mechanical half of `@moq/obs` semver in `AGENTS.md` (holding breaking API changes until upstream `moq` cuts a new minor; `js/release.sh` already enforces the minor pin) and the 1-line confidentiality safeguard for external/unhooked agents without `quest` installed (rejected: dropping both, which cannot be gated locally without leaking private names or brittle API diffing).

Steps:

1. **Slim `AGENTS.md` (~12 lines, keeping only non-mechanical, high-signal facts).**
   - Keep the 1-line repo summary and the 3-line `plugin/` / `js/` / `ingest/` layout.
   - Drop the `llms.txt` & `docs/troubleshooting.md` sync prose (now enforced mechanically by `[tests.contracts]` in `quest.toml`), the repeated Quest installation URL, the `just ci` plugin-test breakdown (already in `quest.toml` / `plugin/justfile`), and `.#plugin-local` / `.#demo` pointers (`plugin/sh/moq.sh` already directs callers to `.#plugin-local`, and `.#demo` is in `CONTRIBUTING.md`).
   - Condense `## Development` to three short lines:
     - `Run just ci (just gate) inside nix develop; just fix formats everything.`
     - `Hold breaking @moq/obs API changes until upstream moq cuts a new minor (js/release.sh enforces the minor pin); moq-ingest versions independently.`
     - `Never mention customers, partners, or prospects in this public repository.`
   - Condense `## Upstreams & Downstreams` to the ownership boundary (`moq-dev/moq` and `moq-dev/kodecs` own transport, mux, codecs, and canonical URL validation—upstream shared logic instead of reimplementing here; `Downstreams: private CDN fleet and dashboard`) without enumerating crate/package lists visible in manifests.
   - Keep the trailing `Quests:` fallback line for unhooked harnesses.

2. **Move niche dev-shell pointers to `CONTRIBUTING.md` and `plugin/justfile`.**
   - Add a brief `.#plugin-local` (`uniffi-bindgen-cpp` for `MOQ_LOCAL` overrides) note under `## Prerequisites` in `CONTRIBUTING.md` (beside `.#obs` and `.#demo`) and in `plugin/justfile`'s header comment.

3. **De-state `VISION.md`.**
   - Remove stale items (`obsproject/obs-studio#12911` is already merged; `moq-dev/obs#246` is already closed) and strip point-in-time verification matrices, OBS point versions (`32.2.2`, `33.0.3`), PR numbers (`#222`, `moq-dev/demos#39`), milestone names (`m1`/`m2`), and specific upstream issue IDs (`#14950`, `#13830`, `#14955`), leaving those tracked in `quest/`, `ingest/README.md`, and `docs/browser-source-cef-benchmark.md`.
   - Preserve all durable strategy: Endgame, Bold Bets direction, Proof/Blast Radius/Pruning principles, and Anti-Goals.

4. **Condense `llms.txt` back into a compact contract index and gate its budget.**
   - Trim duplicated `moq-ingest` validation minutiae (currently ~5.5 KB across lines 66–81) and verbose `@moq/obs` probe/validation paragraphs (lines 51–58) down to crisp API/flag/route/key summaries with links to `ingest/README.md`, `js/README.md`, and `docs/troubleshooting.md`.
   - Add a concrete size/line budget check for `llms.txt` in `sh/check-contracts.sh` (set with modest headroom above the trimmed index, e.g., <= 8 KB) so future PRs keep it concise instead of turning it back into a spec dump.

5. **Validation.**
   - Run `just ci` (`format`, `quest-check`, `contracts`).
   - Verify no broken Markdown links or stale references remain across `AGENTS.md`, `VISION.md`, `CONTRIBUTING.md`, and `llms.txt`.

Public API: none (docs, agent context, and `llms.txt` budget gate only). Wire: none.
