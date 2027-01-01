use super::*;
use crate::config::WebhookConfig;
use axum::Json;
use axum::routing::post;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use axum::Router as AxumRouter;

async fn pending_request(
	play: bool,
) -> (
	moq_rtmp::Request<impl RtmpStream + 'static>,
	std::pin::Pin<Box<impl Future<Output = moq_rtmp::Forward<impl RtmpStream>> + 'static>>,
) {
	// Let the client pipeline its handshake. A one-byte receive window
	// blocks either reply as soon as the client stops reading.
	let (send, input) = tokio::io::duplex(4096);
	let (output, receive) = tokio::io::duplex(1);
	let client = tokio::io::join(receive, send);
	let server = tokio::io::join(input, output);
	let url = "rtmp://localhost/live".parse().unwrap();
	let client = moq_rtmp::Client::with_stream(client, &url).await.unwrap();
	let mut request = Box::pin(async move {
		if play {
			let origin = moq_tokio::origin::spawn();
			let path = moq_net::Path::try_from("cam").unwrap();
			client.pull(moq_rtmp::Pull::new("key", &origin, path)).await.unwrap();
			panic!("unexpected playback");
		}
		client.forward("key").await.unwrap()
	});
	let peer = "127.0.0.1:1935".parse().unwrap();
	let pending = tokio::select! {
		req = moq_rtmp::Request::handshake(server, peer) => req.unwrap().unwrap(),
		_ = &mut request => panic!("client finished before reply"),
	};
	(pending, request)
}

#[tokio::test(start_paused = true)]
async fn admission_bounds_publish_and_play_before_spawning() {
	moq_tokio::crypto::install_default();
	let (_stop, shutdown_rx) = watch::channel(false);
	let runtime = Runtime {
		router: Router::new(vec![], Default::default(), reqwest::Client::new()),
		registry: StreamRegistry::new(2),
		moq_client: moq_tokio::connect::Config::default().init(Default::default()).unwrap(),
		rtmp_tls: Arc::new(moq_tokio::connect::Config::default().tls.build().unwrap()),
		failover: FailoverConfig::default(),
		metrics: Arc::default(),
		shutdown_rx,
		origin_pool: moq_net::cache::Pool::new(Default::default()),
	};
	let mut sessions = tokio::task::JoinSet::new();
	let mut clients = Vec::new();
	for play in [false, true, true, false] {
		let (request, client) = pending_request(play).await;
		clients.push(client);
		crate::spawn_request(&mut sessions, request, &runtime);
	}
	assert_eq!(sessions.len(), 2);
	sessions.join_all().await;
	// One denied publish and both over-capacity requests.
	assert_eq!(runtime.metrics.streams_rejected_total.load(Ordering::Relaxed), 3);
	let (request, _client) = pending_request(false).await;
	let mut sessions = tokio::task::JoinSet::new();
	crate::spawn_request(&mut sessions, request, &runtime);
	assert_eq!(sessions.len(), 1);
	sessions.join_all().await;
	runtime.moq_client.close().await;
}

fn lifecycle_session() -> (
	Session<MemorySessionDialer>,
	watch::Sender<bool>,
	mpsc::UnboundedReceiver<String>,
) {
	moq_tokio::crypto::install_default();
	let (stop, shutdown_rx) = watch::channel(false);
	let (dial, dials) = mpsc::unbounded_channel();
	let metrics = Arc::new(Metrics::default());
	// An unsupported URL scheme makes every queued event fail locally and
	// increments webhook_errors_total, without any DNS or network activity.
	let router = Router::configured(
		vec![],
		WebhookConfig {
			event_url: Some("test://events".parse().unwrap()),
			..Default::default()
		},
		reqwest::Client::new(),
		1,
		metrics.clone(),
	);
	(
		Session {
			router,
			registry: StreamRegistry::new(1),
			failover: FailoverConfig::default(),
			metrics,
			shutdown_rx,
			dial: Box::new(move |spec| {
				dial.send(spec.id.clone()).unwrap();
				Dialer::Memory(mpsc::unbounded_channel().0)
			}),
		},
		stop,
		dials,
	)
}

async fn poll_pending(future: impl Future) {
	tokio::select! {
		biased;
		_ = future => panic!("session finished unexpectedly"),
		_ = std::future::ready(()) => {}
	}
}

async fn publish_cam<S: RtmpStream>(
	publish: Publish<S>,
	session: Session<MemorySessionDialer>,
	targets: Vec<TargetSpec>,
) {
	let permit = session.registry.admit(&session.metrics).unwrap();
	run_authorized(publish, session, "cam".into(), targets, permit).await;
}

async fn cancel_open(shutdown: bool) {
	let (session, stop, dials) = lifecycle_session();
	let (registry, metrics, router) = (
		session.registry.clone(),
		session.metrics.clone(),
		session.router.clone(),
	);
	let (moq_rtmp::Request::Publish(publish), _client) = pending_request(false).await else {
		panic!()
	};
	let mut opening = std::pin::pin!(publish_cam(
		publish,
		session,
		vec![target("old", "key", TargetRole::Active)]
	));
	poll_pending(&mut opening).await;
	assert_eq!(registry.active_count().await, 1);
	let start = tokio::time::Instant::now();
	if shutdown {
		stop.send(true).unwrap();
		opening.await;
	} else {
		let (moq_rtmp::Request::Publish(next), _client) = pending_request(false).await else {
			panic!()
		};
		let (mut replacement, _stop, _dials) = lifecycle_session();
		replacement.registry = registry.clone();
		let mut takeover = std::pin::pin!(publish_cam(next, replacement, vec![]));
		poll_pending(&mut takeover).await;
		opening.await;
		assert_eq!(registry.active_count().await, 1);
		assert!(registry.terminate("cam").await);
		takeover.await;
	}
	assert_eq!(start.elapsed(), Duration::ZERO);
	assert_eq!(registry.active_count().await, 0);
	assert!(dials.is_empty());
	assert_eq!(metrics.streams_accepted_total.load(Ordering::Relaxed), 0);
	assert_eq!(metrics.streams_active.load(Ordering::Relaxed), 0);
	router.flush().await;
	assert_eq!(metrics.webhook_errors_total.load(Ordering::Relaxed), 0);
}

#[tokio::test(start_paused = true)]
async fn takeover_cancels_blocked_open_before_start() {
	cancel_open(false).await;
}

#[tokio::test(start_paused = true)]
async fn shutdown_cancels_blocked_open_before_start() {
	cancel_open(true).await;
}

#[tokio::test(start_paused = true)]
async fn opening_applies_updates_before_first_dial() {
	let (session, _stop, mut dials) = lifecycle_session();
	let registry = session.registry.clone();
	let (moq_rtmp::Request::Publish(publish), client) = pending_request(false).await else {
		panic!()
	};
	let mut opening = std::pin::pin!(publish_cam(
		publish,
		session,
		vec![target("old", "old", TargetRole::Active)]
	));
	poll_pending(&mut opening).await;
	assert!(
		registry
			.update_targets(
				"cam",
				vec![
					target("disabled", "key", TargetRole::Active),
					target("backup", "other", TargetRole::Standby)
				]
			)
			.await
	);
	poll_pending(&mut opening).await;
	assert_eq!(
		registry
			.apply_break_glass(BreakGlassState {
				disabled_groups: ["disabled".into()].into(),
				promoted_groups: ["backup".into()].into(),
				..Default::default()
			})
			.await,
		1
	);
	let control = async {
		let _encoder = client.await;
		assert_eq!(dials.recv().await.as_deref(), Some("backup"));
		assert!(registry.terminate("cam").await);
	};
	tokio::join!(opening, control);
	assert!(dials.is_empty());
}

#[tokio::test(start_paused = true)]
async fn takeover_deadline_rejects_without_bypassing_predecessor() {
	let (session, _stop, _dials) = lifecycle_session();
	let (mut replacement, _stop2, dials) = lifecycle_session();
	let registry = session.registry.clone();
	replacement.registry = registry.clone();
	let metrics = replacement.metrics.clone();
	let (moq_rtmp::Request::Publish(old), _client) = pending_request(false).await else {
		panic!()
	};
	let (moq_rtmp::Request::Publish(new), _next) = pending_request(false).await else {
		panic!()
	};
	let mut first = std::pin::pin!(publish_cam(old, session, vec![]));
	let mut second = std::pin::pin!(publish_cam(
		new,
		replacement,
		vec![target("out", "key", TargetRole::Active)]
	));
	poll_pending(&mut first).await;
	poll_pending(&mut second).await;
	// Withhold the predecessor's poll, even after its cancellation is queued.
	tokio::time::advance(Duration::from_secs(2)).await;
	poll_pending(&mut second).await;
	assert_eq!(metrics.streams_rejected_total.load(Ordering::Relaxed), 1);
	assert_eq!(registry.active_count().await, 1);
	first.await;
	second.await;
	assert!(dials.is_empty());
	assert_eq!(registry.active_count().await, 0);
}

#[tokio::test(start_paused = true)]
async fn static_reconnect_joins_another_ids_rtmp_drain() {
	static_reconnect(2, false).await;
	static_reconnect(1, false).await;
}

#[tokio::test(start_paused = true)]
async fn static_reconnect_restoring_a_disabled_key_joins_its_drain() {
	static_reconnect(1, true).await;
}

async fn static_reconnect(capacity: usize, disabled: bool) {
	moq_tokio::crypto::install_default();
	let config: crate::config::Config = toml::from_str(
		r#"
		[[routes]]
		stream_key = "*"
		targets = [{ id = "out", kind = "rtmp", url = "rtmp://example.org/live/key" }]
	"#,
	)
	.unwrap();
	let router = Router::new(config.routes, config.webhook, reqwest::Client::new());
	let registry = StreamRegistry::new(capacity);
	let (_stop, shutdown) = watch::channel(false);
	let (tx, mut rx) = mpsc::unbounded_channel();
	let previous = Arc::new(Mutex::new(None));
	let count = Arc::new(AtomicUsize::new(0));
	let session = || {
		memory_session(
			router.clone(),
			registry.clone(),
			shutdown.clone(),
			tx.clone(),
			previous.clone(),
			count.clone(),
		)
	};
	let mut first = session();
	first.failover.target_queue_capacity = 3;
	let metrics = first.metrics.clone();
	let (moq_rtmp::Request::Publish(publish), client) = pending_request(false).await else {
		panic!()
	};
	let permit = registry.admit(&metrics).unwrap();
	let mut first = std::pin::pin!(run_publish(publish, first, permit));
	let mut encoder = tokio::select! {
		_ = &mut first => panic!("first session ended"),
		encoder = client => encoder,
	};
	*previous.lock().unwrap() = Some(rx.recv().await.unwrap());
	let id = registry.list().await.pop().unwrap().id;
	for ts in 0..4 {
		encoder
			.send(&Message::new(MessageKind::Audio, vec![0xaf, 1, 0].into(), ts))
			.await
			.unwrap();
	}
	encoder.finish().await.unwrap();
	tokio::task::unconstrained(poll_pending(&mut first)).await;
	assert_eq!(metrics.streams_active.load(Ordering::Relaxed), 0);
	let start = tokio::time::Instant::now();
	let (moq_rtmp::Request::Publish(next), client) = pending_request(false).await else {
		panic!()
	};
	let permit = registry.admit(&metrics).unwrap();
	if disabled {
		router
			.set_break_glass(BreakGlassState {
				disabled_groups: ["rtmp".into()].into(),
				..Default::default()
			})
			.await;
	}
	let reconnect = run_publish(next, session(), permit);
	let control = async {
		let _encoder = client.await;
		if disabled {
			assert_eq!(registry.apply_break_glass(router.clear_break_glass().await).await, 1);
		}
		let _upstream = rx.recv().await.unwrap();
		let new = registry.list().await.pop().unwrap().id;
		assert_ne!(new, id);
		assert!(registry.terminate(&new).await);
	};
	tokio::join!(first, reconnect, control);
	assert_eq!(start.elapsed(), Duration::ZERO);
}

async fn drain_full_queues(reconnect: bool) {
	let (mut session, _stop, _dials) = lifecycle_session();
	let registry = session.registry.clone();
	let metrics = session.metrics.clone();
	let (rtmp_tx, mut rtmp_rx) = mpsc::unbounded_channel();
	let (moq_tx, mut moq_rx) = mpsc::unbounded_channel();
	session.dial = Box::new(move |spec| {
		Dialer::Memory(match spec.destination {
			Destination::Rtmp { .. } => rtmp_tx.clone(),
			Destination::Moq { .. } => moq_tx.clone(),
		})
	});
	session.failover.target_queue_capacity = 3;
	let rtmp = target("out", "key", TargetRole::Active);
	let mut moq = target("moq", "unused", TargetRole::Active);
	moq.destination = Destination::Moq {
		url: "https://localhost".parse().unwrap(),
		broadcast: "live/cam".into(),
	};
	let (moq_rtmp::Request::Publish(publish), client) = pending_request(false).await else {
		panic!()
	};
	let mut first = std::pin::pin!(publish_cam(
		publish,
		session,
		if reconnect {
			vec![rtmp.clone(), moq]
		} else {
			vec![rtmp.clone()]
		}
	));
	let mut encoder = tokio::select! {
		_ = &mut first => panic!("first session ended"),
		encoder = client => encoder,
	};
	let old = rtmp_rx.recv().await.unwrap();
	let lingering = if reconnect { moq_rx.recv().await } else { None };
	// Feed the entire queue in one supervisor poll, while neither worker can run.
	// Each memory transport holds one message, leaving a blocked write and a tail.
	for ts in 0..4 {
		encoder
			.send(&Message::new(MessageKind::Audio, vec![0xaf, 1, 0].into(), ts))
			.await
			.unwrap();
	}
	encoder.finish().await.unwrap();
	tokio::task::unconstrained(poll_pending(&mut first)).await;
	assert_eq!(
		metrics.messages_dropped_total.load(Ordering::Relaxed),
		if reconnect { 2 } else { 1 }
	);
	assert_eq!(metrics.streams_active.load(Ordering::Relaxed), 0);
	assert!(!registry.update_targets("cam", vec![rtmp.clone()]).await);
	assert_eq!(registry.apply_break_glass(BreakGlassState::default()).await, 0);
	let start = tokio::time::Instant::now();
	if reconnect {
		let (moq_rtmp::Request::Publish(next), client) = pending_request(false).await else {
			panic!()
		};
		let (mut replacement, _stop, _dials) = lifecycle_session();
		replacement.registry = registry.clone();
		let (tx, mut rx) = mpsc::unbounded_channel();
		replacement.dial = Box::new(move |_| {
			assert!(old.is_closed(), "concurrent publishers for key");
			Dialer::Memory(tx.clone())
		});
		let takeover = publish_cam(next, replacement, vec![rtmp]);
		let control = async {
			let _encoder = client.await;
			let _upstream = rx.recv().await.unwrap();
			assert_eq!(start.elapsed(), Duration::ZERO);
			assert!(registry.terminate("cam").await);
		};
		tokio::select! {
			_ = &mut first => panic!("replacement waited for MoQ"),
			_ = async { tokio::join!(takeover, control); } => {}
		}
	} else {
		first.await;
		assert_eq!(start.elapsed(), Duration::from_secs(1));
		assert!(old.is_closed(), "RTMP drain exceeded one second");
		assert_eq!(registry.active_count().await, 0);
		return;
	}
	let mut lingering = lingering.unwrap();
	tokio::time::advance(Duration::from_secs(2)).await;
	// The independent MoQ drain still owns every queued message.
	for ts in 0..3 {
		assert_eq!(lingering.recv().await.unwrap().timestamp, ts);
	}
	first.await;
}

#[tokio::test(start_paused = true)]
async fn clean_unpublish_bounds_rtmp_drain() {
	drain_full_queues(false).await;
}

#[tokio::test(start_paused = true)]
async fn rapid_reconnect_joins_rtmp_before_dial_without_waiting_for_moq() {
	drain_full_queues(true).await;
}

#[tokio::test(start_paused = true)]
async fn stalled_publish_and_play_rejections_release_the_connection() {
	for play in [false, true] {
		let (pending, _client) = pending_request(play).await;
		let start = tokio::time::Instant::now();
		match pending {
			moq_rtmp::Request::Publish(publish) if !play => crate::reject(publish.reject("publish denied")).await,
			moq_rtmp::Request::Play(viewer) if play => {
				crate::reject(viewer.reject("moq-ingest accepts publishes only")).await
			}
			_ => panic!("wrong request"),
		}
		assert_eq!(start.elapsed(), Duration::from_secs(5));
	}
}

#[tokio::test(start_paused = true)]
async fn disconnect_and_shutdown_abort_a_full_queue_without_waiting_for_the_writer() {
	for unpublished in [false, true] {
		let (tx, rx) = mpsc::channel(1);
		let (shutdown_tx, mut shutdown_rx) = watch::channel(None);
		let (stop, shutdown) = watch::channel(false);
		let (mut writer, _reader) = tokio::io::duplex(1);
		let spec: crate::target::TargetSpec =
			serde_json::from_str(r#"{"id":"out","kind":"rtmp","url":"rtmp://localhost/live/key"}"#).unwrap();
		let mut target = RunningTarget {
			tx,
			shutdown_tx,
			handle: tokio::spawn(async move {
				use tokio::io::AsyncWriteExt;
				writer.write_all(&[1, 2]).await.unwrap();
				drop(rx);
			}),
			status: TargetStatus::new(Arc::new(spec), TargetState::Connected),
			dropped_since_last_send: false,
		};
		let message = moq_rtmp::Message::new(moq_rtmp::MessageKind::Audio, bytes::Bytes::new(), 0);
		target.enqueue(&Arc::new(message), false, &Metrics::default());
		assert_eq!(target.tx.capacity(), 0);
		let start = tokio::time::Instant::now();
		let finish = tokio::spawn(target.finish(unpublished, shutdown));
		if unpublished {
			// Interrupt the clean drain after it starts waiting for queue space.
			shutdown_rx.changed().await.unwrap();
			stop.send(true).unwrap();
		}
		tokio::time::timeout(FailoverConfig::default().write_timeout(), finish)
			.await
			.unwrap()
			.unwrap();
		assert_eq!(start.elapsed(), Duration::ZERO);
	}
}

#[test]
fn strips_only_obs_config_id_without_reencoding_the_key() {
	for (key, expected) in [
		("key", "key"),
		("key?", "key?"),
		("key?clientConfigId=test-id", "key"),
		("key?clientConfigId&priority=1&clientConfigId=2", "key?priority=1"),
		("key?a=+%2F&clientConfigId=id&b=&a=2", "key?a=+%2F&b=&a=2"),
		(
			"key?x=clientConfigId&clientConfigId2=3",
			"key?x=clientConfigId&clientConfigId2=3",
		),
	] {
		assert_eq!(strip_client_config_id(key), expected);
	}
}

fn target(id: &str, key: &str, role: TargetRole) -> TargetSpec {
	TargetSpec {
		id: id.into(),
		group: Some(id.into()),
		role,
		destination: Destination::Rtmp {
			url: "rtmp://example.org/live".parse().unwrap(),
			stream_key: Some(key.into()),
		},
	}
}

type MemorySessionDialer = Box<dyn for<'a> Fn(&'a TargetSpec) -> Dialer + Send + Sync>;

fn memory_session(
	router: Arc<Router>,
	registry: Arc<StreamRegistry>,
	shutdown_rx: watch::Receiver<bool>,
	dialed: mpsc::UnboundedSender<mpsc::Receiver<Message>>,
	previous: Arc<Mutex<Option<mpsc::Receiver<Message>>>>,
	dials: Arc<AtomicUsize>,
) -> Session<MemorySessionDialer> {
	Session {
		router,
		registry,
		failover: FailoverConfig::default(),
		metrics: Arc::default(),
		shutdown_rx,
		dial: Box::new(move |_| {
			let count = dials.fetch_add(1, Ordering::Relaxed);
			if count > 0 {
				assert!(
					previous
						.lock()
						.unwrap()
						.as_ref()
						.is_some_and(|receiver| receiver.is_closed()),
					"replacement dial started before the previous publisher closed"
				);
			}
			Dialer::Memory(dialed.clone())
		}),
	}
}

async fn start_memory_publish<D>(
	session: Session<D>,
	stream_key: &str,
) -> (moq_rtmp::Forward<tokio::io::DuplexStream>, tokio::task::JoinHandle<()>)
where
	D: for<'a> Fn(&'a TargetSpec) -> Dialer + Send + Sync + 'static,
{
	let (client, server) = tokio::io::duplex(4096);
	let task = tokio::spawn(async move {
		let peer = "127.0.0.1:1935".parse().unwrap();
		let Some(moq_rtmp::Request::Publish(publish)) = moq_rtmp::Request::handshake(server, peer).await.unwrap()
		else {
			panic!("expected publisher");
		};
		let permit = session.registry.admit(&session.metrics).unwrap();
		run_publish(publish, session, permit).await;
	});
	let client = moq_rtmp::Client::with_stream(client, &"rtmp://localhost/live".parse().unwrap())
		.await
		.unwrap();
	let encoder = client.forward(stream_key).await.unwrap();
	(encoder, task)
}

#[tokio::test]
async fn credential_rotation_closes_the_old_memory_publisher_before_redial() {
	moq_tokio::crypto::install_default();
	let config: crate::config::Config = toml::from_str(
		r#"
		[[routes]]
		stream_key = "*"
		targets = [{ id = "publisher", kind = "rtmp", url = "rtmp://example.org/live", stream_key = "live?token=old" }]
		"#,
	)
	.unwrap();
	let registry = StreamRegistry::new(1);
	let router = Router::new(config.routes, config.webhook, reqwest::Client::new());
	let (_stop, shutdown_rx) = watch::channel(false);
	let (dialed_tx, mut dialed_rx) = mpsc::unbounded_channel();
	let previous = Arc::new(Mutex::new(None));
	let session = memory_session(
		router,
		registry.clone(),
		shutdown_rx,
		dialed_tx,
		previous.clone(),
		Arc::new(AtomicUsize::new(0)),
	);
	let (encoder, task) = start_memory_publish(session, "key").await;
	*previous.lock().unwrap() = Some(dialed_rx.recv().await.unwrap());
	let stream_id = registry.list().await.pop().unwrap().id;
	assert!(
		registry
			.update_targets(
				&stream_id,
				vec![target("replacement", "live?token=new", TargetRole::Active)]
			)
			.await
	);
	let _replacement = dialed_rx.recv().await.unwrap();
	drop(encoder);
	task.await.unwrap();
}

#[tokio::test]
async fn duplicate_stream_id_closes_the_old_memory_publisher_before_redial() {
	moq_tokio::crypto::install_default();
	let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
	let webhook_url = format!("http://{}/", listener.local_addr().unwrap()).parse().unwrap();
	let app = AxumRouter::new().route(
		"/",
		post(|| async {
			Json(serde_json::json!({
				"allow": true,
				"stream_id": "cam",
				"targets": [{
					"id": "publisher",
					"kind": "rtmp",
					"url": "rtmp://example.org/live",
					"stream_key": "key"
				}]
			}))
		}),
	);
	let webhook = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	let router = Router::new(
		Vec::new(),
		WebhookConfig {
			route_url: Some(webhook_url),
			..Default::default()
		},
		reqwest::Client::new(),
	);
	let registry = StreamRegistry::new(1);
	let (_stop, shutdown_rx) = watch::channel(false);
	let (dialed_tx, mut dialed_rx) = mpsc::unbounded_channel();
	let previous = Arc::new(Mutex::new(None));
	let dials = Arc::new(AtomicUsize::new(0));
	let first_session = memory_session(
		router.clone(),
		registry.clone(),
		shutdown_rx.clone(),
		dialed_tx.clone(),
		previous.clone(),
		dials.clone(),
	);
	let (first, first_task) = start_memory_publish(first_session, "a").await;
	*previous.lock().unwrap() = Some(dialed_rx.recv().await.unwrap());

	let second_session = memory_session(router, registry, shutdown_rx, dialed_tx, previous, dials);
	let (second, second_task) = start_memory_publish(second_session, "b").await;
	let _replacement = dialed_rx.recv().await.unwrap();
	drop(second);
	second_task.await.unwrap();
	drop(first);
	first_task.await.unwrap();
	webhook.abort();
}

// Two groups, three publisher slots. PUT can replace the primary under the
// same id, rotate credentials in place, or add/remove the standby. POST can
// change either group independently. DELETE is the empty override.
#[derive(Clone, Debug, Eq, PartialEq, Hash)]
struct Model {
	routing: Routing,
	epoch: tokio::time::Instant,
}

#[derive(Clone, Debug, Eq, PartialEq)]
enum Plan {
	Original,
	Rotate,
	Replace,
	Split,
}

impl Plan {
	fn specs(&self) -> Vec<TargetSpec> {
		let key = match self {
			Self::Rotate => "first?token=new",
			Self::Replace => "second",
			_ => "first",
		};
		let mut specs = vec![target("primary", key, TargetRole::Active)];
		if matches!(self, Self::Split) {
			let mut sibling = target("sibling", "second", TargetRole::Active);
			sibling.group = Some("primary".into());
			specs.push(sibling);
		}
		if !matches!(self, Self::Replace) {
			specs.push(target("backup", "other", TargetRole::Standby));
		}
		specs
	}
}

#[derive(Clone, Debug, Eq, PartialEq)]
enum Action {
	Put(Plan),
	Override(BreakGlassState),
	Health(Generation, TargetState),
	Primed(Generation),
	Failover,
	Cutover,
}

impl Model {
	// Only equality of generation names matters. Rename live ones in birth
	// order after checking each edge. Zero represents every retired worker.
	fn normalize(&mut self) {
		let r = &mut self.routing;
		let c = &mut r.cutover;
		let live: BTreeSet<_> = r.active.keys().chain(c.draining.keys()).copied().collect();
		assert_eq!(live.len(), r.active.len() + c.draining.len());
		let names: BTreeMap<_, _> = live.into_iter().zip(1..).collect();
		r.next = names.len() as u64;
		r.active = std::mem::take(&mut r.active)
			.into_iter()
			.map(|(g, s)| (names[&g], s))
			.collect();
		c.draining = std::mem::take(&mut c.draining)
			.into_iter()
			.map(|(g, s)| (names[&g], s))
			.collect();
		c.pending = c.pending.iter().map(|g| names[g]).collect();
		// Time can advance to either armed deadline. Collapse the absolute
		// instants only after checking which events start a new window.
		c.deadline = c.deadline.map(|_| self.epoch);
		r.failover_deadline = r.failover_deadline.map(|_| self.epoch);
	}
}

impl klaw::Machine for Model {
	type Event = Action;

	fn events(&self, out: &mut Vec<Action>) {
		use Action::*;
		let r = &self.routing;
		out.extend([Plan::Original, Plan::Rotate, Plan::Replace, Plan::Split].map(Put));
		for disabled in [false, true] {
			for backup in [None, Some(TargetRole::Active), Some(TargetRole::Standby)] {
				let mut policy = BreakGlassState::default();
				if disabled {
					policy.disabled_groups.insert("primary".into());
				}
				match backup {
					Some(TargetRole::Active) => {
						policy.promoted_groups.insert("backup".into());
					}
					Some(TargetRole::Standby) => {
						policy.disabled_groups.insert("backup".into());
					}
					None => {}
				}
				out.push(Override(policy));
			}
		}
		for g in 0..=r.next {
			match r.active.get(&g) {
				Some((_, TargetState::Failed)) => continue,
				Some((_, TargetState::Connected)) | None => out.push(Primed(g)),
				_ => {}
			}
			for state in [TargetState::Connected, TargetState::Failed, TargetState::Reconnecting] {
				out.push(Health(g, state));
			}
		}
		if r.failover_deadline.is_some() {
			out.push(Failover);
		}
		if r.cutover.deadline.is_some() {
			out.push(Cutover);
		}
	}

	fn step(&self, event: &Action, cx: klaw::Step<'_, Self>) -> klaw::Transition {
		let config = FailoverConfig::default();
		let old = &self.routing;
		let now = self.epoch;
		cx.update(|next| {
			let r = &mut next.routing;
			let mut failover = old.failover_deadline;
			match event {
				Action::Put(plan) => {
					failover = None;
					r.replace(plan.specs(), now, &config);
					assert!(!r.auto_promoted);
				}
				Action::Override(policy) => {
					r.apply_break_glass(policy.clone(), now, &config);
					let restored =
						old.policy.disabled_groups.contains("primary") && !policy.disabled_groups.contains("primary");
					if restored {
						failover = None;
					}
					assert_eq!(r.auto_promoted, old.auto_promoted && !restored);
				}
				Action::Health(g, state) => {
					assert_eq!(r.health(*g, *state, now, &config), old.active.contains_key(g));
					if let Some((_, current)) = r.active.get(g) {
						assert_eq!(current, state);
					} else {
						assert_eq!(r, old);
					}
				}
				Action::Primed(g) => {
					let mut waiting = old.cutover.pending.clone();
					waiting.remove(g);
					r.cutover.primed(*g);
					assert_eq!(r.cutover.pending, waiting);
					if !old.active.contains_key(g) {
						assert_eq!(r, old);
					}
				}
				Action::Failover => {
					r.promote(now, &config);
					assert!(r.auto_promoted);
				}
				Action::Cutover => {
					r.cutover.retire();
					assert!(r.cutover.draining.is_empty());
				}
			}
			for (before, after, window) in [
				(failover, r.failover_deadline, config.failover_after()),
				(
					old.cutover.deadline,
					r.cutover.deadline,
					Duration::from_millis(config.cutover_timeout_ms),
				),
			] {
				if let Some(at) = after {
					assert_eq!(at, before.unwrap_or(now + window));
				}
			}
			// Check overlap in both directions: every new publisher must
			// acknowledge, and all non-conflicting outgoing legs stay alive.
			if matches!(event, Action::Put(..) | Action::Override(_) | Action::Failover) {
				let new: Vec<_> = r.active.iter().filter(|(g, _)| !old.active.contains_key(g)).collect();
				let mut expected = old.cutover.draining.clone();
				if !new.is_empty() {
					for (&g, (spec, state)) in &old.active {
						if !r.active.contains_key(&g) && *state != TargetState::Failed {
							expected.insert(g, spec.clone());
						}
					}
					expected.retain(|_, spec| {
						!new.iter()
							.any(|(_, (s, _))| s.destination.same_publisher(&spec.destination))
					});
				}
				let mut pending = old.cutover.pending.clone();
				pending.retain(|g| r.active.contains_key(g));
				pending.extend(new.iter().map(|(g, _)| **g));
				if expected.is_empty() || pending.is_empty() {
					pending.clear();
					expected.clear();
				}
				assert_eq!(r.cutover.pending, pending);
				assert_eq!(r.cutover.draining, expected);
			}
			next.normalize();
		})
	}

	fn invariant(&self) -> Result<(), &'static str> {
		let r = &self.routing;
		let mut desired = Vec::new();
		let mut standby = false;
		for spec in &r.configured {
			if r.policy.disabled_groups.contains(spec.effective_group()) {
				continue;
			}
			if spec.role == TargetRole::Active
				|| r.auto_promoted
				|| r.policy.promoted_groups.contains(spec.effective_group())
			{
				desired.push(spec);
			} else {
				standby = true;
			}
		}
		assert_eq!(r.active.len(), desired.len());
		for spec in desired {
			assert!(r.active.values().any(|(s, _)| s == spec));
		}
		let healthy = r.active.values().any(|(_, state)| *state == TargetState::Connected);
		assert_eq!(r.failover_deadline.is_some(), standby && !healthy);
		let c = &r.cutover;
		assert_eq!(c.deadline.is_some(), !c.draining.is_empty());
		assert_eq!(c.deadline.is_some(), !c.pending.is_empty());
		assert!(c.pending.iter().all(|g| r.active.contains_key(g)));
		let mut slots = BTreeSet::new();
		for spec in r.active.values().map(|(s, _)| s).chain(c.draining.values()) {
			let (_, key) = spec.destination.resolve_rtmp().unwrap();
			assert!(slots.insert(key.split('?').next().unwrap().to_owned()));
		}
		Ok(())
	}
}

// The only fairness assumption is that a continuously armed timer fires.
// Workers need never connect, prime or send another health notification.
impl klaw::Fair for Model {
	type Class = &'static str;
	fn fairness(&self, event: &Action, _: &Self, out: &mut Vec<klaw::Fairness<Self::Class>>) {
		match event {
			Action::Failover => out.push(klaw::Fairness::Weak("failover")),
			Action::Cutover => out.push(klaw::Fairness::Weak("cutover")),
			_ => {}
		}
	}
}

#[test]
fn exhaust_failover_and_overlap_interleavings() {
	use klaw::Property;
	let epoch = tokio::time::Instant::now();
	let mut initial = Model {
		epoch,
		routing: Routing::default(),
	};
	initial
		.routing
		.replace(Plan::Replace.specs(), epoch, &FailoverConfig::default());
	let report = klaw::checker(initial)
		.cover("two pending", |s| s.routing.cutover.pending.len() == 2)
		.cover("disabled and draining", |s| {
			s.routing
				.cutover
				.draining
				.values()
				.any(|t| s.routing.policy.disabled_groups.contains(t.effective_group()))
		})
		.cover("one healthy sibling", |s| {
			s.routing.configured.len() == 3
				&& s.routing.active.len() == 2
				&& s.routing
					.active
					.values()
					.filter(|(_, state)| *state == TargetState::Connected)
					.count() == 1
		})
		.cover("automatic promotion", |s| s.routing.auto_promoted)
		.cover_step("restore during exhaustion", |s, e, n| {
			s.routing.policy.disabled_groups.contains("primary")
				&& s.routing.failover_deadline.is_some()
				&& matches!(e, Action::Override(p) if !p.is_active())
				&& n.routing.failover_deadline.is_some()
		})
		.cover_step("replace during exhaustion", |s, e, n| {
			s.routing.failover_deadline.is_some()
				&& matches!(e, Action::Put(_))
				&& n.routing.failover_deadline.is_some()
		})
		.cover_step("rollback", |s, e, n| {
			s.routing.auto_promoted && matches!(e, Action::Override(p) if !p.is_active()) && !n.routing.auto_promoted
		})
		.property(Property::leads_to(
			"exhaustion resolves",
			|s: &Model| s.routing.failover_deadline.is_some(),
			|s| s.routing.auto_promoted || s.routing.failover_deadline.is_none(),
		))
		.property(Property::leads_to(
			"overlap ends",
			|s: &Model| !s.routing.cutover.draining.is_empty(),
			|s| s.routing.cutover.draining.is_empty(),
		))
		.live()
		.unwrap_or_else(|e| panic!("{e}"));
	eprintln!("routing graph: {:?}", report.stats);
}

use moq_rtmp::{Message, MessageKind};
use rand::{RngExt, SeedableRng, rngs::StdRng};

type Receiver = mpsc::Receiver<Message>;

struct Simulation {
	encoder: moq_rtmp::Forward<tokio::io::DuplexStream>,
	headers: Vec<Message>,
	rng: StdRng,
	time: u32,
}

impl Simulation {
	async fn send(&mut self, msg: &Message) {
		self.encoder.send(msg).await.unwrap();
		self.encoder.flush().await.unwrap();
	}

	// Generate the tags and their expected recipients together. The oracle
	// never asks the production parser which tracks or frame types it saw.
	fn frame(&mut self, tracks: &[u8], key: bool) -> Message {
		let marker = self.rng.random();
		let data = if self.headers.len() == 2 {
			vec![if key { 0x17 } else { 0x27 }, 1, 0, 0, 0, marker]
		} else {
			let mut bytes = vec![if key { 0x96 } else { 0xa6 }];
			if tracks.len() == 1 {
				bytes.push(3); // OneTrack, CodedFramesX
				bytes.extend(b"avc1");
				bytes.extend([tracks[0], marker]);
			} else {
				let shared = self.rng.random::<bool>();
				bytes.push(if shared { 0x13 } else { 0x23 });
				if shared {
					bytes.extend(b"avc1");
				}
				for &id in tracks {
					if !shared {
						bytes.extend(b"avc1");
					}
					bytes.extend([id, 0, 0, 1, marker]);
				}
			}
			bytes
		};
		Message::new(MessageKind::Video, data.into(), self.time)
	}

	// Each expected message is also a barrier: any extra inter-frame, missing
	// header or incorrect timestamp changes the next observation.
	async fn prime(&mut self, joining: &mut Receiver, primary: &mut Receiver, primary_joining: bool) {
		let enhanced = self.headers.len() == 3;
		let [first, last] = if self.rng.random() { [3, 7] } else { [7, 3] };
		let mut trace = vec![(self.frame(&[first], false), false), (self.frame(&[first], true), true)];
		self.time += 1;
		if enhanced {
			trace.push((self.frame(&[first, last], false), false));
			trace.push((self.frame(&[last], false), false));
			for _ in 0..self.rng.random_range(1..=8) {
				let track = if self.rng.random() { first } else { last };
				trace.push((self.frame(&[track], false), track == first));
				self.time += 1;
			}
			trace.push((self.frame(&[last], true), true));
			trace.push((self.frame(&[first, last], false), true));
		}
		trace.push((
			Message::new(MessageKind::Audio, vec![0xaf, 1, self.rng.random()].into(), self.time),
			true,
		));
		let mut started = false;
		for (msg, deliver) in trace {
			self.send(&msg).await;
			if !primary_joining {
				assert_eq!(primary.recv().await.as_ref(), Some(&msg));
			}
			if !deliver {
				// When both legs are joining there is no healthy observer to
				// pace a burst of filtered tags. A delta on the already primed
				// track is a delivery barrier for both (two inputs per queue).
				if primary_joining && started {
					let barrier = self.frame(&[first], false);
					self.send(&barrier).await;
					assert_eq!(joining.recv().await, Some(barrier.clone()));
					assert_eq!(primary.recv().await, Some(barrier));
				}
				continue;
			}
			if !started {
				for mut h in self.headers.clone() {
					h.timestamp = msg.timestamp;
					assert_eq!(joining.recv().await.as_ref(), Some(&h));
					if primary_joining {
						assert_eq!(primary.recv().await.as_ref(), Some(&h));
					}
				}
				started = true;
			}
			assert_eq!(joining.recv().await.as_ref(), Some(&msg));
			if primary_joining {
				assert_eq!(primary.recv().await.as_ref(), Some(&msg));
			}
		}
	}

	async fn stall(&mut self, primary: &mut Receiver, capacity: usize) -> Vec<Message> {
		// Fill the one-message transport, block the in-flight write, then
		// overrun the bounded worker queue. The primary must still see every tag.
		let mut burst = Vec::new();
		for _ in 0..capacity + 2 + self.rng.random_range(1..=8) {
			self.time += 1;
			let msg = self.frame(&[3], false);
			self.send(&msg).await;
			assert_eq!(primary.recv().await.as_ref(), Some(&msg));
			burst.push(msg);
		}
		burst
	}
}

async fn simulate(enhanced: bool, auto: bool, shutdown: bool) {
	moq_tokio::crypto::install_default();
	let config: crate::config::Config = toml::from_str(r#"
		[[routes]]
		stream_key = "*"
		targets = [
			{ id = "primary", group = "primary", kind = "rtmp", url = "rtmp://example.org/live", stream_key = "first" },
			{ id = "backup", group = "backup", kind = "rtmp", url = "rtmp://example.org/live", stream_key = "other", role = "standby" }
		]
	"#).unwrap();
	let registry = StreamRegistry::new(1);
	let (stop, shutdown_rx) = watch::channel(false);
	let (primary_tx, mut primaries) = mpsc::unbounded_channel();
	let (backup_tx, mut backups) = mpsc::unbounded_channel();
	// The retry comes after the promotion window and is below the jitter
	// granularity (Backoff uses whole milliseconds divided by seven).
	let failover = FailoverConfig {
		reconnect_min_ms: 4,
		reconnect_max_ms: 4,
		failover_after_ms: 1,
		target_queue_capacity: 2,
		..Default::default()
	};
	let session = Session {
		router: Router::new(config.routes, config.webhook, reqwest::Client::new()),
		registry: registry.clone(),
		failover: failover.clone(),
		metrics: Arc::default(),
		shutdown_rx,
		dial: move |spec: &TargetSpec| {
			Dialer::Memory(match spec.id.as_str() {
				"primary" => primary_tx.clone(),
				"backup" => backup_tx.clone(),
				_ => panic!("unexpected dial"),
			})
		},
	};
	let (client, server) = tokio::io::duplex(4096);
	let task = tokio::spawn(async move {
		let peer = "127.0.0.1:1935".parse().unwrap();
		let Some(moq_rtmp::Request::Publish(publish)) = moq_rtmp::Request::handshake(server, peer).await.unwrap()
		else {
			panic!("expected publisher");
		};
		let permit = session.registry.admit(&session.metrics).unwrap();
		run_publish(publish, session, permit).await;
	});
	let client = moq_rtmp::Client::with_stream(client, &"rtmp://localhost/live".parse().unwrap())
		.await
		.unwrap();
	let encoder = client.forward("key").await.unwrap();
	let mut headers = if enhanced {
		[3, 7]
			.into_iter()
			.map(|id| {
				Message::new(
					MessageKind::Video,
					[&[0x96, 0][..], b"avc1", &[id, 1]].concat().into(),
					0,
				)
			})
			.collect()
	} else {
		vec![Message::new(MessageKind::Video, vec![0x17, 0, 0, 0, 0, 1].into(), 0)]
	};
	headers.push(Message::new(MessageKind::Audio, vec![0xaf, 0, 0x12, 0x10].into(), 0));
	let seed = u64::from(enhanced) * 4 + u64::from(auto) * 2 + u64::from(shutdown);
	let mut sim = Simulation {
		encoder,
		headers: headers.clone(),
		rng: StdRng::seed_from_u64(seed),
		time: 0,
	};
	let mut primary = primaries.recv().await.unwrap();
	for header in headers {
		sim.send(&header).await;
		assert_eq!(primary.recv().await, Some(header));
	}
	let id = registry.list().await.pop().unwrap().id;
	assert!(backups.is_empty());
	if auto {
		drop(primary);
		primary = primaries.recv().await.unwrap();
	} else {
		let policy = BreakGlassState {
			promoted_groups: ["backup".into()].into(),
			..Default::default()
		};
		assert_eq!(registry.apply_break_glass(policy).await, 1);
	}
	let mut backup = backups.recv().await.unwrap();
	assert_eq!(registry.list().await[0].failover_active, auto);
	sim.prime(&mut backup, &mut primary, auto).await;

	// Each reconnection starts from a fresh snapshot.
	for _ in 0..sim.rng.random_range(1..=3) {
		drop(backup);
		backup = backups.recv().await.unwrap();
		sim.prime(&mut backup, &mut primary, false).await;
	}
	let next = vec![
		target("primary", "first", TargetRole::Active),
		target("backup", "second", TargetRole::Active),
	];
	assert!(registry.update_targets(&id, next).await);
	let mut replacement = backups.recv().await.unwrap();
	assert!(!backup.is_closed());
	sim.prime(&mut replacement, &mut primary, false).await;
	while backup.recv().await.is_some() {}
	assert_eq!(registry.list().await[0].targets.len(), 2);

	let capacity = failover.target_queue_capacity;
	let burst = sim.stall(&mut primary, capacity).await;
	let view = registry.list().await.pop().unwrap();
	let drops = |id| view.targets.iter().find(|t| t.id == id).unwrap().messages_dropped as usize;
	assert_eq!(drops("primary"), 0);
	assert!(drops("backup") > 0);
	for msg in &burst[..burst.len() - drops("backup")] {
		assert_eq!(replacement.recv().await.as_ref(), Some(msg));
	}
	sim.prime(&mut replacement, &mut primary, false).await;

	// Leave the write stalled and queue full through teardown.
	sim.stall(&mut primary, capacity).await;
	let start = tokio::time::Instant::now();
	if shutdown {
		stop.send(true).unwrap();
	} else {
		drop(sim.encoder);
	}
	tokio::time::timeout(failover.write_timeout(), task)
		.await
		.unwrap()
		.unwrap();
	assert!(start.elapsed() <= failover.write_timeout());
	assert!(primary.is_closed() && replacement.is_closed());
	assert_eq!(registry.active_count().await, 0);
}

#[tokio::test(start_paused = true)]
async fn seeded_publisher_faults() {
	for enhanced in [false, true] {
		for auto in [false, true] {
			for shutdown in [false, true] {
				// No stalled write should ever reach its timeout in a successful run.
				tokio::time::timeout(
					FailoverConfig::default().write_timeout(),
					simulate(enhanced, auto, shutdown),
				)
				.await
				.expect("publisher blocked on an isolated output");
			}
		}
	}
}
