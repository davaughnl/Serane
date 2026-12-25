# The exec tool's JavaScript engine: QuickJS (quickjs-ng), fetched at a pinned release. Only the core
# library is built, without its std/os modules, so scripts have no file system, network or processes:
# they reach the machine only through serane's own tools, with their approvals.
# DOWNLOAD_EXTRACT_TIMESTAMP is only understood from CMake 3.24; older versions read it as part of URL_HASH.
set(SERANE_EXTRACT_TIMESTAMP "")
if(NOT CMAKE_VERSION VERSION_LESS 3.24)
  set(SERANE_EXTRACT_TIMESTAMP DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()
option(SERANE_EXEC "Build the exec tool (embeds QuickJS)" ON)
if(SERANE_EXEC)
  include(FetchContent)
  set(QJS_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(QJS_BUILD_LIBC OFF CACHE BOOL "" FORCE)
  set(QJS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(quickjs
    URL https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.18.0.tar.gz
    URL_HASH SHA256=28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd
    ${SERANE_EXTRACT_TIMESTAMP}
    EXCLUDE_FROM_ALL)  # only what serane links is built (CMake 3.28+; older versions build its tools too)
  FetchContent_MakeAvailable(quickjs)
  target_link_libraries(axcore PRIVATE qjs)
  target_compile_definitions(axcore PRIVATE SERANE_HAS_QUICKJS=1)
endif()
