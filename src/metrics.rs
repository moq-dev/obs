//! Atomic operational counters and Prometheus text exposition.

use std::sync::atomic::{AtomicU64, Ordering};

/// Process-wide metrics exposed on `GET /metrics`.
#[derive(Default)]
pub struct Metrics {
    pub streams_accepted_total: AtomicU64,
    pub streams_rejected_total: AtomicU64,
    pub streams_active: AtomicU64,
    pub messages_ingested_total: AtomicU64,
    pub bytes_ingested_total: AtomicU64,
    pub messages_forwarded_moq_total: AtomicU64,
    pub bytes_forwarded_moq_total: AtomicU64,
    pub messages_forwarded_rtmp_total: AtomicU64,
    pub bytes_forwarded_rtmp_total: AtomicU64,
    pub messages_dropped_total: AtomicU64,
    pub target_reconnects_total: AtomicU64,
    pub failovers_total: AtomicU64,
    pub break_glass_updates_total: AtomicU64,
}

impl Metrics {
    /// Render all metrics in Prometheus exposition format 0.0.4.
    pub fn render_prometheus(&self) -> String {
        let g = |a: &AtomicU64| a.load(Ordering::Relaxed);
        format!(
            concat!(
                "# HELP moq_ingest_streams_active Currently active RTMP ingest streams.\n",
                "# TYPE moq_ingest_streams_active gauge\n",
                "moq_ingest_streams_active {}\n",
                "# HELP moq_ingest_streams_accepted_total Total RTMP publishes accepted.\n",
                "# TYPE moq_ingest_streams_accepted_total counter\n",
                "moq_ingest_streams_accepted_total {}\n",
                "# HELP moq_ingest_streams_rejected_total Total RTMP publishes rejected.\n",
                "# TYPE moq_ingest_streams_rejected_total counter\n",
                "moq_ingest_streams_rejected_total {}\n",
                "# HELP moq_ingest_messages_ingested_total Total RTMP messages ingested.\n",
                "# TYPE moq_ingest_messages_ingested_total counter\n",
                "moq_ingest_messages_ingested_total {}\n",
                "# HELP moq_ingest_bytes_ingested_total Total RTMP message payload bytes ingested.\n",
                "# TYPE moq_ingest_bytes_ingested_total counter\n",
                "moq_ingest_bytes_ingested_total {}\n",
                "# HELP moq_ingest_messages_forwarded_total Total messages forwarded by destination kind.\n",
                "# TYPE moq_ingest_messages_forwarded_total counter\n",
                "moq_ingest_messages_forwarded_total{{kind=\"moq\"}} {}\n",
                "moq_ingest_messages_forwarded_total{{kind=\"rtmp\"}} {}\n",
                "# HELP moq_ingest_bytes_forwarded_total Total payload bytes forwarded by destination kind.\n",
                "# TYPE moq_ingest_bytes_forwarded_total counter\n",
                "moq_ingest_bytes_forwarded_total{{kind=\"moq\"}} {}\n",
                "moq_ingest_bytes_forwarded_total{{kind=\"rtmp\"}} {}\n",
                "# HELP moq_ingest_messages_dropped_total Total messages dropped due to full target queues.\n",
                "# TYPE moq_ingest_messages_dropped_total counter\n",
                "moq_ingest_messages_dropped_total {}\n",
                "# HELP moq_ingest_target_reconnects_total Total target reconnect attempts.\n",
                "# TYPE moq_ingest_target_reconnects_total counter\n",
                "moq_ingest_target_reconnects_total {}\n",
                "# HELP moq_ingest_failovers_total Total automatic primary-to-standby failovers.\n",
                "# TYPE moq_ingest_failovers_total counter\n",
                "moq_ingest_failovers_total {}\n",
                "# HELP moq_ingest_break_glass_updates_total Total global break-glass state changes.\n",
                "# TYPE moq_ingest_break_glass_updates_total counter\n",
                "moq_ingest_break_glass_updates_total {}\n",
            ),
            g(&self.streams_active),
            g(&self.streams_accepted_total),
            g(&self.streams_rejected_total),
            g(&self.messages_ingested_total),
            g(&self.bytes_ingested_total),
            g(&self.messages_forwarded_moq_total),
            g(&self.messages_forwarded_rtmp_total),
            g(&self.bytes_forwarded_moq_total),
            g(&self.bytes_forwarded_rtmp_total),
            g(&self.messages_dropped_total),
            g(&self.target_reconnects_total),
            g(&self.failovers_total),
            g(&self.break_glass_updates_total),
        )
    }
}
