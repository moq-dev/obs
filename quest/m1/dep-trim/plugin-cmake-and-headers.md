# [XS] Drop unused Qt AUTOUIC/AUTORCC and dead C++ headers in plugin/

## Goal

`obs-moq` disables unused Qt `AUTOUIC`/`AUTORCC` CMake processing and removes unused `<iostream>` and `libobs` utility headers parsed on every translation unit.

## Plan

- **Drop dead Qt target properties (`plugin/CMakeLists.txt`).**
  - Remove `AUTOUIC ON` and `AUTORCC ON` from `set_target_properties(obs-moq ...)` (zero `.ui` or `.qrc` files exist in `plugin/`; keep `AUTOMOC ON` for `Q_OBJECT`).
- **Delete dead C++ headers (`plugin/src/logger.h`, `plugin/src/moq-source.cpp`).**
  - Delete `#include <iostream>` from `plugin/src/logger.h` (included by every `plugin/src/*.cpp` TU despite zero stream usage; avoids parsing ~20–40k lines of standard-library headers per TU and removes injected `std::ios_base::Init` static constructors).
  - Delete unused `#include <util/threading.h>`, `<util/platform.h>`, `<util/darray.h>`, and `<util/dstr.h>` from `plugin/src/moq-source.cpp` (only `<obs-module.h>` and `<util/util_uint64.h>` are used).
- **Validation.**
  - Run `just ci`, `just plugin test` (TSan), and `nix develop .#obs --command just plugin ci`.

Public API: none. Wire: none.
