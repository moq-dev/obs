//! Destination target specifications, redaction, and runtime health states.

use std::fmt;
use std::time::Duration;

use std::collections::HashSet;

use serde::{Deserialize, Serialize};
use url::Url;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum TargetJsonError {
	Schema(&'static str),
	Url,
}

/// API errors can include known field names, never user-supplied keys or values.
pub(crate) fn parse_target_json(value: &serde_json::Value) -> Result<TargetSpec, TargetJsonError> {
	use TargetJsonError::{Schema, Url as InvalidUrl};
	let object = value.as_object().ok_or(Schema("expected an object"))?;
	let allowed = ["id", "group", "role", "kind", "url", "broadcast", "stream_key"];
	if object.keys().any(|key| !allowed.contains(&key.as_str())) {
		return Err(Schema("unknown field"));
	}
	let string = |name: &'static str| object.get(name).and_then(|v| v.as_str()).ok_or(Schema(name));
	let optional = |name: &'static str| match object.get(name) {
		None | Some(serde_json::Value::Null) => Ok(None),
		Some(_) => string(name).map(|s| Some(s.to_owned())),
	};
	let id = string("id")?.to_owned();
	let group = optional("group")?;
	let role = match object.get("role") {
		None => TargetRole::default(),
		Some(v) => TargetRole::deserialize(v).map_err(|_| Schema("role (expected active or standby)"))?,
	};
	// Check the schema before parsing the URL, even when both are wrong.
	let url = || Url::parse(string("url")?).map_err(|_| InvalidUrl);
	let destination = match string("kind")? {
		"moq" => {
			if object.get("stream_key").is_some_and(|value| !value.is_null()) {
				return Err(Schema("stream_key is only valid for rtmp"));
			}
			Destination::Moq {
				broadcast: optional("broadcast")?.unwrap_or_default(),
				url: url()?,
			}
		}
		"rtmp" => {
			if object.get("broadcast").is_some_and(|value| !value.is_null()) {
				return Err(Schema("broadcast is only valid for moq"));
			}
			Destination::Rtmp {
				stream_key: optional("stream_key")?,
				url: url()?,
			}
		}
		_ => return Err(Schema("kind (expected moq or rtmp)")),
	};
	Ok(TargetSpec {
		id,
		group,
		role,
		destination,
	})
}

/// Role of a destination target within a stream's routing plan.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
#[cfg_attr(test, derive(Hash))]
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
#[cfg_attr(test, derive(Hash))]
pub enum Destination {
	/// Convert RTMP -> MoQ locally and publish over QUIC/WebTransport to a MoQ relay.
	Moq {
		/// Relay connect URL, e.g. `https://cdn.kixel.ai/<project>?jwt=<token>`.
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
		/// Explicit stream key; when set, it must be nonblank and `url` must end at the single
		/// `/<app>` segment. Omit it to embed the key in `url`.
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
		// Unix sockets use the first form-decoded path as the request target.
		let path;
		let pairs = if url.scheme() == "unix" {
			path = url.query_pairs().find(|(key, _)| key == "path").map(|(_, value)| value);
			let query = path.as_deref().and_then(|p| p.split_once('?')).map_or("", |(_, q)| q);
			url::form_urlencoded::parse(query.as_bytes())
		} else {
			url.query_pairs()
		};
		let mut tokens = pairs.filter(|(key, _)| key == "jwt");
		let token = tokens.next();
		anyhow::ensure!(
			token.as_ref().is_none_or(|(_, value)| !value.contains('\0')) && tokens.next().is_none(),
			"MoQ target URL contains an invalid or duplicate jwt parameter"
		);
		if matches!(url.scheme(), "http" | "ws" | "tcp") {
			anyhow::ensure!(
				token.is_none() && url.username().is_empty() && url.password().is_none(),
				"MoQ target URL must use an encrypted scheme when carrying credentials"
			);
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
			"RTMP target URL must use rtmp:// or rtmps://"
		);
		anyhow::ensure!(url.has_host(), "RTMP target URL must include a host");
		anyhow::ensure!(url.fragment().is_none(), "RTMP target URL must not include a fragment");
		if let Some(key) = stream_key.as_deref() {
			anyhow::ensure!(
				!key.trim().is_empty(),
				"RTMP target stream_key must not be empty; omit stream_key to embed it in url"
			);
			anyhow::ensure!(
				url.query().is_none(),
				"RTMP target URL must not include a query string when stream_key is set; append query parameters to stream_key instead"
			);
			let mut dial = url.clone();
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
		dial.set_path(app);
		Ok((dial, full_key))
	}
}

/// Complete specification of one output leg for a broadcast.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(try_from = "RawTargetSpec")]
#[cfg_attr(test, derive(Hash))]
pub struct TargetSpec {
	/// Unique identifier within the stream (e.g. `"moq-primary"`, `"rtmp-backup"`).
	pub id: String,
	/// Logical provider/group tag used by global break-glass (e.g. `"moq"`, `"rtmp"`).
	#[serde(default, skip_serializing_if = "Option::is_none")]
	pub group: Option<String>,
	/// Active immediately or standby until failover / break-glass.
	#[serde(default)]
	pub role: TargetRole,
	/// Destination protocol and endpoint.
	#[serde(flatten)]
	pub destination: Destination,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RawTargetSpec {
	id: String,
	#[serde(default)]
	group: Option<String>,
	#[serde(default)]
	role: TargetRole,
	kind: String,
	url: String,
	#[serde(default)]
	broadcast: Option<String>,
	#[serde(default)]
	stream_key: Option<String>,
}

impl TryFrom<RawTargetSpec> for TargetSpec {
	type Error = String;

	fn try_from(raw: RawTargetSpec) -> Result<Self, Self::Error> {
		let url = Url::parse(&raw.url).map_err(|err| format!("invalid target url: {err}"))?;
		let destination = match raw.kind.as_str() {
			"moq" => {
				if raw.stream_key.is_some() {
					return Err("stream_key is only valid for kind = \"rtmp\"".into());
				}
				Destination::Moq {
					url,
					broadcast: raw.broadcast.unwrap_or_default(),
				}
			}
			"rtmp" => {
				if raw.broadcast.is_some() {
					return Err("broadcast is only valid for kind = \"moq\"".into());
				}
				Destination::Rtmp {
					url,
					stream_key: raw.stream_key,
				}
			}
			_ => return Err("unsupported target kind (expected \"moq\" or \"rtmp\")".into()),
		};
		Ok(Self {
			id: raw.id,
			group: raw.group,
			role: raw.role,
			destination,
		})
	}
}

impl TargetSpec {
	/// Return the configured group, or the destination kind when omitted.
	pub fn effective_group(&self) -> &str {
		self.group.as_deref().unwrap_or_else(|| self.destination.kind_name())
	}
}

/// Validate target identities and group names without resolving network destinations.
pub fn validate_target_structure(targets: &[TargetSpec]) -> anyhow::Result<()> {
	anyhow::ensure!(!targets.is_empty(), "targets must not be empty");
	let mut ids = HashSet::with_capacity(targets.len());
	for (index, target) in targets.iter().enumerate() {
		anyhow::ensure!(!target.id.trim().is_empty(), "target {index} id must not be blank");
		anyhow::ensure!(ids.insert(&target.id), "target {index} id must be unique");
		if let Some(group) = &target.group {
			anyhow::ensure!(!group.trim().is_empty(), "target {index} group must not be blank");
		}
	}
	Ok(())
}

/// Validate target identities and destination-specific protocol settings.
pub fn validate_targets_strict(targets: &[TargetSpec]) -> anyhow::Result<()> {
	validate_target_structure(targets)?;
	for (index, target) in targets.iter().enumerate() {
		let result = match &target.destination {
			Destination::Moq { .. } => target.destination.resolve_moq().map(|_| ()),
			Destination::Rtmp { .. } => target.destination.resolve_rtmp().map(|_| ()),
		};
		result.map_err(|err| anyhow::anyhow!("target {index} destination is invalid: {err}"))?;
	}
	Ok(())
}

/// Runtime lifecycle state of an individual target leg.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
#[cfg_attr(test, derive(Hash))]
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
