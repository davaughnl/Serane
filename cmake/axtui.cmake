# The pixel interface uses AXTUI (https://github.com/govijr/TUITron), a C++ library that draws terminal apps with
# the kitty graphics protocol. A checkout next to this repository or at SERANE_AXTUI_DIR is used if there is one;
# otherwise a pinned commit is fetched. Off macOS (its only font backend here is Core Text), or with
# -DSERANE_PIXEL_UI=OFF, serane builds with the text interface alone.
set(SERANE_AXTUI_DIR "${CMAKE_SOURCE_DIR}/../AXTUI" CACHE PATH "AXTUI's source folder")
option(SERANE_PIXEL_UI "Build the pixel interface (needs AXTUI and macOS)" ON)
option(SERANE_FETCH_AXTUI "Fetch AXTUI when SERANE_AXTUI_DIR has no checkout" ON)

if(SERANE_PIXEL_UI AND APPLE AND SERANE_FETCH_AXTUI
   AND NOT EXISTS "${SERANE_AXTUI_DIR}/lib/include/axtui/axtui.hpp")
  include(FetchContent)
  FetchContent_Declare(axtui_src
    URL https://github.com/govijr/TUITron/archive/1d67ba2df050782b764a03c723d4c0208a74b612.tar.gz
    URL_HASH SHA256=9f805f537060b298b8fe723b83dbe1920c14e863490c677cac155f735f192165
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR do-not-add)  # only the sources are needed: its own CMake project isn't added
  FetchContent_MakeAvailable(axtui_src)
  set(SERANE_AXTUI_DIR "${axtui_src_SOURCE_DIR}")
endif()

set(SERANE_HAS_PIXEL_UI OFF)
if(SERANE_PIXEL_UI AND APPLE AND EXISTS "${SERANE_AXTUI_DIR}/lib/include/axtui/axtui.hpp")
  find_package(ZLIB)
  if(ZLIB_FOUND)
    set(SERANE_HAS_PIXEL_UI ON)
  endif()
endif()

if(SERANE_HAS_PIXEL_UI)
  file(GLOB AXTUI_SOURCES CONFIGURE_DEPENDS "${SERANE_AXTUI_DIR}/lib/src/*.cpp")
  # AXTUI also has a portable FreeType/stb backend; on macOS only the Core Text one is built.
  list(FILTER AXTUI_SOURCES EXCLUDE REGEX "/(ft|face_freetype|font_freetype|image_stb)\\.cpp$")
  add_library(axtui STATIC ${AXTUI_SOURCES})
  target_include_directories(axtui SYSTEM PUBLIC "${SERANE_AXTUI_DIR}/lib/include")
  target_link_libraries(axtui PUBLIC ZLIB::ZLIB
    "-framework CoreText" "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
  message(STATUS "serane: pixel interface from ${SERANE_AXTUI_DIR}")
else()
  message(STATUS "serane: text interface only (no AXTUI at ${SERANE_AXTUI_DIR}, or not macOS)")
endif()
