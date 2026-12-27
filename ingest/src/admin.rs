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
use subtle::ConstantTimeEq;

use crate::metrics::Metrics;
use crate::router::{BreakGlassState, Router};
use crate::stream::{StreamRegistry, StreamView};
use crate::target::TargetSpec;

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

#[derive(Deserialize)]
struct UpdateTargetsRequest {
	targets: Vec<TargetSpec>,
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
	Json(body): Json<UpdateTargetsRequest>,
) -> Response {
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

async fn set_break_glass(
	State(state): State<AdminState>,
	Json(next): Json<BreakGlassState>,
) -> Json<BreakGlassResponse> {
	let applied = state.router.set_break_glass(next).await;
	notify_break_glass(&state, applied).await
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
