# [M] Add vendor-tee presets (IVS, Mux, Cloudflare Stream, SRT/WHIP) to moq-ingest

## Goal

`moq-ingest` ships documented, tested configuration presets and examples for splitting live contribution between MoQ and major RTMP(S)/SRT/WHIP ingest providers (Amazon IVS, Mux, Cloudflare Stream).

## Plan

Migrated from `moq-dev/moq-ingest#2`. Comparison demo harness split out into [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) (`Decided 2026-12-12 (maintainer, /quest-plan)`).

- Add example configs and target presets for Amazon IVS, Mux, and Cloudflare Stream RTMP(S) endpoints under `ingest/`.
- Support SRT ingest/forwarding (with passphrase handling) and WHIP teeing where needed for real-time provider comparison.
- Keep all docs, configs, and examples strictly generic.

Public API: additive config fields in `moq-ingest`. Wire: none.

## Related

- [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) - self-hosted side-by-side latency and break-glass comparison harness split from this quest
