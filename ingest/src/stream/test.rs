use super::*;
use std::time::Duration;

#[tokio::test(start_paused = true)]
async fn stalled_publish_and_play_rejections_release_the_connection() {
	for play in [false, true] {
		// Let the client pipeline its handshake. A one-byte receive window
		// blocks either reply as soon as the client stops reading.
		let (send, input) = tokio::io::duplex(4096);
		let (output, receive) = tokio::io::duplex(1);
		let client = tokio::io::join(receive, send);
		let server = tokio::io::join(input, output);
		let url = "rtmp://localhost/live".parse().unwrap();
		let client = moq_rtmp::Client::with_stream(client, &url).await.unwrap();
		let mut request = std::pin::pin!(async {
			if play {
				let origin = moq_tokio::origin::spawn();
				let path = moq_net::Path::try_from("cam").unwrap();
				client.pull(moq_rtmp::Pull::new("key", &origin, path)).await.unwrap();
			} else {
				client.forward("key").await.unwrap();
			}
		});
		let peer = "127.0.0.1:1935".parse().unwrap();
		let pending = tokio::select! {
			req = moq_rtmp::Request::handshake(server, peer) => req.unwrap().unwrap(),
			_ = &mut request => panic!("client finished before rejection"),
		};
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
		let spec = serde_json::from_str(r#"{"id":"out","kind":"rtmp","url":"rtmp://localhost/live/key"}"#).unwrap();
		let mut target = RunningTarget {
			tx,
			shutdown_tx,
			handle: tokio::spawn(async move {
				use tokio::io::AsyncWriteExt;
				writer.write_all(&[1, 2]).await.unwrap();
				drop(rx);
			}),
			status: TargetStatus::new(spec, TargetState::Connected),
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
