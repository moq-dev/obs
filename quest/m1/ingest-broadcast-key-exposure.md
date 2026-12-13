# [S] Stop publishing incoming RTMP stream keys as public MoQ broadcast names in moq-ingest defaults

## Goal

`ingest/config.example.toml` and `ingest/deploy/aws/cloudformation.yaml` no longer default the MoQ `broadcast` to `{app}/{stream_key}.hang`. Today that default makes every broadcaster's secret ingest key part of a public MoQ broadcast path and of `/v1/streams` and logs (`Destination::Moq::redacted_endpoint()` prints `[broadcast=...]`). That contradicts `ingest/README.md`'s "Stream keys ... are redacted from every response and log line".

## Plan

Found by review of https://github.com/moq-dev/obs/pull/83, whose `ingest/examples/*.toml` already use a fixed broadcast with a non-wildcard route.

Decided 2026-12-13 (maintainer, `/quest-run`):

- **Default broadcast naming:** ✅ single-channel default (rejected: a `{stream_key_hash}` interpolation, which adds a config feature; documenting the exposure only, which leaves keys public).

Implementation guidance:

- Change `ingest/config.example.toml` to match one placeholder incoming stream key (no `"*"`) and publish a fixed MoQ broadcast that contains no stream key, like `ingest/examples/*.toml`. Give its RTMP backup target its own provider `stream_key` instead of forwarding the incoming key in `.../app/{stream_key}`, and reword the comment above the static routes so `{stream_key}` belongs only in RTMP provider URLs, never in `broadcast`.
- Change `ingest/deploy/aws/cloudformation.yaml`'s generated static-route config the same way: add a `NoEcho` `IngestStreamKey` parameter that sets the route's `stream_key` (replacing the hardcoded `"*"`), change the `MoqTargetBroadcast` default to a fixed name that contains no key, and stop steering `RtmpBackupUrl`'s description toward `{stream_key}`. Coordinate with the open AWS hardening draft (https://github.com/moq-dev/obs/pull/53), which also edits this template.
- In `ingest/README.md`, point multi-broadcaster setups at `[webhook].route_url`, which returns a per-stream broadcast name; update the deploy example's backup URL that builds on `{stream_key}`; and keep the redaction claim true.
- Update `ingest/tests/examples.rs`: `default_example_config_routes_any_key` resolves the placeholder key instead of `"test"`, asserts a non-matching key is denied, and extends the existing resolved-broadcast check so the default example's broadcast never contains the key.

Public API: the CloudFormation template gains an `IngestStreamKey` parameter and changes the `MoqTargetBroadcast` default (deployments relying on the wildcard static route must set the key or use `RouteWebhookUrl`). Config schema and wire: none.
