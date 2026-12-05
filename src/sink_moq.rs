//! Isolated RTMP -> MoQ conversion and QUIC publish sink.
//!
//! Converts incoming RTMP messages to MoQ groups locally via `moq_rtmp::Importer` (backed by
//! `moq_mux::container::flv::Import`) and publishes them over QUIC/WebTransport via
//! `moq_tokio::Client`. Because QUIC carries each MoQ group independently, congestion on the
//! WAN path to the MoQ relay is absorbed by MoQ group dropping without stalling the
//! broadcaster's RTMP connection or any sibling RTMP forward targets.

use std::sync::Arc;
use std::sync::atomic::Ordering;

use moq_rtmp::{Import, Importer, MessageKind};
use tokio::sync::{RwLock, mpsc, watch};
use tokio::time::timeout;

use crate::cache::{HeaderCache, is_sequence_header, is_video_keyframe};
use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::sink_rtmp::{HealthUpdate, SinkInput, TargetStatus};
use crate::target::{Backoff, Destination, TargetState};

/// Spawned isolated worker that converts RTMP -> MoQ locally and publishes over QUIC.
#[allow(clippy::too_many_arguments)]
pub async fn run(
    stream_id: String,
    status: Arc<TargetStatus>,
    headers: Arc<RwLock<HeaderCache>>,
    mut rx: mpsc::Receiver<SinkInput>,
    mut shutdown_rx: watch::Receiver<Option<bool>>,
    health_tx: mpsc::UnboundedSender<HealthUpdate>,
    moq_client: moq_tokio::Client,
    failover: FailoverConfig,
    metrics: Arc<Metrics>,
    hot_attach: bool,
) {
    let target_id = status.spec.id.clone();
    let group = status.spec.effective_group().to_string();
    let endpoint = status.spec.destination.redacted_endpoint();
    let (url, broadcast) = match &status.spec.destination {
        Destination::Moq { url, broadcast } => (url.clone(), broadcast.clone()),
        _ => {
            tracing::error!(%stream_id, %target_id, "sink_moq started with non-MoQ target");
            return;
        }
    };

    let broadcast_path = match moq_net::Path::new(&broadcast) {
        Ok(path) => path,
        Err(err) => {
            let detail = format!("invalid MoQ broadcast path `{broadcast}`: {err}");
            tracing::error!(%stream_id, %target_id, %endpoint, "{detail}");
            status
                .set_state(TargetState::Reconnecting, Some(detail.clone()))
                .await;
            let _ = health_tx.send(HealthUpdate {
                target_id,
                group,
                state: TargetState::Reconnecting,
                detail: Some(detail),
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

        let origin = moq_tokio::origin::spawn();
        let mut importer = match Import::new(&origin, broadcast_path.clone()).open() {
            Ok(importer) => importer,
            Err(err) => {
                let detail = err.to_string();
                tracing::warn!(%stream_id, %target_id, %endpoint, %err, "failed to open MoQ importer");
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

        let client = moq_client
            .clone()
            .with_publisher(origin.consume())
            .with_reconnect(false);
        let dial_fut = client.connect(url.clone());
        let dialed = tokio::select! {
            res = timeout(failover.dial_timeout(), dial_fut) => res,
            _ = wait_for_shutdown(&mut shutdown_rx) => {
                importer.abort(moq_net::Error::Stream(moq_net::StreamError::Cancel));
                return;
            }
        };

        let conn = match dialed {
            Ok(Ok(conn)) => conn,
            Ok(Err(err)) => {
                importer.abort(moq_net::Error::Transport(err.to_string()));
                let detail = err.to_string();
                tracing::warn!(%stream_id, %target_id, %endpoint, %err, "MoQ target dial failed");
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
                    "MoQ target dial timed out after {:?}",
                    failover.dial_timeout()
                );
                importer.abort(moq_net::Error::Transport(detail.clone()));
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
        tracing::info!(%stream_id, %target_id, %endpoint, needs_prime, "MoQ target connected");

        match pump_moq(
            &mut importer,
            &conn,
            &mut rx,
            &headers,
            &status,
            &metrics,
            needs_prime,
        )
        .await
        {
            PumpOutcome::Shutdown { unpublished } => {
                if unpublished {
                    let _ = importer.finish().await;
                } else {
                    let _ = importer.close();
                }
                let _ = conn.close().await;
                return;
            }
            PumpOutcome::Failed(err) => {
                let detail = err.to_string();
                tracing::warn!(%stream_id, %target_id, %endpoint, %err, "MoQ target disconnected; will reconnect");
                importer.abort(moq_net::Error::Transport(detail.clone()));
                let _ = conn.close().await;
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

async fn pump_moq(
    importer: &mut Importer,
    conn: &moq_tokio::Connection,
    rx: &mut mpsc::Receiver<SinkInput>,
    headers: &Arc<RwLock<HeaderCache>>,
    status: &TargetStatus,
    metrics: &Metrics,
    needs_prime: bool,
) -> PumpOutcome {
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
            res = conn.closed() => {
                return PumpOutcome::Failed(match res {
                    Ok(()) => anyhow::anyhow!("MoQ connection closed cleanly by remote"),
                    Err(err) => anyhow::anyhow!("MoQ connection closed: {err}"),
                });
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
                        // Align cached sequence header timestamps with the live keyframe so
                        // the FLV demuxer starts with a monotonic timeline.
                        hdr.timestamp = msg.timestamp;
                        if let Err(err) = importer.push(&hdr) {
                            return PumpOutcome::Failed(err.into());
                        }
                    }
                    synced = true;
                }

                if let Err(err) = importer.push(&msg) {
                    return PumpOutcome::Failed(err.into());
                }
                if msg.kind != MessageKind::Data {
                    let len = msg.data.len() as u64;
                    status.messages_forwarded.fetch_add(1, Ordering::Relaxed);
                    status.bytes_forwarded.fetch_add(len, Ordering::Relaxed);
                    metrics
                        .messages_forwarded_moq_total
                        .fetch_add(1, Ordering::Relaxed);
                    metrics
                        .bytes_forwarded_moq_total
                        .fetch_add(len, Ordering::Relaxed);
                }
            }
        }
    }
}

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
