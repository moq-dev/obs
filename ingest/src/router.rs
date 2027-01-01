//! Per-broadcaster routing engine: HTTP webhook, static fallback table, and global break-glass.

use std::collections::BTreeSet;
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use serde_json::Value;
use tokio::sync::{Mutex, RwLock, mpsc};
use tokio::task::JoinSet;
use url::Url;

use crate::config::{StaticRoute, StaticTarget, WebhookConfig};
use crate::metrics::Metrics;
use crate::target::{
	Destination, TargetRole, TargetSpec, parse_target_json, parse_target_url, validate_targets_strict,
};

enum RouteWebhookError {
	Unavailable(anyhow::Error),
	InvalidResponse(anyhow::Error),
}

// Both webhooks exchange small JSON documents. Bound chunked replies too.
pub(crate) const BODY_LIMIT: usize = 64 * 1024;

pub(crate) async fn webhook_json(mut response: reqwest::Response) -> anyhow::Result<Value> {
	anyhow::ensure!(response.status().is_success(), "HTTP {}", response.status());
	let mut bytes = Vec::new();
	while let Some(chunk) = response.chunk().await.map_err(reqwest::Error::without_url)? {
		anyhow::ensure!(chunk.len() <= BODY_LIMIT - bytes.len(), "response exceeds 64 KiB");
		bytes.extend_from_slice(&chunk);
	}
	serde_json::from_slice(&bytes).map_err(|_| anyhow::anyhow!("invalid JSON"))
}

/// Payload posted to the customer's routing webhook on incoming RTMP publish.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct RouteRequest {
	pub app: String,
	pub stream_key: String,
	pub tc_url: Option<String>,
	pub peer: String,
}

/// Decision returned by the routing webhook or static route matcher.
#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct RouteDecision {
	pub allow: bool,
	/// Optional caller-assigned stream ID (defaults to a generated UUIDv7).
	#[serde(default)]
	pub stream_id: Option<String>,
	/// Optional rejection reason sent back to the RTMP encoder when `allow == false`.
	#[serde(default)]
	pub reason: Option<String>,
	/// Destinations for this broadcaster.
	#[serde(default)]
	pub targets: Vec<TargetSpec>,
}

/// Global break-glass override applied to every active and newly-accepted stream.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[cfg_attr(test, derive(Hash))]
pub struct BreakGlassState {
	/// Target groups to immediately disable (e.g. `["moq"]`).
	#[serde(default)]
	pub disabled_groups: BTreeSet<String>,
	/// Target groups whose standby targets should be promoted to active (e.g. `["rtmp"]`).
	#[serde(default)]
	pub promoted_groups: BTreeSet<String>,
	/// Operator-provided reason recorded for audit/events.
	#[serde(default)]
	pub reason: Option<String>,
	/// Unix timestamp (seconds) when this state was last updated.
	#[serde(default)]
	pub updated_at: Option<u64>,
}

impl BreakGlassState {
	pub fn is_active(&self) -> bool {
		!self.disabled_groups.is_empty() || !self.promoted_groups.is_empty()
	}

	/// Compute the effective role/enabled state of `target` under this break-glass policy.
	pub fn effective_role(&self, target: &TargetSpec) -> Option<TargetRole> {
		let group = target.effective_group();
		if self.disabled_groups.contains(group) {
			return None;
		}
		if self.promoted_groups.contains(group) {
			return Some(TargetRole::Active);
		}
		Some(target.role)
	}
}

/// Lifecycle/failover event posted asynchronously to `webhook.event_url` when configured.
#[derive(Clone, Debug, Serialize)]
pub struct WebhookEvent {
	pub event: String,
	pub timestamp: u64,
	#[serde(skip_serializing_if = "Option::is_none")]
	pub stream_id: Option<String>,
	#[serde(skip_serializing_if = "Option::is_none")]
	pub target_id: Option<String>,
	#[serde(skip_serializing_if = "Option::is_none")]
	pub group: Option<String>,
	#[serde(skip_serializing_if = "Option::is_none")]
	pub detail: Option<String>,
}

struct EventQueue {
	tx: mpsc::Sender<WebhookEvent>,
	workers: JoinSet<()>,
}

impl EventQueue {
	fn new(http: reqwest::Client, url: Url, config: &WebhookConfig, max_streams: usize, metrics: Arc<Metrics>) -> Self {
		// Allow a simultaneous lifecycle event from every admitted stream, with
		// room for bursts on small nodes. Only active deliveries hold HTTP resources.
		let (tx, rx) = mpsc::channel::<WebhookEvent>(max_streams.max(4096));
		let rx = Arc::new(Mutex::new(rx));
		let mut workers = JoinSet::new();
		for _ in 0..64 {
			let (rx, metrics) = (rx.clone(), metrics.clone());
			let (http, url, config) = (http.clone(), url.clone(), config.clone());
			workers.spawn(async move {
				loop {
					// Release the lock before delivery so a slow response cannot stall other workers.
					let event = {
						let mut receiver = rx.lock().await;
						receiver.recv().await
					};
					let Some(event) = event else { break };
					let mut request = http.post(url.clone()).timeout(config.timeout());
					if let Some(token) = &config.bearer_token {
						request = request.bearer_auth(token);
					}
					let error = match request.json(&event).send().await {
						Ok(response) if response.status().is_success() => continue,
						Ok(response) => response.status().to_string(),
						Err(err) => err.without_url().to_string(),
					};
					metrics.webhook_errors_total.fetch_add(1, Ordering::Relaxed);
					tracing::warn!(err = %error, event = %event.event, "event webhook delivery failed");
				}
			});
		}
		Self { tx, workers }
	}
}

/// Resolves incoming RTMP publishes to target sets and holds global break-glass state.
pub struct Router {
	static_routes: Vec<StaticRoute>,
	webhook: WebhookConfig,
	http: reqwest::Client,
	break_glass: RwLock<BreakGlassState>,
	events: std::sync::Mutex<Option<EventQueue>>,
	metrics: Arc<Metrics>,
}

impl Router {
	/// Build a router with static routes, optional webhook config, and a shared HTTP client.
	pub fn new(static_routes: Vec<StaticRoute>, webhook: WebhookConfig, http: reqwest::Client) -> Arc<Self> {
		Self::configured(
			static_routes,
			webhook,
			http,
			crate::config::RtmpConfig::default().max_streams,
			Arc::default(),
		)
	}

	pub(crate) fn configured(
		static_routes: Vec<StaticRoute>,
		webhook: WebhookConfig,
		http: reqwest::Client,
		max_streams: usize,
		metrics: Arc<Metrics>,
	) -> Arc<Self> {
		let events = webhook
			.event_url
			.clone()
			.map(|url| EventQueue::new(http.clone(), url, &webhook, max_streams, metrics.clone()));
		Arc::new(Self {
			events: std::sync::Mutex::new(events),
			metrics,
			static_routes,
			webhook,
			http,
			break_glass: RwLock::new(BreakGlassState::default()),
		})
	}

	/// Current global break-glass state.
	pub async fn break_glass(&self) -> BreakGlassState {
		self.break_glass.read().await.clone()
	}

	/// Replace global break-glass state and stamp `updated_at`.
	pub async fn set_break_glass(&self, mut next: BreakGlassState) -> BreakGlassState {
		next.updated_at = Some(unix_now());
		*self.break_glass.write().await = next.clone();
		self.emit_event(WebhookEvent {
			event: "break_glass.applied".into(),
			timestamp: unix_now(),
			stream_id: None,
			target_id: None,
			group: None,
			detail: next.reason.clone(),
		});
		next
	}

	/// Clear all global break-glass overrides.
	pub async fn clear_break_glass(&self) -> BreakGlassState {
		let cleared = BreakGlassState {
			updated_at: Some(unix_now()),
			..Default::default()
		};
		*self.break_glass.write().await = cleared.clone();
		self.emit_event(WebhookEvent {
			event: "break_glass.cleared".into(),
			timestamp: unix_now(),
			stream_id: None,
			target_id: None,
			group: None,
			detail: None,
		});
		cleared
	}

	/// Authenticate and resolve destinations for an incoming RTMP publish.
	pub async fn resolve(
		&self,
		app: &str,
		stream_key: &str,
		tc_url: Option<&str>,
		peer: SocketAddr,
	) -> anyhow::Result<RouteDecision> {
		self.resolve_inner(app, stream_key, tc_url, peer, false).await
	}

	/// Authorize an Enhanced Broadcasting configuration request without requiring destinations.
	pub(crate) async fn authorize(
		&self,
		app: &str,
		stream_key: &str,
		peer: SocketAddr,
	) -> anyhow::Result<RouteDecision> {
		self.resolve_inner(app, stream_key, None, peer, true).await
	}

	async fn resolve_inner(
		&self,
		app: &str,
		stream_key: &str,
		tc_url: Option<&str>,
		peer: SocketAddr,
		allow_empty_targets: bool,
	) -> anyhow::Result<RouteDecision> {
		let req = RouteRequest {
			app: app.to_string(),
			stream_key: stream_key.to_string(),
			tc_url: tc_url.map(ToOwned::to_owned),
			peer: peer.to_string(),
		};

		if let Some(url) = &self.webhook.route_url {
			match self.call_route_webhook(url, &req, allow_empty_targets).await {
				Ok(decision) => return Ok(decision),
				Err(RouteWebhookError::InvalidResponse(err)) => {
					return Err(err.context("invalid routing webhook approval"));
				}
				Err(RouteWebhookError::Unavailable(err)) if self.webhook.fallback_to_static => {
					tracing::warn!(%err, "routing webhook unavailable, falling back to static routes");
				}
				Err(RouteWebhookError::Unavailable(err)) if allow_empty_targets => {
					return Err(err.context("routing service unavailable"));
				}
				Err(RouteWebhookError::Unavailable(err)) => {
					tracing::warn!(%err, "routing webhook unavailable");
					return Ok(RouteDecision {
						allow: false,
						stream_id: None,
						reason: Some("routing service unavailable".into()),
						targets: Vec::new(),
					});
				}
			}
		}

		self.match_static(app, stream_key)
	}

	async fn call_route_webhook(
		&self,
		url: &Url,
		req: &RouteRequest,
		allow_empty_targets: bool,
	) -> Result<RouteDecision, RouteWebhookError> {
		let timeout = if allow_empty_targets {
			// Leave half a second for static fallback and generating the OBS reply.
			self.webhook
				.timeout()
				.min(crate::multitrack::DEADLINE.saturating_sub(Duration::from_millis(500)))
		} else {
			self.webhook.timeout()
		};
		let mut builder = self.http.post(url.clone()).timeout(timeout).json(req);
		if let Some(token) = &self.webhook.bearer_token {
			builder = builder.bearer_auth(token);
		}
		let resp = builder
			.send()
			.await
			.map_err(|err| RouteWebhookError::Unavailable(err.without_url().into()))?;
		// A denial is a routing decision. Only webhook failures may fall back to static routes.
		if resp.status() == reqwest::StatusCode::FORBIDDEN || resp.status() == reqwest::StatusCode::UNAUTHORIZED {
			return Ok(RouteDecision {
				allow: false,
				stream_id: None,
				reason: Some("unauthorized".into()),
				targets: Vec::new(),
			});
		}
		let value = webhook_json(resp).await.map_err(RouteWebhookError::Unavailable)?;
		let Some(allow) = value.get("allow").and_then(Value::as_bool) else {
			return Err(RouteWebhookError::Unavailable(anyhow::anyhow!(
				"expected boolean allow"
			)));
		};
		if !allow {
			if value
				.get("targets")
				.is_some_and(|targets| targets.as_array().is_some_and(|items| !items.is_empty()))
			{
				tracing::warn!("routing webhook denial included targets; ignoring them");
			}
			let reason = value.get("reason").and_then(Value::as_str).map(ToOwned::to_owned);
			return Ok(RouteDecision {
				allow: false,
				stream_id: None,
				reason,
				targets: Vec::new(),
			});
		}

		Self::approval(&value, allow_empty_targets).map_err(RouteWebhookError::InvalidResponse)
	}

	fn approval(value: &Value, allow_empty_targets: bool) -> anyhow::Result<RouteDecision> {
		if value.as_object().is_some_and(|fields| {
			fields
				.keys()
				.any(|key| !matches!(key.as_str(), "allow" | "stream_id" | "reason" | "targets"))
		}) {
			tracing::warn!("routing webhook response contains unknown fields");
		}
		// RouteDecision serializes absent optional strings as null.
		let string = |field: &str| match value.get(field) {
			None | Some(Value::Null) => Ok(None),
			Some(Value::String(text)) => Ok(Some(text.clone())),
			Some(_) => anyhow::bail!("{field} must be a string"),
		};
		let stream_id = string("stream_id")?;
		if let Some(id) = &stream_id {
			anyhow::ensure!(
				!matches!(id.as_str(), "" | "." | "..")
					&& !id.contains('/')
					&& !id.chars().any(|ch| ch.is_whitespace() || ch.is_control()),
				"unaddressable stream_id"
			);
		}
		let reason = string("reason")?;
		let values: &[Value] = match value.get("targets") {
			None => &[],
			Some(Value::Array(targets)) => targets,
			Some(_) => anyhow::bail!("targets must be an array"),
		};
		let mut targets = Vec::with_capacity(values.len());
		for (index, value) in values.iter().enumerate() {
			targets.push(parse_target_json(value).map_err(|err| anyhow::anyhow!("invalid target {index}: {err:?}"))?);
		}
		if !allow_empty_targets || !targets.is_empty() {
			validate_targets_strict(&targets)?;
		}
		Ok(RouteDecision {
			allow: true,
			stream_id,
			reason,
			targets,
		})
	}

	fn match_static(&self, app: &str, stream_key: &str) -> anyhow::Result<RouteDecision> {
		for route in &self.static_routes {
			if !route.matches(app, stream_key) {
				continue;
			}
			let mut targets = Vec::with_capacity(route.targets.len());
			for tmpl in &route.targets {
				targets.push(expand_static_target(tmpl, app, stream_key)?);
			}
			return Ok(RouteDecision {
				allow: true,
				stream_id: None,
				reason: None,
				targets,
			});
		}
		Ok(RouteDecision {
			allow: false,
			stream_id: None,
			reason: Some("no matching route".into()),
			targets: Vec::new(),
		})
	}

	/// Enqueue without blocking a publisher on the HTTP service.
	pub fn emit_event(&self, event: WebhookEvent) {
		let events = self.events.lock().unwrap();
		if let Some(queue) = events.as_ref()
			&& let Err(err) = queue.tx.try_send(event)
		{
			self.metrics.webhook_errors_total.fetch_add(1, Ordering::Relaxed);
			tracing::warn!(%err, "dropping lifecycle event");
		}
	}

	pub(crate) async fn flush(&self) {
		let queue = self.events.lock().unwrap().take();
		if let Some(EventQueue { tx, workers }) = queue {
			drop(tx);
			workers.join_all().await;
		}
	}
}

pub(crate) fn expand_static_target(tmpl: &StaticTarget, app: &str, stream_key: &str) -> anyhow::Result<TargetSpec> {
	anyhow::ensure!(
		matches!(tmpl.kind.as_str(), "moq" | "rtmp"),
		"unsupported target kind `{}` (expected `moq` or `rtmp`)",
		tmpl.kind
	);
	// Scan only the template. A literal "{stream_key}" in an incoming app must
	// never trigger a second substitution into a public MoQ endpoint.
	let interpolate = |field: &str, mut template: &str| -> anyhow::Result<String> {
		let mut output = String::with_capacity(template.len());
		while let Some(pos) = template.find(['{', '}']) {
			output.push_str(&template[..pos]);
			anyhow::ensure!(
				template.as_bytes()[pos] == b'{',
				"invalid {field} template: unmatched `}}`"
			);
			template = &template[pos + 1..];
			let Some(end) = template.find(['{', '}']) else {
				anyhow::bail!("invalid {field} template: unmatched `{{`");
			};
			anyhow::ensure!(
				template.as_bytes()[end] == b'}',
				"invalid {field} template: nested `{{`"
			);
			match &template[..end] {
				"app" => output.push_str(app),
				"stream_key" if tmpl.kind == "rtmp" => output.push_str(stream_key),
				"stream_key" => anyhow::bail!(
					"MoQ target {field} must not contain {{stream_key}} because endpoints and broadcast paths are public and logged. Use a fixed broadcast name or webhook.route_url"
				),
				_ => {
					let allowed = if tmpl.kind == "rtmp" {
						"{app}, {stream_key}"
					} else {
						"{app}"
					};
					anyhow::bail!("invalid {field} template placeholder (allowed: {allowed})");
				}
			}
			template = &template[end + 1..];
		}
		output.push_str(template);
		Ok(output)
	};
	let url = parse_target_url(&interpolate("url", &tmpl.url)?)?;
	let destination = match tmpl.kind.as_str() {
		"moq" => {
			anyhow::ensure!(
				tmpl.stream_key.is_none(),
				"stream_key is only valid for kind = \"rtmp\""
			);
			Destination::Moq {
				url,
				broadcast: interpolate("broadcast", tmpl.broadcast.as_deref().unwrap_or_default())?,
			}
		}
		"rtmp" => {
			anyhow::ensure!(tmpl.broadcast.is_none(), "broadcast is only valid for kind = \"moq\"");
			Destination::Rtmp {
				url,
				stream_key: tmpl
					.stream_key
					.as_deref()
					.map(|template| interpolate("stream_key", template))
					.transpose()?,
			}
		}
		other => anyhow::bail!("unsupported target kind `{other}` (expected `moq` or `rtmp`)"),
	};
	Ok(TargetSpec {
		id: tmpl.id.clone(),
		group: tmpl.group.clone(),
		role: tmpl.role,
		destination,
	})
}

pub fn unix_now() -> u64 {
	SystemTime::now()
		.duration_since(UNIX_EPOCH)
		.unwrap_or_default()
		.as_secs()
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn break_glass_disables_and_promotes_groups() {
		let moq = TargetSpec {
			id: "moq-1".into(),
			group: Some("moq".into()),
			role: TargetRole::Active,
			destination: Destination::Moq {
				url: Url::parse("https://relay.example.com/live").unwrap(),
				broadcast: "cam0".into(),
			},
		};
		let rtmp = TargetSpec {
			id: "rtmp-backup".into(),
			group: Some("rtmp".into()),
			role: TargetRole::Standby,
			destination: Destination::Rtmp {
				url: Url::parse("rtmps://backup.example.com/app/key").unwrap(),
				stream_key: None,
			},
		};

		let mut bg = BreakGlassState::default();
		assert_eq!(bg.effective_role(&moq), Some(TargetRole::Active));
		assert_eq!(bg.effective_role(&rtmp), Some(TargetRole::Standby));

		bg.disabled_groups.insert("moq".into());
		bg.promoted_groups.insert("rtmp".into());
		assert_eq!(bg.effective_role(&moq), None);
		assert_eq!(bg.effective_role(&rtmp), Some(TargetRole::Active));
	}
}
