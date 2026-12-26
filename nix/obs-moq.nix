{
  lib,
  stdenv,
  cmake,
  ninja,
  pkg-config,
  obs-studio,
  qt6,
  ffmpeg-headless,
  moq,
  moq-ffi-prebuilt,
  bindgen,
}:

stdenv.mkDerivation {
  pname = "obs-moq";
  version = lib.removeSuffix "\n" (builtins.readFile ../plugin/VERSION);
  src = ../plugin;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    bindgen
  ];
  buildInputs = [
    obs-studio
    qt6.qtbase
    ffmpeg-headless
  ];

  dontWrapQtApps = true;

  cmakeFlags = [
    "-DBUILD_PLUGIN=ON"
    "-DENABLE_FRONTEND_API=ON"
    "-DENABLE_QT=ON"
    "-DMOQ_LOCAL=${moq}"
    "-DMOQ_FFI_DIR=${moq-ffi-prebuilt}"
  ];

  # The statically linked moq-ffi includes Opus. Ship its notice with the plugin.
  postInstall = ''
    install -Dm644 "$src/LICENSE" "$src/LICENSE-OPUS" -t "$out/share/doc/obs-moq"
  '';

  meta = {
    description = "OBS Studio plugin for publishing to and subscribing from MoQ relays";
    homepage = "https://github.com/moq-dev/obs";
    license = lib.licenses.gpl2Plus;
    platforms = [
      "aarch64-linux"
      "x86_64-linux"
    ];
  };
}
