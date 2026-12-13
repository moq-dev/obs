# [S] Stop publishing incoming RTMP stream keys as public MoQ broadcast names in moq-ingest defaults

## Goal

`ingest/config.example.toml` and `ingest/deploy/aws/cloudformation.yaml` no longer default the MoQ `broadcast` to `{app}/{stream_key}.hang`. Today that default makes every broadcaster's secret ingest key part of a public MoQ broadcast path and of `/v1/streams` and logs (`Destination::Moq::redacted_endpoint()` prints `[broadcast=...]`). That contradicts `ingest/README.md`'s "Stream keys ... are redacted from every response and log line".

## Plan

Found by review of https://github.com/moq-dev/obs/pull/83, whose `ingest/examples/*.toml` already use a fixed broadcast with a non-wildcard route.

Decided 2026-12-13 (maintainer, `/quest-run`):

- **Default broadcast naming:** ✅ single-channel default (rejected: a `{stream_key_hash}` interpolation, which adds a config feature; documenting the exposure only, which leaves keys public).

Implementation guidance:

- Change `ingest/config.example.toml` to match one placeholder incoming stream key (no `"*"`) and publish a fixed MoQ broadcast that contains no stream key, like `ingest/examples/*.toml`.
- Change `ingest/deploy/aws/cloudformation.yaml`'s generated default config the same way; coordinate with the open AWS hardening draft (https://github.com/moq-dev/obs/pull/53) that also edits this template.
- In `ingest/README.md`, point multi-broadcaster setups at `[webhook].route_url`, which returns a per-stream broadcast name, and keep the redaction claim true.
- Keep the config-parsing test over `config.example.toml` and `examples/*.toml` passing, and add an assertion that no example's MoQ `broadcast` interpolates `{stream_key}`.

Public API: none (example configs and docs only). Wire: none.
