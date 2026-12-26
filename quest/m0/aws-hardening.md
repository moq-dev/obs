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

Decided 2026-12-26 (maintainer, /quest-run): ✅ run the live test in the staging AWS account (rejected: a separate account; skipping; dropping the quest). Not started: the console sign-in needs the maintainer.

Public API: none. Wire: none.

Parked: parked/m0/aws-hardening @ e0ce8018b12416af3f72c87f78c35d7021058632 (https://github.com/moq-dev/obs/pull/53)

## Waiting

- Maintainer (action): deploy the template to a scratch AWS account/region and verify it live, since no agent holds AWS credentials for a real stack. Steps, from the PR head checkout's `ingest/`: (1) create a KMS key and an ACM certificate for a test hostname; (2) `aws ssm put-parameter --name /moq-ingest/config --type SecureString --key-id "$KMS_KEY_ARN" --value file://config.toml` with a minimal static-route `config.toml` that sets `[admin] bind = "0.0.0.0:8080"` (the default `127.0.0.1:8080` fails the NLB health check); (3) `aws cloudformation deploy --stack-name moq-ingest-test --template-file deploy/aws/cloudformation.yaml --capabilities CAPABILITY_IAM --parameter-overrides ConfigSsmParameter=/moq-ingest/config ConfigSsmKmsKeyArn="$KMS_KEY_ARN" CertificateArn="$ACM_CERTIFICATE_ARN" EnablePlaintextRtmp=false`; (4) point the certificate's hostname at the `NlbDnsName` output. Pass when all hold: the stack reaches `CREATE_COMPLETE` and instances pass `/healthz`; `ffmpeg -re -i test.mp4 -c copy -f flv rtmps://<host>:443/live/<key>` ingests and shows in `GET /v1/streams`; `nc -vz <NlbDnsName> 1935` is refused/times out; on an instance via `aws ssm start-session`, `/etc/moq-ingest/config.toml` matches the parameter and is not world-readable; `aws iam list-attached-role-policies --role-name <InstanceRoleArn name>` lists no `AmazonSSMManagedInstanceCore` and `aws ssm get-parameter --name <any other parameter>` from the instance is `AccessDenied`. Then `aws cloudformation delete-stack --stack-name moq-ingest-test`.
