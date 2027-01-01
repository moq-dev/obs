# Risk

`quest review` reads this file from the base branch to classify each PR as low, medium, or high risk.

## Tiers

High is any breaking public API or wire change, security boundary change, release/publish workflow edit, or agent-policy edit.

Medium is a backwards-compatible behavior change, bug fix, or additive feature.

Low is tests, docs, benchmarks, or quest plans with no shipped behavior impact.

## High

- `flake.nix` - defines the pinned toolchain and dev shell for `moq-dev/obs`
- `quest.toml` - defines the merge gate checks
- `ingest/deploy/` - AWS CloudFormation IAM, networking, and secret-delivery templates
- `js/release.sh` - publishes `@moq/obs` to npm from `.github/workflows/release-js.yml`
- `.github/workflows/release-ingest.yml` - publishes `moq-ingest` binaries to GitHub Releases and images to GHCR
- `ingest/release.sh` - builds the `moq-ingest` binaries that `.github/workflows/release-ingest.yml` publishes
- `.github/workflows/release-js.yml` - publishes `@moq/obs` to npm with trusted publishing
- `.github/workflows/nix-cache.yml` - publishes development shells to the Nix cache
- `.github/workflows/queue.yml` - delegates merge queue checks to the self-hosted build
- `.github/workflows/queue-build.yml` - runs merge queue checks on a self-hosted runner
- `plugin/build.sh` - builds and packages the OBS plugin
