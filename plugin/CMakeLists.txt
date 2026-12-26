cmake_minimum_required(VERSION 3.28)

# Prohibit in-source builds.
if("${CMAKE_CURRENT_BINARY_DIR}" STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}")
  message(
    FATAL_ERROR
    "In-source builds are not supported. "
    "Specify a build directory via 'cmake -S <SOURCE DIRECTORY> -B <BUILD_DIRECTORY>' instead."
  )
endif()

# Imported OBS targets are shipped as Release-only packages. Map optimized
# configurations to one of those imported configurations when necessary.
# gersemi: off
set(
  CMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO
    RelWithDebInfo
    Release
    MinSizeRel
    None
    ""
)
set(
  CMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL
    MinSizeRel
    Release
    RelWithDebInfo
    None
    ""
)
set(
  CMAKE_MAP_IMPORTED_CONFIG_RELEASE
    Release
    RelWithDebInfo
    MinSizeRel
    None
    ""
)
# gersemi: on

# Find the vendored FFmpeg module and obs-deps helper. The latter is only used
# on macOS and Windows, where OBS and its dependencies are downloaded together.
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/common")

# Keep environment-provided MoQ inputs in the cache while allowing an explicit
# CMake value to override them. This matters when a build tree is reused for a
# different checkout or archive.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/moq-inputs.cmake")

# Validate MoQ archive inputs before any platform checks or dependency
# downloads, so an invalid release invocation fails immediately.
set(MOQ_VERSION "" CACHE STRING "moq-cpp archive version (required without MOQ_LOCAL)")
set(MOQ_ARCHIVE_FILE "" CACHE FILEPATH "Local moq-cpp release archive instead of a download")
set(MOQ_TARGET "" CACHE STRING "moq-cpp archive target triple")
set(MOQ_ARCHIVE "" CACHE STRING "moq-cpp archive format")
if(MOQ_ARCHIVE_FILE)
  if(MOQ_LOCAL)
    message(FATAL_ERROR "MOQ_ARCHIVE_FILE requires an empty MOQ_LOCAL")
  endif()
  if(NOT EXISTS "${MOQ_ARCHIVE_FILE}" OR IS_DIRECTORY "${MOQ_ARCHIVE_FILE}")
    message(FATAL_ERROR "moq-cpp archive not found: ${MOQ_ARCHIVE_FILE}")
  endif()
endif()

set(_moq_local_build FALSE)
if(MOQ_LOCAL AND EXISTS "${MOQ_LOCAL}/cpp/moq/CMakeLists.txt")
  set(_moq_local_build TRUE)
endif()
if(_moq_local_build)
  file(STRINGS "${MOQ_LOCAL}/cpp/moq/VERSION" _moq_link_version LIMIT_COUNT 1)
  if(NOT _moq_link_version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "Unsupported version '${_moq_link_version}' in ${MOQ_LOCAL}/cpp/moq/VERSION")
  endif()
else()
  if(NOT MOQ_VERSION)
    message(FATAL_ERROR "MOQ_VERSION is required when MOQ_LOCAL does not contain cpp/moq")
  endif()
  if(NOT MOQ_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "Unsupported moq-cpp version: ${MOQ_VERSION}")
  endif()
  set(_moq_link_version "${MOQ_VERSION}")
  if(MOQ_ARCHIVE_FILE)
    get_filename_component(_moq_archive_name "${MOQ_ARCHIVE_FILE}" NAME)
    if(NOT _moq_archive_name STREQUAL "moq-cpp-${MOQ_VERSION}-${MOQ_TARGET}.${MOQ_ARCHIVE}")
      message(FATAL_ERROR "moq-cpp archive does not match version, target, and format: ${_moq_archive_name}")
    endif()
  endif()
endif()

# Read plugin metadata from buildspec.json so package metadata and the CMake
# target stay in sync.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/buildspec.json" buildspec)
string(JSON _name GET "${buildspec}" name)
string(JSON _author GET "${buildspec}" author)
string(JSON _bundle_id GET "${buildspec}" platformConfig macos bundleId)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" _version LIMIT_COUNT 1)
if(NOT _version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "Unsupported version '${_version}' in ${CMAKE_CURRENT_SOURCE_DIR}/VERSION (want x.y.z)")
endif()
if(DEFINED PLUGIN_VERSION_OVERRIDE AND NOT PLUGIN_VERSION_OVERRIDE STREQUAL "")
  set(_version "${PLUGIN_VERSION_OVERRIDE}")
endif()
if(NOT _version MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "Unsupported plugin version override '${_version}' (want x.y.z)")
endif()

set(PLUGIN_AUTHOR "${_author}")
set(PLUGIN_VERSION "${_version}")
set(MACOS_BUNDLEID "${_bundle_id}")

string(REPLACE "." ";" _version_canonical "${_version}")
list(GET _version_canonical 0 PLUGIN_VERSION_MAJOR)
list(GET _version_canonical 1 PLUGIN_VERSION_MINOR)
list(GET _version_canonical 2 PLUGIN_VERSION_PATCH)
unset(_version_canonical)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" OFF)
option(ENABLE_QT "Use Qt functionality" OFF)
set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL TRUE)

# The template turns this on for every directory, which puts cpp/obs and cpp/moq
# on the include path. On case-insensitive filesystems their VERSION files then
# answer `#include <version>`. Every plugin include is same-directory quoted.
set(CMAKE_INCLUDE_CURRENT_DIR FALSE)
set(CMAKE_EXPORT_PACKAGE_REGISTRY FALSE)

if(NOT CMAKE_GENERATOR MATCHES "(Xcode|Visual Studio .+)")
  if(NOT CMAKE_BUILD_TYPE)
    set(
      CMAKE_BUILD_TYPE
      "RelWithDebInfo"
      CACHE STRING
      "OBS build type [Release, RelWithDebInfo, Debug, MinSizeRel]"
      FORCE
    )
    set_property(
      CACHE CMAKE_BUILD_TYPE
      PROPERTY STRINGS Release RelWithDebInfo Debug MinSizeRel
    )
  endif()
endif()

# Common language and visibility settings.
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED TRUE)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED TRUE)
set(CMAKE_C_EXTENSIONS FALSE)
set(CMAKE_CXX_EXTENSIONS FALSE)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN TRUE)
if(NOT DEFINED CMAKE_COMPILE_WARNING_AS_ERROR)
  set(CMAKE_COMPILE_WARNING_AS_ERROR ON)
endif()

set(
  _obs_clang_common_options
  -fno-strict-aliasing
  -Wno-trigraphs
  -Wno-missing-field-initializers
  -Wno-missing-prototypes
  -Werror=return-type
  -Wunreachable-code
  -Wquoted-include-in-framework-header
  -Wno-missing-braces
  -Wparentheses
  -Wswitch
  -Wno-unused-function
  -Wno-unused-label
  -Wunused-parameter
  -Wunused-variable
  -Wunused-value
  -Wempty-body
  -Wuninitialized
  -Wno-unknown-pragmas
  -Wfour-char-constants
  -Wconstant-conversion
  -Wno-conversion
  -Wint-conversion
  -Wbool-conversion
  -Wenum-conversion
  -Wnon-literal-null-conversion
  -Wsign-compare
  -Wshorten-64-to-32
  -Wpointer-sign
  -Wnewline-eof
  -Wno-implicit-fallthrough
  -Wdeprecated-declarations
  -Wno-sign-conversion
  -Winfinite-recursion
  -Wcomma
  -Wno-strict-prototypes
  -Wno-semicolon-before-method-body
  -Wformat-security
  -Wvla
  -Wno-error=shorten-64-to-32
)
set(_obs_clang_c_options ${_obs_clang_common_options} -Wno-shadow -Wno-float-conversion)
set(
  _obs_clang_cxx_options
  ${_obs_clang_common_options}
  -Wno-non-virtual-dtor
  -Wno-overloaded-virtual
  -Wno-exit-time-destructors
  -Wno-shadow
  -Winvalid-offsetof
  -Wmove
  -Werror=block-capture-autoreleasing
  -Wrange-loop-analysis
)
if(APPLE)
  if(NOT CMAKE_GENERATOR STREQUAL "Xcode")
    message(FATAL_ERROR "Building OBS Studio on macOS requires the Xcode generator.")
  endif()

  # Keep the OBS minimum SDK check here because macOS dependencies are built
  # for that SDK and cannot be linked by older Xcode installations.
  set(_obs_macos_minimum_sdk 15.0)
  set(_obs_macos_minimum_xcode 16.0)
  execute_process(
    COMMAND xcrun --sdk macosx --show-sdk-platform-version
    OUTPUT_VARIABLE _obs_macos_current_sdk
    RESULT_VARIABLE _obs_macos_sdk_result
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
  if(NOT _obs_macos_sdk_result EQUAL 0)
    message(
      FATAL_ERROR
      "Failed to fetch macOS SDK version. Ensure that the macOS SDK is installed and that xcode-select points at Xcode."
    )
  endif()
  if(_obs_macos_current_sdk VERSION_LESS _obs_macos_minimum_sdk)
    message(
      FATAL_ERROR
      "Your macOS SDK version (${_obs_macos_current_sdk}) is too low. "
      "The macOS ${_obs_macos_minimum_sdk} SDK (Xcode ${_obs_macos_minimum_xcode}) is required to build OBS."
    )
  endif()
  execute_process(
    COMMAND xcrun --find xcodebuild
    OUTPUT_VARIABLE _obs_macos_xcodebuild
    RESULT_VARIABLE _obs_macos_xcode_result
  )
  if(NOT _obs_macos_xcode_result EQUAL 0)
    message(
      FATAL_ERROR
      "Xcode was not found. Ensure that Xcode is installed and that xcode-select points at the Xcode developer directory."
    )
  endif()
  execute_process(COMMAND xcodebuild -version OUTPUT_VARIABLE _obs_xcode_version)
  string(REGEX MATCH "Xcode ([0-9.]+)" _obs_xcode_version_match "${_obs_xcode_version}")
  if(NOT CMAKE_MATCH_1 OR CMAKE_MATCH_1 VERSION_LESS _obs_macos_minimum_xcode)
    message(FATAL_ERROR "Xcode ${_obs_macos_minimum_xcode} or newer is required to build OBS.")
  endif()

  add_compile_options(-fopenmp-simd)
  add_compile_options(
    "$<$<COMPILE_LANG_AND_ID:C,AppleClang>:${_obs_clang_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:CXX,AppleClang>:${_obs_clang_cxx_options}>"
  )
  add_compile_definitions($<$<CONFIG:DEBUG>:DEBUG> $<$<CONFIG:DEBUG>:_DEBUG> SIMDE_ENABLE_OPENMP)
  string(APPEND CMAKE_C_FLAGS_RELEASE " -g")
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " -g")

  # Xcode signing and notarization settings used by the plugin bundle.
  if(NOT CODESIGN_TEAM)
    set(CODESIGN_TEAM "" CACHE STRING "OBS code signing team for macOS" FORCE)
    if(NOT CODESIGN_IDENTITY)
      set(CODESIGN_IDENTITY "-" CACHE STRING "OBS code signing identity for macOS" FORCE)
    endif()
  endif()
  set(CMAKE_XCODE_GENERATE_SCHEME TRUE)
  set(CMAKE_XCODE_GENERATE_TOP_LEVEL_PROJECT_ONLY TRUE)
  set(CMAKE_XCODE_LINK_BUILD_PHASE_MODE KNOWN_LOCATION)
  set(CMAKE_XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  set(CMAKE_XCODE_ATTRIBUTE_CURRENT_PROJECT_VERSION "${PLUGIN_VERSION}")
  set(CMAKE_XCODE_ATTRIBUTE_MARKETING_VERSION "${PLUGIN_VERSION}")
  if(NOT CODESIGN_TEAM)
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_STYLE Manual)
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "${CODESIGN_IDENTITY}")
  elseif(CODESIGN_IDENTITY AND NOT CODESIGN_IDENTITY STREQUAL "-")
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_STYLE Manual)
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "${CODESIGN_IDENTITY}")
    set(CMAKE_XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${CODESIGN_TEAM}")
  else()
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic)
    set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "Apple Development")
    set(CMAKE_XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${CODESIGN_TEAM}")
  endif()
  set(CMAKE_XCODE_ATTRIBUTE_OTHER_CODE_SIGN_FLAGS[variant=Release] "--timestamp")
  set(CMAKE_XCODE_ATTRIBUTE_OTHER_CODE_SIGN_FLAGS[variant=RelWithDebInfo] "--timestamp")
  set(CMAKE_XCODE_ATTRIBUTE_OTHER_CODE_SIGN_FLAGS[variant=MinSizeRel] "--timestamp")
  set(CMAKE_XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME[variant=Release] YES)
  set(CMAKE_XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME[variant=RelWithDebInfo] YES)
  set(CMAKE_XCODE_ATTRIBUTE_ENABLE_HARDENED_RUNTIME[variant=MinSizeRel] YES)
  set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_INJECT_BASE_ENTITLEMENTS[variant=Release] NO)
  set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_INJECT_BASE_ENTITLEMENTS[variant=RelWithDebInfo] NO)
  set(CMAKE_XCODE_ATTRIBUTE_CODE_SIGN_INJECT_BASE_ENTITLEMENTS[variant=MinSizeRel] NO)
  set(CMAKE_XCODE_ATTRIBUTE_DEAD_CODE_STRIPPING YES)
  set(CMAKE_SKIP_RPATH TRUE)
  set(CMAKE_MACOSX_RPATH TRUE)
  set(CMAKE_BUILD_WITH_INSTALL_RPATH FALSE)
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH FALSE)
  set(CMAKE_INSTALL_RPATH "@executable_path/../Frameworks")
elseif(WIN32)
  set(CMAKE_C_EXTENSIONS FALSE)
  set(CMAKE_CXX_EXTENSIONS FALSE)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT ProgramDatabase)

  if(CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION VERSION_LESS 10.0.20348)
    message(
      FATAL_ERROR
      "OBS requires Windows 10 SDK version 10.0.20348.0 or more recent. "
      "Please download and install the most recent Windows platform SDK."
    )
  endif()

  set(_obs_msvc_c_options /MP /Zc:__cplusplus /Zc:preprocessor)
  set(_obs_msvc_cpp_options /MP /Zc:__cplusplus /Zc:preprocessor)
  add_compile_options(
    /W3
    /utf-8
    /Brepro
    /permissive-
    "$<$<COMPILE_LANG_AND_ID:C,MSVC>:${_obs_msvc_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:CXX,MSVC>:${_obs_msvc_cpp_options}>"
    "$<$<COMPILE_LANG_AND_ID:C,Clang>:${_obs_clang_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:${_obs_clang_cxx_options}>"
    $<$<NOT:$<CONFIG:Debug>>:/Gy>
    $<$<NOT:$<CONFIG:Debug>>:/GL>
    $<$<NOT:$<CONFIG:Debug>>:/Oi>
  )
  add_compile_definitions(
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
    _CRT_NONSTDC_NO_WARNINGS
    $<$<CONFIG:DEBUG>:DEBUG>
    $<$<CONFIG:DEBUG>:_DEBUG>
  )
  add_link_options(
    $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
    $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
    $<$<NOT:$<CONFIG:Debug>>:/LTCG>
    $<$<NOT:$<CONFIG:Debug>>:/INCREMENTAL:NO>
    /DEBUG
    /Brepro
  )
  if(CMAKE_COMPILE_WARNING_AS_ERROR)
    add_link_options(/WX)
  endif()
else()
  set(CMAKE_CXX_EXTENSIONS FALSE)
  set(
    _obs_gcc_c_options
    -fno-strict-aliasing
    -fopenmp-simd
    -Wdeprecated-declarations
    -Wempty-body
    -Wenum-conversion
    -Werror=return-type
    -Wextra
    -Wformat
    -Wformat-security
    -Wno-conversion
    -Wno-float-conversion
    -Wno-implicit-fallthrough
    -Wno-missing-braces
    -Wno-missing-field-initializers
    -Wno-shadow
    -Wno-sign-conversion
    -Wno-trigraphs
    -Wno-unknown-pragmas
    -Wno-unused-function
    -Wno-unused-label
    -Wparentheses
    -Wuninitialized
    -Wunreachable-code
    -Wunused-parameter
    -Wunused-value
    -Wunused-variable
    -Wvla
  )
  add_compile_options(
    -fopenmp-simd
    "$<$<COMPILE_LANG_AND_ID:C,GNU>:${_obs_gcc_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:C,GNU>:-Wint-conversion;-Wno-missing-prototypes;-Wno-strict-prototypes;-Wpointer-sign>"
    "$<$<COMPILE_LANG_AND_ID:CXX,GNU>:${_obs_gcc_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:CXX,GNU>:-Winvalid-offsetof;-Wno-overloaded-virtual>"
    "$<$<COMPILE_LANG_AND_ID:C,Clang>:${_obs_clang_c_options}>"
    "$<$<COMPILE_LANG_AND_ID:CXX,Clang>:${_obs_clang_cxx_options}>"
  )
  if(CMAKE_CXX_COMPILER_ID STREQUAL GNU)
    if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 12.1.0)
      add_compile_options(-Wno-error=maybe-uninitialized)
    endif()
    if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 12.0.0)
      add_compile_options(-Winfinite-recursion -Wno-stringop-overflow)
    endif()
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL aarch64)
      add_compile_options(-Wno-error=type-limits)
    endif()
  endif()
  add_compile_definitions($<$<CONFIG:DEBUG>:DEBUG> $<$<CONFIG:DEBUG>:_DEBUG> SIMDE_ENABLE_OPENMP)
endif()

# Download and install the macOS or Windows OBS dependency bundle before
# package discovery. Linux builds use the OBS and FFmpeg packages in the shell.
if(APPLE OR WIN32)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/buildspec_common.cmake")
  set(dependencies_dir "${CMAKE_CURRENT_SOURCE_DIR}/.deps")
  set(prebuilt_destination "obs-deps-VERSION-ARCH")
  set(qt6_destination "obs-deps-qt6-VERSION-ARCH")
  set(obs-studio_destination "obs-studio-VERSION")
  if(APPLE)
    set(arch arm64)
    set(platform macos)
    set(prebuilt_filename "macos-deps-VERSION-ARCH_REVISION.tar.xz")
    set(qt6_filename "macos-deps-qt6-VERSION-ARCH-REVISION.tar.xz")
    set(obs-studio_filename "VERSION.tar.gz")
    set(
      obs-studio_targets
      Frameworks/libobs.framework/Resources/cmake/libobsTargets
      lib/cmake/obs-frontend-api/obs-frontend-apiTargets
    )
  else()
    set(arch "${CMAKE_VS_PLATFORM_NAME}")
    set(platform "windows-${arch}")
    set(prebuilt_filename "windows-deps-VERSION-ARCH-REVISION.zip")
    set(qt6_filename "windows-deps-qt6-VERSION-ARCH-REVISION.zip")
    set(obs-studio_filename "VERSION.zip")
    set(obs-studio_targets cmake/w32-pthreadsTargets cmake/libobsTargets cmake/obs-frontend-apiTargets)
  endif()
  set(dependencies_list prebuilt qt6 obs-studio)
  _check_dependencies()
  if(APPLE)
    execute_process(
      COMMAND xattr -r -d com.apple.quarantine "${dependencies_dir}"
      RESULT_VARIABLE _xattr_result
    )
    list(APPEND CMAKE_FRAMEWORK_PATH "${dependencies_dir}/Frameworks")
    set(CMAKE_FRAMEWORK_PATH ${CMAKE_FRAMEWORK_PATH})
  endif()
endif()

if(WIN32 AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  cmake_path(SET ALLUSERSPROFILE_PATH $ENV{ALLUSERSPROFILE})
  set(
    CMAKE_INSTALL_PREFIX
    "${ALLUSERSPROFILE_PATH}/obs-studio/plugins"
    CACHE STRING
    "Default plugin installation directory"
    FORCE
  )
elseif(APPLE AND CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(
    CMAKE_INSTALL_PREFIX
    "$ENV{HOME}/Library/Application Support/obs-studio/plugins"
    CACHE STRING
    "Default plugin installation directory"
    FORCE
  )
endif()
if(NOT WIN32 AND NOT APPLE)
  include(GNUInstallDirs)
  if(CMAKE_INSTALL_LIBDIR MATCHES "(CMAKE_SYSTEM_PROCESSOR)")
    string(REPLACE "CMAKE_SYSTEM_PROCESSOR" "${CMAKE_SYSTEM_PROCESSOR}" CMAKE_INSTALL_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
  endif()
endif()

# Build the plugin and locate its platform dependencies.
add_library(obs-moq MODULE)
find_package(libobs REQUIRED)
target_link_libraries(obs-moq PRIVATE OBS::libobs)

# FFmpeg is provided by obs-deps on macOS and Windows. Linux uses the system
# packages from the OBS development shell.
if(WIN32 OR APPLE)
  find_package(FFmpeg 5.1 REQUIRED COMPONENTS avcodec avutil swscale swresample)
  target_link_libraries(obs-moq PRIVATE FFmpeg::avcodec FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample)
else()
  include(FindPkgConfig)
  pkg_check_modules(FFMPEG REQUIRED libavcodec>=59.37 libavutil>=57.28 libswscale>=6.7 libswresample>=4.7)
  target_include_directories(obs-moq PRIVATE ${FFMPEG_INCLUDE_DIRS})
  target_link_directories(obs-moq PRIVATE ${FFMPEG_LIBRARY_DIRS})
  target_link_libraries(obs-moq PRIVATE ${FFMPEG_LIBRARIES})
endif()

# The obs-deps Qt6 build references the AGL framework transitively via
# WrapOpenGL, but recent macOS SDKs ship no linkable AGL binary. Generate a stub
# whose install name points at the real framework so the link succeeds while
# dyld resolves AGL at load time.
if(
  (ENABLE_QT OR ENABLE_FRONTEND_API)
  AND APPLE
  AND NOT EXISTS "${CMAKE_OSX_SYSROOT}/System/Library/Frameworks/AGL.framework/Versions/A/AGL"
)
  set(_agl_stub_dir "${CMAKE_BINARY_DIR}/agl-stub")
  set(_agl_stub_lib "${_agl_stub_dir}/AGL.framework/AGL")
  if(NOT EXISTS "${_agl_stub_lib}")
    file(MAKE_DIRECTORY "${_agl_stub_dir}/AGL.framework")
    set(_agl_arch_flags "")
    foreach(_arch IN LISTS CMAKE_OSX_ARCHITECTURES)
      list(APPEND _agl_arch_flags "-arch" "${_arch}")
    endforeach()
    execute_process(
      COMMAND
        xcrun clang -dynamiclib ${_agl_arch_flags} -install_name /System/Library/Frameworks/AGL.framework/Versions/A/AGL
        -o "${_agl_stub_lib}" -x c /dev/null
      RESULT_VARIABLE _agl_stub_result
    )
    if(NOT _agl_stub_result EQUAL 0)
      message(WARNING "Failed to build AGL stub (${_agl_stub_result}); Qt link may fail")
    endif()
  endif()
  target_link_options(obs-moq PRIVATE "-F${_agl_stub_dir}")
endif()

if(_moq_local_build)
  add_subdirectory("${MOQ_LOCAL}/cpp/moq" moq-cpp)
else()
  include(FetchContent)
  if(MOQ_ARCHIVE_FILE)
    file(SHA256 "${MOQ_ARCHIVE_FILE}" _moq_archive_hash)
    set(_moq_archive "${MOQ_ARCHIVE_FILE}")
    set(_moq_archive_options URL_HASH "SHA256=${_moq_archive_hash}")
  else()
    set(
      _moq_archive
      "https://github.com/moq-dev/moq/releases/download/cpp-v${_moq_link_version}/moq-cpp-${_moq_link_version}-${MOQ_TARGET}.${MOQ_ARCHIVE}"
    )
  endif()
  FetchContent_Declare(moq-cpp URL "${_moq_archive}" ${_moq_archive_options})
  FetchContent_MakeAvailable(moq-cpp)
  find_package(moq-cpp REQUIRED PATHS ${moq-cpp_SOURCE_DIR} NO_DEFAULT_PATH)
endif()
target_link_libraries(obs-moq PRIVATE moq::cpp)

if(ENABLE_FRONTEND_API)
  find_package(obs-frontend-api REQUIRED)
  target_link_libraries(obs-moq PRIVATE OBS::obs-frontend-api)
  target_compile_definitions(obs-moq PRIVATE MOQ_FRONTEND_API)
endif()

if(ENABLE_QT)
  find_package(Qt6 COMPONENTS Widgets Core)
  target_link_libraries(obs-moq PRIVATE Qt6::Core Qt6::Widgets)
  target_compile_options(
    obs-moq
    PRIVATE $<$<C_COMPILER_ID:Clang,AppleClang>:-Wno-quoted-include-in-framework-header -Wno-comma>
  )
  set_target_properties(
    obs-moq
    PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON
  )
endif()

target_sources(
  obs-moq
  PRIVATE
    src/obs-moq.cpp
    src/moq-audio-encoder.cpp
    src/moq-audio-encoder.h
    src/moq-implementation.h
    src/moq-worker.h
    src/moq-output.h
    src/moq-service.h
    src/moq-output.cpp
    src/moq-service.cpp
    src/moq-settings.cpp
    src/moq-settings.h
    src/moq-source.cpp
    src/moq-source.h
)
target_compile_definitions(obs-moq PRIVATE PLUGIN_VERSION_STRING="${PLUGIN_VERSION}")

if(ENABLE_FRONTEND_API AND ENABLE_QT)
  target_sources(obs-moq PRIVATE src/moq-dock.cpp src/moq-dock.h src/moq-advanced-dialog.cpp src/moq-advanced-dialog.h)
  target_compile_definitions(obs-moq PRIVATE MOQ_FRONTEND_ENABLED MOQ_VERSION_STRING="${_moq_link_version}")
endif()

string(TIMESTAMP CURRENT_YEAR "%Y")
if(APPLE)
  set_target_properties(
    obs-moq
    PROPERTIES
      BUNDLE TRUE
      BUNDLE_EXTENSION plugin
      XCODE_ATTRIBUTE_PRODUCT_NAME obs-moq
      XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${MACOS_BUNDLEID}"
      XCODE_ATTRIBUTE_CURRENT_PROJECT_VERSION "${PLUGIN_VERSION}"
      XCODE_ATTRIBUTE_MARKETING_VERSION "${PLUGIN_VERSION}"
      XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE YES
      XCODE_ATTRIBUTE_INFOPLIST_FILE ""
      XCODE_ATTRIBUTE_INFOPLIST_KEY_CFBundleDisplayName obs-moq
      XCODE_ATTRIBUTE_INFOPLIST_KEY_NSHumanReadableCopyright "(c) ${CURRENT_YEAR} ${PLUGIN_AUTHOR}"
      XCODE_ATTRIBUTE_INSTALL_PATH "$(USER_LIBRARY_DIR)/Application Support/obs-studio/plugins"
      XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "@executable_path/../Frameworks"
  )
  install(TARGETS obs-moq LIBRARY DESTINATION .)
  add_custom_command(
    TARGET obs-moq
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>"
    COMMAND
      "${CMAKE_COMMAND}" -E copy_directory "$<TARGET_BUNDLE_DIR:obs-moq>"
      "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>/$<TARGET_BUNDLE_DIR_NAME:obs-moq>"
    COMMENT "Copy obs-moq to rundir"
    VERBATIM
  )
elseif(WIN32)
  set_target_properties(obs-moq PROPERTIES VERSION 0 SOVERSION ${PLUGIN_VERSION})
  install(TARGETS obs-moq RUNTIME DESTINATION obs-moq/bin/64bit LIBRARY DESTINATION obs-moq/bin/64bit)
  install(
    FILES "$<TARGET_PDB_FILE:obs-moq>"
    CONFIGURATIONS RelWithDebInfo Debug Release
    DESTINATION obs-moq/bin/64bit
    OPTIONAL
  )
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows/resources/resource.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_PROJECT_NAME}.rc"
  )
  target_sources(obs-moq PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_PROJECT_NAME}.rc")
  add_custom_command(
    TARGET obs-moq
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>"
    COMMAND
      "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:obs-moq>"
      "$<$<CONFIG:Debug,RelWithDebInfo,Release>:$<TARGET_PDB_FILE:obs-moq>>"
      "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>"
    COMMENT "Copy obs-moq to rundir"
    VERBATIM
  )
else()
  set_target_properties(
    obs-moq
    PROPERTIES VERSION ${PLUGIN_VERSION} SOVERSION ${PLUGIN_VERSION_MAJOR} PREFIX ""
  )
  install(
    TARGETS obs-moq
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/obs-plugins
  )
  add_custom_command(
    TARGET obs-moq
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>"
    COMMAND
      "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:obs-moq>" "${CMAKE_CURRENT_BINARY_DIR}/rundir/$<CONFIG>"
    COMMENT "Copy obs-moq to rundir"
    VERBATIM
  )
endif()
