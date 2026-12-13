# [M] Add vendor-tee presets (IVS, Mux, Cloudflare Stream, SRT/WHIP) to moq-ingest

## Goal

`moq-ingest` ships documented, tested configuration presets and examples for splitting live contribution between MoQ and major RTMP(S)/SRT/WHIP ingest providers (Amazon IVS, Mux, Cloudflare Stream).

## Plan

Migrated from `moq-dev/moq-ingest#2`. The [comparison demo](/ingest/demo/README.md) covers local dual-active evaluation.

- Add example configs and target presets for Amazon IVS, Mux, and Cloudflare Stream RTMP(S) endpoints under `ingest/`.
- Support SRT ingest/forwarding (with passphrase handling) and WHIP teeing where needed for real-time provider comparison.
- Keep all docs, configs, and examples strictly generic.

Public API: additive config fields in `moq-ingest`. Wire: none.
