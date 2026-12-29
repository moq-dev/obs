# syntax=docker/dockerfile:1
# Multi-stage Dockerfile for moq-ingest (supports linux/amd64 and linux/arm64).
# Build from the repository root: `docker build -f ingest/Dockerfile .`
FROM rust:1.98.1-bookworm AS builder

WORKDIR /src
COPY Cargo.toml Cargo.lock ./
COPY ingest ./ingest

# Copied sources can predate cached artifacts. Rebuild only the local package
# and keep the target cache locked until its binary is copied out.
RUN --mount=type=cache,target=/usr/local/cargo/registry/cache \
	--mount=type=cache,target=/usr/local/cargo/registry/index \
	--mount=type=cache,target=/usr/local/cargo/git/db \
	--mount=type=cache,target=/src/target,id=moq-ingest-target,sharing=locked \
	cargo clean --release --locked -p moq-ingest \
	&& cargo build --release --locked -p moq-ingest \
	&& cp /src/target/release/moq-ingest /usr/local/bin/moq-ingest

FROM debian:bookworm-slim AS base

# Links the GHCR package to this repository.
LABEL org.opencontainers.image.source=https://github.com/moq-dev/obs

RUN apt-get update \
	&& apt-get install -y --no-install-recommends ca-certificates \
	&& rm -rf /var/lib/apt/lists/* \
	&& useradd --system --no-create-home --uid 10001 moq

USER moq
EXPOSE 1935/tcp 8080/tcp

# Docker runs probes separately from the entrypoint. Share custom admin addresses
# through MOQ_INGEST_ADMIN_BIND or MOQ_INGEST_CONFIG so both processes see them.
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
	CMD ["/usr/local/bin/moq-ingest", "--healthcheck"]

ENTRYPOINT ["/usr/local/bin/moq-ingest"]

# Release CI uses the unpacked Linux tarball as its build context.
FROM base AS release
COPY --chmod=0755 moq-ingest /usr/local/bin/moq-ingest

# Keep the source build as the default for self-hosters.
FROM base AS runtime
COPY --from=builder /usr/local/bin/moq-ingest /usr/local/bin/moq-ingest
