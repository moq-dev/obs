# [XS] Allow empty broadcast name in moq-source

## Goal

`moq_source` accepts an empty `broadcast` setting and subscribes to the unnamed broadcast at the relay URL's own path, matching `moq_dock` and `moq_output` so a broadcaster can copy a single relay URL with an embedded path and paste it directly into OBS without inventing a separate broadcast name.

## Plan

`plugin/src/moq-dock.cpp` and `plugin/src/moq-output.cpp` already treat the broadcast name as optional (an empty string publishes to the unnamed broadcast at the relay URL path), while `plugin/src/moq-source.cpp` rejects `broadcast.empty()` in `moq_source_update`.

- Change the validity check in `moq_source_update` (`plugin/src/moq-source.cpp`) from `!url.empty() && !broadcast.empty()` to `!url.empty()`.
- Keep `moq_source_get_defaults`'s existing `"obs/test"` default untouched so legacy saved OBS scenes (which omit default-valued settings) continue subscribing to `obs/test` on reload rather than silently retargeting to the unnamed broadcast; users who clear the field and `@moq/obs` callers passing `broadcast: ""` get the unnamed broadcast.
- Update the `broadcast` property label in `moq_source_properties` to `"Broadcast name (optional)"` (matching `plugin/src/moq-dock.cpp:404`) and verify `conn->session->consume()->follow("", nullptr)` resolves the unnamed broadcast cleanly through `moq-cpp`.
- Keep changes tightly scoped because [moq-dev/obs#54](https://github.com/moq-dev/obs/pull/54) is concurrently refactoring `plugin/src/moq-source.cpp` for `moq-video` decode.
- Add unit/integration coverage in `plugin/test/moq-source-test.cpp` verifying that a source with a valid relay URL and empty `broadcast` connects and plays media, while an empty `url` still disconnects and blanks video.

Public API: none. Wire: none.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - touches `plugin/src/moq-source.cpp` concurrently
- [Support off-air staging, preview scene, and optional broadcast in @moq/obs addSource()](/quest/m1/js-add-source-staging.md) - consumes optional `broadcast` from the browser SDK
