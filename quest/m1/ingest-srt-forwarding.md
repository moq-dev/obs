# [L] Add SRT ingest and forwarding to moq-ingest

## Goal

`moq-ingest` accepts incoming SRT publishes (with optional AES-128 passphrase encryption) and forwards live streams to outbound SRT targets (such as Mux, Cloudflare Stream, and Amazon IVS) alongside MoQ and RTMP(S) legs, preserving failure isolation, failover, break-glass control, and credential redaction.

## Plan

Split out of [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md).

Why this is `[L]`: today `moq-ingest`'s internal fanout bus (`ingest/src/stream.rs`, `ingest/src/sink.rs`, `ingest/src/cache.rs`) carries `Arc<moq_rtmp::Message>` FLV tags exclusively, whereas upstream `moq-srt` (pure Rust on `kodecs-srt`, zero `libsrt`/`ffmpeg`) bridges MPEG-TS to and from a `moq_net::origin::Producer`/`Consumer` via `moq-mux`.

Implementation guidance (if approved by the maintainer; if both SRT and WHIP are approved, factor the shared in-process `moq_net::origin` fanout bridge into a prerequisite quest first):

- **Upstream pin & crate**: once [moq-dev/moq#11524](https://github.com/moq-dev/moq/issues/11524) lands, bump the `moq-dev/moq` revision in `ingest/Cargo.toml` (past `31f8d02d`) and add `moq-srt` (inheriting handshake-outcome splitting and credential log redaction).
- **In-process origin fanout**:
  - Keep verbatim RTMP→RTMP forwarding unchanged when the incoming session is RTMP and the target is `kind = "rtmp"`.
  - Introduce a per-stream in-process `moq_net::origin::Producer` bridged once from the incoming publish (`moq_rtmp::Import` for RTMP-in; `moq_srt::Server` for SRT-in) so `kind = "moq"`, `kind = "srt"` (`moq_srt::Client::publish`), and cross-protocol SRT→RTMP (`moq_rtmp::Client::publish`) sinks share one demuxed broadcast without per-sink re-demuxing.
- **Additive config, webhook, and target schema**:
  - Optional `[srt]` listener section (`bind`, `latency_ms`, optional default `passphrase`, `max_streams`) routing incoming SRT connections through `Router` (static routes or `[webhook].route_url`, with webhook able to supply per-stream passphrase before `Publish::handshake` completes).
  - Additive `Destination::Srt` (`kind = "srt"`, `url = "srt://host:port"`, `stream_id`, optional `passphrase`, optional `latency_ms`) with DNS resolution before dialing and strict redaction of both `passphrase` and `stream_id` in `redacted_endpoint()`, logs, and `/v1/streams`.
  - Integrate SRT sinks into `StreamSession` health reporting, automatic failover, `/v1/break-glass` group overrides, `/v1/streams/{id}/targets` make-before-break cutover, and Prometheus metrics.
- **Provider examples & docs**: add generic tested example configs under `ingest/examples/` and document Mux (`srt://global-live.mux.com:6001`), Cloudflare Stream (`srt://live.cloudflare.com:778`), and Amazon IVS (`srt://<ingest-id>.srt.live-video.net:9000` with channel passphrase) SRT stream-id and passphrase usage, plus UDP port exposure notes for Docker/CloudFormation.
- **Verification**: loopback integration tests covering RTMP-in → MoQ + SRT-out, SRT-in → MoQ + SRT-out/RTMP-out, AES-128 passphrase match and mismatch refusal, mid-stream failover/break-glass to a standby SRT leg, and redaction assertions confirming passphrases and stream IDs never appear in `/v1/streams` or logs.

Public API: additive `[srt]` listener config, `kind = "srt"` target fields, and optional SRT fields on the routing webhook contract in `moq-ingest`. Wire: none.

## Waiting

- Maintainer: confirm whether and how to add SRT to `moq-ingest` (neither SRT nor WHIP can reuse `moq-ingest`'s verbatim FLV-tag fanout bus, so adding SRT introduces a second in-process `moq_net::origin` fanout pipeline, UDP listener surface, and CloudFormation UDP exposure alongside `moq-relay` + `moq import srt` / `moq export srt`).
  - Drop SRT from `moq-ingest` for now (Recommended) - keep `moq-ingest` focused as a lean RTMP(S) edge splitter and compose SRT via `moq import srt` / `moq export srt` until self-hosted SRT teeing demand is proven
  - Bidirectional SRT (`[srt]` listener + `kind = "srt"` outbound targets via shared local origin, `[L]`) - supports both OBS/hardware SRT contribution and SRT provider forwarding inside `moq-ingest`
  - Outbound SRT targets only (RTMP-in to MoQ + `kind = "srt"` targets, `[M]`) - skips `[srt]` listener, webhook passphrase handshake lookup, and UDP ingress exposure
- moq-dev/moq: [moq-dev/moq#11524](https://github.com/moq-dev/moq/issues/11524) — `moq_srt::Client::new` (`rs/moq-srt/src/dial.rs:51-56`) hardcodes `#!::r={resource},m=publish` and rejects `,`/`=`, which blocks dialing Mux, Cloudflare Stream, and Amazon IVS SRT endpoints. Check that the issue is closed on `moq-dev/moq` `main`, then bump the `moq` pin in `ingest/Cargo.toml`.

## Related

- [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md) - RTMP(S) provider examples split from the same original quest
- [Add WHIP ingest and teeing to moq-ingest](/quest/m1/ingest-whip-teeing.md) - would share a prerequisite in-process `moq_net::origin` fanout refactor if both are approved
