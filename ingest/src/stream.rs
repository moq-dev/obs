//! Live stream supervisor, registry, isolated fanout, automatic failover, and hot-attach control.

use std::collections::{HashMap, HashSet};
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Instant;

use moq_rtmp::{HeaderCache, Publish, Stream as RtmpStream};
use serde::Serialize;
use tokio::sync::{RwLock, mpsc, oneshot, watch};
use tokio::task::JoinHandle;
use uuid::Uuid;

use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::router::{BreakGlassState, Router, WebhookEvent, unix_now};
use crate::sink::{Dialer, Event, SinkInput, TargetStatus, Worker};
use crate::target::{Destination, TargetRole, TargetSpec, TargetState};

/// Commands sent from the Admin API to a live [`StreamSession`].
pub enum StreamCommand {
	/// Replace this stream's configured target specs live without dropping the encoder.
	UpdateTargets(Vec<TargetSpec>),
	/// Re-evaluate active/standby/disabled targets against the latest global break-glass state.
	ApplyBreakGlass(BreakGlassState),
	/// Disconnect this stream, optionally aborting target teardown for a replacement takeover.
	Terminate { abort: bool },
}

/// Snapshot of a single target returned by `GET /v1/streams`.
#[derive(Clone, Debug, Serialize)]
pub struct TargetView {
	pub id: String,
	pub group: String,
	pub kind: String,
	pub role: TargetRole,
	pub state: TargetState,
	pub endpoint: String,
	#[serde(skip_serializing_if = "Option::is_none")]
	pub last_error: Option<String>,
	pub messages_forwarded: u64,
	pub bytes_forwarded: u64,
	pub messages_dropped: u64,
	pub reconnects: u64,
}

/// Snapshot of one live stream returned by `GET /v1/streams`.
#[derive(Clone, Debug, Serialize)]
pub struct StreamView {
	pub id: String,
	pub app: String,
	pub peer: String,
	pub started_at: u64,
	pub uptime_secs: u64,
	pub has_video_header: bool,
	pub has_audio_header: bool,
	pub has_metadata: bool,
	pub failover_active: bool,
	pub targets: Vec<TargetView>,
}

struct RegisteredStream {
	token: u64,
	app: String,
	peer: SocketAddr,
	started_at_unix: u64,
	started_at: Instant,
	headers: Arc<RwLock<HeaderCache>>,
	statuses: Arc<RwLock<Vec<Arc<TargetStatus>>>>,
	failover_active: Arc<RwLock<bool>>,
	cmd_tx: mpsc::UnboundedSender<StreamCommand>,
	done: oneshot::Receiver<()>,
}

/// Thread-safe registry of every active RTMP ingest stream on this node.
pub struct StreamRegistry {
	streams: RwLock<HashMap<String, RegisteredStream>>,
	max_streams: usize,
	next_token: AtomicU64,
}

struct StreamSnapshotRef {
	id: String,
	app: String,
	peer: SocketAddr,
	started_at_unix: u64,
	started_at: Instant,
	headers: Arc<RwLock<HeaderCache>>,
	statuses: Arc<RwLock<Vec<Arc<TargetStatus>>>>,
	failover_active: Arc<RwLock<bool>>,
}

impl StreamRegistry {
	pub fn new(max_streams: usize) -> Arc<Self> {
		Arc::new(Self {
			streams: RwLock::new(HashMap::new()),
			max_streams,
			next_token: AtomicU64::new(1),
		})
	}

	pub async fn active_count(&self) -> usize {
		self.streams.read().await.len()
	}

	/// Return snapshots of every active stream (secrets redacted).
	pub async fn list(&self) -> Vec<StreamView> {
		let entries: Vec<StreamSnapshotRef> = {
			let map = self.streams.read().await;
			map.iter()
				.map(|(id, s)| StreamSnapshotRef {
					id: id.clone(),
					app: s.app.clone(),
					peer: s.peer,
					started_at_unix: s.started_at_unix,
					started_at: s.started_at,
					headers: s.headers.clone(),
					statuses: s.statuses.clone(),
					failover_active: s.failover_active.clone(),
				})
				.collect()
		};

		let mut views = Vec::with_capacity(entries.len());
		for entry in entries {
			let StreamSnapshotRef {
				id,
				app,
				peer,
				started_at_unix,
				started_at,
				headers,
				statuses,
				failover_active,
			} = entry;
			let hdr = headers.read().await;
			let (has_video_header, has_audio_header, has_metadata) =
				(hdr.has_video_header(), hdr.has_audio_header(), hdr.has_metadata());
			drop(hdr);

			let status_list = statuses.read().await.clone();
			let mut targets = Vec::with_capacity(status_list.len());
			for st in status_list {
				let state = *st.state.read().await;
				let last_error = st.last_error.read().await.clone();
				targets.push(TargetView {
					id: st.spec.id.clone(),
					group: st.spec.effective_group().to_string(),
					kind: st.spec.destination.kind_name().to_string(),
					role: st.spec.role,
					state,
					endpoint: st.spec.destination.redacted_endpoint(),
					last_error,
					messages_forwarded: st.messages_forwarded.load(Ordering::Relaxed),
					bytes_forwarded: st.bytes_forwarded.load(Ordering::Relaxed),
					messages_dropped: st.messages_dropped.load(Ordering::Relaxed),
					reconnects: st.reconnects.load(Ordering::Relaxed),
				});
			}

			views.push(StreamView {
				id,
				app,
				peer: peer.to_string(),
				started_at: started_at_unix,
				uptime_secs: started_at.elapsed().as_secs(),
				has_video_header,
				has_audio_header,
				has_metadata,
				failover_active: *failover_active.read().await,
				targets,
			});
		}
		views
	}

	/// Send a live target update to one active stream. Returns `false` if not found.
	pub async fn update_targets(&self, stream_id: &str, targets: Vec<TargetSpec>) -> bool {
		let map = self.streams.read().await;
		let Some(entry) = map.get(stream_id) else {
			return false;
		};
		entry.cmd_tx.send(StreamCommand::UpdateTargets(targets)).is_ok()
	}

	/// Broadcast a global break-glass update to every active stream.
	pub async fn apply_break_glass(&self, state: BreakGlassState) -> usize {
		let map = self.streams.read().await;
		let mut notified = 0;
		for entry in map.values() {
			if entry.cmd_tx.send(StreamCommand::ApplyBreakGlass(state.clone())).is_ok() {
				notified += 1;
			}
		}
		notified
	}

	/// Forcibly terminate one active stream. Returns `false` if not found.
	pub async fn terminate(&self, stream_id: &str) -> bool {
		let map = self.streams.read().await;
		let Some(entry) = map.get(stream_id) else {
			return false;
		};
		entry.cmd_tx.send(StreamCommand::Terminate { abort: false }).is_ok()
	}

	async fn register(&self, id: String, mut entry: RegisteredStream) -> Option<(u64, Option<oneshot::Receiver<()>>)> {
		let mut map = self.streams.write().await;
		if map.len() >= self.max_streams && !map.contains_key(&id) {
			return None;
		}
		entry.token = self.next_token.fetch_add(1, Ordering::Relaxed);
		let token = entry.token;
		let old = map.insert(id, entry);
		if let Some(old) = &old {
			let _ = old.cmd_tx.send(StreamCommand::Terminate { abort: true });
		}
		Some((token, old.map(|old| old.done)))
	}

	async fn unregister(&self, id: &str, token: u64) {
		let mut map = self.streams.write().await;
		if map.get(id).is_some_and(|entry| entry.token == token) {
			map.remove(id);
		}
	}
}

/// Shared runtime dependencies passed to every accepted RTMP publish session.
#[derive(Clone)]
pub struct Runtime {
	pub router: Arc<Router>,
	pub registry: Arc<StreamRegistry>,
	pub moq_client: moq_tokio::Client,
	pub rtmp_tls: Arc<rustls::ClientConfig>,
	pub failover: FailoverConfig,
	pub metrics: Arc<Metrics>,
	pub shutdown_rx: watch::Receiver<bool>,
	pub origin_pool: moq_net::cache::Pool,
}

struct RunningTarget {
	status: Arc<TargetStatus>,
	tx: mpsc::Sender<SinkInput>,
	shutdown_tx: watch::Sender<Option<bool>>,
	handle: JoinHandle<()>,
	dropped_since_last_send: bool,
}

// Cancellation of a session (including its drain) must not detach a live publisher.
impl Drop for RunningTarget {
	fn drop(&mut self) {
		self.handle.abort();
	}
}

impl RunningTarget {
	fn enqueue(&mut self, message: &Arc<moq_rtmp::Message>, video_seen: bool, metrics: &Metrics) {
		let input = SinkInput::Message {
			message: message.clone(),
			discontinuity: self.dropped_since_last_send,
			video_seen,
		};
		match self.tx.try_send(input) {
			Ok(()) => self.dropped_since_last_send = false,
			Err(mpsc::error::TrySendError::Closed(_)) => {}
			Err(mpsc::error::TrySendError::Full(_)) => {
				self.dropped_since_last_send = true;
				let drops = self.status.messages_dropped.fetch_add(1, Ordering::Relaxed) + 1;
				metrics.messages_dropped_total.fetch_add(1, Ordering::Relaxed);
				if drops.is_power_of_two() {
					tracing::warn!(target_id = %self.status.spec.id, drops, "target queue full, dropping media");
				}
			}
		}
	}

	async fn finish(mut self, unpublished: bool, mut shutdown: watch::Receiver<bool>) {
		// Only a clean unpublish has a tail worth flushing. Never wait for queue space
		// on a disconnected publisher or let a stalled drain delay server shutdown.
		if !unpublished || *shutdown.borrow() {
			return self.stop().await;
		}
		// Wake dialing and backing-off workers. Connected workers drain through the last frame.
		let _ = self.shutdown_tx.send(Some(true));
		tokio::select! {
			_ = shutdown.changed() => self.stop().await,
			_ = async {
				let _ = self.tx.send(SinkInput::Shutdown { unpublished: true }).await;
				let _ = (&mut self.handle).await;
			} => {}
		}
	}

	async fn stop(mut self) {
		// Retiring a publisher must also interrupt a stalled write or a full queue.
		// Joining drops the transport before its slot can be dialed again.
		self.handle.abort();
		let _ = (&mut self.handle).await;
	}
}

#[derive(Default)]
struct Cutover {
	draining: Vec<RunningTarget>,
	pending: HashSet<String>,
	deadline: Option<tokio::time::Instant>,
}

impl Cutover {
	async fn retire(&mut self, statuses: &RwLock<Vec<Arc<TargetStatus>>>) {
		self.deadline = None;
		self.pending.clear();
		statuses
			.write()
			.await
			.retain(|status| !self.draining.iter().any(|t| Arc::ptr_eq(status, &t.status)));
		for target in self.draining.drain(..) {
			target.stop().await;
		}
	}
}

async fn deadline(at: Option<tokio::time::Instant>) {
	match at {
		Some(at) => tokio::time::sleep_until(at).await,
		None => std::future::pending().await,
	}
}

struct DormantTarget {
	status: Arc<TargetStatus>,
}

/// Handle one incoming RTMP [`Publish`] end-to-end: authorize/route, open, fan out,
/// supervise failover and live break-glass commands, and clean up.
pub async fn handle_publish<S: RtmpStream>(publish: Publish<S>, rt: Runtime) {
	let peer = publish.peer();
	let app = publish.app().to_string();
	let stream_key = strip_client_config_id(publish.stream_key());
	let tc_url = publish.tc_url().map(ToOwned::to_owned);

	let mut shutdown_rx = rt.shutdown_rx.clone();
	let route = tokio::select! {
		_ = shutdown_rx.changed() => return,
		result = rt.router.resolve(&app, &stream_key, tc_url.as_deref(), peer) => result,
	};
	let decision = match route {
		Ok(decision) => decision,
		Err(err) => {
			tracing::warn!(%peer, %app, err = %format!("{err:#}"), "routing error; rejecting publish");
			rt.metrics.streams_rejected_total.fetch_add(1, Ordering::Relaxed);
			crate::reject(publish.reject("routing error")).await;
			return;
		}
	};

	if !decision.allow {
		let reason = decision.reason.as_deref().unwrap_or("publish denied");
		tracing::info!(%peer, %app, %reason, "publish rejected by router");
		rt.metrics.streams_rejected_total.fetch_add(1, Ordering::Relaxed);
		crate::reject(publish.reject(reason)).await;
		return;
	}

	let stream_id = decision.stream_id.unwrap_or_else(|| Uuid::now_v7().to_string());

	let headers = Arc::new(RwLock::new(HeaderCache::default()));
	let statuses = Arc::new(RwLock::new(Vec::new()));
	let failover_active = Arc::new(RwLock::new(false));
	let (cmd_tx, mut cmd_rx) = mpsc::unbounded_channel();

	let (done_tx, done) = oneshot::channel();
	let predecessor = rt
		.registry
		.register(
			stream_id.clone(),
			RegisteredStream {
				token: 0,
				app: app.clone(),
				peer,
				started_at_unix: unix_now(),
				started_at: Instant::now(),
				headers: headers.clone(),
				statuses: statuses.clone(),
				failover_active: failover_active.clone(),
				cmd_tx,
				done,
			},
		)
		.await;
	let Some((token, predecessor)) = predecessor else {
		tracing::warn!(%peer, %app, "max_streams capacity reached; rejecting publish");
		rt.metrics.streams_rejected_total.fetch_add(1, Ordering::Relaxed);
		crate::reject(publish.reject("server at capacity")).await;
		return;
	};
	// Keep the registration visible to admin commands, without holding the registry
	// lock while the previous publisher releases its upstream key.
	if let Some(done) = predecessor
		&& tokio::time::timeout(std::time::Duration::from_secs(2), done)
			.await
			.is_err()
	{
		tracing::warn!(%stream_id, "previous publisher still draining at takeover deadline");
	}
	if cmd_rx.is_closed() || *rt.shutdown_rx.borrow() {
		rt.registry.unregister(&stream_id, token).await;
		return;
	}

	let mut published = match publish.open().await {
		Ok(p) => p,
		Err(err) => {
			tracing::warn!(%stream_id, %peer, %app, %err, "failed to open RTMP publish");
			rt.registry.unregister(&stream_id, token).await;
			return;
		}
	};

	rt.metrics.streams_accepted_total.fetch_add(1, Ordering::Relaxed);
	rt.metrics.streams_active.fetch_add(1, Ordering::Relaxed);
	rt.router.emit_event(WebhookEvent {
		event: "stream.started".into(),
		timestamp: unix_now(),
		stream_id: Some(stream_id.clone()),
		target_id: None,
		group: None,
		detail: Some(app.clone()),
	});

	let (health_tx, mut health_rx) = mpsc::unbounded_channel();
	let mut cutover = Cutover::default();
	let mut configured_targets = decision.targets;
	let mut break_glass = rt.router.break_glass().await;
	let mut running: HashMap<String, RunningTarget> = HashMap::new();
	let mut dormant: HashMap<String, DormantTarget> = HashMap::new();
	let mut auto_promoted = false;
	let mut cmd_closed = false;
	let mut video_seen = false;

	reconcile_targets(
		&stream_id,
		&configured_targets,
		&break_glass,
		auto_promoted,
		false,
		&mut running,
		&mut cutover,
		&mut dormant,
		&statuses,
		&headers,
		&health_tx,
		&rt,
	)
	.await;

	let mut failover_deadline = None;
	update_failover_timer(&running, &dormant, auto_promoted, &rt.failover, &mut failover_deadline).await;
	let mut unpublished = false;
	let mut terminated = false;
	let ended_reason;

	loop {
		tokio::select! {
			biased;
			_ = shutdown_rx.changed() => {
				ended_reason = "shutdown".into();
				break;
			}
			_ = deadline(cutover.deadline) => {
				tracing::warn!(%stream_id, pending = ?cutover.pending, "cutover timed out");
				cutover.retire(&statuses).await;
			}
			cmd = cmd_rx.recv(), if !cmd_closed => {
				let reset_failover = match cmd {
					Some(StreamCommand::UpdateTargets(next_targets)) => {
						tracing::info!(%stream_id, count = next_targets.len(), "updating stream targets live");
						configured_targets = next_targets;
						true
					}
					Some(StreamCommand::ApplyBreakGlass(next_bg)) => {
						tracing::warn!(%stream_id, ?next_bg, "applying global break-glass to live stream");
						let restored = configured_targets.iter().any(|target| {
							target.role == TargetRole::Active
								&& break_glass.effective_role(target).is_none()
								&& next_bg.effective_role(target).is_some()
						});
						break_glass = next_bg;
						restored
					}
					Some(StreamCommand::Terminate { abort }) => {
						tracing::info!(%stream_id, abort, "stream terminated");
						terminated = abort;
						ended_reason = "terminated".into();
						break;
					}
					None => {
						cmd_closed = true;
						continue;
					}
				};
				if reset_failover {
					auto_promoted = false;
					*failover_active.write().await = false;
					failover_deadline = None;
				}
				reconcile_targets(
					&stream_id,
					&configured_targets,
					&break_glass,
					auto_promoted,
					true,
					&mut running,
					&mut cutover,
					&mut dormant,
					&statuses,
					&headers,
					&health_tx,
					&rt,
				)
				.await;
				// An empty set or a retained worker in backoff may send no further health events.
				update_failover_timer(&running, &dormant, auto_promoted, &rt.failover, &mut failover_deadline).await;
			}
			Some((status, event)) = health_rx.recv() => {
				// Queued events from a previous generation can carry the same ID.
				let id = &status.spec.id;
				if !running.get(id).is_some_and(|target| Arc::ptr_eq(&target.status, &status)) {
					continue;
				}
				let Event::Health(update) = event else {
					if cutover.pending.remove(id) && cutover.pending.is_empty() {
						cutover.retire(&statuses).await;
					}
					continue;
				};
				if update.state == TargetState::Connected {
					rt.router.emit_event(WebhookEvent {
						event: "target.connected".into(),
						timestamp: unix_now(),
						stream_id: Some(stream_id.clone()),
						target_id: Some(update.target_id.clone()),
						group: Some(update.group.clone()),
						detail: None,
					});
				} else if matches!(update.state, TargetState::Reconnecting | TargetState::Failed) {
					rt.router.emit_event(WebhookEvent {
						event: "target.failed".into(),
						timestamp: unix_now(),
						stream_id: Some(stream_id.clone()),
						target_id: Some(update.target_id.clone()),
						group: Some(update.group.clone()),
						detail: update.detail.clone(),
					});
				}
				update_failover_timer(&running, &dormant, auto_promoted, &rt.failover, &mut failover_deadline).await;
			}
			_ = deadline(failover_deadline) => {
				failover_deadline = None;
				if !auto_promoted && !dormant.is_empty() && all_running_unhealthy(&running).await {
					auto_promoted = true;
					*failover_active.write().await = true;
					rt.metrics.failovers_total.fetch_add(1, Ordering::Relaxed);
					tracing::warn!(%stream_id, "primary targets unhealthy past failover window; promoting standby targets");
					rt.router.emit_event(WebhookEvent {
						event: "failover.activated".into(),
						timestamp: unix_now(),
						stream_id: Some(stream_id.clone()),
						target_id: None,
						group: None,
						detail: Some("primary targets unhealthy; standby promoted".into()),
					});
					reconcile_targets(
						&stream_id,
						&configured_targets,
						&break_glass,
						auto_promoted,
						true,
						&mut running,
						&mut cutover,
						&mut dormant,
						&statuses,
						&headers,
						&health_tx,
						&rt,
					)
					.await;
				}
			}
			msg = published.next() => {
				match msg {
					Ok(Some(msg)) => {
						let len = msg.data.len() as u64;
						rt.metrics.messages_ingested_total.fetch_add(1, Ordering::Relaxed);
						rt.metrics.bytes_ingested_total.fetch_add(len, Ordering::Relaxed);
						video_seen |= msg.kind == moq_rtmp::MessageKind::Video;
						headers.write().await.observe(&msg);
						let shared = Arc::new(msg);
						for target in running.values_mut().chain(cutover.draining.iter_mut()) {
							target.enqueue(&shared, video_seen, &rt.metrics);
						}
					}
					Ok(None) => {
						unpublished = published.unpublished();
						ended_reason = if unpublished { "unpublished" } else { "disconnected" }.into();
						break;
					}
					Err(err) => {
						tracing::warn!(%stream_id, %peer, %app, %err, "RTMP ingest ended with error");
						ended_reason = err.to_string();
						break;
					}
				}
			}
		}
	}

	// Free the slot as soon as the encoder leaves: a cleanly finished MoQ sink keeps its
	// broadcast up for late subscribers (`moq_mux::Linger::DEFAULT`, 30 s), and a reconnecting
	// encoder must not be refused (or have its registry entry removed) while that runs.
	drop(published);
	rt.registry.unregister(&stream_id, token).await;
	rt.metrics.streams_active.fetch_sub(1, Ordering::Relaxed);
	rt.router.emit_event(WebhookEvent {
		event: "stream.ended".into(),
		timestamp: unix_now(),
		stream_id: Some(stream_id.clone()),
		target_id: None,
		group: None,
		detail: Some(ended_reason),
	});
	tracing::info!(%stream_id, %peer, %app, unpublished, "RTMP ingest session finished");

	// Drain every target concurrently so one slow sink never idles its siblings.
	let mut drains = tokio::task::JoinSet::new();
	for target in running.into_values().chain(cutover.draining) {
		drains.spawn(target.finish(unpublished && !terminated, shutdown_rx.clone()));
	}
	drains.join_all().await;
	let _ = done_tx.send(());
	tracing::debug!(%stream_id, "RTMP ingest targets drained");
}

// OBS adds this routing-independent field for a nonempty GoLive config_id.
// Keep the raw encoding, order, duplicates and empty values of the user's query.
fn strip_client_config_id(key: &str) -> String {
	let Some((base, query)) = key.split_once('?') else {
		return key.into();
	};
	let mut result = base.to_owned();
	let mut separator = '?';
	for item in query.split('&') {
		if item.split('=').next() != Some("clientConfigId") {
			result.push(separator);
			result.push_str(item);
			separator = '&';
		}
	}
	result
}

async fn all_running_unhealthy(running: &HashMap<String, RunningTarget>) -> bool {
	for target in running.values() {
		if *target.status.state.read().await == TargetState::Connected {
			return false;
		}
	}
	true
}

async fn update_failover_timer(
	running: &HashMap<String, RunningTarget>,
	dormant: &HashMap<String, DormantTarget>,
	auto_promoted: bool,
	failover: &FailoverConfig,
	deadline: &mut Option<tokio::time::Instant>,
) {
	if !auto_promoted && !dormant.is_empty() && all_running_unhealthy(running).await {
		deadline.get_or_insert_with(|| tokio::time::Instant::now() + failover.failover_after());
	} else {
		*deadline = None;
	}
}

/// Reconcile running and dormant target workers against `(configured_targets, break_glass, auto_promoted)`.
#[allow(
	clippy::too_many_arguments,
	reason = "stream supervisor wires per-target channels and state"
)]
async fn reconcile_targets(
	stream_id: &str,
	configured: &[TargetSpec],
	break_glass: &BreakGlassState,
	auto_promoted: bool,
	hot_attach: bool,
	running: &mut HashMap<String, RunningTarget>,
	cutover: &mut Cutover,
	dormant: &mut HashMap<String, DormantTarget>,
	statuses: &Arc<RwLock<Vec<Arc<TargetStatus>>>>,
	headers: &Arc<RwLock<HeaderCache>>,
	health_tx: &mpsc::UnboundedSender<(Arc<TargetStatus>, Event)>,
	rt: &Runtime,
) {
	let mut desired_active: HashMap<String, TargetSpec> = HashMap::new();
	let mut desired_standby: HashMap<String, TargetSpec> = HashMap::new();
	let mut disabled_views: Vec<Arc<TargetStatus>> = Vec::new();

	for spec in configured {
		match break_glass.effective_role(spec) {
			None => {
				disabled_views.push(TargetStatus::new(spec.clone(), TargetState::Disabled));
			}
			Some(TargetRole::Active) => {
				desired_active.insert(spec.id.clone(), spec.clone());
			}
			Some(TargetRole::Standby) => {
				if auto_promoted {
					desired_active.insert(spec.id.clone(), spec.clone());
				} else {
					desired_standby.insert(spec.id.clone(), spec.clone());
				}
			}
		}
	}

	// A repeated update keeps the original deadline and any outstanding replacements.
	let removed = running.extract_if(|id, cur| {
		desired_active.get(id).is_none_or(|next| {
			next.destination != cur.status.spec.destination || (!auto_promoted && cur.tx.is_closed())
		})
	});
	let mut outgoing = Vec::new();
	for (id, target) in removed {
		cutover.pending.remove(&id);
		outgoing.push(target);
	}
	desired_active.retain(|id, _| !running.contains_key(id));
	if desired_active.is_empty() {
		for target in outgoing {
			target.stop().await;
		}
	} else {
		cutover.draining.extend(outgoing);
	}
	let mut keep = Vec::new();
	for target in cutover.draining.drain(..) {
		if desired_active
			.values()
			.any(|next| target.status.spec.destination.same_publisher(&next.destination))
		{
			target.stop().await;
		} else {
			keep.push(target);
		}
	}
	cutover.draining = keep;
	if cutover.draining.is_empty() {
		cutover.pending.clear();
		cutover.deadline = None;
	} else {
		cutover.pending.extend(desired_active.keys().cloned());
		if cutover.pending.is_empty() {
			cutover.retire(statuses).await;
		} else {
			cutover.deadline.get_or_insert_with(|| {
				tokio::time::Instant::now() + std::time::Duration::from_millis(rt.failover.cutover_timeout_ms)
			});
		}
	}

	// Spawn newly active targets.
	for (id, spec) in desired_active {
		dormant.remove(&id);
		let status = TargetStatus::new(spec, TargetState::Connecting);
		let (tx, rx) = mpsc::channel(rt.failover.target_queue_capacity);
		let (shutdown_tx, shutdown_rx) = watch::channel(None);
		let dialer = match status.spec.destination {
			Destination::Rtmp { .. } => Dialer::Rtmp(rt.rtmp_tls.clone()),
			Destination::Moq { .. } => Dialer::Moq(Box::new(rt.moq_client.clone()), rt.origin_pool.clone()),
		};
		let worker = Worker {
			stream_id: stream_id.to_string(),
			status: status.clone(),
			headers: headers.clone(),
			rx,
			shutdown_rx,
			events: health_tx.clone(),
			failover: rt.failover.clone(),
			metrics: rt.metrics.clone(),
		};
		let handle = tokio::spawn(worker.run(dialer, hot_attach));
		running.insert(
			id,
			RunningTarget {
				status,
				tx,
				shutdown_tx,
				handle,
				dropped_since_last_send: false,
			},
		);
	}

	// Update dormant standby map.
	dormant.retain(|id, _| desired_standby.contains_key(id));
	for (id, spec) in desired_standby {
		dormant.entry(id).or_insert_with(|| DormantTarget {
			status: TargetStatus::new(spec, TargetState::Standby),
		});
	}

	// Refresh status slice exposed to `GET /v1/streams`.
	let mut all_statuses = Vec::with_capacity(running.len() + dormant.len() + disabled_views.len());
	for t in running.values().chain(&cutover.draining) {
		all_statuses.push(t.status.clone());
	}
	for t in dormant.values() {
		all_statuses.push(t.status.clone());
	}
	all_statuses.extend(disabled_views);
	*statuses.write().await = all_statuses;
}

#[cfg(test)]
mod test;
