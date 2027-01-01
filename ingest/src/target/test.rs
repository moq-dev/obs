use super::*;

#[test]
fn resolves_rtmp_url_preserving_stream_key_query_and_redacts() {
	let dest = Destination::Rtmp {
		url: Url::parse("rtmps://ingest.example.com/app/sk_secret_123?priority=1").unwrap(),
		stream_key: None,
	};
	let (dial, key) = dest.resolve_rtmp().unwrap();
	assert_eq!(dial.as_str(), "rtmps://ingest.example.com/app");
	assert_eq!(key, "sk_secret_123?priority=1");

	let redacted = dest.redacted_endpoint();
	assert_eq!(redacted, "rtmps://ingest.example.com/app");
	assert!(!redacted.contains("sk_secret_123"));
	assert!(!redacted.contains("priority"));
}

#[test]
fn redacts_moq_jwt_query() {
	let dest = Destination::Moq {
		url: Url::parse("https://cdn.kixel.ai/proj123?jwt=super.secret.token").unwrap(),
		broadcast: "live/alice.hang".into(),
	};
	let redacted = dest.redacted_endpoint();
	assert!(!redacted.contains("super.secret.token"));
	assert!(redacted.contains("https://cdn.kixel.ai/proj123"));
	assert!(redacted.contains("live/alice.hang"));
}

#[test]
fn rejects_moq_credentials_on_cleartext_or_malformed_jwt() {
	for url in [
		"http://127.0.0.1:14443/live?jwt=secret",
		"ws://relay/live?jwt=secret",
		"tcp://relay:443/live?jwt=secret",
		"http://user:pass@relay/live",
		"ws://user@relay/live",
		"tcp://:pass@relay:443/live",
		"http://relay/live?%6awt=",
		"https://relay/live?jwt&%6Awt=two",
		"https://relay/live?jwt=one&jwt=two",
		"https://relay/live?jwt=%00secret",
	] {
		let destination = Destination::Moq {
			url: Url::parse(url).unwrap(),
			broadcast: "live".into(),
		};
		assert!(destination.resolve_moq().is_err(), "{url}");
	}
	let anonymous = Destination::Moq {
		url: Url::parse("http://127.0.0.1:14443").unwrap(),
		broadcast: "live".into(),
	};
	assert!(anonymous.resolve_moq().is_ok());
}

#[cfg(unix)]
#[test]
fn validates_jwt_in_unix_request_path() {
	for path in [
		"%2F%3Fjwt%3Done%26jwt%3Dtwo",
		"%2F%3Fjwt%3D%00secret",
		"%2F%3Fx%3D%23%26%256Awt%3D%2500",
		"%2F%3Fjwt%3Done%26J%2509Wt%3Dtwo",
	] {
		let destination = Destination::Moq {
			url: Url::parse(&format!("unix:///run/moq.sock?path={path}")).unwrap(),
			broadcast: "live".into(),
		};
		assert!(destination.resolve_moq().is_err(), "{path}");
	}
	let valid = Destination::Moq {
		url: Url::parse("unix:///run/moq.sock?jwt=unused&path=%2F%3Fjwt%3Dtoken").unwrap(),
		broadcast: "live".into(),
	};
	valid.resolve_moq().unwrap();
}

fn moq(url: &str, broadcast: &str) -> Destination {
	Destination::Moq {
		url: Url::parse(url).unwrap(),
		broadcast: broadcast.into(),
	}
}

#[test]
fn publisher_identity_ignores_credentials_but_keeps_the_route() {
	let old = moq("https://user:pass@relay:443/project/?jwt=old", "cam");
	assert!(old.same_publisher(&moq("https://relay/project?jwt=new", "cam")));
	assert!(!old.same_publisher(&moq("https://relay/project", "other")));
	assert!(!old.same_publisher(&moq("https://relay/other", "cam")));
	let old = rtmp("rtmps://HOST/app/cam?token=old", None);
	assert!(old.same_publisher(&rtmp("rtmps://host:443/app", Some("cam?token=new"))));
	assert!(!old.same_publisher(&rtmp("rtmps://host/app/other", None)));
	assert!(!old.same_publisher(&rtmp("rtmps://host/other/cam", None)));
	assert!(!old.same_publisher(&rtmp("rtmps://host:444/app/cam", None)));
}

fn rtmp(url: &str, stream_key: Option<&str>) -> Destination {
	Destination::Rtmp {
		url: Url::parse(url).unwrap(),
		stream_key: stream_key.map(String::from),
	}
}

#[track_caller]
fn assert_resolves(dest: &Destination, dial: &str, key: &str, redacted: &str) {
	let (got_dial, got_key) = dest.resolve_rtmp().unwrap();
	assert_eq!(got_dial.as_str(), dial);
	assert_eq!(got_key, key);
	assert_eq!(dest.redacted_endpoint(), redacted);
}

#[test]
fn resolves_provider_rtmp_url_shapes() {
	let ivs = "rtmps://abc123.global-contribute.live-video.net:443/app";
	assert_resolves(
		&rtmp(ivs, Some("sk_us-west-2_secret?priority=10")),
		ivs,
		"sk_us-west-2_secret?priority=10",
		ivs,
	);
	assert_resolves(
		&rtmp(&format!("{ivs}/sk_us-west-2_secret?priority=10"), None),
		ivs,
		"sk_us-west-2_secret?priority=10",
		ivs,
	);

	let mux = "rtmps://global-live.mux.com:443/app";
	assert_resolves(&rtmp(mux, Some("mux_secret")), mux, "mux_secret", mux);
	let mux_plain = "rtmp://global-live.mux.com:5222/app";
	assert_resolves(&rtmp(mux_plain, Some("mux_secret")), mux_plain, "mux_secret", mux_plain);

	let cf = "rtmps://live.cloudflare.com:443/live";
	assert_resolves(&rtmp(&format!("{cf}/"), Some("cf_secret")), cf, "cf_secret", cf);
	assert_resolves(&rtmp(&format!("{cf}/cf_secret"), None), cf, "cf_secret", cf);
}

#[test]
fn redacts_embedded_key_even_with_explicit_stream_key() {
	for key in ["", "replacement"] {
		let dest = rtmp(
			"rtmps://user:pw@ingest.example.com/app/sk_embedded?priority=1",
			Some(key),
		);
		assert_eq!(dest.redacted_endpoint(), "rtmps://ingest.example.com/app");
	}
	// A key in both places would dial app `app/sk_embedded`, which the redacted view hides.
	assert!(
		rtmp("rtmps://ingest.example.com/app/sk_embedded", Some("replacement"))
			.resolve_rtmp()
			.is_err()
	);
}

#[test]
fn rejects_invalid_explicit_rtmp_stream_keys() {
	for stream_key in ["", "  ", "\t"] {
		let destination = rtmp("rtmps://relay/app/embedded", Some(stream_key));
		assert!(
			destination
				.resolve_rtmp()
				.unwrap_err()
				.to_string()
				.contains("stream_key must not be empty")
		);
	}
	assert!(
		rtmp("rtmps://relay/app?priority=1", Some("key"))
			.resolve_rtmp()
			.is_err()
	);
	assert!(rtmp("rtmps://relay/app/key#fragment", None).resolve_rtmp().is_err());
	assert!(rtmp("rtmps://relay/app#", Some("key")).resolve_rtmp().is_err());
}

#[test]
fn omitted_group_uses_kind_but_default_is_literal() {
	let decode = |json: &str| serde_json::from_str::<TargetSpec>(json).unwrap();
	let omitted = decode(r#"{"id":"moq","kind":"moq","url":"https://relay.example","broadcast":"live"}"#);
	assert_eq!(omitted.group, None);
	assert_eq!(omitted.effective_group(), "moq");
	let literal =
		decode(r#"{"id":"moq","group":"default","kind":"moq","url":"https://relay.example","broadcast":"live"}"#);
	assert_eq!(literal.effective_group(), "default");
}

#[test]
fn target_json_rejects_unknown_and_cross_protocol_fields_without_url_values() {
	let unknown =
		serde_json::from_str::<TargetSpec>(r#"{"id":"x","kind":"moq","url":"https://relay.example","extra":true}"#)
			.unwrap_err()
			.to_string();
	assert!(unknown.contains("unknown field"));
	assert!(!unknown.contains("relay.example"));

	let cross_protocol = serde_json::from_str::<TargetSpec>(
		r#"{"id":"x","kind":"moq","url":"https://relay.example?jwt=SECRET_TOKEN","stream_key":"secret"}"#,
	)
	.unwrap_err()
	.to_string();
	assert!(cross_protocol.contains("stream_key"));
	assert!(!cross_protocol.contains("SECRET_TOKEN"));
}

#[test]
fn target_structure_and_destinations_are_validated() {
	let target = serde_json::from_str::<TargetSpec>(
		r#"{"id":"x","kind":"moq","url":"https://relay.example","broadcast":"live"}"#,
	)
	.unwrap();
	assert!(validate_target_structure(&[]).is_err());
	assert!(validate_targets_strict(&[target.clone(), target.clone()]).is_err());
	assert!(validate_targets_strict(&[target]).is_ok());
}

#[test]
fn api_targets_classify_schema_before_url_and_round_trip_both_protocols() {
	use serde_json::json;
	for value in [
		json!({"id":"out","kind":"rtmp","url":"rtmp://host/app/key"}),
		json!({"id":"out","kind":"moq","url":"https://host","broadcast":"path","role":"standby"}),
	] {
		let spec = parse_target_json(&value).unwrap();
		let mut nullable = value.clone();
		nullable[if value["kind"] == "moq" {
			"stream_key"
		} else {
			"broadcast"
		}] = json!(null);
		assert_eq!(parse_target_json(&nullable).unwrap(), spec);
		assert_eq!(parse_target_json(&json!(spec)).unwrap(), spec);
	}
	let mut target = json!({"id":"x","kind":"rtmp","url":"SECRET"});
	assert_eq!(parse_target_json(&target), Err(TargetJsonError::Url));
	for (field, value) in [
		("role", json!("SECRET")),
		("kind", json!("SECRET")),
		("group", json!([])),
		("stream_key", json!(false)),
		("url", json!(42)),
		("id", json!(null)),
	] {
		let mut invalid = target.clone();
		invalid[field] = value;
		let Err(TargetJsonError::Schema(message)) = parse_target_json(&invalid) else {
			panic!("{field}")
		};
		assert!(message.contains(field) && !message.contains("SECRET"));
	}
	target.as_object_mut().unwrap().remove("id");
	assert_eq!(parse_target_json(&target), Err(TargetJsonError::Schema("id")));
}

use crate::sink::TargetStatus;
use crate::stream::TargetView;
use proptest::prelude::*;

proptest! {
	#![proptest_config(crate::test::cases())]

	#[test]
	fn raw_target_urls_reject_lossy_parsing(
		space in prop::sample::select(vec![' ', '\n', '\r', '\t', '\u{85}', '\u{a0}', '\u{3000}', '\\']),
		app in "[a-z]{1,12}",
	) {
		for (kind, scheme) in [("moq", "https"), ("rtmp", "rtmps")] {
			for url in [
				format!("{space}{scheme}://relay/{app}/key"),
				format!("{scheme}://relay/{app}{space}/key"),
				format!("{scheme}://relay/{app}/key{space}"),
				format!("{scheme}://@relay/{app}/key"),
				format!("{scheme}://:@relay/{app}/key"),
			] {
				let raw = serde_json::json!({"id":"out","kind":kind,"url":url});
				prop_assert_eq!(parse_target_json(&raw), Err(TargetJsonError::Url));
				prop_assert!(serde_json::from_value::<TargetSpec>(raw.clone()).is_err());
				prop_assert!(serde_json::from_value::<Destination>(raw.clone()).is_err());
				let template = serde_json::from_value(raw).unwrap();
				prop_assert!(crate::router::expand_static_target(&template, &app, "key").is_err());
			}
			let template = serde_json::from_value(serde_json::json!({
				"id":"out", "kind":kind, "url":format!("{scheme}://relay/{{app}}/key")
			})).unwrap();
			let invalid = format!("{app}{space}");
			prop_assert!(crate::router::expand_static_target(&template, &invalid, "key").is_err());
		}
	}

	#[test]
	fn moq_rejects_fragments_and_disguised_credentials(
		key in "(j|J|%6a)(%09|%0D|%0a)*(w|W|%57)(%09|%0D|%0a)*(T|%74)",
		value in "[a-z]{0,12}",
	) {
		for url in [
			format!("https://relay/live#{value}"),
			format!("http://relay/live?{key}={value}"),
			format!("ws://relay/live?{key}={value}"),
			format!("tcp://relay:443/live?{key}={value}"),
			format!("https://relay/live?jwt=old&{key}={value}"),
			format!("https://relay/live?{key}=%00{value}"),
		] {
			prop_assert!(moq(&url, "cam").resolve_moq().is_err(), "{}", url);
		}
	}

	#[test]
	fn rtmp_preserves_provider_paths_and_rejects_empty_segments(app in "[a-z]{1,12}", key in "[a-z]{1,12}") {
		let base = format!("rtmps://user:pass@relay/{app}");
		let explicit = rtmp(&format!("{base}/"), Some(&key));
		let embedded = rtmp(&format!("{base}/{key}"), None);
		prop_assert_eq!(explicit.resolve_rtmp().unwrap(), embedded.resolve_rtmp().unwrap());
		prop_assert!(explicit.same_publisher(&embedded));
		for url in [format!("rtmp://user@relay/{app}"), format!("rtmp://:pass@relay/{app}"), format!("rtmps://relay//{app}")] {
			prop_assert!(rtmp(&url, Some(&key)).resolve_rtmp().is_err());
			let embedded = format!("{url}/{key}");
			prop_assert!(rtmp(&embedded, None).resolve_rtmp().is_err());
		}
		let extra = format!("{base}//");
		prop_assert!(rtmp(&extra, Some(&key)).resolve_rtmp().is_err());
		for url in [format!("{base}//{key}"), format!("{base}/{key}//more"), format!("{base}/{key}/")] {
			prop_assert!(rtmp(&url, None).resolve_rtmp().is_err());
		}
	}

	#[test]
	fn moq_publisher_identity_tracks_route_not_credentials(
		room in "[a-z]{1,12}", token in crate::test::secret(), port in 444..=u16::MAX,
	) {
		for scheme in ["moqt", "moql"] {
			let old = moq(&format!("{scheme}://user:pass@relay:443/{room}/?jwt=old"), "cam");
			let rotated = moq(&format!("{scheme}://Relay/{room}?jwt={token}"), "cam");
			let other = moq(&format!("{scheme}://relay:{port}/{room}"), "cam");
			prop_assert!(old.same_publisher(&rotated) && rotated.same_publisher(&old));
			prop_assert!(!old.same_publisher(&other));
		}
		let old = moq(&format!("unix:///a.sock?path=%2F{room}%3Fjwt%3Dold"), "cam");
		let rotated = moq(&format!("unix:///a.sock?path=/{room}?j%2509WT={token}&path=ignored"), "cam");
		let anonymous = moq(&format!("unix:///a.sock?path={room}"), "cam");
		prop_assert!(old.same_publisher(&rotated) && rotated.same_publisher(&anonymous) && old.same_publisher(&anonymous));
		for url in [
			format!("unix:///b.sock?path=/{room}"),
			format!("unix:///a.sock?path=/{room}2"),
			format!("unix:///a.sock?path=/{room}?route=2"),
		] {
			prop_assert!(!old.same_publisher(&moq(&url, "cam")));
		}
	}

	#[test]
	fn endpoint_and_admin_view_hide_credentials(
		secret in crate::test::secret(),
		app in "[a-z]{1,12}",
		prefix in "([a-z]{1,4}/){0,4}",
	) {
		let runtime = tokio::runtime::Builder::new_current_thread().build().unwrap();
		let host = format!("{secret}:{secret}@example.org");
		// Rejected endpoints still need safe diagnostics.
		for invalid in [
			moq(&format!("https://{host}/{app}#{secret}"), "public"),
			rtmp(&format!("rtmp://{host}/{app}"), Some(&secret)),
			rtmp(&format!("rtmps://{host}/{app}//{secret}"), None),
		] {
			prop_assert!(!invalid.redacted_endpoint().contains(&secret));
		}
		for destination in [
			Destination::Moq { url: format!("https://{host}/{app}?jwt={secret}").parse().unwrap(), broadcast: "public".into() },
			Destination::Rtmp { url: format!("rtmps://{host}/{app}/{prefix}{secret}?key={secret}").parse().unwrap(), stream_key: None },
			Destination::Rtmp { url: format!("rtmps://{host}/{app}").parse().unwrap(), stream_key: Some(secret.clone()) },
		] {
			let spec = TargetSpec { id: "out".into(), group: None, role: TargetRole::Active, destination };
			let raw = serde_json::to_value(&spec).unwrap();
			let parsed = parse_target_json(&raw).unwrap();
			validate_targets_strict(std::slice::from_ref(&parsed)).unwrap();
			let endpoint = parsed.destination.redacted_endpoint();
			prop_assert!(endpoint.contains(&app));
			prop_assert!(!endpoint.contains(&secret));
			let status = TargetStatus::new(parsed.into(), TargetState::Connected);
			let view = runtime.block_on(TargetView::snapshot(&status.spec, &status));
			prop_assert!(!serde_json::to_string(&view).unwrap().contains(&secret));
		}
	}
}
