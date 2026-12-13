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
	let rtmp = |url: &str, key: Option<&str>| Destination::Rtmp {
		url: Url::parse(url).unwrap(),
		stream_key: key.map(String::from),
	};
	let old = rtmp("rtmps://HOST/app/cam?token=old", None);
	assert!(old.same_publisher(&rtmp("rtmps://host:443/app", Some("cam?token=new"))));
	assert!(!old.same_publisher(&rtmp("rtmps://host/app/other", None)));
	assert!(!old.same_publisher(&rtmp("rtmps://host/other/cam", None)));
	assert!(!old.same_publisher(&rtmp("rtmps://host:444/app/cam", None)));
}
