# [S] Add live RTMPS TLS certificate reload (SIGHUP) and graceful /readyz drain mode to moq-ingest

## Goal

Enable zero-downtime certificate rotation and graceful load-balancer draining on self-hosted `moq-ingest` nodes without disconnecting live broadcasters: reload `[rtmp.tls]` cert/key on `SIGHUP`, expose bearer-authenticated `POST /v1/drain` and `DELETE /v1/drain`, and expose a dedicated `GET /readyz` readiness endpoint returning HTTP `503 Service Unavailable` when draining or at `max_streams` capacity while keeping `GET /healthz` as liveness (`200 OK`) so AWS ASG/NLB and Docker liveness checks never terminate live nodes.

Non-goals: `SIGTERM` shutdown draining (owned by [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md)) or filesystem watching via `notify` (kept disabled by [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Reload `[rtmp.tls]` cert/key on Unix `SIGHUP` via a `rustls::server::ResolvesServerCert` wrapper around `RwLock<Arc<CertifiedKey>>` using existing `rustls` / `rustls-pki-types` PEM parsing (zero new crates) rather than adding a filesystem watcher (rejected: re-enabling `notify` file watching; requiring process restarts on Let's Encrypt renewals).
- ✅ Expose `POST /v1/drain` and `DELETE /v1/drain` (admin-token gated) and add a dedicated `GET /readyz` readiness endpoint returning HTTP `503` when draining (`status: "draining"`) or saturated (`active_streams >= max_streams`, `status: "full"`), while keeping `GET /healthz` returning `200 OK` (with `draining: bool` added to its JSON body) so AWS ASG `HealthCheckType: ELB` and Docker `HEALTHCHECK` never terminate live draining or saturated instances (rejected: returning `503` from `/healthz`, which triggers ASG instance replacement and NLB TCP connection termination on live streams).

Steps:

1. **Live `[rtmp.tls]` certificate hot-reload (`ingest/src/lib.rs`, `ingest/src/main.rs`).**
   - Add a `ReloadableCertResolver` implementing `rustls::server::ResolvesServerCert` backed by `Arc<std::sync::RwLock<Arc<rustls::sign::CertifiedKey>>>`, loading `tls_cfg.cert` and `tls_cfg.key` via `rustls`'s existing PEM/key-provider APIs with zero new crate dependencies.
   - Build `rustls::ServerConfig` with `.with_cert_resolver(resolver.clone())` and pass it to `moq_rtmp::Server::with_tls(...)`.
   - Expose `RunningServer::reload_tls(&self) -> anyhow::Result<()>` (which atomically swaps the `CertifiedKey`, preserving the prior valid certificate and returning/logging an error if the new files fail to read or parse) and wire Unix `SIGHUP` in `ingest/src/main.rs` to call it (and add `ExecReload=/bin/kill -HUP $MAINPID` in `moq-ingest.service` when coordinating with [Ship moq-ingest releases, GHCR image, Docker Compose, systemd unit, and CloudFormation fixes](/quest/m1/ingest-release-and-deploy.md)).

2. **Graceful drain endpoint and dedicated `/readyz` readiness route (`ingest/src/admin.rs`, `ingest/src/stream.rs`, `ingest/src/lib.rs`).**
   - Add `draining: Arc<AtomicBool>` to `AdminState` and expose `max_streams()` on `StreamRegistry`.
   - Add bearer-token-protected `POST /v1/drain` (sets `draining = true`) and `DELETE /v1/drain` (sets `draining = false`), returning JSON `{ "draining": bool, "active_streams": usize }`.
   - Keep `GET /healthz` unauthenticated and returning `200 OK` liveness (adding `"draining": bool` to its JSON response) so Docker `HEALTHCHECK` and AWS ASG/NLB ELB health checks never terminate a draining or full instance.
   - Add unauthenticated `GET /readyz` returning:
     - `503 Service Unavailable` with `{ "status": "draining", "active_streams", "max_streams", "draining": true }` when `draining` is `true`,
     - `503 Service Unavailable` with `{ "status": "full", "active_streams", "max_streams", "draining": false }` when `active_streams >= max_streams`,
     - `200 OK` with `{ "status": "ok", "active_streams", "max_streams", "draining": false }` otherwise.
   - Keep already-accepted RTMP sessions streaming undisturbed while draining so readiness-aware load balancers (Kubernetes readiness probes, HAProxy, NGINX, Envoy) stop routing new publishes while live broadcasts conclude naturally.

3. **Docs and validation (`ingest/README.md`, `ingest/tests/integration.rs`).**
   - Document `SIGHUP` TLS reload, `POST`/`DELETE /v1/drain`, and the `/healthz` (liveness, used by Docker/AWS ASG) vs `/readyz` (readiness, for K8s/LB routing) distinction in `ingest/README.md`.
   - Add integration tests verifying: `reload_tls()` serves a newly generated self-signed cert to subsequent RTMPS connections while an existing RTMPS publish stays connected, a corrupt cert/key reload fails loudly while preserving the previous cert, `POST`/`DELETE /v1/drain` enforces bearer auth and flips `/readyz` between `503` (`"draining"`) and `200` (`"ok"`) while `/healthz` stays `200 OK` and an active stream stays connected, and hitting `max_streams` flips `/readyz` to `503` (`"full"`) while `/healthz` stays `200 OK`.
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`).

Public API: adds `POST /v1/drain`, `DELETE /v1/drain`, `GET /readyz` (returning `200` / `503`), and a `"draining"` boolean field on `GET /healthz` in `moq-ingest` (`publish = false`). Wire: none.

## Related

- [Harden moq-ingest against duplicate stream_id spin, ungraceful shutdown, backpressure corruption, and auth retry storms](/quest/m0/ingest-stream-resilience.md) - also edits `ingest/src/lib.rs`, `ingest/src/admin.rs`, and `ingest/src/main.rs`
- [Bump ingest moq pin past 31f8d02d, replace clap with usage-rs, and trim Cargo features](/quest/m0/ingest-deps-and-moq-pin.md) - keeps `moq-tokio` `watch` disabled
- [Ship moq-ingest releases, GHCR image, Docker Compose, systemd unit, and CloudFormation fixes](/quest/m1/ingest-release-and-deploy.md) - pairs with `ExecReload` in `moq-ingest.service`
