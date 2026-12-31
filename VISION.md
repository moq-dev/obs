# Vision

Make Media over QUIC (MoQ) the obvious, strictly-better successor to RTMP, SRT, and WHIP for OBS Studio and live platforms—**shipped ASAP, with zero flag-day cutover and zero-downtime rollback at every hop**.

Creators won't ditch OBS overnight, and platforms won't force unsigned plugins on day one. `moq-dev/obs` breaks that deadlock from both ends: edge RTMP(S) + Enhanced Broadcasting → MoQ on the server, and native MoQ publish/playback/control in OBS. Every stage works standalone and rolls back without dropping a stream.

## Endgame

Don't build a permanent moat around OBS glue—make MoQ so compelling in OBS that adoption pulls the endgame forward:

- **Upstream MoQ into OBS Studio.** Most plugin glue exists because stock OBS hides third-party services and churns ABIs. Keep `obs-moq` lean and upstream-ready to land service discovery (`obsproject/obs-studio#12911`) and native MoQ output in OBS Studio. *(Maintainer owns outreach; never post upstream unapproved.)*
- **Graduate to MoQ-native studios.** [`moq-studio`](https://github.com/moq-dev/studio) is the clean-slate successor. Interop strictly at the broadcast boundary—Studio ↔ OBS feeds and shared guests—one feed at a time.

## Bold Bets

Steer `/quest-brainstorm` and `/quest-plan` toward high-leverage adoption unlocks over plumbing:

- **Zero-install stock-OBS wedges, end to end:**
  - **Enhanced Broadcasting → `moq-ingest`:** stock OBS 33 [passes end to end](ingest/README.md#check-every-rendition), including live promotion to a standby, with H.264 on Linux (Intel and AMD VAAPI, x264), Windows (NVIDIA NVENC, Intel QSV) and Apple Silicon VideoToolbox. Windows AMD AMF and Linux NVENC are still unverified. HEVC and AV1 [work through a Custom Config Override](ingest/README.md#hevc-and-av1-experimental) on Linux VAAPI. Before adding them to the built-in ladder, make `moq-ingest` catch failover targets that lack the codec (`#246`). Use `--config-url` for listed services and `@moq/obs` Config Override for Custom ones.
  - **Browser Source guests by default:** [`docs/browser-source-cef-benchmark.md`](docs/browser-source-cef-benchmark.md) showed stock OBS 32.2.2 CEF on Windows runs `@moq/watch` over WebTransport with HW H.264 decode, mixer audio, and 30-min A/V sync, and stock OBS 33.0.3 [passes the same workflow](docs/browser-source-cef-benchmark.md#obs-33-check) on Windows, Ubuntu and macOS. Hosted Browser Source (`moq.watch?obs=1`, shipped via `moq-dev/demos#39` and `#222`) is the default zero-install guest path; make native `MoQ Source` earn its keep on multi-guest CPU, GPU zero-copy decode, and bidirectional plugin workflows—backed by benchmarks.
  - **WHIP → MoQ as a first-class stock-OBS path:** treat OBS's built-in WHIP output as a real zero-install UDP last-mile wedge via `moq-dev/moq` and `@moq/obs` setup, not a localhost-only footnote.
- **Ship zero-friction binaries ASAP.** Keep `moq-ingest` releases and multi-arch GHCR images shipping continuously; ship unsigned portable `obs-moq` archives (macOS, Windows, and a distro-portable Linux bundle) as soon as `moq-dev/moq` `cpp-v*` unblocks `m1`, then follow immediately in `m2` with signed/notarized macOS and Authenticode-signed Windows builds rather than waiting for creators to bounce off Gatekeeper or SmartScreen.
- **Make MoQ's advantages unmistakable in OBS.** Ship what RTMP/SRT/WHIP cannot: OBS visibility-driven on-demand pulls, GPU zero-copy decode across macOS/Windows/Linux, low-res remote multiview, and live viewer/congestion/ABR feedback in OBS and `@moq/obs`.
- **Programmable OBS control plane (`@moq/obs`).** Own automated studio orchestration, dashboard one-click setup (MoQ, Enhanced Broadcasting, WHIP, RTMP), guest staging, live telemetry, and instant client-side fallback—without pitching `obs-websocket` as casual stream-key onboarding.
- **Thin glue over Rust and `kodecs`.** Transport, congestion control, RTMP caching, and `moq-video`/`moq-audio` decoding live in `moq-dev/moq` and [`kodecs`](https://github.com/moq-dev/kodecs); URL/origin security validation (`moq-dev/moq#14950`), playback/ranking/switching (`MoqWatchPlayer`, `moq-dev/moq#13830`), and E-RTMP track-ID parsing (`moq-dev/moq#14955`) belong there too—keep local implementations only until pinned upstream releases expose them. Use stock OBS GPU hardware encoders (NVENC, VideoToolbox, QSV, AMF, x264) with minimal plain low-latency defaults across Simple and Advanced modes (plus `moq_opus` for Opus). Never reimplement MoQ in C++.

## Proof, Blast Radius, and Pruning

Spend compute aggressively on mechanical verification so agents move at full speed without fear:

- **Prove it mechanically.** Target `quest.toml` gates for every real risk surface: real Linux `libobs` + Qt dock linking, TSan and ASan/UBSan on C++/FFI, formal state-machine proofs (`klaw` in Rust, BFS reducers in TS) and deterministic failover simulations, property/fuzz tests on untrusted parsers (URLs, E-RTMP, GoLiveAPI, webhooks, TOML), cross-language security differential vectors, CloudFormation/Docker linters, and real OBS 33 verification. Turn recurring prose rules into gate checks or delete them.
- **Keep mistakes cheap and reversible.** Fail closed before mutating live state, isolate target queues and failure domains, preserve zero-disconnect break-glass cutover and single-step rollback at every migration stage, and isolate release/signing credentials behind protected tags and smoke checks.
- **Prune and rewrite relentlessly.** Prefer deleting dead layers and bold rewrites over bolting onto weak foundations. Every local workaround (`moq-url.h` parsing, `moq-source.cpp` ranking/trimming, local E-RTMP framing) must track its upstream deletion trigger and get ripped out the moment upstream ships.

## Anti-Goals

- **No OBS forks.** `MoQBS` proved the point; stock OBS compatibility is the rule.
- **No rebuilding OBS or fighting its encoders.** OBS owns composition, profiles, hardware encoders, and Start Streaming—no parallel engines, QUIC-knob dialogs, `x264opts` parsers, rate-control rewriting, or custom CPU-copied `moq_h264`/`moq_hevc` OBS video encoders.
- **No scene importer.** Never parse OBS scenes, filters, or plugins for `moq-studio`.
- **No Swiss-army ingest or speculative multi-cloud IaC.** `moq-ingest` owns RTMP(S) → MoQ, Enhanced Broadcasting config, and failover (SRT/WHIP media gateways live in `moq-dev/moq`). Keep fail-closed security and zero-downtime Docker/AWS stacks sharp, but skip speculative multi-cloud/enterprise ops sprawl (Terraform, Helm, multi-region) until real deployments demand it.
- **No legacy OBS or dead-weight codecs.** Track OBS 33+ and H.264/HEVC/AV1 + AAC/Opus only; delete old-ABI shims, legacy settings keys, and static `libvpx`.
