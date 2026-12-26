# Refresh defaults inherited from the environment, keeping explicit CMake paths.
function(moq_input name value description)
  get_property(type CACHE ${name} PROPERTY TYPE)
  if(type STREQUAL "PATH" AND DEFINED _default_${name} AND "${${name}}" STREQUAL "${_default_${name}}")
    unset(${name} CACHE)
  endif()
  set(${name} "${value}" CACHE PATH "${description}")
  set(_default_${name} "${value}" CACHE INTERNAL "Last environment default for ${name}")
endfunction()

moq_input(MOQ_LOCAL "$ENV{MOQ_LOCAL}" "Path to the moq repo (builds cpp/moq in-tree)")
# The shell's archive only matches its pinned source. An explicitly supplied
# package still works with a different checkout.
set(_ffi "$ENV{MOQ_FFI_DIR}")
if(
  DEFINED ENV{MOQ_LOCAL_PINNED}
  AND NOT MOQ_LOCAL STREQUAL "$ENV{MOQ_LOCAL_PINNED}"
  AND _ffi STREQUAL "$ENV{MOQ_FFI_DIR_PINNED}"
)
  set(_ffi "")
endif()
moq_input(MOQ_FFI_DIR "${_ffi}" "Extracted default-feature moq-ffi native package")
