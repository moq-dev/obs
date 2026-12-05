//! Self-hosted RTMP(S) ingest router and splitter for Media over QUIC (MoQ) and RTMP(S) failover.

pub mod admin;
pub mod cache;
pub mod config;
pub mod metrics;
pub mod router;
pub mod sink_moq;
pub mod sink_rtmp;
pub mod stream;
pub mod target;

use std::sync::Arc;

use anyhow::Context;
use moq_rtmp::{Request, Server, Tls};
use tokio::net::TcpListener;
use tokio::sync::watch;

use crate::admin::AdminState;
use crate::config::Config;
use crate::metrics::Metrics;
use crate::router::Router;
use crate::stream::{Runtime, StreamRegistry, handle_publish};

/// A running `moq-ingest` server instance with its bound addresses and control handles.
pub struct RunningServer {
    pub rtmp_addr: std::net::SocketAddr,
    pub admin_addr: std::net::SocketAddr,
    pub router: Arc<Router>,
    pub registry: Arc<StreamRegistry>,
    pub metrics: Arc<Metrics>,
    shutdown_tx: watch::Sender<bool>,
    join: tokio::task::JoinHandle<()>,
}

impl RunningServer {
    /// Trigger graceful shutdown and wait for listeners and QUIC client to close.
    pub async fn shutdown(self) {
        let _ = self.shutdown_tx.send(true);
        let _ = self.join.await;
    }
}

/// Bind listeners and start both the RTMP(S) ingest server and the HTTP Admin / Break-Glass API.
pub async fn start(config: Config) -> anyhow::Result<RunningServer> {
    // Build TLS configs using moq-tokio's shared rustls provider so all HTTPS/RTMPS/QUIC
    // dials share one crypto backend.
    let mut moq_connect = moq_tokio::connect::Config::default();
    moq_connect.tls.insecure = config.moq.tls_disable_verify.then_some(true);
    let rtmp_tls = Arc::new(
        moq_connect
            .tls
            .build()
            .context("failed to build outbound TLS config")?,
    );
    let http = reqwest::Client::builder()
        .use_preconfigured_tls((*rtmp_tls).clone())
        .build()
        .context("failed to build webhook HTTP client")?;
    let moq_client = moq_connect
        .init(Default::default())
        .context("failed to initialize MoQ QUIC client")?;

    let mut rtmp_server = Server::bind(config.rtmp.bind)
        .await
        .with_context(|| format!("failed to bind RTMP listener on {}", config.rtmp.bind))?;
    if let Some(tls_cfg) = &config.rtmp.tls {
        let mut listen_tls = moq_tokio::tls::Listen::default();
        listen_tls.cert = vec![tls_cfg.cert.clone()];
        listen_tls.key = vec![tls_cfg.key.clone()];
        let server_config = listen_tls
            .server_config(vec![])
            .context("failed to load RTMPS TLS certificate/key")?;
        rtmp_server = rtmp_server.with_tls(if tls_cfg.required {
            Tls::Required(server_config)
        } else {
            Tls::Optional(server_config)
        });
    }
    let rtmp_addr = rtmp_server.local_addr()?;

    let router = Router::new(config.routes.clone(), config.webhook.clone(), http);
    let registry = StreamRegistry::new(config.rtmp.max_streams);
    let metrics = Arc::new(Metrics::default());

    let admin_listener = TcpListener::bind(config.admin.bind)
        .await
        .with_context(|| format!("failed to bind admin listener on {}", config.admin.bind))?;
    let admin_addr = admin_listener.local_addr()?;
    let admin_app = admin::router(AdminState {
        router: router.clone(),
        registry: registry.clone(),
        metrics: metrics.clone(),
        token: config.admin.token.clone(),
    });

    let runtime = Runtime {
        router: router.clone(),
        registry: registry.clone(),
        moq_client: moq_client.clone(),
        rtmp_tls,
        failover: config.failover.clone(),
        metrics: metrics.clone(),
    };

    let (shutdown_tx, mut shutdown_rx) = watch::channel(false);
    let mut admin_shutdown = shutdown_rx.clone();

    tracing::info!(%rtmp_addr, %admin_addr, "moq-ingest listening");

    let join = tokio::spawn(async move {
        let admin_task = tokio::spawn(async move {
            let _ = axum::serve(admin_listener, admin_app)
                .with_graceful_shutdown(async move {
                    let _ = admin_shutdown.changed().await;
                })
                .await;
        });

        loop {
            tokio::select! {
                _ = shutdown_rx.changed() => {
                    tracing::info!("shutting down moq-ingest");
                    break;
                }
                request = rtmp_server.accept() => {
                    let rt = runtime.clone();
                    match request {
                        Request::Publish(publish) => {
                            tokio::spawn(handle_publish(publish, rt));
                        }
                        Request::Play(play) => {
                            tokio::spawn(async move {
                                let _ = play.reject("moq-ingest accepts publishes only").await;
                            });
                        }
                        _ => {}
                    }
                }
            }
        }

        let _ = admin_task.await;
        moq_client.close().await;
    });

    Ok(RunningServer {
        rtmp_addr,
        admin_addr,
        router,
        registry,
        metrics,
        shutdown_tx,
        join,
    })
}
