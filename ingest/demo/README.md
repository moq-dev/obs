# Compare MoQ and RTMP → HLS

From the repository root with Nix and flakes enabled, start the local comparison.

```sh
nix develop .#demo --command just demo
```

Open [the comparison](http://127.0.0.1:18000) in a current Chrome tab. Keep it in the foreground. In a second terminal, start **one** source.

- For a moving test pattern, a clock strip and a continuous tone, run `nix develop .#demo --command bun ingest/demo/source.ts`.
- In OBS choose **Custom**, server `rtmp://127.0.0.1:1935/live`, stream key `demo`, H.264 without B-frames, AAC and a one-second keyframe interval.

Both targets in [dual-active.toml](dual-active.toml) start active. The relay and MediaMTX run locally, and the launcher bundles the players locally. No account is needed. Click **Disable MoQ** or **Disable RTMP** to select the surviving leg. **Restore both** clears the override. Watch the encoder connection time stay fixed. Unmute one player at a time to listen for interruptions.

- **Glass to glass** estimates capture-to-display delay from the FFmpeg clock strip sampled every 200 ms. It includes encoding and playback buffering. The source and viewer share a wall clock. An absent strip, crop or reading over one minute shows a dash. For OBS, compare a visible UTC clock in the scene with the local clock manually.
- **First frame** starts when the page sees the encoder session and ends on each player's first painted frame. Reload to measure a fresh join.
- **Freezes** count gaps of at least 500 ms between painted frames, including the whole ongoing gap. Background tabs can inflate them. Badges show ingest state, and the HLS player retries its playlist until the origin publishes it. Audio status reflects decoder or player readiness. Listen to the tone to check continuity.

Stop the source and launcher with Ctrl-C. Use a trusted machine. The relay grants anonymous local access and uses a self-signed certificate. The launcher creates a temporary admin token and forwards only stream status and routing controls. All listeners bind to loopback. Keep ports 1935, 11935, 14443 (TCP and UDP), 18000, 18080 and 18888 free.

## Compare a provider

Set both `RTMP_URL` (full RTMP or RTMPS publish URL including the key) and `HLS_URL` (HTTP or HTTPS playlist) in the launcher's environment before running the same command. The local HLS origin is then omitted. Only the playback URL is sent to the page. The provider must allow browser access from `http://127.0.0.1:18000` to the playlist and its media via CORS.

## Smoke check

With the default launcher running and no other publisher, run the following in a second terminal. After a session the page watched, moq-ingest keeps the stream slot for about 30 s ([follow-up](../../quest/m0/ingest-prompt-stream-teardown.md)), so wait that long before republishing or running the smoke.

```sh
nix develop .#demo --command bun ingest/demo/smoke.ts
```

The check publishes once, verifies the stream ID throughout both interruptions and restores, and decodes changing clock frames via the MoQ CLI and HLS with FFmpeg. It exercises the same routing endpoints as the page.
