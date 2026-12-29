//! Parse every shipped config and expand its static routes the way a live publish would.

use std::path::PathBuf;

use moq_ingest::config::Config;
use moq_ingest::router::Router;
use moq_ingest::target::{Destination, TargetRole};

fn ingest_dir() -> PathBuf {
	PathBuf::from(std::env::var_os("CARGO_MANIFEST_DIR").expect("cargo sets CARGO_MANIFEST_DIR for tests"))
}

fn load(path: &std::path::Path) -> Config {
	let text = std::fs::read_to_string(path).unwrap_or_else(|err| panic!("read {}: {err}", path.display()));
	let config: Config = toml::from_str(&text).unwrap_or_else(|err| panic!("parse {}: {err}", path.display()));
	config
		.validate()
		.unwrap_or_else(|err| panic!("validate {}: {err:#}", path.display()));
	config
}

fn router(config: &Config) -> std::sync::Arc<Router> {
	assert!(config.webhook.route_url.is_none(), "examples use static routes");
	// Built like `moq_ingest::start` so reqwest gets moq-tokio's rustls provider; no request is sent.
	let tls = moq_tokio::connect::Config::default().tls.build().unwrap();
	let http = reqwest::Client::builder().use_preconfigured_tls(tls).build().unwrap();
	Router::new(config.routes.clone(), config.webhook.clone(), http)
}

/// Expected provider leg: `(dial URL, stream key, redacted endpoint)`.
fn provider(name: &str) -> (&'static str, &'static str, &'static str) {
	match name {
		"ivs.toml" => (
			"rtmps://REPLACE-WITH-INGEST-ID.global-contribute.live-video.net:443/app",
			"sk_REGION_REPLACE_WITH_STREAM_KEY",
			"rtmps://REPLACE-WITH-INGEST-ID.global-contribute.live-video.net:443/app",
		),
		"mux.toml" => (
			"rtmps://global-live.mux.com:443/app",
			"REPLACE_WITH_MUX_STREAM_KEY",
			"rtmps://global-live.mux.com:443/app",
		),
		"cloudflare-stream.toml" => (
			"rtmps://live.cloudflare.com:443/live",
			"REPLACE_WITH_LIVE_INPUT_STREAM_KEY",
			"rtmps://live.cloudflare.com:443/live",
		),
		other => panic!("add expectations for examples/{other}"),
	}
}

#[tokio::test]
async fn provider_examples_route_one_channel_to_moq_and_the_provider() {
	let peer = "203.0.113.10:50000".parse().unwrap();
	let mut names = Vec::new();
	for entry in std::fs::read_dir(ingest_dir().join("examples")).unwrap() {
		let path = entry.unwrap().path();
		if path.extension().is_none_or(|ext| ext != "toml") {
			continue;
		}
		let name = path.file_name().unwrap().to_string_lossy().into_owned();
		let config = load(&path);
		assert!(config.admin.token.is_some(), "{name}: admin API must require a token");
		let router = router(&config);
		let [route] = config.routes.as_slice() else {
			panic!("{name}: expected exactly one static route");
		};
		let app = route.app.as_deref().unwrap();
		let key = route.stream_key.as_str();
		assert_ne!(
			key, "*",
			"{name}: a fixed provider key must not sit behind a wildcard route"
		);

		let rejected = router.resolve(app, "some-other-key", None, peer).await.unwrap();
		assert!(!rejected.allow, "{name}: unmatched incoming keys must be rejected");

		let decision = router.resolve(app, key, None, peer).await.unwrap();
		assert!(decision.allow, "{name}");
		let [moq, rtmp] = decision.targets.as_slice() else {
			panic!("{name}: expected a MoQ and an RTMP target");
		};
		assert_eq!(moq.role, TargetRole::Active, "{name}");
		assert_eq!(rtmp.role, TargetRole::Active, "{name}");
		assert_eq!(
			(moq.effective_group(), rtmp.effective_group()),
			("moq", "rtmp"),
			"{name}"
		);

		let Destination::Moq { broadcast, .. } = &moq.destination else {
			panic!("{name}: first target must be MoQ");
		};
		assert!(
			!broadcast.contains(key),
			"{name}: MoQ broadcast must not expose the ingest key"
		);
		assert!(!moq.destination.redacted_endpoint().contains("jwt"), "{name}");

		let (dial, stream_key, redacted) = provider(&name);
		let (got_dial, got_key) = rtmp.destination.resolve_rtmp().unwrap();
		assert_eq!(got_dial.as_str(), dial, "{name}");
		assert_eq!(got_key, stream_key, "{name}");
		assert!(
			!broadcast.contains(&got_key),
			"{name}: MoQ broadcast must not expose the provider key"
		);
		assert_eq!(rtmp.destination.redacted_endpoint(), redacted, "{name}");
		names.push(name);
	}
	names.sort();
	assert_eq!(names, ["cloudflare-stream.toml", "ivs.toml", "mux.toml"]);
}

#[tokio::test]
async fn default_example_config_routes_one_channel() {
	let peer = "203.0.113.10:50000".parse().unwrap();
	let config = load(&ingest_dir().join("config.example.toml"));
	let router = router(&config);
	let [route] = config.routes.as_slice() else {
		panic!("config.example.toml: expected exactly one static route");
	};
	let app = route.app.as_deref().unwrap();
	let key = route.stream_key.as_str();
	assert_ne!(key, "*", "the default route must not accept any key");

	let rejected = router.resolve(app, "some-other-key", None, peer).await.unwrap();
	assert!(!rejected.allow, "unmatched incoming keys must be rejected");

	let decision = router.resolve(app, key, None, peer).await.unwrap();
	assert!(decision.allow);
	let Some(Destination::Moq { broadcast, .. }) = decision
		.targets
		.iter()
		.map(|target| &target.destination)
		.find(|destination| matches!(destination, Destination::Moq { .. }))
	else {
		panic!("config.example.toml has a MoQ target");
	};
	assert!(!broadcast.contains(key), "MoQ broadcast must not expose the ingest key");

	let rtmp = decision
		.targets
		.iter()
		.find(|target| matches!(target.destination, Destination::Rtmp { .. }))
		.expect("config.example.toml has an RTMP backup target");
	let (_, backup_key) = rtmp.destination.resolve_rtmp().unwrap();
	assert_ne!(backup_key, key, "the backup leg uses its own provider key");
	assert!(
		!broadcast.contains(&backup_key),
		"MoQ broadcast must not expose the provider key"
	);
	assert!(!rtmp.destination.redacted_endpoint().contains(&backup_key));
}

#[test]
fn dual_active_demo_config_is_valid() {
	load(&ingest_dir().join("demo/dual-active.toml"));
}
