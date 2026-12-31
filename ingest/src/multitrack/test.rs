use super::*;
use crate::config::Config;
use axum::http::HeaderMap;
use axum::response::{IntoResponse, Redirect};
use std::io::Write;
use tokio::net::TcpListener;

struct SharedWriter(Arc<std::sync::Mutex<Vec<u8>>>);
impl Write for SharedWriter {
	fn write(&mut self, bytes: &[u8]) -> std::io::Result<usize> {
		self.0.lock().unwrap().extend_from_slice(bytes);
		Ok(bytes.len())
	}
	fn flush(&mut self) -> std::io::Result<()> {
		Ok(())
	}
}

fn config() -> Config {
	toml::from_str(
		r#"
		rtmp.bind = "127.0.0.1:0"
		admin.bind = "127.0.0.1:0"
		admin.token = "private"
		[multitrack]
		bind = "127.0.0.1:0"
		app = "studio"
		ingest_urls = ["rtmps://example.org/studio", "rtmp://example.org/studio"]
		[[routes]]
		app = "studio"
		stream_key = "input-secret"
		targets = [{ id = "relay", kind = "moq", url = "https://example.org/show" }]
	"#,
	)
	.unwrap()
}

fn request() -> Value {
	json!({
		"service": "IVS", "schema_version": "2025-01-25", "authentication": "input-secret",
		"client": {"name": "obs-studio", "version": "33.0.3", "supported_codecs": ["h264", "av1"]},
		"capabilities": {"cpu": {"physical_cores": 8}, "memory": {"free": 1234},
			"system": {"name": "Windows", "armEmulation": false},
			"gpu": [{"vendor_id": 32902}, {"vendor_id": 4318, "future": "field"}]},
		"preferences": {
			"maximum_aggregate_bitrate": 8000, "maximum_video_tracks": null, "composition_gpu_index": 1,
			"audio_samples_per_sec": 48000, "audio_channels": 6, "vod_track_audio": false,
			"canvases": [{"width": 1920, "height": 1080, "canvas_width": 3840, "canvas_height": 2160,
				"framerate": {"numerator": 60000, "denominator": 1001}}]
		},
		"future": true
	})
}

#[test]
fn selects_encoders_for_obs_platforms() {
	for (os, vendor, expected) in [
		("Windows", 0x10de, "obs_nvenc_h264_tex"),
		("Windows", 0x1002, "h264_texture_amf"),
		("Windows", 0x8086, "obs_qsv11_v2"),
		("macOS", 0x106b, "com.apple.videotoolbox.videoencoder.ave.avc"),
		("Linux-based distribution", 0x10de, "obs_nvenc_h264_tex"),
		("Linux", 0x1002, "ffmpeg_vaapi_tex"),
		("Linux", 0x8086, "ffmpeg_vaapi_tex"),
		("other", 0x8086, "ffmpeg_vaapi_tex"),
		("Windows", 0xffff, "obs_x264"),
	] {
		let capabilities = Capabilities {
			system: System { name: os.into() },
			gpu: Some(vec![Gpu { vendor_id: vendor }]),
			..Default::default()
		};
		assert_eq!(select_encoder(&capabilities, None), expected);
		let encoder = settings(expected, 4000);
		assert_eq!(encoder["rate_control"], "CBR");
		assert_eq!(encoder["bf"], 0);
		assert_eq!(encoder["keyint_sec"], 2);
		assert_eq!(encoder["repeat_headers"], true);
		match expected {
			VIDEOTOOLBOX => assert_eq!(encoder["bframes"], false),
			"obs_nvenc_h264_tex" => assert_eq!(encoder["tune"], "ull"),
			"obs_qsv11_v2" => assert_eq!(encoder["latency"], "ultra-low"),
			"obs_x264" => assert_eq!(encoder["tune"], "zerolatency"),
			_ => {}
		}
	}
	assert_eq!(select_encoder(&Capabilities::default(), None), "obs_x264");
}

#[test]
fn caps_qsv_bitrate_at_mfx_u16_max() {
	let mut server = config().multitrack;
	server.max_aggregate_bitrate_kbps = 200_000;
	let mut data: PostData = serde_json::from_value(request()).unwrap();
	data.preferences.maximum_aggregate_bitrate = Some(200_000);
	data.preferences.maximum_video_tracks = Some(1);
	data.preferences.composition_gpu_index = Some(0);

	let qsv = builtin_config(&server, data).unwrap();
	assert_eq!(qsv.encoder_configurations.len(), 1);
	assert_eq!(qsv.encoder_configurations[0].encoder_type, "obs_qsv11_v2");
	assert_eq!(qsv.encoder_configurations[0].settings["bitrate"], 65_535);

	let mut data: PostData = serde_json::from_value(request()).unwrap();
	data.preferences.maximum_aggregate_bitrate = Some(200_000);
	data.preferences.maximum_video_tracks = Some(1);
	data.preferences.composition_gpu_index = Some(1);

	let nvenc = builtin_config(&server, data).unwrap();
	assert_eq!(nvenc.encoder_configurations.len(), 1);
	assert_eq!(nvenc.encoder_configurations[0].encoder_type, "obs_nvenc_h264_tex");
	assert_eq!(nvenc.encoder_configurations[0].settings["bitrate"], 100_000);
}

#[test]
fn budgets_even_sizes_and_all_audio_at_boundaries() {
	let mut server = config().multitrack;
	for vod in [false, true] {
		for tracks in [0, 1, 2, 3, 10, u32::MAX] {
			for limit in [0, 128, 129, 177, 178, 228, 306, 8000, 12000, u64::MAX] {
				for server_limit in [7100, u64::MAX] {
					server.max_aggregate_bitrate_kbps = server_limit;
					let prefs = Preferences {
						maximum_aggregate_bitrate: Some(limit),
						maximum_video_tracks: Some(tracks),
						vod_track_audio: vod,
						audio_channels: 0,
						..Default::default()
					};
					let result = builtin_config(
						&server,
						PostData {
							preferences: prefs,
							..Default::default()
						},
					);
					let budget = limit.min(server_limit);
					if tracks == 0 || budget < (if vod { 256 } else { 128 }) + 50 {
						assert!(result.is_err());
						continue;
					}
					let config = result.unwrap();
					let videos = config.encoder_configurations;
					assert_eq!(videos[0].height, 1080);
					assert_eq!(videos[0].framerate.unwrap().numerator, 30);
					assert!(videos.len() <= tracks.min(3) as usize);
					assert!(videos.windows(2).all(|pair| pair[0].height > pair[1].height));
					let audio = config.audio_configurations;
					assert_eq!(audio.live[0].channels, 1);
					assert_eq!(audio.vod.is_some(), vod);
					let mut sum = 0;
					for track in audio.live.into_iter().chain(audio.vod.into_iter().flatten()) {
						sum += track.settings["bitrate"].as_u64().unwrap();
					}
					for video in videos {
						let kbps = video.settings["bitrate"].as_u64().unwrap();
						assert!(kbps >= 50);
						sum += kbps;
					}
					assert!(sum <= budget);
				}
			}
		}
	}
}

async fn post_config(server: &crate::RunningServer, data: Value) -> Value {
	let url = format!("http://{}/v1/multitrack-config", server.multitrack_addr.unwrap());
	let response = reqwest::Client::new().post(url).json(&data).send().await.unwrap();
	assert_eq!(response.status(), StatusCode::OK);
	assert_eq!(response.headers()[header::CACHE_CONTROL], "no-store");
	response.json().await.unwrap()
}

#[tokio::test]
async fn public_listener_authenticates_and_limits_requests_separately_from_admin() {
	let server = crate::start(config()).await.unwrap();
	let base = format!("http://{}", server.multitrack_addr.unwrap());
	let http = reqwest::Client::new();
	assert_eq!(
		http.get(format!("{base}/healthz")).send().await.unwrap().status(),
		StatusCode::OK
	);
	assert_eq!(
		http.get(format!("{base}/metrics")).send().await.unwrap().status(),
		StatusCode::NOT_FOUND
	);
	assert_eq!(
		http.post(format!("http://{}/v1/multitrack-config", server.admin_addr))
			.json(&request())
			.send()
			.await
			.unwrap()
			.status(),
		StatusCode::NOT_FOUND
	);
	let mut raw = request();
	let config = post_config(&server, raw.clone()).await;
	assert_eq!(config["status"]["result"], "success");
	assert_eq!(
		config["meta"],
		json!({"service":"IVS","schema_version":"2025-01-25","config_id":""})
	);
	assert_eq!(
		config["ingest_endpoints"],
		json!([
			{"protocol":"RTMPS","url_template":"rtmps://example.org/studio/{stream_key}"},
			{"protocol":"RTMP","url_template":"rtmp://example.org/studio/{stream_key}"}
		])
	);
	assert_eq!(
		config["audio_configurations"],
		json!({"live":[{"track_id":0,"codec":"aac","channels":2,"settings":{"bitrate":128}}]})
	);
	let videos = config["encoder_configurations"].as_array().unwrap();
	assert_eq!(videos.len(), 3);
	let mut sum = 128;
	for (video, (width, height)) in videos.iter().zip([(1920, 1080), (1280, 720), (852, 480)]) {
		assert_eq!(video["width"], width);
		assert_eq!(video["height"], height);
		assert_eq!(video["type"], "obs_nvenc_h264_tex");
		assert_eq!(video["framerate"], raw["preferences"]["canvases"][0]["framerate"]);
		sum += video["settings"]["bitrate"].as_u64().unwrap();
	}
	assert!((7998..=8000).contains(&sum)); // at most two Kbps lost by flooring three shares
	assert!(!config.to_string().contains("input-secret"));
	for key in ["", " ", "denied-secret"] {
		raw["authentication"] = json!(key);
		let error = post_config(&server, raw.clone()).await;
		assert_eq!(error["status"]["result"], "error");
		assert!(!error.to_string().contains("denied-secret"));
	}
	let oversized = http
		.post(format!("{base}/v1/multitrack-config"))
		.json(&json!({"extra":"x".repeat(65536)}))
		.send()
		.await
		.unwrap();
	assert_eq!(oversized.status(), StatusCode::PAYLOAD_TOO_LARGE);
	server.shutdown().await;
}

#[tokio::test]
async fn webhook_preserves_extensions_and_never_logs_credentials_or_follows_redirects() {
	// Tracing caches callsite interest process-wide. Isolate registration from
	// other tests that start the same server without a subscriber.
	if std::env::var_os("INGEST_LOG_TEST_CHILD").is_none() {
		let status = std::process::Command::new(std::env::current_exe().unwrap())
			.args([
				"--exact",
				"multitrack::test::webhook_preserves_extensions_and_never_logs_credentials_or_follows_redirects",
			])
			.env("INGEST_LOG_TEST_CHILD", "1")
			.status()
			.unwrap();
		assert!(status.success());
		return;
	}
	let logs = Arc::new(std::sync::Mutex::new(Vec::<u8>::new()));
	let writer = logs.clone();
	let subscriber = tracing_subscriber::fmt()
		.with_max_level(tracing::Level::DEBUG)
		.with_writer(move || SharedWriter(writer.clone()))
		.finish();
	let _guard = tracing::subscriber::set_default(subscriber);
	let mut cfg = config();
	let mut reply = json!(builtin_config(&cfg.multitrack, PostData::deserialize(request()).unwrap()).unwrap());
	reply["meta"]["config_id"] = json!("test-id");
	reply["ingest_endpoints"][0]["authentication"] = json!("output-secret");
	reply["encoder_configurations"][0]["gpu_scale_type"] = json!("OBS_SCALE_AREA");
	let expected = reply.clone();
	let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let url = format!("http://{}", listener.local_addr().unwrap());
	let app = AxumRouter::new()
		.route(
			"/route",
			post(async |Json(body): Json<Value>| {
				assert_eq!(body["app"], "studio");
				assert!(body["peer"].as_str().unwrap().starts_with("127.0.0.1:"));
				if body["stream_key"] == "input-secret" {
					return (StatusCode::FORBIDDEN, Json(json!({})));
				}
				(StatusCode::OK, Json(json!({"allow":true})))
			}),
		)
		.route(
			"/config",
			post(move |headers: HeaderMap, Json(body): Json<Value>| {
				let mut reply = reply.clone();
				async move {
					assert_eq!(headers["authorization"], "Bearer hook-secret");
					match body["authentication"].as_str().unwrap() {
						"allowed-secret" => {
							let mut expected = request();
							expected["authentication"] = json!("allowed-secret");
							assert_eq!(body, expected);
						}
						"redirect" => return Redirect::temporary("/leak").into_response(),
						"upstream" => return StatusCode::BAD_GATEWAY.into_response(),
						"syntax" => return "body-secret".into_response(),
						"size" => return "body-secret".repeat(BODY_LIMIT / 10).into_response(),
						"schema" => reply["status"]["result"] = json!("body-secret"),
						"bad" => reply["ingest_endpoints"][0]["url_template"] = json!("https://example.org/secret"),
						"error" => reply = json!({"status":{"result":"error","html_en_us":"Service offline"}}),
						_ => panic!("unexpected delegation"),
					}
					Json(reply).into_response()
				}
			}),
		)
		.route(
			"/leak",
			post(async || Json(json!({"status":{"result":"error","html_en_us":"redirect followed"}}))),
		);
	let webhook = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	cfg.webhook.route_url = Some(format!("{url}/route").parse().unwrap());
	cfg.webhook.bearer_token = Some("hook-secret".into());
	cfg.webhook.fallback_to_static = true;
	cfg.multitrack.ingest_urls.clear();
	cfg.multitrack.config_webhook_url = Some(format!("{url}/config?key=url-secret").parse().unwrap());
	let server = crate::start(cfg).await.unwrap();
	for key in [
		"allowed-secret",
		"input-secret",
		"redirect",
		"upstream",
		"syntax",
		"size",
		"schema",
		"bad",
		"error",
	] {
		let mut raw = request();
		raw["authentication"] = json!(key);
		let reply = post_config(&server, raw).await;
		if key == "allowed-secret" {
			assert_eq!(reply, expected);
		} else {
			assert_eq!(reply["status"]["result"], "error");
			let message = reply["status"]["html_en_us"].as_str().unwrap();
			assert_ne!(message, "redirect followed");
			if key == "error" {
				assert_eq!(message, "Service offline");
			}
			if key == "input-secret" {
				assert!(message.contains("rejected"));
			}
		}
	}
	server.shutdown().await;
	webhook.abort();
	let logs = String::from_utf8(logs.lock().unwrap().clone()).unwrap();
	assert!(logs.contains("moq-ingest listening"));
	for hint in [
		"HTTP 307",
		"HTTP 502",
		"invalid JSON",
		"exceeds 64 KiB",
		"invalid GoLiveConfig schema",
		"ingest_endpoints",
	] {
		assert!(
			logs.lines().any(|line| line.contains("WARN") && line.contains(hint)),
			"missing {hint}"
		);
	}
	for secret in [
		"input-secret",
		"allowed-secret",
		"output-secret",
		"hook-secret",
		"body-secret",
		"url-secret",
		"example.org/secret",
	] {
		assert!(!logs.contains(secret));
	}
}

#[tokio::test]
async fn slow_config_webhook_respects_both_deadlines() {
	for (timeout_ms, expected) in [(1000, 1000), (9000, 4000)] {
		let mut cfg = config();
		cfg.webhook.timeout_ms = timeout_ms;
		let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
		cfg.multitrack.config_webhook_url =
			Some(format!("http://{}/", listener.local_addr().unwrap()).parse().unwrap());
		let server = crate::start(cfg).await.unwrap();
		let task = tokio::spawn(async move {
			let (_socket, _) = listener.accept().await.unwrap();
			tokio::time::pause();
			tokio::time::advance(Duration::from_millis(expected)).await;
			std::future::pending::<()>().await;
		});
		let reply = post_config(&server, request()).await;
		assert_eq!(reply["status"]["result"], "error");
		task.abort();
		tokio::time::resume();
		server.shutdown().await;
	}
}

#[tokio::test]
async fn routing_outages_are_distinct_from_invalid_approvals_and_denials() {
	let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let addr = listener.local_addr().unwrap();
	let app = AxumRouter::new().route(
		"/",
		post(
			async |Json(body): Json<Value>| match body["stream_key"].as_str().unwrap() {
				"status" => StatusCode::SERVICE_UNAVAILABLE.into_response(),
				"html" => "<html>maintenance</html>".into_response(),
				"array" => Json(json!([])).into_response(),
				"missing" => Json(json!({})).into_response(),
				"wrong" => Json(json!({"allow":"yes"})).into_response(),
				"oversize" | "limit" => {
					let mut reply = r#"{"allow":false}"#.to_owned();
					let size = BODY_LIMIT + usize::from(body["stream_key"] == "oversize");
					reply.push_str(&" ".repeat(size - reply.len()));
					reply.into_response()
				}
				"bad-id" => Json(json!({"allow":true,"stream_id":"a/b"})).into_response(),
				"bad-reason" => Json(json!({"allow":true,"reason":123})).into_response(),
				"bad-list" => Json(json!({"allow":true,"targets":false})).into_response(),
				"bad-target" => Json(json!({"allow":true,"targets":[{}]})).into_response(),
				_ => unreachable!(),
			},
		),
	);
	let task = tokio::spawn(async move { axum::serve(listener, app).await.unwrap() });
	for fallback in [false, true] {
		let mut cfg = config();
		cfg.routes[0].stream_key = "*".into();
		cfg.webhook.route_url = Some(format!("http://{addr}/").parse().unwrap());
		cfg.webhook.fallback_to_static = fallback;
		let server = crate::start(cfg).await.unwrap();
		for key in [
			"status",
			"html",
			"array",
			"missing",
			"wrong",
			"oversize",
			"limit",
			"bad-id",
			"bad-reason",
			"bad-list",
			"bad-target",
		] {
			let mut raw = request();
			raw["authentication"] = json!(key);
			let reply = post_config(&server, raw).await;
			let decision = server.router.resolve("studio", key, None, addr).await;
			if key == "limit" {
				assert!(!decision.unwrap().allow);
				assert!(
					reply["status"]["html_en_us"]
						.as_str()
						.unwrap()
						.starts_with("Stream key rejected.")
				);
				continue;
			}
			if key.starts_with("bad-") {
				assert!(decision.is_err(), "{key}");
			} else if fallback {
				assert_eq!(decision.unwrap().targets[0].id, "relay");
				assert_eq!(reply["status"]["result"], "success", "{key}");
				continue;
			} else {
				assert_eq!(decision.unwrap().reason.as_deref(), Some("routing service unavailable"));
			}
			assert_eq!(reply["status"]["html_en_us"], "Routing service unavailable.", "{key}");
		}
		server.shutdown().await;
	}
	task.abort();
}

#[tokio::test]
async fn slow_routing_allows_fallback_before_the_obs_deadline() {
	for fallback in [false, true] {
		let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
		let mut cfg = config();
		cfg.webhook.timeout_ms = 5000;
		cfg.webhook.route_url = Some(format!("http://{}/", listener.local_addr().unwrap()).parse().unwrap());
		cfg.webhook.fallback_to_static = fallback;
		let server = crate::start(cfg).await.unwrap();
		let task = tokio::spawn(async move {
			let (_socket, _) = listener.accept().await.unwrap();
			tokio::time::pause();
			tokio::time::advance(Duration::from_millis(3500)).await;
			std::future::pending::<()>().await;
		});
		let reply = post_config(&server, request()).await;
		task.abort();
		tokio::time::resume();
		if fallback {
			assert_eq!(reply["status"]["result"], "success");
		} else {
			assert_eq!(reply["status"]["html_en_us"], "Routing service unavailable.");
		}
		server.shutdown().await;
	}
}

use proptest::prelude::*;

fn dimension() -> impl Strategy<Value = u32> {
	prop_oneof![3 => 32..=16384u32, 1 => any::<u32>(), 1 => 0..=33u32]
}

fn bitrate() -> impl Strategy<Value = u64> {
	prop_oneof![any::<u64>(), 0..=512u64, 1..=100_000u64, Just(u64::MAX)]
}

proptest! {
	#![proptest_config(crate::test::cases())]
	#[test]
	fn generated_ladders_fit_both_limits_and_hide_authentication(
		secret in crate::test::secret(),
		(width,height) in (dimension(), dimension()),
		(num,den) in (prop_oneof![4 => any::<u32>(), 1 => Just(0u32)], prop_oneof![4 => any::<u32>(), 1 => Just(0u32)]),
		os in prop::sample::select(vec!["Windows","macOS","Linux"]),
		vendors in prop::option::of(prop::collection::vec(prop_oneof![any::<u32>(), Just(0x10deu32), Just(0x1002u32), Just(0x8086u32)],0..8)),
		gpu in prop::option::of(prop_oneof![0..8usize, any::<usize>()]),
		vod in any::<bool>(),
		(server_rate,client_rate) in (bitrate(),prop::option::of(bitrate())),
		(server_tracks,client_tracks) in (1..=10u32,prop::option::of(prop_oneof![0..=10u32,any::<u32>()])),
	) {
		let config = MultitrackConfig {
			max_aggregate_bitrate_kbps: server_rate,
			max_video_tracks: server_tracks,
			ingest_urls: vec!["rtmps://example.org/live".parse().unwrap()],
			..Default::default()
		};
		let data: PostData = serde_json::from_value(json!({
			"authentication": secret,
			"capabilities":{"system":{"name": os}, "gpu": vendors.map(|v| v.into_iter().map(|id| json!({"vendor_id": id})).collect::<Vec<_>>())},
			"preferences":{
				"composition_gpu_index":gpu, "vod_track_audio":vod,
				"maximum_aggregate_bitrate":client_rate, "maximum_video_tracks":client_tracks,
				"canvases":[{"width":width, "height":height, "framerate":{"numerator":num,"denominator":den}}]
			}
		})).unwrap();
		let tracks = server_tracks.min(client_tracks.unwrap_or(u32::MAX));
		let budget = server_rate.min(client_rate.unwrap_or(u64::MAX));
		let result = builtin_config(&config, data);
		// At the minimum width, fitting an odd height to the next lower
		// even row also scales the width below the OBS minimum (e.g. 32x2175).
		let fits = (32..=16384).contains(&width) && (32..=16384).contains(&height)
			&& !(width == 32 && height % 2 == 1)
			&& num > 0 && den > 0 && tracks > 0
			&& budget >= MIN_VIDEO_KBPS + AAC_KBPS * (1 + u64::from(vod));
		prop_assert_eq!(result.is_ok(), fits);
		match result {
			Err(err) => prop_assert!(!err.contains(&secret)),
			Ok(ladder) => {
				prop_assert!(!serde_json::to_string(&ladder).unwrap().contains(&secret));
				prop_assert!((1..=tracks as usize).contains(&ladder.encoder_configurations.len()));
				let audio = ladder.audio_configurations;
				let mut total = 0u128;
				for track in audio.live.into_iter().chain(audio.vod.into_iter().flatten()) {
					total += u128::from(track.settings["bitrate"].as_u64().unwrap());
				}
				for video in ladder.encoder_configurations {
					prop_assert!(valid_size(video.width, video.height));
					prop_assert_eq!((video.width % 2, video.height % 2), (0, 0));
					prop_assert_eq!(&video.settings["rate_control"], "CBR");
					let rate = video.settings["bitrate"].as_u64().unwrap();
					prop_assert!(rate > 0);
					total += u128::from(rate);
				}
				prop_assert!(total <= u128::from(budget));
			}
		}
	}
}
