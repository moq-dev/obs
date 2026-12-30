# [XS] Release moq-ingest v0.2.0 with Enhanced Broadcasting and fail-closed hardening

## Goal

Bump `moq-ingest` to `0.2.0` and publish `ingest-v0.2.0` (three GitHub Release tarballs and multi-arch `ghcr.io/moq-dev/moq-ingest:v0.2.0` / `:latest` Docker images) so broadcasters and platforms can deploy OBS Studio 33 Enhanced Broadcasting (`#200`), fail-closed config/admin/routing validation (`#207`, `#210`), and the verified `m0` priming/outage fixes from prebuilt artifacts without compiling Rust from source.

Non-goals: adding new `moq-ingest` features, changing the release workflow targets, or taking the repository's "Latest" GitHub release badge (which stays reserved for `obs-moq`).

## Plan

Decided 2026-12-29 (autonomous long-term direction follow-up to `#212`):
- ✅ Queue a dedicated `moq-ingest v0.2.0` release quest gated on the `m0` priming/validation fixes and `m1` live OBS 33 verification so Enhanced Broadcasting ships in prebuilt binaries and GHCR images as soon as it is verified (rejected: leaving Enhanced Broadcasting unreleased on `main` without a tracked release quest).

Follow "Releasing `moq-ingest`" in `CONTRIBUTING.md` (`.github/workflows/release-ingest.yml` enforces `Require the tag on main`, so the version bump lands on `main` before tagging):

1. **Bump `moq-ingest` to `0.2.0` on `main`.**
   - Update `version` in `ingest/Cargo.toml` from `0.1.0` to `0.2.0` and refresh `Cargo.lock`.
   - Run `just ci`, and run `.github/workflows/release-ingest.yml` via `workflow_dispatch` dry-run to confirm all three binary targets (`x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu`, `aarch64-apple-darwin`) and both Docker image smoke checks pass.
   - Land the version-bump PR on `main` (rewriting this quest to step 2 if tagging runs after merge).

2. **Tag `ingest-v0.2.0` on `main` and verify published artifacts.**
   - Push tag `ingest-v0.2.0` pointing to the `0.2.0` commit on `main` and wait for `.github/workflows/release-ingest.yml` to finish.
   - Confirm GitHub Release `ingest-v0.2.0` contains all three tarballs and did not take the repository's "Latest" badge.
   - Confirm anonymous `docker pull` / `podman pull` works for `ghcr.io/moq-dev/moq-ingest:v0.2.0` (and `:latest`) on both `linux/amd64` and `linux/arm64` and runs `--version` / `--check-config` cleanly.
   - Update the three versioned `0.1.0` examples in `ingest/README.md` (Docker image pin, tarball `VERSION`, and CloudFormation `BinaryUrl`) to `0.2.0` and delete this quest.

Public API: none (version bump and release publication of changes already landed on `main`). Wire: none.

## Required

- [Fix moq-ingest multitrack priming, routing-outage handling, and typed admin validation](/quest/m0/ingest-multitrack-priming-and-validation-fixes.md) - fixes multitrack standby priming, routing outage handling, and admin validation before release
- [Verify OBS Studio 33 Enhanced Broadcasting end-to-end against moq-ingest](/quest/m1/ingest-enhanced-broadcasting-obs33-verification.md) - verifies Enhanced Broadcasting against stock OBS 33 before cutting `v0.2.0`
