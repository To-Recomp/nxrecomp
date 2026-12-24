# CMake toolchain file: build for Windows (x86_64, MinGW ABI) with Zig's clang, from any host that can run Zig.
#
#   NXRT_ZIG=/path/to/zig cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=tools/windows/zig-toolchain.cmake ...
#
# Read from the environment (or -D...):
#   NXRT_ZIG          the zig executable (required): the full package, not a trimmed one (it must carry the MinGW headers)
#   NXRT_ZIG_TARGET   Zig's target triple (default x86_64-windows-gnu)
# The target is baseline x86-64: no -mcpu=native.
foreach(_v NXRT_ZIG NXRT_ZIG_TARGET)
  if(NOT DEFINED ${_v} OR "${${_v}}" STREQUAL "")
    set(${_v} "$ENV{${_v}}")
  endif()
endforeach()
if(NOT NXRT_ZIG)
  message(FATAL_ERROR "set NXRT_ZIG (environment or -DNXRT_ZIG=) to the zig executable")
endif()
if(NOT NXRT_ZIG_TARGET)
  set(NXRT_ZIG_TARGET x86_64-windows-gnu)
endif()
if(NOT NXRT_ZIG_TARGET MATCHES "windows")
  message(FATAL_ERROR "NXRT_ZIG_TARGET ${NXRT_ZIG_TARGET}: only Windows targets are supported (Linux is built with the system compiler)")
endif()
file(TO_CMAKE_PATH "${NXRT_ZIG}" NXRT_ZIG)

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_RC_COMPILER_WORKS TRUE)   # no resource compiler in Zig's package; nothing here needs one

if(CMAKE_HOST_WIN32)
  set(CMAKE_C_COMPILER "${NXRT_ZIG}")
  set(CMAKE_C_COMPILER_ARG1 "cc")
  set(CMAKE_CXX_COMPILER "${NXRT_ZIG}")
  set(CMAKE_CXX_COMPILER_ARG1 "c++")
  list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_C_COMPILER_ARG1 CMAKE_CXX_COMPILER_ARG1)
else()
  # CMake loses the "cc"/"c++" argument in its compiler tests: two one-line wrapper scripts.
  foreach(_lang cc c++)
    set(_wrapper "${CMAKE_BINARY_DIR}/nxrt-zig/zig-${_lang}")
    file(WRITE "${_wrapper}" "#!/bin/sh\nexec \"${NXRT_ZIG}\" ${_lang} \"$@\"\n")
    file(CHMOD "${_wrapper}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
  endforeach()
  set(CMAKE_C_COMPILER "${CMAKE_BINARY_DIR}/nxrt-zig/zig-cc")
  set(CMAKE_CXX_COMPILER "${CMAKE_BINARY_DIR}/nxrt-zig/zig-c++")
endif()
set(CMAKE_C_FLAGS_INIT "-target ${NXRT_ZIG_TARGET}")
set(CMAKE_CXX_FLAGS_INIT "-target ${NXRT_ZIG_TARGET}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-target ${NXRT_ZIG_TARGET}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-target ${NXRT_ZIG_TARGET}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-target ${NXRT_ZIG_TARGET}")
# `ar qc` appends to an existing archive: remove the old one first, or a rebuild keeps linking the objects of the first build.
set(CMAKE_C_CREATE_STATIC_LIBRARY "\"${CMAKE_COMMAND}\" -E rm -f <TARGET>" "\"${NXRT_ZIG}\" ar qc <TARGET> <OBJECTS>")
set(CMAKE_CXX_CREATE_STATIC_LIBRARY "\"${CMAKE_COMMAND}\" -E rm -f <TARGET>" "\"${NXRT_ZIG}\" ar qc <TARGET> <OBJECTS>")
