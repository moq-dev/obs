//! Destination target specifications, redaction, and runtime health states.

use std::fmt;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use url::Url;

/// Role of a destination target within a stream's routing plan.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TargetRole {
	/// Active immediately when the stream starts (or when attached).
	#[default]
	Active,
	/// Dormant until promoted by automatic primary failover or manual break-glass.
	Standby,
}

/// Destination protocol and endpoint.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Destination {
	/// Convert RTMP -> MoQ locally and publish over QUIC/WebTransport to a MoQ relay.
	Moq {
		/// Relay connect URL, e.g. `https://cdn.moq.pro/<project>?jwt=<token>`.
		url: Url,
		/// Broadcast path within the relay session (empty string if encoded in `url`).
		#[serde(default)]
		broadcast: String,
	},
	/// Forward raw RTMP(S) audio, video, and AMF0 data verbatim to a remote RTMP ingest.
	Rtmp {
		/// Remote RTMP(S) URL: either `rtmps://host/<app>` (with `stream_key` set) or
		/// `rtmps://host/<app>/<stream_key>` (including any query like `?priority=1`).
		url: Url,
		/// Explicit stream key; when set (non-empty), `url` must end at the single `/<app>` segment.
		#[serde(default)]
		stream_key: Option<String>,
	},
}

fn clean_url(url: &Url) -> Url {
	let mut clean = url.clone();
	clean.set_query(None);
	clean.set_fragment(None);
	let _ = clean.set_username("");
	let _ = clean.set_password(None);
	clean
}

impl Destination {
	/// Protocol label for metrics and API responses.
	pub fn kind_name(&self) -> &'static str {
		match self {
			Self::Moq { .. } => "moq",
			Self::Rtmp { .. } => "rtmp",
		}
	}

	/// Return a credential-safe endpoint summary (never includes `?jwt=...` or RTMP stream keys).
	pub fn redacted_endpoint(&self) -> String {
		match self {
			Self::Moq { url, broadcast } => {
				let clean = clean_url(url);
				if broadcast.is_empty() {
					clean.to_string()
				} else {
					format!("{clean} [broadcast={broadcast}]")
				}
			}
			Self::Rtmp { url, .. } => {
				// Keep only `/<app>`: RTMP dials a single app segment, so anything after it is
				// key material (`resolve_rtmp` rejects such targets when `stream_key` is set).
				let mut clean = clean_url(url);
				let app = clean
					.path()
					.trim_matches('/')
					.split('/')
					.next()
					.unwrap_or_default()
					.to_string();
				clean.set_path(&app);
				clean.to_string()
			}
		}
	}

	/// Compare publisher slots independently of target IDs and rotated credentials.
	pub(crate) fn same_publisher(&self, other: &Self) -> bool {
		match (self, other) {
			(Self::Moq { url: a, broadcast: x }, Self::Moq { url: b, broadcast: y }) => {
				x == y && clean_url(a).as_str().trim_end_matches('/') == clean_url(b).as_str().trim_end_matches('/')
			}
			(Self::Rtmp { .. }, Self::Rtmp { .. }) => {
				let (Ok((a, x)), Ok((b, y))) = (self.resolve_rtmp(), other.resolve_rtmp()) else {
					return false;
				};
				let port = |url: &Url| url.port().unwrap_or(if url.scheme() == "rtmps" { 443 } else { 1935 });
				a.scheme() == b.scheme()
					&& port(&a) == port(&b)
					&& a.host_str()
						.unwrap_or_default()
						.eq_ignore_ascii_case(b.host_str().unwrap_or_default())
					&& a.path() == b.path()
					&& x.split('?').next() == y.split('?').next()
			}
			_ => false,
		}
	}

	pub(crate) fn resolve_moq(&self) -> anyhow::Result<moq_net::Path> {
		let Self::Moq { url, broadcast } = self else {
			anyhow::bail!("destination is not moq");
		};
		// Match the transports supported by moq_tokio::Client.
		match url.scheme() {
			#[cfg(unix)]
			"unix" => anyhow::ensure!(!url.path().is_empty(), "missing MoQ socket path"),
			"tcp" | "tls" => anyhow::ensure!(
				url.has_host() && url.port().is_some(),
				"MoQ TCP target requires a host and port"
			),
			"http" | "https" | "moqt" | "moql" | "ws" | "wss" => {
				anyhow::ensure!(url.has_host(), "MoQ target URL must include a host")
			}
			_ => anyhow::bail!("unsupported MoQ target URL scheme"),
		}
		moq_net::Path::new(broadcast).map_err(|_| anyhow::anyhow!("invalid MoQ broadcast path"))
	}

	/// Resolve an RTMP destination into `(dial_url_without_key, stream_key)`.
	pub fn resolve_rtmp(&self) -> anyhow::Result<(Url, String)> {
		let Self::Rtmp { url, stream_key } = self else {
			anyhow::bail!("destination is not rtmp");
		};
		anyhow::ensure!(
			matches!(url.scheme(), "rtmp" | "rtmps"),
			"RTMP target URL must use rtmp:// or rtmps:// (got {})",
			url.scheme()
		);
		anyhow::ensure!(url.has_host(), "RTMP target URL must include a host");
		if let Some(key) = stream_key.as_deref().filter(|k| !k.is_empty()) {
			let mut dial = url.clone();
			dial.set_query(None);
			dial.set_fragment(None);
			let app = dial.path().trim_matches('/').to_string();
			anyhow::ensure!(!app.is_empty(), "RTMP target URL must include an app segment");
			anyhow::ensure!(
				!app.contains('/'),
				"RTMP target URL must be rtmp[s]://host/<app> with a single app segment when stream_key is set"
			);
			dial.set_path(&app);
			return Ok((dial, key.to_string()));
		}

		// Split `rtmp[s]://host[:port]/<app>/<stream_key>[?query]`.
		let trimmed = url.path().trim_matches('/');
		let Some((app, key_path)) = trimmed.split_once('/') else {
			anyhow::bail!("RTMP target URL must specify /<app>/<stream_key> or set stream_key");
		};
		anyhow::ensure!(
			!app.is_empty() && !key_path.is_empty(),
			"RTMP target URL must include a non-empty app and stream key"
		);
		let full_key = match url.query() {
			Some(q) if !q.is_empty() => format!("{key_path}?{q}"),
			_ => key_path.to_string(),
		};
		let mut dial = url.clone();
		dial.set_query(None);
		dial.set_fragment(None);
		dial.set_path(app);
		Ok((dial, full_key))
	}
}

/// Complete specification of one output leg for a broadcast.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetSpec {
	/// Unique identifier within the stream (e.g. `"moq-primary"`, `"rtmp-backup"`).
	pub id: String,
	/// Logical provider/group tag used by global break-glass (e.g. `"moq"`, `"rtmp"`).
	#[serde(default = "default_group")]
	pub group: String,
	/// Active immediately or standby until failover / break-glass.
	#[serde(default)]
	pub role: TargetRole,
	/// If `true`, failure to connect/accept at stream start fails the whole publish.
	/// Default `false` so every leg is isolated and never takes down the encoder.
	#[serde(default)]
	pub required: bool,
	/// Destination protocol and endpoint.
	#[serde(flatten)]
	pub destination: Destination,
}

pub(crate) fn default_group() -> String {
	"default".to_string()
}

impl TargetSpec {
	/// Normalize default group to destination kind when omitted.
	pub fn effective_group(&self) -> &str {
		if self.group == "default" {
			self.destination.kind_name()
		} else {
			&self.group
		}
	}
}

/// Runtime lifecycle state of an individual target leg.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TargetState {
	/// Configured as standby and not yet dialed.
	Standby,
	/// Currently dialing / handshaking with the remote endpoint.
	Connecting,
	/// Actively forwarding media.
	Connected,
	/// Remote failed; backing off before reconnecting.
	Reconnecting,
	/// Disabled by break-glass override.
	Disabled,
	/// A permanent configuration or authorization failure. The worker will not retry.
	Failed,
}

impl fmt::Display for TargetState {
	fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
		match self {
			Self::Failed => f.write_str("failed"),
			Self::Standby => f.write_str("standby"),
			Self::Connecting => f.write_str("connecting"),
			Self::Connected => f.write_str("connected"),
			Self::Reconnecting => f.write_str("reconnecting"),
			Self::Disabled => f.write_str("disabled"),
		}
	}
}

/// Exponential backoff helper with small jitter for isolated target reconnects.
#[derive(Clone, Debug)]
pub struct Backoff {
	current: Duration,
	min: Duration,
	max: Duration,
}

impl Backoff {
	pub fn new(min: Duration, max: Duration) -> Self {
		let max = max.max(min);
		Self { current: min, min, max }
	}

	pub fn reset(&mut self) {
		self.current = self.min;
	}

	pub fn next_delay(&mut self) -> Duration {
		let base = self.current;
		self.current = (self.current.saturating_mul(2)).min(self.max);
		// +/- 15% jitter so a fleet reconnect doesn't thundering-herd the upstream.
		let jitter_span = (base.as_millis() as u64) / 7;
		if jitter_span == 0 {
			return base;
		}
		let offset = rand::random::<u64>() % (jitter_span * 2 + 1);
		let ms = (base.as_millis() as u64)
			.saturating_add(offset)
			.saturating_sub(jitter_span);
		Duration::from_millis(ms.max(10))
	}
}

#[cfg(test)]
mod test;
