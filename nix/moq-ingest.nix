{
  lib,
  rustPlatform,
  cacert,
}:

let
  inherit (builtins.fromTOML (builtins.readFile ../ingest/Cargo.toml)) package;
in
rustPlatform.buildRustPackage {
  pname = package.name;
  inherit (package) version;
  src = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../Cargo.toml
      ../Cargo.lock
      ../ingest/Cargo.toml
      ../ingest/src
      ../ingest/tests
      ../ingest/config.example.toml
      ../ingest/deploy/aws/cloudformation.yaml
      ../ingest/examples
    ];
  };

  cargoLock = {
    lockFile = ../Cargo.lock;
    # One hash covers every crate from the same moq-dev/moq revision.
    outputHashes."moq-net-0.22.3" = "sha256-4qQ8UGtAAH+yhdRJig1GXNP+GQGI91Tdmv3yw3LDgMQ=";
  };

  # Tests initialize the TLS client and run local RTMP and MoQ listeners.
  nativeCheckInputs = [ cacert ];
  __darwinAllowLocalNetworking = true;

  meta = {
    inherit (package) description;
    homepage = package.repository;
    license = with lib.licenses; [
      mit
      asl20
    ];
    mainProgram = package.name;
    platforms = lib.platforms.linux ++ lib.platforms.darwin;
  };
}
