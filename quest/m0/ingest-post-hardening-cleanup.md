# [S] Clean up moq-ingest Terminate.abort and Windows examples test

## Goal

Fix two small roughness and portability gaps left in `moq-ingest` after `#269` and `#270`: remove the unused `abort: bool` field from `StreamCommand::Terminate` (`ingest/src/stream.rs`) while preserving takeover logging, and keep `ingest/tests/main/examples.rs`'s `mod cloudformation` passing on Windows hosts without POSIX `bash`/`awk`/`base64`.

Non-goals: bumping `moq-ingest` or CloudFormation `SourceRef` (handled in `/quest/m1/release-ingest-v0.2.1.md`), changing `same_moq_endpoint` network query handling (custom `moq-auth` servers can rotate credentials in arbitrary query keys, so network schemes must keep ignoring the query string), changing CloudFormation `UserData` behavior, or changing `moq-ingest` CLI/HTTP wire contracts.

## Plan

Decided 2027-01-01 (maintainer, `/quest-plan` audit of `a39873f`..`748939b`, refined in review round 1):
- ✅ Clean up these two `moq-ingest` gaps in one small `m0` quest before cutting `moq-ingest v0.2.1` (rejected: leaving dead fields and Windows-fragile `bash` shelling in `cargo nextest`; comparing non-`jwt` query keys on network schemes in `same_moq_endpoint`, which would break credential rotation for custom `moq-auth` query parameters).

Steps:

1. **Remove unused `StreamCommand::Terminate.abort` while keeping takeover logging (`ingest/src/stream.rs`).**
   - Change `StreamCommand::Terminate { abort: bool }` to `StreamCommand::Terminate` (since `#270` always exits with `unpublished = false` on `Terminate` and never branches on `abort`).
   - Log a structured takeover message in `StreamRegistry::register` when replacing an existing live entry (and keep the `stream terminated` log on exit) so operators can still distinguish a replacement takeover from an admin `DELETE /v1/streams/{id}`.

2. **Make `mod cloudformation` portable on Windows (`ingest/tests/main/examples.rs`).**
   - Keep pure Rust YAML, `!Sub` substitution-reference, `AllowedPattern` regex, and `--check-config` ordering assertions running on every OS.
   - Gate the `Command::new("bash")` execution helpers (`bash -n`, `is_tarball`, `render_config` invoking `LC_ALL=C awk` and `base64 -d`) with `#[cfg(unix)]` (since CloudFormation `UserData` targets Amazon Linux 2023 and Windows hosts running `cargo nextest` may lack POSIX `bash`/`awk`/`base64` on `PATH`).

3. **Validation.**
   - Run `just ci` (`rust-clippy`, `rust-test`, `rust-lint`, `format`).

Public API: none (`moq-ingest` is `publish = false`; CLI flags, config schema, and HTTP API are unchanged). Wire: none.

## Related

- [Release moq-ingest v0.2.1 and bump CloudFormation SourceRef](/quest/m1/release-ingest-v0.2.1.md) - ships `#235`, `#268`, `#270`, and this cleanup together
