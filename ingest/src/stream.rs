//! Live stream supervisor, registry, isolated fanout, automatic failover, and hot-attach control.

use std::collections::{BTreeMap, BTreeSet, HashMap};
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

impl TargetView {
	pub(crate) async fn snapshot(spec: &TargetSpec, st: &TargetStatus) -> Self {
		let state = *st.state.read().await;
		let last_error = st.last_error.read().await.clone();
		Self {
			id: spec.id.clone(),
			group: spec.effective_group().to_string(),
			kind: spec.destination.kind_name().to_string(),
			role: spec.role,
			state,
			endpoint: spec.destination.redacted_endpoint(),
			last_error,
			messages_forwarded: st.messages_forwarded.load(Ordering::Relaxed),
			bytes_forwarded: st.bytes_forwarded.load(Ordering::Relaxed),
			messages_dropped: st.messages_dropped.load(Ordering::Relaxed),
			reconnects: st.reconnects.load(Ordering::Relaxed),
		}
	}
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

// Role and group may change without redialing the same destination.
type TargetList = Arc<RwLock<Vec<(Arc<TargetSpec>, Arc<TargetStatus>)>>>;

struct RegisteredStream {
	token: u64,
	app: String,
	peer: SocketAddr,
	started_at_unix: u64,
	started_at: Instant,
	headers: Arc<RwLock<HeaderCache>>,
	statuses: TargetList,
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
	statuses: TargetList,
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
			for (spec, st) in status_list {
				targets.push(TargetView::snapshot(&spec, &st).await);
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

/// Each worker owns a distinct generation, even when a PUT reuses an id.
/// Only active generations can affect health or acknowledge a cutover.
type Generation = u64;

#[derive(Default)]
#[cfg_attr(test, derive(Clone, Debug, Eq, PartialEq, Hash))]
struct Cutover {
	draining: BTreeMap<Generation, Arc<TargetSpec>>,
	pending: BTreeSet<Generation>,
	deadline: Option<tokio::time::Instant>,
}

impl Cutover {
	fn primed(&mut self, generation: Generation) -> bool {
		if self.pending.remove(&generation) && self.pending.is_empty() {
			self.retire();
			return true;
		}
		false
	}

	fn retire(&mut self) {
		*self = Self::default();
	}
}

/// The supervisor owns all routing decisions. Workers report events in order;
/// neither their telemetry locks nor the order in which tasks run is an input.
#[derive(Default)]
#[cfg_attr(test, derive(Clone, Debug, Eq, PartialEq, Hash))]
struct Routing {
	configured: Vec<Arc<TargetSpec>>,
	policy: BreakGlassState,
	auto_promoted: bool,
	failover_deadline: Option<tokio::time::Instant>,
	next: Generation,
	active: BTreeMap<Generation, (Arc<TargetSpec>, TargetState)>,
	cutover: Cutover,
}

impl Routing {
	fn replace(&mut self, targets: Vec<TargetSpec>, now: tokio::time::Instant, config: &FailoverConfig) {
		self.configured = targets.into_iter().map(Arc::new).collect();
		self.reset_failover();
		self.reconcile(now, config);
	}

	fn apply_break_glass(&mut self, policy: BreakGlassState, now: tokio::time::Instant, config: &FailoverConfig) {
		// Restoring a configured primary steps down automatic failover. Repeating
		// an override or changing an unrelated group must not drop its backup.
		if self.configured.iter().any(|target| {
			target.role == TargetRole::Active
				&& self.policy.effective_role(target).is_none()
				&& policy.effective_role(target).is_some()
		}) {
			self.reset_failover();
		}
		self.policy = policy;
		self.reconcile(now, config);
	}

	// A new plan or restored primary gets a full handshake window. The
	// independent deadline on an existing overlap must never move.
	fn reset_failover(&mut self) {
		self.auto_promoted = false;
		self.failover_deadline = None;
	}

	fn inactive(&self) -> impl Iterator<Item = (&Arc<TargetSpec>, TargetState)> {
		self.configured
			.iter()
			.filter_map(|spec| match self.policy.effective_role(spec) {
				None => Some((spec, TargetState::Disabled)),
				Some(TargetRole::Standby) if !self.auto_promoted => Some((spec, TargetState::Standby)),
				_ => None,
			})
	}

	fn health(
		&mut self,
		generation: Generation,
		state: TargetState,
		now: tokio::time::Instant,
		config: &FailoverConfig,
	) -> bool {
		let Some((_, current)) = self.active.get_mut(&generation) else {
			return false;
		};
		*current = state;
		self.arm(now, config);
		true
	}

	fn arm(&mut self, now: tokio::time::Instant, config: &FailoverConfig) {
		let exhausted = self.active.values().all(|(_, state)| *state != TargetState::Connected);
		let standby = self.inactive().any(|(_, state)| state == TargetState::Standby);
		if exhausted && standby {
			self.failover_deadline
				.get_or_insert_with(|| now + config.failover_after());
		} else {
			self.failover_deadline = None;
		}
		debug_assert!(!self.auto_promoted || self.failover_deadline.is_none());
	}

	fn promote(&mut self, now: tokio::time::Instant, config: &FailoverConfig) {
		debug_assert!(self.failover_deadline.is_some_and(|at| at <= now));
		self.auto_promoted = true;
		self.reconcile(now, config);
	}

	fn reconcile(&mut self, now: tokio::time::Instant, config: &FailoverConfig) {
		let mut incoming = BTreeMap::new();
		for spec in &self.configured {
			match self.policy.effective_role(spec) {
				None => continue,
				Some(TargetRole::Standby) if !self.auto_promoted => continue,
				_ => incoming.insert(&spec.id, spec),
			};
		}

		let cutover = &mut self.cutover;
		let mut outgoing = BTreeMap::new();
		for (generation, (spec, state)) in self.active.extract_if(.., |_, (spec, state)| {
			if let Some(&next) = incoming.get(&spec.id)
				&& next.destination == spec.destination
				&& (*state != TargetState::Failed || self.auto_promoted)
			{
				incoming.remove(&spec.id);
				spec.clone_from(next);
				return false;
			}
			true
		}) {
			cutover.pending.remove(&generation);
			if state != TargetState::Failed {
				outgoing.insert(generation, spec);
			}
		}

		// Removal alone needs no overlap. Never dial a publisher slot until its
		// previous owner has stopped, including on A -> B -> A or credential rotation.
		if !incoming.is_empty() {
			cutover.draining.extend(outgoing);
			cutover.draining.retain(|_, old| {
				!incoming
					.values()
					.any(|new| old.destination.same_publisher(&new.destination))
			});
		}
		for spec in incoming.into_values() {
			self.next += 1;
			self.active.insert(self.next, (spec.clone(), TargetState::Connecting));
			cutover.pending.insert(self.next);
		}
		if cutover.draining.is_empty() || cutover.pending.is_empty() {
			cutover.retire();
		} else {
			// A second update must not extend the first overlap.
			cutover
				.deadline
				.get_or_insert_with(|| now + std::time::Duration::from_millis(config.cutover_timeout_ms));
		}

		debug_assert!(cutover.pending.iter().all(|id| self.active.contains_key(id)));
		debug_assert!(cutover.draining.keys().all(|id| !self.active.contains_key(id)));
		debug_assert_eq!(cutover.deadline.is_some(), !cutover.pending.is_empty());
		debug_assert!(
			self.active
				.values()
				.all(|(spec, _)| self.policy.effective_role(spec).is_some())
		);
		self.arm(now, config);
	}
}

async fn deadline(at: Option<tokio::time::Instant>) {
	match at {
		Some(at) => tokio::time::sleep_until(at).await,
		None => std::future::pending().await,
	}
}

struct Session<D> {
	router: Arc<Router>,
	registry: Arc<StreamRegistry>,
	failover: FailoverConfig,
	metrics: Arc<Metrics>,
	shutdown_rx: watch::Receiver<bool>,
	dial: D,
}

/// Handle one incoming RTMP [`Publish`] end-to-end: authorize/route, open, fan out,
/// supervise failover and live break-glass commands, and clean up.
pub async fn handle_publish<S: RtmpStream>(publish: Publish<S>, rt: Runtime) {
	let session = Session {
		router: rt.router,
		registry: rt.registry,
		failover: rt.failover,
		metrics: rt.metrics,
		shutdown_rx: rt.shutdown_rx,
		dial: move |spec: &TargetSpec| match spec.destination {
			Destination::Rtmp { .. } => Dialer::Rtmp(rt.rtmp_tls.clone()),
			Destination::Moq { .. } => Dialer::Moq(Box::new(rt.moq_client.clone()), rt.origin_pool.clone()),
		},
	};
	run_publish(publish, session).await;
}

async fn run_publish<S: RtmpStream>(publish: Publish<S>, rt: Session<impl Fn(&TargetSpec) -> Dialer>) {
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
	let mut targets = Targets {
		workers: BTreeMap::new(),
		statuses,
		headers,
		events: health_tx,
	};
	let mut routing = Routing {
		policy: rt.router.break_glass().await,
		..Default::default()
	};
	routing.replace(decision.targets, tokio::time::Instant::now(), &rt.failover);
	targets.sync(&routing, &stream_id, &rt, false).await;

	let mut cmd_closed = false;
	let mut video_seen = false;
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
			_ = deadline(routing.cutover.deadline) => {
				tracing::warn!(%stream_id, pending = ?routing.cutover.pending, "cutover timed out");
				routing.cutover.retire();
			}
			// Consume queued health before expiring the timer or reconciling a
			// PUT. Neither a connect nor a permanently closed worker can be missed.
			Some((generation, event)) = health_rx.recv() => {
				match event {
					Event::Primed if routing.cutover.primed(generation) => {}
					Event::Primed => continue,
					Event::Health(update) => {
						if !routing.health(generation, update.state, tokio::time::Instant::now(), &rt.failover) {
							continue;
						}
						let event = match update.state {
							TargetState::Connected => "target.connected",
							TargetState::Reconnecting | TargetState::Failed => "target.failed",
							_ => continue,
						};
						let (spec, _) = &routing.active[&generation];
						rt.router.emit_event(WebhookEvent {
							event: event.into(),
							timestamp: unix_now(),
							stream_id: Some(stream_id.clone()),
							target_id: Some(spec.id.clone()),
							group: Some(spec.effective_group().into()),
							detail: update.detail,
						});
						continue;
					}
				}
			}
			_ = deadline(routing.failover_deadline) => {
				routing.promote(tokio::time::Instant::now(), &rt.failover);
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
			}
			cmd = cmd_rx.recv(), if !cmd_closed => {
				let now = tokio::time::Instant::now();
				match cmd {
					Some(StreamCommand::UpdateTargets(next)) => {
						tracing::info!(%stream_id, count = next.len(), "updating stream targets live");
						routing.replace(next, now, &rt.failover);
					}
					Some(StreamCommand::ApplyBreakGlass(next)) => {
						tracing::warn!(%stream_id, ?next, "applying global break-glass to live stream");
						routing.apply_break_glass(next, now, &rt.failover);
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
				}
			}
			msg = published.next() => {
				match msg {
					Ok(Some(msg)) => {
						let len = msg.data.len() as u64;
						rt.metrics.messages_ingested_total.fetch_add(1, Ordering::Relaxed);
						rt.metrics.bytes_ingested_total.fetch_add(len, Ordering::Relaxed);
						video_seen |= msg.kind == moq_rtmp::MessageKind::Video;
						targets.headers.write().await.observe(&msg);
						let shared = Arc::new(msg);
						for target in targets.workers.values_mut() {
							target.enqueue(&shared, video_seen, &rt.metrics);
						}
						continue;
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
		targets.sync(&routing, &stream_id, &rt, true).await;
		*failover_active.write().await = routing.auto_promoted;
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
	for target in targets.workers.into_values() {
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

/// Apply a routing decision to the actual tasks. A stop includes joining the
/// worker before starting any replacements, so publisher slots cannot race.
struct Targets {
	workers: BTreeMap<Generation, RunningTarget>,
	statuses: TargetList,
	headers: Arc<RwLock<HeaderCache>>,
	events: mpsc::UnboundedSender<(Generation, Event)>,
}

impl Targets {
	async fn sync(
		&mut self,
		routing: &Routing,
		stream_id: &str,
		rt: &Session<impl Fn(&TargetSpec) -> Dialer>,
		hot_attach: bool,
	) {
		let stopped = self.workers.extract_if(.., |id, _| {
			!routing.active.contains_key(id) && !routing.cutover.draining.contains_key(id)
		});
		for (_, worker) in stopped {
			worker.stop().await;
		}

		for (&generation, (spec, _)) in &routing.active {
			self.workers.entry(generation).or_insert_with(|| {
				let status = TargetStatus::new(spec.clone(), TargetState::Connecting);
				let (tx, rx) = mpsc::channel(rt.failover.target_queue_capacity);
				let (shutdown_tx, shutdown_rx) = watch::channel(None);
				let worker = Worker {
					stream_id: stream_id.to_string(),
					generation,
					status: status.clone(),
					headers: self.headers.clone(),
					rx,
					shutdown_rx,
					events: self.events.clone(),
					failover: rt.failover.clone(),
					metrics: rt.metrics.clone(),
				};
				let handle = tokio::spawn(worker.run((rt.dial)(spec), hot_attach));
				RunningTarget {
					status,
					tx,
					shutdown_tx,
					handle,
					dropped_since_last_send: false,
				}
			});
		}

		debug_assert_eq!(
			self.workers.len(),
			routing.active.len() + routing.cutover.draining.len()
		);
		let running = self.workers.iter().map(|(id, worker)| {
			let spec = routing
				.active
				.get(id)
				.map_or_else(|| &routing.cutover.draining[id], |(spec, _)| spec);
			(spec.clone(), worker.status.clone())
		});
		let idle = routing
			.inactive()
			.map(|(spec, state)| (spec.clone(), TargetStatus::new(spec.clone(), state)));
		*self.statuses.write().await = running.chain(idle).collect();
	}
}

#[cfg(test)]
mod test;
