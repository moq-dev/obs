# Contributing

This repository uses [Nix](https://nixos.org/) and [just](https://github.com/casey/just) for reproducible development and CI.

## Prerequisites

Install [Quest](https://github.com/kixel-ai/quest/blob/main/SETUP.md) on the host so `quest` is on `PATH`, then enter the development shell:

```sh
nix develop
```

On Linux, linking the full OBS Studio plugin (`just plugin ci` / `just plugin build`) uses the `.#obs` shell:

```sh
nix develop .#obs
```

To check and unit-test the plugin against a local moq checkout (`MOQ_LOCAL`) on any platform, use `nix develop .#plugin-local`, which adds `uniffi-bindgen-cpp` to the default shell. `.#obs` already includes it.

To run the local MoQ vs. RTMP → HLS comparison demo (`just demo`) and its break-glass smoke test, use `nix develop .#demo` and follow [`ingest/demo/README.md`](ingest/demo/README.md).

## Checks

Run the full merge gate before opening a pull request:

```sh
just ci
```

Format all files:

```sh
just fix
```

## Releasing `@moq/obs`

`@moq/obs` shares moq's minor version (`version.json` in `moq-dev/moq`). Bump only the patch here, and move the minor only when moq cuts a new one and the `@moq/*` dependencies move with it. `js/release.sh` refuses any other minor. `0.23.0` and `0.24.0` were published out of step and npm never reuses a version, so those minors start at `.1`.

Bump `version` in `js/package.json`, merge it, then push a matching `js-v<version>` tag from `main`.
`.github/workflows/release-js.yml` publishes it to npm with trusted publishing and provenance; running that workflow by hand only builds and packs (`js/release.sh dry-run`, also part of `just ci`).

## Releasing `moq-ingest`

Bump `version` in `ingest/Cargo.toml` (and `Cargo.lock`), merge it, then push a matching `ingest-v<version>` tag from `main`.
`.github/workflows/release-ingest.yml` publishes the Linux and macOS tarballs to GitHub Releases, and `ghcr.io/moq-dev/moq-ingest` as `v<version>` and `latest`. It never takes the repository's "Latest" release badge, which belongs to the plugin.
Running that workflow by hand builds and checks everything but publishes nothing. To build one tarball locally, run `ingest/release.sh package <target>` on a matching host; Linux targets need Docker.

## Licensing

The repository as a whole (`ingest/`, `js/`, and tooling) is dual-licensed under **MIT** or **Apache-2.0** (`LICENSE-MIT`, `LICENSE-APACHE`).

**Exception:** the OBS Studio plugin under `plugin/` is licensed under **GPL-2.0-or-later** (`plugin/LICENSE`), because it links OBS Studio's GPL-2.0 `libobs`. It is a separately distributable work and does not affect the MIT/Apache-2.0 licensing of `ingest/` or `js/`.
