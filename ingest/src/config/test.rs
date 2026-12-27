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
		("[[routes]]", "streamkey"),
		("[[routes]]\nstream_key = '*'\n[[routes.targets]]", "streamkey"),
		("[[routes]]\nstream_key = '*'\n[[routes.targets]]", "required"),
	] {
		let error = toml::from_str::<Config>(&format!("{section}\n{typo} = 'typo'")).unwrap_err();
		assert!(error.message().contains(&format!("unknown field `{typo}`")), "{error}");
	}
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
