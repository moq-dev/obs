//! Isolated RTMP(S) verbatim forwarding sink with bounded queue, header-cache priming,
//! keyframe-aligned mid-stream hot-attach, and automatic backoff reconnect.

use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};

use moq_rtmp::{Client, Connect, Forward, Message, MessageKind};
use tokio::sync::{RwLock, mpsc, watch};
use tokio::time::timeout;

use crate::cache::{HeaderCache, is_sequence_header, is_video_keyframe};
use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::target::{Backoff, TargetSpec, TargetState};

/// Messages delivered from a [`StreamSession`](crate::stream::StreamSession) to a target worker.
pub enum SinkInput {
    Message(Arc<Message>),
    Shutdown { unpublished: bool },
}

/// Shared live telemetry for one target leg (read by Admin API and failover watchdog).
pub struct TargetStatus {
    pub spec: TargetSpec,
    pub state: RwLock<TargetState>,
    pub last_error: RwLock<Option<String>>,
    pub messages_forwarded: AtomicU64,
    pub bytes_forwarded: AtomicU64,
    pub messages_dropped: AtomicU64,
    pub reconnects: AtomicU64,
}

impl TargetStatus {
    pub fn new(spec: TargetSpec, initial: TargetState) -> Arc<Self> {
        Arc::new(Self {
            spec,
            state: RwLock::new(initial),
            last_error: RwLock::new(None),
            messages_forwarded: AtomicU64::new(0),
            bytes_forwarded: AtomicU64::new(0),
            messages_dropped: AtomicU64::new(0),
            reconnects: AtomicU64::new(0),
        })
    }

    pub async fn set_state(&self, state: TargetState, err: Option<String>) {
        *self.state.write().await = state;
        *self.last_error.write().await = err;
    }
}

/// Notification sent from a target worker to its stream supervisor when health changes.
#[derive(Clone, Debug)]
pub struct HealthUpdate {
    pub target_id: String,
    pub group: String,
    pub state: TargetState,
    pub detail: Option<String>,
}

/// Spawned isolated worker that forwards RTMP messages verbatim to a remote RTMP(S) server.
#[allow(clippy::too_many_arguments)]
pub async fn run(
    stream_id: String,
    status: Arc<TargetStatus>,
    headers: Arc<RwLock<HeaderCache>>,
    mut rx: mpsc::Receiver<SinkInput>,
    mut shutdown_rx: watch::Receiver<Option<bool>>,
    health_tx: mpsc::UnboundedSender<HealthUpdate>,
    rtmp_tls: Arc<rustls::ClientConfig>,
    failover: FailoverConfig,
    metrics: Arc<Metrics>,
    hot_attach: bool,
) {
    let target_id = status.spec.id.clone();
    let group = status.spec.effective_group().to_string();
    let endpoint = status.spec.destination.redacted_endpoint();
    let (dial_url, stream_key) = match status.spec.destination.resolve_rtmp() {
        Ok(pair) => pair,
        Err(err) => {
            let msg = err.to_string();
            tracing::error!(%stream_id, %target_id, %endpoint, %err, "invalid RTMP target");
            status
                .set_state(TargetState::Reconnecting, Some(msg.clone()))
                .await;
            let _ = health_tx.send(HealthUpdate {
                target_id,
                group,
                state: TargetState::Reconnecting,
                detail: Some(msg),
            });
            return;
        }
    };

    let mut backoff = Backoff::new(failover.reconnect_min(), failover.reconnect_max());
    let mut attempt: u64 = 0;

    loop {
        attempt += 1;
        let needs_prime = hot_attach || attempt > 1;
        status.set_state(TargetState::Connecting, None).await;
        let _ = health_tx.send(HealthUpdate {
            target_id: target_id.clone(),
            group: group.clone(),
            state: TargetState::Connecting,
            detail: None,
        });

        let mut connect = Connect::new(dial_url.clone());
        if dial_url.scheme() == "rtmps" {
            connect = connect.with_tls(rtmp_tls.clone());
        }

        // Dial the remote while watching for shutdown without consuming queued initial messages.
        let dial_fut = async {
            let client = Client::connect(connect).await?;
            client.forward(&stream_key).await
        };
        let dialed = tokio::select! {
            res = timeout(failover.dial_timeout(), dial_fut) => res,
            _ = wait_for_shutdown(&mut shutdown_rx) => return,
        };

        let mut forward = match dialed {
            Ok(Ok(fwd)) => fwd,
            Ok(Err(err)) => {
                let detail = err.to_string();
                tracing::warn!(%stream_id, %target_id, %endpoint, %err, "RTMP target dial failed");
                if !backoff_wait(
                    &status,
                    &health_tx,
                    &metrics,
                    &target_id,
                    &group,
                    detail,
                    backoff.next_delay(),
                    &mut shutdown_rx,
                )
                .await
                {
                    return;
                }
                continue;
            }
            Err(_) => {
                let detail = format!(
                    "RTMP target dial timed out after {:?}",
                    failover.dial_timeout()
                );
                tracing::warn!(%stream_id, %target_id, %endpoint, "{detail}");
                if !backoff_wait(
                    &status,
                    &health_tx,
                    &metrics,
                    &target_id,
                    &group,
                    detail,
                    backoff.next_delay(),
                    &mut shutdown_rx,
                )
                .await
                {
                    return;
                }
                continue;
            }
        };

        backoff.reset();
        status.set_state(TargetState::Connected, None).await;
        let _ = health_tx.send(HealthUpdate {
            target_id: target_id.clone(),
            group: group.clone(),
            state: TargetState::Connected,
            detail: None,
        });
        tracing::info!(%stream_id, %target_id, %endpoint, needs_prime, "RTMP target connected");

        match pump_forward(
            &mut forward,
            &mut rx,
            &headers,
            &status,
            &metrics,
            failover.write_timeout(),
            needs_prime,
        )
        .await
        {
            PumpOutcome::Shutdown { unpublished } => {
                if unpublished {
                    let _ = timeout(failover.dial_timeout(), forward.finish()).await;
                } else {
                    forward.close().await;
                }
                return;
            }
            PumpOutcome::Failed(err) => {
                let detail = err.to_string();
                tracing::warn!(%stream_id, %target_id, %endpoint, %err, "RTMP target disconnected; will reconnect");
                forward.close().await;
                if !backoff_wait(
                    &status,
                    &health_tx,
                    &metrics,
                    &target_id,
                    &group,
                    detail,
                    backoff.next_delay(),
                    &mut shutdown_rx,
                )
                .await
                {
                    return;
                }
            }
        }
    }
}

enum PumpOutcome {
    Shutdown { unpublished: bool },
    Failed(anyhow::Error),
}

async fn pump_forward(
    forward: &mut Forward,
    rx: &mut mpsc::Receiver<SinkInput>,
    headers: &Arc<RwLock<HeaderCache>>,
    status: &TargetStatus,
    metrics: &Metrics,
    write_timeout: std::time::Duration,
    needs_prime: bool,
) -> PumpOutcome {
    // On hot-attach or reconnect, drop stale backlog and wait for a clean video keyframe
    // (or first audio frame if audio-only), then send cached metadata + sequence headers first.
    let mut synced = !needs_prime;
    if needs_prime {
        while let Ok(item) = rx.try_recv() {
            if let SinkInput::Shutdown { unpublished } = item {
                return PumpOutcome::Shutdown { unpublished };
            }
        }
    }

    loop {
        let input = tokio::select! {
            biased;
            res = forward.read() => {
                if let Err(err) = res {
                    return PumpOutcome::Failed(err.into());
                }
                match timeout(write_timeout, forward.flush()).await {
                    Ok(Ok(())) => {}
                    Ok(Err(err)) => return PumpOutcome::Failed(err.into()),
                    Err(_) => return PumpOutcome::Failed(anyhow::anyhow!("RTMP forward flush timed out")),
                }
                continue;
            }
            item = rx.recv() => match item {
                Some(item) => item,
                None => return PumpOutcome::Shutdown { unpublished: false },
            }
        };

        match input {
            SinkInput::Shutdown { unpublished } => return PumpOutcome::Shutdown { unpublished },
            SinkInput::Message(msg) => {
                if !synced {
                    let cache_guard = headers.read().await;
                    let has_video = cache_guard.has_video_header();
                    let ready = if has_video {
                        is_video_keyframe(&msg)
                    } else {
                        msg.kind == MessageKind::Audio && !is_sequence_header(&msg)
                    };
                    if !ready {
                        continue;
                    }
                    let snapshot = cache_guard.snapshot();
                    drop(cache_guard);

                    for mut hdr in snapshot {
                        hdr.timestamp = msg.timestamp;
                        if let Err(err) = send_and_flush(forward, &hdr, write_timeout).await {
                            return PumpOutcome::Failed(err);
                        }
                    }
                    synced = true;
                }

                if let Err(err) = send_and_flush(forward, &msg, write_timeout).await {
                    return PumpOutcome::Failed(err);
                }
                let len = msg.data.len() as u64;
                status.messages_forwarded.fetch_add(1, Ordering::Relaxed);
                status.bytes_forwarded.fetch_add(len, Ordering::Relaxed);
                metrics
                    .messages_forwarded_rtmp_total
                    .fetch_add(1, Ordering::Relaxed);
                metrics
                    .bytes_forwarded_rtmp_total
                    .fetch_add(len, Ordering::Relaxed);
            }
        }
    }
}

async fn send_and_flush(
    forward: &mut Forward,
    msg: &Message,
    write_timeout: std::time::Duration,
) -> anyhow::Result<()> {
    timeout(write_timeout, async {
        forward.send(msg).await?;
        forward.flush().await
    })
    .await
    .map_err(|_| anyhow::anyhow!("RTMP forward write timed out after {write_timeout:?}"))??;
    Ok(())
}

/// Wait for the stream supervisor to signal shutdown without touching queued media messages.
async fn wait_for_shutdown(shutdown_rx: &mut watch::Receiver<Option<bool>>) {
    if shutdown_rx.borrow().is_some() {
        return;
    }
    while shutdown_rx.changed().await.is_ok() {
        if shutdown_rx.borrow().is_some() {
            return;
        }
    }
}

#[allow(clippy::too_many_arguments)]
async fn backoff_wait(
    status: &TargetStatus,
    health_tx: &mpsc::UnboundedSender<HealthUpdate>,
    metrics: &Metrics,
    target_id: &str,
    group: &str,
    detail: String,
    delay: std::time::Duration,
    shutdown_rx: &mut watch::Receiver<Option<bool>>,
) -> bool {
    status.reconnects.fetch_add(1, Ordering::Relaxed);
    metrics
        .target_reconnects_total
        .fetch_add(1, Ordering::Relaxed);
    status
        .set_state(TargetState::Reconnecting, Some(detail.clone()))
        .await;
    let _ = health_tx.send(HealthUpdate {
        target_id: target_id.to_string(),
        group: group.to_string(),
        state: TargetState::Reconnecting,
        detail: Some(detail),
    });
    tokio::select! {
        _ = tokio::time::sleep(delay) => true,
        _ = wait_for_shutdown(shutdown_rx) => false,
    }
}
