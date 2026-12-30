# [XS] Tag ingest-v0.2.0 and verify release artifacts

## Goal

Publish `moq-ingest v0.2.0` from the merged version bump, verify its GitHub Release tarballs and multi-arch GHCR images, update the versioned documentation examples, and delete this quest.

## Plan

Step 2 follows the version bump in this PR. Follow “Releasing `moq-ingest`” in `CONTRIBUTING.md` after maintainer approval.

1. Confirm the merged bump commit is on `origin/main` and `ingest/Cargo.toml` declares `0.2.0`.
2. Push tag `ingest-v0.2.0` at that commit and verify `.github/workflows/release-ingest.yml` succeeds.
3. Confirm the GitHub Release contains all three tarballs and verify anonymous `docker pull` / `podman pull` for `ghcr.io/moq-dev/moq-ingest:v0.2.0` and `:latest` on `linux/amd64` and `linux/arm64`, including `--version` and `--check-config` smoke checks.
4. Update the three `0.1.0` examples in `ingest/README.md` to `0.2.0` for the Docker image pin, tarball `VERSION`, and CloudFormation `BinaryUrl`, then delete this quest.

## Waiting

- Maintainer (action): Approve pushing ingest-v0.2.0 and publishing moq-ingest v0.2.0 (GitHub Release tarballs and multi-arch GHCR images) after this bump PR merges to main.
