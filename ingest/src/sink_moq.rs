//! Isolated RTMP -> MoQ conversion and QUIC publish sink.
//!
//! Converts incoming RTMP messages to MoQ groups locally via `moq_rtmp::Importer` (backed by
//! `moq_mux::container::flv::Import`) and publishes them over QUIC/WebTransport via
//! `moq_tokio::Client`. Because QUIC carries each MoQ group independently, congestion on the
//! WAN path to the MoQ relay is absorbed by MoQ group dropping without stalling the
//! broadcaster's RTMP connection or any sibling RTMP forward targets.

use std::sync::Arc;
use tokio::sync::{RwLock, mpsc, watch};

use crate::cache::HeaderCache;
use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::sink::{Dialer, Events, Worker};
use crate::sink::{HealthUpdate, SinkInput, TargetStatus};

/// Spawned isolated worker that converts RTMP -> MoQ locally and publishes over QUIC.
#[allow(
	clippy::too_many_arguments,
	reason = "sink task owns all per-target channels and shared state"
)]
pub async fn run(
	stream_id: String,
	status: Arc<TargetStatus>,
	headers: Arc<RwLock<HeaderCache>>,
	rx: mpsc::Receiver<SinkInput>,
	shutdown_rx: watch::Receiver<Option<bool>>,
	health_tx: mpsc::UnboundedSender<HealthUpdate>,
	moq_client: moq_tokio::Client,
	failover: FailoverConfig,
	metrics: Arc<Metrics>,
	hot_attach: bool,
) {
	Worker {
		stream_id,
		status,
		headers,
		rx,
		shutdown_rx,
		events: Events::External(health_tx),
		failover,
		metrics,
	}
	.run(
		Dialer::Moq(Box::new(moq_client), moq_net::origin::Config::default().pool),
		hot_attach,
	)
	.await;
}
