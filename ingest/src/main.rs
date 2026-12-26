use std::net::SocketAddr;
use std::path::PathBuf;

use anyhow::Context;
use clap::Parser;
use tracing_subscriber::EnvFilter;

use moq_ingest::config::Config;

/// Self-hosted RTMP(S) ingest router and splitter for MoQ and RTMP(S) failover.
#[derive(Parser, Debug)]
#[command(name = "moq-ingest", version, about)]
struct Cli {
	/// Path to TOML configuration file.
	#[arg(short, long, env = "MOQ_INGEST_CONFIG")]
	config: Option<PathBuf>,

	/// Override incoming RTMP(S) bind address (e.g. `0.0.0.0:1935`).
	#[arg(long, env = "MOQ_INGEST_RTMP_BIND")]
	rtmp_bind: Option<SocketAddr>,

	/// Override HTTP admin / health bind address (e.g. `0.0.0.0:8080`).
	#[arg(long, env = "MOQ_INGEST_ADMIN_BIND")]
	admin_bind: Option<SocketAddr>,

	/// Override Bearer token for `/v1/*` admin endpoints.
	#[arg(long, env = "MOQ_INGEST_ADMIN_TOKEN")]
	admin_token: Option<String>,

	/// Output JSON structured logs (recommended for CloudWatch / log aggregators).
	#[arg(long, env = "MOQ_INGEST_LOG_JSON")]
	log_json: bool,
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
	let cli = Cli::parse();

	let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info,moq_ingest=info"));
	if cli.log_json {
		tracing_subscriber::fmt().with_env_filter(filter).json().init();
	} else {
		tracing_subscriber::fmt().with_env_filter(filter).init();
	}

	let mut config = match &cli.config {
		Some(path) => {
			let raw = std::fs::read_to_string(path)
				.with_context(|| format!("failed to read config file {}", path.display()))?;
			toml::from_str(&raw).map_err(|error: toml::de::Error| {
				// TOML's default diagnostic quotes the source line, which may contain a stream key.
				let location = error.span().map_or_else(String::new, |span| {
					let line = raw.as_bytes()[..span.start]
						.iter()
						.filter(|&&byte| byte == b'\n')
						.count() + 1;
					format!(" at line {line}")
				});
				anyhow::anyhow!(
					"failed to parse config file {}{location}: {}",
					path.display(),
					error.message()
				)
			})?
		}
		None => Config::default(),
	};

	if let Some(bind) = cli.rtmp_bind {
		config.rtmp.bind = bind;
	}
	if let Some(bind) = cli.admin_bind {
		config.admin.bind = bind;
	}
	if let Some(token) = cli.admin_token {
		config.admin.token = Some(token);
	}

	let server = moq_ingest::start(config).await?;

	let ctrl_c = tokio::signal::ctrl_c();
	#[cfg(unix)]
	{
		let mut sigterm = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())?;
		tokio::select! {
			_ = ctrl_c => {}
			_ = sigterm.recv() => {}
		}
	}
	#[cfg(not(unix))]
	{
		let _ = ctrl_c.await;
	}

	server.shutdown().await;
	Ok(())
}
