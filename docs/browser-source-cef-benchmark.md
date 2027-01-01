# OBS Browser Source (CEF) benchmark: `@moq/watch` vs the native MoQ Source

**Status: final.** The benchmark was measured on 2026-12-28 with OBS Studio 32.2.2 and obs-moq 0.6.28, followed by
a pass/fail [check on OBS 33](#obs-33-check). The prototype page has since been removed from this repository; it is
archived at [`6b181fe`](https://github.com/moq-dev/obs/tree/6b181fe/browser-source).

**Answer:** yes, a stock OBS plays MoQ well enough through a Browser Source. See the
[recommendation](#recommendation).

## OBS 33 check

Measured on 2026-12-30 (Windows, Linux) and 2026-12-31 (macOS) with official OBS Studio 33.0.3 builds and the
hosted `moq.watch?obs=1` page. This is a pass/fail check of the guest workflow, not a repeat of the latency and CPU benchmark below, which is still
OBS 32.2.2 on Windows only.

| | Windows | Linux | macOS |
| --- | --- | --- | --- |
| System | Windows 11 26H2 | Ubuntu 26.04.1 | macOS 27.2.1 |
| GPU | GeForce RTX 5060 Ti | Radeon RX 9070, Mesa 26.0.8 | Apple M5 Pro |
| OBS package | portable ZIP | official `.deb` | official Apple DMG |
| CEF | 150.0.7871.287 | 150.0.7871.287 | 150.0.7871.287 |
| WebTransport connection | Pass | Pass | Pass |
| Moving, transparent, control-free video | Pass | Pass | Pass |
| H.264 decode | Pass, hardware | Pass, hardware | Pass, hardware |
| **Control audio via OBS** | Pass | Pass | Pass |
| **Shutdown source when not visible** | Pass | Pass | Pass |
| A/V sync over 90 s (video minus audio) | Pass, -13 to +33 ms | Pass, -3 to +43 ms | Pass, -4 to +18 ms |

- **Source:** 1080p30 H.264 and AAC through `https://cdn.moq.dev/anon`, added with `@moq/obs` `addSource`. A
  source created from the URL alone, sent over obs-websocket rather than pasted by hand, also played on all three.
- **The URL needs `relay`.** Without it the page connected to its default, `https://cdn.kixel.ai`, and the source
  stayed blank and silent for all 20 s on all three systems. See
  [guest setup](../README.md#bring-in-a-guest).
- **macOS needs CEF already running.** If the first Browser Source since OBS started is added over obs-websocket,
  it stays blank and silent. This happened three times out of three. The macOS results above are from OBS started
  with a Browser Source already in its scene collection. A stuck source also played after restarting OBS. See
  [troubleshooting](troubleshooting.md#a-browser-source-guest-is-blank).
- **Video:** in a 90 s recording, 2,683 of 2,700 frames changed on Windows, 2,499 of 2,700 on Linux and 2,729 of
  2,731 on macOS. The rest were single repeated frames: no recording held a picture for more than
  two frames. The cause of the extra Linux repeats was not investigated.
- **Audio:** the recorded tone was 440 Hz with no gaps on every system. The offset moved in steps of up to
  about 34 ms, one 30 fps frame, and did not grow steadily.
- **Hiding the source** closed the page's process, its connection to the relay and its video decoding. Showing
  it again brought back picture and sound: by the first check at 8 s on Windows and Linux, and within 1 s on macOS.
- **Linux display:** the full check ran on Xwayland. Playback, audio, hardware decode and hide/show also passed
  with OBS as a native Wayland client. Both used a headless Weston compositor, not a desktop session.
- **Linux packages:** only the official Ubuntu package was tested. Builds without Browser Source, or with a CEF
  that lacks H.264, cannot use this path.

### macOS quit test on OBS 33.1.0

A separate test on stock OBS 33.1.0 (Apple M5 Pro, macOS 27.2.1, screen locked) found a
[quit crash](troubleshooting.md#obs-crashes-on-quit-with-browser-source-audio) when OBS started minimized
to the system tray. We sent the macOS Quit Apple Event while a saved Browser Source played audio.
The table shows crashes per attempt in the same scene setup, without the MoQ plugin or SDK.

| Startup | Control audio via OBS | Local Web Audio tone | `moq.watch?obs=1` guest |
| --- | --- | --- | --- |
| `--minimize-to-tray` | On | 3/3 | 3/3 |
| `--minimize-to-tray` | Off | 0/6 | 0/6 |
| Without `--minimize-to-tray` | On | 0/6 | 0/6 |

The routed guest also crashed on the first `SIGINT` control with `--minimize-to-tray`. All seven crash reports
showed `copy_audio_data` called from `obs_source_output_audio` on the `AudioInputDevice` thread.
We verified playback through the OBS mixer with routing on and Core Audio with routing off.
We did not test minimizing the window after launch. See [the measurements](https://github.com/moq-dev/obs/pull/265).

## Question

Can a stock OBS Studio, with no plugin, play a MoQ broadcast well enough through a Browser Source
(OBS's embedded Chromium, CEF) running `@moq/watch`? Follow-up work, such as a zero-install guest
flow where a phone publishes and OBS plays it, depends on four answers:

1. **Transport**: whether WebTransport (QUIC) works in OBS's CEF out of the box, or the player
   falls back to WebSocket, and why.
2. **Codecs**: which WebCodecs decoders CEF offers (H.264, HEVC, AV1, Opus, AAC), and which are
   hardware accelerated.
3. **Audio**: whether "Control audio via OBS" routes the page's audio into the OBS mixer, and how
   far audio and video drift apart over a sustained run.
4. **Cost**: glass-to-glass latency, CPU, and GPU against the native MoQ Source playing the same
   broadcast on the same machine.

## Method

One Windows PC runs everything: the publisher, the page server, and OBS. Windows is where most OBS
users are, and one machine reads the publisher's clock and OBS's clock from the same source, so the
latency figures need no clock synchronization.

- **Native player**: the prebuilt `obs-moq` 0.6.28 Windows archive from `moq-dev/moq`, the newest
  Windows build when this was measured. It predates this repository's plugin (`plugin/MIGRATE.md`),
  so the native numbers describe that build, not the current source.
- **Relay**: the public `https://cdn.moq.dev/anon`. Its certificate is publicly trusted, so
  WebTransport needs no pinned certificate hash. Both players cross the same network path, so the
  comparison between them is fair; the absolute latency includes the round trip to the relay.
- **Publisher**: FFmpeg generates a 1920x1080 test pattern, x264 `veryfast`/`zerolatency` at
  8 Mb/s with a 2 s keyframe interval, plus AAC audio, piped into the `moq` CLI. Each frame shows the
  wall clock to the millisecond at the moment FFmpeg drew it. A corner square flashes white for the
  first 100 ms of every second while the audio beeps at 1 kHz for the same 100 ms, so a recording
  measures A/V offset. FFmpeg's CPU use is the same in every run and is excluded from the per-process
  figures.
- **Latency**: a second Browser Source shows the live wall clock (`/clock`). Each OBS screenshot then
  holds the live clock and the publish-time clock burned into each player's picture; their difference
  is glass-to-glass latency up to the OBS canvas. The clock page itself lags by about one CEF frame.
- **CPU and GPU**: [`usage.ps1`](https://github.com/moq-dev/obs/blob/6b181fe/browser-source/bench/usage.ps1) averages Windows performance
  counters over 60 s for `obs64` (where the native source decodes) and `obs-browser-page` (CEF's
  renderer and GPU processes), as a share of the whole machine, plus each GPU engine's utilization
  (`VideoDecode` shows hardware decoding).
- **Codec support**: the page's `?debug=1` overlay asks WebCodecs `isConfigSupported` for 1080p
  H.264, HEVC, AV1, and VP9 with `prefer-hardware` (Chromium treats it as a requirement) and
  `prefer-software`, plus Opus and AAC-LC. Playback is measured with H.264 only, which every player
  decodes.

## Steps

The measured run followed these steps with the [deviations](#deviations) listed under the results.

Every command runs in **PowerShell 7.4 or newer** (`pwsh`), which passes FFmpeg's bytes to `moq`
unaltered; Windows PowerShell 5.1 corrupts that pipe.

### 1. Install (once)

1. Stock OBS Studio 32.2.2 (`winget install OBSProject.OBSStudio --version 32.2.2`, then confirm
   **Help > About** shows 32.2.2). Leave **Settings > Advanced > Sources > Enable Browser Source Hardware Acceleration** at
   its default (on) and note its state.
2. The native MoQ Source: extract
   [`obs-moq-0.6.28-x86_64-pc-windows-msvc.zip`](https://github.com/moq-dev/moq/releases/tag/obs-moq-v0.6.28)
   into the OBS plugins directory (`C:\ProgramData\obs-studio\plugins`), accept the SmartScreen
   warning for the unsigned archive ([install notes](https://doc.moq.dev/bin/obs#install)), and
   restart OBS. **Sources +** should now list **Moq Source (MoQ)**.
3. Tools, then open a new `pwsh` window so `PATH` picks them up:

   ```powershell
   winget install Microsoft.PowerShell
   winget install Oven-sh.Bun
   winget install Gyan.FFmpeg
   winget install Git.Git
   Invoke-WebRequest https://github.com/moq-dev/moq/releases/download/moq-cli-v0.22.3/moq-cli-v0.22.3-x86_64-pc-windows-msvc.zip -OutFile $env:TEMP\moq.zip
   Expand-Archive $env:TEMP\moq.zip -DestinationPath $HOME\moq-cli -Force
   ```

4. The page:

   ```powershell
   git clone https://github.com/moq-dev/obs $HOME\moq-obs
   git -C $HOME\moq-obs checkout 6b181fe  # the last commit with browser-source/
   ```

### 2. Start the page server and publisher

Terminal 1, the page server (keep it running):

```powershell
cd $HOME\moq-obs\browser-source; bun install; bun run serve
```

Terminal 2, the publisher. Set `$fps` to 30 for the first pass and 60 for the second; note the
printed broadcast name for the URLs below.

```powershell
$fps = 30
$name = "obs-cef-$(Get-Random)"; "broadcast: $name.hang"
ffmpeg -hide_banner -loglevel error -re -f lavfi -i "testsrc2=size=1920x1080:rate=$fps" -f lavfi -i "aevalsrc=0.5*sin(2*PI*1000*t)*lt(mod(t\,1)\,0.1):s=48000:c=stereo" -vf "drawbox=x=0:y=0:w=160:h=160:color=black:t=fill,drawbox=x=0:y=0:w=160:h=160:color=white:t=fill:enable='lt(mod(t,1),0.1)',drawtext=fontfile=C\\:/Windows/Fonts/consola.ttf:fontsize=96:fontcolor=yellow:box=1:boxcolor=black:x=200:y=20:text='%{localtime\:%T.%3N}'" -c:v libx264 -preset veryfast -tune zerolatency -pix_fmt yuv420p -g (2*$fps) -b:v 8M -maxrate 8M -bufsize 8M -c:a aac -b:a 128k -f mp4 -movflags cmaf+separate_moof+delay_moov+skip_trailer -frag_duration 1000 - | & $HOME\moq-cli\moq.exe --connect https://cdn.moq.dev/anon --broadcast "$name.hang" import fmp4
```

### 3. Build the scene

In OBS, **Settings > Video**: base and output 1920x1080, common FPS matching `$fps`. Then in one scene:

1. **Drag-and-drop check.** Open this link in a desktop browser (replace `NAME`), then drag the
   address bar's site icon onto the OBS preview. Expect a Browser Source named **CEF** sized
   1920x1080. Record whether the name and size took.

   ```text
   http://127.0.0.1:8089/?url=https://cdn.moq.dev/anon&broadcast=NAME.hang&debug=1&layer-name=CEF&layer-width=1920&layer-height=1080
   ```

   If no source appears, add a Browser Source named **CEF** by hand with that URL, width 1920, and
   height 1080. In its properties, check **Control audio via OBS** and leave **Use custom frame
   rate** unchecked (it follows OBS's FPS). Scale it into the right half of the canvas.
2. **Sources + > Moq Source (MoQ)**, named **Native**: URL `https://cdn.moq.dev/anon`, Broadcast
   `NAME.hang`, no bearer token. Scale it into the left half.
3. **Sources + > Browser Source**, named **Clock**: URL `http://127.0.0.1:8089/clock`, width 640,
   height 120, placed bottom center, clear of both players' burned-in times (top-left of each half).

### 4. Measure (once at 30 fps, again at 60 fps)

1. **Transport and codecs.** Right-click **CEF > Screenshot (Source)**. The overlay's first line
   names the transport. Its lower lines list the user agent, WebTransport support, GPU, and each
   codec's hardware/software support. Copy the overlay text into the results. If the transport is
   `websocket` while the overlay says `WebTransport yes`, open the same URL in desktop Chrome on
   the same PC: `webtransport` there means CEF-specific, `websocket` there means the network blocks
   UDP.
2. **Latency.** Right-click the preview, choose **Screenshot (Preview)**, ten times a few seconds
   apart. In each, subtract each player's burned-in time from **Clock**. Record the median per player,
   and the `delay` the overlay shows.
3. **CPU and GPU.** Edit **CEF**'s URL to drop `&debug=1` (the overlay costs CPU). Run three 60 s
   samples, keeping only the named sources in the scene (select a source and press Delete; **Edit >
   Undo** (Ctrl+Z) restores it with its settings):

   ```powershell
   pwsh -File $HOME\moq-obs\browser-source\bench\usage.ps1 -Seconds 60
   ```

   | Run | Sources in the scene |
   | --- | --- |
   | baseline | Clock |
   | native | Clock, Native |
   | cef | Clock, CEF |

   Each player's cost is its run minus the baseline. Copy all three outputs.
4. **Audio and A/V sync** (60 fps pass only). Keep only **CEF** (with `&debug=1` removed), check it
   appears in the **Audio Mixer** and its meter pulses once a second, and press Ctrl+F (Fit to screen).
   Set **Settings > Output > Recording Format** to Matroska. Record 10 s, wait 30 minutes, and record
   another 10 s. Repeat with only **Native** fit to screen. For each recording:

   ```powershell
   ffmpeg -hide_banner -i RECORDING.mkv -vf "crop=100:100:20:20,blackdetect=d=0.05:pix_th=0.5" -af "silencedetect=n=-30dB:d=0.05" -f null - 2>&1 | Select-String "black_end|silence_end"
   ```

   Each `black_end` is a flash, each `silence_end` a beep; flash minus beep is the A/V offset
   (positive means video late). Record the mean offset per recording; drift is the 30-minute
   recording's offset minus the first's.

Paste every raw output into [Raw results](#raw-results) and fill the tables.

## Results

Machine: Intel Core Ultra 7 260K (20 logical cores), NVIDIA GeForce RTX 5060 Ti, 32 GB RAM, Windows 11
26H2 (build 26300), NVIDIA driver 621.14 (32.0.16.2114). OBS 32.2.2, Browser Source hardware acceleration
on, native player obs-moq 0.6.28. CEF user agent: `Mozilla/5.0 (Windows NT 10.0; Win64; x64)
AppleWebKit/537.36 (KHTML, like Gecko) Chrome/127.0.6533.120 OBS/32.2.2 Safari/537.36`.

| | 1080p30 | 1080p60 |
| --- | --- | --- |
| CEF transport | WebTransport | WebTransport |
| Drag-and-drop name and size applied | not measured (desktop locked) | not measured (desktop locked) |
| Latency, native (median ms), one join | 545 | 326.5 |
| Latency, CEF (median ms), one join | 195.5 | 155.5 |
| Latency, native (median ms, range), ten joins | 401 (123-785) | 184.5 (73-512) |
| Latency, CEF (median ms, range), ten joins | 191.5 (154-227) | 139 (128-153) |
| CEF overlay delay (ms) | 123 | 103 |
| CPU, native minus baseline (% of machine) | 0.7 | 0.7 |
| CPU, CEF minus baseline (% of machine) | 1.0 | 2.2 |
| GPU VideoDecode, native / CEF (%) | 0.0 / 3.7 | 0.0 / 6.8 |
| GPU 3D minus baseline, native / CEF (%) | 10.9 / 4.8 | 3.4 / 7.7 |

CPU and GPU 3D sum `obs64` and `obs-browser-page`, minus the same sum in the baseline run.

- **Latency depends on when the native source joins.** 0.6.28 seems to keep the offset it starts with: its
  latency varied about sevenfold between joins but held steady over 30 s within one. CEF stayed within 73 ms.
  "One join" is the ten-screenshot reading from the method; "ten joins" removes and re-adds both players
  before each screenshot, which arrives 12 s later.
- **0.6.28 decodes in software.** Its VideoDecode engine use is zero, so its lower CPU is not a hardware
  decode advantage.
- **GPU percentages are only comparable within a row, and loosely.** Windows reports them relative to the
  GPU's current clock, which drops when it is idle. That is probably why native 3D use fell from 30 to
  60 fps. Clocks were not logged.
- **CEF drew slightly different colors** from the native source for the same stream (for example, pure green
  came out darker). The cause was not investigated.

| WebCodecs in CEF | Hardware | Software |
| --- | --- | --- |
| H.264 High 4.2 | yes | yes |
| HEVC Main 4.1 | yes | no |
| AV1 Main 4.1 | yes | yes |
| VP9 Profile 0 | yes | yes |
| Opus | n/a | yes |
| AAC-LC | n/a | yes |

This is `isConfigSupported` on this GPU. Only H.264 was played.

| A/V offset (60 fps) | Start | After 30 min | Drift |
| --- | --- | --- | --- |
| Native | +66.6 ms | +25.6 ms | -41.0 ms |
| CEF | -38.6 ms | -45.9 ms | -7.3 ms |

Positive means video is late. One 60 fps frame is 16.7 ms, so CEF's drift is below what this method
resolves, while the native change is real but comes from a single run. "Control audio via OBS" works: CEF
appeared in the mixer and pulsed once a second.

### Deviations

The PC's desktop was locked, so OBS ran without anyone at the screen and was driven over `obs-websocket`:

- The drag-and-drop check needs a physical mouse drag and was **not run**. The CEF source was created with
  the name, URL, and size the link asks for, so whether OBS applies those hints is unverified.
- OBS came from the official portable ZIP rather than `winget`, with the plugin inside that folder.
- Latency reads `GetSourceScreenshot` of the scene instead of **Screenshot (Preview)**.
- The mixer check reads OBS's `InputVolumeMeters` events for 5 s instead of watching the meter.
- `usage.ps1` ran with an unattended display, so any cost of drawing the OBS window is not represented.
- The ten-joins latency run is an addition.
- The publisher passes `fontfile` instead of `font=Consolas`, which crashed FFmpeg 9.1 here because it has no
  fontconfig file. The command above includes the fix.

## Raw results

Overlay, 1080p30:

```text
transport webtransport, broadcast live, delay 123 ms
video avc1.640028 1920x1080 @ 30.7/30 fps, 8088 kbps, late 21, stalls 0, errors 0
audio mp4a.40.2 48000 Hz, underruns 0, skips 1, late 0

Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/127.0.6533.120 OBS/32.2.2 Safari/537.36
secure context yes, visibility visible, WebTransport yes
WebGPU no
WebGL WebKit WebGL
H.264 High 4.2: hw yes, sw yes
HEVC Main 4.1: hw yes, sw no
AV1 Main 4.1: hw yes, sw yes
VP9 Profile 0: hw yes, sw yes
Opus yes, AAC-LC yes
```

Overlay, 1080p60 (capability lines identical):

```text
transport webtransport, broadcast live, delay 103 ms
video avc1.64002a 1920x1080 @ 59.9/60 fps, 8347 kbps, late 61, stalls 0, errors 0
audio mp4a.40.2 48000 Hz, underruns 0, skips 5, late 0
```

Latency per screenshot (ms, Clock minus burned-in time). The overlay delay read 123 ms (30 fps) and 103 ms
(60 fps) in every screenshot except two of the 30 fps joins, the fourth (143 ms) and seventh (163 ms):

```text
30 fps, one join,  native: 565 568 525 563 559 527 531 564 531 526
30 fps, one join,  CEF:    189 194 198 190 188 200 204 190 200 197
30 fps, ten joins, native: 726 486 563 785 292 123 152 160 583 316
30 fps, ten joins, CEF:    199 191 191 227 184 154 200 191 196 192
60 fps, one join,  native: 331 309 318 310 327 331 319 332 329 326
60 fps, one join,  CEF:    159 155 161 138 155 160 151 160 156 155
60 fps, ten joins, native: 95 512 83 73 310 223 80 238 146 295
60 fps, ten joins, CEF:    140 153 129 149 138 128 141 129 146 138
```

`usage.ps1` (GPU engines that read 0.0 are omitted, including `obs64 videodecode` in every run):

```text
# 30 fps, baseline (sources: Clock; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         0.3
  obs64                       0.4
GPU engine % (average over 60 s):
  cef 3d                      2.5
  obs64 3d                    1.5

# 30 fps, native (sources: Clock, Native; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         0.3
  obs64                       1.1
GPU engine % (average over 60 s):
  cef 3d                      2.6
  obs64 3d                   12.3

# 30 fps, cef (sources: CEF, Clock; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         1.2
  obs64                       0.5
GPU engine % (average over 60 s):
  cef 3d                      7.1
  cef videodecode             3.7
  obs64 3d                    1.7

# 60 fps, baseline (sources: Clock; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         0.6
  obs64                       0.7
GPU engine % (average over 60 s):
  cef 3d                      1.7
  obs64 3d                    1.7

# 60 fps, native (sources: Clock, Native; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         0.6
  obs64                       1.4
GPU engine % (average over 60 s):
  cef 3d                      0.5
  obs64 3d                    6.3

# 60 fps, cef (sources: CEF, Clock; OBS frames skipped in window: 0)
CPU % of machine (average over 60 s, 20 logical cores):
  cef                         2.7
  obs64                       0.8
GPU engine % (average over 60 s):
  cef 3d                      7.0
  cef videodecode             6.8
  obs64 3d                    4.1
```

Audio mixer (5 s of meter events):

```text
CEF    98 events, 5 pulses, peak -11.9 dBFS
Native 99 events, 6 pulses, peak -5.9 dBFS
```

A/V sync (OBS skipped no render or output frames during any recording):

```text
# CEF-start
Video: h264 (High), yuv420p(tv, bt709, progressive), 1920x1080 [SAR 1:1 DAR 16:9], 60 fps
black_end (flash): 0.083 1.083 2.083 3.067 4.067 5.067 6.067 7.067 8.067 9.067 10.067 10.367
silence_end (beep): 0.109979 1.109979 2.109979 3.109979 4.109979 5.109979 6.109979 7.109979 8.109979 9.109979 10.109979 10.368
(final pair is end-of-file, excluded)
flash minus beep (ms): -27 -27 -27 -43 -43 -43 -43 -43 -43 -43 -43
mean -38.6 ms over 11

# CEF-30min
Video: h264 (High), yuv420p(tv, bt709, progressive), 1920x1080 [SAR 1:1 DAR 16:9], 60 fps
black_end (flash): 0.517 1.517 2.517 3.517 4.517 5.517 6.517 7.517 8.517 9.517 10.433
silence_end (beep): 0.562896 1.562896 2.562896 3.562937 4.562937 5.562792 6.562792 7.562833 8.562833 9.562833 10.410667
(final pair is end-of-file, excluded)
flash minus beep (ms): -46 -46 -46 -46 -46 -46 -46 -46 -46 -46
mean -45.9 ms over 10

# Native-start
Video: h264 (High), yuv420p(tv, bt709, progressive), 1920x1080 [SAR 1:1 DAR 16:9], 60 fps
black_end (flash): 0.083 1.083 2.083 3.083 4.083 5.083 6.083 7.083 8.083 9.083 10.083 10.433
silence_end (beep): 1.016396 2.016396 3.016396 4.016396 5.016396 6.016396 7.016396 8.016396 9.016396 10.016396 10.410667
(final pair is end-of-file, excluded)
flash minus beep (ms): 67 67 67 67 67 67 67 67 67 67
mean 66.6 ms over 10

# Native-30min
Video: h264 (High), yuv420p(tv, bt709, progressive), 1920x1080 [SAR 1:1 DAR 16:9], 60 fps
black_end (flash): 0.483 1.483 2.483 3.483 4.483 5.483 6.483 7.483 8.483 9.483 10.4
silence_end (beep): 0.457354 1.457354 2.457354 3.457354 4.457354 5.457354 6.457354 7.457354 8.457354 9.457354 10.389333
(final pair is end-of-file, excluded)
flash minus beep (ms): 26 26 26 26 26 26 26 26 26 26
mean 25.6 ms over 10
```

## Recommendation

**A zero-install Browser Source is viable for guest playback in OBS. Host one, and make it the default way to
bring in a guest who should not need a plugin.** It connects over WebTransport, decodes H.264 in hardware,
held a steadier and usually lower latency than obs-moq 0.6.28, stayed in sync for 30 minutes, and routes audio
to the mixer. It costs more CPU at 60 fps (2.2% of this machine against 0.7%), so expect to notice it first
with several guests or on a slower PC, neither of which was measured.

- The page belongs with the public web player, not in this repository:
  [moq-dev/demos#39](https://github.com/moq-dev/demos/issues/39). That work should also check drag-and-drop.
- Keep the native MoQ Source for what a page cannot do, such as native publishing alongside playback. These
  numbers do not judge the current plugin source, which has never been measured here.
- A phone-to-OBS guest flow should reuse an existing web publisher (`join.studio.moq.dev` or
  `@moq/publish`) rather than add one here. Nothing about the publishing side was measured; the publisher in
  this benchmark was the `moq` CLI.
