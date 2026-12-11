# Multi-stage Dockerfile for moq-ingest (supports linux/amd64 and linux/arm64).
# Build from the repository root: `docker build -f ingest/Dockerfile .`
FROM rust:1.98-bookworm AS builder

WORKDIR /src
COPY Cargo.toml Cargo.lock ./
COPY ingest ./ingest

RUN cargo build --release --locked -p moq-ingest

FROM debian:bookworm-slim AS runtime

RUN apt-get update \
	&& apt-get install -y --no-install-recommends ca-certificates curl \
	&& rm -rf /var/lib/apt/lists/* \
	&& useradd --system --no-create-home --uid 10001 moq

COPY --from=builder /src/target/release/moq-ingest /usr/local/bin/moq-ingest

USER moq
EXPOSE 1935/tcp 8080/tcp

HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
	CMD curl -fsS http://127.0.0.1:8080/healthz || exit 1

ENTRYPOINT ["/usr/local/bin/moq-ingest"]
