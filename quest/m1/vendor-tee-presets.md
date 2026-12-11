# [M] Add vendor-tee presets (IVS, Mux, Cloudflare Stream, SRT/WHIP) and comparison demo to moq-ingest

## Goal

`moq-ingest` ships documented, tested configuration presets and examples for splitting live contribution between MoQ and major RTMP(S)/SRT/WHIP ingest providers (Amazon IVS, Mux, Cloudflare Stream), plus an optional lightweight side-by-side latency and webhook comparison demo harness for self-hosted evaluations.

## Plan

Migrated from `moq-dev/moq-ingest#2`.

- Add example configs and target presets for Amazon IVS, Mux, and Cloudflare Stream RTMP(S) endpoints under `ingest/`.
- Support SRT ingest/forwarding (with passphrase handling) and WHIP teeing where needed for real-time provider comparison.
- Add a lightweight, self-hosted side-by-side comparison harness (latency + break-glass webhook triggers) with zero hosted CDN dependencies.
- Keep all docs, configs, and examples strictly generic.

Public API: additive config fields in `moq-ingest`. Wire: none.
