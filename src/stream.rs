//! Live stream supervisor, registry, isolated fanout, automatic failover, and hot-attach control.

use std::collections::HashMap;
use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::time::Instant;

use moq_rtmp::{Publish, Stream as RtmpStream};
use serde::Serialize;
use tokio::sync::{RwLock, mpsc, watch};
use tokio::task::JoinHandle;
use uuid::Uuid;

use crate::cache::HeaderCache;
use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::router::{BreakGlassState, Router, WebhookEvent, unix_now};
use crate::sink_moq;
use crate::sink_rtmp::{self, HealthUpdate, SinkInput, TargetStatus};
use crate::target::{Destination, TargetRole, TargetSpec, TargetState};

/// Commands sent from the Admin API to a live [`StreamSession`].
pub enum StreamCommand {
    /// Replace this stream's configured target specs live without dropping the encoder.
    UpdateTargets(Vec<TargetSpec>),
    /// Re-evaluate active/standby/disabled targets against the latest global break-glass state.
    ApplyBreakGlass(BreakGlassState),
    /// Forcibly disconnect this stream.
    Terminate,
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
    app: String,
    peer: SocketAddr,
    started_at_unix: u64,
    started_at: Instant,
    headers: Arc<RwLock<HeaderCache>>,
    statuses: Arc<RwLock<Vec<Arc<TargetStatus>>>>,
    failover_active: Arc<RwLock<bool>>,
    cmd_tx: mpsc::UnboundedSender<StreamCommand>,
}

/// Thread-safe registry of every active RTMP ingest stream on this node.
pub struct StreamRegistry {
    streams: RwLock<HashMap<String, RegisteredStream>>,
    max_streams: usize,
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
            let (has_video_header, has_audio_header, has_metadata) = (
                hdr.has_video_header(),
                hdr.has_audio_header(),
                hdr.has_metadata(),
            );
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
        entry
            .cmd_tx
            .send(StreamCommand::UpdateTargets(targets))
            .is_ok()
    }

    /// Broadcast a global break-glass update to every active stream.
    pub async fn apply_break_glass(&self, state: BreakGlassState) -> usize {
        let map = self.streams.read().await;
        let mut notified = 0;
        for entry in map.values() {
            if entry
                .cmd_tx
                .send(StreamCommand::ApplyBreakGlass(state.clone()))
                .is_ok()
            {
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
        entry.cmd_tx.send(StreamCommand::Terminate).is_ok()
    }

    async fn register(&self, id: String, entry: RegisteredStream) -> bool {
        let mut map = self.streams.write().await;
        if map.len() >= self.max_streams {
            return false;
        }
        map.insert(id, entry);
        true
    }

    async fn unregister(&self, id: &str) {
        self.streams.write().await.remove(id);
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
}

struct RunningTarget {
    spec: TargetSpec,
    status: Arc<TargetStatus>,
    tx: mpsc::Sender<SinkInput>,
    shutdown_tx: watch::Sender<Option<bool>>,
    handle: JoinHandle<()>,
}

struct DormantTarget {
    status: Arc<TargetStatus>,
}

/// Handle one incoming RTMP [`Publish`] end-to-end: authorize/route, open, fan out,
/// supervise failover and live break-glass commands, and clean up.
pub async fn handle_publish<S: RtmpStream>(publish: Publish<S>, rt: Runtime) {
    let peer = publish.peer();
    let app = publish.app().to_string();
    let stream_key = publish.stream_key().to_string();
    let tc_url = publish.tc_url().map(ToOwned::to_owned);

    let decision = match rt
        .router
        .resolve(&app, &stream_key, tc_url.as_deref(), peer)
        .await
    {
        Ok(decision) => decision,
        Err(err) => {
            tracing::warn!(%peer, %app, %err, "routing error; rejecting publish");
            rt.metrics
                .streams_rejected_total
                .fetch_add(1, Ordering::Relaxed);
            let _ = publish.reject("routing error").await;
            return;
        }
    };

    if !decision.allow {
        let reason = decision.reason.as_deref().unwrap_or("publish denied");
        tracing::info!(%peer, %app, %reason, "publish rejected by router");
        rt.metrics
            .streams_rejected_total
            .fetch_add(1, Ordering::Relaxed);
        let _ = publish.reject(reason).await;
        return;
    }

    let stream_id = decision
        .stream_id
        .unwrap_or_else(|| Uuid::now_v7().to_string());

    let headers = Arc::new(RwLock::new(HeaderCache::default()));
    let statuses = Arc::new(RwLock::new(Vec::new()));
    let failover_active = Arc::new(RwLock::new(false));
    let (cmd_tx, mut cmd_rx) = mpsc::unbounded_channel();

    let registered = rt
        .registry
        .register(
            stream_id.clone(),
            RegisteredStream {
                app: app.clone(),
                peer,
                started_at_unix: unix_now(),
                started_at: Instant::now(),
                headers: headers.clone(),
                statuses: statuses.clone(),
                failover_active: failover_active.clone(),
                cmd_tx,
            },
        )
        .await;
    if !registered {
        tracing::warn!(%peer, %app, "max_streams capacity reached; rejecting publish");
        rt.metrics
            .streams_rejected_total
            .fetch_add(1, Ordering::Relaxed);
        let _ = publish.reject("server at capacity").await;
        return;
    }

    let mut published = match publish.open().await {
        Ok(p) => p,
        Err(err) => {
            tracing::warn!(%stream_id, %peer, %app, %err, "failed to open RTMP publish");
            rt.registry.unregister(&stream_id).await;
            return;
        }
    };

    rt.metrics
        .streams_accepted_total
        .fetch_add(1, Ordering::Relaxed);
    rt.metrics.streams_active.fetch_add(1, Ordering::Relaxed);
    rt.router.emit_event(WebhookEvent {
        event: "stream.started".into(),
        timestamp: unix_now(),
        stream_id: Some(stream_id.clone()),
        target_id: None,
        group: None,
        detail: Some(app.clone()),
    });

    let (health_tx, mut health_rx) = mpsc::unbounded_channel::<HealthUpdate>();
    let mut configured_targets = decision.targets;
    let mut break_glass = rt.router.break_glass().await;
    let mut running: HashMap<String, RunningTarget> = HashMap::new();
    let mut dormant: HashMap<String, DormantTarget> = HashMap::new();
    let mut auto_promoted = false;
    let mut unhealthy_since: Option<Instant> = None;

    reconcile_targets(
        &stream_id,
        &configured_targets,
        &break_glass,
        auto_promoted,
        false,
        &mut running,
        &mut dormant,
        &statuses,
        &headers,
        &health_tx,
        &rt,
    )
    .await;

    let mut failover_deadline: Option<tokio::time::Instant> = None;
    let mut unpublished = false;
    let ended_reason;

    loop {
        let sleep_failover = async {
            match failover_deadline {
                Some(deadline) => tokio::time::sleep_until(deadline).await,
                None => std::future::pending().await,
            }
        };

        tokio::select! {
            biased;
            cmd = cmd_rx.recv() => {
                match cmd {
                    Some(StreamCommand::UpdateTargets(next_targets)) => {
                        tracing::info!(%stream_id, count = next_targets.len(), "updating stream targets live");
                        configured_targets = next_targets;
                        auto_promoted = false;
                        *failover_active.write().await = false;
                        unhealthy_since = None;
                        failover_deadline = None;
                        reconcile_targets(
                            &stream_id,
                            &configured_targets,
                            &break_glass,
                            auto_promoted,
                            true,
                            &mut running,
                            &mut dormant,
                            &statuses,
                            &headers,
                            &health_tx,
                            &rt,
                        )
                        .await;
                    }
                    Some(StreamCommand::ApplyBreakGlass(next_bg)) => {
                        tracing::warn!(%stream_id, ?next_bg, "applying global break-glass to live stream");
                        break_glass = next_bg;
                        reconcile_targets(
                            &stream_id,
                            &configured_targets,
                            &break_glass,
                            auto_promoted,
                            true,
                            &mut running,
                            &mut dormant,
                            &statuses,
                            &headers,
                            &health_tx,
                            &rt,
                        )
                        .await;
                    }
                    Some(StreamCommand::Terminate) => {
                        tracing::info!(%stream_id, "stream terminated via admin API");
                        ended_reason = "terminated".into();
                        break;
                    }
                    None => {}
                }
            }
            Some(update) = health_rx.recv() => {
                if update.state == TargetState::Connected {
                    rt.router.emit_event(WebhookEvent {
                        event: "target.connected".into(),
                        timestamp: unix_now(),
                        stream_id: Some(stream_id.clone()),
                        target_id: Some(update.target_id.clone()),
                        group: Some(update.group.clone()),
                        detail: None,
                    });
                } else if update.state == TargetState::Reconnecting {
                    rt.router.emit_event(WebhookEvent {
                        event: "target.failed".into(),
                        timestamp: unix_now(),
                        stream_id: Some(stream_id.clone()),
                        target_id: Some(update.target_id.clone()),
                        group: Some(update.group.clone()),
                        detail: update.detail.clone(),
                    });
                }
                update_failover_timer(
                    &running,
                    &dormant,
                    auto_promoted,
                    &rt.failover,
                    &mut unhealthy_since,
                    &mut failover_deadline,
                )
                .await;
            }
            _ = sleep_failover => {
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
                        headers.write().await.observe(&msg);
                        let shared = Arc::new(msg);
                        for target in running.values() {
                            if target.tx.try_send(SinkInput::Message(shared.clone())).is_err() {
                                target.status.messages_dropped.fetch_add(1, Ordering::Relaxed);
                                rt.metrics.messages_dropped_total.fetch_add(1, Ordering::Relaxed);
                            }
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

    // Shut down all running target workers cleanly.
    for (_, target) in running.drain() {
        let _ = target.tx.send(SinkInput::Shutdown { unpublished }).await;
        let _ = target.shutdown_tx.send(Some(unpublished));
        let _ = target.handle.await;
    }

    rt.registry.unregister(&stream_id).await;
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
}

async fn all_running_unhealthy(running: &HashMap<String, RunningTarget>) -> bool {
    if running.is_empty() {
        return true;
    }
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
    unhealthy_since: &mut Option<Instant>,
    failover_deadline: &mut Option<tokio::time::Instant>,
) {
    if auto_promoted || dormant.is_empty() {
        *unhealthy_since = None;
        *failover_deadline = None;
        return;
    }
    if all_running_unhealthy(running).await {
        if unhealthy_since.is_none() {
            *unhealthy_since = Some(Instant::now());
            *failover_deadline = Some(tokio::time::Instant::now() + failover.failover_after());
        }
    } else {
        *unhealthy_since = None;
        *failover_deadline = None;
    }
}

/// Reconcile running and dormant target workers against `(configured_targets, break_glass, auto_promoted)`.
#[allow(clippy::too_many_arguments)]
async fn reconcile_targets(
    stream_id: &str,
    configured: &[TargetSpec],
    break_glass: &BreakGlassState,
    auto_promoted: bool,
    hot_attach: bool,
    running: &mut HashMap<String, RunningTarget>,
    dormant: &mut HashMap<String, DormantTarget>,
    statuses: &Arc<RwLock<Vec<Arc<TargetStatus>>>>,
    headers: &Arc<RwLock<HeaderCache>>,
    health_tx: &mpsc::UnboundedSender<HealthUpdate>,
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

    // Stop any running targets that were removed, disabled, demoted, or changed destination.
    let to_stop: Vec<String> = running
        .iter()
        .filter(|(id, cur)| {
            desired_active
                .get(*id)
                .is_none_or(|next| next.destination != cur.spec.destination)
        })
        .map(|(id, _)| id.clone())
        .collect();
    for id in to_stop {
        if let Some(target) = running.remove(&id) {
            let _ = target
                .tx
                .try_send(SinkInput::Shutdown { unpublished: false });
            let _ = target.shutdown_tx.send(Some(false));
            tokio::spawn(async move {
                let _ = target.handle.await;
            });
        }
    }

    // Spawn newly active targets.
    for (id, spec) in desired_active {
        if running.contains_key(&id) {
            continue;
        }
        dormant.remove(&id);
        let status = TargetStatus::new(spec.clone(), TargetState::Connecting);
        let (tx, rx) = mpsc::channel(rt.failover.target_queue_capacity);
        let (shutdown_tx, shutdown_rx) = watch::channel(None);
        let handle = match &spec.destination {
            Destination::Rtmp { .. } => tokio::spawn(sink_rtmp::run(
                stream_id.to_string(),
                status.clone(),
                headers.clone(),
                rx,
                shutdown_rx,
                health_tx.clone(),
                rt.rtmp_tls.clone(),
                rt.failover.clone(),
                rt.metrics.clone(),
                hot_attach,
            )),
            Destination::Moq { .. } => tokio::spawn(sink_moq::run(
                stream_id.to_string(),
                status.clone(),
                headers.clone(),
                rx,
                shutdown_rx,
                health_tx.clone(),
                rt.moq_client.clone(),
                rt.failover.clone(),
                rt.metrics.clone(),
                hot_attach,
            )),
        };
        running.insert(
            id,
            RunningTarget {
                spec,
                status,
                tx,
                shutdown_tx,
                handle,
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
    for t in running.values() {
        all_statuses.push(t.status.clone());
    }
    for t in dormant.values() {
        all_statuses.push(t.status.clone());
    }
    all_statuses.extend(disabled_views);
    *statuses.write().await = all_statuses;
}
