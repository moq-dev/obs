# [XS] Tag js-v0.24.0 on main and verify npm publication

## Goal

Publish `@moq/obs@0.24.0` to npm with provenance. This pre-1.0 minor release includes the breaking `Source.scene: SceneTarget` change and stricter validation from #209 and #220.

## Plan

Step 2 follows the version bump in #227. Follow “Releasing `@moq/obs`” in `CONTRIBUTING.md` after maintainer approval.

1. Confirm the merged commit from #227 is on `origin/main` and its `js/package.json` declares `0.24.0`.
2. Push `js-v0.24.0` at that commit and verify `.github/workflows/release-js.yml` succeeds via npm OIDC trusted publishing.
3. Check that `npm view @moq/obs@0.24.0 version` returns `0.24.0` and that npm shows provenance for the tagged commit. Then delete this quest.

## Waiting

- Maintainer (action): Approve pushing `js-v0.24.0` and publishing `@moq/obs@0.24.0` to npm after #227 merges to `main`.
