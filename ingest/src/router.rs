//! Per-broadcaster routing engine: HTTP webhook, static fallback table, and global break-glass.

use std::collections::BTreeSet;
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use tokio::sync::{Mutex, RwLock, mpsc};
use tokio::task::JoinSet;
use url::Url;

use crate::config::{StaticRoute, StaticTarget, WebhookConfig};
use crate::metrics::Metrics;
use crate::target::{Destination, TargetRole, TargetSpec};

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
		let req = RouteRequest {
			app: app.to_string(),
			stream_key: stream_key.to_string(),
			tc_url: tc_url.map(ToOwned::to_owned),
			peer: peer.to_string(),
		};

		if let Some(url) = &self.webhook.route_url {
			match self.call_route_webhook(url, &req).await {
				Ok(decision) => return Ok(decision),
				Err(err) => {
					tracing::warn!(%err, app = %app, "routing webhook request failed");
					if !self.webhook.fallback_to_static {
						return Ok(RouteDecision {
							allow: false,
							stream_id: None,
							reason: Some("routing service unavailable".into()),
							targets: Vec::new(),
						});
					}
					tracing::warn!(app = %app, "falling back to static routes because webhook failed");
				}
			}
		}

		self.match_static(app, stream_key)
	}

	async fn call_route_webhook(&self, url: &Url, req: &RouteRequest) -> anyhow::Result<RouteDecision> {
		let mut builder = self.http.post(url.clone()).timeout(self.webhook.timeout()).json(req);
		if let Some(token) = &self.webhook.bearer_token {
			builder = builder.bearer_auth(token);
		}
		let resp = builder.send().await?;
		// A denial is a routing decision. Only webhook failures may fall back to static routes.
		if resp.status() == reqwest::StatusCode::FORBIDDEN || resp.status() == reqwest::StatusCode::UNAUTHORIZED {
			return Ok(RouteDecision {
				allow: false,
				stream_id: None,
				reason: Some("unauthorized".into()),
				targets: Vec::new(),
			});
		}
		anyhow::ensure!(resp.status().is_success(), "routing webhook returned {}", resp.status());
		Ok(resp.json().await?)
	}

	fn match_static(&self, app: &str, stream_key: &str) -> anyhow::Result<RouteDecision> {
		for route in &self.static_routes {
			if !matches_pattern(route.app.as_deref(), app) {
				continue;
			}
			if route.stream_key != "*" && route.stream_key != stream_key {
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

fn matches_pattern(pattern: Option<&str>, value: &str) -> bool {
	match pattern {
		None | Some("*") => true,
		Some(pat) => pat == value,
	}
}

pub(crate) fn expand_static_target(tmpl: &StaticTarget, app: &str, stream_key: &str) -> anyhow::Result<TargetSpec> {
	let interpolate = |s: &str| s.replace("{app}", app).replace("{stream_key}", stream_key);
	let url = Url::parse(&interpolate(&tmpl.url))?;
	let destination = match tmpl.kind.as_str() {
		"moq" => {
			anyhow::ensure!(
				tmpl.stream_key.is_none(),
				"stream_key is only valid for kind = \"rtmp\""
			);
			Destination::Moq {
				url,
				broadcast: interpolate(tmpl.broadcast.as_deref().unwrap_or_default()),
			}
		}
		"rtmp" => {
			anyhow::ensure!(tmpl.broadcast.is_none(), "broadcast is only valid for kind = \"moq\"");
			Destination::Rtmp {
				url,
				stream_key: tmpl.stream_key.as_deref().map(interpolate),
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
			group: "moq".into(),
			role: TargetRole::Active,
			destination: Destination::Moq {
				url: Url::parse("https://relay.example.com/live").unwrap(),
				broadcast: "cam0".into(),
			},
		};
		let rtmp = TargetSpec {
			id: "rtmp-backup".into(),
			group: "rtmp".into(),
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
