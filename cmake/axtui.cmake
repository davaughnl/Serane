# The pixel interface uses AXTUI, a C++ library that draws terminal apps with
# the kitty graphics protocol. It is vendored in third_party/axtui; SERANE_AXTUI_DIR can point at
# another checkout instead, or SERANE_AXTUI_URL can fetch an archive when set. On macOS it uses Core Text/ImageIO; on Linux the portable
# FreeType/HarfBuzz/Fontconfig + stb backend, when those libraries are present.
# SERANE_PIXEL_UI: AUTO (default; build it when the platform deps are there, text interface otherwise),
# ON (require it; configure fails without the deps), OFF (text interface alone).
# DOWNLOAD_EXTRACT_TIMESTAMP is only understood from CMake 3.24; older versions read it as part of URL_HASH.
set(SERANE_EXTRACT_TIMESTAMP "")
if(NOT CMAKE_VERSION VERSION_LESS 3.24)
  set(SERANE_EXTRACT_TIMESTAMP DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()
set(SERANE_AXTUI_DIR "${CMAKE_SOURCE_DIR}/third_party/axtui" CACHE PATH "AXTUI's source folder (vendored by default)")
set(SERANE_PIXEL_UI "AUTO" CACHE STRING "Pixel interface: AUTO, ON or OFF")
set_property(CACHE SERANE_PIXEL_UI PROPERTY STRINGS AUTO ON OFF)
option(SERANE_FETCH_AXTUI "Fetch AXTUI from SERANE_AXTUI_URL when SERANE_AXTUI_DIR has no checkout" ON)
set(SERANE_AXTUI_URL "" CACHE STRING "URL of an AXTUI source archive to fetch when no checkout is present")
set(SERANE_AXTUI_SHA256 "" CACHE STRING "Expected SHA256 of the SERANE_AXTUI_URL archive (optional)")
string(TOUPPER "${SERANE_PIXEL_UI}" SERANE_PIXEL_UI_MODE)
if(NOT SERANE_PIXEL_UI_MODE MATCHES "^(AUTO|ON|OFF|TRUE|FALSE|YES|NO|1|0)$")
  message(FATAL_ERROR "SERANE_PIXEL_UI must be AUTO, ON or OFF (got '${SERANE_PIXEL_UI}')")
endif()
if(SERANE_PIXEL_UI_MODE MATCHES "^(TRUE|YES|1)$")
  set(SERANE_PIXEL_UI_MODE ON)
elseif(SERANE_PIXEL_UI_MODE MATCHES "^(FALSE|NO|0)$")
  set(SERANE_PIXEL_UI_MODE OFF)
endif()

set(SERANE_PIXEL_PLATFORM OFF)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(SERANE_PIXEL_PLATFORM ON)
endif()

if(NOT SERANE_PIXEL_UI_MODE STREQUAL "OFF" AND SERANE_PIXEL_PLATFORM AND SERANE_FETCH_AXTUI
   AND SERANE_AXTUI_URL
   AND NOT EXISTS "${SERANE_AXTUI_DIR}/lib/include/axtui/axtui.hpp")
  include(FetchContent)
  if(SERANE_AXTUI_SHA256)
    FetchContent_Declare(axtui_src
      URL "${SERANE_AXTUI_URL}"
      URL_HASH "SHA256=${SERANE_AXTUI_SHA256}"
      ${SERANE_EXTRACT_TIMESTAMP}
      SOURCE_SUBDIR do-not-add)  # only the sources are needed: its own CMake project isn't added
  else()
    FetchContent_Declare(axtui_src
      URL "${SERANE_AXTUI_URL}"
      ${SERANE_EXTRACT_TIMESTAMP}
      SOURCE_SUBDIR do-not-add)
  endif()
  FetchContent_MakeAvailable(axtui_src)
  set(SERANE_AXTUI_DIR "${axtui_src_SOURCE_DIR}")
endif()

set(SERANE_HAS_PIXEL_UI OFF)
set(SERANE_PIXEL_MISSING "")
if(NOT SERANE_PIXEL_UI_MODE STREQUAL "OFF" AND SERANE_PIXEL_PLATFORM
   AND EXISTS "${SERANE_AXTUI_DIR}/lib/include/axtui/axtui.hpp")
  find_package(ZLIB)
  if(NOT ZLIB_FOUND)
    set(SERANE_PIXEL_MISSING " zlib")
  elseif(APPLE)
    set(SERANE_HAS_PIXEL_UI ON)
  else()
    # Linux portable backend: FreeType for glyphs, HarfBuzz for shaping, Fontconfig for font
    # lookup, stb_image for decoding. System libraries; stb is one pinned public-domain header.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(SERANE_FREETYPE QUIET IMPORTED_TARGET freetype2)
      pkg_check_modules(SERANE_HARFBUZZ QUIET IMPORTED_TARGET harfbuzz)
      pkg_check_modules(SERANE_FONTCONFIG QUIET IMPORTED_TARGET fontconfig)
    endif()
    foreach(dep FREETYPE HARFBUZZ FONTCONFIG)
      if(NOT SERANE_${dep}_FOUND)
        string(TOLOWER "${dep}" dep_name)
        string(APPEND SERANE_PIXEL_MISSING " ${dep_name}")
      endif()
    endforeach()
    if(NOT SERANE_PIXEL_MISSING)
      set(SERANE_STB_DIR "${CMAKE_BINARY_DIR}/_deps/stb")
      if(NOT EXISTS "${SERANE_STB_DIR}/stb_image.h")
        file(DOWNLOAD
          https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_image.h
          "${SERANE_STB_DIR}/stb_image.h"
          EXPECTED_HASH SHA256=dfc2aadda6295f67f677587773f25e5bf8c8ad427ed0db7c518525c91e72e020
          STATUS SERANE_STB_STATUS)
        list(GET SERANE_STB_STATUS 0 SERANE_STB_CODE)
        if(NOT SERANE_STB_CODE EQUAL 0)
          set(SERANE_PIXEL_MISSING " stb_image.h (download failed)")
          file(REMOVE "${SERANE_STB_DIR}/stb_image.h")
        endif()
      endif()
    endif()
    if(NOT SERANE_PIXEL_MISSING)
      set(SERANE_HAS_PIXEL_UI ON)
    endif()
  endif()
elseif(NOT SERANE_PIXEL_UI_MODE STREQUAL "OFF")
  set(SERANE_PIXEL_MISSING " AXTUI checkout or a supported platform (macOS/Linux)")
endif()

if(NOT SERANE_HAS_PIXEL_UI AND SERANE_PIXEL_UI_MODE STREQUAL "ON")
  message(FATAL_ERROR "SERANE_PIXEL_UI=ON but the pixel interface cannot be built: missing${SERANE_PIXEL_MISSING}. "
    "On Linux install libfreetype-dev libharfbuzz-dev libfontconfig1-dev zlib1g-dev, or use AUTO/OFF.")
endif()

if(SERANE_HAS_PIXEL_UI)
  file(GLOB AXTUI_SOURCES CONFIGURE_DEPENDS "${SERANE_AXTUI_DIR}/lib/src/*.cpp")
  if(APPLE)
    # On macOS only the Core Text/ImageIO backend is built.
    list(FILTER AXTUI_SOURCES EXCLUDE REGEX "/(ft|face_freetype|font_freetype|image_stb)\\.cpp$")
  else()
    # On Linux only the portable FreeType/stb backend is built.
    list(FILTER AXTUI_SOURCES EXCLUDE REGEX "/(face_coretext|font_coretext|image_apple)\\.cpp$")
  endif()
  add_library(axtui STATIC ${AXTUI_SOURCES})
  target_include_directories(axtui SYSTEM PUBLIC "${SERANE_AXTUI_DIR}/lib/include")
  if(APPLE)
    target_link_libraries(axtui PUBLIC ZLIB::ZLIB
      "-framework CoreText" "-framework ImageIO" "-framework CoreGraphics" "-framework CoreFoundation")
  else()
    target_include_directories(axtui SYSTEM PRIVATE "${SERANE_STB_DIR}")
    target_link_libraries(axtui PUBLIC ZLIB::ZLIB
      PkgConfig::SERANE_FREETYPE PkgConfig::SERANE_HARFBUZZ PkgConfig::SERANE_FONTCONFIG)
  endif()
  message(STATUS "serane: pixel interface from ${SERANE_AXTUI_DIR}")
else()
  message(STATUS "serane: text interface only (pixel UI ${SERANE_PIXEL_UI_MODE}; missing:${SERANE_PIXEL_MISSING})")
endif()
