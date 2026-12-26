# [S] Ship moq-ingest releases, GHCR image, Docker Compose, systemd unit, and CloudFormation fixes

## Goal

Give self-hosted `moq-ingest` operators zero-friction packaging and deployment without blocking on `obs-moq`'s `cpp-v*` C++ release pipeline: automate checksummed `moq-ingest` binary and multi-arch `ghcr.io/moq-dev/moq-ingest` Docker releases on `ingest-v*` tags, ship ready-to-run Docker Compose and systemd deployment templates, and fix the remaining AWS CloudFormation UserData escaping, `RtmpsIngestUrl`, empty CloudWatch `LogGroup`, and tarball extraction footguns.

Non-goals: `obs-moq` plugin releases (owned by [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md)), SSM config / TLS-only ingest / IAM scoping (owned by [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md)), or Dockerfile `curl` removal / BuildKit caching (owned by [Drop curl from ingest/Dockerfile with --healthcheck and pin CloudFormation source fallback](/quest/m1/dep-trim/ingest-docker-and-aws-deps.md) and [Add BuildKit Cargo cache mounts and .dockerignore for ingest/Dockerfile](/quest/m1/ingest-docker-cache.md)).

## Plan

Decided 2026-12-25 (delegated maintainer pick, `/quest-plan`):
- ✅ Decouple `moq-ingest` binary and GHCR container publishing into `.github/workflows/release-ingest.yml` on `ingest-v*` tags (matching `release-js.yml` on `js-v*`) so self-hosters do not wait on `moq-dev/moq` `cpp-v*` C++ archives (rejected: keeping `moq-ingest` releases inside `quest/m1/plugin-cpp-release-archive.md`).
- ✅ Delete the unconfigured CloudWatch `LogGroup` and unused `CloudWatchAgentServerPolicy` from `ingest/deploy/aws/cloudformation.yaml` instead of installing `amazon-cloudwatch-agent` on boot, eliminating both a permanently empty log group and unnecessary managed IAM permissions (rejected: installing CloudWatch Agent in UserData; keeping the empty LogGroup).

Steps:

1. **Add `.github/workflows/release-ingest.yml` for binaries and GHCR images.**
   - Trigger on `push.tags: ["ingest-v*"]` and `workflow_dispatch` dry-runs (never `pull_request`), matching `.github/workflows/release-js.yml`'s security posture: read-only permissions on dry-runs, write permissions (`contents: write`, `packages: write`) gated to tag pushes on `github.repository_owner == 'moq-dev'` after proving `git merge-base --is-ancestor "$GITHUB_SHA" FETCH_HEAD` against `origin/main`.
   - Build and package `moq-ingest` `.tar.gz` archives + `SHA256SUMS` for `x86_64-unknown-linux-gnu`, `aarch64-unknown-linux-gnu`, and `aarch64-apple-darwin`, attaching them to the GitHub Release on `ingest-v*` tags.
   - Build and push multi-arch (`linux/amd64`, `linux/arm64`) `ghcr.io/moq-dev/moq-ingest:<version>` and `:latest` images from `ingest/Dockerfile` on `ingest-v*` tags (build-only without push on `workflow_dispatch`).

2. **Ship standalone Docker Compose, systemd unit, and deployment docs (`ingest/deploy/docker/docker-compose.yml`, `ingest/deploy/systemd/moq-ingest.service`, `ingest/README.md`).**
   - Add `ingest/deploy/docker/docker-compose.yml` running `ghcr.io/moq-dev/moq-ingest` with `--admin-bind 0.0.0.0:8080` (so host `-p 8080:8080` port mapping works even when `config.toml` keeps `127.0.0.1:8080`), mounting `./config.toml:/etc/moq-ingest/config.toml:ro`, wiring `MOQ_INGEST_ADMIN_TOKEN`, and documenting non-root `:443` direct RTMPS binding (`NET_BIND_SERVICE` / `net.ipv4.ip_unprivileged_port_start=0`).
   - Add a hardened standalone `ingest/deploy/systemd/moq-ingest.service` (`User=moq`, `Group=moq`, `LimitNOFILE=1048576`, `AmbientCapabilities=CAP_NET_BIND_SERVICE` commented for `:443`, `NoNewPrivileges=yes`, `ProtectSystem=strict`, `ReadOnlyPaths=/etc/moq-ingest`, `ExecReload=/bin/kill -HUP $MAINPID` to reload the RTMPS certificate).
   - Document binary download, Docker / Compose, and systemd quickstarts in `ingest/README.md`.

3. **Fix remaining CloudFormation deployment footguns (`ingest/deploy/aws/cloudformation.yaml`).**
   - Protect generated `/etc/moq-ingest/config.toml` from shell `$`/backtick/`"`/`\` corruption: add `AllowedPattern: '^[^"\\]*$'` on `AdminToken`, `WebhookBearerToken`, `MoqTargetUrl`, `MoqTargetBroadcast`, and `RtmpBackupUrl`, and render inline TOML blocks with single-quoted heredocs (`<<'EOF'`) instead of unquoted `<<EOF` / double-quoted `printf` (preserving compatibility with [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) / PR #53).
   - Fix `Outputs.RtmpsIngestUrl`: stop emitting `rtmps://${IngestNlb.DNSName}:443/live` (which always fails TLS hostname verification against the operator's ACM certificate). Add an optional `RtmpsHostname` parameter (outputting `rtmps://${RtmpsHostname}:443/live` when set, or documenting `rtmps://<your-cert-hostname>:443/live` pointing at `IngestNlbDns`).
   - Remove the unused `LogGroup` (`/moq-ingest/${AWS::StackName}`) and `CloudWatchAgentServerPolicy` managed policy attachment (journald already records `--log-json` logs without an unconfigured agent).
   - Make `BinaryUrl` `.tar.gz` extraction layout-agnostic: extract into a temp directory and install the located `moq-ingest` executable whether packaged flat, under `bin/`, or under a versioned directory.

4. **Validation.**
   - Validate `.github/workflows/release-ingest.yml` with `actionlint` and `zizmor --offline`.
   - Validate `ingest/deploy/aws/cloudformation.yaml` with `cfn-lint` and rendered UserData `bash -n` / `shellcheck`.
   - Validate `ingest/deploy/docker/docker-compose.yml` with `docker compose -f ingest/deploy/docker/docker-compose.yml config` where Docker is available, and run `just ci`.

Public API: none. Wire: none.

## Related

- [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) - also edits `ingest/deploy/aws/cloudformation.yaml` and `ingest/README.md`
- [Document AWS day-1/day-2 operations in ingest/README.md](/quest/m0/aws-ops-docs.md) - documents AWS SSM/RTMPS ops in `ingest/README.md`
- [Drop curl from ingest/Dockerfile with --healthcheck and pin CloudFormation source fallback](/quest/m1/dep-trim/ingest-docker-and-aws-deps.md) - also edits `ingest/Dockerfile` and `ingest/deploy/aws/cloudformation.yaml`
- [Add BuildKit Cargo cache mounts and .dockerignore for ingest/Dockerfile](/quest/m1/ingest-docker-cache.md) - speeds up `ingest/Dockerfile` builds
- [Build and release obs-moq against published moq-cpp archives](/quest/m1/plugin-cpp-release-archive.md) - handles `obs-moq` plugin releases separately
