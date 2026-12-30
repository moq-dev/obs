pkgs:

let
  inherit (pkgs.stdenv.hostPlatform) system;
  moqFfiVersion = "0.22.11";
  moqFfiSpecs = {
    x86_64-linux = {
      target = "x86_64-unknown-linux-gnu";
      sha256 = "f304d98d4f190570700287be9d1dfa364168d08fa7d71832d35c1c2db4f27e9d";
    };
    aarch64-linux = {
      target = "aarch64-unknown-linux-gnu";
      sha256 = "c6bd36497eb0587d27a8ce8c368e0c30427120bac38eaec29a39b6a16edb652b";
    };
    aarch64-darwin = {
      target = "aarch64-apple-darwin";
      sha256 = "ed8383f9f2e55bb7ceb4b11fd202dabf3e6e8e4888127da32c9fd896a4d34455";
    };
  };
  moqFfiSpec = moqFfiSpecs.${system} or (throw "Unsupported system for moq-ffi: ${system}");
  moqFfiArchive = pkgs.fetchurl {
    url = "https://github.com/moq-dev/moq/releases/download/moq-ffi-v${moqFfiVersion}/moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}.tar.gz";
    inherit (moqFfiSpec) sha256;
  };
  uniffi-bindgen-cpp = pkgs.rustPlatform.buildRustPackage rec {
    pname = "uniffi-bindgen-cpp";
    version = "0.11.0-kixelated.9+v0.32.2";

    src = pkgs.fetchFromGitHub {
      owner = "kixelated";
      repo = "uniffi-bindgen-cpp";
      rev = "v${version}";
      hash = "sha256-c8ZwLXuG5Naz/Rnj50l6v5gIbhqpWjIJafSECnzQFc0=";
    };

    cargoHash = "sha256-KLethafscQaGKH8m3Ks856FYAUfEl78MJDIotOCHKGg=";
    buildAndTestSubdir = "bindgen";
    doCheck = false;
  };

  # UniFFI only needs workspace metadata to locate crate configs. Keep
  # the offline Cargo invocation private to the binding generator.
  cargoMetadata = pkgs.writeShellScript "cargo-metadata" ''
    exec ${pkgs.cargo}/bin/cargo "$@" --no-deps
  '';
in
{
  inherit moqFfiSpec;

  moq-ffi-prebuilt = pkgs.runCommand "moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}" { } ''
    mkdir -p "$out"
    tar -xzf "${moqFfiArchive}" -C "$out"
  '';

  bindgen = pkgs.writeShellScriptBin "uniffi-bindgen-cpp" ''
    set -euo pipefail
    export CARGO=${cargoMetadata}
    ${uniffi-bindgen-cpp}/bin/uniffi-bindgen-cpp "$@"
  '';
}
