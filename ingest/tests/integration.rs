use std::collections::VecDeque;
use std::net::SocketAddr;
use std::process::Command;
use std::sync::Arc;
use std::time::Duration;

use axum::http::StatusCode;
use axum::routing::{get, post};
use axum::{Json, Router as AxumRouter};
use bytes::Bytes;
use kodecs_rtmp::amf0::Amf0Value;
use kodecs_rtmp::handshake::{Handshake, HandshakeInProgress, HandshakeStep, PeerType};
use kodecs_rtmp::sessions::client::{ClientSessionAny, Publishing};
use kodecs_rtmp::sessions::{ClientSession, ClientSessionConfig, ClientSessionEvent, ClientSessionResult, PublishMode};
use kodecs_rtmp::time::RtmpTimestamp;
use moq_rtmp::{Message, MessageKind, Request, Server};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Mutex, mpsc};
use tokio::time::timeout;
use url::Url;

use moq_ingest::config::{Config, FailoverConfig, MoqConfig, StaticRoute, StaticTarget, WebhookConfig};
use moq_ingest::router::{RouteDecision, RouteRequest};
use moq_ingest::target::{Destination, TargetRole, TargetSpec};

/// Minimal valid AVC sequence header (Baseline SPS/PPS) + IDR keyframe + inter frame + AAC seq header.
fn avc_seq_header() -> Bytes {
	// FLV AVC sequence header: keyframe(1)|AVC(7)=0x17, packet_type=0, cts=0, minimal avcC
	let mut v = vec![0x17, 0x00, 0x00, 0x00, 0x00];
	v.extend_from_slice(&[
		0x01, 0x42, 0xc0, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x42, 0xc0, 0x1f, 0x01, 0x00, 0x02, 0x68, 0xce,
	]);
	Bytes::from(v)
}

fn avc_keyframe(payload: u8) -> Bytes {
	// FLV AVC NALU keyframe: 0x17, packet_type=1, cts=0, 4-byte NALU len=2, IDR slice
	Bytes::from(vec![
		0x17, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x65, payload,
	])
}

fn avc_interframe(payload: u8) -> Bytes {
	// FLV AVC NALU inter: 0x27, packet_type=1, cts=0, 4-byte NALU len=2, non-IDR slice
	Bytes::from(vec![
		0x27, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x41, payload,
	])
}

fn aac_seq_header() -> Bytes {
	// FLV AAC sequence header: 0xaf, packet_type=0, AudioSpecificConfig (44.1kHz stereo LC)
	Bytes::from_static(&[0xaf, 0x00, 0x12, 0x10])
}

fn on_metadata_bytes() -> Bytes {
	let data = kodecs_rtmp::amf0::serialize(&vec![
		Amf0Value::Utf8String("@setDataFrame".into()),
		Amf0Value::Utf8String("onMetaData".into()),
		Amf0Value::Object([("width".into(), Amf0Value::Number(1920.0))].into()),
	])
	.unwrap();
	Bytes::from(data)
}

fn on_caption_bytes() -> Bytes {
	let data = kodecs_rtmp::amf0::serialize(&vec![
		Amf0Value::Utf8String("onCaptionInfo".into()),
		Amf0Value::Object([("type".into(), Amf0Value::Utf8String("708".into()))].into()),
	])
	.unwrap();
	Bytes::from(data)
}

/// Interactive test RTMP encoder connected to `addr` so tests can push frames while
/// triggering mid-stream failover or break-glass.
struct TestEncoder {
	stream: TcpStream,
	session: ClientSession<Publishing>,
	start: tokio::time::Instant,
}

impl TestEncoder {
	async fn connect_and_publish(addr: SocketAddr, app: &str, stream_key: &str) -> anyhow::Result<Self> {
		let mut stream = TcpStream::connect(addr).await?;
		let (handshake, outbound) = Handshake::new(PeerType::Client).generate_outbound_p0_and_p1();
		let mut handshake = HandshakeInProgress::WaitingForP0(handshake);
		stream.write_all(&outbound).await?;

		let mut buf = [0u8; 4096];
		let remaining = loop {
			let n = stream.read(&mut buf).await?;
			anyhow::ensure!(n > 0, "server closed during handshake");
			match handshake
				.process_bytes(&buf[..n])
				.map_err(|e| anyhow::anyhow!("{e:?}"))?
			{
				HandshakeStep::InProgress {
					handshake: next,
					response_bytes,
				} => {
					handshake = next;
					if !response_bytes.is_empty() {
						stream.write_all(&response_bytes).await?;
					}
				}
				HandshakeStep::Completed {
					response_bytes,
					remaining_bytes,
				} => {
					if !response_bytes.is_empty() {
						stream.write_all(&response_bytes).await?;
					}
					break remaining_bytes;
				}
			}
		};

		let start = tokio::time::Instant::now();
		let mut session = ClientSession::new(ClientSessionConfig::new());
		let request = session
			.request_connection(app.to_string(), start.elapsed())
			.map_err(|e| anyhow::anyhow!("{e:?}"))?;
		let mut session: ClientSessionAny = session.into();
		let mut work = VecDeque::from([request]);
		if !remaining.is_empty() {
			let (next, results) = session
				.handle_input(&remaining, start.elapsed())
				.map_err(|e| anyhow::anyhow!("{e:?}"))?;
			session = next;
			work.extend(results);
		}

		let mut connected = false;
		loop {
			while let Some(res) = work.pop_front() {
				match res {
					ClientSessionResult::OutboundResponse(pkt) => {
						stream.write_all(&pkt.bytes).await?;
					}
					ClientSessionResult::RaisedEvent(ClientSessionEvent::ConnectionRequestAccepted { .. }) => {
						if !connected {
							connected = true;
							let request = match &mut session {
								ClientSessionAny::Connected(session) => session.request_publishing(
									stream_key.to_string(),
									PublishMode::Live,
									start.elapsed(),
								),
								_ => anyhow::bail!("connection accepted while the client session was not connected"),
							}
							.map_err(|e| anyhow::anyhow!("{e:?}"))?;
							work.push_back(request);
						}
					}
					ClientSessionResult::RaisedEvent(ClientSessionEvent::PublishRequestAccepted) => {
						let session = match session {
							ClientSessionAny::Publishing(session) => session,
							_ => anyhow::bail!("publish accepted while the client session was not publishing"),
						};
						return Ok(Self { stream, session, start });
					}
					ClientSessionResult::RaisedEvent(ClientSessionEvent::PublishRequestRejected {
						code,
						description,
					}) => {
						anyhow::bail!("publish rejected: {code}: {description}");
					}
					ClientSessionResult::RaisedEvent(ClientSessionEvent::UnhandleableOnStatusCode { code, error })
						if error || code.contains("Denied") || code.contains("Failed") =>
					{
						anyhow::bail!("publish denied: {code}");
					}
					_ => {}
				}
			}
			let n = stream.read(&mut buf).await?;
			anyhow::ensure!(n > 0, "server closed before publish accepted");
			let (next, results) = session
				.handle_input(&buf[..n], start.elapsed())
				.map_err(|e| anyhow::anyhow!("{e:?}"))?;
			session = next;
			work.extend(results);
		}
	}

	async fn send(&mut self, msg: &Message) -> anyhow::Result<()> {
		let ts = RtmpTimestamp::new(msg.timestamp);
		let res = match msg.kind {
			MessageKind::Audio => self.session.publish_audio_data(msg.data.clone(), ts, false),
			MessageKind::Video => self.session.publish_video_data(msg.data.clone(), ts, false),
			MessageKind::Data => self.session.publish_data(msg.data.clone(), ts),
			_ => unreachable!(),
		}
		.map_err(|e| anyhow::anyhow!("{e:?}"))?;
		if let ClientSessionResult::OutboundResponse(pkt) = res {
			self.stream.write_all(&pkt.bytes).await?;
		}
		Ok(())
	}

	async fn unpublish(mut self) -> anyhow::Result<()> {
		let (_session, response) = self
			.session
			.stop_publishing(self.start.elapsed())
			.map_err(|e| anyhow::anyhow!("{e:?}"))?;
		self.stream.write_all(&response.bytes).await?;
		self.stream.shutdown().await?;
		Ok(())
	}
}

/// Spawn a local RTMP receiver that records every incoming message and stream key.
async fn spawn_rtmp_receiver() -> (SocketAddr, mpsc::UnboundedReceiver<(String, Message)>) {
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let (tx, rx) = mpsc::unbounded_channel();
	tokio::spawn(async move {
		loop {
			if let Request::Publish(pub_req) = server.accept().await {
				let tx = tx.clone();
				let key = pub_req.stream_key().to_string();
				tokio::spawn(async move {
					if let Ok(mut published) = pub_req.open().await {
						while let Ok(Some(msg)) = published.next().await {
							let _ = tx.send((key.clone(), msg));
						}
					}
				});
			}
		}
	});
	(addr, rx)
}

/// Spawn a local MoQ QUIC relay server accepting anonymous publishes into `origin`.
async fn spawn_moq_receiver() -> (Url, moq_net::origin::Consumer, tokio::sync::watch::Sender<bool>) {
	let origin = moq_tokio::origin::spawn();
	let consumer = origin.consume();

	let mut listen = moq_tokio::listen::Config::default();
	listen.bind = Some("127.0.0.1:0".parse().unwrap());
	listen.tls.generate = vec!["localhost".into()];

	let mut cfg = moq_tokio::server::Config::default();
	cfg.listen = listen;
	let server = cfg.init().unwrap();
	let mut listener = server.listen().await.unwrap();
	let addr = listener.local_addr().unwrap();
	let url = Url::parse(&format!("https://localhost:{}", addr.port())).unwrap();
	let (stop_tx, mut stop_rx) = tokio::sync::watch::channel(false);

	tokio::spawn(async move {
		loop {
			tokio::select! {
				_ = stop_rx.changed() => break,
				Ok(request) = listener.accept() => {
					let origin = origin.clone();
					let mut session_stop = stop_rx.clone();
					tokio::spawn(async move {
						if let Ok(session) = request.with_subscriber(origin).ok().await {
							tokio::select! {
								_ = session.closed() => {}
								_ = session_stop.changed() => {
									let _ = session.close().await;
								}
							}
						}
					});
				}
			}
		}
	});

	(url, consumer, stop_tx)
}

const IO_WAIT: Duration = Duration::from_secs(5);

async fn media(
	origin: &moq_net::origin::Consumer,
	path: &str,
	audio: bool,
) -> (moq_net::track::Subscriber, moq_net::group::Consumer) {
	let broadcast = timeout(IO_WAIT, origin.follow(path, None).unwrap().available())
		.await
		.expect("waiting for broadcast")
		.unwrap()
		.unwrap();
	first_group(&broadcast, audio).await
}

async fn first_group(
	broadcast: &moq_net::broadcast::Consumer,
	audio: bool,
) -> (moq_net::track::Subscriber, moq_net::group::Consumer) {
	timeout(IO_WAIT, async {
		let mut catalogs = hang::Catalog::<()>::subscribe(broadcast).await.unwrap();
		loop {
			let catalog = catalogs.next().await.unwrap().unwrap().value;
			let name = if audio {
				catalog.audio.renditions.keys().next()
			} else {
				catalog.video.renditions.keys().next()
			};
			if let Some(name) = name {
				let mut track = broadcast.track(name).unwrap().subscribe(None).await.unwrap();
				let group = track.recv_group().await.unwrap().unwrap();
				return (track, group);
			}
		}
	})
	.await
	.expect("waiting for catalog and media group")
}

async fn assert_frame(group: &mut moq_net::group::Consumer, timestamp: u32, payload: &[u8]) {
	let frame = timeout(IO_WAIT, group.read_frame()).await.unwrap().unwrap().unwrap();
	let frame = hang::container::Frame::decode(frame.payload).unwrap();
	assert_eq!(frame.timestamp.as_millis().unwrap(), u128::from(timestamp));
	assert_eq!(frame.payload, payload);
}

async fn wait_targets(ingest: &moq_ingest::RunningServer, ready: impl Fn(&[moq_ingest::stream::TargetView]) -> bool) {
	timeout(IO_WAIT, async {
		loop {
			let streams = ingest.registry.list().await;
			if ready(&streams[0].targets) {
				return;
			}
			tokio::task::yield_now().await;
		}
	})
	.await
	.expect("waiting for target transition");
}

#[tokio::test]
async fn active_active_splits_rtmp_to_moq_and_rtmp_with_failure_isolation() {
	let (rtmp_dst_addr, mut rtmp_rx) = spawn_rtmp_receiver().await;
	let (moq_url, moq_consumer, moq_handle) = spawn_moq_receiver().await;

	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.moq = MoqConfig {
		tls_disable_verify: true,
		..Default::default()
	};
	cfg.routes = vec![StaticRoute {
		app: Some("live".into()),
		stream_key: "*".into(),
		targets: vec![
			StaticTarget {
				id: "moq-primary".into(),
				group: "moq".into(),
				role: TargetRole::Active,
				required: false,
				kind: "moq".into(),
				url: moq_url.to_string(),
				broadcast: "{app}/{stream_key}".into(),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp-backup".into(),
				group: "rtmp".into(),
				role: TargetRole::Active,
				required: false,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_dst_addr}/app/{{stream_key}}?priority=1"),
				broadcast: String::new(),
				stream_key: None,
			},
		],
	}];

	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "chan42")
		.await
		.unwrap();

	let mut announced = moq_consumer.announced();

	// Send initial headers, caption data, and a keyframe.
	let initial = vec![
		Message::new(MessageKind::Data, on_metadata_bytes(), 0),
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Audio, aac_seq_header(), 0),
		Message::new(MessageKind::Data, on_caption_bytes(), 10),
		Message::new(MessageKind::Video, avc_keyframe(1), 33),
		Message::new(MessageKind::Audio, Bytes::from_static(&[0xaf, 1, 0xde, 0xad]), 42),
	];
	for msg in &initial {
		enc.send(msg).await.unwrap();
	}

	// Verify MoQ relay received the broadcast announcement converted locally from RTMP -> MoQ.
	let ann = tokio::time::timeout(Duration::from_secs(5), announced.next())
		.await
		.expect("MoQ announce timed out")
		.expect("announced stream ended");
	let moq_net::announce::Event::Present(ann) = ann else {
		panic!("expected Present announce, got {ann:?}");
	};
	assert_eq!(ann.prefix.as_str(), "live/chan42");

	let (_video_track, mut video) = media(&moq_consumer, "live/chan42", false).await;
	assert_frame(&mut video, 33, &avc_keyframe(1)[5..]).await;
	let (_audio_track, mut audio) = media(&moq_consumer, "live/chan42", true).await;
	assert_frame(&mut audio, 42, &[0xde, 0xad]).await;

	// Verify remote RTMP server received every message verbatim including onCaptionInfo and query param.
	let mut got_rtmp = Vec::new();
	for _ in 0..initial.len() {
		let (key, msg) = tokio::time::timeout(Duration::from_secs(5), rtmp_rx.recv())
			.await
			.expect("RTMP forward timed out")
			.expect("RTMP receiver closed");
		assert_eq!(key, "chan42?priority=1");
		got_rtmp.push(msg);
	}
	assert_eq!(got_rtmp, initial);

	// Kill the MoQ server mid-stream: encoder and RTMP leg MUST survive uninterrupted!
	let _ = moq_handle.send(true);
	let extra = Message::new(MessageKind::Video, avc_keyframe(2), 66);
	enc.send(&extra).await.unwrap();
	let (_, msg) = tokio::time::timeout(Duration::from_secs(5), rtmp_rx.recv())
		.await
		.expect("RTMP leg should survive MoQ outage")
		.unwrap();
	assert_eq!(msg, extra);

	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

/// FFmpeg starts at timestamp 0, which keys the first MoQ group at 0. moq-net then removes an
/// empty range that rangemap before 1.10 aborted on.
#[tokio::test]
async fn first_keyframe_at_timestamp_zero_reaches_moq() {
	let (url, consumer, _stop) = spawn_moq_receiver().await;
	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.moq.tls_disable_verify = true;
	cfg.routes = vec![StaticRoute {
		app: None,
		stream_key: "zero".into(),
		targets: vec![StaticTarget {
			id: "moq".into(),
			group: "moq".into(),
			role: TargetRole::Active,
			required: false,
			kind: "moq".into(),
			url: url.to_string(),
			broadcast: "zero.hang".into(),
			stream_key: None,
		}],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "zero")
		.await
		.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(1), 0),
	] {
		enc.send(&msg).await.unwrap();
	}

	let (_track, mut video) = media(&consumer, "zero.hang", false).await;
	assert_frame(&mut video, 0, &avc_keyframe(1)[5..]).await;
	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn active_standby_auto_failover_hot_attaches_mid_stream() {
	let (rtmp_dst_addr, mut rtmp_rx) = spawn_rtmp_receiver().await;

	// Bind and drop a UDP/TCP port so the primary MoQ URL fails quickly.
	let dead_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let dead_port = dead_listener.local_addr().unwrap().port();
	drop(dead_listener);

	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.moq = MoqConfig {
		tls_disable_verify: true,
		..Default::default()
	};
	cfg.failover = FailoverConfig {
		dial_timeout_ms: 250,
		cutover_timeout_ms: 1000,
		write_timeout_ms: 2_000,
		failover_after_ms: 200,
		reconnect_min_ms: 500,
		reconnect_max_ms: 1_000,
		target_queue_capacity: 256,
	};
	cfg.routes = vec![StaticRoute {
		app: Some("live".into()),
		stream_key: "*".into(),
		targets: vec![
			StaticTarget {
				id: "moq-primary".into(),
				group: "moq".into(),
				role: TargetRole::Active,
				required: false,
				kind: "moq".into(),
				url: format!("https://127.0.0.1:{dead_port}"),
				broadcast: "live/{stream_key}".into(),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp-standby".into(),
				group: "rtmp".into(),
				role: TargetRole::Standby,
				required: false,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_dst_addr}/app/{{stream_key}}"),
				broadcast: String::new(),
				stream_key: None,
			},
		],
	}];

	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "auto1")
		.await
		.unwrap();

	// Send initial headers once at stream start (before standby is active!).
	enc.send(&Message::new(MessageKind::Data, on_metadata_bytes(), 0))
		.await
		.unwrap();
	enc.send(&Message::new(MessageKind::Video, avc_seq_header(), 0))
		.await
		.unwrap();
	enc.send(&Message::new(MessageKind::Audio, aac_seq_header(), 0))
		.await
		.unwrap();

	// Keep streaming inter frames and keyframes; standby should auto-promote after ~200-450ms
	// and receive cached metadata + video seq + audio seq + keyframe cleanly!
	let mut ts = 33u32;
	let mut received = Vec::new();
	let deadline = tokio::time::Instant::now() + Duration::from_secs(6);
	while tokio::time::Instant::now() < deadline && received.len() < 4 {
		enc.send(&Message::new(MessageKind::Video, avc_interframe(1), ts))
			.await
			.unwrap();
		ts += 33;
		enc.send(&Message::new(MessageKind::Video, avc_keyframe(9), ts))
			.await
			.unwrap();
		ts += 33;
		tokio::time::sleep(Duration::from_millis(80)).await;
		while let Ok((_, msg)) = rtmp_rx.try_recv() {
			received.push(msg);
		}
	}

	assert!(
		received.len() >= 4,
		"expected standby RTMP target to hot-attach with cached headers + keyframe, got {} messages",
		received.len()
	);
	assert_eq!(received[0].kind, MessageKind::Data, "cached onMetaData first");
	assert_eq!(received[1].data, avc_seq_header(), "cached AVC sequence header second");
	assert_eq!(received[2].data, aac_seq_header(), "cached AAC sequence header third");
	assert_eq!(received[3].data, avc_keyframe(9), "aligned keyframe fourth");
	assert_eq!(
		received[0].timestamp, received[3].timestamp,
		"cached headers align to hot-attach keyframe timestamp"
	);

	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn webhook_routing_and_admin_break_glass_hot_switch() {
	let (rtmp_dst_addr, mut rtmp_rx) = spawn_rtmp_receiver().await;
	let (moq_url, moq_consumer, _moq_handle) = spawn_moq_receiver().await;

	let restore_url = moq_url.clone();
	// Mock routing webhook: allows `good_key` (MoQ active + RTMP standby), denies others.
	let seen_reqs: Arc<Mutex<Vec<RouteRequest>>> = Arc::new(Mutex::new(Vec::new()));
	let seen_clone = seen_reqs.clone();
	let webhook_app = AxumRouter::new().route(
		"/route",
		post(move |Json(req): Json<RouteRequest>| {
			let seen = seen_clone.clone();
			let moq_url = moq_url.clone();
			async move {
				seen.lock().await.push(req.clone());
				if req.stream_key != "good_key" {
					return Json(RouteDecision {
						allow: false,
						stream_id: None,
						reason: Some("invalid stream key".into()),
						targets: vec![],
					});
				}
				Json(RouteDecision {
					allow: true,
					stream_id: Some("broadcaster-1".into()),
					reason: None,
					targets: vec![
						TargetSpec {
							id: "moq".into(),
							group: "moq".into(),
							role: TargetRole::Active,
							required: false,
							destination: Destination::Moq {
								url: moq_url,
								broadcast: "live/broadcaster-1".into(),
							},
						},
						TargetSpec {
							id: "rtmp".into(),
							group: "rtmp".into(),
							role: TargetRole::Standby,
							required: false,
							destination: Destination::Rtmp {
								url: Url::parse(&format!("rtmp://{rtmp_dst_addr}/app/secret_backup_key")).unwrap(),
								stream_key: None,
							},
						},
					],
				})
			}
		}),
	);
	let webhook_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let webhook_addr = webhook_listener.local_addr().unwrap();
	let webhook_task = tokio::spawn(async move {
		let _ = axum::serve(webhook_listener, webhook_app).await;
	});

	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.token = Some("admin-secret".into());
	cfg.moq = MoqConfig {
		tls_disable_verify: true,
		..Default::default()
	};
	cfg.webhook = WebhookConfig {
		route_url: Some(Url::parse(&format!("http://{webhook_addr}/route")).unwrap()),
		..Default::default()
	};

	let ingest = moq_ingest::start(cfg).await.unwrap();

	// Unauthorized stream key is rejected by webhook.
	assert!(
		TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "bad_key")
			.await
			.is_err()
	);

	// Authorized stream key connects and streams to MoQ while RTMP stays dormant.
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "good_key")
		.await
		.unwrap();
	enc.send(&Message::new(MessageKind::Data, on_metadata_bytes(), 0))
		.await
		.unwrap();
	enc.send(&Message::new(MessageKind::Video, avc_seq_header(), 0))
		.await
		.unwrap();
	enc.send(&Message::new(MessageKind::Video, avc_keyframe(1), 33))
		.await
		.unwrap();

	let http = reqwest::Client::new();
	// Admin auth check: /v1/streams without token -> 401; /healthz without token -> 200.
	let unauth = http
		.get(format!("http://{}/v1/streams", ingest.admin_addr))
		.send()
		.await
		.unwrap();
	assert_eq!(unauth.status(), reqwest::StatusCode::UNAUTHORIZED);

	let health = http
		.get(format!("http://{}/healthz", ingest.admin_addr))
		.send()
		.await
		.unwrap();
	assert_eq!(health.status(), reqwest::StatusCode::OK);

	// Wait until moq-ingest has ingested the initial headers & keyframe before break-glass.
	let deadline = tokio::time::Instant::now() + Duration::from_secs(3);
	let body = loop {
		let body = http
			.get(format!("http://{}/v1/streams", ingest.admin_addr))
			.bearer_auth("admin-secret")
			.send()
			.await
			.unwrap()
			.text()
			.await
			.unwrap();
		if body.contains("\"has_video_header\":true") && body.contains("\"has_metadata\":true") {
			break body;
		}
		assert!(
			tokio::time::Instant::now() < deadline,
			"timed out waiting for headers in /v1/streams: {body}"
		);
		tokio::time::sleep(Duration::from_millis(20)).await;
	};
	assert!(body.contains("broadcaster-1"));
	assert!(!body.contains("secret_backup_key"), "stream key must be redacted");
	assert!(
		rtmp_rx.try_recv().is_err(),
		"standby RTMP must stay dormant before break-glass"
	);

	let (_video_track, mut video) = media(&moq_consumer, "live/broadcaster-1", false).await;
	assert_frame(&mut video, 33, &avc_keyframe(1)[5..]).await;

	// Trigger global break-glass: disable `moq`, promote `rtmp`!
	let bg_resp = http
		.post(format!("http://{}/v1/break-glass", ingest.admin_addr))
		.bearer_auth("admin-secret")
		.json(&serde_json::json!({
			"disabled_groups": ["moq"],
			"promoted_groups": ["rtmp"],
			"reason": "drill"
		}))
		.send()
		.await
		.unwrap();
	assert_eq!(bg_resp.status(), reqwest::StatusCode::OK);

	use moq_ingest::target::TargetState::Connected;
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "rtmp" && t.state == Connected)).await;
	enc.send(&Message::new(MessageKind::Video, avc_interframe(6), 66))
		.await
		.unwrap();
	assert_frame(&mut video, 66, &avc_interframe(6)[5..]).await;
	enc.send(&Message::new(MessageKind::Video, avc_keyframe(7), 99))
		.await
		.unwrap();
	for expected in [on_metadata_bytes(), avc_seq_header(), avc_keyframe(7)] {
		let (key, msg) = timeout(IO_WAIT, rtmp_rx.recv()).await.unwrap().unwrap();
		assert_eq!(key, "secret_backup_key");
		assert_eq!(msg.data, expected);
		assert_eq!(msg.timestamp, 99);
	}
	wait_targets(&ingest, |ts| ts.iter().all(|t| t.id != "moq" || t.state != Connected)).await;

	// Restore MoQ under the outgoing ID to exercise overlapping generations.
	let response = http
		.put(format!("http://{}/v1/streams/broadcaster-1/targets", ingest.admin_addr))
		.bearer_auth("admin-secret")
		.json(
			&serde_json::json!({"targets":[{"id":"rtmp","group":"restored","kind":"moq","url":restore_url,"broadcast":"live/restored"}]}),
		)
		.send()
		.await
		.unwrap();
	assert!(response.status().is_success());
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.kind == "moq" && t.state == Connected)).await;
	let delta = Message::new(MessageKind::Video, avc_interframe(8), 132);
	enc.send(&delta).await.unwrap();
	loop {
		let (_, msg) = timeout(IO_WAIT, rtmp_rx.recv()).await.unwrap().unwrap();
		if msg.timestamp > 99 {
			assert_eq!(msg, delta);
			break;
		}
	}
	enc.send(&Message::new(MessageKind::Video, avc_keyframe(9), 165))
		.await
		.unwrap();
	let (_restored_track, mut restored) = media(&moq_consumer, "live/restored", false).await;
	assert_frame(&mut restored, 165, &avc_keyframe(9)[5..]).await;
	wait_targets(&ingest, |ts| ts.len() == 1 && ts[0].kind == "moq").await;

	// Prometheus metrics endpoint responds cleanly.
	let prom = http
		.get(format!("http://{}/metrics", ingest.admin_addr))
		.bearer_auth("admin-secret")
		.send()
		.await
		.unwrap()
		.text()
		.await
		.unwrap();
	assert!(prom.contains("moq_ingest_streams_accepted_total 1"));
	assert!(prom.contains("moq_ingest_break_glass_updates_total 1"));

	enc.unpublish().await.unwrap();
	webhook_task.abort();
	ingest.shutdown().await;
}

async fn rtmp_stream(addr: SocketAddr, failover: FailoverConfig) -> (moq_ingest::RunningServer, TestEncoder, String) {
	let mut cfg = Config {
		failover,
		..Default::default()
	};
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.routes = vec![StaticRoute {
		app: None,
		stream_key: "*".into(),
		targets: vec![StaticTarget {
			id: "old".into(),
			group: "rtmp".into(),
			role: TargetRole::Active,
			required: false,
			kind: "rtmp".into(),
			url: format!("rtmp://{addr}/app/live?token=old"),
			broadcast: String::new(),
			stream_key: None,
		}],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "cam")
		.await
		.unwrap();
	let id = ingest.registry.list().await.pop().unwrap().id;
	(ingest, enc, id)
}

fn replacement(addr: SocketAddr, key: &str) -> TargetSpec {
	TargetSpec {
		id: "new".into(),
		group: "rtmp".into(),
		role: TargetRole::Active,
		required: false,
		destination: Destination::Rtmp {
			url: Url::parse(&format!("rtmp://{addr}/app")).unwrap(),
			stream_key: Some(key.into()),
		},
	}
}

#[tokio::test]
async fn rotating_credentials_stops_the_old_publisher_before_republishing() {
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let (ingest, mut enc, id) = rtmp_stream(addr, FailoverConfig::default()).await;
	timeout(IO_WAIT, async {
		let Request::Publish(first) = server.accept().await else {
			panic!("expected publish")
		};
		assert_eq!(first.stream_key(), "live?token=old");
		let mut old = first.open().await.unwrap();
		let header = Message::new(MessageKind::Audio, aac_seq_header(), 0);
		enc.send(&header).await.unwrap();
		assert_eq!(old.next().await.unwrap(), Some(header));
		assert!(
			ingest
				.registry
				.update_targets(&id, vec![replacement(addr, "live?token=new")])
				.await
		);
		tokio::select! {
			biased;
			end = old.next() => assert!(end.unwrap().is_none()),
			_ = server.accept() => panic!("duplicate publisher"),
		}
		let Request::Publish(next) = server.accept().await else {
			panic!("expected republish")
		};
		assert_eq!(next.stream_key(), "live?token=new");
		let mut new = next.open().await.unwrap();
		wait_targets(&ingest, |ts| {
			ts.len() == 1 && ts[0].id == "new" && ts[0].state == moq_ingest::target::TargetState::Connected
		})
		.await;
		let audio = Message::new(MessageKind::Audio, Bytes::from_static(&[0xaf, 1, 0x42]), 41);
		enc.send(&audio).await.unwrap();
		assert_eq!(
			new.next().await.unwrap(),
			Some(Message::new(MessageKind::Audio, aac_seq_header(), 41))
		);
		assert_eq!(new.next().await.unwrap(), Some(audio));
	})
	.await
	.unwrap();
	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn stalled_replacement_keeps_old_media_until_cutover_timeout() {
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let (ingest, mut enc, id) = rtmp_stream(server.local_addr().unwrap(), FailoverConfig::default()).await;
	let stalled = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let Request::Publish(first) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
		panic!("expected publish")
	};
	let mut old = first.open().await.unwrap();
	let next = replacement(stalled.local_addr().unwrap(), "elsewhere");
	let (ready_addr, mut ready_rx) = spawn_rtmp_receiver().await;
	let mut ready = replacement(ready_addr, "ready");
	ready.id = "ready".into();
	assert!(ingest.registry.update_targets(&id, vec![next, ready]).await);
	let _socket = timeout(IO_WAIT, stalled.accept()).await.unwrap().unwrap();
	wait_targets(&ingest, |ts| {
		ts.iter()
			.any(|t| t.id == "ready" && t.state == moq_ingest::target::TargetState::Connected)
	})
	.await;
	let header = Message::new(MessageKind::Video, avc_seq_header(), 0);
	enc.send(&header).await.unwrap();
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(header));
	let key = Message::new(MessageKind::Video, avc_keyframe(4), 100);
	enc.send(&key).await.unwrap();
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(key));
	for expected in [avc_seq_header(), avc_keyframe(4)] {
		let (_, msg) = timeout(IO_WAIT, ready_rx.recv()).await.unwrap().unwrap();
		assert_eq!(msg.data, expected);
	}
	// One primed replacement cannot retire the old publisher while the other is dialing.
	let delta = Message::new(MessageKind::Video, avc_interframe(5), 133);
	enc.send(&delta).await.unwrap();
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(delta));
	assert_eq!(ingest.registry.list().await[0].targets.len(), 3);
	tokio::time::pause();
	tokio::time::advance(Duration::from_millis(FailoverConfig::default().cutover_timeout_ms)).await;
	tokio::time::resume();
	assert!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap().is_none());
	wait_targets(&ingest, |ts| ts.len() == 2 && ts.iter().all(|t| t.id != "old")).await;
	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn full_queue_during_dial_does_not_block_unpublish() {
	let stalled = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let failover = FailoverConfig {
		target_queue_capacity: 1,
		..Default::default()
	};
	let (ingest, mut enc, _) = rtmp_stream(stalled.local_addr().unwrap(), failover).await;
	let _socket = timeout(IO_WAIT, stalled.accept()).await.unwrap().unwrap();
	for ts in 0..2 {
		enc.send(&Message::new(MessageKind::Audio, aac_seq_header(), ts))
			.await
			.unwrap();
	}
	wait_targets(&ingest, |ts| ts[0].messages_dropped > 0).await;
	enc.unpublish().await.unwrap();
	timeout(IO_WAIT, async {
		while !ingest.registry.list().await.is_empty() {
			tokio::task::yield_now().await;
		}
	})
	.await
	.expect("stream should unregister even while the target is dialing");
	ingest.shutdown().await;
}

#[tokio::test]
async fn invalid_destinations_fail_without_reconnecting() {
	let (addr, _rx) = spawn_rtmp_receiver().await;
	let (ingest, enc, id) = rtmp_stream(addr, FailoverConfig::default()).await;
	let rtmp = replacement(addr, "");
	let mut moq = replacement(addr, "");
	moq.id = "moq".into();
	moq.destination = Destination::Moq {
		url: Url::parse("https://localhost").unwrap(),
		broadcast: "bad//path".into(),
	};
	assert!(ingest.registry.update_targets(&id, vec![rtmp, moq]).await);
	wait_targets(&ingest, |ts| ts.iter().filter(|t| t.last_error.is_some()).count() == 2).await;
	for target in ingest.registry.list().await[0].targets.iter().filter(|t| t.id != "old") {
		assert_eq!(target.state, moq_ingest::target::TargetState::Failed);
		assert_eq!(target.reconnects, 0, "{}", target.kind);
	}
	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

/// A MoQ sink lingers its finished broadcast for late subscribers after a clean unpublish;
/// that must neither hold the stream's `max_streams` slot nor delay a sibling sink's teardown.
#[tokio::test]
async fn unpublish_with_moq_subscribers_frees_the_slot_promptly() {
	let (moq_url, moq_consumer, _moq_handle) = spawn_moq_receiver().await;
	let mut rtmp = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let rtmp_addr = rtmp.local_addr().unwrap();
	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	cfg.rtmp.max_streams = 1;
	cfg.moq = MoqConfig {
		tls_disable_verify: true,
		..Default::default()
	};
	cfg.routes = vec![StaticRoute {
		app: None,
		stream_key: "*".into(),
		targets: vec![
			StaticTarget {
				id: "moq".into(),
				group: "moq".into(),
				role: TargetRole::Active,
				required: false,
				kind: "moq".into(),
				url: moq_url.to_string(),
				broadcast: "{app}/{stream_key}".into(),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp".into(),
				group: "rtmp".into(),
				role: TargetRole::Active,
				required: false,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_addr}/app/{{stream_key}}"),
				broadcast: String::new(),
				stream_key: None,
			},
		],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "cam")
		.await
		.unwrap();
	let Request::Publish(remote) = timeout(IO_WAIT, rtmp.accept()).await.unwrap() else {
		panic!("expected publish")
	};
	let mut remote = remote.open().await.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(1), 33),
	] {
		enc.send(&msg).await.unwrap();
	}
	let mut following = moq_consumer.follow("live/cam", None).unwrap();
	let first = timeout(IO_WAIT, following.available()).await.unwrap().unwrap().unwrap();
	let (_track, mut video) = first_group(&first, false).await;
	assert_frame(&mut video, 33, &avc_keyframe(1)[5..]).await;

	enc.unpublish().await.unwrap();
	timeout(IO_WAIT, async {
		while ingest.registry.active_count().await > 0 {
			tokio::task::yield_now().await;
		}
	})
	.await
	.expect("stream with MoQ subscribers should unregister promptly");
	timeout(IO_WAIT, async { while remote.next().await.unwrap().is_some() {} })
		.await
		.expect("the RTMP sibling should unpublish without waiting for the MoQ linger");

	// The freed slot admits a republish, whose media reaches the same MoQ path.
	let mut enc = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "cam")
		.await
		.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(2), 66),
	] {
		enc.send(&msg).await.unwrap();
	}
	// The new publisher takes the path over from the lingering one.
	let next = timeout(IO_WAIT, following.available()).await.unwrap().unwrap().unwrap();
	let (_track, mut video) = first_group(&next, false).await;
	assert_frame(&mut video, 66, &avc_keyframe(2)[5..]).await;
	enc.unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn insecure_moq_still_verifies_webhook_and_rtmps_certificates() {
	// Dial the bound addresses directly. localhost can resolve to ::1 instead.
	let webhook = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let rtmps = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let webhook_addr = webhook.local_addr().unwrap();
	let rtmps_addr = rtmps.local_addr().unwrap();
	let config: Config = toml::from_str(&format!(
		r#"
		[rtmp]
		bind = "127.0.0.1:0"
		[admin]
		bind = "127.0.0.1:0"
		[moq]
		tls_disable_verify = true
		[webhook]
		route_url = "https://{webhook_addr}/route"
		fallback_to_static = true
		[[routes]]
		stream_key = "cam"
		[[routes.targets]]
		id = "backup"
		kind = "rtmp"
		url = "rtmps://{rtmps_addr}/live/key"
		"#
	))
	.unwrap();
	let ingest = moq_ingest::start(config).await.unwrap();

	// The failed webhook triggers static fallback, so one publish exercises both clients.
	let mut tls = moq_tokio::tls::Listen::default();
	tls.generate = vec![webhook_addr.ip().to_string()];
	let server = tls.server_config(vec![]).unwrap();
	let reject = async |listener: TcpListener| {
		let (socket, _) = listener.accept().await.unwrap();
		let mut socket = socket.into_std().unwrap();
		socket.set_nonblocking(false).unwrap();
		let mut connection = rustls::ServerConnection::new(server.clone()).unwrap();
		let err = tokio::task::spawn_blocking(move || connection.complete_io(&mut socket))
			.await
			.unwrap()
			.unwrap_err();
		// Apple SecTrust leaves an untrusted self-signed root unmapped, so rustls-platform-verifier
		// reports CertificateUnknown there while other native trust backends report UnknownCA.
		assert!(
			matches!(
				err.get_ref().and_then(|e| e.downcast_ref::<rustls::Error>()),
				Some(rustls::Error::AlertReceived(
					rustls::AlertDescription::UnknownCA | rustls::AlertDescription::CertificateUnknown
				))
			),
			"{err:?}"
		);
	};
	let (encoder, (), ()) = timeout(IO_WAIT, async {
		tokio::join!(
			TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "cam"),
			reject(webhook),
			reject(rtmps)
		)
	})
	.await
	.unwrap();
	encoder.unwrap().unpublish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn healthcheck_cli_reports_healthy_and_unhealthy_admin_endpoints() {
	let probe = async |bind: String| {
		tokio::task::spawn_blocking(move || {
			let mut cmd = Command::new(env!("CARGO_BIN_EXE_moq-ingest"));
			cmd.env_clear();
			// The HTTP client initializes TLS even on loopback. Sandboxes supply the CA bundle here.
			if let Some(certs) = std::env::var_os("SSL_CERT_FILE") {
				cmd.env("SSL_CERT_FILE", certs);
			}
			cmd.args(["--healthcheck", "--admin-bind", &bind]).output().unwrap()
		})
		.await
		.unwrap()
	};

	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let healthy = probe(format!("0.0.0.0:{}", ingest.admin_addr.port())).await;
	assert!(healthy.status.success(), "{healthy:?}");
	ingest.shutdown().await;

	for status in [StatusCode::SERVICE_UNAVAILABLE, StatusCode::FOUND] {
		let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
		let addr = listener.local_addr().unwrap();
		// Following the redirect would turn a failed probe into a false positive.
		let app = AxumRouter::new()
			.route(
				"/healthz",
				get(move || async move { (status, [(axum::http::header::LOCATION, "/other")]) }),
			)
			.route("/other", get(|| async { StatusCode::OK }));
		let server = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
		let output = probe(addr.to_string()).await;
		server.abort();
		assert!(!output.status.success(), "{output:?}");
		assert!(
			String::from_utf8_lossy(&output.stderr).contains(status.as_str()),
			"{output:?}"
		);
	}
}

#[tokio::test]
async fn queue_gap_after_queued_keyframe_waits_for_another_keyframe() {
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let failover = FailoverConfig {
		target_queue_capacity: 2,
		..Default::default()
	};
	let (ingest, mut enc, _) = rtmp_stream(server.local_addr().unwrap(), failover).await;
	timeout(IO_WAIT, async {
		let Request::Publish(publish) = server.accept().await else {
			panic!()
		};
		// Withhold the publish acknowledgement until the queue holds a whole
		// prefix and the first delta has demonstrably overflowed it.
		for (ts, data) in [avc_seq_header(), avc_keyframe(1), avc_interframe(2)]
			.into_iter()
			.enumerate()
		{
			enc.send(&Message::new(MessageKind::Video, data, ts as u32))
				.await
				.unwrap();
		}
		wait_targets(&ingest, |ts| ts[0].messages_dropped == 1).await;
		let mut remote = publish.open().await.unwrap();
		for expected in [avc_seq_header(), avc_keyframe(1)] {
			assert_eq!(remote.next().await.unwrap().unwrap().data, expected);
		}
		enc.send(&Message::new(MessageKind::Video, avc_interframe(3), 3))
			.await
			.unwrap();
		enc.send(&Message::new(MessageKind::Video, avc_keyframe(4), 4))
			.await
			.unwrap();
		for data in [avc_seq_header(), avc_keyframe(4)] {
			assert_eq!(
				remote.next().await.unwrap(),
				Some(Message::new(MessageKind::Video, data, 4))
			);
		}
	})
	.await
	.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn duplicate_id_takes_the_only_slot_and_receives_break_glass() {
	let mut upstream = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = upstream.local_addr().unwrap();
	let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let mut config = Config::default();
	config.admin.bind = "127.0.0.1:0".parse().unwrap();
	config.rtmp.bind = config.admin.bind;
	config.rtmp.max_streams = 1;
	config.webhook.route_url = Some(format!("http://{}/", listener.local_addr().unwrap()).parse().unwrap());
	let app = AxumRouter::new().route(
		"/",
		post(move || async move {
			Json(RouteDecision {
				allow: true,
				stream_id: Some("cam".into()),
				reason: None,
				targets: vec![replacement(addr, "key")],
			})
		}),
	);
	let webhook = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	let ingest = moq_ingest::start(config).await.unwrap();
	timeout(IO_WAIT, async {
		let _old = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "a")
			.await
			.unwrap();
		let Request::Publish(first) = upstream.accept().await else {
			panic!()
		};
		let mut first = first.open().await.unwrap();
		wait_targets(&ingest, |targets| {
			targets[0].state == moq_ingest::target::TargetState::Connected
		})
		.await;
		let mut next = TestEncoder::connect_and_publish(ingest.rtmp_addr, "live", "b")
			.await
			.unwrap();
		tokio::select! {
			biased;
			end = first.next() => assert!(end.unwrap().is_none()),
			_ = upstream.accept() => panic!("replacement dialed before teardown"),
		}
		let Request::Publish(second) = upstream.accept().await else {
			panic!()
		};
		let mut second = second.open().await.unwrap();
		let header = Message::new(MessageKind::Audio, aac_seq_header(), 0);
		next.send(&header).await.unwrap();
		assert_eq!(second.next().await.unwrap(), Some(header));
		let http = reqwest::Client::new();
		let streams: serde_json::Value = http
			.get(format!("http://{}/v1/streams", ingest.admin_addr))
			.send()
			.await
			.unwrap()
			.json()
			.await
			.unwrap();
		assert_eq!(streams["streams"].as_array().unwrap().len(), 1);
		assert_eq!(
			streams["streams"][0]["peer"],
			next.stream.local_addr().unwrap().to_string()
		);
		let result: serde_json::Value = http
			.post(format!("http://{}/v1/break-glass", ingest.admin_addr))
			.json(&serde_json::json!({"disabled_groups":["rtmp"]}))
			.send()
			.await
			.unwrap()
			.json()
			.await
			.unwrap();
		assert_eq!(result["streams_notified"], 1);
		assert!(second.next().await.unwrap().is_none());
	})
	.await
	.unwrap();
	ingest.shutdown().await;
	webhook.abort();
}

#[tokio::test]
async fn explicit_publish_denial_stops_retries_and_promotes_standby() {
	use moq_ingest::target::TargetState;
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let failover = FailoverConfig {
		failover_after_ms: 0,
		..Default::default()
	};
	let (ingest, _enc, id) = rtmp_stream(addr, failover).await;
	let Request::Publish(primary) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
		panic!()
	};
	let (backup, _) = spawn_rtmp_receiver().await;
	let mut standby = replacement(backup, "backup");
	standby.role = TargetRole::Standby;
	let mut old = replacement(addr, "live?token=old");
	old.id = "old".into();
	old.destination = Destination::Rtmp {
		url: format!("rtmp://{addr}/app/live?token=old").parse().unwrap(),
		stream_key: None,
	};
	let targets = vec![old, standby];
	assert!(ingest.registry.update_targets(&id, targets.clone()).await);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == TargetState::Standby)).await;
	primary.reject("unauthorized").await.unwrap();
	wait_targets(&ingest, |ts| {
		ts.iter()
			.any(|t| t.id == "old" && t.state == TargetState::Failed && t.reconnects == 0)
			&& ts.iter().any(|t| t.id == "new" && t.state == TargetState::Connected)
	})
	.await;
	assert!(ingest.registry.list().await[0].failover_active);
	// Reapplying after an operator restores access must redial the failed leg.
	assert!(ingest.registry.update_targets(&id, targets).await);
	let Request::Publish(restored) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
		panic!()
	};
	let _restored = restored.open().await.unwrap();
	wait_targets(&ingest, |ts| {
		ts.iter().any(|t| t.id == "old" && t.state == TargetState::Connected)
	})
	.await;
	ingest.shutdown().await;
}

#[tokio::test]
async fn shutdown_flushes_concurrent_stream_ends_and_counts_delivery_errors() {
	let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let addr = listener.local_addr().unwrap();
	let mut cfg = Config::default();
	cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	cfg.admin.bind = cfg.rtmp.bind;
	cfg.webhook.route_url = Some(format!("http://{addr}/route").parse().unwrap());
	cfg.webhook.event_url = Some(format!("http://{addr}/events").parse().unwrap());
	let (tx, mut rx) = mpsc::unbounded_channel();
	let app = AxumRouter::new()
		.route(
			"/route",
			post(|Json(req): Json<RouteRequest>| async move {
				Json(RouteDecision {
					allow: true,
					stream_id: Some(req.app),
					reason: None,
					targets: vec![],
				})
			}),
		)
		.route(
			"/events",
			post(move |Json(event): Json<serde_json::Value>| {
				let tx = tx.clone();
				async move {
					if event["event"] == "stream.ended" {
						tx.send(event).unwrap();
						return axum::http::StatusCode::OK;
					}
					axum::http::StatusCode::SERVICE_UNAVAILABLE
				}
			}),
		);
	let webhook = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let metrics = ingest.metrics.clone();
	let registry = ingest.registry.clone();
	let (_a, _b) = tokio::try_join!(
		TestEncoder::connect_and_publish(ingest.rtmp_addr, "a", "key"),
		TestEncoder::connect_and_publish(ingest.rtmp_addr, "b", "key")
	)
	.unwrap();
	timeout(IO_WAIT, ingest.shutdown()).await.unwrap();
	assert_eq!(registry.active_count().await, 0);
	let mut events = [rx.try_recv().unwrap(), rx.try_recv().unwrap()];
	events.sort_by_key(|e| e["stream_id"].to_string());
	for (event, id) in events.iter().zip(["a", "b"]) {
		assert_eq!(event["stream_id"], id);
		assert_eq!(event["detail"], "shutdown");
	}
	assert!(
		metrics
			.render_prometheus()
			.contains("moq_ingest_webhook_errors_total 2\n")
	);
	webhook.abort();
}

#[test]
fn check_config_exits_without_binding_and_checks_standby() {
	let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
	let addr = listener.local_addr().unwrap();
	let path = std::env::temp_dir().join(format!("ingest-{}.toml", uuid::Uuid::now_v7()));
	for (url, error) in [
		("rtmp://localhost/app/{stream_key}", None),
		("rtmp://localhost/app", Some("RTMP target URL must specify")),
		("bad url", Some("relative URL")),
	] {
		std::fs::write(
			&path,
			format!(
				r#"
[rtmp]
bind="{addr}"
[[routes]]
stream_key="*"
[[routes.targets]]
id="backup"
kind="rtmp"
role="standby"
url="{url}"
"#
			),
		)
		.unwrap();
		let result = std::process::Command::new(env!("CARGO_BIN_EXE_moq-ingest"))
			.args(["--check-config", "--config"])
			.arg(&path)
			.output()
			.unwrap();
		assert_eq!(result.status.success(), error.is_none(), "{result:?}");
		if let Some(reason) = error {
			let message = String::from_utf8_lossy(&result.stderr);
			assert!(
				message.contains("routes[0].targets[0]") && message.contains(reason),
				"{message}"
			);
		}
	}
	std::fs::remove_file(path).unwrap();
}
