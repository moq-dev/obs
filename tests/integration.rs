use std::collections::VecDeque;
use std::net::SocketAddr;
use std::sync::Arc;
use std::time::Duration;

use axum::routing::post;
use axum::{Json, Router as AxumRouter};
use bytes::Bytes;
use kodecs_rtmp::amf0::Amf0Value;
use kodecs_rtmp::handshake::{Handshake, HandshakeProcessResult, PeerType};
use kodecs_rtmp::sessions::{
    ClientSession, ClientSessionConfig, ClientSessionEvent, ClientSessionResult, PublishMode,
};
use kodecs_rtmp::time::RtmpTimestamp;
use moq_rtmp::{Message, MessageKind, Request, Server};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Mutex, mpsc};
use url::Url;

use moq_ingest::config::{
    Config, FailoverConfig, MoqConfig, StaticRoute, StaticTarget, WebhookConfig,
};
use moq_ingest::router::{RouteDecision, RouteRequest};
use moq_ingest::target::{Destination, TargetRole, TargetSpec};

/// Minimal valid AVC sequence header (Baseline SPS/PPS) + IDR keyframe + inter frame + AAC seq header.
fn avc_seq_header() -> Bytes {
    // FLV AVC sequence header: keyframe(1)|AVC(7)=0x17, packet_type=0, cts=0, minimal avcC
    let mut v = vec![0x17, 0x00, 0x00, 0x00, 0x00];
    v.extend_from_slice(&[
        0x01, 0x42, 0xc0, 0x1f, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x42, 0xc0, 0x1f, 0x01, 0x00, 0x02,
        0x68, 0xce,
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
    session: ClientSession,
    start: tokio::time::Instant,
}

impl TestEncoder {
    async fn connect_and_publish(
        addr: SocketAddr,
        app: &str,
        stream_key: &str,
    ) -> anyhow::Result<Self> {
        let mut stream = TcpStream::connect(addr).await?;
        let mut handshake = Handshake::new(PeerType::Client);
        stream
            .write_all(&handshake.generate_outbound_p0_and_p1())
            .await?;

        let mut buf = [0u8; 4096];
        let remaining = loop {
            let n = stream.read(&mut buf).await?;
            anyhow::ensure!(n > 0, "server closed during handshake");
            match handshake
                .process_bytes(&buf[..n])
                .map_err(|e| anyhow::anyhow!("{e:?}"))?
            {
                HandshakeProcessResult::InProgress { response_bytes } => {
                    if !response_bytes.is_empty() {
                        stream.write_all(&response_bytes).await?;
                    }
                }
                HandshakeProcessResult::Completed {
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
        let mut work: VecDeque<ClientSessionResult> = VecDeque::new();
        if !remaining.is_empty() {
            work.extend(
                session
                    .handle_input(&remaining, start.elapsed())
                    .map_err(|e| anyhow::anyhow!("{e:?}"))?,
            );
        }
        work.push_back(
            session
                .request_connection(app.to_string(), start.elapsed())
                .map_err(|e| anyhow::anyhow!("{e:?}"))?,
        );

        let mut connected = false;
        let mut published = false;
        while !published {
            while let Some(res) = work.pop_front() {
                match res {
                    ClientSessionResult::OutboundResponse(pkt) => {
                        stream.write_all(&pkt.bytes).await?;
                    }
                    ClientSessionResult::RaisedEvent(
                        ClientSessionEvent::ConnectionRequestAccepted { .. },
                    ) => {
                        if !connected {
                            connected = true;
                            work.push_back(
                                session
                                    .request_publishing(
                                        stream_key.to_string(),
                                        PublishMode::Live,
                                        start.elapsed(),
                                    )
                                    .map_err(|e| anyhow::anyhow!("{e:?}"))?,
                            );
                        }
                    }
                    ClientSessionResult::RaisedEvent(
                        ClientSessionEvent::PublishRequestAccepted,
                    ) => {
                        published = true;
                        break;
                    }
                    ClientSessionResult::RaisedEvent(
                        ClientSessionEvent::PublishRequestRejected { code, description },
                    ) => {
                        anyhow::bail!("publish rejected: {code}: {description}");
                    }
                    ClientSessionResult::RaisedEvent(
                        ClientSessionEvent::UnhandleableOnStatusCode { code, error },
                    ) if error || code.contains("Denied") || code.contains("Failed") => {
                        anyhow::bail!("publish denied: {code}");
                    }
                    _ => {}
                }
            }
            if published {
                break;
            }
            let n = stream.read(&mut buf).await?;
            anyhow::ensure!(n > 0, "server closed before publish accepted");
            work.extend(
                session
                    .handle_input(&buf[..n], start.elapsed())
                    .map_err(|e| anyhow::anyhow!("{e:?}"))?,
            );
        }

        Ok(Self {
            stream,
            session,
            start,
        })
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
        let results = self
            .session
            .stop_publishing(self.start.elapsed())
            .map_err(|e| anyhow::anyhow!("{e:?}"))?;
        for res in results {
            if let ClientSessionResult::OutboundResponse(pkt) = res {
                self.stream.write_all(&pkt.bytes).await?;
            }
        }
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
async fn spawn_moq_receiver() -> (
    Url,
    moq_net::origin::Consumer,
    tokio::sync::watch::Sender<bool>,
) {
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

#[tokio::test]
async fn active_active_splits_rtmp_to_moq_and_rtmp_with_failure_isolation() {
    let (rtmp_dst_addr, mut rtmp_rx) = spawn_rtmp_receiver().await;
    let (moq_url, moq_consumer, moq_handle) = spawn_moq_receiver().await;

    let mut cfg = Config::default();
    cfg.rtmp.bind = "127.0.0.1:0".parse().unwrap();
    cfg.admin.bind = "127.0.0.1:0".parse().unwrap();
    cfg.moq = MoqConfig {
        tls_disable_verify: true,
    };
    cfg.routes = vec![StaticRoute {
        app: Some("live".into()),
        stream_key: Some("*".into()),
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
    };
    cfg.failover = FailoverConfig {
        dial_timeout_ms: 250,
        write_timeout_ms: 2_000,
        failover_after_ms: 200,
        reconnect_min_ms: 500,
        reconnect_max_ms: 1_000,
        target_queue_capacity: 256,
    };
    cfg.routes = vec![StaticRoute {
        app: Some("live".into()),
        stream_key: Some("*".into()),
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
    assert_eq!(
        received[0].kind,
        MessageKind::Data,
        "cached onMetaData first"
    );
    assert_eq!(
        received[1].data,
        avc_seq_header(),
        "cached AVC sequence header second"
    );
    assert_eq!(
        received[2].data,
        aac_seq_header(),
        "cached AAC sequence header third"
    );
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
    let (moq_url, _moq_consumer, _moq_handle) = spawn_moq_receiver().await;

    // Mock customer routing webhook: allows `good_key` (MoQ active + RTMP standby), denies others.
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
                                url: Url::parse(&format!(
                                    "rtmp://{rtmp_dst_addr}/app/secret_backup_key"
                                ))
                                .unwrap(),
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
    assert!(
        !body.contains("secret_backup_key"),
        "stream key must be redacted"
    );
    assert!(
        rtmp_rx.try_recv().is_err(),
        "standby RTMP must stay dormant before break-glass"
    );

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

    // Stream keyframes while break-glass hot-attaches RTMP without dropping the encoder!
    let mut received = Vec::new();
    let mut ts = 66u32;
    let deadline = tokio::time::Instant::now() + Duration::from_secs(5);
    while tokio::time::Instant::now() < deadline && received.len() < 3 {
        enc.send(&Message::new(MessageKind::Video, avc_keyframe(7), ts))
            .await
            .unwrap();
        ts += 33;
        tokio::time::sleep(Duration::from_millis(60)).await;
        while let Ok((key, msg)) = rtmp_rx.try_recv() {
            assert_eq!(key, "secret_backup_key");
            received.push(msg);
        }
    }
    assert!(
        received.len() >= 3,
        "break-glass should hot-attach standby RTMP target"
    );
    assert_eq!(received[0].kind, MessageKind::Data);
    assert_eq!(received[1].data, avc_seq_header());
    assert_eq!(received[2].data, avc_keyframe(7));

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
