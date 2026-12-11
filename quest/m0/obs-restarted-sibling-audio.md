# [S] Fix OBS "restarted sibling rendition plays its audio whole" failure

## Goal

`restarted sibling rendition plays its audio whole` (`plugin/test/moq-source-test.cpp`) passes reliably on `main`, fixed at its root cause without raising waits or adding retries. Non-goals: moving OBS's resume trim into `moq-audio`.

## Plan

Migrated from `moq-dev/moq` ([moq-dev/moq#10899](https://github.com/moq-dev/moq/issues/10899)). Originally failed in `obs.yml` at `WaitFor([&] { write(); return g_audio_rewound.load(); })`, exercising OBS's resume trim from [moq-dev/moq#10588](https://github.com/moq-dev/moq/pull/10588).

- Reproduce under `just plugin unit` and `just plugin test` (ThreadSanitizer) to determine whether the failure is a test synchronization race or a real regression where a restarted sibling rendition's audio is not rewound.
- Fix the root cause in `plugin/src/moq-source.cpp` or `plugin/test/moq-source-test.cpp`.

Public API: none. Wire: none.

## Related

- [OBS audio-candidate tests](/quest/m0/obs-audio-candidate-timeouts.md) - sibling `moq-source-test.cpp` audio timeouts from `#10588`
