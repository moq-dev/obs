# [S] Give the ingest NLB a security group

## Goal

Attach a dedicated security group to the Network Load Balancer in `ingest/deploy/aws/cloudformation.yaml` so EC2 ingest instances accept `:1935` RTMP traffic and `:8080` NLB health checks via `SourceSecurityGroupId` (keeping the separate `:8080` `AllowedAdminCidr` admin rule) while preserving encoder client IPs (`peer` in routing webhooks and `GET /v1/streams`) in both plaintext and TLS-only modes, with a documented safe migration path for existing stacks.

## Plan

Decided 2026-12-27 (`quest-import/aws-nlb-security-group`, triaging `#174`):
- ✅ Attach a dedicated `NlbSecurityGroup` to `IngestNlb` and accept breaking NLB replacement on existing stacks, paired with a documented zero-downtime side-by-side new-stack cutover and rollback procedure in `ingest/README.md` (rejected: in-stack staged dual-NLB migration, which adds permanent template complexity to the self-hosted reference stack; keeping the `10.42.0.0/16` VPC CIDR rule, which hides encoder `peer` IPs in TLS-only mode, exposes EC2 `:1935` to `0.0.0.0/0` in plaintext mode, and breaks `EnableGlobalAccelerator=true`; and naive in-place SG attachment, which AWS rejects via `SetSecurityGroups` on SG-less NLBs).
- ✅ Keep security-group references acyclic without leaving a default allow-all egress rule on `NlbSecurityGroup`: put `NlbSecurityGroup` egress (`:1935` and `:8080` to `DestinationSecurityGroupId: !Ref IngestSecurityGroup`) inline on `NlbSecurityGroup`, keep only `AllowedAdminCidr` `:8080` inline on `IngestSecurityGroup`, and add standalone `AWS::EC2::SecurityGroupIngress` rules (`IngestAllowNlbRtmp` and `IngestAllowNlbHealthCheck`) referencing `SourceSecurityGroupId: !Ref NlbSecurityGroup`.
- ✅ Remove the explicit physical `Name` properties from `IngestNlb` (`${AWS::StackName}-nlb`) and `RtmpTargetGroup` (`${AWS::StackName}-rtmp-tg`) so CloudFormation generates unique physical names and forces create-before-delete replacement on both resources when updating an older SG-less stack—avoiding `SetSecurityGroups` (`InvalidConfigurationRequest`), `DuplicateLoadBalancerName`, and single-NLB target-group binding conflicts while preserving existing logical IDs and outputs.

Steps:

1. **Add `NlbSecurityGroup` and tighten `IngestSecurityGroup` (`ingest/deploy/aws/cloudformation.yaml`).**
   - Add `NlbSecurityGroup` (`AWS::EC2::SecurityGroup` in `Vpc`) with:
     - `SecurityGroupIngress`: TCP `:443` from `0.0.0.0/0` conditioned on `HasCertificate` and TCP `:1935` from `0.0.0.0/0` conditioned on `PlaintextRtmp` (using `!If [..., ..., !Ref AWS::NoValue]`).
     - `SecurityGroupEgress`: TCP `:1935` and TCP `:8080` to `DestinationSecurityGroupId: !Ref IngestSecurityGroup`.
   - In `IngestSecurityGroup` (`ingest/deploy/aws/cloudformation.yaml:355-379`), remove the `:1935` CIDR rule (`0.0.0.0/0` / `10.42.0.0/16`) and the `:8080` `10.42.0.0/16` health-check rule, keeping only the `:8080` `AllowedAdminCidr` rule inline (plus the existing `-1` egress rule).
   - Add standalone `AWS::EC2::SecurityGroupIngress` resources `IngestAllowNlbRtmp` (TCP `:1935`) and `IngestAllowNlbHealthCheck` (TCP `:8080`) on `GroupId: !Ref IngestSecurityGroup` with `SourceSecurityGroupId: !Ref NlbSecurityGroup`.
   - Update `EnablePlaintextRtmp`'s parameter description (`ingest/deploy/aws/cloudformation.yaml:105-115`) so it states that instances accept `:1935` only from the NLB security group rather than from the VPC CIDR.

2. **Attach `NlbSecurityGroup`, enable unconditional client IP preservation, and drop explicit physical names (`ingest/deploy/aws/cloudformation.yaml`).**
   - On `IngestNlb` (`ingest/deploy/aws/cloudformation.yaml:444-456`), add `SecurityGroups: [!Ref NlbSecurityGroup]` and remove `Name: !Sub "${AWS::StackName}-nlb"` (add a `Name` tag `${AWS::StackName}-nlb` for console readability).
   - On `RtmpTargetGroup` (`ingest/deploy/aws/cloudformation.yaml:457-481`), remove `Name: !Sub "${AWS::StackName}-rtmp-tg"` (add a `Name` tag `${AWS::StackName}-rtmp-tg`) and set `preserve_client_ip.enabled` to `"true"` unconditionally, updating the comment at lines 477-479.
   - Verify `RtmpListener`, `RtmpsListener`, `GlobalAcceleratorEndpointGroup` (`ClientIPPreservationEnabled: true`), `AutoScalingGroup`, and `Outputs` (`IngestNlbDns`, `RtmpIngestUrl`, `RtmpsIngestUrl`, `GlobalAcceleratorDns`) continue referencing `IngestNlb` and `RtmpTargetGroup` cleanly.

3. **Document client IP preservation and side-by-side migration (`ingest/README.md`).**
   - Update the `EnablePlaintextRtmp=false` bullet (`ingest/README.md:376`) to reflect that instances accept `:1935` and `:8080` health checks only from the NLB security group and that `moq-ingest` preserves the encoder's client IP (`peer` in routing webhooks and `GET /v1/streams`, see `ingest/src/router.rs:24,222-228` and `ingest/src/stream.rs:322-330`) in both plaintext and TLS-only modes.
   - Document the breaking NLB replacement for existing stacks created before this change: an in-place update is an ingest outage from the start of the update (CloudFormation tightens `IngestSecurityGroup` before the new NLB exists, and if `AllowedAdminCidr` is tightened outside `10.42.0.0/16`, removing the VPC CIDR `:8080` rule can fail the old NLB's health checks and trigger ASG instance replacement) and replaces `IngestNlb` with a new `IngestNlbDns` hostname. State that production stacks must use the zero-downtime side-by-side cutover and rollback procedure:
     1. Deploy a new stack (e.g. `moq-ingest-v2`) with the updated template and the same config/SSM parameter/certificate. If using a locked-down `ConfigSsmKmsKeyArn` key policy (per `ingest/README.md:375`), grant `kms:Decrypt` to the new stack's `InstanceRoleArn` (or use a separate key/parameter) before its instances boot, and remove the old role only after tearing down the old stack.
     2. Verify `/healthz`, publish connectivity, and `peer` IP reporting on the new stack.
     3. Point DNS CNAME/ALIAS (or external Global Accelerator) to the new stack's `IngestNlbDns` (to roll back before teardown, point DNS/Global Accelerator back to the old stack's `IngestNlbDns`).
     4. Wait out the DNS TTL, verify `GET /v1/streams` is empty on **every** instance in the old Auto Scaling Group, and then delete the old stack.

4. **Validation and live AWS verification.**
   - Run `cfn-lint ingest/deploy/aws/cloudformation.yaml` and `just ci`.
   - Verify on a temporary live AWS stack (matching PR #173's verification bar, torn down afterward):
     - **TLS-only mode (`EnablePlaintextRtmp=false` + `CertificateArn` + `AllowedAdminCidr` set outside `10.42.0.0/16`):** publish over RTMPS `:443` and confirm `moq-ingest`'s routing webhook `peer` and `GET /v1/streams` report the encoder's public IP (not an NLB `10.42.x.x` address), and `:8080/healthz` targets stay healthy strictly via `IngestAllowNlbHealthCheck` (`SourceSecurityGroupId`).
     - **Plaintext mode (`EnablePlaintextRtmp=true`):** confirm RTMP `:1935` via the NLB succeeds with encoder `peer` preserved, while direct TCP connections to an EC2 instance's public IP on `:1935` are blocked by `IngestSecurityGroup`.
     - **Global Accelerator (`EnableGlobalAccelerator=true`):** confirm AWS's `ClientIPPreservationEnabled: true` compatibility with NLB TLS listeners, verify stack creation succeeds, and test both RTMPS (`:443`) and RTMP (`:1935`) through Global Accelerator with client IP preserved.
     - **Existing-stack update:** confirm updating a throwaway pre-change SG-less stack replaces `IngestNlb` and `RtmpTargetGroup` cleanly without `SetSecurityGroups` (`InvalidConfigurationRequest`), `DuplicateLoadBalancerName`, or single-NLB target-group binding errors.

Public API / Infrastructure: Breaking CloudFormation update for existing stacks deployed without an NLB security group (`IngestNlb` and `RtmpTargetGroup` are replaced, changing `IngestNlbDns`); fresh stacks deploy cleanly with no parameter changes. Wire: none.

## Closes

- https://github.com/moq-dev/obs/issues/174

## Related

- [moq-dev/obs#53](https://github.com/moq-dev/obs/pull/53) - CloudFormation hardening that added the VPC CIDR rule and deferred the NLB security group
- [moq-dev/obs#173](https://github.com/moq-dev/obs/pull/173) - CloudFormation hardening and live AWS verification that moved the NLB security group follow-up to issue #174
