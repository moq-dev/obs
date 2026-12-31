# [M] Sign and notarize obs-moq release builds for macOS and Windows

## Goal

Sign, notarize, and staple macOS `obs-moq.plugin` release builds with an Apple Developer ID certificate and Authenticode-sign Windows `obs-moq.dll` release builds in `.github/workflows/release.yml`, using secrets scoped strictly to a protected `release` GitHub Actions environment so credentials are never readable from arbitrary branches.

Non-goals: building macOS `.pkg` or Windows Inno Setup `.exe` installers unless notarization/SmartScreen verification proves flat `.zip` distribution insufficient, or blocking the initial unsigned `m1` release on signing credentials.

## Plan

Decided 2026-12-27 (`quest-plan/first-principles-roadmap`):
- ✅ Ship unsigned flat `.zip` archives first in `m1` (`/quest/m1/plugin-cpp-release-archive.md`) and follow up with macOS notarization + Windows Authenticode signing in `m2` (rejected: blocking the first `m1` release on signing; leaving releases unsigned permanently).

Decided 2026-12-31 (maintainer, /quest-run):
- ✅ Create the empty `release` environment restricted to `v*` tags now (done, with the shared `Release tags` ruleset letting only repository admins create, update, or delete `v*` tags) and provision signing credentials once unsigned releases exist (rejected: leaving the whole setup waiting).

Steps:

1. **Gate signing jobs behind a protected `release` environment (`.github/workflows/release.yml`).**
   - Confirm the existing `release` environment still allows only `v*` tags (`gh api repos/moq-dev/obs/environments/release/deployment-branch-policies`) so signing secrets are never accessible to arbitrary branches or `workflow_dispatch` runs, and require the tagged commit to be on `main` before any signing job, as `.github/workflows/release-js.yml` does.
   - Reference `environment: release` only from the tag-triggered signing jobs (`if: github.event_name == 'push' && startsWith(github.ref, 'refs/tags/v')`); keep `workflow_dispatch` dry-runs building unsigned archives cleanly without touching signing secrets.

2. **Sign, notarize, and staple macOS `obs-moq.plugin` in `.github/workflows/release.yml`.**
   - Sign `obs-moq.plugin` (and any embedded libraries) with Developer ID Application and hardened runtime (`codesign --force --options runtime --timestamp`), and verify with `codesign --verify --deep --strict`.
   - Submit a temporary zip to Apple Notary (`xcrun notarytool submit --wait`), fail the job on any notarization error (printing the notary log), staple the ticket onto the bundle (`xcrun stapler staple obs-moq.plugin`), verify with `xcrun stapler validate obs-moq.plugin`, and re-zip the stapled `obs-moq.plugin` for release so offline/firewalled Macs pass Gatekeeper.

3. **Authenticode-sign Windows `obs-moq.dll` in `.github/workflows/release.yml`.**
   - Sign `obs-moq.dll` with RFC 3161 timestamping (using the provisioned Authenticode certificate or Azure Trusted Signing) before staging the `.zip`, and verify with `signtool verify /pa`.

4. **Update docs and risk surface (`plugin/README.md`, `docs/troubleshooting.md`, `RISK.md`).**
   - Remove the macOS `xattr -dr com.apple.quarantine` workaround from `plugin/README.md` and `docs/troubleshooting.md` once stapled notarization is verified.
   - Remove the Windows SmartScreen Unblock note **only** if a browser-downloaded release `.zip` passes on a clean Windows machine; otherwise keep a concise note explaining that unsigned `.zip` containers may still trigger SmartScreen until reputation builds or an installer ships.
   - Ensure `.github/workflows/release.yml` is listed under `High` in `RISK.md`.

5. **Validation.**
   - Run `just ci` (`actionlint`, `zizmor --offline .github`).
   - Verify a `v*` release build loads cleanly in OBS 33 on macOS (browser-downloaded with quarantine attribute set, including offline Gatekeeper check) and verify `signtool verify /pa` + browser-download behavior on Windows.

Public API: none (adds code signatures and stapled Apple notarization to `obs-moq` release binaries). Wire: none.

## Waiting

- Maintainer (action): once the first unsigned `v*` release ships, provision Apple Developer ID / notary credentials (or signing runner access) and Windows Authenticode signing credentials as secrets in the `release` GitHub Actions environment (verify: `gh secret list --repo moq-dev/obs --env release` lists the macOS and Windows signing secrets).

## Required

- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - establishes `.github/workflows/release.yml` and the first macOS/Windows release archives
