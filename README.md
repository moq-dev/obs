# moq-dev/obs

Backwards compatibility with existing [OBS Studio](https://obsproject.com/) clients to migrate live contribution workflows to **Media over QUIC (MoQ)**.

This repository ships both the **client-side** and **server-side** components for adopting MoQ alongside existing OBS and RTMP(S) deployments:

| Component | Path | Purpose |
| --- | --- | --- |
| **OBS Studio plugin** (`obs-moq`) | [`plugin/`](plugin/) | Native MoQ output, MoQ source, and Qt dock for stock OBS Studio 32+ (H.264, HEVC, AV1, AAC, Opus). |
| **Browser setup SDK** (`@moq/obs`) | [`js/`](js/) | Configure a broadcaster's local OBS Studio from a web page over `obs-websocket` for MoQ or RTMP(S), read live stats, and add MoQ sources. |
| **Self-hosted RTMP(S) ingest router** (`moq-ingest`) | [`ingest/`](ingest/) | Edge RTMP(S)-to-MoQ converter and verbatim RTMP(S) splitter with per-stream routing webhooks, active-standby failover, zero-disconnect `/v1/break-glass`, Docker, and AWS CloudFormation templates. |

## Quickstart

Enter the Nix development shell (provides Rust, Bun, CMake, Qt6, FFmpeg, libobs headers, and prebuilt `moq-ffi`):

```sh
nix develop
just ci
```

See each component's README for usage and deployment instructions:

- [OBS Studio plugin (`plugin/README.md`)](plugin/README.md)
- [`@moq/obs` (`js/README.md`)](js/README.md)
- [`moq-ingest` (`ingest/README.md`)](ingest/README.md)

## License

Dual-licensed under [MIT](LICENSE-MIT) or [Apache-2.0](LICENSE-APACHE).

**Exception:** the OBS Studio plugin under [`plugin/`](plugin/) is licensed under **GPL-2.0-or-later** ([`plugin/LICENSE`](plugin/LICENSE)), because it links OBS Studio's GPL-2.0 `libobs`. Per GPLv2, its presence alongside `ingest/` and `js/` is mere aggregation and does not affect their MIT/Apache-2.0 licensing.
