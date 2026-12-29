# Eliminate API and contract misuse

## Goal

Replace documented prose rules and silent failure modes across `plugin/` (`obs-moq`), `js/` (`@moq/obs`), and `ingest/` (`moq-ingest`) with compile-time, parse-time, startup-time, or synchronous fail-closed API contracts, taking clean breaking changes while the repository is pre-1.0.

## Plan

Scoped from the 2026-12-28 anti-misuse API and contract audit (`quest-plan/anti-misuse-apis`, decided under `/quest-afk`). Every child quest lands independently in parallel with zero cross-quest `## Required` blockers. None of the existing `quest/m1/*` or `quest/m2/*` quests are undercut; landing the `plugin/` breaking settings cleanup before `/quest/m1/plugin-cpp-release-archive.md` cuts the first prebuilt binary release avoids migrating binary users later.

- Deferred or dropped from this sweep:
  - Requiring `admin.token` whenever `admin.bind` is non-loopback in `moq-ingest` (dropped: `ingest/deploy/aws/cloudformation.yaml` binds `0.0.0.0:8080` for NLB `/healthz` probes even when `AdminToken` is empty and `AllowedAdminCidr` restricts admin traffic; enforcing a token on non-loopback would break `/healthz`-only VPC deployments or pull speculative CloudFormation IaC churn against `VISION.md`; keep the existing startup warning).
  - Hard-rejecting standby-only static routes in `moq-ingest` (dropped to startup warning: `ingest/deploy/aws/cloudformation.yaml` allows backup-only stacks with `RtmpBackupUrl` and default `RtmpBackupRole=standby`, which would crash-loop under a hard `Config::validate()` error).
  - Peeling `?jwt=` into persisted `bearer_token` in `MoQ Source` (dropped: unlike `MoQService`, `MoQSource` has no in-band token renewal, and persisting a peeled token breaks pasting a renewed `?jwt=` URL and leaks the old token across `SetInputSettings` URL changes; enforcing cleartext and malformed `?jwt=` rejection directly in `MoQValidateRelayUrl` closes the security gap without token-lifetime regressions).
  - Clearing `moq_service` `bearer_token` inside `MoQService::Update` when `server` changes origin (dropped: libobs merges `SetStreamServiceSettings` via `obs_data_apply` before `Update` runs, so the service cannot distinguish an omitted key from a caller switching regional relay origins with the same organization JWT; `@moq/obs` and `MoQDock` already send `bearer_token` explicitly, while origin-scoping `insecure_tls_origin` eliminates the invisible cross-relay TLS downgrade).
  - Adding `AbortSignal` to `Obs.start()` / `Obs.stop()` in `@moq/obs` (dropped: OBS 33 rejects `StopStream` with code 501 during an inactive initial MoQ dial, so aborting `start()` cannot stop the dial in OBS and would mislead callers).
  - Enforcing a `.hang` suffix on MoQ broadcast names (dropped: `moq-net` permits arbitrary valid paths, including bare names and empty broadcast names when embedded in the relay URL).
  - Replacing `moq-source.cpp` catalog ranking and audio-switch trimming (already tracked in `/quest/m1/simplify/source-selection-upstream.md`).
  - Retiring `browser-source/` after measurement (already tracked in `/quest/m1/browser-source-cef-benchmark.md`).
  - Serving OBS Enhanced Broadcasting config from `moq-ingest` (already tracked in `/quest/m1/ingest-enhanced-broadcasting.md`).
