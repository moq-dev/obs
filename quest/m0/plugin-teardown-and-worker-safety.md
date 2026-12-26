# [M] Fix MoQOutput teardown/worker UAF, idle origin-cache retention, and MoQService races

## Goal

Eliminate use-after-free, detached-thread unload crashes, unbounded idle session/origin-cache retention, and service connect-info data races across `MoQOutput`, `MoQWorker`, `obs_module_unload`, and `MoQService` during OBS exit-while-streaming, profile switches, live token updates, and repeated 24-hour stream stop/start cycles.

Non-goals: changing OBS health counters or origin-cache byte caps (owned by [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md)), or rewriting `MoQDock` (owned by [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md)).

## Plan

Root causes identified by static audit:
1. **Worker self-destruction detaches an untracked thread and pins `OBSOutput` past `obs_shutdown()` (`plugin/src/moq-output.cpp`, `plugin/src/moq-worker.h`, `plugin/src/obs-moq.cpp`).**
   - `MoQOutput::Fail()` (`moq-output.cpp:424`) and `MoQOutput::Data(nullptr)` (`moq-output.cpp:728`) acquire a strong `OBSOutput` ref on `MoQOutput::worker` across `obs_output_signal_stop()`.
   - If the OBS main thread drops its `obs_output_t *` during `obs_shutdown()` or a profile switch while `worker` holds that strong ref, `obs_output_actual_destroy()` is deferred past `obs_free_data()` / `obs_module_unload()`, or runs on `worker` when the frontend releases its last ref inside the `"stop"` signal.
   - When `~MoQOutput()` runs on `worker`, `MoQWorker::Stop()` (`moq-worker.h:71-73`) calls `thread.detach()`. `obs_module_unload()` (`obs-moq.cpp:66`) only calls `moq::shutdown()` and never joins detached worker threads, leaving module code executing across `dlclose`/`FreeLibrary`.
2. **`MoQWorker::Stop()` leaks pending alarms and `WakeAt()` ignores `accepting` (`plugin/src/moq-worker.h`).**
   - `MoQWorker::Stop()` (`moq-worker.h:57-66`) swaps and clears `state->tasks` but never clears `state->alarm`.
   - `MoQWorker::WakeAt()` (`moq-worker.h:47-53`) installs `state->alarm` without checking `state->accepting`, allowing a late alarm post to pin captured `shared_ptr`s or raw pointers in `State` for the lifetime of any `Executor` handle held by `moq-ffi`.
3. **`MoQOutput::draining` retains retired `moq::Session` and its `OriginProducer` cache indefinitely while idle (`plugin/src/moq-output.cpp`).**
   - `MoQOutput::Reset()` (`moq-output.cpp:515-527`) only prunes `draining` when another non-null `retired` session is pushed. After stopping a stream, the retired `moq::Session` (which holds `OriginProducer` and its buffered media cache, up to 64 MiB once bounded) stays alive in `draining` until the next connected stream stops or `~MoQOutput()` destroys the output.
4. **`MoQService` has unsynchronized `Update()` vs `GetConnectInfo()` / `get_url()` / `CanTryToConnect()` data races (`plugin/src/moq-service.cpp`, `plugin/src/moq-service.h`).**
   - `server`, `path`, and `token` are unsynchronized `std::string` members. Concurrent `obs_service_update()` on the Qt/UI thread (e.g. token renewal or `obs-websocket` `SetStreamServiceSettings`) and `obs_service_get_connect_info()` / `obs_service_get_url()` during `MoQOutput::Start()` or OBS reconnects can reallocate the string buffer, causing a data race and dangling `const char *` UAF.

Steps:

1. **Harden `MoQWorker` alarm cleanup and module-level worker/drain reaping (`plugin/src/moq-worker.h`, `plugin/src/obs-moq.cpp`).**
   - In `MoQWorker::WakeAt()`: check `if (!state->accepting)` under `state->mutex` and drop `task` outside the lock when already stopped.
   - In `MoQWorker::Stop()`: extract `state->alarm` alongside `state->tasks` under `state->mutex` and release both outside the lock so no captured `moq` objects or raw contexts outlive `Stop()`.
   - Replace `thread.detach()` in `MoQWorker::Stop()` (when self-stopping on the worker's own thread) with a module-level reaper registry that takes ownership of self-stopping `std::thread` handles (reaping finished ones opportunistically) and also accepts unfinished `moq::Session` drain handles.
   - In `obs_module_unload()`, **before** calling `moq::shutdown()`: join every reaped `MoQWorker` thread, then wait for any reaped unfinished `draining` sessions within the same 2 s total deadline (cancelling stragglers after the deadline).

2. **Eliminate `OBSOutput` teardown UAF and idle `draining` retention (`plugin/src/moq-output.cpp`, `plugin/src/moq-output.h`).**
   - Store an `OBSWeakOutput` on `MoQOutput` (acquired via `OBSGetWeakRef(output)` on construction). Keep `obs_output_signal_stop()` synchronous on `worker` under `signal_mutex` so retiring the attempt and signalling stop remain atomic, locking a strong `OBSOutput` from `OBSWeakOutput` only across the signal and releasing the strong ref **after** unlocking `signal_mutex`.
   - When `~MoQOutput()` runs on `worker` itself (because the frontend dropped the final `OBSOutput` reference inside `"stop"`), hand any unfinished `draining` sessions to the module-level reaper (so `obs_module_unload()` still waits out the 2 s drain before `moq::shutdown()` without losing the broadcast tail) and let `worker.Stop()` transfer the thread handle to the reaper rather than detaching.
   - Refactor `MoQOutput::draining` so retired sessions are pruned eagerly on every `Reset()` **and** auto-removed as soon as `retired->closed()` resolves (via a mutex-guarded list or completion callback that releases the `std::shared_ptr<moq::Session>` immediately once closed), so stopping a stream returns its `moq::Session` and `OriginProducer` cache to the allocator promptly while idle.
   - Ensure any `InitFailed()` path (if landed from [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md)) uses the same synchronized stop-signal helper.

3. **Synchronize `MoQService` connect info (`plugin/src/moq-service.h`, `plugin/src/moq-service.cpp`).**
   - Guard `MoQService::server`, `path`, and `token` reads and writes with a `std::mutex`.
   - In `MoQService::GetConnectInfo()` and `info.get_url`, copy the requested field under the mutex into per-slot `thread_local std::string` backing storage (separate slots for server URL, stream key, and bearer token) before returning `.c_str()`, so concurrent `Update()` calls on another thread cannot invalidate a pointer in use on the caller's thread.
   - Keep `MoQOutput::Start()` reading `server`, `key`, and `bearer_token` through `obs_service_get_connect_info()` (never through `obs_service_get_settings()`, which returns a reference to the live mutable `obs_data_t`).

4. **Validation.**
   - Extend `plugin/test/moq-output-test.cpp` (with TSan via `just plugin test`) to cover:
     - Frontend releasing the final `obs_output_t` reference inside the `"stop"` signal callback (forcing `~MoQOutput()` on `worker`) followed by module worker/drain reaping + `moq::shutdown()`, verifying zero detached threads, preserved session drain before shutdown, and zero UAF/TSan findings.
     - `MoQWorker::WakeAt()` after `Stop()` and `Stop()` with a live future-dated alarm verifying alarm captures are immediately destroyed.
     - Stopping a live `MoQOutput` and asserting the retired `moq::Session` weak pointer expires promptly while the output remains alive and idle (no second `Start()`/`Reset()` required).
   - Add a multi-threaded TSan test in `plugin/test/` hammering `MoQService::Update()` concurrently with `GetConnectInfo()`, `get_url()`, and `CanTryToConnect()`.
   - Run `just ci`, `just plugin test`, and `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.

## Related

- [Report accurate OBS output health, bound origin cache, and enforce auth/timestamp invariants](/quest/m0/plugin-output-health-and-auth-parity.md) - adds `InitFailed()` and sets the 64 MiB `OriginConfig::cache_capacity_bytes` cap in `plugin/src/moq-output.cpp`
- [Replace MoQDock's parallel streaming engine with OBS's native streaming service](/quest/m1/simplify/thin-moq-dock.md) - updates `MoQService` settings live from the Qt dock during active streams
- [Share one libobs test stub header across plugin unit tests](/quest/m1/simplify/plugin-test-stubs.md) - shares stub infrastructure across `plugin/test/`
