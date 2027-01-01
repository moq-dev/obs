# [S] Verify MoQService with OBS service auto-discovery and add bearer_token property

## Goal

Add the missing `bearer_token` password property to `MoQService::Properties()` in `plugin/src/moq-service.cpp` so OBS Studio's native **Settings → Stream** UI exposes all three service fields (`server`, `key`, `bearer_token`) cleanly under OBS's merged service auto-discovery ([obsproject/obs-studio#12911](https://github.com/obsproject/obs-studio/pull/12911)), verify native `MoQ` service selection and Go Live end-to-end in an OBS build containing `#12911`, and document the findings and any follow-up `moq-dock.cpp` simplification path.

Non-goals: deleting `moq-dock.cpp` while OBS 33.0 users still lack `#12911`, changing existing service settings keys (`server`, `key`, `bearer_token`, `insecure_tls_origin`, `keylog`, `protocol_version`), or posting upstream PRs/comments to `obsproject/obs-studio` (maintainer owns upstream outreach per `VISION.md`).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Add `bearer_token` to `MoQService::Properties()` and verify `moq_service` under merged `obsproject/obs-studio#12911` service auto-discovery to keep `obs-moq` lean and upstream-ready per `VISION.md` (rejected: leaving `bearer_token` omitted from `MoQService::Properties()` and untested against `#12911`).

Steps:

1. **Expose `bearer_token` in `MoQService::Properties()` (`plugin/src/moq-service.cpp`, `plugin/test/`).**
   - Add `obs_properties_add_text(ppts, "bearer_token", "Bearer token (optional)", OBS_TEXT_PASSWORD)` right after `"key"` in `MoQService::Properties()` (matching `MoQService::Update()` and `MoQService::GetConnectInfo()`), with a concise description noting that tokens require an encrypted relay URL.
   - Update the stale comment in `plugin/src/moq-service.cpp:54` (*"OBS's Stream page hides these"*) to accurately reflect how OBS 33 vs OBS with `#12911` renders service properties, and check whether the debug keys (`insecure_tls_origin`, `keylog`, `protocol_version`) should stay visible with clear descriptions or be hidden/marked in OBS's native Stream page.
   - Add unit test coverage in `plugin/test/` verifying `MoQService::Properties()` includes `server`, `key`, and password-typed `bearer_token`, and that `Defaults`/`Update`/`CanTryToConnect` remain unchanged.

2. **Verify end-to-end against OBS with `#12911`.**
   - Build or run an OBS Studio build that includes `obsproject/obs-studio#12911` (`frontend: Auto-discovery of registered services`) with `obs-moq` loaded.
   - Confirm `MoQ` appears automatically under **Settings → Stream → Service**, configuring URL, Path, and Bearer token works without opening the MoQ dock, and clicking OBS's native **Start Streaming** connects and publishes cleanly to a relay (verified with a playback check).
   - Confirm `MoQService::Update()` still peels `?jwt=` safely (and flags malformed/duplicate JWTs) and that `MoQOutput` (`plugin/src/moq-output.cpp` via `MoQValidateRelayUrl`) refuses cleartext relay URLs carrying a token on **Start Streaming** when configured through Settings → Stream, and note whether `moq-dock.cpp`'s profile-override machinery can be simplified once OBS 34 becomes the plugin floor.

3. **Sync docs and validate (`plugin/README.md`, `llms.txt`).**
   - Document native **Settings → Stream** discovery support (and OBS version requirement) concisely in `plugin/README.md`.
   - Run `just ci` (`plugin-check`, `plugin-compile`, `plugin-unit`, `plugin-tsan`, `plugin-asan`, `plugin-obs-ci`, `contracts`, `format`).

Public API: none (adds `bearer_token` UI property to `MoQService::Properties()` for the existing `bearer_token` service setting). Wire: none.
