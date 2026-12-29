# [S] Add shared cross-language URL oracle and mechanical infra/doc gates

## Goal

Eliminate cross-component security validation drift and unchecked infrastructure/doc surfaces by adding (1) a shared MoQ URL/JWT/origin differential vector corpus run by C++ (`obs-moq`), Rust (`moq-ingest`), and TypeScript (`@moq/obs`), (2) `cfn-lint` and `hadolint` fast-phase gates in `quest.toml` covering High-risk `ingest/deploy/aws/cloudformation.yaml` and `ingest/Dockerfile`, and (3) a mechanical `llms.txt` contract sync gate backing the CLI/route/settings-key subset of the docs-sync rule.

Non-goals: adding cold `nix build` derivations to `quest.toml` (per `quest context nix`), refactoring `ingest/demo/server.ts` ports for concurrent CI runs, or replacing upstream canonical URL validation (`moq-dev/moq#14950`).

## Plan

Decided 2026-12-29 (maintainer, `/quest-plan`):
- ✅ Add a shared C++/Rust/TS URL differential vector corpus plus `cfn-lint`, `hadolint`, and mechanical `llms.txt` contract checks to `quest.toml` (rejected: leaving URL rules independently duplicated across 3 test suites and keeping CloudFormation, Dockerfile, and `llms.txt` sync unchecked in the merge gate).

Steps:

1. **Create a shared cross-language URL/security vector corpus (`test/url-vectors.json`).**
   - Define structured vectors covering allowed/rejected relay schemes, cleartext userinfo and bearer-token refusal, `?jwt=` handling (explicitly marking intentional per-component semantics—e.g. `@moq/obs` rejecting `?jwt=` unconditionally vs. `obs-moq` peeling `?jwt=` on secure URLs vs. `moq-ingest` preserving `?jwt=` on encrypted relays and `unix:` decoded `path` queries), duplicate/NUL/whitespace JWT keys, TLS origin normalization (`:443`/`:80`, IPv6, backslashes, wildcards), and redaction outputs.
   - Load and execute `test/url-vectors.json` from `plugin/test/moq-url-test.h` (using a minimal zero-dependency flat-JSON reader in C++ without adding a third-party C++ JSON library), `ingest/src/target/test.rs`, and `js/src/obs.test.ts`.
   - Include `../test/url-vectors.json` in `nix/moq-ingest.nix`'s `lib.fileset.unions` so `nix build .#moq-ingest`'s sandboxed `cargo test` has access to the vector file.
   - Add `test/url-vectors.json` to `inputs` on `plugin-unit`, `rust-test`, and `ts-test` in `quest.toml` so editing any vector triggers all three suites.

2. **Gate CloudFormation and Dockerfile linting (`flake.nix`, `quest.toml`).**
   - Add a slim `devShells.infra-lint` in `flake.nix` containing `pkgs.python3Packages.cfn-lint` and `pkgs.hadolint`, and add `"devShells.infra-lint"` to `[repo] cache` in `quest.toml`.
   - Add fast-phase gate checks in `quest.toml`:
     - `[tests.cfn-lint]` (`tier = "gate"`, `phase = "fast"`, `dev_shell = "infra-lint"`, `paths = ["ingest/deploy/aws/"]`, `run = "cfn-lint ingest/deploy/aws/cloudformation.yaml"`).
     - `[tests.hadolint]` (`tier = "gate"`, `phase = "fast"`, `dev_shell = "infra-lint"`, `paths = ["ingest/Dockerfile"]`, `run = "hadolint ingest/Dockerfile"`).
   - Fix any legitimate `cfn-lint` or `hadolint` findings surfaced on existing files (only ignoring a specific rule with an inline rationale if it conflicts with an explicit repo design choice such as `ingest/Dockerfile`'s release stage).

3. **Gate mechanical `llms.txt` contract sync (`quest.toml`).**
   - Add a lightweight script/test (fast phase in `quest.toml`, scoped to `llms.txt` and the source files it reads) that extracts from source code—without duplicating a second hand-maintained list—and verifies `llms.txt` mentions:
     - every `moq-ingest` CLI flag and `MOQ_INGEST_*` env var from `ingest/src/main.rs`,
     - every HTTP route registered in `ingest/src/admin.rs` and `ingest/src/multitrack.rs`,
     - every `moq_service` and `moq_source` settings key in `plugin/src/moq-service.cpp` and `plugin/src/moq-source.cpp`,
     - every `ConnectReason` variant in `js/src/error.ts`.
   - Fix any drift found in `llms.txt`; keep `AGENTS.md`'s reminder for `docs/troubleshooting.md` and error messages intact (only narrowing wording if desired to note that `llms.txt` flags/routes/keys are mechanically checked).

4. **Validation.**
   - Run `just ci` (`--all` or touching each scoped path) and verify `nix build .#moq-ingest` (or `nix eval` + sandboxed build) so `nix/moq-ingest.nix`'s fileset change is proved alongside `cfn-lint`, `hadolint`, `llms-contract`, and all three language URL oracle runners.

Public API: none. Wire: none.

## Required

- [Close @moq/obs and obs-moq URL/scene edge cases and bound release/cache temp artifacts](/quest/m0/obs-plugin-url-and-cache-fixes.md) - aligns cleartext userinfo rejection across C++, Rust, and TS that `test/url-vectors.json` locks in

## Related

- [Model-check @moq/obs state machine and add fast-check property tests](/quest/m1/js-obs-reducer-model-check.md) - complements concrete differential vectors with randomized property checks
