# moq-dev/obs

Native OBS Studio and edge RTMP(S) ingest for Media over QUIC (MoQ)—zero flag-day cutover, zero-disconnect rollback.

## Layout

- `plugin/` - `obs-moq` OBS 33+ C++ plugin (GPL-2.0-or-later): MoQ output, MoQ source, `moq_opus` audio encoder, and thin Qt dock over `moq-cpp` / `moq-ffi`.
- `js/` - `@moq/obs` TypeScript SDK (MIT OR Apache-2.0): OBS setup, control, and live stats over `obs-websocket`.
- `ingest/` - `moq-ingest` Rust server (MIT OR Apache-2.0): edge RTMP(S)-to-MoQ router/splitter, OBS 33 Enhanced Broadcasting config server, zero-disconnect failover/break-glass, plus Docker and AWS CloudFormation templates.
- `llms.txt` & `docs/troubleshooting.md` - coding-agent contract index and symptom-indexed runbook; keep synced with any CLI flag, settings key, route, or error message they name.

## Development

- Run `just ci` (`just gate`) inside `nix develop`; `just fix` formats everything.
- Hold breaking `@moq/obs` API changes until upstream moq cuts a new minor (`js/release.sh` enforces the minor pin); `moq-ingest` versions independently.
- Never mention customers, partners, or prospects in this public repository.

## Upstreams & Downstreams

- **Upstreams**: `moq-dev/moq` and `moq-dev/kodecs` own transport, mux, codecs, and canonical URL validation; upstream shared logic instead of reimplementing it here. Also `obsproject/obs-studio` and `kixel-ai/quest`.
- **Downstreams**: private CDN fleet and dashboard.

Quests: before any work, run `quest context` and follow it, or read https://github.com/kixel-ai/quest/blob/main/docs/context.md where `quest` is not installed, unless this session already holds its rules.
