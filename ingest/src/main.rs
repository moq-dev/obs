use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr};
use std::path::PathBuf;
use std::time::Duration;

use anyhow::{Context, bail};
use tracing_subscriber::EnvFilter;

use moq_ingest::config::Config;

/// Self-hosted RTMP(S) ingest router and splitter for MoQ and RTMP(S) failover.
#[derive(usage_rs::Cli)]
#[usage(name = "moq-ingest", version = env!("CARGO_PKG_VERSION"))]
#[usage(unknown_flags = "error", args_override_self = false)]
struct Cli {
	/// Path to TOML configuration file.
	#[usage(short = 'c', long, env = "MOQ_INGEST_CONFIG")]
	config: Option<PathBuf>,

	/// Override incoming RTMP(S) bind address (e.g. `0.0.0.0:1935`).
	#[usage(long, env = "MOQ_INGEST_RTMP_BIND")]
	rtmp_bind: Option<SocketAddr>,

	/// Override HTTP admin / health bind address (e.g. `0.0.0.0:8080`).
	#[usage(long, env = "MOQ_INGEST_ADMIN_BIND")]
	admin_bind: Option<SocketAddr>,

	/// Override the optional OBS Enhanced Broadcasting config HTTP listener.
	#[usage(long, env = "MOQ_INGEST_MULTITRACK_BIND")]
	multitrack_bind: Option<SocketAddr>,

	/// Override Bearer token for `/metrics` and `/v1/*` admin endpoints.
	#[usage(long, env = "MOQ_INGEST_ADMIN_TOKEN")]
	admin_token: Option<String>,

	/// Output JSON structured logs (recommended for CloudWatch / log aggregators).
	#[usage(long, env = "MOQ_INGEST_LOG_JSON", require_equals, default_missing = "true")]
	log_json: Option<bool>,

	/// Check the admin health endpoint and exit.
	#[usage(long)]
	healthcheck: bool,

	/// Parse and validate configuration, then exit without binding listeners.
	#[usage(long)]
	check_config: bool,
}

async fn healthcheck(mut addr: SocketAddr) -> anyhow::Result<()> {
	match &mut addr {
		SocketAddr::V4(v4) if v4.ip().is_unspecified() => v4.set_ip(Ipv4Addr::LOCALHOST),
		SocketAddr::V6(v6) if v6.ip().is_unspecified() => v6.set_ip(Ipv6Addr::LOCALHOST),
		_ => {}
	}
	let client = reqwest::Client::builder()
		.timeout(Duration::from_secs(2))
		.no_proxy()
		.redirect(reqwest::redirect::Policy::none())
		.build()
		.context("failed to build healthcheck HTTP client")?;
	let response = client
		.get(format!("http://{addr}/healthz"))
		.send()
		.await
		.with_context(|| format!("healthcheck request to {addr} failed"))?;
	if response.status() != reqwest::StatusCode::OK {
		bail!("healthcheck request to {addr} returned {}", response.status());
	}
	Ok(())
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
	moq_tokio::crypto::install_default();
	let cli = Cli::parse();
	if cli.healthcheck && cli.check_config {
		bail!("--healthcheck and --check-config cannot be used together");
	}

	let filter = EnvFilter::try_from_default_env().unwrap_or_else(|_| EnvFilter::new("info,moq_ingest=info"));
	if cli.log_json.unwrap_or_default() {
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
	if let Some(bind) = cli.multitrack_bind {
		config.multitrack.bind = Some(bind);
	}
	if let Some(token) = cli.admin_token {
		config.admin.token = Some(token);
	}

	if cli.healthcheck {
		return healthcheck(config.admin.bind).await;
	}

	if cli.check_config {
		config.validate()?;
		println!("configuration is valid");
		return Ok(());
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

#[cfg(test)]
mod test {
	use super::*;
	use std::ffi::OsStr;
	use std::process::Command;

	#[test]
	fn flags_override_environment() {
		// Exercise the real environment lookup without changing the test runner's environment.
		if std::env::var_os("INGEST_CLI_TEST_CHILD").is_none() {
			let status = Command::new(std::env::current_exe().unwrap())
				.args(["--exact", "test::flags_override_environment"])
				.env("INGEST_CLI_TEST_CHILD", "1")
				.env("MOQ_INGEST_CONFIG", "env.toml")
				.env("MOQ_INGEST_RTMP_BIND", "127.0.0.1:1935")
				.env("MOQ_INGEST_ADMIN_BIND", "[::1]:8080")
				.env("MOQ_INGEST_MULTITRACK_BIND", "[::1]:8082")
				.env("MOQ_INGEST_ADMIN_TOKEN", "from-env")
				.env("MOQ_INGEST_LOG_JSON", "false")
				.status()
				.unwrap();
			assert!(status.success());
			return;
		}

		let env = Cli::parse_from(&[]).unwrap();
		assert_eq!(env.config, Some("env.toml".into()));
		assert_eq!(env.rtmp_bind, Some("127.0.0.1:1935".parse().unwrap()));
		assert_eq!(env.admin_bind, Some("[::1]:8080".parse().unwrap()));
		assert_eq!(env.multitrack_bind, Some("[::1]:8082".parse().unwrap()));
		assert_eq!(env.admin_token.as_deref(), Some("from-env"));
		assert_eq!(env.log_json, Some(false));

		for config in ["--config", "-c"] {
			let args = [
				config,
				"cli.toml",
				"--rtmp-bind",
				"[::1]:1936",
				"--admin-bind",
				"127.0.0.1:8081",
				"--multitrack-bind",
				"127.0.0.1:8083",
				"--admin-token",
				"from-cli",
				"--log-json",
			];
			let cli = Cli::parse_from(&args.map(OsStr::new)).unwrap();
			assert_eq!(cli.config, Some("cli.toml".into()));
			assert_eq!(cli.rtmp_bind, Some("[::1]:1936".parse().unwrap()));
			assert_eq!(cli.admin_bind, Some("127.0.0.1:8081".parse().unwrap()));
			assert_eq!(cli.multitrack_bind, Some("127.0.0.1:8083".parse().unwrap()));
			assert_eq!(cli.admin_token.as_deref(), Some("from-cli"));
			assert_eq!(cli.log_json, Some(true));
		}
	}
}
