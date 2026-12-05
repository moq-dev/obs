//! HTTP Admin, observability, and break-glass control API.

use std::sync::Arc;
use std::sync::atomic::Ordering;

use axum::extract::{Path, State};
use axum::http::{HeaderMap, StatusCode, header};
use axum::response::{IntoResponse, Response};
use axum::routing::{delete, get, post, put};
use axum::{Json, Router as AxumRouter};
use serde::{Deserialize, Serialize};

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
    AxumRouter::new()
        .route("/healthz", get(healthz))
        .route("/metrics", get(metrics))
        .route("/v1/streams", get(list_streams))
        .route("/v1/streams/{id}/targets", put(update_stream_targets))
        .route("/v1/streams/{id}", delete(terminate_stream))
        .route("/v1/break-glass", get(get_break_glass))
        .route("/v1/break-glass", post(set_break_glass))
        .route("/v1/break-glass", delete(clear_break_glass))
        .with_state(state)
}

fn check_auth(headers: &HeaderMap, expected: Option<&str>) -> Result<(), Response> {
    let Some(expected) = expected else {
        return Ok(());
    };
    let provided = headers
        .get(header::AUTHORIZATION)
        .and_then(|v| v.to_str().ok())
        .and_then(|v| v.strip_prefix("Bearer "));
    if provided == Some(expected) {
        Ok(())
    } else {
        Err((
            StatusCode::UNAUTHORIZED,
            Json(ErrorResponse {
                error: "missing or invalid bearer token".into(),
            }),
        )
            .into_response())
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

async fn metrics(State(state): State<AdminState>, headers: HeaderMap) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
    (
        StatusCode::OK,
        [(
            header::CONTENT_TYPE,
            "text/plain; version=0.0.4; charset=utf-8",
        )],
        state.metrics.render_prometheus(),
    )
        .into_response()
}

async fn list_streams(State(state): State<AdminState>, headers: HeaderMap) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
    let streams = state.registry.list().await;
    Json(StreamsResponse { streams }).into_response()
}

async fn update_stream_targets(
    State(state): State<AdminState>,
    headers: HeaderMap,
    Path(id): Path<String>,
    Json(body): Json<UpdateTargetsRequest>,
) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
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

async fn terminate_stream(
    State(state): State<AdminState>,
    headers: HeaderMap,
    Path(id): Path<String>,
) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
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

async fn get_break_glass(State(state): State<AdminState>, headers: HeaderMap) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
    let current = state.router.break_glass().await;
    Json(current).into_response()
}

async fn set_break_glass(
    State(state): State<AdminState>,
    headers: HeaderMap,
    Json(next): Json<BreakGlassState>,
) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
    let applied = state.router.set_break_glass(next).await;
    state
        .metrics
        .break_glass_updates_total
        .fetch_add(1, Ordering::Relaxed);
    let streams_notified = state.registry.apply_break_glass(applied.clone()).await;
    Json(BreakGlassResponse {
        state: applied,
        streams_notified,
    })
    .into_response()
}

async fn clear_break_glass(State(state): State<AdminState>, headers: HeaderMap) -> Response {
    if let Err(resp) = check_auth(&headers, state.token.as_deref()) {
        return resp;
    }
    let cleared = state.router.clear_break_glass().await;
    state
        .metrics
        .break_glass_updates_total
        .fetch_add(1, Ordering::Relaxed);
    let streams_notified = state.registry.apply_break_glass(cleared.clone()).await;
    Json(BreakGlassResponse {
        state: cleared,
        streams_notified,
    })
    .into_response()
}
