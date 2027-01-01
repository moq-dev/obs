# Refresh defaults inherited from the environment, keeping explicit CMake paths.
function(moq_input name value description)
  get_property(type CACHE ${name} PROPERTY TYPE)
  if(type STREQUAL "PATH" AND DEFINED _default_${name} AND "${${name}}" STREQUAL "${_default_${name}}")
    unset(${name} CACHE)
  endif()
  set(${name} "${value}" CACHE PATH "${description}")
  set(_default_${name} "${value}" CACHE INTERNAL "Last environment default for ${name}")
endfunction()

if(DEFINED ENV{MOQ_LOCAL})
  set(_local "$ENV{MOQ_LOCAL}")
else()
  set(_local "$ENV{OBS_MOQ_LOCAL_PINNED}")
endif()
moq_input(MOQ_LOCAL "${_local}" "Path to the moq repo (builds cpp/moq in-tree)")

# The shell's archive only matches its pinned source. An explicitly supplied
# package still works with a different checkout.
if(DEFINED ENV{MOQ_FFI_DIR})
  set(_ffi "$ENV{MOQ_FFI_DIR}")
elseif(DEFINED ENV{OBS_MOQ_LOCAL_PINNED} AND MOQ_LOCAL STREQUAL "$ENV{OBS_MOQ_LOCAL_PINNED}")
  set(_ffi "$ENV{OBS_MOQ_FFI_DIR_PINNED}")
else()
  set(_ffi "")
endif()
moq_input(MOQ_FFI_DIR "${_ffi}" "Extracted default-feature moq-ffi native package")
