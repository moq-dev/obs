# [M] Replace 21-knob MoQSettings DSL and MoQAdvancedDialog with 3 direct service properties

## Goal

Delete the 21-knob `MoQSettings` schema reflection DSL (`plugin/src/moq-settings.{h,cpp}`), the Qt `MoQAdvancedDialog` / `MoQAdvancedPanel` form generator (`plugin/src/moq-advanced-dialog.{h,cpp}`), and `plugin/test/moq-settings-test.cpp` (~1,150 LoC removed), replacing them with three direct properties on `moq_service` using fresh keys (`insecure_tls`, `keylog`, and optional `protocol_version`) with no dock advanced dialog or checkboxes.

Non-goals: keeping scene-collection migration shims (`LEGACY_IDLE_TIMEOUT_DEFAULT_MS`), carrying over legacy `advanced`-gated keys, or adding env-var config parsing to `moq-ffi`.

## Plan

Decided 2026-12-24 (maintainer, `/quest-plan`):
- ✅ Replace the 21-knob `MoQSettings` DSL and `MoQAdvancedDialog` with 3 direct properties (`insecure_tls`, `keylog`, optional `protocol_version`) on `moq_service` only—no Advanced dialog or checkboxes in `MoQDock`—and update `doc/bin/obs.md` via [moq-dev/moq#13831](https://github.com/moq-dev/moq/issues/13831) (rejected: keeping only `quic_keylog`; adding a TLS/keylog row in the thin dock; keeping `MoQAdvancedDialog` and only trimming 0.23 knobs; dropping). Stock OBS **Settings → Stream** hides third-party `moq_service` properties, so these debug knobs are intentionally headless (`obs-websocket` `SetStreamServiceSettings` or editing the profile's `service.json`), while local self-signed dev relays work out of the box over `http://` fingerprint auto-fetch without disabling TLS verification.

Steps:
- Delete `plugin/src/moq-settings.h`, `plugin/src/moq-settings.cpp`, `plugin/src/moq-advanced-dialog.h`, `plugin/src/moq-advanced-dialog.cpp`, and `plugin/test/moq-settings-test.cpp`; remove them from `plugin/CMakeLists.txt` and `plugin/sh/unit.sh`.
- Use fresh storage key names (`insecure_tls`, `keylog`, `protocol_version`) and ignore the retired `advanced` / `tls_disable_verify` / `quic_keylog` / `version` keys on `moq_service`: legacy profiles saved with `advanced = false, tls_disable_verify = true` (or `quic_keylog = true`) previously ignored those fields, so reading the old names without the `advanced` gate would silently disable TLS verification on upgrade or break Go Live when `SSLKEYLOGFILE` is unset.
- In `plugin/src/moq-service.cpp`:
  - Expose `insecure_tls` (bool, default `false`), `keylog` (bool, default `false`), and `protocol_version` (editable string/list from `moq::versions()`, default `""` for automatic) directly in `MoQService::Properties()` and `MoQService::Defaults()`.
  - Drop `MoQSettings::Migrate` / `AddProperties` / `Defaults`.
- In `plugin/src/moq-output.cpp`:
  - Read `insecure_tls`, `keylog`, and non-empty `protocol_version` directly from `service_settings` onto `moq::ClientConfig` (`config.tls.insecure`, `config.quic.keylog`, `config.versions`); rely on `moq::Client::init(config)` to surface any invalid version string.
- In `plugin/src/moq-dock.cpp` / `.h`:
  - Remove `advancedButton`, `advanced` `OBSDataAutoRelease`, `OpenAdvanced()`, `MoQHintLabel` dependency, and `advanced` JSON load/save (keeps `MoQHintLabel` out of `moq-advanced-dialog.h`; if `MoQDock` still exists before `thin-moq-dock.md` lands, inline plain `QLabel`s or a tiny local helper).
- Update `plugin/test/moq-output-test.cpp` (drop the `MoQSettings::Configure` stub; test `insecure_tls`, `keylog`, invalid `protocol_version`, and verify legacy `advanced=false, tls_disable_verify=true` leaves `config.tls.insecure` false) and document the breaking settings removal and key rename in `plugin/MIGRATE.md`.
- File a follow-up issue on `moq-dev/moq` in PR `## Follow-ups` so `doc/bin/obs.md` updates once this merges (replacing closed [moq-dev/moq#13831](https://github.com/moq-dev/moq/issues/13831)).
- Validate with `just ci` and `just plugin test` (TSan).

Public API: breaking removal of 18 advanced `moq_service` / `dock.json` settings keys and the dock's Advanced dialog (documented in `plugin/MIGRATE.md`). Wire: none.

## Related

- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - removes remaining dock UI around `advancedButton`
- [Deduplicate libobs unit-test stubs into one shared header](/quest/m1/simplify/plugin-test-stubs.md) - touches test stubs
