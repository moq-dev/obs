# [XS] Release moq-ingest v0.2.1 and bump CloudFormation SourceRef

## Goal

Bump `moq-ingest` to `0.2.1`, publish `ingest-v0.2.1` (three GitHub Release tarballs and multi-arch `ghcr.io/moq-dev/moq-ingest:v0.2.1` / `:latest` Docker images) shipping `#235` (QSV bitrate cap), `#268` (URL and publisher-identity hardening), `#270` (publish admission, takeover, and RTMP drain hardening), and `/quest/m0/ingest-post-hardening-cleanup.md`, and then update `ingest/deploy/aws/cloudformation.yaml`'s `SourceRef` default and `ingest/README.md`'s versioned examples to `0.2.1`.

Non-goals: adding new `moq-ingest` features, changing the release workflow targets, or taking the repository's "Latest" GitHub release badge (which stays reserved for `obs-moq`).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`):
- ✅ Plan a `moq-ingest v0.2.1` release quest gated on `/quest/m0/ingest-post-hardening-cleanup.md` and update `cloudformation.yaml`'s `SourceRef` default alongside `ingest/README.md` once the `ingest-v0.2.1` commit lands on `main` (rejected: leaving `#235`, `#268`, and `#270` unreleased on `main` with CloudFormation pinned to `v0.2.0`).

Follow "Releasing `moq-ingest`" in `CONTRIBUTING.md` (`.github/workflows/release-ingest.yml` requires the tagged commit on `main`, so the version bump lands first, then tagging and the `SourceRef`/README update follow):

1. **Bump `moq-ingest` to `0.2.1` on `main`.**
   - Update `version` in `ingest/Cargo.toml` from `0.2.0` to `0.2.1` and refresh `Cargo.lock`.
   - Run `just ci`, and trigger `.github/workflows/release-ingest.yml` via `workflow_dispatch` dry-run to confirm all three binary targets (`x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu`, `aarch64-apple-darwin`) and both Docker image smoke checks pass.
   - Land the version-bump PR on `main` (rewriting this quest to step 2 if tagging runs after merge).

2. **Tag `ingest-v0.2.1` on `main`, verify artifacts, and bump `SourceRef` + docs.**
   - Push tag `ingest-v0.2.1` pointing to the `0.2.1` commit on `main` and wait for `.github/workflows/release-ingest.yml` to finish.
   - Confirm GitHub Release `ingest-v0.2.1` attaches all three tarballs, did not take the repository's "Latest" badge, and explicitly lists `#268`'s newly rejected malformed target URLs (cleartext `rtmp://` userinfo, empty RTMP path segments, MoQ URL fragments, and URL whitespace/backslashes) in the release notes so operators on `:latest` upgrading from `0.2.0` know what changed.
   - Confirm anonymous `docker pull` / `podman pull` works for `ghcr.io/moq-dev/moq-ingest:v0.2.1` (and `:latest`) on `linux/amd64` and `linux/arm64` and passes `--version` / `--check-config`.
   - Update `SourceRef`'s default SHA in `ingest/deploy/aws/cloudformation.yaml` to the `ingest-v0.2.1` commit SHA on `main`, update the four `0.2.0` references in `ingest/README.md` (Docker image pin, tarball `VERSION`, CloudFormation `BinaryUrl`, and `SourceRef` note) to `0.2.1`, run `just ci`, and delete this quest.

Public API: none (patch release of changes already landed on `main` plus CloudFormation default commit pin update; release notes call out `#268`'s stricter malformed-URL rejections). Wire: none.

## Required

- [Clean up moq-ingest Terminate.abort and Windows examples test](/quest/m0/ingest-post-hardening-cleanup.md) - lands the remaining `moq-ingest` cleanups before cutting `v0.2.1`
