# moq-dev/obs

Backwards compatibility with existing OBS Studio clients, shipping both client-side and server-side components to help broadcasters and platforms migrate to Media over QUIC (MoQ).

## Layout

- `plugin/` - OBS Studio C++ plugin (`obs-moq`, GPL-2.0-or-later): MoQ output, MoQ source, Qt dock, and advanced settings dialog over `moq-cpp` / `moq-ffi`.
- `js/` - `@moq/obs` TypeScript package (MIT OR Apache-2.0): browser-side one-click OBS Studio setup and live stats over `obs-websocket` for both MoQ and RTMP(S) destinations.
- `browser-source/` - unpublished `@moq/watch` OBS Browser Source spike page (MIT OR Apache-2.0), benchmarked in `docs/browser-source-cef-benchmark.md`; never a dependency of `@moq/obs`.
- `ingest/` - `moq-ingest` Rust server (MIT OR Apache-2.0): self-hosted RTMP(S) ingest router and splitter for edge RTMP-to-MoQ conversion and zero-disconnect RTMP(S) failover, plus Docker and AWS CloudFormation deployment templates.
- `docs/troubleshooting.md` - symptom-indexed runbook for the plugin, `@moq/obs`, and `moq-ingest`.
- `llms.txt` - index for coding agents: components, quickstart commands, and exact settings keys, flags, and routes. Update it and the troubleshooting runbook with any flag, settings key, route, or error message they name.

## Development

- Install [Quest](https://github.com/kixel-ai/quest/blob/main/SETUP.md) on the host so `quest` is on `PATH`, then run `just ci` (or `just gate`) inside `nix develop` to run every gate check in `quest.toml`.
- `just fix` formats Nix, shell, TOML, Rust, TypeScript, C++, and CMake files.
- `nix develop .#obs` adds full `obs-studio` on Linux for linking the real plugin (`just plugin ci`).
- Keep `plugin/buildspec.json`, `flake.nix` (`libobs-headers`), and `js/src/obs.ts` (`PLUGIN_OBS`) pinned to the same OBS release (`just plugin check` enforces this).
- Never mention customers, partners, or prospects in this public repository.

## Upstreams & Downstreams

- **Upstreams**: `moq-dev/moq` (`moq-rtmp`, `moq-mux`, `moq-net`, `moq-tokio`, `moq-ffi`, `cpp/moq`, `@moq/clock`, `@moq/signals`), `moq-dev/kodecs`, and `kixel-ai/quest`.
- **Downstreams**: `moq-dev/moq.pro` (private; CDN fleet & dashboard).

Quests: before any work, run `quest context` and follow it, or read https://github.com/kixel-ai/quest/blob/main/docs/context.md where `quest` is not installed, unless this session already holds its rules.
