# [XS] Drop unused libswresample, Qt AUTOUIC/AUTORCC, and dead C++ headers in plugin/

## Goal

`obs-moq` no longer discovers or links unused `libswresample`, disables unused Qt `AUTOUIC`/`AUTORCC` CMake processing, and removes unused `<iostream>` and `libobs` utility headers parsed on every translation unit.

## Plan

- **Remove unused `libswresample` (`plugin/CMakeLists.txt`, `plugin/sh/compile.sh`).**
  - Drop `swresample` / `FFmpeg::swresample` / `libswresample>=4.7` from `plugin/CMakeLists.txt` (`find_package(FFmpeg ...)`, `pkg_check_modules(FFMPEG ...)`, `target_link_libraries`) and `plugin/sh/compile.sh` (`pkg-config` checks and `--cflags`). Zero `#include <libswresample/...>` or `swr_*` calls exist anywhere in `plugin/` (`plugin/sh/unit.sh` already omits it).
- **Drop dead Qt target properties (`plugin/CMakeLists.txt`).**
  - Remove `AUTOUIC ON` and `AUTORCC ON` from `set_target_properties(obs-moq ...)` (zero `.ui` or `.qrc` files exist in `plugin/`; keep `AUTOMOC ON` for `Q_OBJECT`).
- **Delete dead C++ headers (`plugin/src/logger.h`, `plugin/src/moq-source.cpp`).**
  - Delete `#include <iostream>` from `plugin/src/logger.h` (included by every `plugin/src/*.cpp` TU despite zero stream usage; avoids parsing ~20–40k lines of standard-library headers per TU and removes injected `std::ios_base::Init` static constructors).
  - Delete unused `#include <util/threading.h>`, `<util/platform.h>`, `<util/darray.h>`, and `<util/dstr.h>` from `plugin/src/moq-source.cpp` (only `<obs-module.h>` and `<util/util_uint64.h>` are used).
- **Validation.**
  - Run `just ci`, `just plugin test` (TSan), and `nix develop .#obs --command just plugin ci`; verify `ldd` / `readelf -d` on `obs-moq.so` no longer lists `libswresample`.

Public API: none. Wire: none.

## Related

- [Replace OBS source FFmpeg video decoding with moq-video](/quest/m1/obs-moq-video/source.md) - removes remaining FFmpeg linkage (`avcodec`, `avutil`, `swscale`)
- [Collapse vendored obs-plugintemplate CMake boilerplate and update buildspec metadata](/quest/m1/simplify/cmake-collapse.md) - also simplifies `plugin/CMakeLists.txt`
