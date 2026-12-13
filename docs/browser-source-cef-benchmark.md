# OBS Browser Source (CEF) benchmark: `@moq/watch` vs the native MoQ Source

**Status: methodology ready, measurements pending.** The [prototype page](../browser-source/README.md)
has landed; the numbers below need a PC running a stock OBS Studio 32.2.2.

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
  Windows build until this repository publishes its own plugin releases
  (`quest/m1/plugin-cpp-release-archive.md`). It predates this repository's plugin
  (`plugin/MIGRATE.md`), so its numbers describe that build; rerun the native rows once a current
  Windows build exists.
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
- **CPU and GPU**: [`usage.ps1`](../browser-source/bench/usage.ps1) averages Windows performance
  counters over 60 s for `obs64` (where the native source decodes) and `obs-browser-page` (CEF's
  renderer and GPU processes), as a share of the whole machine, plus each GPU engine's utilization
  (`VideoDecode` shows hardware decoding).
- **Codec support**: the page's `?debug=1` overlay asks WebCodecs `isConfigSupported` for 1080p
  H.264, HEVC, AV1, and VP9 with `prefer-hardware` (Chromium treats it as a requirement) and
  `prefer-software`, plus Opus and AAC-LC. Playback is measured with H.264 only, which every player
  decodes.

## Steps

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
ffmpeg -hide_banner -loglevel error -re -f lavfi -i "testsrc2=size=1920x1080:rate=$fps" -f lavfi -i "aevalsrc=0.5*sin(2*PI*1000*t)*lt(mod(t\,1)\,0.1):s=48000:c=stereo" -vf "drawbox=x=0:y=0:w=160:h=160:color=black:t=fill,drawbox=x=0:y=0:w=160:h=160:color=white:t=fill:enable='lt(mod(t,1),0.1)',drawtext=font=Consolas:fontsize=96:fontcolor=yellow:box=1:boxcolor=black:x=200:y=20:text='%{localtime\:%T.%3N}'" -c:v libx264 -preset veryfast -tune zerolatency -pix_fmt yuv420p -g (2*$fps) -b:v 8M -maxrate 8M -bufsize 8M -c:a aac -b:a 128k -f mp4 -movflags cmaf+separate_moof+delay_moov+skip_trailer -frag_duration 1000 - | & $HOME\moq-cli\moq.exe --connect https://cdn.moq.dev/anon --broadcast "$name.hang" import fmp4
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

Paste every raw output into [Raw results](#raw-results), fill the tables, and remove the quest's
`Maintainer (PC):` wait.

## Results

Machine: _CPU, GPU, RAM, Windows build, GPU driver_. OBS 32.2.2, Browser Source hardware
acceleration _on/off_, native player obs-moq 0.6.28. CEF user agent: _from the overlay_.

| | 1080p30 | 1080p60 |
| --- | --- | --- |
| CEF transport | | |
| Drag-and-drop name and size applied | | |
| Latency, native (median ms) | | |
| Latency, CEF (median ms) | | |
| CEF overlay delay (ms) | | |
| CPU, native minus baseline (% of machine) | | |
| CPU, CEF minus baseline (% of machine) | | |
| GPU VideoDecode, native / CEF (%) | | |
| GPU 3D, native / CEF (%) | | |

| WebCodecs in CEF | Hardware | Software |
| --- | --- | --- |
| H.264 High 4.2 | | |
| HEVC Main 4.1 | | |
| AV1 Main 4.1 | | |
| VP9 Profile 0 | | |
| Opus | n/a | |
| AAC-LC | n/a | |

| A/V offset (60 fps) | Start | After 30 min | Drift |
| --- | --- | --- | --- |
| Native | | | |
| CEF | | | |

## Raw results

```text
(overlay text, usage.ps1 outputs, per-screenshot latency readings, and ffmpeg sync output)
```

## Recommendation

_Pending the measurements._ It answers whether a zero-install Browser Source is viable as the OBS
playback path for guests, and whether a phone-to-OBS guest flow should reuse
`join.studio.moq.dev` / `@moq/publish` for the publishing side.
