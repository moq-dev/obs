//! HTTP Admin, observability, and break-glass control API.

use std::sync::Arc;
use std::sync::atomic::Ordering;

use axum::extract::{Path, Request, State, rejection::JsonRejection};
use axum::http::{StatusCode, header};
use axum::middleware::{Next, from_fn_with_state};
use axum::response::{IntoResponse, Response};
use axum::routing::{delete, get, put};
use axum::{Json, Router as AxumRouter};
use serde::Serialize;
use serde_json::Value;
use subtle::ConstantTimeEq;

use crate::metrics::Metrics;
use crate::router::{BreakGlassState, Router};
use crate::stream::{StreamRegistry, StreamView};
use crate::target::{TargetJsonError, TargetSpec, parse_target_json, validate_targets_strict};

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

type ApiError = (StatusCode, Json<ErrorResponse>);

fn error(status: StatusCode, message: impl Into<String>) -> ApiError {
	(status, Json(ErrorResponse { error: message.into() }))
}

fn schema(message: impl Into<String>) -> ApiError {
	error(StatusCode::UNPROCESSABLE_ENTITY, message)
}

fn json_body(body: Result<Json<Value>, JsonRejection>) -> Result<Value, ApiError> {
	body.map(|Json(value)| value).map_err(|rejection| {
		let status = rejection.status();
		let message = match status {
			StatusCode::UNSUPPORTED_MEDIA_TYPE => "expected application/json",
			StatusCode::PAYLOAD_TOO_LARGE => "request body too large",
			_ => "invalid JSON request",
		};
		error(status, message)
	})
}

fn parse_update_targets(value: Value) -> Result<Vec<TargetSpec>, ApiError> {
	let object = value
		.as_object()
		.ok_or_else(|| schema("targets request must be an object"))?;
	if object.keys().any(|key| key != "targets") {
		return Err(schema("targets request contains an unknown field"));
	}
	let values = object
		.get("targets")
		.and_then(Value::as_array)
		.ok_or_else(|| schema("targets must be an array"))?;
	let targets = values
		.iter()
		.enumerate()
		.map(|(index, value)| {
			parse_target_json(value).map_err(|err| match err {
				TargetJsonError::Schema(field) => schema(format!("target {index} invalid schema: {field}")),
				TargetJsonError::Url => error(StatusCode::BAD_REQUEST, format!("target {index} invalid URL")),
			})
		})
		.collect::<Result<Vec<_>, _>>()?;
	validate_targets_strict(&targets).map_err(|err| error(StatusCode::BAD_REQUEST, err.to_string()))?;
	Ok(targets)
}

fn parse_break_glass(value: Value) -> Result<BreakGlassState, ApiError> {
	let object = value
		.as_object()
		.ok_or_else(|| schema("break-glass request must be an object"))?;
	if object
		.keys()
		.any(|key| !matches!(key.as_str(), "disabled_groups" | "promoted_groups" | "reason"))
	{
		return Err(schema(
			"unknown field, expected disabled_groups, promoted_groups or reason",
		));
	}
	let groups = |field: &str| {
		let Some(value) = object.get(field) else {
			return Ok(Default::default());
		};
		serde::Deserialize::deserialize(value).map_err(|_| schema(format!("{field} must be an array of strings")))
	};
	let reason = match object.get("reason") {
		None | Some(Value::Null) => None,
		Some(value) => Some(
			value
				.as_str()
				.ok_or_else(|| schema("reason must be a string"))?
				.to_owned(),
		),
	};
	Ok(BreakGlassState {
		disabled_groups: groups("disabled_groups")?,
		promoted_groups: groups("promoted_groups")?,
		reason,
		updated_at: None,
	})
}

fn validate_break_glass(state: &BreakGlassState) -> anyhow::Result<()> {
	anyhow::ensure!(
		!state.disabled_groups.is_empty() || !state.promoted_groups.is_empty(),
		"at least one disabled_groups or promoted_groups entry is required; use DELETE /v1/break-glass to clear"
	);
	for group in state.disabled_groups.iter().chain(state.promoted_groups.iter()) {
		anyhow::ensure!(!group.trim().is_empty(), "break-glass group names must not be blank");
	}
	anyhow::ensure!(
		state.disabled_groups.is_disjoint(&state.promoted_groups),
		"a break-glass group cannot be both disabled and promoted"
	);
	Ok(())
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
	body: Result<Json<Value>, JsonRejection>,
) -> Result<StatusCode, ApiError> {
	let targets = parse_update_targets(json_body(body)?)?;
	if state.registry.update_targets(&id, targets).await {
		Ok(StatusCode::ACCEPTED)
	} else {
		Err(error(StatusCode::NOT_FOUND, "stream not found"))
	}
}

async fn terminate_stream(State(state): State<AdminState>, Path(id): Path<String>) -> Result<StatusCode, ApiError> {
	if state.registry.terminate(&id).await {
		Ok(StatusCode::ACCEPTED)
	} else {
		Err(error(StatusCode::NOT_FOUND, "stream not found"))
	}
}

async fn get_break_glass(State(state): State<AdminState>) -> Json<BreakGlassState> {
	Json(state.router.break_glass().await)
}

async fn set_break_glass(
	State(state): State<AdminState>,
	body: Result<Json<Value>, JsonRejection>,
) -> Result<Json<BreakGlassResponse>, ApiError> {
	let next = parse_break_glass(json_body(body)?)?;
	validate_break_glass(&next).map_err(|err| error(StatusCode::BAD_REQUEST, err.to_string()))?;
	let applied = state.router.set_break_glass(next).await;
	Ok(notify_break_glass(&state, applied).await)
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

#[cfg(test)]
mod test;
