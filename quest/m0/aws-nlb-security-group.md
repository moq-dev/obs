# [S] Give the ingest NLB a security group

## Goal

`ingest/deploy/aws/cloudformation.yaml` attaches a security group to the Network Load Balancer and lets instances accept `:1935` and `:8080` health checks only from that group, instead of the `10.42.0.0/16` VPC CIDR rule used when `EnablePlaintextRtmp=false`, so the TLS listener can preserve the encoder's client IP and moq-ingest's routing webhook `peer` reports the encoder rather than the NLB.

## Plan

- Add an NLB security group allowing `:443` (and `:1935` when `EnablePlaintextRtmp=true`) from `0.0.0.0/0`; reference it from `IngestSecurityGroup` ingress rules and set `preserve_client_ip.enabled` to `true` in both modes.
- Security groups can only be attached to an NLB at creation, so this replaces existing stacks' NLBs (new DNS name, so encoders' CNAME/ALIAS targets and Global Accelerator endpoints change). Document the migration in `ingest/README.md` and call out the replacement in the PR.

## Related

- [moq-dev/obs#53](https://github.com/moq-dev/obs/pull/53) - CloudFormation hardening that added the CIDR rule and deferred this
