# [L] Add WHIP ingest and teeing to moq-ingest

## Goal

`moq-ingest` accepts incoming WHIP (RFC 9725) publishes and tees live streams to MoQ relays and outbound WHIP providers (both Bearer-authenticated endpoints such as Amazon IVS Real-Time Stages and path-secret endpoints such as Cloudflare Stream WHIP), with failure isolation, break-glass control, and full URL-path/token redaction.

## Plan

Split out of [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md).

Why this is `[L]` and requires WHIP-in alongside WHIP-out: verified in upstream `moq-webrtc` (`rs/moq-webrtc/src/client/whip.rs:41-49`), WebRTC/WHIP carries **Opus** audio only (not AAC) and requires video with no B-frames. Standard RTMP encoders (H.264 + AAC) cannot tee audio to WHIP without transcoding, whereas OBS 30+'s built-in WHIP output (and Enhanced-RTMP Opus with B-frames disabled) already produce WebRTC-compatible media.

Implementation guidance (if approved by the maintainer; if both SRT and WHIP are approved, factor the shared in-process `moq_net::origin` fanout bridge into a prerequisite quest first):

- **Upstream pin & crate**: once [moq-dev/moq#11525](https://github.com/moq-dev/moq/issues/11525) lands, bump the `moq-dev/moq` revision in `ingest/Cargo.toml` and add `moq-webrtc` (`default-features = false`, mounting WHIP routes onto `moq-ingest`'s existing Axum stack via `moq_webrtc::whip::accept` and dialing out via `moq_webrtc::Client::publish`).
- **In-process origin fanout**: bridge incoming WHIP publishes (`moq_webrtc::whip::accept`) into a per-stream `moq_net::origin::Producer` and fan out to `kind = "moq"` and `kind = "whip"` sinks. When an RTMP publish targets a `kind = "whip"` leg, fail loud if the stream carries unsupported codecs (such as AAC audio) rather than silently dropping audio.
- **Additive config, webhook, and target schema**:
  - Optional `[whip]` listener section (`bind`, `udp_bind`, `public_addr`, `max_streams`) accepting `POST /whip/{path}` (with Bearer token forwarded to `[webhook].route_url` or matched against static routes) and `DELETE` teardown.
  - Additive `Destination::Whip` (`kind = "whip"`, `url`, optional `bearer_token`). Because providers such as Cloudflare Stream embed the publish secret directly in the URL path (`https://customer-<code>.cloudflarestream.com/<secret>/webRTC/publish`), `Destination::redacted_endpoint()` must strip path segments as well as `bearer_token`, query strings, and userinfo (e.g. logging only `scheme://host[:port]`) so neither path secrets nor bearer tokens can leak into `/v1/streams` or logs.
  - Integrate WHIP sinks into `StreamSession` health tracking, reconnect backoff, `/v1/break-glass` group overrides, `/v1/streams/{id}/targets`, and Prometheus metrics.
- **Provider examples & docs**: add generic tested example configs under `ingest/examples/` for Amazon IVS Real-Time Stages (`https://global.whip.live-video.net` + `bearer_token` with `307` regional redirect) and Cloudflare Stream WHIP (`https://customer-<code>.cloudflarestream.com/<secret>/webRTC/publish`, path-secret URL without `bearer_token`), documenting UDP/ICE port requirements and codec constraints (Opus + no B-frames).
- **Verification**: loopback integration tests covering WHIP-in → MoQ + WHIP-out (both Bearer-authenticated with `307` redirect and path-secret URLs, plus `DELETE` teardown), break-glass disable/restore on the WHIP leg, loud error on RTMP AAC → WHIP target, and redaction assertions confirming neither Bearer tokens nor path-embedded secrets appear in `/v1/streams` or logs.

Public API: additive `[whip]` listener config, `kind = "whip"` target fields, and optional WHIP auth fields on the routing webhook contract in `moq-ingest`. Wire: none.

## Waiting

- Maintainer: confirm whether and how to support WHIP teeing in `moq-ingest` (WebRTC/WHIP requires Opus audio and zero B-frames, cannot reuse `moq-ingest`'s FLV-tag fanout bus, and adds HTTP/UDP/ICE listener surface alongside `moq-relay` + `moq import webrtc`).
  - Drop WHIP teeing from `moq-ingest` for now (Recommended) - keep `moq-ingest` focused as a lean RTMP(S) edge splitter and rely on `moq import webrtc` for OBS WHIP to MoQ until self-hosted WHIP-to-WHIP teeing demand is proven
  - WHIP ingest + WHIP outbound teeing via shared local origin (`[L]`), failing loud on incompatible RTMP codecs - enables zero-transcode OBS WHIP side-by-side teeing between MoQ and real-time WHIP providers
  - Outbound WHIP targets only (E-RTMP Opus / video-only RTMP-in to MoQ + WHIP-out, `[M]`) - avoids adding HTTP/UDP/ICE listener surface to `moq-ingest`, but excludes standard OBS WHIP publishers and RTMP AAC audio
- moq-dev/moq: [moq-dev/moq#11525](https://github.com/moq-dev/moq/issues/11525) — `moq_webrtc::Client::publish` (`rs/moq-webrtc/src/client/whip.rs:52-78`) lacks `Authorization: Bearer <token>` support, cross-host `307` redirect auth preservation (needed for global WHIP endpoints like IVS Real-Time), and RFC 9725 `DELETE` teardown. Check that the issue is closed on `moq-dev/moq` `main`, then bump the `moq` pin in `ingest/Cargo.toml`.

## Related

- [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md) - RTMP(S) provider examples split from the same original quest
- [Add SRT ingest and forwarding to moq-ingest](/quest/m1/ingest-srt-forwarding.md) - would share a prerequisite in-process `moq_net::origin` fanout refactor if both are approved
