//! Self-hosted RTMP(S) ingest router and splitter for Media over QUIC (MoQ) and RTMP(S) failover.

pub mod admin;
pub mod config;
pub mod metrics;
mod multitrack;
pub mod router;
mod sink;
pub mod stream;
pub mod target;

use std::sync::Arc;
use std::time::Duration;

use anyhow::Context;
use moq_rtmp::{Request, Server, Tls};
use tokio::net::TcpListener;
use tokio::sync::watch;
use tokio::task::JoinSet;

use crate::admin::AdminState;
use crate::config::Config;
use crate::metrics::Metrics;
use crate::router::Router;
use crate::stream::{Runtime, StreamRegistry};
use crate::target::TargetRole;

/// A running `moq-ingest` server instance with its bound addresses and control handles.
pub struct RunningServer {
	pub rtmp_addr: std::net::SocketAddr,
	pub admin_addr: std::net::SocketAddr,
	pub multitrack_addr: Option<std::net::SocketAddr>,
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

/// Bind RTMP(S), the private admin API and the optional public OBS configuration listener.
pub async fn start(config: Config) -> anyhow::Result<RunningServer> {
	config.validate()?;
	if config.moq.tls_disable_verify {
		tracing::warn!("moq.tls_disable_verify is enabled: accepting any MoQ relay certificate");
	}
	for (index, route) in config.routes.iter().enumerate() {
		if route.targets.iter().all(|target| target.role == TargetRole::Standby) {
			tracing::warn!(
				route_index = index,
				failover_after_ms = config.failover.failover_after_ms,
				"static route has only standby targets; matching publishes will wait failover_after_ms before auto-promoting standby targets"
			);
		}
	}
	if config.webhook.route_url.is_none() && config.routes.is_empty() {
		tracing::warn!(
			"no static routes or routing webhook configured; all incoming publishes will be rejected with \"no matching route\""
		);
	}
	if config.failover.reconnect_max_ms <= config.failover.failover_after_ms
		&& config
			.routes
			.iter()
			.flat_map(|route| &route.targets)
			.any(|target| target.role == TargetRole::Standby)
	{
		tracing::warn!(
			reconnect_max_ms = config.failover.reconnect_max_ms,
			failover_after_ms = config.failover.failover_after_ms,
			"short-lived connections may prevent standby promotion, set reconnect_max_ms above failover_after_ms"
		);
	}

	// Keep RTMPS and HTTPS on the default trust roots even with a self-signed MoQ relay.
	let tls = moq_tokio::connect::Config::default().tls;
	let rtmp_tls = Arc::new(tls.build().context("failed to build outbound TLS config")?);
	let http = reqwest::Client::builder()
		.use_preconfigured_tls((*rtmp_tls).clone())
		.redirect(reqwest::redirect::Policy::none())
		.build()
		.context("failed to build webhook HTTP client")?;
	let mut moq_connect = moq_tokio::connect::Config::default();
	moq_connect.tls.insecure = config.moq.tls_disable_verify.then_some(true);
	let moq_client = moq_connect
		.init(Default::default())
		.context("failed to initialize MoQ QUIC client")?;

	let capacity = config.moq.cache_capacity_bytes;
	let origin_pool = moq_net::cache::Pool::new(
		moq_net::cache::Config::default()
			.with_expiry(moq_net::cache::DEFAULT_EXPIRY)
			.with_capacity((capacity != 0).then_some(capacity)),
	);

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

	let registry = StreamRegistry::new(config.rtmp.max_streams);
	let metrics = Arc::new(Metrics::default());
	let router = Router::configured(
		config.routes,
		config.webhook.clone(),
		http.clone(),
		config.rtmp.max_streams,
		metrics.clone(),
	);

	let admin_listener = TcpListener::bind(config.admin.bind)
		.await
		.with_context(|| format!("failed to bind admin listener on {}", config.admin.bind))?;
	let admin_addr = admin_listener.local_addr()?;
	if !admin_addr.ip().is_loopback() && config.admin.token.is_none() {
		tracing::warn!(%admin_addr, "admin API exposed outside loopback without a bearer token");
	}
	let admin_app = admin::router(AdminState {
		router: router.clone(),
		registry: registry.clone(),
		metrics: metrics.clone(),
		token: config.admin.token.clone(),
	});
	let multitrack = if let Some(bind) = config.multitrack.bind {
		let listener = TcpListener::bind(bind)
			.await
			.with_context(|| format!("failed to bind multitrack listener on {bind}"))?;
		let app = multitrack::router(router.clone(), config.multitrack, config.webhook, http);
		Some((listener, app))
	} else {
		None
	};
	let multitrack_addr = multitrack
		.as_ref()
		.map(|(listener, _)| listener.local_addr())
		.transpose()?;
	if let Some(addr) = multitrack_addr
		&& !addr.ip().is_loopback()
	{
		tracing::warn!(%addr, "multitrack listener outside loopback carries stream keys over plain HTTP, terminate HTTPS at a trusted proxy");
	}

	let (shutdown_tx, mut shutdown_rx) = watch::channel(false);
	let runtime = Runtime {
		router: router.clone(),
		registry: registry.clone(),
		moq_client: moq_client.clone(),
		rtmp_tls,
		failover: config.failover.clone(),
		metrics: metrics.clone(),
		shutdown_rx: shutdown_rx.clone(),
		origin_pool,
	};
	let mut admin_shutdown = shutdown_rx.clone();
	let mut multitrack_shutdown = shutdown_rx.clone();
	tracing::info!(%rtmp_addr, %admin_addr, ?multitrack_addr, "moq-ingest listening");

	let join = tokio::spawn(async move {
		let mut sessions = JoinSet::new();
		sessions.spawn(async move {
			let _ = axum::serve(admin_listener, admin_app)
				.with_graceful_shutdown(async move {
					let _ = admin_shutdown.changed().await;
				})
				.await;
		});
		if let Some((listener, app)) = multitrack {
			sessions.spawn(async move {
				let _ = axum::serve(
					listener,
					app.into_make_service_with_connect_info::<std::net::SocketAddr>(),
				)
				.with_graceful_shutdown(async move {
					let _ = multitrack_shutdown.changed().await;
				})
				.await;
			});
		}

		loop {
			tokio::select! {
				biased;
				_ = shutdown_rx.changed() => {
					tracing::info!("shutting down moq-ingest");
					break;
				}
				Some(result) = sessions.join_next(), if !sessions.is_empty() => {
					if let Err(err) = result {
						tracing::error!(%err, "server task failed");
					}
				}
				request = rtmp_server.accept() => {
					spawn_request(&mut sessions, request, &runtime);
				}
			}
		}

		drop(rtmp_server);
		// Docker defaults to ten seconds on Linux. Budget one default dial
		// timeout (5s) for sessions and one webhook timeout (3s) for delivery,
		// leaving the last two seconds for QUIC teardown and process exit.
		let drain = async {
			while let Some(result) = sessions.join_next().await {
				if let Err(err) = result {
					tracing::error!(%err, "server task failed during shutdown");
				}
			}
		};
		let session_limit = crate::config::FailoverConfig::default().dial_timeout();
		if tokio::time::timeout(session_limit, drain).await.is_err() {
			tracing::warn!("session drain deadline reached, cancelling remaining work");
			sessions.shutdown().await;
		}
		let webhook_limit = crate::config::WebhookConfig::default().timeout();
		if tokio::time::timeout(webhook_limit, runtime.router.flush())
			.await
			.is_err()
		{
			tracing::warn!("webhook drain deadline reached");
		}
		moq_client.close().await;
	});

	Ok(RunningServer {
		rtmp_addr,
		admin_addr,
		multitrack_addr,
		router,
		registry,
		metrics,
		shutdown_tx,
		join,
	})
}

fn spawn_request<S: moq_rtmp::Stream + 'static>(sessions: &mut JoinSet<()>, request: Request<S>, runtime: &Runtime) {
	// Never queue a waiter or a rejection write when admission itself is full.
	let Some(permit) = runtime.registry.admit(&runtime.metrics) else {
		return;
	};
	match request {
		Request::Publish(publish) => {
			sessions.spawn(stream::publish_admitted(publish, runtime.clone(), permit));
		}
		Request::Play(play) => {
			sessions.spawn(async move {
				let _permit = permit;
				reject(play.reject("moq-ingest accepts publishes only")).await;
			});
		}
		_ => {}
	}
}

// Bound unauthenticated writes by the same five-second budget as session drain.
async fn reject(write: impl Future<Output = moq_rtmp::Result<()>>) {
	let _ = tokio::time::timeout(Duration::from_secs(5), write).await;
}

#[cfg(test)]
mod test;
