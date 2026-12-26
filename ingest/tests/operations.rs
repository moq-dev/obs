//! Certificate reload, drain mode, and probes, exercised over real RTMP(S) connections.

use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::Duration;

use bytes::Bytes;
use moq_rtmp::{Client, Connect, Forward, Message, MessageKind, Request, Server};
use reqwest::Method;
use serde_json::{Value, json};
use tokio::sync::mpsc;
use tokio::time::timeout;

use moq_ingest::config::Config;

const IO_WAIT: Duration = Duration::from_secs(5);

/// A self-signed certificate, its key, and a client that trusts nothing else.
struct Pair {
	cert: String,
	key: String,
	client: Arc<rustls::ClientConfig>,
}

/// The certificate files `moq-ingest` serves, removed on drop.
struct Files {
	dir: PathBuf,
	cert: PathBuf,
	key: PathBuf,
}

impl Files {
	fn new() -> Self {
		let dir = std::env::temp_dir().join(format!("ingest-tls-{}", uuid::Uuid::now_v7()));
		std::fs::create_dir(&dir).unwrap();
		let (cert, key) = (dir.join("cert.pem"), dir.join("key.pem"));
		Self { dir, cert, key }
	}

	fn generate(&self, serial: u8) -> Pair {
		let key = rind_rcgen::KeyPair::generate().unwrap();
		let mut params = rcgen::CertificateParams::new(["localhost".to_string()]).unwrap();
		params.serial_number = Some(rcgen::SerialNumber::from_slice(&[serial]));
		let cert = params.self_signed(&key).unwrap().pem();

		let root = self.dir.join("root.pem");
		std::fs::write(&root, &cert).unwrap();
		let mut trust = moq_tokio::tls::Connect::default();
		trust.root = vec![root];
		let mut client = trust.build().unwrap();
		// A resumed session skips the certificate, so make every dial prove what is served.
		client.resumption = rustls::client::Resumption::disabled();
		Pair {
			cert,
			key: key.serialize_pem(),
			client: Arc::new(client),
		}
	}

	fn write(&self, cert: &str, key: &str) {
		std::fs::write(&self.cert, cert).unwrap();
		std::fs::write(&self.key, key).unwrap();
	}
}

impl Drop for Files {
	fn drop(&mut self) {
		let _ = std::fs::remove_dir_all(&self.dir);
	}
}

/// An RTMP destination that reports the timestamp of every message it receives.
async fn destination() -> (SocketAddr, mpsc::UnboundedReceiver<u32>) {
	let mut server = Server::bind("127.0.0.1:0".parse().unwrap()).await.unwrap();
	let addr = server.local_addr().unwrap();
	let (tx, rx) = mpsc::unbounded_channel();
	tokio::spawn(async move {
		loop {
			if let Request::Publish(publish) = server.accept().await {
				let tx = tx.clone();
				tokio::spawn(async move {
					let mut publish = publish.open().await.unwrap();
					while let Ok(Some(message)) = publish.next().await {
						let _ = tx.send(message.timestamp);
					}
				});
			}
		}
	});
	(addr, rx)
}

fn config(destination: SocketAddr, tls: Option<&Files>) -> String {
	let tls = tls.map_or_else(String::new, |files| {
		format!("[rtmp.tls]\ncert = {:?}\nkey = {:?}\n", files.cert, files.key)
	});
	format!(
		r#"
		[rtmp]
		bind = "127.0.0.1:0"
		max_streams = 2
		{tls}
		[admin]
		bind = "127.0.0.1:0"
		token = "secret"
		[[routes]]
		stream_key = "*"
		[[routes.targets]]
		id = "out"
		kind = "rtmp"
		url = "rtmp://{destination}/app/key"
		"#
	)
}

async fn dial(addr: SocketAddr, tls: Option<&Pair>) -> moq_rtmp::Result<Client> {
	let scheme = if tls.is_some() { "rtmps" } else { "rtmp" };
	let url = format!("{scheme}://localhost:{}/live", addr.port()).parse().unwrap();
	Client::connect(Connect::new(url).with_tls(tls.map(|pair| pair.client.clone()))).await
}

async fn publish(addr: SocketAddr, tls: Option<&Pair>) -> Forward {
	dial(addr, tls).await.unwrap().forward("cam").await.unwrap()
}

/// Prove the publish still carries media end to end.
async fn relay(live: &mut Forward, received: &mut mpsc::UnboundedReceiver<u32>, timestamp: u32) {
	// An AAC sequence header, which an audio-only stream always forwards.
	let data = Bytes::from_static(&[0xaf, 0x00, 0x12, 0x10]);
	live.send(&Message::new(MessageKind::Audio, data, timestamp))
		.await
		.unwrap();
	live.flush().await.unwrap();
	assert_eq!(timeout(IO_WAIT, received.recv()).await.unwrap(), Some(timestamp));
}

/// The listener serves `current` to new connections, and no longer `old`.
async fn assert_serving(addr: SocketAddr, current: &Pair, old: &Pair) {
	dial(addr, Some(current)).await.unwrap();
	let err = dial(addr, Some(old)).await.err().unwrap().to_string();
	assert!(err.contains("invalid peer certificate"), "{err}");
}

/// The key file after losing its newlines, which makes the PEM parser quote all of it.
fn flattened(key: &str) -> String {
	key.replace(['\r', '\n'], "")
}

fn invalid_key(files: &Files) -> String {
	format!(
		"failed to load RTMPS certificate {} with key {}: failed to parse private key: invalid PEM",
		files.cert.display(),
		files.key.display()
	)
}

#[tokio::test]
async fn reload_swaps_the_certificate_without_dropping_a_live_publish() {
	let files = Files::new();
	let (old, new) = (files.generate(1), files.generate(2));
	files.write(&old.cert, &old.key);
	let (addr, mut received) = destination().await;
	let ingest = moq_ingest::start(toml::from_str(&config(addr, Some(&files))).unwrap())
		.await
		.unwrap();
	let mut live = publish(ingest.rtmp_addr, Some(&old)).await;
	relay(&mut live, &mut received, 1).await;

	files.write(&new.cert, &new.key);
	assert_serving(ingest.rtmp_addr, &old, &new).await;
	ingest.reload_tls().unwrap();
	assert_serving(ingest.rtmp_addr, &new, &old).await;
	relay(&mut live, &mut received, 2).await;

	// Each replacement is unusable, including a rotation caught between its two files.
	let headless = new.key.lines().nth(1).unwrap();
	for (cert, key, expected) in [
		(&*old.cert, &*new.key, "doesn't match certificate"),
		("", &*new.key, "no certificates found"),
		("-----BEGIN CERTIFICATE-----\n", &*new.key, "invalid PEM"),
		(&*new.cert, "", &*invalid_key(&files)),
		(&*new.cert, &*flattened(&new.key), &*invalid_key(&files)),
		(
			&*new.cert,
			&*format!("-----BEGIN PRIVATE KEY-----{headless}\n"),
			&*invalid_key(&files),
		),
	] {
		files.write(cert, key);
		let err = format!("{:#}", ingest.reload_tls().unwrap_err());
		assert!(err.contains(expected), "{err}");
	}
	std::fs::remove_file(&files.key).unwrap();
	let err = format!("{:#}", ingest.reload_tls().unwrap_err());
	assert!(err.contains("os error 2"), "{err}");

	assert_serving(ingest.rtmp_addr, &new, &old).await;
	relay(&mut live, &mut received, 3).await;
	live.finish().await.unwrap();
	ingest.shutdown().await;
}

#[tokio::test]
async fn startup_does_not_print_a_malformed_key() {
	let files = Files::new();
	let pair = files.generate(1);
	files.write(&pair.cert, &flattened(&pair.key));
	let config = toml::from_str(&config("127.0.0.1:1".parse().unwrap(), Some(&files))).unwrap();
	let err = moq_ingest::start(config).await.err().unwrap();
	assert_eq!(format!("{err:#}"), invalid_key(&files));
}

#[tokio::test]
async fn reload_without_tls_is_an_error() {
	let config = toml::from_str(&config("127.0.0.1:1".parse().unwrap(), None)).unwrap();
	let ingest = moq_ingest::start(config).await.unwrap();
	let err = ingest.reload_tls().unwrap_err().to_string();
	assert!(err.contains("[rtmp.tls] is not configured"), "{err}");
	ingest.shutdown().await;
}

#[cfg(unix)]
mod sighup {
	use super::*;
	use std::io::BufRead;
	use std::process::{Child, Command, Stdio};

	struct Process {
		child: Child,
		logs: mpsc::UnboundedReceiver<Value>,
	}

	impl Process {
		fn spawn(config: &Path) -> Self {
			let mut child = Command::new(env!("CARGO_BIN_EXE_moq-ingest"))
				.env_clear()
				.arg("--log-json")
				.arg("--config")
				.arg(config)
				.stdout(Stdio::piped())
				.spawn()
				.unwrap();
			let stdout = std::io::BufReader::new(child.stdout.take().unwrap());
			let (tx, logs) = mpsc::unbounded_channel();
			std::thread::spawn(move || {
				for line in stdout.lines() {
					let _ = tx.send(serde_json::from_str(&line.unwrap()).unwrap());
				}
			});
			Self { child, logs }
		}

		/// The fields of the next log line whose message starts with `message`.
		async fn log(&mut self, message: &str) -> Value {
			timeout(IO_WAIT, async {
				loop {
					let mut line = self.logs.recv().await.expect("moq-ingest exited");
					let fields = line["fields"].take();
					if fields["message"].as_str().unwrap().starts_with(message) {
						return fields;
					}
				}
			})
			.await
			.unwrap()
		}

		fn signal(&self, signal: &str) {
			let status = Command::new("sh")
				.args(["-c", "kill -s \"$0\" \"$1\"", signal, &self.child.id().to_string()])
				.status()
				.unwrap();
			assert!(status.success());
		}
	}

	impl Drop for Process {
		fn drop(&mut self) {
			let _ = self.child.kill();
			let _ = self.child.wait();
		}
	}

	#[tokio::test]
	async fn reloads_the_running_binary() {
		let files = Files::new();
		let (old, new) = (files.generate(1), files.generate(2));
		files.write(&old.cert, &old.key);
		let (addr, mut received) = destination().await;
		let path = files.dir.join("config.toml");
		std::fs::write(&path, config(addr, Some(&files))).unwrap();

		let mut ingest = Process::spawn(&path);
		let listening = ingest.log("moq-ingest listening").await;
		let rtmp: SocketAddr = listening["rtmp_addr"].as_str().unwrap().parse().unwrap();
		let mut live = publish(rtmp, Some(&old)).await;
		relay(&mut live, &mut received, 1).await;

		files.write(&new.cert, &flattened(&new.key));
		ingest.signal("HUP");
		let failed = ingest.log("failed to reload RTMPS certificate").await;
		assert_eq!(failed["err"], invalid_key(&files));
		assert_serving(rtmp, &old, &new).await;

		files.write(&new.cert, &new.key);
		ingest.signal("HUP");
		ingest.log("reloaded RTMPS certificate").await;
		assert_serving(rtmp, &new, &old).await;
		relay(&mut live, &mut received, 2).await;

		ingest.signal("TERM");
		ingest.log("shutting down moq-ingest").await;
		assert!(ingest.child.wait().unwrap().success());
	}
}

#[tokio::test]
async fn readiness_reports_draining_and_full_while_liveness_stays_ok() {
	let (addr, mut received) = destination().await;
	let config: Config = toml::from_str(&config(addr, None)).unwrap();
	let ingest = moq_ingest::start(config).await.unwrap();
	let http = reqwest::Client::new();
	let request = async |method: Method, path: &str, token: Option<&str>| {
		let mut request = http.request(method, format!("http://{}{path}", ingest.admin_addr));
		if let Some(token) = token {
			request = request.bearer_auth(token);
		}
		let response = request.send().await.unwrap();
		(response.status().as_u16(), response.json::<Value>().await.unwrap())
	};
	let assert_probes = async |status: &str, active: usize, draining: bool| {
		let ready = json!({ "status": status, "active_streams": active, "max_streams": 2, "draining": draining });
		let code = if status == "ok" { 200 } else { 503 };
		assert_eq!(request(Method::GET, "/readyz", None).await, (code, ready));
		let health =
			json!({ "status": "ok", "active_streams": active, "break_glass_active": false, "draining": draining });
		assert_eq!(request(Method::GET, "/healthz", None).await, (200, health));
	};

	let mut live = publish(ingest.rtmp_addr, None).await;
	assert_probes("ok", 1, false).await;
	for token in [None, Some("wrong")] {
		assert_eq!(request(Method::POST, "/v1/drain", token).await.0, 401);
	}
	assert_probes("ok", 1, false).await;

	// Repeating a drain is harmless.
	for _ in 0..2 {
		assert_eq!(
			request(Method::POST, "/v1/drain", Some("secret")).await,
			(200, json!({ "draining": true, "active_streams": 1 }))
		);
	}
	for token in [None, Some("wrong")] {
		assert_eq!(request(Method::DELETE, "/v1/drain", token).await.0, 401);
	}
	assert_probes("draining", 1, true).await;
	relay(&mut live, &mut received, 1).await;

	// Draining is advice to load balancers, so an encoder that still arrives is served.
	let second = publish(ingest.rtmp_addr, None).await;
	assert_probes("draining", 2, true).await;

	assert_eq!(
		request(Method::DELETE, "/v1/drain", Some("secret")).await,
		(200, json!({ "draining": false, "active_streams": 2 }))
	);
	assert_probes("full", 2, false).await;
	relay(&mut live, &mut received, 2).await;

	second.finish().await.unwrap();
	timeout(IO_WAIT, async {
		while ingest.registry.active_count().await != 1 {
			tokio::task::yield_now().await;
		}
	})
	.await
	.unwrap();
	assert_probes("ok", 1, false).await;
	ingest.shutdown().await;
}
