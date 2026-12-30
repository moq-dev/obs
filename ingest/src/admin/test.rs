use super::*;
use proptest::prelude::*;
use serde_json::json;

proptest! {
	#![proptest_config(crate::test::cases())]
	#[test]
	fn rejected_targets_do_not_echo_input(secret in crate::test::secret()) {
		for target in [
			json!({"id":"out","kind":"moq","url":format!("https://relay:bad/?jwt={secret}")}),
			json!({"id":"out","kind":"moq","url":format!("http://user:{secret}@relay/?jwt={secret}")}),
			json!({"id":"out","kind":"rtmp","url":format!("rtmp://host/live/{secret}"),"stream_key":secret}),
			json!({"id":"out","kind":"rtmp","url":"rtmp://host/live","role":secret}),
			json!({(&secret):secret}),
		] {
			let (_, Json(response)) = parse_update_targets(json!({"targets":[target]})).unwrap_err();
			prop_assert!(!serde_json::to_string(&response).unwrap().contains(&secret));
		}
	}
}
