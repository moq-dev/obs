{
  description = "OBS Studio compatibility for Media over QUIC: plugin, obs-websocket setup, and self-hosted RTMP(S) ingest router";

  nixConfig = {
    extra-substituters = [
      "https://nix.kixel.quest"
      "https://nix.moq.dev"
    ];
    extra-trusted-public-keys = [
      "nix.kixel.quest-2:VxG5pPqlpBKsAoH+pudaBvTehL5DRBbkMtblKZnK8qY="
      "nix.moq.dev-1:BZ0DtCypDFv1ESX3hxuB42yc0vitSA1YHojSmVwB5bk="
    ];
    fallback = true;
  };

  inputs = {
    # Follow quest's nixpkgs so every repository's dev shell shares C toolchains and build caches.
    nixpkgs.follows = "quest/nixpkgs";
    quest.url = "github:kixel-ai/quest";
    # Pinned moq source for rendering cpp/moq against prebuilt moq-ffi until cpp-v* releases publish.
    moq = {
      url = "github:moq-dev/moq/31f8d02d86784d4bdad45eb88f029e9b3b1ab83d";
      flake = false;
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      quest,
      moq,
    }:
    quest.lib.mkFlake {
      inherit self nixpkgs;
      # Keep rust-toolchain.toml's components only.
      rust.extensions = [ ];
      perSystem =
        { pkgs, system }:
        let
          obs-headers = pkgs.stdenvNoCC.mkDerivation rec {
            pname = "libobs-headers";
            version = "32.2.2";

            src = pkgs.fetchzip {
              url = "https://github.com/obsproject/obs-studio/archive/refs/tags/${version}.tar.gz";
              hash = "sha256-miLe4MhiVhLlPvwzDjL31BwdcjVhgWvmcSzH9pgZV6U=";
            };

            dontBuild = true;

            installPhase = ''
              runHook preInstall
              (cd libobs && find . \( -name '*.h' -o -name '*.hpp' \) -exec install -Dm444 {} $out/include/obs/{} \;)
              install -Dm444 frontend/api/obs-frontend-api.h $out/include/obs/obs-frontend-api.h
              sed -e 's/^#cmakedefine.*$//' -e 's/@OBS_RELEASE_CANDIDATE@/0/' -e 's/@OBS_BETA@/0/' \
                libobs/obsconfig.h.in > $out/include/obs/obsconfig.h
              runHook postInstall
            '';
          };

          uniffi-bindgen-cpp = pkgs.rustPlatform.buildRustPackage rec {
            pname = "uniffi-bindgen-cpp";
            version = "0.11.0-kixelated.8+v0.32.2";

            src = pkgs.fetchFromGitHub {
              owner = "kixelated";
              repo = "uniffi-bindgen-cpp";
              rev = "v${version}";
              hash = "sha256-ziqwP54PsSOmOzZXax6WZDtrnEtwzyMhTHD1g7aPraM=";
            };

            cargoHash = "sha256-jWMxmzxU815OhdDnoVfIdOkOC+HijX/gs6BOdDIDTyY=";
            buildAndTestSubdir = "bindgen";
            doCheck = false;
          };

          moqFfiVersion = "0.22.3";
          moqFfiSpecs = {
            x86_64-linux = {
              target = "x86_64-unknown-linux-gnu";
              sha256 = "971f08c29caab503034d0eb682a17036d0be2d6527da7ce5242e44e073d8e1aa";
            };
            aarch64-linux = {
              target = "aarch64-unknown-linux-gnu";
              sha256 = "3c252bb0d889c20cc648911e51298075ded735d2b293f090521c04545ff24c5a";
            };
            aarch64-darwin = {
              target = "aarch64-apple-darwin";
              sha256 = "c1ab418ea226c55e59fa07ed6c360dd580cdf31de9015fc093ccdb096ff40a32";
            };
          };
          moqFfiSpec = moqFfiSpecs.${system};
          moqFfiArchive = pkgs.fetchurl {
            url = "https://github.com/moq-dev/moq/releases/download/moq-ffi-v${moqFfiVersion}/moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}.tar.gz";
            inherit (moqFfiSpec) sha256;
          };
          moq-ffi-prebuilt = pkgs.runCommand "moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}" { } ''
            mkdir -p "$out"
            tar -xzf "${moqFfiArchive}" -C "$out"
          '';

          obs-linked-version = pkgs.obs-studio.version;
        in
        {
          shell = {
            packages =
              with pkgs;
              [
                obs-headers
                simde
                qt6.qtbase
                ffmpeg-headless
                cmake
                flock
                pkg-config
                clang-tools
                gersemi
                uniffi-bindgen-cpp
                nodejs
              ]
              ++ lib.optionals (!stdenv.hostPlatform.isDarwin) [
                ninja
              ];

            env = {
              OBS_INCLUDE_DIR = "${obs-headers}/include/obs";
              OBS_LINKED_VERSION = obs-linked-version;
              MOQ_LOCAL = "${moq}";
              MOQ_FFI_DIR = "${moq-ffi-prebuilt}";
            };

            # plugin/sh/unit.sh compiles with -O0 -Werror, which conflicts with Nix's default _FORTIFY_SOURCE.
            hardeningDisable = [ "fortify" ];
          };

          # `nix develop .#obs`: default shell plus full obs-studio for linking the Linux plugin.
          legacyPackages = pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
            obs = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [ pkgs.obs-studio ];
            });
          };
        };
    };
}
