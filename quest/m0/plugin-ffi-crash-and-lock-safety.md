# [M] Eliminate C/Rust FFI crash hazards, OBS lock inversions, and teardown UAFs in obs-moq

## Goal

Make every C/C++/Rust FFI boundary and OBS lifecycle transition in `plugin/` crash-safe and deadlock-free: fix the remote-triggerable `moq_source` FFmpeg packet-padding over-read and Windows `util_mul_div64` hardware overflow crash, eliminate OBS lock inversions in `MoQOutput` and `MoQSource` plus `MoQWorker` self-detach UAF and destructor signalling, wrap all `extern "C"` OBS callbacks and worker tasks with exception and null guards, and remove the Windows `AllocConsole` process-kill hazard.

Non-goals: rewriting `MoQDock` (owned by [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md)), replacing FFmpeg decoding with `moq-video` (owned by [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md)), or upstream Rust `moq-ffi` changes (tracked by [moq-dev/moq#14073](https://github.com/moq-dev/moq/issues/14073)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Dispatch `MoQOutput::Data(nullptr)` encode-error teardown and `Retarget` `obs_encoder_update()` onto `MoQWorker` so the OBS encoder thread (holding `encoder->callbacks_mutex`) never acquires `signal_mutex` or `encoder->init_mutex` (rejected: unlocking `signal_mutex` around `obs_output_signal_stop` alone, which reopens the Stop-vs-Fail race).
- ✅ Remove the Windows `AllocConsole()` / `freopen()` block in `plugin/src/obs-moq.cpp` because closing the console window kills OBS Studio via `CTRL_CLOSE_EVENT`, relying on terminal launch or upstream host log forwarding ([moq-dev/moq#14074](https://github.com/moq-dev/moq/issues/14074)) instead (rejected: keeping `AllocConsole()` with a `SetConsoleCtrlHandler` workaround).

Steps:

1. **Fix remote-triggerable crashes in `plugin/src/moq-source.cpp`.**
   - Replace `util_mul_div64(timestamp.value, 1'000'000'000, *timestamp.scale)` in `moq_source_nanoseconds` with a cross-platform overflow-safe helper returning `std::optional<uint64_t>`: reject `*timestamp.scale == 0` and any value whose nanosecond result exceeds `INT64_MAX`, eliminating the Windows MSVC `_udiv128` `#DE` (`STATUS_INTEGER_OVERFLOW`) crash, Linux/macOS `(rem * 1e9)` 64-bit overflow, and `AV_NOPTS_VALUE` / negative `AVPacket::pts` corruption. Drop or log invalid-timestamp frames cleanly.
   - In `moq_source_send_packet` and `moq_source_prepare_decoder`: reject payloads/extradata exceeding `INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE`, fail decoder init cleanly if `av_mallocz` returns `nullptr`, and copy `frame_data.payload` into a reusable `VideoDecoder` buffer with `AV_INPUT_BUFFER_PADDING_SIZE` trailing zero bytes before calling `avcodec_send_packet`.

2. **Eliminate OBS lock inversions and teardown hazards (`plugin/src/moq-output.cpp`, `plugin/src/moq-output.h`, `plugin/src/moq-worker.h`, `plugin/src/moq-source.cpp`).**
   - **`MoQOutput::Data(nullptr)`**: post encode-error teardown + `obs_output_signal_stop(output, OBS_OUTPUT_ENCODE_ERROR)` to `worker` (recording an atomic encode-error flag so subsequent packets drop immediately) instead of locking `signal_mutex` on the encoder thread while `libobs` holds `encoder->callbacks_mutex`.
   - **`MoQOutput::Retarget` / `SetBitrate`**: stop calling `obs_encoder_update()` inside `VideoData()` while holding `media_mutex` and `encoder->callbacks_mutex`; dispatch `SetBitrate()` onto `worker` via `OBSWeakEncoder` (upgraded outside `media_mutex`), matching OBS's `rtmp-stream.c`. Tag every queued retune with a monotonic attempt/generation ID (incremented before `Reset()` restores configured encoder bitrates) so a stale queued retune can never run after `Reset()` and overwrite the restored bitrate, or serialize bitrate restore through the same `worker` queue after cancelling pending retunes.
   - **`MoQOutput::Reset()`**: call `lock.unlock()` on `media_mutex` before invoking `retired->shutdown()`, `drain.wait_for(0)`, and `retired->closed()` across FFI.
   - **`MoQOutput::Start()`**: validate `service`, `server`, `path`/`next_route`, `MoQSettings::Configure`, and `moq::Client::init` before mutating encoders via `CapEncoders()` or calling `obs_output_initialize_encoders()`; check the `bool` return of `obs_output_begin_data_capture(output, 0)` and call `Reset()` + return `false` if it fails; guard `this->path` under lock.
   - **`~MoQOutput()` and `MoQWorker::Stop()`**: call `Stop(false)` in `~MoQOutput()` so destruction never emits `obs_output_signal_stop` on an output mid-destroy; bound the total drain wait across `draining` (e.g. 2 s total deadline, cancelling remaining sessions on timeout) so OBS exit cannot hang; ensure `MoQOutput` cannot be destroyed synchronously on its own worker thread inside `obs_output_signal_stop` (hold a lifetime guard or prevent self-detach UAF in `MoQWorker::Stop()`).
   - **`moq_source` video output lock hygiene**: release `ctx->mutex` before `obs_source_output_video()` (matching `obs_source_output_audio()`) and before every `moq_source_blank_video()` call so `libobs` is never invoked under `ctx->mutex`.

3. **Add C ABI exception guards, null checks, and remove Windows `AllocConsole` (`plugin/src/*.cpp`, `plugin/src/moq-worker.h`).**
   - Add a small shared helper wrapping every `extern "C"` OBS module/output/source/service/audio-encoder callback and `MoQWorker::Run`'s `task()` call in `try { ... } catch (const std::exception &e) { LOG_ERROR(...); } catch (...) { LOG_ERROR(...); }` so C++ exceptions never unwind across `libobs` C frames or call `std::terminate()`.
   - Null-guard `obs_encoder_get_codec` in `moq-output.cpp`, `obs_data_get_string` in `moq-service.cpp` / `moq-audio-encoder.cpp` / `moq-encoder-rate.h` / `moq-encoder-latency.h`, and `frame` / `frame->data[0]` in `moq-audio-encoder.cpp`.
   - Remove the `#ifdef _WIN64` `AllocConsole()` + `freopen("CONOUT$", ...)` block from `plugin/src/obs-moq.cpp`.

4. **Validation.**
   - Extend `plugin/test/moq-source-test.cpp`, `plugin/test/moq-output-test.cpp`, and `plugin/test/moq-audio-encoder-test.cpp` to cover: zero-scale and overflowing `moq::Timestamp` values, padded packet buffers with `AV_INPUT_BUFFER_PADDING_SIZE` zero tail, `obs_output_begin_data_capture` returning `false`, `Data(nullptr)` racing `Stop()`/`Fail()` without deadlock, a queued `SetBitrate()` retune racing `Reset()` leaving the user's configured bitrate intact, `~MoQOutput()` emitting no stop signal, and null OBS getter inputs.
   - Run `just ci`, `just plugin test` (ThreadSanitizer), and `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.

## Related

- [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md) - also touches `plugin/src/moq-output.cpp`
- [Make MoQSource self-healing with reconnect backoff, track recovery, PTS rebasing, and status UX](/quest/m0/source-resilience-and-diagnostics.md) - also touches `plugin/src/moq-source.cpp`
- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - eliminates `MoQDock` teardown UAF and cross-thread `QPointer`
- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - removes FFmpeg video decoding from `moq-source.cpp` (safe timestamp helper remains needed)
