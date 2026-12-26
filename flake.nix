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
      url = "github:moq-dev/moq/ce11c2e22a42e97e0fe05038c887615673b7225f";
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
          moqFfiSpec = moqFfiSpecs.${system};
          moqFfiArchive = pkgs.fetchurl {
            url = "https://github.com/moq-dev/moq/releases/download/moq-ffi-v${moqFfiVersion}/moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}.tar.gz";
            inherit (moqFfiSpec) sha256;
          };
          moq-ffi-prebuilt = pkgs.runCommand "moq-ffi-default-${moqFfiVersion}-${moqFfiSpec.target}" { } ''
            mkdir -p "$out"
            tar -xzf "${moqFfiArchive}" -C "$out"
          '';

          demoTool =
            pname: version: bin: hashes:
            pkgs.stdenv.mkDerivation {
              inherit pname version;
              src = pkgs.fetchurl {
                url = "https://github.com/moq-dev/moq/releases/download/${pname}-v${version}/${pname}-v${version}-${moqFfiSpec.target}.tar.gz";
                sha256 = hashes.${system};
              };
              nativeBuildInputs = pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [ pkgs.autoPatchelfHook ];
              buildInputs = pkgs.lib.optionals pkgs.stdenv.hostPlatform.isLinux [ pkgs.stdenv.cc.cc.lib ];
              installPhase = "install -Dm755 bin/${bin} $out/bin/${bin}";
            };

          relay = demoTool "moq-relay" "0.22.6" "moq-relay" {
            x86_64-linux = "469488d3eb38123565f27c93f1fbdfa33c0db43892fd1d030daf4430633387de";
            aarch64-linux = "47a36af4264b48926f5aa9fdb32ace33c4b20b660dfed3e82194ce2cda3dbc55";
            aarch64-darwin = "1fc5ed8e9c28374dbb399149855912189e89893d5a0b25036f8e69dfc52a6bf9";
          };
          cli = demoTool "moq-cli" "0.22.11" "moq" {
            x86_64-linux = "b28eebb8879a97db09ddf5bc64f2514b65ca719dcc2728321a31669202b798f2";
            aarch64-linux = "d8713405d9d22bb00872bddb6815cc1c015b5422b0f8e7ace0169cd8e2596561";
            aarch64-darwin = "6cbf11d22f789179eb19fbb9b30685916c1d5f14cfabb74d2b7f95f44a2ce2e5";
          };

          obs-linked-version = pkgs.obs-studio.version;

          # UniFFI only needs workspace metadata to locate crate configs. Keep
          # the offline Cargo invocation private to the binding generator.
          cargoMetadata = pkgs.writeShellScript "cargo-metadata" ''
            exec ${pkgs.cargo}/bin/cargo "$@" --no-deps
          '';
          bindgen = pkgs.writeShellScriptBin "uniffi-bindgen-cpp" ''
            export CARGO=${cargoMetadata}
            exec ${uniffi-bindgen-cpp}/bin/uniffi-bindgen-cpp "$@"
          '';

          # Render and install the C++ bindings once per pinned moq and moq-ffi inputs.
          moq-cpp-prefix = pkgs.stdenv.mkDerivation {
            name = "moq-cpp-prefix";
            src = moq;
            sourceRoot = "source/cpp/moq";
            nativeBuildInputs = [
              pkgs.cmake
              pkgs.pkg-config
              bindgen
            ];
            cmakeFlags = [
              "-DMOQ_FFI_DIR=${moq-ffi-prebuilt}"
              "-DCMAKE_INSTALL_LIBDIR=lib"
              "-DCMAKE_INSTALL_INCLUDEDIR=include"
              "-DCMAKE_INSTALL_DATADIR=share"
            ];
            dontStrip = true;
          };

          moq-cpp-unit-obj =
            pkgs.runCommandCC "moq-cpp-unit-obj"
              {
                nativeBuildInputs = [ pkgs.pkg-config ];
                hardeningDisable = [ "fortify" ];
                dontStrip = true;
              }
              ''
                mkdir -p "$out"
                export PKG_CONFIG_PATH="${moq-cpp-prefix}/lib/pkgconfig"
                source=$(pkg-config --variable=sources moq-cpp)
                "$CXX" -std=c++17 -g -O0 -pthread -Werror \
                  -I${obs-headers}/include/obs -I${pkgs.simde}/include -I${moq-cpp-prefix}/include \
                  -c "$source" -o "$out/moq.o"
              '';

          clang-format = pkgs.runCommand "clang-format" { } ''
            mkdir -p "$out/bin"
            ln -s ${pkgs.llvmPackages.clang-unwrapped}/bin/clang-format "$out/bin/"
          '';

          pluginShell = {
            packages =
              with pkgs;
              [
                obs-headers
                simde
                qt6.qtbase
                ffmpeg-headless
                cmake
                pkg-config
                bindgen
                git
              ]
              ++ lib.optionals stdenv.hostPlatform.isDarwin [ flock ]
              ++ lib.optionals stdenv.hostPlatform.isLinux [
                ninja
                util-linux
              ];

            env = {
              OBS_INCLUDE_DIR = "${obs-headers}/include/obs";
              OBS_LINKED_VERSION = obs-linked-version;
              MOQ_LOCAL = "${moq}";
              MOQ_LOCAL_PINNED = "${moq}";
              MOQ_FFI_DIR = "${moq-ffi-prebuilt}";
              MOQ_FFI_DIR_PINNED = "${moq-ffi-prebuilt}";
              # Keep the prefix off the global include and library paths for local overrides.
              MOQ_CPP_PREFIX = "${moq-cpp-prefix}";
              MOQ_CPP_UNIT_OBJ = "${moq-cpp-unit-obj}/moq.o";
              MOQ_CPP_CXX = "${pkgs.stdenv.cc}/bin/c++";
            };

            # plugin/sh/unit.sh compiles with -O0 -Werror, which conflicts with Nix's default _FORTIFY_SOURCE.
            hardeningDisable = [ "fortify" ];
          };
        in
        {
          shell = pluginShell // {
            packages = pluginShell.packages ++ [
              clang-format
              pkgs.gersemi
              pkgs.nodejs
            ];
          };

          devShells.plugin = pkgs.mkShell pluginShell;
          devShells.plugin-lint = pkgs.mkShell {
            packages = with pkgs; [
              cmake
              jq
              git
              clang-format
              gersemi
            ];
            OBS_LINKED_VERSION = obs-linked-version;
          };

          devShells = {
            js-pack = pkgs.mkShell {
              inputsFrom = [ self.devShells.${system}.js ];
              packages = [ pkgs.nodejs ];
            };
            format = pkgs.mkShell {
              inputsFrom = with self.devShells.${system}; [
                lint
                js
                rust
              ];
            };
          };

          legacyPackages = {
            # `nix develop .#demo`: default shell plus the MoQ relay, CLI, and MediaMTX for ingest/demo.
            demo = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [
                relay
                cli
                pkgs.mediamtx
              ];
            });
          }
          // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
            # `nix develop .#obs`: default shell plus full obs-studio for linking the Linux plugin.
            obs = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [ pkgs.obs-studio ];
            });
          };
        };
    };
}
