# [S] Reuse moq-ingest Linux release binaries in Docker image builds and slim audit.yml

## Goal

Eliminate duplicate release compilations of `moq-ingest` (compiling all 355 Rust crates twice for Linux `amd64` and `arm64`, burning ~12 redundant runner-minutes per release run and ~24 minutes with a pre-tag dry-run) by reusing the `Binary (linux)` release binaries in the GHCR Docker image build, and slim the weekly `audit.yml` workflow so it does not download the full `.#rust` Nix shell just for `cargo deny`.

Non-goals: restoring mutable `actions/cache` artifacts into tag-triggered release builds (rejected to match `release-js.yml`'s `no-cache` supply-chain security posture and `zizmor`'s `cache-poisoning` audit), moving `release-ingest.yml` or `audit.yml` onto self-hosted runners, or breaking standalone `docker build -f ingest/Dockerfile .` from source.

## Plan

Measured baseline (`release-ingest` run `52170070574` + dry-run `52169145575`):
- `Binary (x86_64-unknown-linux-gnu)`: 7m51s; `Binary (aarch64-unknown-linux-gnu)`: 6m02s; `Binary (aarch64-apple-darwin)`: 7m58s; `Image (amd64)`: 6m18s; `Image (arm64)`: 5m30s (~33.6 runner-minutes per run).
- `.github/workflows/release-ingest.yml` compiles `moq-ingest` from scratch in `binary` (Amazon Linux 2023 / glibc 2.34) and compiles the same `amd64` and `arm64` binaries a second time in `image` via `ingest/Dockerfile`.
- `.github/workflows/audit.yml` installs Nix and downloads the full `.#rust` devShell weekly only to execute `cargo deny --locked check advisories`.

Steps:

1. **Reuse Linux release binaries in `release-ingest.yml`'s `image` job.**
   - Add a runtime-only packaging stage/target in `ingest/Dockerfile` (or a dedicated `ingest/Dockerfile.release` sharing the same runtime setup, keeping `docker build -f ingest/Dockerfile .` defaulting to the full multi-stage source build for local self-hosters) that copies the prebuilt `moq-ingest` binary extracted from the `binary` job artifact (Amazon Linux 2023 links against glibc 2.34, forward-compatible with `debian:bookworm-slim`'s glibc 2.36).
   - Update `release-ingest.yml`'s `image` job to depend on `binary`, download the matching `binary-<target>` tarball, extract `moq-ingest`, build the runtime image cleanly with no mutable cache restoration, run the `--config /config.toml --check-config` smoke check, and push by digest as today.

2. **Slim `.github/workflows/audit.yml`.**
   - Run `cargo deny --locked check advisories` without downloading the full `.#rust` Nix closure (e.g., `nix shell nixpkgs#cargo-deny --command ...` or a tiny `devShells.audit` / pinned `EmbarkStudios/cargo-deny-action`), keeping `actionlint` and `zizmor --offline .github` clean.

3. **Validation.**
   - Run `just ci` (`actionlint`, `zizmor --offline .github`, `format`, `quest-check`).
   - Verify local `docker build -f ingest/Dockerfile .` still builds from source, and verify via a `workflow_dispatch` dry-run of `release-ingest.yml` after landing that `image` packages and smoke-checks the reused Linux binaries without compiling Rust a second time.

Public API: none. Wire: none.
