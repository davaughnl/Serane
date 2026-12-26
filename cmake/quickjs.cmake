# The exec tool's JavaScript engine: QuickJS (quickjs-ng), fetched at a pinned release. Only the core
# library is built, without its std/os modules, so scripts have no file system, network or processes:
# they reach the machine only through serane's own tools, with their approvals.
option(SERANE_EXEC "Build the exec tool (embeds QuickJS)" ON)
if(SERANE_EXEC)
  # serane_fetch and serane_force come from static.cmake, which is included first.
  serane_force(BOOL OFF QJS_ENABLE_INSTALL QJS_BUILD_LIBC QJS_BUILD_EXAMPLES BUILD_SHARED_LIBS)
  serane_fetch(quickjs
    https://github.com/quickjs-ng/quickjs/archive/refs/tags/v0.18.0.tar.gz
    28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd)
  target_link_libraries(axcore PRIVATE qjs)
  target_compile_definitions(axcore PRIVATE SERANE_HAS_QUICKJS=1)
endif()
