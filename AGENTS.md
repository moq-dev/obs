# moq-dev/obs

Native OBS Studio and edge RTMP(S) ingest for Media over QUIC (MoQ)—zero flag-day cutover, zero-disconnect rollback.

## Layout

- `plugin/` - `obs-moq` OBS 33+ C++ plugin (GPL-2.0-or-later): MoQ output, MoQ source, `moq_opus` audio encoder, and thin Qt dock over `moq-cpp` / `moq-ffi`.
- `js/` - `@moq/obs` TypeScript SDK (MIT OR Apache-2.0): OBS setup, control, and live stats over `obs-websocket`.
- `ingest/` - `moq-ingest` Rust server (MIT OR Apache-2.0): edge RTMP(S)-to-MoQ router/splitter, OBS 33 Enhanced Broadcasting config server, zero-disconnect failover/break-glass, plus Docker and AWS CloudFormation templates.
- `llms.txt` & `docs/troubleshooting.md` - coding-agent contract index and symptom-indexed runbook; keep synced with any CLI flag, settings key, route, or error message they name.

## Development

- Install [Quest](https://github.com/kixel-ai/quest/blob/main/SETUP.md) on `PATH`, then run `just ci` (`just gate`) inside `nix develop`. `just fix` formats everything.
- For plugin changes, `just ci` runs plain unit tests, TSan (`just plugin test`), and ASan/UBSan (`just plugin asan`). Linux also links the full plugin against OBS Studio and Qt6 and tests the dock offscreen (`nix develop .#obs --command just plugin ci`).
- `nix develop .#plugin-local` adds `uniffi-bindgen-cpp` for `MOQ_LOCAL` overrides. See [`ingest/demo/README.md`](ingest/demo/README.md) for the local MoQ vs. RTMP/HLS comparison stack and break-glass smoke test inside `nix develop .#demo`.
- `@moq/obs` follows upstream moq's semver: its minor always matches the `@moq/*` packages it depends on. Bump only the patch here. Hold breaking changes until moq cuts a new minor, and never bump the minor for them. `moq-ingest` keeps its own version. See [releasing](CONTRIBUTING.md#releasing-moqobs).
- Never mention customers, partners, or prospects in this public repository.

## Upstreams & Downstreams

- **Upstreams**: `moq-dev/moq` (`moq-rtmp`, `moq-net`, `moq-tokio`, `hang`, `moq-ffi`, `cpp/moq`, `@moq/clock`, `@moq/signals`), `moq-dev/kodecs`, `obsproject/obs-studio`, and `kixel-ai/quest`.
- **Downstreams**: private CDN fleet and dashboard.

Quests: before any work, run `quest context` and follow it, or read https://github.com/kixel-ai/quest/blob/main/docs/context.md where `quest` is not installed, unless this session already holds its rules.
