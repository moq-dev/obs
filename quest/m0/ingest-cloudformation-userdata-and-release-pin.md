# [S] Fix CloudFormation UserData injection, stale SourceRef, and BinaryUrl handling

## Goal

Fix three production deployment bugs in High-risk `ingest/deploy/aws/cloudformation.yaml`:
1. Eliminate root bash command injection and TOML corruption when `AdminToken`, `WebhookBearerToken`, `MoqTargetUrl`, `MoqTargetBroadcast`, `RtmpBackupUrl`, `RouteWebhookUrl`, `EventWebhookUrl`, `IngestStreamKey`, `BinaryUrl`, or `ConfigTomlBase64` contain shell metacharacters (`$`, `` ` ``, `\`, `"`) or quotes.
2. Replace the 97-commit-stale `SourceRef` default (`78cb1fd808e65fd2e501381c3a804609cd84d7ac`, predating `ingest-v0.1.0`, Enhanced Broadcasting, and fail-closed hardening) with a current release commit pin.
3. Harden `BinaryUrl` while preserving both durable HTTPS URLs (such as GitHub Release tarballs) and same-account `s3://` URLs (which work via an S3 bucket policy referencing the stack's exported `InstanceRoleArn`): document the bucket-policy requirement, constrain `BinaryUrl` against whitespace/quotes/shell metacharacters, and detect `.tar.gz` archives by URL path (ignoring any query string) or content rather than raw string suffix.

Non-goals: adding multi-cloud IaC (Terraform/Helm), adding `cfn-lint` or `hadolint` CI gates (previously dropped in `#218`), recommending expiring pre-signed S3 URLs for an Auto Scaling Group, or adding wildcard `s3:GetObject` to `InstanceRole`.

## Plan

Decided 2026-12-31 (orchestrator, `/quest-plan` bug hunt):
- ✅ Keep `s3://` support in `BinaryUrl` alongside durable HTTPS URLs (e.g., GitHub Release tarballs) and document that private same-account S3 buckets grant `s3:GetObject` to the exported `InstanceRoleArn` via a bucket policy (rejected: removing `s3://`, which breaks existing same-account bucket-policy deployments; recommending expiring pre-signed S3 URLs that fail on ASG scale-out; widening `InstanceRole` with wildcard S3 permissions).
- ✅ Render `/etc/moq-ingest/config.toml` without bash variable/command expansion on CloudFormation parameters using single-quoted heredocs + POSIX `awk` TOML string escaping (no extra Nix shell dependency needed for tests), run `/usr/local/bin/moq-ingest --config /etc/moq-ingest/config.toml --check-config` before enabling `systemd`, and test the extracted UserData config renderer in `ingest/tests/main/examples.rs` with `ingest/deploy/**` unexcluded from `rust-test` in `quest.toml` (rejected: relying on regex `AllowedPattern` alone in double-quoted bash; leaving `rust-test` skipping `cloudformation.yaml`-only edits).

Steps:

1. **Make `UserData` injection-safe and TOML-safe (`ingest/deploy/aws/cloudformation.yaml`).**
   - Stop interpolating CloudFormation parameters into double-quoted bash strings (`printf ... "${AdminToken}"`) or unquoted `cat <<EOF` heredocs.
   - Read every parameter value via single-quoted heredocs with unique delimiters and escape TOML basic strings safely via POSIX `awk` (escaping `\` and `"`) so `$HOME`, `$(id)`, `` `id` ``, `"`, and `\` never execute in bash and always produce valid TOML; add `AllowedPattern` constraints forbidding control characters/newlines on single-line parameters and validating base64 on `ConfigTomlBase64`.
   - Run `/usr/local/bin/moq-ingest --config /etc/moq-ingest/config.toml --check-config` in `UserData` before enabling `moq-ingest.service` so invalid configurations fail fast at boot instead of crash-looping silently.

2. **Harden `BinaryUrl` handling and docs (`ingest/deploy/aws/cloudformation.yaml`, `ingest/README.md`).**
   - Constrain `BinaryUrl` with an `AllowedPattern` accepting only `^$|^(https|s3)://[^ \t\r\n"'`\\$]+$`.
   - Detect `.tar.gz` archives without braced `${...}` expansions inside CloudFormation `!Sub` (e.g., `[[ "$BINARY_URL" == *.tar.gz || "$BINARY_URL" == *.tar.gz\?* ]]`, noting that any braced bash parameter expansion inside `!Sub` must be escaped as `${!...}`) so query strings cannot misclassify a tarball as a raw binary.
   - Update `BinaryUrl` and `InstanceRoleArn` descriptions (and `ingest/README.md`) to recommend durable HTTPS URLs (GitHub Release ARM64 tarballs) or same-account `s3://` URLs with a bucket policy granting `s3:GetObject` to `InstanceRoleArn`.

3. **Update stale `SourceRef` (`ingest/deploy/aws/cloudformation.yaml`).**
   - Update `SourceRef`'s default SHA from `78cb1fd808e65fd2e501381c3a804609cd84d7ac` to the current `ingest-v0.2.0` release commit (or latest release commit on `main`).

4. **Test and wire gate selection (`ingest/tests/main/examples.rs`, `quest.toml`, `nix/moq-ingest.nix`).**
   - Add a test in `ingest/tests/main/examples.rs` that parses `ingest/deploy/aws/cloudformation.yaml`, verifies every `${...}` inside `UserData`'s `!Sub` block is either an escaped `${!...}` literal or a declared CloudFormation parameter / `AWS::*` pseudo-parameter, extracts the `UserData` config-rendering block, substitutes adversarial values containing `$HOME`, `$(id)`, `` `id` ``, `"`, and `\`, executes it against a temp output file, and asserts the resulting `config.toml` parses and validates via `moq_ingest::config::Config` with every secret preserved verbatim and zero shell expansion.
   - Remove `"ingest/deploy/**"` from `[tests.rust-test]` `exclude` in `quest.toml` (keeping `rust-clippy` excluding `ingest/deploy/**`) and include `../ingest/deploy/aws/cloudformation.yaml` in `nix/moq-ingest.nix`'s `lib.fileset.unions` so template-only edits always trigger the test.
   - Run `just ci` (`cargo nextest`, `cargo clippy`, `format`).

Public API: `ingest/deploy/aws/cloudformation.yaml` adds strict `AllowedPattern` guards against whitespace/control/shell characters on `BinaryUrl` and single-line parameters. Wire: none.
