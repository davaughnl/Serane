# A self-contained executable: -DSERANE_STATIC=ON builds libcurl and mbedTLS from pinned sources and links
# everything statically, so the binary runs on any Linux (a bare container included) with nothing installed.
# Meant for musl targets, such as the Zig toolchain in cmake/toolchains/zig-linux-musl.cmake; glibc can't link
# getaddrinfo statically. Without it, the system's libcurl is used.
# DOWNLOAD_EXTRACT_TIMESTAMP is only understood from CMake 3.24; older versions read it as part of URL_HASH.
set(SERANE_EXTRACT_TIMESTAMP "")
if(NOT CMAKE_VERSION VERSION_LESS 3.24)
  set(SERANE_EXTRACT_TIMESTAMP DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()
option(SERANE_STATIC "Link statically, with libcurl and mbedTLS built from source" OFF)

include(FetchContent)

# Fetches a pinned release and adds what is linked from it to the build (also used by quickjs.cmake).
# Macros, so <name>_SOURCE_DIR and the variables set here land in the caller's scope.
macro(serane_fetch name url sha256)
  FetchContent_Declare(${name}
    URL ${url}
    URL_HASH SHA256=${sha256}
    ${SERANE_EXTRACT_TIMESTAMP}
    EXCLUDE_FROM_ALL)  # CMake 3.28+; older versions build the rest of it too
  FetchContent_MakeAvailable(${name})
endmacro()

# Sets each of the dependencies' options, whatever the cache already holds.
macro(serane_force type value)
  foreach(opt ${ARGN})
    set(${opt} ${value} CACHE ${type} "" FORCE)
  endforeach()
endmacro()

if(NOT SERANE_STATIC)
  find_package(CURL REQUIRED)
  return()
endif()

# mbedTLS: the long-term-support line, only the libraries.
serane_force(BOOL OFF ENABLE_PROGRAMS ENABLE_TESTING MBEDTLS_FATAL_WARNINGS)
serane_force(BOOL ON DISABLE_PACKAGE_CONFIG_AND_INSTALL)
serane_fetch(mbedtls
  https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
  bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b)

# zlib, brotli and nghttp2, so the static build speaks gzip/br and HTTP/2 like a system libcurl does
# (src/http.cpp advertises exactly what curl_version_info reports). Pinned sources, libraries only;
# curl's find modules are pointed at these targets, so nothing is taken from the system.
serane_force(BOOL OFF BUILD_SHARED_LIBS ZLIB_BUILD_EXAMPLES)
serane_fetch(zlib
  https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
  9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23)
if(NOT TARGET ZLIB::ZLIB)
  add_library(ZLIB::ZLIB ALIAS zlibstatic)
endif()
set(ZLIB_INCLUDE_DIR "${zlib_SOURCE_DIR};${zlib_BINARY_DIR}" CACHE PATH "" FORCE)
set(ZLIB_LIBRARY zlibstatic CACHE FILEPATH "" FORCE)

serane_force(BOOL ON BROTLI_DISABLE_TESTS)
serane_fetch(brotli
  https://github.com/google/brotli/archive/refs/tags/v1.1.0.tar.gz
  e720a6ca29428b803f4ad165371771f5398faba397edf6778837a18599ea13ff)
set(BROTLI_INCLUDE_DIR "${brotli_SOURCE_DIR}/c/include" CACHE PATH "" FORCE)
serane_force(FILEPATH brotlidec BROTLIDEC_LIBRARY)
serane_force(FILEPATH brotlicommon BROTLICOMMON_LIBRARY)
serane_force(BOOL ON BROTLI_USE_STATIC_LIBS)

serane_force(BOOL ON ENABLE_LIB_ONLY BUILD_STATIC_LIBS)
serane_fetch(nghttp2
  https://github.com/nghttp2/nghttp2/releases/download/v1.65.0/nghttp2-1.65.0.tar.gz
  8ca4f2a77ba7aac20aca3e3517a2c96cfcf7c6b064ab7d4a0809e7e4e9eb9914)
set(NGHTTP2_INCLUDE_DIR "${nghttp2_SOURCE_DIR}/lib/includes" CACHE PATH "" FORCE)
serane_force(FILEPATH nghttp2_static NGHTTP2_LIBRARY)
serane_force(BOOL ON NGHTTP2_USE_STATIC_LIBS)

# libcurl: HTTP and HTTPS only (proxies included, as sandboxes often set HTTPS_PROXY), nothing optional. Its mbedTLS lookup is pointed at the targets above.
set(MBEDTLS_INCLUDE_DIR "${mbedtls_SOURCE_DIR}/include" CACHE PATH "" FORCE)
serane_force(STRING mbedtls MBEDTLS_LIBRARY)
serane_force(STRING mbedx509 MBEDX509_LIBRARY)
serane_force(STRING mbedcrypto MBEDCRYPTO_LIBRARY)
set(HAVE_MBEDTLS_DES_CRYPT_ECB 1 CACHE INTERNAL "")  # in 3.6; its check would link the targets before they exist
serane_force(BOOL OFF
  BUILD_SHARED_LIBS BUILD_CURL_EXE BUILD_TESTING BUILD_EXAMPLES BUILD_LIBCURL_DOCS BUILD_MISC_DOCS ENABLE_CURL_MANUAL
  CURL_USE_OPENSSL CURL_USE_LIBPSL CURL_USE_LIBSSH2 CURL_USE_LIBSSH CURL_USE_GSSAPI CURL_ZSTD USE_NGTCP2 USE_LIBIDN2
  USE_LIBRTMP CURL_USE_PKGCONFIG CURL_USE_CMAKECONFIG CURL_ENABLE_EXPORT_TARGET PICKY_COMPILER)
serane_force(BOOL ON
  BUILD_STATIC_LIBS CURL_USE_MBEDTLS CURL_DISABLE_INSTALL ENABLE_THREADED_RESOLVER CURL_ZLIB CURL_BROTLI USE_NGHTTP2)
foreach(feature DICT FILE FTP GOPHER IMAP IPFS LDAP LDAPS MQTT POP3 RTSP SMTP TELNET TFTP WEBSOCKETS MIME FORM_API)
  serane_force(BOOL ON CURL_DISABLE_${feature})
endforeach()
# No certificate paths are compiled in: src/tls_roots.cpp finds the system's bundle at run time.
serane_force(STRING none CURL_CA_BUNDLE CURL_CA_PATH)
serane_fetch(curl
  https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz
  fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174)
if(NOT TARGET CURL::libcurl)
  add_library(CURL::libcurl ALIAS libcurl_static)
endif()
# Built for size, in sections the linker can drop: only what serane calls stays.
foreach(lib libcurl_static mbedtls mbedx509 mbedcrypto zlibstatic brotlicommon brotlidec nghttp2_static)
  target_compile_options(${lib} PRIVATE -Os -ffunction-sections -fdata-sections)
endforeach()

# mimalloc replaces musl's malloc, which is slow for an allocation-heavy C++ program like this one.
# MI_NO_OPT_ARCH: no -march of its own, so the binary runs on any CPU of the architecture.
serane_force(BOOL OFF MI_BUILD_SHARED MI_BUILD_STATIC MI_BUILD_TESTS MI_INSTALL_TOPLEVEL MI_OPT_ARCH)
serane_force(BOOL ON MI_BUILD_OBJECT MI_OVERRIDE MI_LIBC_MUSL MI_NO_OPT_ARCH)
serane_fetch(mimalloc
  https://github.com/microsoft/mimalloc/archive/refs/tags/v3.7.2.tar.gz
  17dc88504eeb6afd06608fb3ee9ded73e1b482a8a606fbccf195a0fd3200b7eb)

# Mozilla's root certificates (as published by curl.se), for systems that have none.
set(SERANE_CA_PEM "${CMAKE_BINARY_DIR}/cacert-2026-12-03.pem")
file(DOWNLOAD https://curl.se/ca/cacert-2026-12-03.pem "${SERANE_CA_PEM}"
  EXPECTED_HASH SHA256=e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12)
set(SERANE_CA_CPP "${CMAKE_BINARY_DIR}/generated/ca_bundle.cpp")
if(NOT EXISTS "${SERANE_CA_CPP}" OR "${SERANE_CA_PEM}" IS_NEWER_THAN "${SERANE_CA_CPP}")
  file(READ "${SERANE_CA_PEM}" _ca_hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _ca_hex "${_ca_hex}")
  string(REGEX REPLACE "((0x..,){32})" "\\1\n" _ca_hex "${_ca_hex}")
  file(WRITE "${SERANE_CA_CPP}"
    "// Generated by cmake/static.cmake from cacert-2026-12-03.pem. Ends in a NUL, which mbedTLS wants for PEM.\n"
    "#include <cstddef>\nnamespace ax::embedded {\nextern const unsigned char kCaBundle[] = {\n${_ca_hex}0x00};\n"
    "extern const std::size_t kCaBundleSize = sizeof(kCaBundle);\n}  // namespace ax::embedded\n")
  unset(_ca_hex)
endif()

# Called once axcore and serane exist.
function(serane_static_targets)
  target_sources(axcore PRIVATE "${SERANE_CA_CPP}")
  target_compile_definitions(axcore PRIVATE SERANE_EMBEDDED_CA=1)
  # An object file, not a library, so its malloc wins over libc's.
  target_sources(serane PRIVATE $<TARGET_OBJECTS:mimalloc-obj>)
  add_dependencies(serane mimalloc-obj)
  # musl gives threads 128 KB of stack, glibc 8 MB: ask for glibc's, for deep JSON and std::regex in threads.
  target_link_options(serane PRIVATE -static -Wl,-z,stack-size=8388608)
  if(CMAKE_BUILD_TYPE STREQUAL "Release")
    target_link_options(serane PRIVATE -s)
  endif()
endfunction()
