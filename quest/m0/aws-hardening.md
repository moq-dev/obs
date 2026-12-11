# [S] Harden AWS CloudFormation template with SSM config, TLS-only ingest, and scoped IAM

## Goal

`ingest/deploy/aws/cloudformation.yaml` supports loading `config.toml` from AWS SSM Parameter Store (with optional customer-managed KMS key), disabling plaintext `:1935` RTMP when TLS `:443` is configured, scoping the EC2 instance role to Session Manager plus the single config parameter and KMS key, and explicitly keeping live connections open during ASG Standby transitions.

## Plan

Ported from `moq-dev/moq-ingest#1` (`feat/aws-hardening`).

- Support `ConfigSsmParameter` and `ConfigSsmKmsKeyArn` so secrets stay out of CloudFormation UserData, aborting boot on failed fetch.
- Add `EnablePlaintextRtmp` (default `"true"`) so deployments can require RTMPS on `:443` with ACM termination and restrict `:1935` to the VPC CIDR.
- Replace `AmazonSSMManagedInstanceCore` with a scoped inline Session Manager policy plus exact `ssm:GetParameter` and `kms:Decrypt` (`kms:ViaService` = SSM) permissions, exposing `InstanceRoleArn`.
- Set `deregistration_delay.connection_termination.enabled = "false"` and document the scale-out-then-Standby rollout in `ingest/README.md`.
- Validate with `cfn-lint`, rendered UserData checks (`bash -n`, `shellcheck`), and a live AWS stack deployment test.

Public API: none. Wire: none.
