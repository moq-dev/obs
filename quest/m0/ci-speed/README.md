# CI and build speedups

## Goal

Cut `moq-dev/obs` merge-queue (`Queue / Check`), local `just ci` / C++ plugin test, Nix cache, and `@moq/obs` release wall time by 4x–10x+ through diff-scoped and cached queue checks, Nix-prebuilt `moq-cpp`/`moq.o` with parallel C++ checks and tests, `azure-arm` queue routing, and lean GitHub-hosted cache and JS release workflows.

Non-goals: creating `.github/workflows/release.yml` or dropping the `moq` flake input ([Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md)), Linux plugin bundling ([Ship a prebuilt Linux obs-moq bundle](/quest/m1/obs-moq-video/linux-bundle.md)), npm trusted publisher setup ([Configure npm trusted publishing for @moq/obs](/quest/m1/js-trusted-publisher.md)), or third-party hosted runner vendors.
