# [S] Decouple ingest/demo from root node_modules and share local plugin dependency caches across worktrees

## Goal

Cut per-worktree `node_modules` disk usage in half (from ~106 MB to ~50 MB) by isolating `ingest/demo` from the root Bun workspace, and allow macOS/Windows `plugin/.deps` and non-pinned `MOQ_LOCAL` `moq-cpp` builds to share host-level caches across concurrent agent worktrees.

Non-goals: retiring `browser-source/` (tracked in `/quest/m1/browser-source-cef-benchmark.md`), changing `@moq/obs` runtime dependencies, or altering the pinned Nix `MOQ_CPP_PREFIX` fast path.

## Plan

Measured baseline (sibling worktree `t3-75d606cb-0db9867b31586401`):
- A clean checkout is 1.7 MB, while `node_modules/` adds 106 MB (62× bloat per worktree).
- `hls.js@1.7.5` (32 MB) and `@moq/watch`'s transitive tree (`@moq/net` 11 MB, `@moq/watch` 4 MB, `pako` 2.4 MB, `@moq/libav` 2 MB, `@moq/hang` 1.3 MB, plus sub-packages ≈ 22.6 MB)—totaling ~55 MB (>52% of `node_modules`)—are used exclusively by `ingest/demo`, yet installed into every worktree and CI run for `js/` because `package.json` lists `"workspaces": ["js", "ingest/demo"]`.
- `plugin/CMakeLists.txt` hardcodes `dependencies_dir` to `${CMAKE_CURRENT_SOURCE_DIR}/.deps`, forcing every macOS/Windows worktree to re-download and build `obs-deps`, `qt6`, and `obs-studio`.
- `plugin/sh/moq.sh` places non-pinned `MOQ_LOCAL` builds in `$repo_root/.tmp/moq-cpp` behind one repo-wide `flock -x` and `sha256sum`s the entire `moq` Rust workspace on every call.

Steps:

1. **Isolate `ingest/demo` from the root Bun workspace.**
   - Remove `"ingest/demo"` from `workspaces` in `package.json` and regenerate root `bun.lock`.
   - Give `ingest/demo/package.json` its own `devDependencies` (`@types/bun`, `typescript` matching root `7.0.2`), generate `ingest/demo/bun.lock`, add `ingest/demo/node_modules/` to `.gitignore`, add `-e /ingest/demo/node_modules` to `.github/workflows/queue-build.yml`, and add a `/ingest/demo` bun entry to `.github/dependabot.yml`.
   - Update `quest.toml`: remove `ingest/demo/` from `[setup.bun-install]` and `[tests.ts-tsc]`, and add a dedicated `[tests.ingest-demo]` task scoped to `["ingest/demo/", "tsconfig.json", ".quest/tsconfig.json"]` running `bun install --cwd ingest/demo --frozen-lockfile && bun run --cwd ingest/demo tsc --noEmit`.
   - Update `justfile`'s `demo` recipe to run `bun install --cwd ingest/demo --frozen-lockfile`.

2. **Add keyed, lock-protected shared cache override `OBS_DEPS_DIR` to `plugin/CMakeLists.txt`.**
   - Default `OBS_DEPS_DIR` (CMake cache variable, initialized from `$ENV{OBS_DEPS_DIR}` if non-empty, else `${CMAKE_CURRENT_SOURCE_DIR}/.deps`).
   - When `OBS_DEPS_DIR` is overridden outside the worktree, isolate versions by keying `dependencies_dir` as `${OBS_DEPS_DIR}/<sha256-of-buildspec.json>` (so concurrent branches bumping OBS or obs-deps never clobber each other's unversioned `Frameworks/` or `lib/cmake/` installs) and wrap `_check_dependencies()` in `plugin/cmake/common/buildspec_common.cmake` with `file(LOCK "${dependencies_dir}/.lock" GUARD FUNCTION)` so concurrent configures never race on downloads, `REMOVE_RECURSE`, extraction, or `libobs` builds.
   - Update `plugin/sh/includes.sh` to check `$OBS_DEPS_DIR/<sha256-of-buildspec.json>` before `.deps` when searching outside Nix, and document `OBS_DEPS_DIR` in `plugin/README.md` and `llms.txt`.

3. **Share and key-lock `plugin/sh/moq.sh`'s non-pinned `MOQ_LOCAL` build cache.**
   - Move the fallback build cache from `$repo_root/.tmp/moq-cpp` to `${XDG_CACHE_HOME:-$HOME/.cache}/obs-moq/moq-cpp` keyed by content hash (`$cache/$key/{build,prefix,stamp}` with a per-key lockfile) so concurrent worktrees reuse the same `moq-cpp` build instead of rebuilding per worktree or serializing on unrelated keys.
   - When `$MOQ_LOCAL` is a git checkout, fingerprint via `git rev-parse HEAD`, `git diff HEAD -- "${paths[@]}"` (capturing both staged and unstaged tracked edits), and `git ls-files -z --others --exclude-standard -- "${paths[@]}" | xargs -0 -r sha256sum` (capturing untracked file contents, not just names)—falling back to the existing `find -L ... | sha256sum` outside a git worktree.

4. **Validation.**
   - Verify `bun install --frozen-lockfile` leaves root `node_modules/` at ~50 MB (without `hls.js` or `@moq/watch`), verify `just ci --all` passes, and test `plugin/sh/moq.sh` cache hit/lock behavior against the pinned and overridden paths.

Public API: none. Wire: none.

## Related

- [Measure OBS Browser Source (CEF) against native MoQ Source and retire the spike](/quest/m1/browser-source-cef-benchmark.md) - retiring `browser-source/` removes the remaining duplicate `node_modules` directory
