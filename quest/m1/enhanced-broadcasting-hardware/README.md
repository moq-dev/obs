# [XS] Reconcile Enhanced Broadcasting hardware matrix and close #230

## Goal

Reconcile the verified Linux AMD VAAPI (+ HEVC/AV1 codec probe), Windows NVENC/QSV, and macOS VideoToolbox OBS Studio 33 Enhanced Broadcasting results into `ingest/README.md` and `VISION.md` (explicitly preserving the unverified caveat for every remaining unverified encoder/OS pair—Windows AMD AMF, Linux NVENC, and Windows Intel QSV if not exercised), record whether HEVC/AV1 built-in ladder work is unblocked, and close `#230`.

Non-goals: building the HEVC/AV1 built-in ladder in `ingest/src/multitrack.rs` here (plan a follow-up quest only if the Linux codec probe proves stock OBS 33 + break-glass behavior cleanly), or acquiring new hardware for Windows AMD AMF.

## Plan

Decided 2026-12-30 (Orchestrator, `/quest-plan` + `/quest-import` triage of `#230` via `claude-opus-5-6` advice):
- ✅ Split `#230` into three parallel per-platform `[S]` verification quests (Linux AMD VAAPI + HEVC/AV1 probe, Windows NVENC/QSV, macOS VideoToolbox) under this sized epic, leaving Windows AMD AMF explicitly noted as unverified in `ingest/README.md` (rejected: one monolithic quest blocked on any single host; closing `#230` without testing available hosts; landing an unverified HEVC/AV1 ladder before live OBS 33 testing).

Steps:

1. Review the verified results from all three child quests and confirm `ingest/README.md` accurately lists every verified encoder, its tested OBS/OS/GPU/driver baseline, and every remaining unverified encoder/OS pair (Windows AMD AMF `h264_texture_amf`, Linux NVENC `obs_nvenc_h264_tex`, and Windows Intel QSV `obs_qsv11_v2` if not exercised).
2. Update `VISION.md` ("Enhanced Broadcasting → `moq-ingest`") to reflect the expanded verified hardware matrix and whether HEVC/AV1 ladder work is ready to plan.
3. Run `quest gate just ci` and close `#230`.

Public API: none. Wire: none.

## Closes

- [#230](https://github.com/moq-dev/obs/issues/230) - completes hardware encoder verification across all available GPU hosts and documents remaining AMF caveat
