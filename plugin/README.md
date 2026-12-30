# obs-moq

An OBS Studio plugin for publishing to and subscribing from MoQ relays.

It requires OBS Studio 33.0 or newer: an older OBS refuses to load it (see
[MIGRATE.md](MIGRATE.md)). It loads into a stock install (no OBS source build
required) and links `moq-cpp` from [`moq-dev/moq`](https://github.com/moq-dev/moq)
(`cpp/moq` over `rs/moq-ffi`). It registers the **MoQ** streaming service and
output, **MoQ Source**, **MoQ Opus** audio encoder, and **MoQ** dock. Additional
usage notes live in the [OBS plugin documentation](https://doc.moq.dev/bin/obs).

## Install

This repository has not published a plugin build yet. Until one appears on its
[releases page](https://github.com/moq-dev/obs/releases), install via Nix on Linux
or build and package the plugin from source. An older build,
[0.6.28](https://github.com/moq-dev/moq/releases/tag/obs-moq-v0.6.28) for Windows
x64 and Apple silicon, predates this repository and behaves differently from these
docs (see [MIGRATE.md](MIGRATE.md)).

You need OBS Studio at the `major.minor` version the plugin was built against, or newer. That is the `obs-studio` version in [`buildspec.json`](buildspec.json). The plugin supports:

| System | Architecture |
| --- | --- |
| Windows | x64 |
| macOS 13 or newer | Apple silicon (`arm64`) |
| Linux | x86_64 and aarch64 |

### Nix (Linux)

Add `inputs.obs.url = "github:moq-dev/obs";` to your flake, then include this
module in your NixOS `modules` list:

```nix
({ pkgs, ... }: {
  nixpkgs.overlays = [ inputs.obs.overlays.default ];
  programs.obs-studio = {
    enable = true;
    plugins = [ pkgs.obs-moq ];
  };
})
```

The overlay builds the plugin against your nixpkgs versions of OBS, Qt, and glibc.
Outside NixOS, apply the same overlay when importing nixpkgs and install
`pkgs.wrapOBS { plugins = [ pkgs.obs-moq ]; }`.

To build just the plugin, run `nix build github:moq-dev/obs#obs-moq`. Mixing
`packages.${system}.obs-moq` with OBS from a different nixpkgs channel can cause
ABI mismatches that prevent the plugin from loading.

### Package and copy into OBS

1. From the repository root, build the archive into `dist/`. macOS and Windows also need the [prerequisites](#building-from-source) below:

   ```bash
   # Linux
   nix develop .#obs --command just plugin package

   # macOS, outside `nix develop`
   MOQ_LOCAL=/path/to/moq just plugin package --target aarch64-apple-darwin

   # Windows, in Git Bash
   MOQ_LOCAL=C:/path/to/moq just plugin package --target x86_64-pc-windows-msvc
   ```

2. Close OBS.
3. Unpack the archive. Copy the inner `obs-moq` folder (`obs-moq.plugin` on macOS) from the versioned folder to the path below. On Windows and Linux, the folder should contain `obs-moq.dll` or `obs-moq.so` directly.

   | System | Installed folder |
   | --- | --- |
   | Windows | `C:\ProgramData\obs-studio\plugins\obs-moq` |
   | macOS | `~/Library/Application Support/obs-studio/plugins/obs-moq.plugin` |
   | Linux | `$XDG_DATA_HOME/obs-studio/plugins/obs-moq` (usually `~/.local/share/obs-studio/plugins/obs-moq`) |
   | Linux (Flatpak) | `~/.var/app/com.obsproject.Studio/data/obs-studio/plugins/obs-moq` |

4. Start OBS and [check that it loaded](#check-that-it-loaded).

Platform notes:

- **Windows:** downloaded builds are unsigned. If SmartScreen blocks the zip, open its **Properties**, check **Unblock**, and extract it again.
- **macOS:** Gatekeeper quarantines downloaded, unsigned builds. If you trust the download, clear the flag:

  ```bash
  xattr -dr com.apple.quarantine ~/Library/"Application Support"/obs-studio/plugins/obs-moq.plugin
  ```

- **Linux:** a plugin built in the Nix shell links libraries from the Nix store. Run it with that shell's own OBS (`nix develop .#obs --command obs`). It is not expected to load in a distribution or Flatpak OBS.
- **Flatpak** uses its own data directory instead of `~/.local/share/obs-studio`. Build the plugin against the Flatpak's own libraries.

### Check that it loaded

1. Open **Help → Log Files → View Current Log** and find **Loaded Modules**. It lists `obs-moq` (`obs-moq.dll` on Windows, `obs-moq.so` on Linux). The plugin's own `[obs-moq]` lines appear only once it streams or plays something.
2. Check **Docks → MoQ**. The dock stays hidden until you enable it there.

If either is missing, see [the plugin does not appear](../docs/troubleshooting.md#the-plugin-does-not-appear-in-obs).

## Publish

**Go Live** saves MoQ as the current profile's streaming service and starts OBS's normal stream. To keep an existing service and stream key, create a new profile under **Profile → New** first. If a streaming account is connected, use a separate profile or disconnect the account in **Settings → Stream**. Choose encoders in **Settings → Output** (the plugin also registers a **MoQ Opus** audio encoder, 48 kHz mono/stereo with 20 ms packets).

1. In the **MoQ** dock, set **Relay URL** to `https://cdn.moq.dev/anon`, a public test relay, and **Broadcast name** to something unique ending in `.hang`, such as `obs-CHANGE-ME.hang`. Anyone who knows the name can watch.
2. Leave **Publish token** empty for this relay. Other relays may need one. Pasting a URL that contains `?jwt=` moves its token into this field. Cleartext URLs carrying a token are rejected.
3. Click **Go Live**. If OBS asks to replace the profile's streaming service, confirm only if you want to overwrite it. Wait for `● Connected`.
4. [Check playback](../README.md#check-playback) from the viewer's side. End the stream with **Stop** in the dock or **Stop Streaming** in OBS.

[Broadcast names](../README.md#broadcast-names) explains how the URL and name combine. If the status shows an error, look it up in [Troubleshooting](../docs/troubleshooting.md#the-connection-fails-or-keeps-reconnecting).

## Watch

Add a **MoQ Source** to a scene, then set its **URL**, optional **Broadcast name**, and, if the relay needs one, its bearer token. An empty broadcast follows the URL's own path. The source rejects cleartext URLs carrying a `?jwt=` token, duplicate `jwt` parameters, and embedded NUL bytes. **Pause when not visible** is opt-in. When enabled, hidden sources stop pulling media and release viewer demand. A source that has connected keeps its MoQ session warm for a fast resume. A source hidden before it connects, or disconnected while hidden, connects when it is shown. **Status** in the source's properties reads `Playing` once media arrives.

## Automate

Scripts can drive the plugin over OBS's built-in obs-websocket 5 server. Web pages should use [`@moq/obs`](../js/README.md), which wraps these requests.

| Task | Request | Values |
| --- | --- | --- |
| Set the destination | `SetStreamServiceSettings` | `streamServiceType: "moq_service"`, `streamServiceSettings`: `server` (relay URL), `key` (broadcast name), `bearer_token` |
| Start and stop | `StartStream`, `StopStream` | none |
| Add a source | `CreateInput` | `inputKind: "moq_source"`, `inputSettings`: `url`, `broadcast`, `bearer_token` (optional), `keylog` (optional), `pause_when_hidden` (optional, default `false`) |

Always send all three service settings, with `""` for an empty one. OBS keeps the old value of any setting you leave out, so a token for one relay could go to another.

Use an encrypted `server` URL, such as `https://`, whenever you set a token. The MoQ output rejects a bearer token on a cleartext relay URL. The development-only `insecure_tls_origin` service setting accepts unverified certificates only for its matching `scheme://host[:port]` origin. `keylog` and `protocol_version` are also origin-scoped by the dock.

## Building from source

Run all commands from the repository root. On Linux, Nix provides everything. macOS and Windows need:

- Xcode 26.5 or newer on macOS, or Visual Studio 2022 with Windows SDK 10.0.26100.0 and Git Bash on Windows
- CMake, [just](https://just.systems), and a Rust toolchain
- [`uniffi-bindgen-cpp`](https://github.com/moq-dev/moq/tree/main/cpp/moq#readme), version `v0.11.0-kixelated.9+v0.32.2` or newer from the pinned fork that `moq-dev/moq` describes how to install
- a [`moq-dev/moq`](https://github.com/moq-dev/moq) checkout at the revision [`flake.nix`](../flake.nix) pins

```bash
# Linux: `.#obs` supplies obs-studio, Qt6 and the pinned moq source
nix develop .#obs
just plugin setup
just plugin build

# macOS (run outside `nix develop`; needs full Xcode) / Windows (Visual Studio 2022, Git Bash):
# `just plugin setup` downloads libobs and Qt6 via buildspec.json (obs-deps)
just plugin setup "" /path/to/moq
just plugin build
```

On macOS and Windows, export `OBS_DEPS_DIR` with an absolute path before
`just plugin setup` to share OBS dependencies across worktrees. CMake uses a
locked subdirectory named for the SHA-256 of `buildspec.json`. By default,
dependencies stay in `plugin/.deps`. Rerun `just plugin setup` after changing
`OBS_DEPS_DIR` or switching to a different buildspec to refresh CMake's
cached package paths.

For plugin changes, `just ci` inside `nix develop` runs the compile check
(`just plugin compile`) and unit tests in three modes. Run `just plugin unit`
for a fast plain run, `just plugin test` for ThreadSanitizer, or `just plugin asan`
for AddressSanitizer and UndefinedBehaviorSanitizer. Linux also checks for leaks.
For a `MOQ_LOCAL` override, use `nix develop .#plugin-local` so the binding
generator is available.

On Linux, `just ci` also links the Release plugin against OBS Studio and Qt6
in a temporary directory and runs the dock test offscreen. Run this check
separately with `nix develop .#obs --command just plugin ci`.

Outside Nix (or to override the flake's pinned `moq` source), pass a local
`moq-dev/moq` checkout as the second `setup` argument; the first selects a
preset (`""` for the platform default).

### Packaging

Release dry runs use `just plugin package --target TARGET --moq-archive FILE` to
link a local `moq-cpp` release archive. Tag builds use `--moq-release VERSION`
to download the published archive. The two inputs are mutually exclusive;
neither changes the plugin version in `VERSION`.

## License

Licensed under GPL-2.0-or-later (see [LICENSE](LICENSE)), separate from the rest
of the repository, because it links OBS.
