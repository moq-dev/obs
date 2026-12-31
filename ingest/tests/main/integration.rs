use std::net::SocketAddr;
use std::process::Command;
use std::sync::Arc;
use std::time::Duration;

use axum::http::StatusCode;
use axum::routing::{get, post};
use axum::{Json, Router as AxumRouter};
use bytes::Bytes;
use moq_rtmp::{Client, Connect, Forward, Message, MessageKind, Request, Server};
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

// AMF0: "@setDataFrame", "onMetaData", { width: 1920.0 }.
fn on_metadata_bytes() -> Bytes {
	Bytes::from_static(
		b"\x02\0\x0d@setDataFrame\x02\0\x0aonMetaData\
		  \x03\0\x05width\x00\x40\x9e\0\0\0\0\0\0\
		  \0\0\x09",
	)
}

// AMF0: "onCaptionInfo", { type: "708" }.
fn on_caption_bytes() -> Bytes {
	Bytes::from_static(b"\x02\0\x0donCaptionInfo\x03\0\x04type\x02\0\x03708\0\0\x09")
}

async fn publish(addr: SocketAddr, app: &str, stream_key: &str) -> anyhow::Result<Forward> {
	let url = Url::parse(&format!("rtmp://{addr}/{app}"))?;
	let client = Client::connect(Connect::new(url)).await?;
	Ok(client.forward(stream_key).await?)
}

async fn send(encoder: &mut Forward, msg: &Message) {
	encoder.send(msg).await.unwrap();
	encoder.flush().await.unwrap();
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
				group: Some("moq".into()),
				role: TargetRole::Active,
				kind: "moq".into(),
				url: moq_url.to_string(),
				broadcast: Some("live/active-active".into()),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp-backup".into(),
				group: Some("rtmp".into()),
				role: TargetRole::Active,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_dst_addr}/app/{{stream_key}}?priority=1"),
				broadcast: None,
				stream_key: None,
			},
		],
	}];

	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = publish(ingest.rtmp_addr, "live", "chan42").await.unwrap();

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
		send(&mut enc, msg).await;
	}

	// Verify MoQ relay received the broadcast announcement converted locally from RTMP -> MoQ.
	let ann = tokio::time::timeout(Duration::from_secs(5), announced.next())
		.await
		.expect("MoQ announce timed out")
		.expect("announced stream ended");
	let moq_net::announce::Event::Present(ann) = ann else {
		panic!("expected Present announce, got {ann:?}");
	};
	assert_eq!(ann.prefix.as_str(), "live/active-active");

	let (_video_track, mut video) = media(&moq_consumer, "live/active-active", false).await;
	assert_frame(&mut video, 33, &avc_keyframe(1)[5..]).await;
	let (_audio_track, mut audio) = media(&moq_consumer, "live/active-active", true).await;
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
	send(&mut enc, &extra).await;
	let (_, msg) = tokio::time::timeout(Duration::from_secs(5), rtmp_rx.recv())
		.await
		.expect("RTMP leg should survive MoQ outage")
		.unwrap();
	assert_eq!(msg, extra);

	enc.finish().await.unwrap();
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
			group: Some("moq".into()),
			role: TargetRole::Active,
			kind: "moq".into(),
			url: url.to_string(),
			broadcast: Some("zero.hang".into()),
			stream_key: None,
		}],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = publish(ingest.rtmp_addr, "live", "zero").await.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(1), 0),
	] {
		send(&mut enc, &msg).await;
	}

	let (_track, mut video) = media(&consumer, "zero.hang", false).await;
	assert_frame(&mut video, 0, &avc_keyframe(1)[5..]).await;
	enc.finish().await.unwrap();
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
				group: Some("moq".into()),
				role: TargetRole::Active,
				kind: "moq".into(),
				url: format!("https://127.0.0.1:{dead_port}"),
				broadcast: Some("live/failover".into()),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp-standby".into(),
				group: Some("rtmp".into()),
				role: TargetRole::Standby,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_dst_addr}/app/{{stream_key}}"),
				broadcast: None,
				stream_key: None,
			},
		],
	}];

	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = publish(ingest.rtmp_addr, "live", "auto1").await.unwrap();

	// Send initial headers once at stream start (before standby is active!).
	send(&mut enc, &Message::new(MessageKind::Data, on_metadata_bytes(), 0)).await;
	send(&mut enc, &Message::new(MessageKind::Video, avc_seq_header(), 0)).await;
	send(&mut enc, &Message::new(MessageKind::Audio, aac_seq_header(), 0)).await;

	// Keep streaming inter frames and keyframes; standby should auto-promote after ~200-450ms
	// and receive cached metadata + video seq + audio seq + keyframe cleanly!
	let mut ts = 33u32;
	let mut received = Vec::new();
	let deadline = tokio::time::Instant::now() + Duration::from_secs(6);
	while tokio::time::Instant::now() < deadline && received.len() < 4 {
		send(&mut enc, &Message::new(MessageKind::Video, avc_interframe(1), ts)).await;
		ts += 33;
		send(&mut enc, &Message::new(MessageKind::Video, avc_keyframe(9), ts)).await;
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

	enc.finish().await.unwrap();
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
							group: Some("moq".into()),
							role: TargetRole::Active,
							destination: Destination::Moq {
								url: moq_url,
								broadcast: "live/broadcaster-1".into(),
							},
						},
						TargetSpec {
							id: "rtmp".into(),
							group: Some("rtmp".into()),
							role: TargetRole::Standby,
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
	assert!(publish(ingest.rtmp_addr, "live", "bad_key").await.is_err());

	// Authorized stream key connects and streams to MoQ while RTMP stays dormant.
	let mut enc = publish(ingest.rtmp_addr, "live", "good_key").await.unwrap();
	send(&mut enc, &Message::new(MessageKind::Data, on_metadata_bytes(), 0)).await;
	send(&mut enc, &Message::new(MessageKind::Video, avc_seq_header(), 0)).await;
	send(&mut enc, &Message::new(MessageKind::Video, avc_keyframe(1), 33)).await;

	let http = reqwest::Client::new();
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
	send(&mut enc, &Message::new(MessageKind::Video, avc_interframe(6), 66)).await;
	assert_frame(&mut video, 66, &avc_interframe(6)[5..]).await;
	send(&mut enc, &Message::new(MessageKind::Video, avc_keyframe(7), 99)).await;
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
	send(&mut enc, &delta).await;
	loop {
		let (_, msg) = timeout(IO_WAIT, rtmp_rx.recv()).await.unwrap().unwrap();
		if msg.timestamp > 99 {
			assert_eq!(msg, delta);
			break;
		}
	}
	send(&mut enc, &Message::new(MessageKind::Video, avc_keyframe(9), 165)).await;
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

	enc.finish().await.unwrap();
	webhook_task.abort();
	ingest.shutdown().await;
}

#[tokio::test]
async fn admin_payload_validation_does_not_mutate_break_glass_or_streams() {
	let mut config = Config::default();
	config.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	config.admin.bind = "127.0.0.1:0".parse().unwrap();
	let ingest = moq_ingest::start(config).await.unwrap();
	let http = reqwest::Client::new();
	let base = format!("http://{}", ingest.admin_addr);
	let check = async |response: reqwest::Response, status, hint: &str| {
		assert_eq!(response.status(), status);
		assert_eq!(response.headers()["content-type"], "application/json");
		let body: serde_json::Value = response.json().await.unwrap();
		assert_eq!(body.as_object().unwrap().len(), 1);
		assert!(body["error"].as_str().unwrap().contains(hint), "{body}");
		assert!(!body.to_string().contains("SECRET"));
	};
	let put = || http.put(format!("{base}/v1/streams/missing/targets"));
	let post = || http.post(format!("{base}/v1/break-glass"));
	for req in [put(), post()] {
		let syntax = req
			.try_clone()
			.unwrap()
			.header("content-type", "application/json")
			.body(r#"{"SECRET":"#);
		check(syntax.send().await.unwrap(), StatusCode::BAD_REQUEST, "JSON").await;
		check(
			req.body("SECRET").send().await.unwrap(),
			StatusCode::UNSUPPORTED_MEDIA_TYPE,
			"application/json",
		)
		.await;
	}
	for (req, hint) in [
		(
			put().json(
				&serde_json::json!({"targets":[{"id":"x","kind":"rtmp","role":"SECRET","url":"rtmp://host/app/key"}]}),
			),
			"role",
		),
		(
			put().json(
				&serde_json::json!({"targets":[{"id":"x","kind":"moq","stream_key":"SECRET","url":"https://host"}]}),
			),
			"rtmp",
		),
		(
			post().json(&serde_json::json!({"disabled_groups":"SECRET"})),
			"disabled_groups",
		),
		(post().json(&serde_json::json!({"reason":["SECRET"]})), "reason"),
		(post().json(&serde_json::json!({"SECRET":true})), "unknown"),
	] {
		check(req.send().await.unwrap(), StatusCode::UNPROCESSABLE_ENTITY, hint).await;
	}
	let invalid = put().json(&serde_json::json!({"targets":[{"id":"x","kind":"rtmp","url":"SECRET://host/app/key"}]}));
	check(invalid.send().await.unwrap(), StatusCode::BAD_REQUEST, "RTMP").await;
	check(
		post()
			.json(&serde_json::json!({"reason":"SECRET"}))
			.send()
			.await
			.unwrap(),
		StatusCode::BAD_REQUEST,
		"groups",
	)
	.await;

	let response = http
		.post(format!("{base}/v1/break-glass"))
		.json(&serde_json::json!({"disabled_groups": ["moq"]}))
		.send()
		.await
		.unwrap();
	assert_eq!(response.status(), StatusCode::OK);

	for body in [
		serde_json::json!({}),
		serde_json::json!({"disabled_groups": [" "]}),
		serde_json::json!({"disabled_groups": ["moq"], "promoted_groups": ["moq"]}),
	] {
		let response = http
			.post(format!("{base}/v1/break-glass"))
			.json(&body)
			.send()
			.await
			.unwrap();
		assert_eq!(response.status(), StatusCode::BAD_REQUEST);
	}
	let response = http
		.post(format!("{base}/v1/break-glass"))
		.json(&serde_json::json!({"disabled_groups": ["rtmp"], "updated_at": 1}))
		.send()
		.await
		.unwrap();
	assert_eq!(response.status(), StatusCode::UNPROCESSABLE_ENTITY);
	let state: serde_json::Value = http
		.get(format!("{base}/v1/break-glass"))
		.send()
		.await
		.unwrap()
		.json()
		.await
		.unwrap();
	assert_eq!(state["disabled_groups"], serde_json::json!(["moq"]));

	for (body, expected) in [
		(serde_json::json!({"targets": []}), StatusCode::BAD_REQUEST),
		(
			serde_json::json!({"targets": [{"id": "x", "kind": "moq", "url": "https://relay", "stream_key": ""}]}),
			StatusCode::UNPROCESSABLE_ENTITY,
		),
		(
			serde_json::json!({"targets": [{"id": "x", "kind": "rtmp", "url": "rtmp://host/app/key", "broadcast": ""}]}),
			StatusCode::UNPROCESSABLE_ENTITY,
		),
		(
			serde_json::json!({"targets": [{"id": "x", "kind": "rtmp", "url": "not a url"}]}),
			StatusCode::BAD_REQUEST,
		),
	] {
		let response = http
			.put(format!("{base}/v1/streams/missing/targets"))
			.json(&body)
			.send()
			.await
			.unwrap();
		assert_eq!(response.status(), expected);
	}
	ingest.shutdown().await;
}

#[tokio::test]
async fn routing_webhook_validation_is_strict_and_fails_closed() {
	let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let addr = listener.local_addr().unwrap();
	let app = AxumRouter::new().route(
		"/",
		post(|Json(request): Json<RouteRequest>| async move {
			let target = serde_json::json!({
				"id": "primary",
				"kind": "rtmp",
				"url": "rtmp://127.0.0.1:1/app/key"
			});
			let response = match request.stream_key.as_str() {
				"healthy" => serde_json::json!({
					"allow": true,
					"stream_id": "camera-1",
					"targets": [target, {"id": "backup", "role": "standby", "kind": "rtmp", "url": "rtmp://host/app/key"}]
				}),
				"bad-backup" => serde_json::json!({"allow":true, "targets":[target, {"id":"backup","role":"standby","kind":"rtmp","url":"rtmp://host/app"}]}),
				"empty" => serde_json::json!({"allow":true,"targets":[]}),
				"metadata" => serde_json::json!({"allow": true, "request_id": "opaque", "targets": [target]}),
				"deny" => serde_json::json!({
					"allow": false,
					"reason": "denied",
					"targets": [{"id": "bad", "kind": "rtmp", "url": "not a url?jwt=SECRET_TOKEN"}]
				}),
				_ => serde_json::json!({
					"allow": true,
					"targets": [{"id": "bad", "kind": "rtmp", "url": "not a URL?jwt=SECRET_TOKEN"}]
				}),
			};
			Json(response)
		}),
	);
	let webhook = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	let mut config = Config::default();
	config.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	config.admin.bind = config.rtmp.bind;
	config.webhook.route_url = Some(format!("http://{addr}/").parse().unwrap());
	config.webhook.fallback_to_static = true;
	config.routes = vec![StaticRoute {
		app: None,
		stream_key: "*".into(),
		targets: vec![StaticTarget {
			id: "fallback".into(),
			group: None,
			role: TargetRole::Active,
			kind: "rtmp".into(),
			url: "rtmp://host/app/key".into(),
			broadcast: None,
			stream_key: None,
		}],
	}];
	let ingest = moq_ingest::start(config).await.unwrap();

	let decision = ingest.router.resolve("live", "healthy", None, addr).await.unwrap();
	assert!(decision.allow);
	assert_eq!(decision.stream_id.as_deref(), Some("camera-1"));
	assert_eq!(decision.targets.len(), 2);
	let decision = ingest.router.resolve("live", "metadata", None, addr).await.unwrap();
	assert!(decision.allow);
	let decision = ingest.router.resolve("live", "deny", None, addr).await.unwrap();
	assert!(!decision.allow);
	assert_eq!(decision.reason.as_deref(), Some("denied"));
	assert!(decision.targets.is_empty());
	let error = ingest.router.resolve("live", "secret", None, addr).await.unwrap_err();
	assert!(!format!("{error:#}").contains("SECRET_TOKEN"));
	for key in ["secret", "empty", "bad-backup"] {
		let err = publish(ingest.rtmp_addr, "live", key)
			.await
			.err()
			.expect("malformed approval");
		assert!(
			err.to_string().ends_with("NetStream.Publish.Denied: routing error"),
			"{err}"
		);
	}

	ingest.shutdown().await;
	webhook.abort();
}

async fn rtmp_stream(addr: SocketAddr, failover: FailoverConfig) -> (moq_ingest::RunningServer, Forward, String) {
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
			group: Some("rtmp".into()),
			role: TargetRole::Active,
			kind: "rtmp".into(),
			url: format!("rtmp://{addr}/app/live?token=old"),
			broadcast: None,
			stream_key: None,
		}],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let enc = publish(ingest.rtmp_addr, "live", "cam").await.unwrap();
	let id = ingest.registry.list().await.pop().unwrap().id;
	(ingest, enc, id)
}

fn replacement(addr: SocketAddr, key: &str) -> TargetSpec {
	TargetSpec {
		id: "new".into(),
		group: Some("rtmp".into()),
		role: TargetRole::Active,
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
		send(&mut enc, &header).await;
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
		send(&mut enc, &audio).await;
		assert_eq!(
			new.next().await.unwrap(),
			Some(Message::new(MessageKind::Audio, aac_seq_header(), 41))
		);
		assert_eq!(new.next().await.unwrap(), Some(audio));
	})
	.await
	.unwrap();
	enc.finish().await.unwrap();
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
	send(&mut enc, &header).await;
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(header));
	let key = Message::new(MessageKind::Video, avc_keyframe(4), 100);
	send(&mut enc, &key).await;
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(key));
	for expected in [avc_seq_header(), avc_keyframe(4)] {
		let (_, msg) = timeout(IO_WAIT, ready_rx.recv()).await.unwrap().unwrap();
		assert_eq!(msg.data, expected);
	}
	// One primed replacement cannot retire the old publisher while the other is dialing.
	let delta = Message::new(MessageKind::Video, avc_interframe(5), 133);
	send(&mut enc, &delta).await;
	assert_eq!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap(), Some(delta));
	assert_eq!(ingest.registry.list().await[0].targets.len(), 3);
	tokio::time::pause();
	tokio::time::advance(Duration::from_millis(FailoverConfig::default().cutover_timeout_ms)).await;
	tokio::time::resume();
	assert!(timeout(IO_WAIT, old.next()).await.unwrap().unwrap().is_none());
	wait_targets(&ingest, |ts| ts.len() == 2 && ts.iter().all(|t| t.id != "old")).await;
	enc.finish().await.unwrap();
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
		send(&mut enc, &Message::new(MessageKind::Audio, aac_seq_header(), ts)).await;
	}
	wait_targets(&ingest, |ts| ts[0].messages_dropped > 0).await;
	enc.finish().await.unwrap();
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
	enc.finish().await.unwrap();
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
				group: Some("moq".into()),
				role: TargetRole::Active,
				kind: "moq".into(),
				url: moq_url.to_string(),
				broadcast: Some("live/slot".into()),
				stream_key: None,
			},
			StaticTarget {
				id: "rtmp".into(),
				group: Some("rtmp".into()),
				role: TargetRole::Active,
				kind: "rtmp".into(),
				url: format!("rtmp://{rtmp_addr}/app/{{stream_key}}"),
				broadcast: None,
				stream_key: None,
			},
		],
	}];
	let ingest = moq_ingest::start(cfg).await.unwrap();
	let mut enc = publish(ingest.rtmp_addr, "live", "cam").await.unwrap();
	let Request::Publish(remote) = timeout(IO_WAIT, rtmp.accept()).await.unwrap() else {
		panic!("expected publish")
	};
	let mut remote = remote.open().await.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(1), 33),
	] {
		send(&mut enc, &msg).await;
	}
	let mut following = moq_consumer.follow("live/slot", None).unwrap();
	let first = timeout(IO_WAIT, following.available()).await.unwrap().unwrap().unwrap();
	let (_track, mut video) = first_group(&first, false).await;
	assert_frame(&mut video, 33, &avc_keyframe(1)[5..]).await;

	enc.finish().await.unwrap();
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
	let mut enc = publish(ingest.rtmp_addr, "live", "cam").await.unwrap();
	for msg in [
		Message::new(MessageKind::Video, avc_seq_header(), 0),
		Message::new(MessageKind::Video, avc_keyframe(2), 66),
	] {
		send(&mut enc, &msg).await;
	}
	// The new publisher takes the path over from the lingering one.
	let next = timeout(IO_WAIT, following.available()).await.unwrap().unwrap().unwrap();
	let (_track, mut video) = first_group(&next, false).await;
	assert_frame(&mut video, 66, &avc_keyframe(2)[5..]).await;
	enc.finish().await.unwrap();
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
		tokio::join!(publish(ingest.rtmp_addr, "live", "cam"), reject(webhook), reject(rtmps))
	})
	.await
	.unwrap();
	encoder.unwrap().finish().await.unwrap();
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
			#[cfg(windows)]
			{
				// Winsock requires SystemRoot to load mswsock.dll (os error 10106).
				if let Some(system_root) = std::env::var_os("SystemRoot") {
					cmd.env("SystemRoot", system_root);
				}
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
			send(&mut enc, &Message::new(MessageKind::Video, data, ts as u32)).await;
		}
		wait_targets(&ingest, |ts| ts[0].messages_dropped == 1).await;
		let mut remote = publish.open().await.unwrap();
		for expected in [avc_seq_header(), avc_keyframe(1)] {
			assert_eq!(remote.next().await.unwrap().unwrap().data, expected);
		}
		send(&mut enc, &Message::new(MessageKind::Video, avc_interframe(3), 3)).await;
		send(&mut enc, &Message::new(MessageKind::Video, avc_keyframe(4), 4)).await;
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
		let _old = publish(ingest.rtmp_addr, "live", "a").await.unwrap();
		let Request::Publish(first) = upstream.accept().await else {
			panic!()
		};
		let mut first = first.open().await.unwrap();
		wait_targets(&ingest, |targets| {
			targets[0].state == moq_ingest::target::TargetState::Connected
		})
		.await;
		// Capture the replacement's local address before handing its socket to the RTMP client.
		let socket = TcpStream::connect(ingest.rtmp_addr).await.unwrap();
		let peer = socket.local_addr().unwrap();
		let url = Url::parse(&format!("rtmp://{}/live", ingest.rtmp_addr)).unwrap();
		let client = Client::with_stream(socket, &url).await.unwrap();
		let mut next = client.forward("b").await.unwrap();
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
		next.flush().await.unwrap();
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
		assert_eq!(streams["streams"][0]["peer"], peer.to_string());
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

fn with_standby(primary: SocketAddr, backup: SocketAddr) -> Vec<TargetSpec> {
	// Match rtmp_stream's URL representation exactly, so the update retains the original worker.
	let mut old = replacement(primary, "live?token=old");
	old.id = "old".into();
	old.destination = Destination::Rtmp {
		url: format!("rtmp://{primary}/app/live?token=old").parse().unwrap(),
		stream_key: None,
	};
	let mut standby = replacement(backup, "backup");
	standby.role = TargetRole::Standby;
	standby.group = Some("backup".into());
	vec![old, standby]
}

#[tokio::test]
async fn disabling_the_only_active_group_promotes_standby_until_restored() {
	use moq_ingest::router::BreakGlassState;
	use moq_ingest::target::TargetState::{Connected, Disabled, Standby};

	let (primary, mut media) = spawn_rtmp_receiver().await;
	let (backup, mut backup_media) = spawn_rtmp_receiver().await;
	let failover = FailoverConfig::default();
	let window = failover.failover_after();
	let (ingest, mut enc, id) = rtmp_stream(primary, failover).await;
	wait_targets(&ingest, |ts| ts[0].state == Connected).await;
	assert!(ingest.registry.update_targets(&id, with_standby(primary, backup)).await);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == Standby)).await;

	let mut policy = BreakGlassState::default();
	policy.disabled_groups.insert("rtmp".into());
	assert_eq!(ingest.registry.apply_break_glass(policy.clone()).await, 1);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == Disabled)).await;
	tokio::time::pause();
	tokio::time::advance(window).await;
	tokio::time::resume();
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "new" && t.state == Connected)).await;
	assert!(ingest.registry.list().await[0].failover_active);

	// A change to an unrelated group must leave the promoted worker forwarding.
	policy.disabled_groups.insert("unrelated".into());
	assert_eq!(ingest.registry.apply_break_glass(policy).await, 1);
	let audio = Message::new(MessageKind::Audio, Bytes::from_static(&[0xaf, 1, 1]), 10);
	send(&mut enc, &audio).await;
	assert_eq!(timeout(IO_WAIT, backup_media.recv()).await.unwrap().unwrap().1, audio);
	assert!(ingest.registry.list().await[0].failover_active);
	assert_eq!(
		ingest
			.metrics
			.failovers_total
			.load(std::sync::atomic::Ordering::Relaxed),
		1
	);

	assert_eq!(ingest.registry.apply_break_glass(BreakGlassState::default()).await, 1);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "old" && t.state == Connected)).await;
	assert!(!ingest.registry.list().await[0].failover_active);
	send(&mut enc, &audio).await;
	assert_eq!(timeout(IO_WAIT, media.recv()).await.unwrap().unwrap().1, audio);
	wait_targets(&ingest, |ts| {
		ts.len() == 2 && ts.iter().any(|t| t.id == "new" && t.state == Standby)
	})
	.await;
	enc.finish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn repeated_short_connections_eventually_promote_standby() {
	use moq_ingest::target::TargetState::{Connected, Reconnecting, Standby};

	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let (backup, _rx) = spawn_rtmp_receiver().await;
	let failover = FailoverConfig::default();
	let window = failover.failover_after();
	let min = failover.reconnect_min();
	let (ingest, _enc, id) = rtmp_stream(addr, failover).await;

	// With default backoff the first three delays (0.5, 1, 2 s) including
	// jitter fit inside the 3 s window. Even the shortest fourth delay exceeds it.
	for attempt in 0..4 {
		let Request::Publish(publish) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
			panic!()
		};
		let live = publish.open().await.unwrap();
		wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "old" && t.state == Connected)).await;
		if attempt == 0 {
			assert!(ingest.registry.update_targets(&id, with_standby(addr, backup)).await);
			wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == Standby)).await;
		}
		assert!(!ingest.registry.list().await[0].failover_active);
		drop(live);
		wait_targets(&ingest, |ts| {
			ts.iter().any(|t| t.id == "old" && t.state == Reconnecting)
		})
		.await;

		let delay = min * (1 << attempt);
		tokio::time::pause();
		tokio::time::advance(window.min(delay + delay / 7 + Duration::from_millis(1))).await;
		tokio::time::resume();
	}
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "new" && t.state == Connected)).await;
	// Without escalation, the worker would already be dialing the unacknowledged fifth publish.
	let view = ingest.registry.list().await.pop().unwrap();
	assert!(view.failover_active);
	assert!(
		view.targets
			.iter()
			.any(|t| t.id == "old" && t.state == Reconnecting && t.reconnects == 4)
	);
	ingest.shutdown().await;
}

#[tokio::test]
async fn a_new_stream_with_no_enabled_primary_arms_failover() {
	use moq_ingest::router::BreakGlassState;
	use moq_ingest::target::TargetState::{Connected, Disabled};

	let (addr, _rx) = spawn_rtmp_receiver().await;
	let config: Config = toml::from_str(&format!(
		r#"
		[rtmp]
		bind = "127.0.0.1:0"
		[admin]
		bind = "127.0.0.1:0"
		[failover]
		failover_after_ms = 0
		[[routes]]
		stream_key = "*"
		targets = [
			{{id="main", group="main", kind="rtmp", url="rtmp://{addr}/app/main"}},
			{{id="backup", role="standby", kind="rtmp", url="rtmp://{addr}/app/backup"}},
		]
	"#
	))
	.unwrap();
	let ingest = moq_ingest::start(config).await.unwrap();
	let mut policy = BreakGlassState::default();
	policy.disabled_groups.insert("main".into());
	ingest.router.set_break_glass(policy).await;
	let _enc = publish(ingest.rtmp_addr, "live", "cam").await.unwrap();
	wait_targets(&ingest, |ts| {
		ts.iter().any(|t| t.id == "main" && t.state == Disabled)
			&& ts.iter().any(|t| t.id == "backup" && t.state == Connected)
	})
	.await;
	assert!(ingest.registry.list().await[0].failover_active);
	ingest.shutdown().await;
}

#[tokio::test]
async fn adding_standby_while_primary_is_in_backoff_arms_failover() {
	use moq_ingest::target::TargetState::{Connected, Reconnecting, Standby};

	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let (backup, _rx) = spawn_rtmp_receiver().await;
	let mut failover = FailoverConfig::default();
	failover.reconnect_min_ms = failover.reconnect_max_ms;
	let window = failover.failover_after();
	let (ingest, _enc, id) = rtmp_stream(addr, failover).await;
	let Request::Publish(publish) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
		panic!()
	};
	publish.reject("busy").await.unwrap();
	wait_targets(&ingest, |ts| ts[0].state == Reconnecting).await;
	assert!(ingest.registry.update_targets(&id, with_standby(addr, backup)).await);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == Standby)).await;
	tokio::time::pause();
	tokio::time::advance(window).await;
	tokio::time::resume();
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.id == "new" && t.state == Connected)).await;
	let view = ingest.registry.list().await.pop().unwrap();
	assert!(view.failover_active);
	assert!(
		view.targets
			.iter()
			.any(|t| t.id == "old" && t.state == Reconnecting && t.reconnects == 1)
	);
	ingest.shutdown().await;
}

#[tokio::test]
async fn explicit_publish_denial_stops_retries_and_promotes_standby() {
	use moq_ingest::target::TargetState;
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let failover = FailoverConfig::default();
	let window = failover.failover_after();
	let (ingest, _enc, id) = rtmp_stream(addr, failover).await;
	let Request::Publish(primary) = timeout(IO_WAIT, server.accept()).await.unwrap() else {
		panic!()
	};
	let (backup, _) = spawn_rtmp_receiver().await;
	let targets = with_standby(addr, backup);
	assert!(ingest.registry.update_targets(&id, targets.clone()).await);
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == TargetState::Standby)).await;
	primary.reject("unauthorized").await.unwrap();
	wait_targets(&ingest, |ts| ts.iter().any(|t| t.state == TargetState::Failed)).await;
	tokio::time::pause();
	tokio::time::advance(window).await;
	tokio::time::resume();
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
					targets: vec![TargetSpec {
						id: "auth-only".into(),
						group: None,
						role: TargetRole::Standby,
						destination: Destination::Rtmp {
							url: "rtmp://127.0.0.1:1/app/key".parse().unwrap(),
							stream_key: None,
						},
					}],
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
		publish(ingest.rtmp_addr, "a", "key"),
		publish(ingest.rtmp_addr, "b", "key")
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

#[tokio::test]
async fn webhook_redirects_neither_authorize_nor_forward_requests() {
	use axum::http::header::LOCATION;
	use std::sync::atomic::{AtomicUsize, Ordering};

	for status in [StatusCode::TEMPORARY_REDIRECT, StatusCode::PERMANENT_REDIRECT] {
		let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
		let addr = listener.local_addr().unwrap();
		let hits = Arc::new(AtomicUsize::new(0));
		let redirected = hits.clone();
		// A valid allow body catches clients that disable redirects but still parse 3xx.
		let app = AxumRouter::new()
			.route(
				"/",
				post(move || async move { (status, [(LOCATION, "/other")], Json(serde_json::json!({"allow":true}))) }),
			)
			.route(
				"/other",
				post(move || async move {
					redirected.fetch_add(1, Ordering::Relaxed);
					Json(serde_json::json!({"allow":true}))
				}),
			);
		let server = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
		let mut config = Config::default();
		config.rtmp.bind = "127.0.0.1:0".parse().unwrap();
		config.admin.bind = config.rtmp.bind;
		config.webhook.route_url = Some(format!("http://{addr}/").parse().unwrap());
		config.webhook.event_url = config.webhook.route_url.clone();
		config.webhook.bearer_token = Some("test".into());
		let ingest = moq_ingest::start(config).await.unwrap();
		let metrics = ingest.metrics.clone();
		let decision = ingest.router.resolve("live", "key", None, addr).await.unwrap();
		assert!(!decision.allow);
		assert_eq!(decision.reason.as_deref(), Some("routing service unavailable"));
		ingest.router.clear_break_glass().await;
		ingest.shutdown().await;
		assert_eq!(metrics.webhook_errors_total.load(Ordering::Relaxed), 1);
		assert_eq!(hits.load(Ordering::Relaxed), 0);
		server.abort();
	}
}

#[tokio::test]
async fn webhook_denials_override_static_fallback_but_failures_use_it() {
	for (status, fallback) in [
		(StatusCode::UNAUTHORIZED, false),
		(StatusCode::FORBIDDEN, false),
		(StatusCode::TEMPORARY_REDIRECT, true),
		(StatusCode::NOT_FOUND, true),
		(StatusCode::INTERNAL_SERVER_ERROR, true),
	] {
		let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
		let addr = listener.local_addr().unwrap();
		// A non-2xx body must never authorize the publish.
		let app = AxumRouter::new().route(
			"/",
			post(move || async move { (status, Json(serde_json::json!({"allow":true}))) }),
		);
		let server = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
		let mut config: Config = toml::from_str(
			"[[routes]]\nstream_key = '*'\ntargets = [{id='relay', kind='moq', url='https://relay/live'}]",
		)
		.unwrap();
		config.rtmp.bind = "127.0.0.1:0".parse().unwrap();
		config.admin.bind = config.rtmp.bind;
		config.webhook.route_url = Some(format!("http://{addr}/").parse().unwrap());
		config.webhook.fallback_to_static = true;
		let ingest = moq_ingest::start(config).await.unwrap();
		let decision = ingest.router.resolve("live", "key", None, addr).await.unwrap();
		assert_eq!(decision.allow, fallback, "HTTP {status}");
		if fallback {
			assert_eq!(decision.targets[0].id, "relay");
		} else {
			assert_eq!(decision.reason.as_deref(), Some("unauthorized"));
			assert!(decision.targets.is_empty());
			let err = publish(ingest.rtmp_addr, "live", "key")
				.await
				.err()
				.expect("publish denied");
			assert!(
				err.to_string().ends_with("NetStream.Publish.Denied: unauthorized"),
				"{err}"
			);
		}
		ingest.shutdown().await;
		server.abort();
	}
}

/// OBS sends individual Enhanced-RTMP OneTrack tags with interleaved keyframes.
#[tokio::test]
async fn multitrack_standby_replays_each_header_and_publishes_both_keyframes() {
	let (url, origin, _stop) = spawn_moq_receiver().await;
	let (backup, mut received) = spawn_rtmp_receiver().await;
	let cfg: Config = toml::from_str(&format!(
		r#"
		rtmp.bind = "127.0.0.1:0"
		admin.bind = "127.0.0.1:0"
		moq.tls_disable_verify = true
		[[routes]]
		app = "live"
		stream_key = "channel"
		[[routes.targets]]
		id = "moq"
		kind = "moq"
		url = "{url}"
		broadcast = "channel.hang"
		[[routes.targets]]
		id = "backup"
		kind = "rtmp"
		role = "standby"
		url = "rtmp://{backup}/live"
		stream_key = "{{stream_key}}"
	"#
	))
	.unwrap();
	let ingest = moq_ingest::start(cfg).await.unwrap();
	assert!(ingest.multitrack_addr.is_none());
	let mut encoder = publish(ingest.rtmp_addr, "live", "channel?clientConfigId=test-id")
		.await
		.unwrap();

	let video = |track, packet, payload: &[u8], timestamp| {
		let data = [&[0x96, packet][..], b"avc1", &[track], payload].concat();
		Message::new(MessageKind::Video, data.into(), timestamp)
	};
	let headers = [
		video(0, 0, &avc_seq_header()[5..], 0),
		video(1, 0, &avc_seq_header()[5..], 0),
		Message::new(MessageKind::Audio, aac_seq_header(), 0),
	];
	for msg in &headers {
		send(&mut encoder, msg).await;
	}
	// Wait until all three have passed the standby, then promote it without sending them again.
	wait_targets(&ingest, |targets| {
		targets.iter().any(|t| t.id == "moq" && t.messages_forwarded == 3)
	})
	.await;
	let policy = moq_ingest::router::BreakGlassState {
		promoted_groups: ["rtmp".into()].into(),
		..Default::default()
	};
	assert_eq!(ingest.registry.apply_break_glass(policy).await, 1);
	wait_targets(&ingest, |targets| {
		targets
			.iter()
			.any(|t| t.id == "backup" && t.state == moq_ingest::target::TargetState::Connected)
	})
	.await;

	// CodedFrames includes a 3-byte composition time. Either track can arrive first.
	let frames = [
		video(1, 1, &avc_keyframe(2)[2..], 2000),
		video(0, 1, &avc_keyframe(1)[2..], 2000),
		Message::new(MessageKind::Audio, Bytes::from_static(&[0xaf, 1, 0xde, 0xad]), 2000),
	];
	let orphan = Message::new(
		MessageKind::Video,
		[&[0xa6, 1][..], b"avc1", &[0], &avc_interframe(3)[2..]].concat().into(),
		2000,
	);
	send(&mut encoder, &frames[0]).await;
	send(&mut encoder, &orphan).await;
	for msg in &frames[1..] {
		send(&mut encoder, msg).await;
	}
	for mut expected in headers.into_iter().chain(frames) {
		expected.timestamp = 2000;
		let (key, message) = timeout(IO_WAIT, received.recv()).await.unwrap().unwrap();
		assert_eq!(key, "channel");
		assert_eq!(message, expected);
	}

	timeout(IO_WAIT, async {
		let broadcast = origin
			.follow("channel.hang", None)
			.unwrap()
			.available()
			.await
			.unwrap()
			.unwrap();
		let mut catalogs = hang::Catalog::<()>::subscribe(&broadcast).await.unwrap();
		loop {
			let catalog = catalogs.next().await.unwrap().unwrap().value;
			if catalog.video.renditions.len() != 2 || catalog.audio.renditions.len() != 1 {
				continue;
			}
			let mut payloads = Vec::new();
			for name in catalog.video.renditions.keys().chain(catalog.audio.renditions.keys()) {
				let mut track = broadcast.track(name).unwrap().subscribe(None).await.unwrap();
				let mut group = track.recv_group().await.unwrap().unwrap();
				let frame = group.read_frame().await.unwrap().unwrap();
				payloads.push(hang::container::Frame::decode(frame.payload).unwrap().payload.to_vec());
			}
			for payload in [&avc_keyframe(1)[5..], &avc_keyframe(2)[5..], &[0xde, 0xad]] {
				assert!(payloads.iter().any(|p| p == payload));
			}
			break;
		}
	})
	.await
	.expect("waiting for both MoQ renditions and AAC");
	ingest.shutdown().await;
}

#[tokio::test]
async fn multitrack_cutover_waits_for_both_cached_video_tracks() {
	let (old_addr, mut old) = spawn_rtmp_receiver().await;
	let (new_addr, mut new) = spawn_rtmp_receiver().await;
	let (ingest, mut enc, id) = rtmp_stream(old_addr, FailoverConfig::default()).await;
	let tag = |first, packet, track, timestamp, payload: &[u8]| {
		let data = [&[first, packet][..], b"avc1", &[track], payload].concat();
		Message::new(MessageKind::Video, data.into(), timestamp)
	};
	let headers = [0, 1].map(|track| tag(0x96, 0, track, 0, &avc_seq_header()[5..]));
	timeout(IO_WAIT, async {
		for header in &headers {
			send(&mut enc, header).await;
			assert_eq!(old.recv().await.unwrap().1, *header);
		}
		assert!(
			ingest
				.registry
				.update_targets(&id, vec![replacement(new_addr, "new")])
				.await
		);
		wait_targets(&ingest, |targets| {
			targets
				.iter()
				.any(|t| t.id == "new" && t.state == moq_ingest::target::TargetState::Connected)
		})
		.await;
		let first = tag(0x96, 1, 1, 100, &avc_keyframe(1)[2..]);
		send(&mut enc, &first).await;
		for mut header in headers {
			header.timestamp = 100;
			assert_eq!(new.recv().await.unwrap().1, header);
		}
		assert_eq!(new.recv().await.unwrap().1, first);
		assert_eq!(old.recv().await.unwrap().1, first);

		// Only the outgoing publisher should get track 0 deltas. Later delivered
		// packets serve as barriers so the negative assertion needs no timer.
		for ts in [110, 120] {
			let delta = tag(0xa6, 1, 0, ts, &avc_interframe(2)[2..]);
			send(&mut enc, &delta).await;
			assert_eq!(old.recv().await.unwrap().1, delta);
		}
		for msg in [
			tag(0x96, 4, 0, 130, b"metadata"),
			tag(0xa6, 1, 1, 140, &avc_interframe(3)[2..]),
			Message::new(MessageKind::Audio, aac_seq_header(), 150),
			tag(0x96, 0, 0, 160, &avc_seq_header()[5..]),
		] {
			send(&mut enc, &msg).await;
			assert_eq!(new.recv().await.unwrap().1, msg);
			assert_eq!(old.recv().await.unwrap().1, msg);
		}
		assert_eq!(ingest.registry.list().await[0].targets.len(), 2);
		let last = tag(0x96, 1, 0, 170, &avc_keyframe(4)[2..]);
		send(&mut enc, &last).await;
		assert_eq!(new.recv().await.unwrap().1, last);
		wait_targets(&ingest, |targets| targets.len() == 1 && targets[0].id == "new").await;
	})
	.await
	.unwrap();
	enc.finish().await.unwrap();
	ingest.shutdown().await;
}
