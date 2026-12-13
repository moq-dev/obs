# [S] Rewrite README around the incremental MoQ migration story

## Goal

The root `README.md` positions `moq-dev/obs` around incremental MoQ adoption ("keep OBS, keep your existing provider, adopt MoQ one piece at a time"), gives users a goal-oriented workflow matrix and visual migration progression, documents immediate zero-plugin paths (local `moq-cli` RTMP-to-MoQ bridge and stock OBS WHIP to the MoQ WebRTC gateway), and moves developer CI instructions below user workflows.

## Plan

The current root `README.md` lists three packages and leads with `nix develop && just ci`, underselling how broadcasters and platforms can adopt MoQ independently without a flag-day cutover.

- Lead with the migration promise and a concise **"I want to… / How"** table mapping concrete goals (remote guests via MoQ Source, zero-plugin edge RTMP→MoQ gateway, dual-active evaluation alongside an existing provider, direct MoQ contribution via `obs-moq`, RTMP egress for RTMP-only platforms, one-click browser setup via `@moq/obs`, and long-term migration to `moq-studio`) to the right component or tool.
- Include the four-stage ASCII migration diagram (Today RTMP → Edge RTMP split to existing + MoQ → Direct MoQ contribution → Fully migrated) and explain explicitly that edge RTMP→MoQ conversion improves WAN/downstream delivery while direct MoQ publishing (or a local bridge) also solves last-mile uplink congestion on the broadcaster's own connection.
- Add a short **"Try MoQ without installing a plugin"** section (verifying exact upstream CLI flags and docs before publishing) documenting:
  - Running a local RTMP-to-MoQ bridge (`OBS → RTMP localhost → moq-ingest / moq-cli → QUIC → Relay`) to get QUIC across the internet with stock OBS and any hardware/software RTMP encoder (noting the B-frame/keyframe-interval tuning trade-off).
  - Pointing stock OBS's built-in WHIP output at the MoQ WebRTC gateway (`https://doc.moq.dev/bin/webrtc`) for low-latency, B-frame-free contribution with zero plugin install (without claiming multi-rendition WHIP simulcast unless verified in the current gateway).
- Keep component links (`plugin/README.md`, `js/README.md`, `ingest/README.md`), move `nix develop && just ci` under a concise **Development** section, and keep all copy strictly generic (no customer, partner, or prospect mentions).

Public API: none. Wire: none.

## Related

- [Ship a self-hosted side-by-side MoQ vs RTMP comparison demo in moq-ingest](/quest/m1/ingest-comparison-demo.md) - demo link once shipped
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - populates prebuilt plugin downloads on this repo's Releases page
