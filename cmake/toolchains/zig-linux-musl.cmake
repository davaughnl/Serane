# Cross-compiles for Linux with Zig's bundled clang, musl and libc++, from macOS or any Linux:
#   cmake -B build-linux -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/zig-linux-musl.cmake \
#         -DSERANE_ZIG_TARGET=aarch64-linux-musl -DSERANE_STATIC=ON
# SERANE_ZIG_TARGET defaults to x86_64-linux-musl. scripts/build-static-linux.sh wraps this.
set(SERANE_ZIG_TARGET "x86_64-linux-musl" CACHE STRING "Zig target triple")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES SERANE_ZIG_TARGET)

set(CMAKE_SYSTEM_NAME Linux)
string(REGEX MATCH "^[^-]+" CMAKE_SYSTEM_PROCESSOR "${SERANE_ZIG_TARGET}")

find_program(SERANE_ZIG zig REQUIRED)

# CMake wants one program per tool, so each zig subcommand gets a small script with the target built in.
set(_zig_bin "${CMAKE_BINARY_DIR}/zig-${SERANE_ZIG_TARGET}")
foreach(tool cc c++ ar ranlib)
  set(command ${tool})
  if(tool MATCHES "^c")
    string(APPEND command " -target ${SERANE_ZIG_TARGET}")
  endif()
  file(WRITE "${_zig_bin}/${tool}" "#!/bin/sh\nexec \"${SERANE_ZIG}\" ${command} \"$@\"\n")
  file(CHMOD "${_zig_bin}/${tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE)
endforeach()

set(CMAKE_C_COMPILER "${_zig_bin}/cc")
set(CMAKE_CXX_COMPILER "${_zig_bin}/c++")
# The plain archiver settings and each language's own, all pointing at the wrappers.
foreach(setting AR RANLIB C_COMPILER_AR CXX_COMPILER_AR C_COMPILER_RANLIB CXX_COMPILER_RANLIB)
  string(REGEX MATCH "[A-Z]+$" tool ${setting})
  string(TOLOWER ${tool} tool)
  set(CMAKE_${setting} "${_zig_bin}/${tool}" CACHE FILEPATH "" FORCE)
endforeach()

# Programs come from the host; libraries, headers and packages only from the target.
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
foreach(kind LIBRARY INCLUDE PACKAGE)
  set(CMAKE_FIND_ROOT_PATH_MODE_${kind} ONLY)
endforeach()
