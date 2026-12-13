# [L] Add WHIP ingest and teeing to moq-ingest

## Goal

`moq-ingest` accepts incoming WHIP (RFC 9725) publishes and tees live streams to MoQ relays and outbound Bearer-authenticated WHIP providers (such as Amazon IVS Real-Time Stages and Cloudflare Stream WHIP), with failure isolation, break-glass control, and token redaction.

## Plan

Split out of [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md).

Why this is `[L]` and requires WHIP-in alongside WHIP-out: verified in upstream `moq-webrtc` (`rs/moq-webrtc/src/client/whip.rs:41-49`), WebRTC/WHIP carries **Opus** audio only (not AAC) and requires video with no B-frames. Standard RTMP encoders (H.264 + AAC) cannot tee audio to WHIP without transcoding, whereas OBS 30+'s built-in WHIP output (and Enhanced-RTMP Opus with B-frames disabled) already produce WebRTC-compatible media.

Implementation guidance:

- **Upstream pin & crate**: once [moq-dev/moq#11525](https://github.com/moq-dev/moq/issues/11525) lands, bump the `moq-dev/moq` revision in `ingest/Cargo.toml` and add `moq-webrtc` (`default-features = false`, mounting WHIP routes onto `moq-ingest`'s existing Axum stack via `moq_webrtc::whip::accept` and dialing out via `moq_webrtc::Client::publish`).
- **In-process origin fanout**: bridge incoming WHIP publishes (`moq_webrtc::whip::accept`) into a per-stream `moq_net::origin::Producer` (reusing the same origin fanout pattern as [Add SRT ingest and forwarding to moq-ingest](/quest/m1/ingest-srt-forwarding.md) if already landed) and fan out to `kind = "moq"` and `kind = "whip"` sinks. When an RTMP publish targets a `kind = "whip"` leg, fail loud if the stream carries unsupported codecs (such as AAC audio) rather than silently dropping audio.
- **Additive config, webhook, and target schema**:
  - Optional `[whip]` listener section (`bind`, `udp_bind`, `public_addr`, `max_streams`) accepting `POST /whip/{path}` (with Bearer token forwarded to `[webhook].route_url` or matched against static routes) and `DELETE` teardown.
  - Additive `Destination::Whip` (`kind = "whip"`, `url`, optional `bearer_token`) with strict redaction of `bearer_token` and URL queries/userinfo in `redacted_endpoint()`, logs, and `/v1/streams`.
  - Integrate WHIP sinks into `StreamSession` health tracking, reconnect backoff, `/v1/break-glass` group overrides, `/v1/streams/{id}/targets`, and Prometheus metrics.
- **Provider examples & docs**: add generic tested example configs under `ingest/examples/` for Amazon IVS Real-Time Stages (`https://global.whip.live-video.net` + Bearer token) and Cloudflare Stream WHIP (`https://live.cloudflare.com/live/v1/whip/<uid>` + Bearer token), documenting UDP/ICE port requirements and codec constraints (Opus + no B-frames).
- **Verification**: loopback integration tests covering WHIP-in → MoQ + WHIP-out (with Bearer auth check, `307` redirect, and `DELETE` teardown), break-glass disable/restore on the WHIP leg, loud error on RTMP AAC → WHIP target, and redaction assertions confirming Bearer tokens never appear in `/v1/streams` or logs.

Public API: additive `[whip]` listener config, `kind = "whip"` target fields, and optional WHIP auth fields on the routing webhook contract in `moq-ingest`. Wire: none.

## Waiting

- Maintainer: confirm whether and how to support WHIP teeing in `moq-ingest` (WebRTC/WHIP requires Opus audio and zero B-frames, so stock RTMP H.264+AAC cannot tee audio to WHIP without transcoding; stock OBS WHIP to MoQ already works via `moq import webrtc`).
  - WHIP ingest + WHIP outbound teeing via shared local origin (`[L]`), failing loud on incompatible RTMP codecs (Recommended) - enables zero-transcode OBS WHIP side-by-side teeing between MoQ and real-time WHIP providers
  - Outbound WHIP targets only (E-RTMP Opus / video-only RTMP-in to MoQ + WHIP-out, `[M]`) - avoids adding HTTP/UDP/ICE listener surface to `moq-ingest`, but excludes standard OBS WHIP publishers and RTMP AAC audio
  - Drop WHIP teeing from `moq-ingest` - rely on `moq import webrtc` for OBS WHIP to MoQ until demand for self-hosted WHIP-to-WHIP teeing is proven
- moq-dev/moq: [moq-dev/moq#11525](https://github.com/moq-dev/moq/issues/11525) — `moq_webrtc::Client::publish` (`rs/moq-webrtc/src/client/whip.rs:52-78`) lacks `Authorization: Bearer <token>` support, cross-host `307` redirect auth preservation (needed for global WHIP endpoints like IVS Real-Time), and RFC 9725 `DELETE` teardown. Check that the issue is closed on `moq-dev/moq` `main`, then bump the `moq` pin in `ingest/Cargo.toml`.

## Related

- [Add tested RTMP(S) provider tee examples (IVS, Mux, Cloudflare Stream) to moq-ingest](/quest/m1/vendor-tee-presets.md) - RTMP(S) provider examples split from the same original quest
- [Add SRT ingest and forwarding to moq-ingest](/quest/m1/ingest-srt-forwarding.md) - shares the in-process `moq_net::origin` fanout pattern if both land
