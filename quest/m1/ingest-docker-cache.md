# [XS] Add BuildKit Cargo cache mounts and .dockerignore for ingest/Dockerfile

## Goal

Eliminate cold Cargo dependency redownloads and full-crate recompiles on incremental `docker build -f ingest/Dockerfile .` runs (and keep non-BuildKit contexts lean) by adding BuildKit Cargo registry/git/target cache mounts in `ingest/Dockerfile` and a repository `.dockerignore`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Include `ingest/Dockerfile` BuildKit caching as an independent `m1` quest alongside cross-platform CMake/buildspec speedups (rejected: deferring).

Steps:
- Add `# syntax=docker/dockerfile:1` at the top of `ingest/Dockerfile`.
- Update `RUN cargo build --release --locked -p moq-ingest` (`ingest/Dockerfile:9`) to use BuildKit cache mounts (`--mount=type=cache,target=/usr/local/cargo/registry/cache`, `--mount=type=cache,target=/usr/local/cargo/registry/index`, `--mount=type=cache,target=/usr/local/cargo/git/db`, `--mount=type=cache,target=/src/target`) and copy `/src/target/release/moq-ingest` to `/usr/local/bin/moq-ingest` inside the same `RUN` step; update the runtime stage's `COPY --from=builder` (`ingest/Dockerfile:18`) from `/src/target/release/moq-ingest` to `/usr/local/bin/moq-ingest` so the runtime stage reads the non-mounted output path.
- Add a root `.dockerignore` excluding `.git`, `target`, `.tmp`, `node_modules`, `browser-source`, `js`, `plugin`, `quest`, `docs`, and local build outputs so legacy/non-BuildKit builders (and tools that archive the context before invoking BuildKit) send only `Cargo.toml`, `Cargo.lock`, and `ingest/`.
- Verify with a cold and incremental `docker build -f ingest/Dockerfile .` (touching `ingest/src/main.rs` between runs to confirm cached crates reuse) where Docker is available, and run `just ci`.

Public API: none. Wire: none.
