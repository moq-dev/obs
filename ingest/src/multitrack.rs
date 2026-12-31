//! OBS Studio 33 frontend/utility/models/multitrack-video.hpp and GoLiveAPI_Network.cpp.
use std::net::SocketAddr;
use std::sync::Arc;
use std::time::Duration;

use axum::extract::{ConnectInfo, DefaultBodyLimit, State};
use axum::http::{StatusCode, header};
use axum::routing::{get, post};
use axum::{Json, Router as AxumRouter};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use url::Url;

use crate::config::{MultitrackConfig, WebhookConfig};
use crate::router::{BODY_LIMIT, Router, webhook_json};

const SCHEMA_VERSION: &str = "2025-01-25";
// GetRemoteFile times out in five seconds. Leave one second for delivery to OBS.
pub(crate) const DEADLINE: Duration = Duration::from_secs(4);

struct Service {
	router: Arc<Router>,
	config: MultitrackConfig,
	webhook: WebhookConfig,
	http: reqwest::Client,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct PostData {
	service: String,
	schema_version: String,
	authentication: String,
	client: Client,
	capabilities: Capabilities,
	preferences: Preferences,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Client {
	name: String,
	version: String,
	supported_codecs: Vec<String>,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Capabilities {
	cpu: Cpu,
	memory: Memory,
	system: System,
	gpu: Option<Vec<Gpu>>,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Cpu {
	physical_cores: i32,
	logical_cores: i32,
	speed: Option<u32>,
	name: Option<String>,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Memory {
	total: u64,
	free: u64,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct System {
	name: String,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Gpu {
	vendor_id: u32,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct Preferences {
	maximum_aggregate_bitrate: Option<u64>,
	maximum_video_tracks: Option<u32>,
	vod_track_audio: bool,
	composition_gpu_index: Option<usize>,
	audio_samples_per_sec: u32,
	audio_channels: u32,
	canvases: Vec<Canvas>,
}

#[derive(Clone, Copy, Deserialize, Serialize)]
struct Canvas {
	width: u32,
	height: u32,
	#[serde(default)]
	framerate: FrameRate,
}

#[derive(Clone, Copy, Deserialize, Serialize)]
struct FrameRate {
	numerator: u32,
	denominator: u32,
}

#[derive(Default, Deserialize, Serialize)]
#[serde(default)]
struct GoLiveConfig {
	meta: Meta,
	#[serde(skip_serializing_if = "Option::is_none")]
	status: Option<Status>,
	ingest_endpoints: Vec<IngestEndpoint>,
	encoder_configurations: Vec<VideoEncoderConfiguration>,
	audio_configurations: AudioConfigurations,
}

#[derive(Default, Deserialize, Serialize)]
struct Meta {
	service: String,
	schema_version: String,
	config_id: String,
}

#[derive(Deserialize, Serialize)]
struct Status {
	result: Outcome,
	#[serde(skip_serializing_if = "Option::is_none")]
	html_en_us: Option<String>,
}

#[derive(Deserialize, Serialize)]
struct IngestEndpoint {
	protocol: String,
	url_template: String,
	#[serde(skip_serializing_if = "Option::is_none")]
	authentication: Option<String>,
}

#[derive(Deserialize, Serialize)]
struct VideoEncoderConfiguration {
	#[serde(rename = "type")]
	encoder_type: String,
	width: u32,
	height: u32,
	framerate: Option<FrameRate>,
	settings: Value,
	canvas_index: u32,
}

#[derive(Default, Deserialize, Serialize)]
struct AudioConfigurations {
	live: Vec<AudioEncoderConfiguration>,
	#[serde(skip_serializing_if = "Option::is_none")]
	vod: Option<Vec<AudioEncoderConfiguration>>,
}

#[derive(Deserialize, Serialize)]
struct AudioEncoderConfiguration {
	codec: String,
	track_id: u32,
	channels: u32,
	settings: Value,
}

#[derive(Deserialize, Serialize, PartialEq)]
#[serde(rename_all = "lowercase")]
enum Outcome {
	Success,
	Warning,
	Error,
}

impl Default for FrameRate {
	fn default() -> Self {
		Self {
			numerator: 30,
			denominator: 1,
		}
	}
}

impl Default for Canvas {
	fn default() -> Self {
		Self {
			width: 1920,
			height: 1080,
			framerate: FrameRate::default(),
		}
	}
}

pub(crate) fn router(
	router: Arc<Router>,
	config: MultitrackConfig,
	webhook: WebhookConfig,
	http: reqwest::Client,
) -> AxumRouter {
	AxumRouter::new()
		.route("/healthz", get(async || StatusCode::OK))
		.route("/v1/multitrack-config", post(configure))
		.layer(DefaultBodyLimit::max(BODY_LIMIT))
		.with_state(Arc::new(Service {
			router,
			config,
			webhook,
			http,
		}))
}

async fn configure(
	State(state): State<Arc<Service>>,
	ConnectInfo(peer): ConnectInfo<SocketAddr>,
	Json(raw): Json<Value>,
) -> ([(header::HeaderName, &'static str); 1], Json<Value>) {
	// OBS displays status.html_en_us as rich text. Never interpolate the key, a
	// routing denial reason or a parser/transport error into it or into logs.
	let result = tokio::time::timeout(DEADLINE, state.generate(peer, raw))
		.await
		.unwrap_or_else(|_| {
			tracing::warn!("multitrack configuration request timed out");
			Err("Configuration request timed out.")
		});
	let config = result.unwrap_or_else(|message| {
		json!({
			"meta": {"service": "moq-ingest", "schema_version": SCHEMA_VERSION, "config_id": ""},
			"status": {"result": "error", "html_en_us": message},
		})
	});
	([(header::CACHE_CONTROL, "no-store")], Json(config))
}

impl Service {
	async fn generate(&self, peer: SocketAddr, raw: Value) -> Result<Value, &'static str> {
		let data = PostData::deserialize(&raw).map_err(|_| "Invalid OBS configuration request.")?;
		if data.authentication.trim().is_empty() {
			return Err("Enter a stream key.");
		}
		if data.schema_version != SCHEMA_VERSION {
			return Err("Unsupported Enhanced Broadcasting schema. Use OBS Studio 33.");
		}
		let decision = self
			.router
			.authorize(&self.config.app, &data.authentication, peer)
			.await
			.map_err(|err| {
				tracing::warn!(err = %format!("{err:#}"), "multitrack authorization failed");
				"Routing service unavailable."
			})?;
		if !decision.allow {
			return Err("Stream key rejected. Check the key and ingest route.");
		}

		if let Some(url) = &self.config.config_webhook_url {
			// Retain fields this generator does not consume, including future OBS additions.
			let response = self
				.delegate(url, &raw)
				.await
				.ok_or("Configuration service unavailable.")?;
			let config = GoLiveConfig::deserialize(&response).map_err(|_| {
				tracing::warn!("configuration webhook returned invalid GoLiveConfig schema");
				"Invalid configuration from service."
			})?;
			if !config.valid(&data.preferences) {
				return Err("Invalid configuration from service.");
			}
			return Ok(response);
		}
		Ok(json!(builtin_config(&self.config, data)?))
	}

	async fn delegate(&self, url: &Url, raw: &Value) -> Option<Value> {
		let mut request = self
			.http
			.post(url.clone())
			.timeout(self.webhook.timeout().min(DEADLINE))
			.json(raw);
		if let Some(token) = &self.webhook.bearer_token {
			request = request.bearer_auth(token);
		}
		let result = match request.send().await {
			Ok(response) => webhook_json(response).await,
			Err(err) => Err(err.without_url().into()),
		};
		result
			.inspect_err(|err| tracing::warn!(%err, "configuration webhook failed"))
			.ok()
	}
}

impl GoLiveConfig {
	fn valid(&self, prefs: &Preferences) -> bool {
		if self
			.status
			.as_ref()
			.is_some_and(|status| status.result == Outcome::Error)
		{
			// HandleGoLiveApiErrors accepts a status-only error.
			return true;
		}
		let audio = &self.audio_configurations;
		let vod = audio.vod.as_deref().unwrap_or_default();
		let reject = |check: &'static str| {
			tracing::warn!(check, "configuration webhook returned invalid GoLiveConfig");
			false
		};
		if self.meta.schema_version != SCHEMA_VERSION || self.meta.service.trim().is_empty() {
			return reject("meta.schema_version or meta.service");
		}
		if self.ingest_endpoints.is_empty() || !self.ingest_endpoints.iter().all(IngestEndpoint::valid) {
			return reject("ingest_endpoints");
		}
		if !(1..=10).contains(&self.encoder_configurations.len()) {
			return reject("encoder_configurations count");
		}
		for encoder in &self.encoder_configurations {
			if encoder.encoder_type.trim().is_empty() || !encoder.settings.is_object() {
				return reject("encoder type or settings");
			}
			if !valid_size(encoder.width, encoder.height)
				|| encoder.canvas_index as usize >= prefs.canvases.len().max(1)
			{
				return reject("encoder dimensions or canvas_index");
			}
			if encoder
				.framerate
				.is_some_and(|fps| fps.numerator == 0 || fps.denominator == 0)
			{
				return reject("encoder framerate");
			}
		}
		// libobs defines MAX_AUDIO_MIXES as six.
		if audio.live.is_empty() || (prefs.vod_track_audio && vod.is_empty()) || audio.live.len() + vod.len() > 6 {
			return reject("audio_configurations track count");
		}
		if audio
			.live
			.iter()
			.chain(vod)
			.any(|track| track.codec.trim().is_empty() || track.channels == 0 || !track.settings.is_object())
		{
			return reject("audio codec, channels or settings");
		}
		true
	}
}

impl IngestEndpoint {
	fn valid(&self) -> bool {
		let Some(base) = self.url_template.strip_suffix("/{stream_key}") else {
			return false;
		};
		let Ok(url) = Url::parse(base) else { return false };
		matches!(
			(self.protocol.as_str(), url.scheme()),
			("RTMPS", "rtmps") | ("RTMP", "rtmp")
		) && url.has_host()
			&& url.username().is_empty()
			&& url.password().is_none()
			&& !url.path().trim_matches('/').is_empty()
			&& url.query().is_none()
			&& url.fragment().is_none()
			&& !base.contains(['{', '}'])
			&& !base.contains(char::is_whitespace)
			&& self.authentication.as_ref().is_none_or(|key| !key.trim().is_empty())
	}
}

// OBSBasicSettings.cpp: ResTooLow / ResTooHigh.
fn valid_size(width: u32, height: u32) -> bool {
	(32..=16384).contains(&width) && (32..=16384).contains(&height)
}

const AAC_KBPS: u64 = 128;
// Minimum slider value shared by OBS 33's x264, AMF, QSV, NVENC and VideoToolbox encoders.
const MIN_VIDEO_KBPS: u64 = 50;

fn builtin_config(config: &MultitrackConfig, data: PostData) -> Result<GoLiveConfig, &'static str> {
	if !data.client.supported_codecs.is_empty()
		&& !data
			.client
			.supported_codecs
			.iter()
			.any(|codec| codec.eq_ignore_ascii_case("h264"))
	{
		return Err("Enable an H.264 encoder in OBS.");
	}
	let prefs = &data.preferences;
	let canvas = prefs.canvases.first().copied().unwrap_or_default();
	if !valid_size(canvas.width, canvas.height) || canvas.framerate.numerator == 0 || canvas.framerate.denominator == 0
	{
		return Err("Invalid canvas resolution or frame rate.");
	}

	let tracks = config
		.max_video_tracks
		.min(prefs.maximum_video_tracks.unwrap_or(u32::MAX));
	let aggregate = config
		.max_aggregate_bitrate_kbps
		.min(prefs.maximum_aggregate_bitrate.unwrap_or(u64::MAX));
	let budget = aggregate.saturating_sub(AAC_KBPS * if prefs.vod_track_audio { 2 } else { 1 });
	let count = u64::from(tracks).min(budget / MIN_VIDEO_KBPS) as usize;
	if count == 0 {
		return Err("Increase the OBS track limit or aggregate bitrate to fit video and audio.");
	}

	let encoder = select_encoder(&data.capabilities, prefs.composition_gpu_index);
	// Fit the output canvas. Round to even dimensions for NV12.
	let height = canvas.height & !1;
	let lower = [2160, 1440, 1080, 720, 480, 360, 240, 144]
		.into_iter()
		.filter(|&h| h < height);
	let sizes: Vec<_> = std::iter::once(height)
		.chain(lower)
		.map(|h| ((canvas.width * h / canvas.height) & !1, h))
		.filter(|&(w, h)| valid_size(w, h))
		.take(count)
		.collect();
	if sizes.is_empty() {
		return Err("Invalid canvas aspect ratio.");
	}
	// Guarantee the codec minimum, then split the remaining Kbps in proportion to
	// linear resolution. Cap at AMF's 100,000 Kbps slider maximum, or u16::MAX for QSV.
	let remaining = budget - MIN_VIDEO_KBPS * sizes.len() as u64;
	// OBS obs-qsv11 stores bitrate in an mfxU16 field, so keep it within u16::MAX.
	let max_video_bitrate = if encoder == "obs_qsv11_v2" {
		u16::MAX as u64
	} else {
		100_000
	};
	let total_height: u128 = sizes.iter().map(|&(_, h)| u128::from(h)).sum();
	let videos = sizes
		.into_iter()
		.map(|(width, height)| {
			let share = u128::from(remaining) * u128::from(height) / total_height;
			let bitrate = (MIN_VIDEO_KBPS + share as u64).min(max_video_bitrate);
			VideoEncoderConfiguration {
				encoder_type: encoder.into(),
				width,
				height,
				framerate: Some(canvas.framerate),
				settings: settings(encoder, bitrate),
				canvas_index: 0,
			}
		})
		.collect();

	let audio = |track_id| AudioEncoderConfiguration {
		codec: "aac".into(),
		track_id,
		channels: prefs.audio_channels.clamp(1, 2),
		settings: json!({"bitrate": AAC_KBPS}),
	};
	Ok(GoLiveConfig {
		meta: Meta {
			service: if data.service.is_empty() {
				"moq-ingest".into()
			} else {
				data.service
			},
			schema_version: SCHEMA_VERSION.into(),
			config_id: String::new(),
		},
		status: Some(Status {
			result: Outcome::Success,
			html_en_us: None,
		}),
		ingest_endpoints: config
			.ingest_urls
			.iter()
			.map(|url| IngestEndpoint {
				protocol: url.scheme().to_ascii_uppercase(),
				url_template: format!("{url}/{{stream_key}}"),
				authentication: None,
			})
			.collect(),
		encoder_configurations: videos,
		audio_configurations: AudioConfigurations {
			live: vec![audio(0)],
			vod: prefs.vod_track_audio.then(|| vec![audio(1)]),
		},
	})
}

const VIDEOTOOLBOX: &str = "com.apple.videotoolbox.videoencoder.ave.avc";

fn select_encoder(capabilities: &Capabilities, index: Option<usize>) -> &'static str {
	let os = &capabilities.system.name;
	let gpus = capabilities.gpu.as_deref().unwrap_or_default();
	let gpu = gpus.get(index.unwrap_or(0)).or_else(|| gpus.first());
	if os.eq_ignore_ascii_case("macOS") || os.eq_ignore_ascii_case("Darwin") {
		return if gpu.is_some() { VIDEOTOOLBOX } else { "obs_x264" };
	}
	let windows = os.eq_ignore_ascii_case("Windows");
	match gpu.map(|gpu| gpu.vendor_id) {
		Some(0x10de) => "obs_nvenc_h264_tex",
		Some(0x1002) if windows => "h264_texture_amf",
		Some(0x8086) if windows => "obs_qsv11_v2",
		Some(0x1002 | 0x8086) => "ffmpeg_vaapi_tex",
		_ => "obs_x264",
	}
}

fn settings(encoder: &str, bitrate: u64) -> Value {
	let mut settings = json!({
		"rate_control": "CBR", "bitrate": bitrate, "keyint_sec": 2, "bf": 0, "repeat_headers": true,
	});
	match encoder {
		VIDEOTOOLBOX => settings["bframes"] = json!(false),
		"obs_nvenc_h264_tex" => {
			settings["tune"] = json!("ull");
			settings["lookahead"] = json!(false);
		}
		"obs_qsv11_v2" => settings["latency"] = json!("ultra-low"),
		"ffmpeg_vaapi_tex" => settings["profile"] = json!("Main"),
		"obs_x264" => settings["tune"] = json!("zerolatency"),
		_ => {}
	}
	settings
}

#[cfg(test)]
mod test;
