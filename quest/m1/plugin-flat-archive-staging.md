# [S] Clean up obs-moq flat archive staging and Linux target matching

## Goal

Update `plugin/build.sh` and `plugin/README.md` now (without waiting on `moq-dev/moq` `cpp-v*`) so packaged `obs-moq` archives extract flat at archive root into OBS 33's plugins folder, carry `LICENSE` plus every required third-party notice from the linked `moq-cpp`/`moq-ffi` build (`LICENSE-OPUS`, `LICENSE-IJG`, and `LICENSE-OPENH264`, dropping developer `README.md` and `MIGRATE.md`), and match Linux `x86_64` triples explicitly while keeping local `aarch64` Linux builds working without silently aliasing non-`x86_64` release targets to `ubuntu-x86_64`.

Non-goals: switching `flake.nix` / `plugin/CMakeLists.txt` to published `cpp-v*` archives or adding `.github/workflows/release.yml` (kept in `/quest/m1/plugin-cpp-release-archive.md`), or building macOS/Windows installers.

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` vision backlog audit):
- ✅ Split this unblocked `plugin/build.sh` and `plugin/README.md` cleanup out of `/quest/m1/plugin-cpp-release-archive.md` into ready `m1` work while keeping `.github/workflows/release.yml` waiting on `cpp-v*` (rejected: leaving flat-archive and Linux-target fixes blocked on `cpp-v*`; unblocking `release.yml` with temporary CI `uniffi-bindgen-cpp` plumbing).

Steps:

1. **Stage flat archives and bundle required notices (`plugin/build.sh`).**
   - Stage `obs-moq/obs-moq.{dll,so}` (Windows/Linux, OBS 33 non-legacy layout) or `obs-moq.plugin` (macOS), plus `plugin/LICENSE`, `plugin/LICENSE-OPUS`, and every third-party notice shipped by the linked `moq-cpp` / `moq-ffi` prefix or checkout (`LICENSE-OPENH264`, `LICENSE-IJG`, and `LICENSE-OPUS`, failing loud if an expected notice is missing), directly at the archive root (`cd "$STAGE" && cmake -E tar ...` instead of wrapping inside a versioned `$NAME/` top-level directory).
   - Stop copying developer `plugin/README.md` and `plugin/MIGRATE.md` into release archives.

2. **Fix Linux target-triple matching (`plugin/build.sh`).**
   - Match `x86_64-linux-*|x86_64-*-linux-*` explicitly to `PRESET="ubuntu-x86_64"` so vendorless `cc -dumpmachine` triples like `x86_64-linux-gnu` work for both local and release builds.
   - Match `aarch64-linux-*|aarch64-*-linux-*` explicitly for local builds (`MOQ_LOCAL` / Nix) so `nix develop .#obs --command just plugin package` continues working on `aarch64` Linux (per `plugin/README.md`), while failing loud when `--moq-release` or `--moq-archive` is passed for `aarch64` Linux (or for any other unsupported Linux architecture such as `riscv64-unknown-linux-gnu`) instead of silently targeting `x86_64-unknown-linux-gnu`.

3. **Update install docs and add a mechanical check (`plugin/README.md`, `plugin/sh/check.sh`).**
   - Rewrite `plugin/README.md` install step 3 to drop the old versioned top-level folder so extracting directly into OBS's plugins folder works on the first try.
   - Verify local packaging on Linux (`nix develop .#obs --command just plugin package`) and inspect `tar -tzf dist/obs-moq-*.tar.gz` to confirm flat archive root (`obs-moq/obs-moq.so`, `LICENSE`, `LICENSE-OPUS`, `LICENSE-IJG`, `LICENSE-OPENH264`, no versioned wrapper dir, no `README.md` or `MIGRATE.md`), plus confirm that `--target riscv64-unknown-linux-gnu` and `--target aarch64-unknown-linux-gnu --moq-release 0.22.2` fail loud.

4. **Validation.**
   - Run `just ci` (`format`, `plugin-check`, `plugin-obs-ci`, `contracts`, `quest-check`).

Public API: none (archive layout becomes flat at root, matching the `#158` decision). Wire: none.

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - consumes this cleaned-up `plugin/build.sh` in `.github/workflows/release.yml`
- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/plugin-linux-bundle.md) - uses `plugin/build.sh --target x86_64-unknown-linux-gnu` in CI
