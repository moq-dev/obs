# [S] Stop publishing incoming RTMP stream keys as public MoQ broadcast names in moq-ingest defaults

## Goal

`ingest/config.example.toml` and `ingest/deploy/aws/cloudformation.yaml` no longer default the MoQ `broadcast` to `{app}/{stream_key}.hang`. Today that default makes every broadcaster's secret ingest key part of a public MoQ broadcast path and of `/v1/streams` and logs (`Destination::Moq::redacted_endpoint()` prints `[broadcast=...]`). That contradicts `ingest/README.md`'s "Stream keys ... are redacted from every response and log line".

## Plan

Found by review of https://github.com/moq-dev/obs/pull/83, whose `ingest/examples/*.toml` already use a fixed broadcast with a non-wildcard route.

## Waiting

- Maintainer: How should the wildcard default config name MoQ broadcasts without exposing incoming stream keys?
  - Single-channel default (Recommended) - match one placeholder incoming key and publish a fixed broadcast, like `ingest/examples/*.toml`, and point multi-broadcaster setups at `[webhook].route_url`; it adds no new code
  - Hashed key placeholder - add a `{stream_key_hash}` interpolation so wildcard routes keep working with per-key names; this adds a config feature
  - Document only - keep `{stream_key}` and drop the README's redaction claim for broadcasts; it leaves keys public
