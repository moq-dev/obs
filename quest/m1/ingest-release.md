# [M] Publish moq-ingest release binaries and multi-arch GHCR Docker images

## Goal

Publish prebuilt `moq-ingest` release tarballs (`x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu`, `aarch64-apple-darwin`) on GitHub Releases (without taking the repository's "Latest" badge from `obs-moq`) and multi-arch (`linux/amd64`, `linux/arm64`) Docker images to `ghcr.io/moq-dev/moq-ingest` on `ingest-v*` tags via `.github/workflows/release-ingest.yml`, so operators and AWS CloudFormation (`BinaryUrl`, Amazon Linux 2023 glibc 2.34) deploy `moq-ingest` without compiling Rust from source.

Non-goals: splitting `ingest/` out of `moq-dev/obs`, publishing `moq-ingest` to crates.io, or adding new AWS CloudFormation features beyond `/quest/m0/aws-nlb-security-group.md` (further AWS IaC expansion is paused until real deployment demand).

## Plan

Decided 2026-12-27 (`quest-plan/first-principles-roadmap`):
- ✅ Ship `moq-ingest` release binaries and multi-arch GHCR Docker images while keeping `ingest/` in `moq-dev/obs` for now and pausing further AWS IaC expansion beyond `#174` (rejected: splitting `ingest/` out into a separate repository now; leaving `moq-ingest` without release automation).

Steps:

1. **Add `.github/workflows/release-ingest.yml`.**
   - Trigger on `push.tags: ["ingest-v*"]` and `workflow_dispatch` (dry-run build without publishing), never on `pull_request` (matching `.github/workflows/release-js.yml`).
   - Run on GitHub-hosted runners (`ubuntu-24.04` for `x86_64-unknown-linux-gnu`, `ubuntu-24.04-arm` for `aarch64-unknown-linux-gnu`, `macos-15` for `aarch64-apple-darwin`) per the public-release runner policy; pin every GitHub Action by commit SHA.
   - Build the two Linux release binaries (`x86_64-unknown-linux-gnu` and `aarch64-unknown-linux-gnu`) inside an `amazonlinux:2023` container (glibc 2.34, matching `ingest/deploy/aws/cloudformation.yaml`'s AL2023 AMI floor; do not link against `ubuntu-24.04`'s glibc 2.39 or Debian bookworm's glibc 2.36) using the toolchain version pinned in `rust-toolchain.toml`, and smoke-test the extracted binary inside `amazonlinux:2023` (`moq-ingest --check-config` against `ingest/config.example.toml`).
   - On tag pushes, verify the tagged commit is reachable from `origin/main` and matches `ingest/Cargo.toml`'s `version` (`ingest-v<version>`).
   - Build `cargo build --release --locked -p moq-ingest` for each target and package flat tarballs `moq-ingest-v<version>-<target>.tar.gz` containing `moq-ingest`, `LICENSE-MIT`, and `LICENSE-APACHE` (compatible with `ingest/deploy/aws/cloudformation.yaml`'s `BinaryUrl` `.tar.gz` extractor, which looks for `moq-ingest`).
   - Build and push a multi-arch (`linux/amd64`, `linux/arm64`) container image from `ingest/Dockerfile` to `ghcr.io/moq-dev/moq-ingest` tagged with `v<version>` and `latest` (`push: true` only on tag pushes with `packages: write`; `push: false` on `workflow_dispatch`).
   - Create/publish the GitHub Release for `ingest-v<version>` with `--latest=false` (so ingest releases never take the repository's "Latest" release badge from `obs-moq`), attaching the three tarballs (`contents: write` scoped strictly to the release job).

2. **Update docs and risk classification (`ingest/README.md`, `CONTRIBUTING.md`, `RISK.md`, `llms.txt`).**
   - Document installing via `docker pull ghcr.io/moq-dev/moq-ingest:latest`, downloading prebuilt release tarballs, and passing the `aarch64-unknown-linux-gnu` release URL to CloudFormation's `BinaryUrl` parameter in `ingest/README.md`.
   - Document the `ingest-v<version>` release flow alongside `@moq/obs` in `CONTRIBUTING.md`, including verifying GHCR package visibility is public after the first push so anonymous `docker pull` succeeds.
   - Add `.github/workflows/release-ingest.yml` to the `High` tier in `RISK.md`.
   - Check `llms.txt` for any install/release references that should stay aligned.

3. **Validation.**
   - Run `just ci` (including `actionlint` and `zizmor --offline .github`).
   - Verify the `moq-ingest` tarball extracts cleanly into a single `moq-ingest` binary matching `ingest/deploy/aws/cloudformation.yaml`'s `BinaryUrl` unpack logic and executes cleanly in `amazonlinux:2023`.
   - After merge, run a `workflow_dispatch` dry-run to verify all three binary targets (including the `amazonlinux:2023` smoke check) and the multi-arch container build succeed before tagging the first `ingest-v*` release; after the first tag publish, verify `ghcr.io/moq-dev/moq-ingest` package visibility is public with an unauthenticated `docker pull`.

Public API: none (adds `ingest-v*` GitHub Release tarballs and `ghcr.io/moq-dev/moq-ingest` container images). Wire: none.

## Related

- [Give the ingest NLB a security group](/quest/m0/aws-nlb-security-group.md) - final planned CloudFormation hardening before pausing further AWS IaC expansion
