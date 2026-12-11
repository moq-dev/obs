# OBS native codecs

## Goal

Remove the MoQ OBS plugin's dependency on OBS/system FFmpeg ABI versions by decoding subscribed video with `moq-video` and subscribed audio with `moq-audio`. Add audio publishing with `moq-audio`, and opt-in video publishing with `moq-video`. OBS retains scene composition, audio mixing, and output timing. This integration serves MoQ publishing and playback, not general OBS recording or other streaming outputs.

## Plan

Migrated from `moq-dev/moq` (`quest/m3/obs-moq-video/`).

Portability and FFmpeg removal lead. The current MoQ source decodes video with `libavcodec`, `libavutil`, and `libswscale`; audio already decodes through `moq-audio`. Its `swresample` linkage is unused. The video source replacement removes the remaining FFmpeg linkage. The plugin reaches codecs through `moq-cpp` over `moq-ffi`; OS frameworks and runtime GPU drivers remain valid dependencies. Verify plugin imports instead of promising a completely static OBS plugin.

Attempt GPU delivery immediately on macOS decode; other platforms keep the CPU path here. Prefer direct surface reuse, allow GPU conversion/blits, and automatically fall back to CPU delivery when import is unavailable or fails. Stats must show the actual decoder/encoder, delivery path, and fallback reason. Retaining a texture handle is insufficient unless pool ownership and synchronization also prevent reuse while work is in flight.

Initial video decoding covers H.264, HEVC, and AV1 where `moq-video` has an available backend. Unsupported codecs produce an actionable error; do not retain an FFmpeg fallback. VP8/VP9 return through their own follow-up quest. Audio playback covers Opus, AAC-LC, and PCM.

Publishing remains opt-in, with one **Use MoQ encoders** choice for video and audio. Keep the existing OBS encoder mode. Internal OBS encoder adapters call `moq-video`/`moq-audio`, preserving OBS's A/V handling and the existing encoded MoQ output. The combined choice is enabled only when both adapters are present. Start with H.264, supported HEVC, and Opus; defer AV1/AAC encoding and PCM publishing UI. Keep bitrate separate from **Low latency**, **Balanced** (default), and **Quality** presets.
