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

mod cloudformation {
	use std::process::Command;

	use regex_lite::Regex;
	use yaml_rust2::{Yaml, YamlLoader};

	use super::*;

	fn template() -> Yaml {
		let yaml = include_str!("../../deploy/aws/cloudformation.yaml");
		assert!(yaml.contains("Fn::Base64: !Sub |"));
		YamlLoader::load_from_str(yaml).unwrap().remove(0)
	}

	fn user_data(stack: &Yaml) -> &str {
		stack["Resources"]["LaunchTemplate"]["Properties"]["LaunchTemplateData"]["UserData"]["Fn::Base64"]
			.as_str()
			.unwrap()
	}

	fn pattern(stack: &Yaml, name: &str) -> Regex {
		Regex::new(stack["Parameters"][name]["AllowedPattern"].as_str().unwrap()).unwrap()
	}

	#[test]
	fn boot_script_uses_declared_substitutions_and_checks_config_before_start() {
		let stack = template();
		let script = user_data(&stack);
		for suffix in script.split("${").skip(1) {
			let (name, _) = suffix.split_once('}').expect("unterminated !Sub");
			assert!(
				name.starts_with('!') || name == "AWS::Region" || !stack["Parameters"][name].is_badvalue(),
				"unknown !Sub {name}"
			);
		}
		let (_, after_check) = script
			.split_once("/usr/local/bin/moq-ingest --config /etc/moq-ingest/config.toml --check-config")
			.unwrap();
		assert!(after_check.contains("systemctl enable --now moq-ingest.service"));
		assert!(
			Command::new("bash")
				.args(["-n", "-c", script])
				.status()
				.unwrap()
				.success()
		);
	}

	// Execute only a pure function from UserData, with no boot-time side effects.
	fn function<'a>(stack: &'a Yaml, name: &str) -> &'a str {
		let (_, body) = user_data(stack).split_once(&format!("{name}() {{\n")).unwrap();
		body.split_once("\n}\n").unwrap().0
	}

	#[test]
	fn binary_url_checks_scheme_and_detects_archives_before_query_strings() {
		let stack = template();
		let binary = pattern(&stack, "BinaryUrl");
		assert!(binary.is_match(""));
		for url in ["http://example.org/file", "file:///bin/id", "s3://"] {
			assert!(!binary.is_match(url));
		}
		for c in " \n\r\t\"'`\\$".chars() {
			assert!(!binary.is_match(&format!("https://example.org/a{c}b")));
		}
		for (url, archive) in [
			("https://example.org/bin.tar.gz?download=1&v=2", true),
			("s3://bucket/bin.tar.gz", true),
			("https://example.org/bin?name=file.tar.gz", false),
			("s3://bucket/bin", false),
		] {
			assert!(binary.is_match(url));
			let status = Command::new("bash")
				.args(["-c", function(&stack, "is_tarball"), "test", url])
				.status()
				.unwrap();
			assert_eq!(status.code(), Some(if archive { 0 } else { 1 }), "{url}");
		}
	}

	fn render(stack: &Yaml, values: &[(&str, &str)]) -> (Config, toml::Value) {
		let mut script = String::from("set -euo pipefail\nid() { touch expanded; }\naws() { exit 1; }\n");
		let mut rest = function(stack, "render_config");
		while let Some((prefix, sub)) = rest.split_once("${") {
			script.push_str(prefix);
			let (name, suffix) = sub.split_once('}').unwrap();
			rest = suffix;
			let value = match name {
				"AWS::Region" => "us-east-1",
				_ => values.iter().find(|(key, _)| *key == name).map_or_else(
					|| stack["Parameters"][name]["Default"].as_str().unwrap(),
					|(_, value)| *value,
				),
			};
			script.push_str(value);
		}
		script.push_str(rest);
		let dir = tempfile::tempdir().unwrap();
		let path = dir.path().join("config.toml");
		let status = Command::new("bash")
			.current_dir(dir.path())
			.args(["-c", &script])
			.stdout(std::fs::File::create(&path).unwrap())
			.status()
			.unwrap();
		assert!(status.success());
		assert!(!dir.path().join("expanded").exists());
		let raw = std::fs::read_to_string(&path).unwrap();
		(load(&path), toml::from_str(&raw).unwrap())
	}

	#[test]
	fn inline_config_preserves_shell_and_toml_metacharacters() {
		let stack = template();
		let secret = r#"$HOME$(id)`id`'"\\\n=tail\"#;
		// Target URLs reject raw backslashes. The other values still cover escaping them.
		let encoded = secret.replace('\\', "%5C");
		let moq = format!("https://example.org/live?jwt={encoded}");
		let rtmp = format!("rtmps://example.org/live/key?token={encoded}");
		let event = format!("https://example.org/event?v={secret}");
		let route = format!("https://example.org/route?v={secret}");
		let broadcast = r#"live/$HOME$(id)`id`'"\\channel"#;
		let values = [
			("AdminToken", secret),
			("WebhookBearerToken", secret),
			("IngestStreamKey", secret),
			("MoqTargetUrl", &moq),
			("MoqTargetBroadcast", broadcast),
			("RtmpBackupUrl", &rtmp),
			("EventWebhookUrl", &event),
		];
		for (name, value) in values.into_iter().chain([("RouteWebhookUrl", route.as_str())]) {
			let allowed = pattern(&stack, name);
			assert!(allowed.is_match(value), "{name}");
			for c in ['\n', '\r', '\t', '\x7f'] {
				assert!(!allowed.is_match(&format!("{value}{c}SETTINGS")), "{name}");
			}
			if ["MoqTargetUrl", "RtmpBackupUrl"].contains(&name) {
				for c in [' ', '\\', '#'] {
					assert!(!allowed.is_match(&format!("{value}{c}")), "{name}");
				}
			}
		}
		let (config, raw) = render(&stack, &values);
		assert_eq!(config.admin.token.as_deref(), Some(secret));
		assert_eq!(config.webhook.bearer_token.as_deref(), Some(secret));
		// URL parsing can percent-encode quotes, so compare webhook strings before normalization.
		assert_eq!(raw["webhook"]["event_url"].as_str(), Some(event.as_str()));
		let [channel] = &config.routes[..] else {
			panic!("expected one route")
		};
		assert_eq!(channel.stream_key, secret);
		let [primary, backup] = &channel.targets[..] else {
			panic!("expected two targets")
		};
		assert_eq!(primary.url, moq);
		assert_eq!(primary.broadcast.as_deref(), Some(broadcast));
		assert_eq!(backup.url, rtmp);
		assert_eq!(backup.role, TargetRole::Standby);

		let mut webhook = values.to_vec();
		webhook.push(("RouteWebhookUrl", &route));
		let (config, raw) = render(&stack, &webhook);
		assert!(config.routes.is_empty());
		assert_eq!(raw["webhook"]["route_url"].as_str(), Some(route.as_str()));
	}

	#[test]
	fn full_config_requires_single_line_base64_and_overrides_inline_values() {
		let stack = template();
		let allowed = pattern(&stack, "ConfigTomlBase64");
		let encoded = "W2FkbWluXQp0b2tlbiA9ICIkSE9NRSI=";
		assert!(allowed.is_match(encoded));
		for bad in ["$(id)", "YQ=", "YQ==\n", "YQ==YQ=="] {
			assert!(!allowed.is_match(bad));
		}
		let (config, _) = render(&stack, &[("ConfigTomlBase64", encoded), ("AdminToken", "ignored")]);
		assert_eq!(config.admin.token.as_deref(), Some("$HOME"));
	}
}
