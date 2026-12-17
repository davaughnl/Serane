# The pixel interface uses AXTUI , a C++ library that draws terminal
# apps with the kitty graphics protocol. It's found next to this repository, or at PIKACHU_AXTUI_DIR. Without it,
# or off macOS (its only font backend is Core Text), pikachu builds with the text interface alone.
set(PIKACHU_AXTUI_DIR "${CMAKE_SOURCE_DIR}/../AXTUI" CACHE PATH "AXTUI's source folder")
option(PIKACHU_PIXEL_UI "Build the pixel interface (needs AXTUI and macOS)" ON)

set(PIKACHU_HAS_PIXEL_UI OFF)
if(PIKACHU_PIXEL_UI AND APPLE AND EXISTS "${PIKACHU_AXTUI_DIR}/lib/include/axtui/axtui.hpp")
  find_package(ZLIB)
  if(ZLIB_FOUND)
    set(PIKACHU_HAS_PIXEL_UI ON)
  endif()
endif()

if(PIKACHU_HAS_PIXEL_UI)
  file(GLOB AXTUI_SOURCES CONFIGURE_DEPENDS "${PIKACHU_AXTUI_DIR}/lib/src/*.cpp")
  # AXTUI also has a portable FreeType/stb backend; on macOS only the Core Text one is built.
  list(FILTER AXTUI_SOURCES EXCLUDE REGEX "/(ft|face_freetype|font_freetype|image_stb)\\.cpp$")
  add_library(axtui STATIC ${AXTUI_SOURCES})
  target_include_directories(axtui SYSTEM PUBLIC "${PIKACHU_AXTUI_DIR}/lib/include")
  target_link_libraries(axtui PUBLIC ZLIB::ZLIB
    "-framework CoreText" "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
  message(STATUS "pikachu: pixel interface from ${PIKACHU_AXTUI_DIR}")
else()
  message(STATUS "pikachu: text interface only (no AXTUI at ${PIKACHU_AXTUI_DIR}, or not macOS)")
endif()
