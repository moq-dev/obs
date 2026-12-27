# Vision

Make Media over QUIC (MoQ) the obvious successor to RTMP, SRT, and WHIP for OBS and live platforms—**with no flag-day cutover**.

Creators won't ditch OBS overnight, and platforms won't force unsigned plugins on day one. `moq-dev/obs` breaks that deadlock from both ends: edge RTMP(S)-to-MoQ on the server, native MoQ publish/playback/control in OBS. Every step works on its own and rolls back without dropping a stream.

## Endgame

The best outcome for this repo is to **shrink itself into irrelevance**:

- **Upstream MoQ into OBS Studio.** Most plugin glue exists because stock OBS hides third-party services and churns ABIs. Once `moq-cpp`, the wire, and adoption settle, land service discovery (`obsproject/obs-studio#12911`) and native MoQ output upstream. *(Maintainer owns outreach; never post upstream unapproved.)*
- **Graduate to MoQ-native studios.** [`moq-studio`](https://github.com/moq-dev/studio) is the clean-slate successor. Interop strictly at the broadcast boundary—Studio ↔ OBS feeds and shared guests—one feed at a time.

## Bold Bets

Steer `/quest-brainstorm` and `/quest-plan` toward adoption unlocks over plumbing:

- **Zero-install wedges first.** Stock OBS beats Gatekeeper/SmartScreen:
  - **Enhanced Broadcasting → `moq-ingest`:** serve OBS's Multitrack Video config for zero-plugin GPU simulcast into MoQ.
  - **VDO.Ninja over MoQ:** measure `@moq/watch` in OBS CEF; if WebTransport, HW decode, and A/V sync hold up, a draggable URL beats a plugin for most guests—else back `MoQ Source` with data. Delete unmeasured spikes.
  - **WHIP → MoQ** alongside edge RTMP for zero-install UDP last-mile.
- **Ship binaries first.** Prebuilt `obs-moq` zips and `moq-ingest` binaries/containers beat new features; add signing/installers once creators hit OS warnings.
- **Thin glue over Rust and `kodecs`.** Transport, congestion control, catalog ranking, RTMP caching, and codecs live in `moq-dev/moq` and [`kodecs`](https://github.com/moq-dev/kodecs). Use `kodecs` (via `moq-video`/`moq-audio`) for FFmpeg-free decoding and opt-in MoQ-tuned OBS encoders (`moq_h264`/`moq_hevc`/`moq_opus`) instead of reverse-engineering stock encoder flags. Never reimplement MoQ in C++.
- **Use MoQ's advantages.** Visibility-driven on-demand pulls, low-res remote multiview, and viewer-feedback stats in OBS.

## Anti-Goals

- **No OBS forks.** `MoQBS` proved the point; stock OBS compatibility is the rule.
- **No rebuilding OBS or fighting its encoders.** OBS owns composition, profiles, and Start Streaming—no parallel engines, QUIC-knob dialogs, vendor-encoder flag parsers, or rate-control rewriting. Keep only minimal low-latency defaults for Simple mode; put MoQ-tuned codecs in `kodecs`.
- **No scene importer.** Never parse OBS scenes, filters, or plugins for `moq-studio`.
- **No Swiss-army ingest or pre-1.0 ops bloat.** `moq-ingest` does RTMP(S) → MoQ + failover (SRT/WHIP live in `moq-dev/moq`). Skip speculative Day-2 hardening and IaC polish until deployments need it.
- **No legacy OBS or dead-weight codecs.** Track OBS 33+ and H.264/HEVC/AV1 + AAC/Opus; no old-ABI shims or static `libvpx`.
- **No pitching `@moq/obs` as default casual onboarding.** WebSocket passwords, loopback prompts, and Safari blocks make it harder than a stream key—treat it as a **live production controller and optional dashboard setup** (guests, stats, simulcast), not the default onboarding path.
