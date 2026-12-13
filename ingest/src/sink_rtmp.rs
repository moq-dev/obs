//! Isolated RTMP(S) verbatim forwarding sink with bounded queue, header-cache priming,
//! keyframe-aligned mid-stream hot-attach, and automatic backoff reconnect.

use std::sync::Arc;
use tokio::sync::{RwLock, mpsc, watch};

use crate::cache::HeaderCache;
use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::sink::{Dialer, Events, Worker};
pub use crate::sink::{HealthUpdate, SinkInput, TargetStatus};

/// Spawned isolated worker that forwards RTMP messages verbatim to a remote RTMP(S) server.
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
	rtmp_tls: Arc<rustls::ClientConfig>,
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
	.run(Dialer::Rtmp(rtmp_tls), hot_attach)
	.await;
}
