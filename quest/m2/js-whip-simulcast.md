# [S] Add multi-rendition WHIP simulcast support to @moq/obs

## Goal

Allow `renditions?: number` (1–10, default 1) on `@moq/obs` `Destination` `{ kind: "whip", url, token?, renditions? }` in `js/src/obs.ts` and write `Stream1/WHIPSimulcastTotalLayers` accordingly instead of hardcoding `"1"`, giving stock OBS 33 users multi-rendition ABR over WHIP → MoQ once `moq-webrtc` separates simulcast layers by `(mid, rid)` ([moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065)).

Non-goals: changing `moq-webrtc`'s SDP/RID handling (owned by [moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065)), adding WHIP ingest to `moq-ingest` (explicit anti-goal in `VISION.md`), or breaking `@moq/obs` `0.22.x` compatibility (strictly additive option).

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Track enabling `renditions` on `@moq/obs` WHIP destinations once upstream [moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065) (`quest/0.23.x/webrtc-whip-simulcast-rid.md`) lands so stock-OBS WHIP → MoQ delivers full multi-rendition ABR (rejected: leaving `WHIPSimulcastTotalLayers` permanently hardcoded to `"1"`).

Steps:

1. **Allow `renditions` on WHIP destinations (`js/src/obs.ts`).**
   - Add `/** Video simulcast layers to publish, 1 to 10. Defaults to 1. */ renditions?: number;` to the `kind: "whip"` branch of `Destination`.
   - Validate `renditions` with the same `1..=MAX_RENDITIONS` integer check used by `kind: "moq"`.
   - Pass `String(renditions)` to `["Stream1", "WHIPSimulcastTotalLayers", ...]` for both `moq` and `whip` destinations instead of hardcoding `"1"` for `whip`, and ensure `stale` profile-reload checks trigger when `renditions > 1` changes with video settings.

2. **Add unit/property tests and verify end-to-end (`js/src/obs.test.ts`, `js/README.md`, `llms.txt`).**
   - Extend `js/src/obs.test.ts` (including `fast-check` validation properties) for `kind: "whip"` with omitted, `1`, `3`, and out-of-range `renditions`, verifying `Stream1/WHIPSimulcastTotalLayers` and profile reload behavior.
   - Verify end-to-end with stock OBS 33 publishing 3 WHIP simulcast layers to `moq import webrtc` (built with [moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065)) and confirm all three video renditions plus Opus audio appear in `catalog.json` and decode cleanly.
   - Document `renditions` on WHIP destinations in `js/README.md` and `llms.txt`.

3. **Validation.**
   - Run `just ci` (`ts-tsc`, `ts-test`, `ts-biome`, `ts-pack`, `contracts`, `format`).

Public API: additive (`renditions?: number` on `Destination` `kind: "whip"`). Wire: none.

## Waiting

- moq-dev/moq: land [moq-dev/moq#15065](https://github.com/moq-dev/moq/issues/15065) (`quest/0.23.x/webrtc-whip-simulcast-rid.md`, separating WHIP simulcast layers by `(mid, rid)` in `moq-webrtc`) and ship a `moq-cli-v*` release carrying it (check both `gh issue view 15065 --repo moq-dev/moq --json state` and `gh release list --repo moq-dev/moq | grep moq-cli-v`).
