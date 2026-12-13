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
		url: Url::parse("https://cdn.moq.pro/proj123?jwt=super.secret.token").unwrap(),
		broadcast: "live/alice.hang".into(),
	};
	let redacted = dest.redacted_endpoint();
	assert!(!redacted.contains("super.secret.token"));
	assert!(redacted.contains("https://cdn.moq.pro/proj123"));
	assert!(redacted.contains("live/alice.hang"));
}

#[test]
fn publisher_identity_ignores_credentials_but_keeps_the_route() {
	let moq = |url: &str, broadcast: &str| Destination::Moq {
		url: Url::parse(url).unwrap(),
		broadcast: broadcast.into(),
	};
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
