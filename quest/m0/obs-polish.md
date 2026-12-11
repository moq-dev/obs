# [S] Fix OBS token-refusal races and empty-frame EOF

## Goal

OBS output token refusals ignore stale callbacks from prior epochs and clear prior refusal state on acceptance, and OBS source skips zero-byte frames instead of flushing FFmpeg with an EOF packet.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-and-dart-polish.md`).

1. **`plugin/src/moq-output.cpp`**: track a generation counter for `PresentToken` refusal callbacks so a late refusal from a superseded session cannot overwrite current state, and clear `token_refusal` when a token is accepted.
2. **`plugin/src/moq-source.cpp`**: return `Sent::Accepted` early when a received frame has zero bytes instead of passing an empty `AVPacket{nullptr, 0}` to `avcodec_send_packet`, which signals decoder EOF. (Drop this second item if [Video source replacement](/quest/m1/obs-moq-video/source.md) removes FFmpeg first.)

Public API: none. Wire: none.
Add unit tests covering OBS empty-frame handling and stale refusal callbacks.

## Related

- [Video source replacement](/quest/m1/obs-moq-video/source.md) - removes FFmpeg video decoding from `moq-source.cpp`
