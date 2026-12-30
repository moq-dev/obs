use super::*;

use bytes::Bytes;

#[test]
fn auth_failures_are_permanent_but_bad_name_is_retryable() {
	for (code, detail, terminal) in [
		("NetConnection.Connect.Rejected", "authentication failed", true),
		("NetConnection.Connect.Rejected", "busy", false),
		("NetStream.Publish.Denied", "unauthorized", true),
		("NetStream.Publish.Denied", "server at capacity", false),
		("NetStream.Publish.Denied", "routing service unavailable", false),
		("NetStream.Publish.Unauthorized", "", true),
		("NetStream.Publish.BadName", "unauthorized", false),
		(
			"NetStream.Publish.BadName",
			"NetConnection.Connect.Forbidden: busy",
			false,
		),
	] {
		for prefix in ["rtmp publish rejected by remote", "rtmp: the server ended the stream"] {
			let reason = format!("{prefix}: {code}: {detail}");
			let err = moq_rtmp::Error::Session(reason.clone());
			assert_eq!(is_permanent(&err.into()), terminal, "{reason}");
		}
	}
}

#[test]
fn moq_auth_denials_are_terminal() {
	for rejection in [
		moq_tokio::ConnectError::Unauthorized,
		moq_tokio::ConnectError::Forbidden,
	] {
		assert!(is_permanent(&moq_tokio::Error::from(rejection).into()));
	}
	assert!(!is_permanent(&moq_tokio::Error::ConnectFailed.into()));
}

#[test]
fn enhanced_rtmp_headers_and_keyframes_use_upstream_parser() {
	let mut cache = HeaderCache::default();
	let hevc_seq = Message::new(
		MessageKind::Video,
		Bytes::from_static(&[0x90, b'h', b'v', b'c', b'1', 0x01]),
		0,
	);
	let hevc_key = Message::new(
		MessageKind::Video,
		Bytes::from_static(&[0x93, b'h', b'v', b'c', b'1', 0xaa]),
		40,
	);
	let hevc_inter = Message::new(
		MessageKind::Video,
		Bytes::from_static(&[0xa3, b'h', b'v', b'c', b'1', 0xbb]),
		80,
	);
	let opus_seq = Message::new(
		MessageKind::Audio,
		Bytes::from_static(&[0x90, b'O', b'p', b'u', b's', 0x01]),
		0,
	);

	for message in [&hevc_seq, &hevc_key, &hevc_inter, &opus_seq] {
		cache.observe(message);
	}
	assert!(hevc_key.is_video_keyframe());
	assert!(!hevc_seq.is_video_keyframe());
	assert!(!hevc_inter.is_video_keyframe());
	assert_eq!(cache.snapshot(), vec![hevc_seq, opus_seq]);
}

#[test]
fn extracts_enhanced_multitrack_ids_for_all_layouts() {
	for (data, expected) in [
		(&b"\x17\0\0\0\0"[..], vec![0]),
		(b"\x90avc1", vec![0]),
		(b"\x96\x00avc1\x07x", vec![7]),
		(b"\x96\x10avc1\x02\0\0\x01x\x03\0\0\x02yz", vec![2, 3]),
		(b"\x96\x20avc1\x02\0\0\x01xhvc1\x03\0\0\x02yz", vec![2, 3]),
	] {
		let ids = video_track_ids(data).unwrap();
		assert_eq!(ids, expected.into_iter().collect());
		let mut cache = HeaderCache::default();
		cache.observe(&Message::new(MessageKind::Video, Bytes::copy_from_slice(data), 0));
		let replayed = cache
			.snapshot()
			.into_iter()
			.map(|msg| msg.data.get(6).copied().unwrap_or(0));
		assert_eq!(ids, replayed.collect());
	}
	for malformed in [
		&b"\x96"[..],
		b"\x96\x30avc1\x07",
		b"\x96\x10avc1\x02\0\0\x01x\x03\0\0\x02y",
	] {
		assert_eq!(video_track_ids(malformed), None);
	}
}

#[tokio::test]
async fn failures_are_visible_before_close_and_shutdown_interrupts_close() {
	for (error, expected) in [
		(anyhow::anyhow!("lost connection"), TargetState::Reconnecting),
		(
			moq_tokio::Error::from(moq_tokio::ConnectError::Forbidden).into(),
			TargetState::Failed,
		),
	] {
		reported_failure(error, expected).await;
	}
}

async fn reported_failure(error: anyhow::Error, expected: TargetState) -> crate::stream::TargetView {
	let (shutdown, shutdown_rx) = watch::channel(None);
	let (_tx, rx) = mpsc::channel(1);
	let (events, mut updates) = mpsc::unbounded_channel();
	let spec: crate::target::TargetSpec =
		serde_json::from_str(r#"{"id":"out","kind":"rtmp","url":"rtmp://localhost/live/key"}"#).unwrap();
	let mut worker = Worker {
		stream_id: "cam".into(),
		generation: 1,
		status: TargetStatus::new(Arc::new(spec), TargetState::Connected),
		headers: Arc::default(),
		rx,
		shutdown_rx,
		events,
		failover: FailoverConfig::default(),
		metrics: Arc::default(),
	};
	let mut backoff = Backoff::new(worker.failover.reconnect_min(), worker.failover.reconnect_max());
	let close = async {
		let (_, Event::Health(update)) = updates.try_recv().unwrap() else {
			panic!("expected health notification before close");
		};
		assert_eq!(update.state, expected);
		shutdown.send(Some(false)).unwrap();
		std::future::pending().await
	};
	assert!(!worker.retry(error, "rtmp://localhost/live", close, &mut backoff).await);
	crate::stream::TargetView::snapshot(&worker.status.spec, &worker.status).await
}

#[test]
fn failure_details_distinguish_local_causes_without_peer_text() {
	for (error, expected) in [
		(
			moq_rtmp::Error::Session("rtmps tls handshake: private".into()),
			"RTMPS TLS handshake failed",
		),
		(
			moq_rtmp::Error::Session("RTMP forward request timed out".into()),
			"RTMP forward request timed out",
		),
		(
			moq_rtmp::Error::Session("RTMP handshake timed out".into()),
			"RTMP handshake timed out",
		),
		(moq_rtmp::Error::Unsupported("private".into()), "unsupported RTMP codec"),
	] {
		assert_eq!(failure_detail(&error.into()), expected);
	}
	let timeout = moq_tokio::Error::ConnectTimeout(std::time::Duration::from_secs(1));
	assert_eq!(failure_detail(&timeout.into()), "MoQ connection timed out");
	let race = moq_tokio::Error::TransportRace {
		quic: Arc::new(moq_tokio::Error::RefusedRedirect("private".into())),
		websocket: Arc::new(moq_tokio::Error::ConnectFailed),
	};
	assert_eq!(
		failure_detail(&race.into()),
		"MoQ QUIC and WebSocket transports both failed"
	);
}

proptest::proptest! {
	#![proptest_config(crate::test::cases())]
	#[test]
	fn peer_failures_cannot_echo_credentials(secret in crate::test::secret()) {
		let runtime = tokio::runtime::Builder::new_current_thread().enable_time().build().unwrap();
		let unknown = format!("rtmp: the server ended the stream: NetStream.Publish.{secret}: NetStream.Publish.BadName");
		proptest::prop_assert_eq!(rtmp_detail(&unknown), "RTMP session failed");
		for (code, state) in [("BadName", TargetState::Reconnecting), ("Unauthorized", TargetState::Failed)] {
			let reason = format!("rtmp publish rejected by remote: NetStream.Publish.{code}: {secret}");
			let error = moq_rtmp::Error::Session(reason).into();
			let view = runtime.block_on(reported_failure(error, state));
			let expected = format!("NetStream.Publish.{code}");
			proptest::prop_assert_eq!(view.last_error.as_ref(), Some(&expected));
			proptest::prop_assert!(!serde_json::to_string(&view).unwrap().contains(&secret));
		}
	}
}
