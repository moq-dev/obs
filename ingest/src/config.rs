//! Configuration file schema and defaults for `moq-ingest`.

use std::collections::HashSet;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::time::Duration;

use anyhow::Context;
use serde::{Deserialize, Serialize};
use url::Url;

use crate::target::{Destination, TargetRole};

/// Root configuration loaded from TOML (with CLI/env overrides).
#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Config {
	#[serde(default)]
	pub rtmp: RtmpConfig,
	#[serde(default)]
	pub admin: AdminConfig,
	#[serde(default)]
	pub failover: FailoverConfig,
	#[serde(default)]
	pub moq: MoqConfig,
	#[serde(default)]
	pub webhook: WebhookConfig,
	#[serde(default)]
	pub multitrack: MultitrackConfig,
	/// Static routing rules used when no routing webhook is configured (or as fallback).
	#[serde(default)]
	pub routes: Vec<StaticRoute>,
}

impl Config {
	/// Check settings and static route templates without opening sockets.
	pub fn validate(&self) -> anyhow::Result<()> {
		anyhow::ensure!(self.rtmp.max_streams > 0, "rtmp.max_streams must be greater than zero");
		anyhow::ensure!(
			self.rtmp.max_streams <= tokio::sync::Semaphore::MAX_PERMITS,
			"max_streams exceeds queue limit"
		);
		anyhow::ensure!(
			self.failover.target_queue_capacity > 0,
			"failover.target_queue_capacity must be greater than zero"
		);
		for (name, value) in [
			("failover.reconnect_min_ms", self.failover.reconnect_min_ms),
			("failover.dial_timeout_ms", self.failover.dial_timeout_ms),
			("failover.write_timeout_ms", self.failover.write_timeout_ms),
			("failover.cutover_timeout_ms", self.failover.cutover_timeout_ms),
			("webhook.timeout_ms", self.webhook.timeout_ms),
		] {
			anyhow::ensure!(value > 0, "{name} must be greater than zero");
		}
		anyhow::ensure!(
			self.failover.reconnect_min_ms <= self.failover.reconnect_max_ms,
			"failover.reconnect_min_ms must not exceed failover.reconnect_max_ms"
		);
		if self.admin.token.as_deref().is_some_and(|token| token.trim().is_empty()) {
			anyhow::bail!("admin.token must not be empty or whitespace-only");
		}
		self.webhook.validate(self.multitrack.config_webhook_url.is_some())?;
		self.multitrack.validate()?;
		for (index, route) in self.routes.iter().enumerate() {
			anyhow::ensure!(
				route.app.as_deref().is_none_or(|app| !app.trim().is_empty()),
				"routes[{index}].app must not be empty or whitespace-only"
			);
			anyhow::ensure!(
				!route.stream_key.trim().is_empty(),
				"routes[{index}].stream_key must not be empty"
			);
			anyhow::ensure!(!route.targets.is_empty(), "routes[{index}].targets must not be empty");
			// A wildcard in the later route can only be covered by another wildcard.
			if let Some(earlier) = self.routes[..index]
				.iter()
				.position(|prev| prev.matches(route.app.as_deref().unwrap_or("*"), &route.stream_key))
			{
				anyhow::bail!("routes[{index}] is shadowed by routes[{earlier}]");
			}
			let mut target_ids = HashSet::with_capacity(route.targets.len());
			for (target_index, target) in route.targets.iter().enumerate() {
				anyhow::ensure!(
					!target.id.trim().is_empty(),
					"routes[{index}].targets[{target_index}].id must not be empty"
				);
				anyhow::ensure!(
					target_ids.insert(&target.id),
					"routes[{index}].targets[{target_index}].id must be unique within its route"
				);
				if let Some(group) = &target.group {
					anyhow::ensure!(
						!group.trim().is_empty(),
						"routes[{index}].targets[{target_index}].group must not be blank"
					);
				}
				target
					.validate()
					.with_context(|| format!("invalid routes[{index}].targets[{target_index}]"))?;
			}
		}
		Ok(())
	}
}

/// Optional OBS Enhanced Broadcasting (GoLiveAPI) listener.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub struct MultitrackConfig {
	/// Plain HTTP. Leave unset to disable, or place behind an HTTPS reverse proxy.
	pub bind: Option<SocketAddr>,
	/// Public RTMP(S) base URLs, one per scheme, ending in the configured app.
	#[serde(deserialize_with = "ingest_urls")]
	pub ingest_urls: Vec<Url>,
	pub app: String,
	pub max_video_tracks: u32,
	pub max_aggregate_bitrate_kbps: u64,
	/// Optional replacement for the built-in ladder generator.
	#[serde(deserialize_with = "parse_http_webhook_url")]
	pub config_webhook_url: Option<Url>,
}

// Url::parse silently strips whitespace such as tabs and trailing spaces.
fn parse_url<E: serde::de::Error>(raw: String) -> Result<Url, E> {
	if raw.chars().any(char::is_whitespace) {
		return Err(E::custom("URLs must not contain whitespace"));
	}
	Url::parse(&raw).map_err(E::custom)
}

fn ingest_urls<'de, D: serde::Deserializer<'de>>(de: D) -> Result<Vec<Url>, D::Error> {
	Vec::<String>::deserialize(de)?.into_iter().map(parse_url).collect()
}

fn parse_http_webhook_url<'de, D: serde::Deserializer<'de>>(de: D) -> Result<Option<Url>, D::Error> {
	Option::<String>::deserialize(de)?.map(parse_url).transpose()
}

fn validate_http_webhook_url(name: &str, url: &Url) -> anyhow::Result<()> {
	anyhow::ensure!(
		matches!(url.scheme(), "http" | "https") && url.has_host(),
		"{name} must be an HTTP(S) URL with a host"
	);
	anyhow::ensure!(
		url.username().is_empty() && url.password().is_none(),
		"{name} must not contain credentials. Use webhook.bearer_token"
	);
	anyhow::ensure!(url.fragment().is_none(), "{name} must not contain a fragment");
	Ok(())
}

impl Default for MultitrackConfig {
	fn default() -> Self {
		Self {
			bind: None,
			ingest_urls: Vec::new(),
			app: "live".into(),
			max_video_tracks: 3,
			max_aggregate_bitrate_kbps: 12_000,
			config_webhook_url: None,
		}
	}
}

impl MultitrackConfig {
	fn validate(&self) -> anyhow::Result<()> {
		anyhow::ensure!(
			!matches!(self.app.as_str(), "" | "." | "..")
				&& !self.app.contains(['/', '?', '#', '\\'])
				&& !self.app.contains(char::is_whitespace),
			"multitrack.app must be a single non-empty path segment without whitespace"
		);
		anyhow::ensure!(
			(1..=10).contains(&self.max_video_tracks),
			"multitrack.max_video_tracks must be between 1 and 10"
		);
		anyhow::ensure!(
			self.max_aggregate_bitrate_kbps > 0,
			"multitrack.max_aggregate_bitrate_kbps must be greater than zero"
		);
		if let Some(url) = &self.config_webhook_url {
			validate_http_webhook_url("multitrack.config_webhook_url", url)?;
		} else if self.bind.is_some() {
			anyhow::ensure!(
				!self.ingest_urls.is_empty(),
				"multitrack.bind requires ingest_urls or config_webhook_url"
			);
		}
		let mut schemes = HashSet::new();
		for (index, url) in self.ingest_urls.iter().enumerate() {
			anyhow::ensure!(
				matches!(url.scheme(), "rtmp" | "rtmps"),
				"multitrack.ingest_urls[{index}] must use rtmp:// or rtmps://"
			);
			anyhow::ensure!(
				url.has_host()
					&& url.username().is_empty()
					&& url.password().is_none()
					&& url.query().is_none()
					&& url.fragment().is_none(),
				"multitrack.ingest_urls[{index}] requires a host and no credentials, query or fragment"
			);
			anyhow::ensure!(
				schemes.insert(url.scheme()),
				"multitrack.ingest_urls must not contain duplicate schemes"
			);
			anyhow::ensure!(
				url.path().strip_prefix('/') == Some(&self.app),
				"multitrack.ingest_urls[{index}] must have exactly one path segment matching multitrack.app"
			);
		}
		Ok(())
	}
}

/// Incoming RTMP(S) listener settings.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RtmpConfig {
	/// TCP bind address for incoming RTMP/RTMPS encoders.
	#[serde(default = "default_rtmp_bind")]
	pub bind: SocketAddr,
	/// Optional TLS certificate/key for direct RTMPS termination. Leave unset when
	/// terminating TLS at an upstream load balancer (e.g. AWS NLB with ACM).
	#[serde(default)]
	pub tls: Option<TlsConfig>,
	/// Maximum concurrent live streams admitted by this node.
	#[serde(default = "default_max_streams")]
	pub max_streams: usize,
}

impl Default for RtmpConfig {
	fn default() -> Self {
		Self {
			bind: default_rtmp_bind(),
			tls: None,
			max_streams: default_max_streams(),
		}
	}
}

/// TLS certificate configuration for direct RTMPS termination.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TlsConfig {
	pub cert: PathBuf,
	pub key: PathBuf,
	/// If `true`, refuse plaintext RTMP clients; if `false`, serve RTMP and RTMPS on one port.
	#[serde(default = "default_true")]
	pub required: bool,
}

/// HTTP Admin / Break-Glass API and health check server settings.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct AdminConfig {
	/// HTTP bind address (bind to loopback or private VPC interface).
	#[serde(default = "default_admin_bind")]
	pub bind: SocketAddr,
	/// Optional Bearer token for `/metrics` and `/v1/*` (`/healthz` stays open for load balancers).
	#[serde(default)]
	pub token: Option<String>,
}

impl Default for AdminConfig {
	fn default() -> Self {
		Self {
			bind: default_admin_bind(),
			token: None,
		}
	}
}

/// Failover, timeout, and queue-isolation timings.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct FailoverConfig {
	/// Timeout for dialing and handshaking an outbound MoQ or RTMP target.
	#[serde(default = "default_dial_timeout_ms")]
	pub dial_timeout_ms: u64,
	/// Maximum overlap while replacement publishers connect and prime.
	#[serde(default = "default_cutover_timeout_ms")]
	pub cutover_timeout_ms: u64,
	/// Write deadline for a stalled outbound RTMP forward target.
	#[serde(default = "default_write_timeout_ms")]
	pub write_timeout_ms: u64,
	/// Promote standby targets if all active targets remain unhealthy for this long.
	#[serde(default = "default_failover_after_ms")]
	pub failover_after_ms: u64,
	/// Minimum reconnect backoff delay.
	#[serde(default = "default_reconnect_min_ms")]
	pub reconnect_min_ms: u64,
	/// Maximum reconnect backoff delay.
	#[serde(default = "default_reconnect_max_ms")]
	pub reconnect_max_ms: u64,
	/// Per-target bounded message queue capacity. Prevents a stalled target from
	/// backpressuring the incoming RTMP connection or sibling targets.
	#[serde(default = "default_target_queue_capacity")]
	pub target_queue_capacity: usize,
}

impl Default for FailoverConfig {
	fn default() -> Self {
		Self {
			dial_timeout_ms: default_dial_timeout_ms(),
			cutover_timeout_ms: default_cutover_timeout_ms(),
			write_timeout_ms: default_write_timeout_ms(),
			failover_after_ms: default_failover_after_ms(),
			reconnect_min_ms: default_reconnect_min_ms(),
			reconnect_max_ms: default_reconnect_max_ms(),
			target_queue_capacity: default_target_queue_capacity(),
		}
	}
}

impl FailoverConfig {
	pub fn dial_timeout(&self) -> Duration {
		Duration::from_millis(self.dial_timeout_ms)
	}
	pub fn write_timeout(&self) -> Duration {
		Duration::from_millis(self.write_timeout_ms)
	}
	pub fn failover_after(&self) -> Duration {
		Duration::from_millis(self.failover_after_ms)
	}
	pub fn reconnect_min(&self) -> Duration {
		Duration::from_millis(self.reconnect_min_ms)
	}
	pub fn reconnect_max(&self) -> Duration {
		Duration::from_millis(self.reconnect_max_ms)
	}
}

/// MoQ client transport settings.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default, deny_unknown_fields)]
pub struct MoqConfig {
	/// Shared origin cache capacity in bytes. Zero leaves it unbounded.
	pub cache_capacity_bytes: u64,
	/// Disable TLS certificate verification for local development against self-signed relays.
	pub tls_disable_verify: bool,
}

impl Default for MoqConfig {
	fn default() -> Self {
		Self {
			cache_capacity_bytes: 256 * 1024 * 1024,
			tls_disable_verify: false,
		}
	}
}

/// Optional HTTP routing and lifecycle event webhooks.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct WebhookConfig {
	/// Called on incoming RTMP publish (`POST`) to authenticate and return target destinations.
	#[serde(default, deserialize_with = "parse_http_webhook_url")]
	pub route_url: Option<Url>,
	/// Called asynchronously (`POST`) on stream lifecycle, target failure, and failover events.
	#[serde(default, deserialize_with = "parse_http_webhook_url")]
	pub event_url: Option<Url>,
	/// Optional `Authorization: Bearer <token>` header sent to webhooks.
	#[serde(default)]
	pub bearer_token: Option<String>,
	/// HTTP request timeout for webhook calls.
	#[serde(default = "default_webhook_timeout_ms")]
	pub timeout_ms: u64,
	/// Use `[[routes]]` on routing webhook failure (default `false`).
	/// Explicit denials (`allow: false`, HTTP 401 or 403) always reject the publish.
	#[serde(default)]
	pub fallback_to_static: bool,
}

impl Default for WebhookConfig {
	fn default() -> Self {
		Self {
			route_url: None,
			event_url: None,
			bearer_token: None,
			timeout_ms: default_webhook_timeout_ms(),
			fallback_to_static: false,
		}
	}
}

impl WebhookConfig {
	fn validate(&self, has_multitrack_webhook: bool) -> anyhow::Result<()> {
		if self
			.bearer_token
			.as_deref()
			.is_some_and(|token| token.trim().is_empty())
		{
			anyhow::bail!("webhook.bearer_token must not be empty or whitespace-only");
		}
		for (name, url) in [
			("webhook.route_url", &self.route_url),
			("webhook.event_url", &self.event_url),
		] {
			if let Some(url) = url {
				validate_http_webhook_url(name, url)?;
			}
		}
		anyhow::ensure!(
			!self.fallback_to_static || self.route_url.is_some(),
			"webhook.fallback_to_static requires webhook.route_url"
		);
		anyhow::ensure!(
			self.bearer_token.is_none()
				|| self.route_url.is_some()
				|| self.event_url.is_some()
				|| has_multitrack_webhook,
			"webhook.bearer_token requires webhook.route_url, webhook.event_url, or multitrack.config_webhook_url"
		);
		Ok(())
	}

	pub fn timeout(&self) -> Duration {
		Duration::from_millis(self.timeout_ms)
	}
}

/// One static route matching an RTMP app / stream key to one or more output targets.
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct StaticRoute {
	/// Optional RTMP app filter (`None` or `"*"` matches any app).
	#[serde(default)]
	pub app: Option<String>,
	/// RTMP stream key filter (`"*"` matches any stream key).
	pub stream_key: String,
	/// MoQ URLs and broadcast paths are public and logged, so they reject `{stream_key}`.
	pub targets: Vec<StaticTarget>,
}

impl StaticRoute {
	pub(crate) fn matches(&self, app: &str, stream_key: &str) -> bool {
		self.app
			.as_deref()
			.is_none_or(|pattern| pattern == "*" || pattern == app)
			&& (self.stream_key == "*" || self.stream_key == stream_key)
	}
}

/// Target template in a [`StaticRoute`].
#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct StaticTarget {
	pub id: String,
	#[serde(default, skip_serializing_if = "Option::is_none")]
	pub group: Option<String>,
	#[serde(default)]
	pub role: TargetRole,
	/// `"moq"` or `"rtmp"`.
	pub kind: String,
	/// Target URL template supports `{app}` and, for RTMP(S) only, `{stream_key}`.
	pub url: String,
	/// Broadcast path template for `kind = "moq"`.
	#[serde(default)]
	pub broadcast: Option<String>,
	/// Explicit stream key template for `kind = "rtmp"`.
	#[serde(default)]
	pub stream_key: Option<String>,
}

impl StaticTarget {
	fn validate(&self) -> anyhow::Result<()> {
		// Exercise the same interpolation and destination checks as a live publish.
		let destination = crate::router::expand_static_target(self, "live", "test-key")?.destination;
		match &destination {
			Destination::Rtmp { .. } => {
				destination.resolve_rtmp()?;
			}
			Destination::Moq { .. } => {
				destination.resolve_moq()?;
			}
		}
		Ok(())
	}
}

fn default_rtmp_bind() -> SocketAddr {
	"0.0.0.0:1935".parse().unwrap()
}
fn default_admin_bind() -> SocketAddr {
	"127.0.0.1:8080".parse().unwrap()
}
fn default_max_streams() -> usize {
	10_000
}
fn default_dial_timeout_ms() -> u64 {
	5_000
}
fn default_cutover_timeout_ms() -> u64 {
	10_000
}
fn default_write_timeout_ms() -> u64 {
	10_000
}
fn default_failover_after_ms() -> u64 {
	3_000
}
fn default_reconnect_min_ms() -> u64 {
	500
}
fn default_reconnect_max_ms() -> u64 {
	15_000
}
fn default_target_queue_capacity() -> usize {
	512
}
fn default_webhook_timeout_ms() -> u64 {
	3_000
}
fn default_true() -> bool {
	true
}

#[cfg(test)]
mod test;
