use moq_ingest::config::Config;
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
		("kind='rtmps', url='rtmps://host/app/key'", "unsupported target kind"),
		("kind='rtmp', url='bad url'", "relative URL"),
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
