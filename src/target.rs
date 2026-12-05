//! Destination target specifications, redaction, and runtime health states.

use std::fmt;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use url::Url;

/// Role of a destination target within a stream's routing plan.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TargetRole {
    /// Active immediately when the stream starts (or when attached).
    #[default]
    Active,
    /// Dormant until promoted by automatic primary failover or manual break-glass.
    Standby,
}

/// Destination protocol and endpoint.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Destination {
    /// Convert RTMP -> MoQ locally and publish over QUIC/WebTransport to a MoQ relay.
    Moq {
        /// Relay connect URL, e.g. `https://cdn.moq.pro/<project>?jwt=<token>`.
        url: Url,
        /// Broadcast path within the relay session (empty string if encoded in `url`).
        #[serde(default)]
        broadcast: String,
    },
    /// Forward raw RTMP(S) audio, video, and AMF0 data verbatim to a remote RTMP ingest.
    Rtmp {
        /// Remote RTMP(S) URL: either `rtmps://host/app` (with `stream_key` set) or
        /// `rtmps://host/app/<stream_key>` (including any query like `?priority=1`).
        url: Url,
        /// Optional explicit stream key (takes precedence over a key segment in `url`).
        #[serde(default)]
        stream_key: Option<String>,
    },
}

impl Destination {
    /// Protocol label for metrics and API responses.
    pub fn kind_name(&self) -> &'static str {
        match self {
            Self::Moq { .. } => "moq",
            Self::Rtmp { .. } => "rtmp",
        }
    }

    /// Return a credential-safe endpoint summary (never includes `?jwt=...` or RTMP stream keys).
    pub fn redacted_endpoint(&self) -> String {
        match self {
            Self::Moq { url, broadcast } => {
                let mut clean = url.clone();
                clean.set_query(None);
                clean.set_fragment(None);
                let _ = clean.set_username("");
                let _ = clean.set_password(None);
                if broadcast.is_empty() {
                    clean.to_string()
                } else {
                    format!("{clean} [broadcast={broadcast}]")
                }
            }
            Self::Rtmp { url, stream_key } => {
                let mut clean = url.clone();
                clean.set_query(None);
                clean.set_fragment(None);
                let _ = clean.set_username("");
                let _ = clean.set_password(None);
                if stream_key.is_none() {
                    // Strip any embedded stream key segment, keeping only `/<app>`.
                    let app = clean
                        .path()
                        .trim_matches('/')
                        .split_once('/')
                        .map(|(app, _)| app.to_string());
                    if let Some(app) = app {
                        clean.set_path(&app);
                    }
                }
                clean.to_string()
            }
        }
    }

    /// Resolve an RTMP destination into `(dial_url_without_key, stream_key)`.
    pub fn resolve_rtmp(&self) -> anyhow::Result<(Url, String)> {
        let Self::Rtmp { url, stream_key } = self else {
            anyhow::bail!("destination is not rtmp");
        };
        anyhow::ensure!(
            matches!(url.scheme(), "rtmp" | "rtmps"),
            "RTMP target URL must use rtmp:// or rtmps:// (got {})",
            url.scheme()
        );
        if let Some(key) = stream_key.as_deref().filter(|k| !k.is_empty()) {
            let mut dial = url.clone();
            dial.set_query(None);
            dial.set_fragment(None);
            let app = dial.path().trim_matches('/').to_string();
            anyhow::ensure!(
                !app.is_empty(),
                "RTMP target URL must include an app segment"
            );
            dial.set_path(&app);
            return Ok((dial, key.to_string()));
        }

        // Split `rtmp[s]://host[:port]/<app>/<stream_key>[?query]`.
        let trimmed = url.path().trim_matches('/');
        let Some((app, key_path)) = trimmed.split_once('/') else {
            anyhow::bail!("RTMP target URL must specify /<app>/<stream_key> or set stream_key");
        };
        anyhow::ensure!(
            !app.is_empty() && !key_path.is_empty(),
            "RTMP target URL must include a non-empty app and stream key"
        );
        let full_key = match url.query() {
            Some(q) if !q.is_empty() => format!("{key_path}?{q}"),
            _ => key_path.to_string(),
        };
        let mut dial = url.clone();
        dial.set_query(None);
        dial.set_fragment(None);
        dial.set_path(app);
        Ok((dial, full_key))
    }
}

/// Complete specification of one output leg for a broadcast.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TargetSpec {
    /// Unique identifier within the stream (e.g. `"moq-primary"`, `"rtmp-backup"`).
    pub id: String,
    /// Logical provider/group tag used by global break-glass (e.g. `"moq"`, `"rtmp"`).
    #[serde(default = "default_group")]
    pub group: String,
    /// Active immediately or standby until failover / break-glass.
    #[serde(default)]
    pub role: TargetRole,
    /// If `true`, failure to connect/accept at stream start fails the whole publish.
    /// Default `false` so every leg is isolated and never takes down the encoder.
    #[serde(default)]
    pub required: bool,
    /// Destination protocol and endpoint.
    #[serde(flatten)]
    pub destination: Destination,
}

fn default_group() -> String {
    "default".to_string()
}

impl TargetSpec {
    /// Normalize default group to destination kind when omitted.
    pub fn effective_group(&self) -> &str {
        if self.group == "default" {
            self.destination.kind_name()
        } else {
            &self.group
        }
    }
}

/// Runtime lifecycle state of an individual target leg.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum TargetState {
    /// Configured as standby and not yet dialed.
    Standby,
    /// Currently dialing / handshaking with the remote endpoint.
    Connecting,
    /// Actively forwarding media.
    Connected,
    /// Remote failed; backing off before reconnecting.
    Reconnecting,
    /// Disabled by break-glass override.
    Disabled,
}

impl fmt::Display for TargetState {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Standby => f.write_str("standby"),
            Self::Connecting => f.write_str("connecting"),
            Self::Connected => f.write_str("connected"),
            Self::Reconnecting => f.write_str("reconnecting"),
            Self::Disabled => f.write_str("disabled"),
        }
    }
}

/// Exponential backoff helper with small jitter for isolated target reconnects.
#[derive(Clone, Debug)]
pub struct Backoff {
    current: Duration,
    min: Duration,
    max: Duration,
}

impl Backoff {
    pub fn new(min: Duration, max: Duration) -> Self {
        let max = max.max(min);
        Self {
            current: min,
            min,
            max,
        }
    }

    pub fn reset(&mut self) {
        self.current = self.min;
    }

    pub fn next_delay(&mut self) -> Duration {
        let base = self.current;
        self.current = (self.current.saturating_mul(2)).min(self.max);
        // +/- 15% jitter so a fleet reconnect doesn't thundering-herd the upstream.
        let jitter_span = (base.as_millis() as u64) / 7;
        if jitter_span == 0 {
            return base;
        }
        let offset = rand::random::<u64>() % (jitter_span * 2 + 1);
        let ms = (base.as_millis() as u64)
            .saturating_add(offset)
            .saturating_sub(jitter_span);
        Duration::from_millis(ms.max(10))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resolves_rtmp_url_preserving_stream_key_query_and_redacts() {
        let dest = Destination::Rtmp {
            url: Url::parse("rtmps://ingest.example.com/app/sk_secret_123?priority=1").unwrap(),
            stream_key: None,
        };
        let (dial, key) = dest.resolve_rtmp().unwrap();
        assert_eq!(dial.as_str(), "rtmps://ingest.example.com/app");
        assert_eq!(key, "sk_secret_123?priority=1");

        let redacted = dest.redacted_endpoint();
        assert_eq!(redacted, "rtmps://ingest.example.com/app");
        assert!(!redacted.contains("sk_secret_123"));
        assert!(!redacted.contains("priority"));
    }

    #[test]
    fn redacts_moq_jwt_query() {
        let dest = Destination::Moq {
            url: Url::parse("https://cdn.moq.pro/proj123?jwt=super.secret.token").unwrap(),
            broadcast: "live/alice.hang".into(),
        };
        let redacted = dest.redacted_endpoint();
        assert!(!redacted.contains("super.secret.token"));
        assert!(redacted.contains("https://cdn.moq.pro/proj123"));
        assert!(redacted.contains("live/alice.hang"));
    }
}
