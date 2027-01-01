use moq_ingest::config::Config;
use reqwest::{Method, StatusCode};
use tokio::net::TcpListener;

#[tokio::test]
async fn invalid_config_fails_before_binding_listeners() {
	let occupied = TcpListener::bind("127.0.0.1:0").await.unwrap();
	let check = async |mut config: Config, expected: &str| {
		config.rtmp.bind = occupied.local_addr().unwrap();
		let error = moq_ingest::start(config).await.err().expect("unexpected startup");
		let message = format!("{error:#}");
		assert!(message.contains(expected), "{message}");
	};
	for token in ["", "  \t"] {
		let mut config = Config::default();
		config.admin.token = Some(token.into());
		check(config, "admin.token").await;
	}

	for (target, reason) in [
		(
			"kind='rtmps', url='rtmps://host/app/key'",
			"unsupported target kind `rtmps` (expected `moq` or `rtmp`)",
		),
		(
			"kind='moq', url='https://relay', stream_key='key'",
			"stream_key is only valid for kind = \"rtmp\"",
		),
		(
			"kind='rtmp', url='rtmp://host/app/key', broadcast='live'",
			"broadcast is only valid for kind = \"moq\"",
		),
		(
			"kind='rtmp', url='rtmp://host/app/key', broadcast=''",
			"broadcast is only valid for kind = \"moq\"",
		),
		("kind='rtmp', url='relative'", "relative URL"),
		(
			"kind='moq', url=' https://relay'",
			"target URL must not contain whitespace",
		),
		(
			"kind='rtmp', url='rtmp:///app/key'",
			"RTMP target URL must include a host",
		),
		(
			"kind='rtmp', url='rtmps://host/app/key', stream_key='other'",
			"RTMP target URL must be rtmp[s]://host/<app> with a single app segment",
		),
		("kind='moq', url='rtmps://host/app/key'", "unsupported MoQ"),
		(
			"kind='moq', url='https://relay', broadcast='bad//path'",
			"invalid MoQ broadcast path",
		),
	] {
		let config: Config = toml::from_str(&format!(
			r#"
			[webhook]
			route_url = "https://router.example"
			[[routes]]
			stream_key = "*"
			targets = [
				{{ id='primary', kind='rtmp', url='rtmp://host/{{app}}/{{stream_key}}' }},
				{{ id='backup', role='standby', {target} }},
			]
		"#
		))
		.unwrap();
		check(config, &format!("routes[0].targets[1]: {reason}")).await;
	}
}

#[tokio::test]
async fn admin_auth_runs_before_body_extraction_and_leaves_healthz_open() {
	let mut config = Config::default();
	config.rtmp.bind = "127.0.0.1:0".parse().unwrap();
	config.admin.bind = "127.0.0.1:0".parse().unwrap();
	config.admin.token = Some("admin-secret".into());
	let ingest = moq_ingest::start(config).await.unwrap();
	let http = reqwest::Client::new();
	let base = format!("http://{}", ingest.admin_addr);
	let health = http.get(format!("{base}/healthz")).send().await.unwrap();
	assert_eq!(health.status(), StatusCode::OK);

	for (method, path) in [
		(Method::GET, "/metrics"),
		(Method::GET, "/v1/streams"),
		(Method::PUT, "/v1/streams/missing/targets"),
		(Method::DELETE, "/v1/streams/missing"),
		(Method::GET, "/v1/break-glass"),
		(Method::POST, "/v1/break-glass"),
		(Method::DELETE, "/v1/break-glass"),
	] {
		// Omit the body even for PUT and POST. JSON extraction would reject these with 415.
		let request = || http.request(method.clone(), format!("{base}{path}"));
		for attempt in [request(), request().bearer_auth("wrong-secret")] {
			let response = attempt.send().await.unwrap();
			assert_eq!(response.status(), StatusCode::UNAUTHORIZED, "{method} {path}");
			assert_eq!(
				response.json::<serde_json::Value>().await.unwrap(),
				serde_json::json!({"error": "missing or invalid bearer token"})
			);
		}
	}
	ingest.shutdown().await;
}

#[test]
fn healthcheck_and_check_config_are_mutually_exclusive() {
	let result = std::process::Command::new(env!("CARGO_BIN_EXE_moq-ingest"))
		.args(["--healthcheck", "--check-config"])
		.output()
		.unwrap();
	assert!(!result.status.success());
	let message = String::from_utf8_lossy(&result.stderr);
	assert!(
		message.contains("--healthcheck and --check-config cannot be used together"),
		"{message}"
	);
}
