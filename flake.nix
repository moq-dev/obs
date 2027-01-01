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
    {
      overlays.default =
        final: prev:
        let
          inherit (prev.stdenv) hostPlatform;
        in
        prev.lib.optionalAttrs (hostPlatform.isLinux || hostPlatform.isDarwin) {
          moq-ingest = final.callPackage ./nix/moq-ingest.nix { };
        }
        // prev.lib.optionalAttrs hostPlatform.isLinux {
          obs-moq = final.callPackage ./nix/obs-moq.nix {
            inherit moq;
            inherit (import ./nix/moq-deps.nix final) moq-ffi-prebuilt bindgen;
          };
        };
    }
    // quest.lib.mkFlake {
      inherit self nixpkgs;
      overlays = [ self.overlays.default ];
      # Keep rust-toolchain.toml's components only.
      rust.extensions = [ ];
      perSystem =
        { pkgs, system, ... }:
        let
          obs-headers = pkgs.stdenvNoCC.mkDerivation rec {
            pname = "libobs-headers";
            version = "33.0.3";

            src = pkgs.fetchzip {
              url = "https://github.com/obsproject/obs-studio/archive/refs/tags/${version}.tar.gz";
              hash = "sha256-9IFEAxx/8PPPN88DEgCbZeCWE715FDmqy3STwPJHPW0=";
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

          inherit (import ./nix/moq-deps.nix pkgs) moqFfiSpec moq-ffi-prebuilt bindgen;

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
            postInstall = ''
              ln -sf ${moq-ffi-prebuilt}/lib/libmoq_ffi.a "$out/lib/libmoq_ffi.a"
            '';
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
                cmake
                pkg-config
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
              # The moq CLI reserves MOQ_* for its own configuration.
              OBS_MOQ_LOCAL_PINNED = "${moq}";
              OBS_MOQ_FFI_DIR_PINNED = "${moq-ffi-prebuilt}";
              # Keep the prefix off the global include and library paths for local overrides.
              OBS_MOQ_CPP_PREFIX = "${moq-cpp-prefix}";
              OBS_MOQ_CPP_UNIT_OBJ = "${moq-cpp-unit-obj}/moq.o";
              OBS_MOQ_CPP_CXX = "${pkgs.stdenv.cc}/bin/c++";
            }
            // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isDarwin {
              # On macOS 27, stdenv's compiler-rt 21 crashes in TSan and hangs in ASan before main.
              OBS_MOQ_SANITIZER_CXX = "${pkgs.llvmPackages_23.clang}/bin/clang++";
              # The default atos can block on process inspection over SSH.
              OBS_MOQ_SANITIZER_SYMBOLIZER = pkgs.lib.getExe' pkgs.llvmPackages_23.llvm "llvm-symbolizer";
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

          packages = {
            inherit (pkgs) moq-ingest;
          }
          // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
            inherit (pkgs) obs-moq;
          };

          devShells = {
            plugin = pkgs.mkShell pluginShell;
            plugin-lint = pkgs.mkShell {
              packages = with pkgs; [
                cmake
                jq
                git
                clang-format
                gersemi
              ];
              OBS_LINKED_VERSION = obs-linked-version;
            };
            js-pack = pkgs.mkShell {
              inputsFrom = [ self.devShells.${system}.js ];
              packages = [ pkgs.nodejs ];
            };
            format = pkgs.mkShell {
              packages = with pkgs; [
                nixfmt
                shfmt
                taplo
                biome
                git
                (rust-bin.fromRustupToolchain (
                  (builtins.fromTOML (builtins.readFile ./rust-toolchain.toml)).toolchain
                  // {
                    components = [ "rustfmt" ];
                    profile = "minimal";
                  }
                ))
              ];
            };
          }
          // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
            # `nix develop .#obs`: default shell plus full obs-studio for linking the Linux plugin.
            obs = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [
                pkgs.obs-studio
                bindgen
              ];
            });
          };

          legacyPackages = {
            # `nix develop .#demo`: default shell plus the MoQ relay, CLI, and MediaMTX for ingest/demo.
            demo = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [
                relay
                cli
                pkgs.mediamtx
                pkgs.ffmpeg-headless
              ];
            });
            # `nix develop .#plugin-local`: default shell plus bindgen for local MOQ_LOCAL overrides.
            plugin-local = self.devShells.${system}.default.overrideAttrs (old: {
              nativeBuildInputs = old.nativeBuildInputs ++ [ bindgen ];
            });
          };
        };
    };
}
