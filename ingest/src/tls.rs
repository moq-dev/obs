//! RTMPS certificate that can be replaced while the listener keeps serving.

use std::sync::{Arc, PoisonError, RwLock};

use anyhow::Context;
use moq_tokio::tls::{Error, Listen};
use rustls::pki_types::pem;
use rustls::server::{ClientHello, ResolvesServerCert, ServerConfig};
use rustls::sign::CertifiedKey;

use crate::config::TlsConfig;

/// Serves the last certificate that loaded, so a failed reload changes nothing.
#[derive(Debug)]
pub(crate) struct ReloadableCertResolver {
	files: TlsConfig,
	current: RwLock<Arc<dyn ResolvesServerCert>>,
}

impl ReloadableCertResolver {
	pub(crate) fn new(files: TlsConfig) -> anyhow::Result<Arc<Self>> {
		let current = RwLock::new(load(&files)?);
		Ok(Arc::new(Self { files, current }))
	}

	/// Read the files again for new handshakes. Established sessions are untouched.
	pub(crate) fn reload(&self) -> anyhow::Result<()> {
		let next = load(&self.files)?;
		*self.current.write().unwrap_or_else(PoisonError::into_inner) = next;
		Ok(())
	}

	pub(crate) fn server_config(self: Arc<Self>) -> anyhow::Result<Arc<ServerConfig>> {
		let mut listen = Listen::default();
		listen.resolver = Some(self);
		listen.server_config(vec![]).context("failed to build RTMPS TLS config")
	}
}

impl ResolvesServerCert for ReloadableCertResolver {
	fn resolve(&self, hello: ClientHello<'_>) -> Option<Arc<CertifiedKey>> {
		let current = self.current.read().unwrap_or_else(PoisonError::into_inner).clone();
		current.resolve(hello)
	}
}

/// Load the pair through the upstream listener, which refuses an empty chain or a key that
/// does not match its certificate, and warns about an expired one.
fn load(files: &TlsConfig) -> anyhow::Result<Arc<dyn ResolvesServerCert>> {
	let mut listen = Listen::default();
	listen.cert = vec![files.cert.clone()];
	listen.key = vec![files.key.clone()];
	let config = listen.server_config(vec![]).map_err(redact).with_context(|| {
		format!(
			"failed to load RTMPS certificate {} with key {}",
			files.cert.display(),
			files.key.display()
		)
	})?;
	Ok(config.cert_resolver.clone())
}

/// PEM syntax errors quote the offending line, which is the whole private key when a file
/// has lost its newlines. Keep only the I/O causes, which carry no file contents.
fn redact(err: Error) -> anyhow::Error {
	match err {
		Error::Read(pem::Error::Io(_)) | Error::Key(pem::Error::Io(_)) => err.into(),
		Error::Read(_) | Error::Key(_) => anyhow::anyhow!("{err}: invalid PEM"),
		_ => err.into(),
	}
}
