use super::Config;

#[test]
fn unknown_keys_are_errors_at_every_level() {
	for (section, typo) in [
		("", "route"),
		("[rtmp]", "max_stream"),
		("[rtmp.tls]", "certificate"),
		("[admin]", "tokens"),
		("[failover]", "failover_after"),
		("[moq]", "tls_disable_verification"),
		("[webhook]", "route-url"),
		("[multitrack]", "max_tracks"),
		("[[routes]]", "streamkey"),
		("[[routes]]\nstream_key = '*'\n[[routes.targets]]", "streamkey"),
		("[[routes]]\nstream_key = '*'\n[[routes.targets]]", "required"),
	] {
		let error = toml::from_str::<Config>(&format!("{section}\n{typo} = 'typo'")).unwrap_err();
		assert!(error.message().contains(&format!("unknown field `{typo}`")), "{error}");
	}
}

#[test]
fn multitrack_validation_requires_matching_urls_and_limits() {
	for entry in [
		"max_video_tracks = 0",
		"max_video_tracks = 11",
		"max_aggregate_bitrate_kbps = 0",
		"app = 'bad app'",
		"app = 'live/extra'",
		"app = ''",
		"config_webhook_url = 'rtmp://host/live'",
		"ingest_urls = ['rtmp:///live']",
		"ingest_urls = ['rtmp://host/live/key']",
		"ingest_urls = ['rtmp://host/live?password=x']",
		"ingest_urls = ['rtmp://user@host/live']",
		"ingest_urls = ['rtmp://host//live']",
	] {
		let config: Config = toml::from_str(&format!("[multitrack]\n{entry}")).unwrap();
		assert!(config.validate().is_err(), "{entry}");
	}
	assert!(toml::from_str::<Config>("multitrack.ingest_urls = ['rtmp://example.org/live ']").is_err());
	let mut config = Config::default();
	config.multitrack.bind = Some("127.0.0.1:8081".parse().unwrap());
	assert!(config.validate().unwrap_err().to_string().contains("ingest_urls"));
	config.multitrack.ingest_urls = vec!["rtmps://example.test/live".parse().unwrap()];
	config.validate().unwrap();
	config
		.multitrack
		.ingest_urls
		.push("rtmps://other.test/live".parse().unwrap());
	assert!(config.validate().unwrap_err().to_string().contains("duplicate schemes"));
	config.multitrack.ingest_urls = vec!["rtmps://example.test/other".parse().unwrap()];
	assert!(config.validate().unwrap_err().to_string().contains("matching"));
	config.multitrack.ingest_urls = vec!["https://example.test/live".parse().unwrap()];
	assert!(config.validate().unwrap_err().to_string().contains("rtmp://"));
}

#[test]
fn static_routes_require_an_explicit_key_and_targets() {
	let error = toml::from_str::<Config>("[[routes]]\ntargets = []").unwrap_err();
	assert!(error.message().contains("missing field `stream_key`"), "{error}");

	for (key, field) in [("", "stream_key"), ("  ", "stream_key"), ("*", "targets")] {
		let config: Config = toml::from_str(&format!("[[routes]]\nstream_key = '{key}'\ntargets = []")).unwrap();
		let error = config.validate().unwrap_err();
		assert!(error.to_string().contains(&format!("routes[0].{field}")), "{error}");
	}
}

#[test]
fn accepts_broadcast_in_relay_url() {
	let config: Config =
		toml::from_str("[[routes]]\nstream_key = '*'\ntargets = [{id='relay', kind='moq', url='https://relay/live'}]")
			.unwrap();
	config.validate().unwrap();
	#[cfg(unix)]
	{
		let mut config = config;
		config.routes[0].targets[0].url = "unix:///run/moq.sock".into();
		config.validate().unwrap();
	}
}

#[test]
fn validate_queue_capacity_and_timings() {
	for key in [
		"rtmp.max_streams",
		"failover.target_queue_capacity",
		"failover.reconnect_min_ms",
		"failover.reconnect_max_ms",
		"failover.dial_timeout_ms",
		"failover.write_timeout_ms",
		"failover.cutover_timeout_ms",
		"webhook.timeout_ms",
	] {
		let config: Config = toml::from_str(&format!("{key} = 0")).unwrap();
		let error = config.validate().unwrap_err();
		assert!(error.to_string().contains(key), "{error}");
	}

	let mut config = Config::default();
	config.failover.failover_after_ms = 0; // Immediate failover is supported.
	config.failover.reconnect_max_ms = config.failover.reconnect_min_ms;
	config.validate().unwrap();
	config.failover.reconnect_max_ms -= 1;
	assert!(config.validate().unwrap_err().to_string().contains("reconnect_max_ms"));
}

#[test]
fn static_target_ids_are_nonempty_and_unique_per_route() {
	let mut config: Config =
		toml::from_str("[[routes]]\nstream_key = 'a'\ntargets = [{id='relay', kind='moq', url='https://relay/live'}]")
			.unwrap();
	let mut second = config.routes[0].clone();
	second.stream_key = "b".into();
	config.routes.push(second);
	config.validate().unwrap();

	for id in ["", "  ", "relay"] {
		let mut standby = config.routes[0].targets[0].clone();
		standby.role = super::TargetRole::Standby;
		standby.id = id.into();
		config.routes[0].targets.push(standby);
		let error = config.validate().unwrap_err();
		assert!(error.to_string().contains("routes[0].targets[1].id"), "{error}");
		config.routes[0].targets.pop();
	}
}

#[test]
fn rejects_empty_fields_for_the_other_protocol() {
	for (target, expected) in [
		(
			"kind = 'moq'\nurl = 'https://relay'\nstream_key = ''",
			"stream_key is only valid for kind = \"rtmp\"",
		),
		(
			"kind = 'rtmp'\nurl = 'rtmp://host/app/key'\nbroadcast = ''",
			"broadcast is only valid for kind = \"moq\"",
		),
	] {
		let config: Config = toml::from_str(&format!(
			"[[routes]]\nstream_key = '*'\n[[routes.targets]]\nid = 'target'\n{target}"
		))
		.unwrap();
		let error = config.validate().unwrap_err();
		assert_eq!(
			format!("{error:#}"),
			format!("invalid routes[0].targets[0]: {expected}")
		);
	}
}

#[test]
fn rejects_unknown_target_kind_cleanly() {
	let config: Config = toml::from_str(
		"[[routes]]\nstream_key = '*'\n[[routes.targets]]\nid = 'target'\nkind = 'unknown'\nurl = 'https://relay'",
	)
	.unwrap();
	let error = config.validate().unwrap_err();
	assert_eq!(
		format!("{error:#}"),
		"invalid routes[0].targets[0]: unsupported target kind `unknown` (expected `moq` or `rtmp`)"
	);
}

#[test]
fn validates_webhook_settings() {
	for (settings, expected) in [
		(
			"bearer_token = '  '\nevent_url = 'https://host'",
			"bearer_token must not be empty",
		),
		("bearer_token = 'token'", "bearer_token requires"),
		("route_url = 'ftp://host'", "route_url must be an HTTP(S) URL"),
		("event_url = 'ftp://host'", "event_url must be an HTTP(S) URL"),
		(
			"fallback_to_static = true\nevent_url = 'http://host'",
			"fallback_to_static requires",
		),
	] {
		let config: Config = toml::from_str(&format!("[webhook]\n{settings}")).unwrap();
		let error = config.validate().unwrap_err();
		assert!(error.to_string().contains(expected), "{error}");
	}
	for endpoint in [
		"route_url = 'https://host'\nfallback_to_static = true",
		"event_url = 'http://host'",
	] {
		let config: Config = toml::from_str(&format!("[webhook]\nbearer_token = 'token'\n{endpoint}")).unwrap();
		config.validate().unwrap();
	}
	let config: Config =
		toml::from_str("[webhook]\nbearer_token = 'token'\n[multitrack]\nconfig_webhook_url = 'https://host/config'")
			.unwrap();
	config.validate().unwrap();
}

fn static_config(target: &str) -> Config {
	toml::from_str(&format!(
		"[[routes]]\nstream_key = '*'\n[[routes.targets]]\nid = 'test'\n{target}"
	))
	.unwrap()
}

#[test]
fn validates_placeholders_in_each_static_target_field() {
	for (kind, field, prefix) in [
		("moq", "url", "https://relay/"),
		("moq", "broadcast", "live/"),
		("rtmp", "url", "rtmp://host/app/"),
		("rtmp", "stream_key", "key-"),
	] {
		let base = match field {
			"broadcast" => "url = 'https://relay'",
			"stream_key" => "url = 'rtmp://host/app'",
			_ => "",
		};
		for value in [
			"{app}",
			"{stream_key}",
			"{key}",
			"{streamKey}",
			"{}",
			"{app",
			"app}",
			"{{app}}",
		] {
			let config = static_config(&format!("kind = '{kind}'\n{base}\n{field} = '{prefix}{value}'"));
			let result = config.validate();
			if value == "{app}" || (kind == "rtmp" && value == "{stream_key}") {
				result.unwrap();
			} else {
				let error = format!("{:#}", result.unwrap_err());
				assert!(error.contains(field), "{error}");
				if value == "{stream_key}" {
					assert!(error.contains("public and logged"), "{error}");
				} else {
					assert!(error.contains("template"), "{error}");
				}
			}
		}
	}
}

#[test]
fn app_text_is_never_interpolated_as_a_stream_key() {
	let config = static_config("kind = 'moq'\nurl = 'https://relay/{app}'\nbroadcast = '{app}/show'");
	let target = crate::router::expand_static_target(&config.routes[0].targets[0], "{stream_key}", "private").unwrap();
	assert_eq!(
		target.destination.redacted_endpoint(),
		"https://relay/%7Bstream_key%7D [broadcast={stream_key}/show]"
	);
}

#[test]
fn static_routes_must_be_reachable_and_can_be_standby_only() {
	let mut config = static_config("kind = 'rtmp'\nrole = 'standby'\nurl = 'rtmp://host/app/key'");
	config.validate().unwrap();
	config.routes[0].app = Some("  ".into());
	assert!(config.validate().unwrap_err().to_string().contains("routes[0].app"));

	// Compare first-match reachability with all concrete publishes, including
	// an unlisted app and key to distinguish wildcard fallbacks.
	let mut patterns = Vec::new();
	for app in [None, Some("*"), Some("live"), Some("other")] {
		for key in ["*", "a", "b"] {
			let mut route = config.routes[0].clone();
			route.app = app.map(str::to_owned);
			route.stream_key = key.into();
			patterns.push(route);
		}
	}
	for first in &patterns {
		for second in &patterns {
			config.routes = vec![first.clone(), second.clone()];
			let reachable = ["live", "other", "third"].iter().any(|app| {
				["a", "b", "c"]
					.iter()
					.any(|key| second.matches(app, key) && !first.matches(app, key))
			});
			let result = config.validate();
			if reachable {
				result.unwrap();
			} else {
				assert_eq!(result.unwrap_err().to_string(), "routes[1] is shadowed by routes[0]");
			}
		}
	}
}

#[test]
fn unknown_target_key_in_later_entry_reports_its_line() {
	let text = r#"
		[[routes]]
		stream_key = '*'
		[[routes.targets]]
		id = 'first'
		kind = 'moq'
		url = 'https://relay'

		[[routes.targets]]
		id = 'second'
		kind = 'rtmp'
		url = 'rtmp://host/app'
		streamkey = 'value'
	"#;
	let error = toml::from_str::<Config>(text).unwrap_err();
	let span = error.span().expect("unknown field has a source span");
	assert_eq!(&text[span], "streamkey", "{error}");
	assert!(error.message().contains("unknown field `streamkey`"), "{error}");
}

#[test]
fn all_webhook_urls_reject_whitespace_credentials_and_fragments() {
	for field in [
		"webhook.route_url",
		"webhook.event_url",
		"multitrack.config_webhook_url",
	] {
		for (url, reason) in [
			("https://host/path ", "whitespace"),
			("https://host/path with spaces", "whitespace"),
			("https://user@host", "webhook.bearer_token"),
			("http://:password@host", "webhook.bearer_token"),
			("https://host/#fragment", "fragment"),
			("rtmp://host", "HTTP(S)"),
		] {
			let error = match toml::from_str::<Config>(&format!("{field} = '{url}'")) {
				Ok(config) => config.validate().unwrap_err().to_string(),
				Err(err) => err.message().to_owned(),
			};
			assert!(error.contains(reason), "{field}: {error}");
		}
	}
}
