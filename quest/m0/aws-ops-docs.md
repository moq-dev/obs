# [XS] Document AWS day-1/day-2 operations in ingest/README.md

## Goal

`ingest/README.md` documents AWS day-1/day-2 operations once [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) lands: SSM Session Manager port-forwarding to the private `:8080` Admin/Break-Glass API, RTMPS DNS-only setup + verification + safe CloudFormation preview + ACM certificate teardown order, and zero-downtime dual-slot static stream-key rotation.

## Plan

Update the `## AWS CloudFormation Deployment` section of `ingest/README.md` (after PR [#53](https://github.com/moq-dev/obs/pull/53) merges) with concise day-1/day-2 operational runbooks:

1. **Private `:8080` Admin / Break-Glass API access via SSM Session Manager.**
   - Show discovering `InService` instance IDs from the stack's `AutoScalingGroupName` output and opening an SSM `AWS-StartPortForwardingSession` tunnel to local `:8080` (no public `:8080` ingress needed).
   - Note that `AdminToken` defaults to empty in `cloudformation.yaml` and only applies to the template's generated-config branch (`ingest/deploy/aws/cloudformation.yaml:484-497`); full configs (`ConfigTomlBase64` or SSM-loaded `config.toml`) ignore `AdminToken` and must set `[admin].token` in the TOML itself (`ingest/src/lib.rs:91`, `ingest/src/admin.rs:70-73`), otherwise `/v1/*` and `/metrics` remain unauthenticated inside `AllowedAdminCidr`.
   - Note that break-glass state is an in-memory lock per instance (`ingest/src/router.rs`, `ingest/src/admin.rs:174-176`), so operators must apply and clear break-glass on every instance carrying live streams (every `InService` instance when `DesiredCapacity > 1`, plus any draining `Standby` instances during a rollout), and newly scaled or replaced instances start without the override.

2. **RTMPS DNS setup, verification, safe stack preview, and ACM teardown order.**
   - Document pointing a DNS-only CNAME/ALIAS record at the `IngestNlbDns` stack output (never HTTP/CDN-proxied on `:443`), keeping ACM DNS validation CNAME records in place for automatic renewal.
   - Show verifying TLS termination with `openssl s_client` and an `ffmpeg` RTMPS publish smoke test, noting that static-route mismatch returns `no matching route` while routing webhooks return their own rejection reason (`ingest/src/router.rs`, `ingest/src/stream.rs`).
   - Document previewing CloudFormation updates with `aws cloudformation deploy --no-execute-changeset` before applying.
   - Document ACM certificate teardown order: detach `CertificateArn` from the stack (or delete the stack and wait for `DELETE_COMPLETE`) before deleting the ACM certificate.

3. **Zero-downtime dual-slot static stream-key rotation.**
   - Build on `aws-hardening`'s scale-out-then-Standby rollout: add the new static route slot alongside the old key in SSM config, roll instances via Standby, switch broadcasters to the new key, then remove the old slot and roll again.
   - Note that stream keys are checked at publish start (`ingest/src/router.rs`), so removing an old slot does not disconnect already-live streams.

4. **Explicitly out of scope (dropped from #90).**
   - Hand-built CloudFormation change sets with `UsePreviousValue` (`aws cloudformation deploy` already preserves omitted parameters).
   - Concrete KMS key policy JSON snippets (PR #53 already documents KMS scoping in `ingest/README.md`).
   - Terraform `create_before_destroy` advice (this repository ships CloudFormation).
   - Unverified NLB propagation-timing anecdotes.

Public API: none. Wire: none.

## Required

- [Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM](/quest/m0/aws-hardening.md) - edits the same `ingest/README.md` section and adds the SSM config, TLS-only ingest, and Standby rollout that these runbooks and key rotation build on

## Closes

- [#90](https://github.com/moq-dev/obs/issues/90)
