//! HTTP Admin, observability, and break-glass control API.

use std::sync::Arc;
use std::sync::atomic::Ordering;

use axum::extract::{Path, Request, State};
use axum::http::{StatusCode, header};
use axum::middleware::{Next, from_fn_with_state};
use axum::response::{IntoResponse, Response};
use axum::routing::{delete, get, put};
use axum::{Json, Router as AxumRouter};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use subtle::ConstantTimeEq;

use crate::metrics::Metrics;
use crate::router::{BreakGlassState, Router};
use crate::stream::{StreamRegistry, StreamView};
use crate::target::{TargetSpec, validate_targets_strict};

#[derive(Clone)]
pub struct AdminState {
	pub router: Arc<Router>,
	pub registry: Arc<StreamRegistry>,
	pub metrics: Arc<Metrics>,
	pub token: Option<String>,
}

#[derive(Serialize)]
struct HealthResponse {
	status: &'static str,
	active_streams: usize,
	break_glass_active: bool,
}

#[derive(Serialize)]
struct StreamsResponse {
	streams: Vec<StreamView>,
}

struct UpdateTargetsRequest {
	targets: Vec<TargetSpec>,
}

fn parse_update_targets(value: Value) -> Result<UpdateTargetsRequest, (StatusCode, String)> {
	let object = value.as_object().ok_or_else(|| {
		(
			StatusCode::UNPROCESSABLE_ENTITY,
			"targets request must be a JSON object".into(),
		)
	})?;
	if object.keys().any(|key| key != "targets") {
		return Err((
			StatusCode::UNPROCESSABLE_ENTITY,
			"targets request contains an unknown field".into(),
		));
	}
	let values = object.get("targets").and_then(Value::as_array).ok_or_else(|| {
		(
			StatusCode::UNPROCESSABLE_ENTITY,
			"targets request requires an array".into(),
		)
	})?;
	let mut targets = Vec::with_capacity(values.len());
	for (index, value) in values.iter().enumerate() {
		match serde_json::from_value::<TargetSpec>(value.clone()) {
			Ok(target) => targets.push(target),
			Err(error) => {
				let message = error.to_string();
				let schema_error = message.contains("unknown field")
					|| message.contains("missing field")
					|| message.contains("invalid type")
					|| message.contains("unknown variant")
					|| message.contains("stream_key is only valid")
					|| message.contains("broadcast is only valid")
					|| message.contains("unsupported target kind");
				let status = if schema_error {
					StatusCode::UNPROCESSABLE_ENTITY
				} else {
					StatusCode::BAD_REQUEST
				};
				let message = if status == StatusCode::UNPROCESSABLE_ENTITY {
					format!("target {index} has an invalid schema")
				} else {
					format!("target {index} has an invalid destination")
				};
				return Err((status, message));
			}
		}
	}
	Ok(UpdateTargetsRequest { targets })
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct BreakGlassRequest {
	#[serde(default)]
	disabled_groups: std::collections::BTreeSet<String>,
	#[serde(default)]
	promoted_groups: std::collections::BTreeSet<String>,
	#[serde(default)]
	reason: Option<String>,
}

impl BreakGlassRequest {
	fn validate(&self) -> anyhow::Result<()> {
		anyhow::ensure!(
			!self.disabled_groups.is_empty() || !self.promoted_groups.is_empty(),
			"at least one disabled_groups or promoted_groups entry is required; use DELETE /v1/break-glass to clear"
		);
		for group in self.disabled_groups.iter().chain(self.promoted_groups.iter()) {
			anyhow::ensure!(!group.trim().is_empty(), "break-glass group names must not be blank");
		}
		anyhow::ensure!(
			self.disabled_groups.is_disjoint(&self.promoted_groups),
			"a break-glass group cannot be both disabled and promoted"
		);
		Ok(())
	}

	fn state(&self) -> BreakGlassState {
		BreakGlassState {
			disabled_groups: self.disabled_groups.clone(),
			promoted_groups: self.promoted_groups.clone(),
			reason: self.reason.clone(),
			updated_at: None,
		}
	}
}

#[derive(Serialize)]
struct BreakGlassResponse {
	state: BreakGlassState,
	streams_notified: usize,
}

#[derive(Serialize)]
struct ErrorResponse {
	error: String,
}

/// Build the Axum router for `/healthz`, `/metrics`, and `/v1/*` control endpoints.
pub fn router(state: AdminState) -> AxumRouter {
	let protected = AxumRouter::new()
		.route("/metrics", get(metrics))
		.route("/v1/streams", get(list_streams))
		.route("/v1/streams/{id}/targets", put(update_stream_targets))
		.route("/v1/streams/{id}", delete(terminate_stream))
		.route(
			"/v1/break-glass",
			get(get_break_glass).post(set_break_glass).delete(clear_break_glass),
		)
		.route_layer(from_fn_with_state(state.clone(), require_bearer_auth));

	AxumRouter::new()
		.route("/healthz", get(healthz))
		.merge(protected)
		.with_state(state)
}

async fn require_bearer_auth(State(state): State<AdminState>, request: Request, next: Next) -> Response {
	let Some(expected) = state.token else {
		return next.run(request).await;
	};
	let provided = request
		.headers()
		.get(header::AUTHORIZATION)
		.and_then(|v| v.to_str().ok())
		.and_then(|v| v.strip_prefix("Bearer "));
	if provided.is_some_and(|value| bool::from(value.as_bytes().ct_eq(expected.as_bytes()))) {
		next.run(request).await
	} else {
		(
			StatusCode::UNAUTHORIZED,
			Json(ErrorResponse {
				error: "missing or invalid bearer token".into(),
			}),
		)
			.into_response()
	}
}

async fn healthz(State(state): State<AdminState>) -> Json<HealthResponse> {
	let active_streams = state.registry.active_count().await;
	let break_glass_active = state.router.break_glass().await.is_active();
	Json(HealthResponse {
		status: "ok",
		active_streams,
		break_glass_active,
	})
}

async fn metrics(State(state): State<AdminState>) -> impl IntoResponse {
	(
		[(header::CONTENT_TYPE, "text/plain; version=0.0.4; charset=utf-8")],
		state.metrics.render_prometheus(),
	)
}

async fn list_streams(State(state): State<AdminState>) -> Json<StreamsResponse> {
	let streams = state.registry.list().await;
	Json(StreamsResponse { streams })
}

async fn update_stream_targets(
	State(state): State<AdminState>,
	Path(id): Path<String>,
	Json(value): Json<Value>,
) -> Response {
	let body = match parse_update_targets(value) {
		Ok(body) => body,
		Err((status, error)) => return (status, Json(ErrorResponse { error })).into_response(),
	};
	if let Err(err) = validate_targets_strict(&body.targets) {
		return (StatusCode::BAD_REQUEST, Json(ErrorResponse { error: err.to_string() })).into_response();
	}
	if state.registry.update_targets(&id, body.targets).await {
		StatusCode::ACCEPTED.into_response()
	} else {
		(
			StatusCode::NOT_FOUND,
			Json(ErrorResponse {
				error: format!("stream `{id}` not found"),
			}),
		)
			.into_response()
	}
}

async fn terminate_stream(State(state): State<AdminState>, Path(id): Path<String>) -> Response {
	if state.registry.terminate(&id).await {
		StatusCode::ACCEPTED.into_response()
	} else {
		(
			StatusCode::NOT_FOUND,
			Json(ErrorResponse {
				error: format!("stream `{id}` not found"),
			}),
		)
			.into_response()
	}
}

async fn get_break_glass(State(state): State<AdminState>) -> Json<BreakGlassState> {
	Json(state.router.break_glass().await)
}

async fn set_break_glass(State(state): State<AdminState>, Json(next): Json<BreakGlassRequest>) -> Response {
	if let Err(err) = next.validate() {
		return (StatusCode::BAD_REQUEST, Json(ErrorResponse { error: err.to_string() })).into_response();
	}
	let applied = state.router.set_break_glass(next.state()).await;
	notify_break_glass(&state, applied).await.into_response()
}

async fn clear_break_glass(State(state): State<AdminState>) -> Json<BreakGlassResponse> {
	let cleared = state.router.clear_break_glass().await;
	notify_break_glass(&state, cleared).await
}

async fn notify_break_glass(admin: &AdminState, state: BreakGlassState) -> Json<BreakGlassResponse> {
	admin.metrics.break_glass_updates_total.fetch_add(1, Ordering::Relaxed);
	let streams_notified = admin.registry.apply_break_glass(state.clone()).await;
	Json(BreakGlassResponse {
		state,
		streams_notified,
	})
}
