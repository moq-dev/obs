use super::*;

#[test]
fn auth_failures_are_permanent_but_bad_name_is_retryable() {
	for (code, detail, terminal) in [
		("NetConnection.Connect.Rejected", "authentication failed", true),
		("NetConnection.Connect.Rejected", "busy", false),
		("NetStream.Publish.Denied", "unauthorized", true),
		("NetStream.Publish.Denied", "server at capacity", false),
		("NetStream.Publish.Denied", "routing service unavailable", false),
		("NetStream.Publish.Unauthorized", "", true),
		("NetStream.Publish.BadName", "unauthorized", false),
	] {
		let err = moq_rtmp::Error::Session(format!("rtmp publish rejected by remote: {code}: {detail}"));
		assert_eq!(is_permanent(&err.into()), terminal, "{code}: {detail}");
	}
}

#[test]
fn moq_auth_denials_are_terminal() {
	for rejection in [
		moq_tokio::ConnectError::Unauthorized,
		moq_tokio::ConnectError::Forbidden,
	] {
		assert!(is_permanent(&moq_tokio::Error::from(rejection).into()));
	}
	assert!(!is_permanent(&moq_tokio::Error::ConnectFailed.into()));
}
