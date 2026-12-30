//! Shared connection lifecycle and keyframe-aligned priming for both output protocols.
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use anyhow::Context;
use moq_rtmp::{Client, Connect, Forward, HeaderCache, Import, Importer, Message, MessageKind};
use std::collections::BTreeSet;
use tokio::sync::{RwLock, mpsc, watch};
use tokio::time::timeout;

use crate::config::FailoverConfig;
use crate::metrics::Metrics;
use crate::target::{Backoff, Destination, TargetSpec, TargetState};

/// Messages delivered from a stream supervisor to a target worker.
pub enum SinkInput {
	Message {
		message: Arc<Message>,
		discontinuity: bool,
		video_seen: bool,
	},
	Shutdown {
		unpublished: bool,
	},
}

/// Shared live telemetry for one target leg (read by Admin API and failover watchdog).
pub struct TargetStatus {
	pub spec: Arc<TargetSpec>,
	pub state: RwLock<TargetState>,
	pub last_error: RwLock<Option<String>>,
	pub messages_forwarded: AtomicU64,
	pub bytes_forwarded: AtomicU64,
	pub messages_dropped: AtomicU64,
	pub reconnects: AtomicU64,
}

impl TargetStatus {
	pub fn new(spec: Arc<TargetSpec>, initial: TargetState) -> Arc<Self> {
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
	pub state: TargetState,
	pub detail: Option<String>,
}

pub(crate) enum Event {
	Health(HealthUpdate),
	Primed,
}

pub(crate) struct Worker {
	pub stream_id: String,
	pub generation: u64,
	pub status: Arc<TargetStatus>,
	pub headers: Arc<RwLock<HeaderCache>>,
	pub rx: mpsc::Receiver<SinkInput>,
	pub shutdown_rx: watch::Receiver<Option<bool>>,
	pub events: mpsc::UnboundedSender<(u64, Event)>,
	pub failover: FailoverConfig,
	pub metrics: Arc<Metrics>,
}

#[cfg(test)]
type MemoryDialer = mpsc::UnboundedSender<mpsc::Receiver<Message>>;

pub(crate) enum Dialer {
	#[cfg(test)]
	Memory(MemoryDialer),
	Rtmp(Arc<rustls::ClientConfig>),
	Moq(Box<moq_tokio::Client>, moq_net::cache::Pool),
}

enum Output {
	#[cfg(test)]
	Memory(mpsc::Sender<Message>),
	Rtmp(Box<Forward>),
	Moq(Box<Moq>),
}

struct Moq {
	importer: Importer,
	conn: moq_tokio::Connection,
}

enum Prepared {
	#[cfg(test)]
	Memory(MemoryDialer),
	Rtmp(Connect, String),
	Moq(Box<moq_tokio::Client>, moq_net::cache::Pool, url::Url, moq_net::Path),
}

impl Dialer {
	fn prepare(self, destination: &Destination) -> anyhow::Result<Prepared> {
		match (self, destination) {
			#[cfg(test)]
			(Self::Memory(dialer), _) => Ok(Prepared::Memory(dialer)),
			(Self::Rtmp(tls), Destination::Rtmp { .. }) => {
				let (url, key) = destination.resolve_rtmp()?;
				let secure = url.scheme() == "rtmps";
				let mut connect = Connect::new(url);
				if secure {
					connect = connect.with_tls(tls);
				}
				Ok(Prepared::Rtmp(connect, key))
			}
			(Self::Moq(client, pool), Destination::Moq { url, .. }) => {
				let path = destination.resolve_moq()?;
				Ok(Prepared::Moq(client, pool, url.clone(), path))
			}
			_ => anyhow::bail!("sink protocol does not match destination"),
		}
	}
}

impl Prepared {
	async fn connect(&self) -> anyhow::Result<Output> {
		match self {
			#[cfg(test)]
			Self::Memory(dialer) => {
				let (tx, rx) = mpsc::channel(1);
				dialer.send(rx).map_err(|_| anyhow::anyhow!("dialer closed"))?;
				Ok(Output::Memory(tx))
			}
			Self::Rtmp(connect, key) => {
				let client = Client::connect(connect.clone()).await?;
				Ok(Output::Rtmp(Box::new(client.forward(key).await?)))
			}
			Self::Moq(client, pool, url, path) => {
				let mut config = moq_net::origin::Config::default();
				config.pool = pool.clone();
				let origin = moq_tokio::origin::spawn_config(config);
				let importer = Import::new(&origin, path.clone()).open()?;
				let conn = client
					.as_ref()
					.clone()
					.with_publisher(origin.consume())
					.with_reconnect(false)
					.connect(url.clone())
					.await?;
				Ok(Output::Moq(Box::new(Moq { importer, conn })))
			}
		}
	}
}

impl Output {
	async fn read(&mut self) -> anyhow::Result<()> {
		match self {
			#[cfg(test)]
			Self::Memory(tx) => {
				tx.closed().await;
				anyhow::bail!("receiver disconnected")
			}
			Self::Rtmp(fwd) => Ok(fwd.read().await?),
			Self::Moq(moq) => {
				moq.conn.closed().await?;
				anyhow::bail!("MoQ connection closed by remote")
			}
		}
	}

	async fn send(&mut self, msg: &Message, limit: Duration) -> anyhow::Result<()> {
		match self {
			#[cfg(test)]
			Self::Memory(tx) => timeout(limit, tx.send(msg.clone()))
				.await
				.context("RTMP forward write timed out")??,
			Self::Rtmp(fwd) => timeout(limit, async {
				fwd.send(msg).await?;
				fwd.flush().await
			})
			.await
			.context("RTMP forward write timed out")??,
			Self::Moq(moq) => moq.importer.push(msg)?,
		}
		Ok(())
	}

	async fn close(self, unpublished: bool, limit: Duration) {
		match self {
			#[cfg(test)]
			Self::Memory(_) => {}
			Self::Rtmp(fwd) => {
				if unpublished {
					let _ = timeout(limit, fwd.finish()).await;
				} else {
					fwd.close().await;
				}
			}
			Self::Moq(moq) => {
				let Moq { importer, conn } = *moq;
				if unpublished {
					// Lingers the finished broadcast for late subscribers (`moq_mux::Linger::DEFAULT`).
					let _ = importer.finish().await;
				} else {
					let _ = importer.close();
				}
				// Bounded like the RTMP finish, so a relay that never acknowledges cannot hold the worker.
				let _ = timeout(limit, conn.close()).await;
			}
		}
	}
}

impl Worker {
	async fn health(&self, state: TargetState, detail: Option<String>) {
		self.status.set_state(state, detail.clone()).await;
		let update = HealthUpdate { state, detail };
		let _ = self.events.send((self.generation, Event::Health(update)));
	}

	pub async fn run(mut self, dialer: Dialer, mut needs_prime: bool) {
		let prepared = match dialer.prepare(&self.status.spec.destination) {
			Ok(prepared) => prepared,
			Err(err) => {
				tracing::error!(stream_id = %self.stream_id, target_id = %self.status.spec.id, %err, "invalid target");
				// Keep the existing failure notification for standby promotion.
				self.rx.close();
				self.health(TargetState::Failed, Some(format!("{err:#}"))).await;
				return;
			}
		};
		let mut backoff = Backoff::new(self.failover.reconnect_min(), self.failover.reconnect_max());
		let endpoint = self.status.spec.destination.redacted_endpoint();
		let limit = self.failover.dial_timeout();
		loop {
			self.health(TargetState::Connecting, None).await;
			let dial = tokio::select! {
				biased;
				_ = self.shutdown_rx.wait_for(Option::is_some) => return,
				result = timeout(limit, prepared.connect()) => {
					result.context("target dial timed out").and_then(|out| out)
				}
			};
			let (err, output) = match dial {
				Ok(mut output) => {
					// Drop only the backlog from before connection. Once Connected is visible,
					// the very next keyframe must be eligible for priming.
					if needs_prime {
						for _ in 0..self.rx.len() {
							if let Ok(SinkInput::Shutdown { unpublished }) = self.rx.try_recv() {
								output.close(unpublished, limit).await;
								return;
							}
						}
					}
					self.health(TargetState::Connected, None).await;
					tracing::info!(stream_id = %self.stream_id, target_id = %self.status.spec.id, %endpoint, needs_prime, "target connected");
					let connected = tokio::time::Instant::now();
					let err = match self.pump(&mut output, needs_prime).await {
						Ok(unpublished) => {
							output.close(unpublished, limit).await;
							return;
						}
						Err(err) => err,
					};
					// A target that repeatedly accepts and drops must back off long enough for failover.
					if connected.elapsed() >= self.failover.failover_after() {
						backoff.reset();
					}
					(err, Some(output))
				}
				Err(err) => (err, None),
			};
			let close = async move {
				if let Some(output) = output {
					output.close(false, limit).await;
				}
			};
			if !self.retry(err, &endpoint, close, &mut backoff).await {
				return;
			}
			needs_prime = true;
		}
	}

	// Report the failure before a potentially slow close so standby promotion can start immediately.
	async fn retry(
		&mut self,
		err: anyhow::Error,
		endpoint: &str,
		close: impl Future<Output = ()>,
		backoff: &mut Backoff,
	) -> bool {
		let permanent = is_permanent(&err);
		// A peer can echo credentials in an RTMP status description or a
		// MoQ close reason. Use the same safe detail on every surface.
		let detail = failure_detail(&err);
		if permanent {
			tracing::warn!(stream_id = %self.stream_id, target_id = %self.status.spec.id, %endpoint, err = %detail, "target authorization failed");
			self.rx.close();
			self.health(TargetState::Failed, Some(detail)).await;
		} else {
			tracing::warn!(stream_id = %self.stream_id, target_id = %self.status.spec.id, %endpoint, err = %detail, "target failed; reconnecting");
			self.status.reconnects.fetch_add(1, Ordering::Relaxed);
			self.metrics.target_reconnects_total.fetch_add(1, Ordering::Relaxed);
			self.health(TargetState::Reconnecting, Some(detail)).await;
		}
		tokio::select! {
			_ = self.shutdown_rx.wait_for(Option::is_some) => false,
			_ = async {
				close.await;
				if !permanent {
					tokio::time::sleep(backoff.next_delay()).await;
				}
			} => !permanent,
		}
	}

	async fn pump(&mut self, output: &mut Output, mut needs_prime: bool) -> anyhow::Result<bool> {
		// Once headers are replayed, wait only on the tracks in that snapshot.
		let mut pending = BTreeSet::new();
		let limit = self.failover.write_timeout();
		loop {
			let (msg, video_seen) = tokio::select! {
				biased;
				res = output.read() => {
					res?;
					if let Output::Rtmp(fwd) = output {
						timeout(limit, fwd.flush()).await.context("RTMP forward flush timed out")??;
					}
					continue;
				}
				item = self.rx.recv() => match item {
					Some(SinkInput::Message { message, discontinuity, video_seen }) => {
						if discontinuity {
							needs_prime = true;
							pending.clear();
						}
						(message, video_seen)
					},
					Some(SinkInput::Shutdown { unpublished }) => return Ok(unpublished),
					None => return Ok(false),
				}
			};
			if needs_prime && pending.is_empty() {
				let cache = self.headers.read().await;
				let ready = if video_seen {
					msg.is_video_keyframe() && cache.has_video_header()
				} else {
					msg.kind == MessageKind::Audio && !msg.is_sequence_header()
				};
				if !ready {
					continue;
				}
				let snapshot = cache.snapshot();
				drop(cache);
				for mut header in snapshot {
					if header.kind == MessageKind::Video && header.is_sequence_header() {
						pending.extend(video_track_ids(&header.data).context("invalid cached video header")?);
					}
					header.timestamp = msg.timestamp;
					output.send(&header, limit).await?;
				}
			}
			if !pending.is_empty() && msg.kind == MessageKind::Video && !msg.is_sequence_header() {
				let Some(ids) = video_track_ids(&msg.data) else {
					continue;
				};
				if msg.is_video_keyframe() {
					pending.retain(|id| !ids.contains(id));
				} else if is_coded_video_frame(&msg.data) && !pending.is_disjoint(&ids) {
					// An aggregate tag must be forwarded or dropped as a whole.
					continue;
				}
			}
			output.send(&msg, limit).await?;
			if needs_prime && pending.is_empty() {
				needs_prime = false;
				let _ = self.events.send((self.generation, Event::Primed));
			}

			let (messages, bytes) = match output {
				#[cfg(test)]
				Output::Memory(_) => (
					&self.metrics.messages_forwarded_rtmp_total,
					&self.metrics.bytes_forwarded_rtmp_total,
				),
				Output::Rtmp(_) => (
					&self.metrics.messages_forwarded_rtmp_total,
					&self.metrics.bytes_forwarded_rtmp_total,
				),
				Output::Moq(..) if msg.kind == MessageKind::Data => continue,
				Output::Moq(..) => (
					&self.metrics.messages_forwarded_moq_total,
					&self.metrics.bytes_forwarded_moq_total,
				),
			};
			let len = msg.data.len() as u64;
			self.status.messages_forwarded.fetch_add(1, Ordering::Relaxed);
			self.status.bytes_forwarded.fetch_add(len, Ordering::Relaxed);
			messages.fetch_add(1, Ordering::Relaxed);
			bytes.fetch_add(len, Ordering::Relaxed);
		}
	}
}

/// Mirror moq-rtmp's private flv::Tracks framing. The set is bounded by the
/// one-byte ID space even when a packet repeats a track many times.
fn video_track_ids(data: &[u8]) -> Option<BTreeSet<u8>> {
	if data.first()? & 0x8f != 0x86 {
		return Some(BTreeSet::from([0])); // Legacy FLV or single-track enhanced video.
	}
	let layout = data.get(1)? >> 4;
	let mut rest = match layout {
		0 => return Some(BTreeSet::from([*data.get(6)?])), // OneTrack
		1 => data.get(6..)?,                               // ManyTracks shares a FourCC
		2 => data.get(2..)?,                               // ManyTracksManyCodecs
		_ => return None,
	};
	let mut ids = BTreeSet::new();
	loop {
		if layout == 2 {
			rest = rest.get(4..)?;
		}
		let (&[id, a, b, c], payload) = rest.split_first_chunk()?;
		rest = payload.get(u32::from_be_bytes([0, a, b, c]) as usize..)?;
		ids.insert(id);
		if rest.is_empty() {
			return Some(ids);
		}
	}
}

fn is_coded_video_frame(data: &[u8]) -> bool {
	match data.first().copied() {
		Some(first) if first & 0x80 == 0 => first & 0x0f == 7 && data.get(1) == Some(&1),
		Some(first) if first & 0x0f == 6 => data.get(1).is_some_and(|framing| matches!(framing & 0x0f, 1 | 3)),
		Some(first) => matches!(first & 0x0f, 1 | 3),
		None => false,
	}
}

fn failure_detail(err: &anyhow::Error) -> String {
	if let Some(context) = err.downcast_ref::<&'static str>() {
		return (*context).into();
	}
	if let Some(error) = err.downcast_ref::<moq_tokio::Error>() {
		use moq_tokio::Error;
		if let Some(status) = error.status() {
			return format!("MoQ connection failed (status {status})");
		}
		return match error {
			_ if error.is_auth() => "MoQ authorization failed".into(),
			Error::Io(io) => format!("MoQ I/O error: {}", io.kind()),
			Error::Tls(_) => "MoQ TLS failed".into(),
			Error::ConnectTimeout(_) | Error::ConnectTimeoutFailures { .. } => "MoQ connection timed out".into(),
			Error::TransportRace { .. } => "MoQ QUIC and WebSocket transports both failed".into(),
			Error::Quic(_) => "MoQ QUIC transport failed".into(),
			Error::WebSocket(_) => "MoQ WebSocket transport failed".into(),
			Error::Tcp(_) => "MoQ TCP transport failed".into(),
			Error::MoqNet(_) => "MoQ session failed".into(),
			_ => "MoQ connection failed".into(),
		};
	}
	if let Some(error) = err.downcast_ref::<moq_rtmp::Error>() {
		use moq_rtmp::Error;
		return match error {
			Error::Io(io) => format!("RTMP I/O error: {}", io.kind()),
			Error::Moq(_) => "MoQ publish failed".into(),
			Error::Mux(_) => "media mux failed".into(),
			Error::Unsupported(_) => "unsupported RTMP codec".into(),
			Error::DialRefused => "RTMP dial refused by policy".into(),
			Error::Session(reason) => rtmp_detail(reason).into(),
			_ => "RTMP session failed".into(),
		};
	}
	"target connection failed".into()
}

// After acceptance moq-rtmp wraps a server-ended status in "rtmp: ".
// Parse only the status field, never a code quoted in the description.
fn rtmp_status(reason: &str) -> Option<(&str, &str)> {
	let status = reason.strip_prefix("rtmp: ").unwrap_or(reason);
	let mut fields = status.splitn(3, ": ");
	fields.next()?;
	Some((fields.next()?, fields.next().unwrap_or_default()))
}

fn rtmp_detail(reason: &str) -> &str {
	// Both the status and description are peer-controlled. Only pass
	// through known complete codes or fixed local diagnostics.
	if let Some((code, _)) = rtmp_status(reason)
		&& matches!(
			code.rsplit_once('.'),
			Some((
				"NetConnection.Connect" | "NetStream.Publish",
				"Unauthorized"
					| "Forbidden" | "AuthFailed"
					| "AuthRejected"
					| "Denied" | "Rejected"
					| "BadName" | "Failed"
					| "Closed" | "InvalidApp"
					| "AppShutdown"
			))
		) {
		return code;
	}
	match reason {
		"RTMP connection timed out"
		| "RTMP handshake timed out"
		| "RTMP forward request timed out"
		| "RTMP publish request timed out"
		| "remote closed the forwarded publish" => reason,
		_ if reason.starts_with("rtmps tls handshake: ") => "RTMPS TLS handshake failed",
		_ if reason.starts_with("rtmps host is not a valid TLS name: ") => "invalid RTMPS TLS server name",
		_ => "RTMP session failed",
	}
}

fn is_permanent(err: &anyhow::Error) -> bool {
	if let Some(err) = err.downcast_ref::<moq_tokio::Error>() {
		return err.is_auth() || matches!(err.status(), Some(401 | 403));
	}
	let Some(moq_rtmp::Error::Session(reason)) = err.downcast_ref::<moq_rtmp::Error>() else {
		return false;
	};
	// moq-rtmp exposes AMF statuses as Session text. Denied and Rejected
	// also cover overload, so require explicit auth evidence for those codes.
	let Some((code, detail)) = rtmp_status(reason) else {
		return false;
	};
	match code.rsplit_once('.') {
		Some((
			"NetConnection.Connect" | "NetStream.Publish",
			"Unauthorized" | "Forbidden" | "AuthFailed" | "AuthRejected",
		)) => true,
		Some(("NetConnection.Connect" | "NetStream.Publish", "Denied" | "Rejected")) => {
			let detail = detail.to_ascii_lowercase();
			[
				"unauthorized",
				"forbidden",
				"authentication failed",
				"auth rejected",
				"invalid token",
				"invalid stream key",
				"authfailed",
			]
			.iter()
			.any(|auth| detail.contains(auth))
		}
		_ => false,
	}
}

#[cfg(test)]
mod test;
