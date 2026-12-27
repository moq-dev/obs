# [S] Package and install obs-moq in OBS 33's non-legacy plugin layout

## Goal

Package and install `obs-moq` in OBS 33's non-legacy plugin folder layout (`obs-moq/obs-moq.{dll,so}`, Linux `$XDG_DATA_HOME/obs-studio/plugins`, and Flatpak `data/obs-studio/plugins`) across `plugin/build.sh`, CMake install rules, and install/troubleshooting docs so builds stop depending on legacy paths that OBS 34 removes, while keeping macOS's already-current `obs-moq.plugin` bundle unchanged.

Non-goals: shipping dual OBS 32 + OBS 33 layouts in packaged archives (OBS 32 refuses `libobs 33.0` binaries with `compiled with newer libobs 33.0`) or changing the macOS `obs-moq.plugin` bundle layout.

## Plan

Verified against `obsproject/obs-studio@33.0.3` (`frontend/plugin-manager/PluginModuleLoader_{Windows,Linux,Flatpak,MacOS}.cpp`):
- **Windows:** `C:\ProgramData\obs-studio\plugins\obs-moq\obs-moq.dll` (and `obs-moq\data` if present), dropping `bin\64bit\`.
- **Linux (user):** `$XDG_DATA_HOME/obs-studio/plugins/obs-moq/obs-moq.so` (`~/.local/share/obs-studio/plugins/obs-moq/obs-moq.so`), dropping `bin/64bit/` and moving from `$XDG_CONFIG_HOME` (`~/.config`).
- **Flatpak:** `~/.var/app/com.obsproject.Studio/data/obs-studio/plugins/obs-moq/obs-moq.so` (`$XDG_DATA_HOME/obs-studio/plugins/obs-moq`).
- **Linux (system):** `/usr/<libdir>/obs-modules/plugins/obs-moq.so` (and `/usr/share/obs/obs-modules/plugins/obs-moq` if `data/` is installed; was `obs-plugins/`).
- **macOS:** already uses the non-legacy `obs-moq.plugin/Contents/MacOS/obs-moq` bundle under `~/Library/Application Support/obs-studio/plugins`; no layout change needed.

Steps:

1. **Update `plugin/build.sh` archive staging (`plugin/build.sh`).**
   - Change the non-macOS staging path (`plugin/build.sh:160-162`) from `$STAGE/obs-moq/bin/64bit/` to `$STAGE/obs-moq/` so Linux and Windows archives stage `obs-moq/obs-moq.{so,dll}` without `bin/64bit/`.
   - Keep `obs-moq/data` omitted now that the CMake consolidation on `main` has removed empty `plugin/data/locale/en-US.ini` and `cp -R "$SCRIPT_DIR/data"`; otherwise copy `data/` only when present.
   - Leave macOS `obs-moq.plugin` staging untouched.

2. **Update CMake install rules and preserve Nix overlay compatibility (`plugin/CMakeLists.txt`, `nix/obs-moq.nix`).**
   - Windows: update `install(TARGETS ...)` (`RUNTIME`/`LIBRARY`) and optional `.pdb` install destinations from `${target}/bin/64bit` to `${target}` in the consolidated Windows install block in `plugin/CMakeLists.txt`.
   - Linux system install: first verify `nix/obs-moq.nix` and `nixpkgs`'s `wrapOBS` plugin search path at OBS 33.0.3. When switching to OBS 33's system layout, move the library destination (`${CMAKE_INSTALL_LIBDIR}/obs-plugins` → `${CMAKE_INSTALL_LIBDIR}/obs-modules/plugins`) and any paired `data/` destinations in the consolidated install blocks in `plugin/CMakeLists.txt`. Because `plugin/README.md` promises the Nix overlay builds against the user's own `nixpkgs` OBS (which may still be OBS 32), select the install directory from the linked `libobs` version (`libobs_VERSION VERSION_LESS "33.0.0"` keeps `obs-plugins`; `33.0.0+` uses `obs-modules/plugins`), or make `nix/obs-moq.nix` fail explicitly on OBS < 33 and document that floor in `plugin/README.md` (preferring version-gated CMake destinations so OBS 32 Nix overlays keep loading).

3. **Update install and troubleshooting docs (`README.md`, `plugin/README.md`, `docs/troubleshooting.md`, `llms.txt`).**
   - `README.md:149`: update `stock OBS Studio 32+` to `stock OBS Studio 33+` (if PR [#120](https://github.com/moq-dev/obs/pull/120) has not already updated it).
   - `plugin/README.md`: update the Linux copy destination from `~/.config/obs-studio/plugins/obs-moq` to `~/.local/share/obs-studio/plugins/obs-moq` (`$XDG_DATA_HOME/obs-studio/plugins/obs-moq`), and update the Flatpak note from `~/.config/obs-studio` / `~/.var/app/com.obsproject.Studio/config/obs-studio/plugins` to `~/.local/share/obs-studio` / `~/.var/app/com.obsproject.Studio/data/obs-studio/plugins`.
   - `docs/troubleshooting.md`: update the Windows path example from `C:\ProgramData\obs-studio\plugins\obs-moq\bin\64bit\obs-moq.dll` to `C:\ProgramData\obs-studio\plugins\obs-moq\obs-moq.dll`, and update the Flatpak note from `~/.config/obs-studio` to `~/.local/share/obs-studio`.
   - Check `llms.txt` for any legacy plugin paths (none as of planning; update only if any were introduced since).

4. **Validation.**
   - Run `just ci` and `nix develop .#obs --command just plugin package` on Linux; inspect the packaged tarball to verify `obs-moq/obs-moq.so` with no `bin/64bit/`.
   - Load the packaged Linux layout into real OBS 33 under Xvfb from `$XDG_DATA_HOME/obs-studio/plugins/obs-moq/obs-moq.so` and verify `obs-moq.so` loads with zero leaks.
   - Verify `nix build .#obs-moq` and `wrapOBS` discovery at OBS 33.0.3 (and verify the `libobs_VERSION` branch for OBS < 33 if version-gated).
   - Verify Windows and macOS `just plugin package` archive structures where those hosts are available, noting any unexercised platform loading honestly in PR `## Validation`.

Public API: none (packaging and install paths only; OBS 32 is already dropped for prebuilt archives by the OBS 33 pin bump). Wire: none.

## Closes

- https://github.com/moq-dev/obs/issues/133

## Related

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - flattens portable release archives using this layout
- [Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md) - ships the Linux release tarball using this layout
