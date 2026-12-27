# [XS] Cut the first moq-ingest release

## Goal

Release `ingest-v0.1.0`, the first `moq-ingest` release, through `.github/workflows/release-ingest.yml` so anyone can install it from three tarballs on GitHub Releases or a public `ghcr.io/moq-dev/moq-ingest` image for `linux/amd64` and `linux/arm64`.

## Plan

Nothing is released yet. The workflow and docs are in place, but GitHub only runs a new workflow once it is on `main`, so its first run is left. Follow "Releasing `moq-ingest`" in `CONTRIBUTING.md`:

1. Run `release-ingest` by hand on `main` and fix any failing target.
2. Push the `ingest-v0.1.0` tag. Check that the release holds all three tarballs and did not take the "Latest" badge.
3. Make the GHCR package public, then check an anonymous `docker pull` on both architectures.

Then delete this quest.
