# Cross-compiles for Linux with Zig's bundled clang, musl and libc++, from macOS or any Linux:
#   cmake -B build-linux -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/zig-linux-musl.cmake \
#         -DPIKACHU_ZIG_TARGET=aarch64-linux-musl -DPIKACHU_STATIC=ON
# PIKACHU_ZIG_TARGET defaults to x86_64-linux-musl. scripts/build-static-linux.sh wraps this.
set(PIKACHU_ZIG_TARGET "x86_64-linux-musl" CACHE STRING "Zig target triple")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES PIKACHU_ZIG_TARGET)

set(CMAKE_SYSTEM_NAME Linux)
string(REGEX MATCH "^[^-]+" CMAKE_SYSTEM_PROCESSOR "${PIKACHU_ZIG_TARGET}")

find_program(PIKACHU_ZIG zig REQUIRED)

# CMake wants one program per tool, so each zig subcommand gets a small script with the target built in.
set(_zig_bin "${CMAKE_BINARY_DIR}/zig-${PIKACHU_ZIG_TARGET}")
foreach(tool cc c++ ar ranlib)
  set(_target_flag "")
  if(tool STREQUAL "cc" OR tool STREQUAL "c++")
    set(_target_flag "-target ${PIKACHU_ZIG_TARGET} ")
  endif()
  file(WRITE "${_zig_bin}/${tool}" "#!/bin/sh\nexec \"${PIKACHU_ZIG}\" ${tool} ${_target_flag}\"$@\"\n")
  file(CHMOD "${_zig_bin}/${tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE)
endforeach()

set(CMAKE_C_COMPILER "${_zig_bin}/cc")
set(CMAKE_CXX_COMPILER "${_zig_bin}/c++")
set(CMAKE_AR "${_zig_bin}/ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_zig_bin}/ranlib" CACHE FILEPATH "" FORCE)
foreach(lang C CXX)
  set(CMAKE_${lang}_COMPILER_AR "${_zig_bin}/ar" CACHE FILEPATH "" FORCE)
  set(CMAKE_${lang}_COMPILER_RANLIB "${_zig_bin}/ranlib" CACHE FILEPATH "" FORCE)
endforeach()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
