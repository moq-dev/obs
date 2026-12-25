# [S] Ship <2-minute cross-platform install quickstarts, troubleshooting runbook, and agent-first llms.txt

## Goal

Give streamers and coding agents self-contained in-repo documentation that produces a verified working stream in under 2 minutes across every supported path (`obs-moq` plugin, stock OBS + local RTMP/WHIP bridge, `@moq/obs`, and `moq-ingest`), a symptom-based troubleshooting runbook covering all common OS/network/auth/OBS failures, and a concise `llms.txt` plus exact JSON/API schemas for agents.

Non-goals: editing external `doc.moq.dev` docs (owned in `moq-dev/moq`), AWS day-1/day-2 SSM/RTMPS runbooks (owned by [Document AWS day-1/day-2 operations in ingest/README.md](/quest/m0/aws-ops-docs.md)), or social-media / promotional posts.

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Keep install steps, symptom-indexed troubleshooting (`docs/troubleshooting.md`), and agent schemas (`llms.txt`, `ingest/README.md`, `js/README.md`, `plugin/README.md`) directly in `moq-dev/obs` while linking to `doc.moq.dev/bin/obs` for hosted guides (rejected: deferring all user install and troubleshooting docs exclusively to external `doc.moq.dev`).

Steps:

1. **End-user install instructions and verification in `plugin/README.md`.**
   - Document the OBS Studio runtime minimum as the `major.minor` of the `obs-studio` pin in `plugin/buildspec.json` (`32.2+` today, moving with that pin whenever `buildspec.json` advances, because `libobs/obs-module.c` rejects modules compiled against a newer `major.minor` via `MODULE_INCOMPATIBLE_VER` and ignores only the patch version), and note explicitly that macOS prebuilt bundles target Apple Silicon (`arm64`) only.
   - Add exact per-OS install directories and first-load steps for Windows (`C:\ProgramData\obs-studio\plugins` + SmartScreen note), macOS (`~/Library/Application Support/obs-studio/plugins` + `xattr -dr com.apple.quarantine` when unsigned), and Linux (`~/.config/obs-studio/plugins/` + Flatpak sandbox note), plus how to open **Docks → MoQ** and verify `[obs-moq]` loaded in **Help → Log Files**.
   - Reconcile release/install links across `README.md`, `plugin/README.md`, `js/src/obs.ts`, and `docs/browser-source-cef-benchmark.md`.

2. **<2-minute copy-paste quickstarts with playback verification in `README.md`.**
   - Update the stock-OBS local RTMP bridge and WHIP quickstarts to use verifiable commands (public `https://cdn.moq.dev/anon` or local `moq-relay`), reconcile broadcast naming across `README.md`, `plugin/README.md`, and `js/README.md` (clarifying URL path vs broadcast field and `.hang` conventions), and include an explicit playback check so both streamers and agents can confirm frames arrived end to end.
   - Link `docs/troubleshooting.md` and `llms.txt` prominently from `README.md`.

3. **Symptom-based troubleshooting runbook (`docs/troubleshooting.md`).**
   - Cover concrete symptoms and resolutions grounded in the codebase:
     - Plugin does not appear in OBS (**Docks → MoQ** hidden, OBS version mismatch, Apple Silicon vs Intel, macOS Gatekeeper quarantine, Windows SmartScreen/wrong plugin path, Linux Flatpak or shared library mismatch).
     - Connection fails or stays reconnecting (UDP blocked vs WebSocket fallback, diagnosing transport via logs/stats, certificate trust / self-signed local relays, `SSLKEYLOGFILE` unset with keylog enabled).
     - Auth failures (`Unauthorized` / `Forbidden` / `Expired`, `?jwt=` vs bearer token field, cleartext `http://`/`ws://`/`tcp://` refusal).
     - Capturing `RUST_LOG` diagnostics on Linux, macOS, and Windows (noting that `moq-ffi` Rust `tracing` output goes to `stderr` rather than OBS's **Help → Log Files** until [moq-dev/moq#14074](https://github.com/moq-dev/moq/issues/14074) lands).
     - Shared recording encoder error ("already running without a bitrate cap" → separate Recording Encoder from Stream Encoder).
     - `MoQ Source` black video / silent audio (initial connect failure / Reconnect button, unsupported codec, OBS audio disabled, B-frames/keyframe wait).
     - `@moq/obs` browser connection errors (OBS **Tools → WebSocket Server Settings**, Chrome `loopback-network` permission prompt, Safari `ws://` mixed-content block, profile-reload requiring a second OBS profile).
     - `moq-ingest` ingest/failover failures (`no matching route` vs webhook rejection vs `max_streams`, failover timing under QUIC/WebSocket idle timeout — explaining that `failover_after_ms` begins only after QUIC's 10 s / WebSocket's 30 s idle timeout detects a blackhole — and break-glass verification).

4. **Agent-first reference (`llms.txt`, `ingest/README.md`, `js/README.md`, `AGENTS.md`).**
   - Add root `llms.txt` indexing: component map, quickstart commands, exact `obs-websocket` plugin contract (`streamServiceType: "moq_service"`, `inputKind: "moq_source"`, settings keys `server`/`key`/`bearer_token`/`url`/`broadcast`), `@moq/obs` methods/errors, `moq-ingest` CLI flags / `MOQ_INGEST_*` env vars / Admin HTTP routes, and links to `docs/troubleshooting.md` and `plugin/MIGRATE.md`.
   - In `ingest/README.md`, document exact JSON schemas for `GET /v1/streams` (`StreamView`/`TargetView`), `PUT /v1/streams/{id}/targets` (`{"targets": [...]}`), `TargetState` enum values, `--check-config` (once [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md) lands), and all Prometheus metric names from `ingest/src/metrics.rs`.
   - In `js/README.md`, add OBS **Tools → WebSocket Server Settings** setup instructions (enabling the server and copying the password from **Show Connect Info**) and note `configure()`'s second-profile requirement only if [Fix @moq/obs first-run encoder inheritance, single-profile reload, and setup errors](/quest/m0/js-first-run-ergonomics.md) has not yet landed.

5. **Validation.**
   - Cross-check every documented CLI flag, env var, JSON field, `obs-websocket` key, error string, and Prometheus metric name against source files.
   - Run `just ci` (`format`, `quest-check`).

Public API: none (docs only). Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - publishes the release archives these install docs point to
- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - adds the Linux tarball referenced by Linux install instructions
- [Document AWS day-1/day-2 operations in ingest/README.md](/quest/m0/aws-ops-docs.md) - owns the AWS CloudFormation ops section of `ingest/README.md`
- [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md) - adds `TargetState::Failed`, `moq_ingest_webhook_errors_total`, and `--check-config`
- [Fix @moq/obs first-run encoder inheritance, single-profile reload, and setup errors](/quest/m0/js-first-run-ergonomics.md) - removes the single-profile reload limitation and matches `libobs`'s `major.minor` loader floor against `PLUGIN_OBS`
- [Export declarative obs-moq and moq-ingest Nix flake packages](/quest/m1/nix-flake-packages.md) - adds declarative Nix/NixOS install paths
