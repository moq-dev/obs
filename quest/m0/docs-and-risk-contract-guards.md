# [S] Gate llms.txt, troubleshooting.md, and RISK.md workflow coverage in just ci

## Goal

Convert two prose maintenance rules into a fast mechanical gate in `quest.toml` (`just ci`) so drift is caught automatically instead of relying on rules in `AGENTS.md`:
1. Verify `llms.txt` and `docs/troubleshooting.md` stay synced with CLI flags, `MOQ_INGEST_*` env vars, HTTP routes, OBS plugin IDs/settings keys, and repo-emitted error/status strings in `ingest/src/`, `plugin/src/`, and `js/src/`.
2. Bring `RISK.md` `## High` in line with its own tier rule for publish/release and self-hosted workflows and fail closed if any future privileged or self-hosted workflow in `.github/workflows/` is omitted from `RISK.md`.

Non-goals: editing `AGENTS.md` or `VISION.md`, trimming `llms.txt` content (handled in `/quest/m0/trim-agent-context-and-docs.md`), or adding new Nix dev shells or third-party linters.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` mechanical-guards-over-prose direction):
- ✅ Implement a fast POSIX/bash contract check script gated under `[tests.contracts]` (`dev_shell = "lint"`, `phase = "fast"`) in `quest.toml` covering both doc-contract sync and `RISK.md` workflow coverage so the prose rule in `AGENTS.md` can be deleted once this gate lands (rejected: keeping doc-sync and `RISK.md` hygiene as prose-only instructions; adding a new Nix dev shell or heavy parser dependency).
- ✅ Enforce `RISK.md`'s existing High-tier definition mechanically by adding the currently missing publish/queue workflows and `plugin/build.sh` to `RISK.md` `## High` alongside the gate (rejected: waiting on a separate PR to fix an existing contradiction inside `RISK.md`).

Steps:

1. **Close existing `RISK.md` `## High` coverage gaps.**
   - Add `.github/workflows/release-js.yml`, `.github/workflows/nix-cache.yml`, `.github/workflows/queue.yml`, `.github/workflows/queue-build.yml`, and `plugin/build.sh` under `## High` in `RISK.md` so the path list matches `RISK.md`'s tier rule for release/publish workflows and merge-queue/packaging scripts.

2. **Add a fast contract-guard script (`sh/check-contracts.sh`).**
   - **Ingest CLI flags, env vars, and HTTP routes:** extract `--*` flags and `MOQ_INGEST_*` env vars from `ingest/src/main.rs` and `.route("...", ...)` paths from `ingest/src/admin.rs` and `ingest/src/multitrack.rs`. Assert every defined flag, env var, and route appears in `llms.txt`, and every `moq-ingest` flag (`--*`), `MOQ_INGEST_*` var, or `/v1/...` route named in `llms.txt` or `docs/troubleshooting.md` still exists in `ingest/src/`.
   - **Plugin IDs and settings keys:** extract registered OBS IDs (`moq_service`, `moq_source`, `moq_opus`) and settings keys from `plugin/src/moq-service.cpp` and `plugin/src/moq-source.cpp` (including `bearer_token`, excluding UI-only info/button widgets such as `status` and `reconnect`). Assert every key and ID appears in `llms.txt`, and any plugin settings key named in `llms.txt` or `docs/troubleshooting.md` still exists in `plugin/src/`.
   - **Troubleshooting exact messages:** verify backticked repo-emitted dock/token/source error and status strings in `docs/troubleshooting.md`'s lookup tables still appear in `plugin/src/`, `js/src/`, or `ingest/src/`, with a small explicit allowlist only for upstream OBS or relay strings (such as `Unauthorized`, `Forbidden`, `authorization token expired`, and OBS log messages).
   - **`RISK.md` high-risk workflow coverage:** scan `.github/workflows/*.yml` and fail if any workflow requesting `id-token: write`, `packages: write`, or `contents: write`, using `self-hosted` runners, or calling a `self-hosted` workflow (such as `queue.yml`) is not listed under `## High` in `RISK.md`.

3. **Wire `[tests.contracts]` into `quest.toml`.**
   - Add `[tests.contracts]` with `tier = "gate"`, `phase = "fast"`, `dev_shell = "lint"`, scoped to `paths = ["llms.txt", "docs/troubleshooting.md", "RISK.md", ".github/workflows/", "sh/check-contracts.sh", "ingest/src/", "plugin/src/", "js/src/"]`, running `sh/check-contracts.sh`.
   - Ensure `sh/check-contracts.sh` is formatted cleanly by `shfmt` (`[tests.format]`).

4. **Validation.**
   - Run `just ci` (`format`, `quest-check`, `contracts`, and any touched suites).
   - Negatively test each guard class in a scratch check (temporarily mutating a flag/route/key, removing a workflow from `RISK.md`, and adding a stale troubleshooting string) to confirm `sh/check-contracts.sh` fails closed with actionable errors, then revert the scratch mutations.

Public API: none (adds CI contract checks and aligns `RISK.md` `## High` with its existing tier rule). Wire: none.

## Related

- [Trim agent context, de-state VISION.md, and condense llms.txt](/quest/m0/trim-agent-context-and-docs.md) - removes the replaced doc-sync prose from `AGENTS.md` and adds an `llms.txt` size budget to `sh/check-contracts.sh`
- [Sign and notarize obs-moq release builds for macOS and Windows](/quest/m2/plugin-signing.md) - future `.github/workflows/release.yml` will be enforced in `RISK.md` automatically by this gate
