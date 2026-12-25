# [S] Drop curl from ingest/Dockerfile with --healthcheck and pin CloudFormation source fallback

## Goal

`ingest/Dockerfile` drops `curl` (~25–35 MB of C libraries and CVE surface) from its `debian:bookworm-slim` runtime image by probing `/healthz` with `moq-ingest --healthcheck`, aligns its builder Rust tag with `rust-toolchain.toml`, and `ingest/deploy/aws/cloudformation.yaml` pins its from-source fallback ref instead of cloning floating `main`.

## Plan

Decided 2026-12-25 (maintainer, dependency audit):
- ✅ Add `moq-ingest --healthcheck` and drop `curl` from `ingest/Dockerfile`, align `rust:1.98.1-bookworm`, and pin the CloudFormation source fallback (rejected: keeping `curl` in the runtime image; dropping Docker/AWS cleanup).
- ✅ Expose the pinned from-source fallback ref as a `SourceRef` CloudFormation parameter with a pinned default (rejected: hardcoding the ref in UserData without a CloudFormation parameter).

Steps:

1. **Add `--healthcheck` mode to `moq-ingest` (`ingest/src/main.rs`).**
   - Add a `--healthcheck` boolean CLI flag (respecting `--admin-bind` / `MOQ_INGEST_ADMIN_BIND`, or reading `[admin].bind` when `--config` / `MOQ_INGEST_CONFIG` is passed, normalizing wildcard `0.0.0.0` / `::` to loopback `127.0.0.1` / `[::1]`).
   - Reuse the binary's existing `reqwest` client (zero new dependencies) with a short timeout (e.g. 2s) to `GET http://<loopback>:<port>/healthz`, exiting `0` on `200 OK` and non-zero with an error message on stderr otherwise.
   - Add an integration test in `ingest/tests/integration.rs` (or unit test against a bound `RunningServer`) verifying exit-success against a healthy server and non-zero exit when unreachable or non-200.

2. **Slim and align `ingest/Dockerfile`.**
   - Pin `FROM rust:1.98.1-bookworm AS builder` (matching `rust-toolchain.toml`).
   - Remove `curl` from `apt-get install` in the `debian:bookworm-slim` runtime stage (keeping `ca-certificates` for outbound HTTPS webhooks / RTMPS / MoQ TLS).
   - Change `HEALTHCHECK` to `CMD ["/usr/local/bin/moq-ingest", "--healthcheck"]`.

3. **Pin the AWS CloudFormation source-build fallback (`ingest/deploy/aws/cloudformation.yaml`).**
   - Add a `SourceRef` parameter (defaulting to a tagged release or explicit ref, with a clear description) and clone/checkout that exact ref (`git clone --depth 1 --branch "$SOURCE_REF"` or fetch/checkout commit SHA) instead of floating `git clone --depth 1 https://github.com/moq-dev/obs.git`.
   - Keep compatible with [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) / [moq-dev/obs#53](https://github.com/moq-dev/obs/pull/53) if merged first.

4. **Validation.**
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`), `cfn-lint` on `ingest/deploy/aws/cloudformation.yaml`, and a local `docker build -f ingest/Dockerfile .` + container healthcheck smoke test where Docker is available.

Public API: adds `--healthcheck` CLI flag to `moq-ingest` (`publish = false`) and `SourceRef` parameter to `ingest/deploy/aws/cloudformation.yaml`. Wire: none.

## Related

- [Add BuildKit Cargo cache mounts and .dockerignore for ingest/Dockerfile](/quest/m1/ingest-docker-cache.md) - also edits `ingest/Dockerfile`
- [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) - also edits `ingest/deploy/aws/cloudformation.yaml`
- [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) - migrates `ingest/src/main.rs` CLI parsing to `usage-rs`
