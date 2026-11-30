cmake_minimum_required(VERSION 3.20)
project(ax VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(CURL REQUIRED)

add_library(axcore STATIC
  src/json.cpp
  src/http.cpp
  src/stream.cpp
  src/tools.cpp
  src/agent.cpp
  src/rpc.cpp
  src/mcp.cpp
  src/term_ui.cpp
  src/acp_agent.cpp
  src/acp_client.cpp
  src/feedback.cpp
)
target_include_directories(axcore PUBLIC src)
target_link_libraries(axcore PUBLIC CURL::libcurl)
target_compile_options(axcore PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
target_compile_definitions(axcore PUBLIC AX_VERSION="${PROJECT_VERSION}")

add_executable(ax src/main.cpp)
target_link_libraries(ax PRIVATE axcore)
target_compile_options(ax PRIVATE -Wall -Wextra -Wpedantic)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set_property(TARGET axcore ax PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  if(APPLE)
    target_link_options(ax PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(ax PRIVATE -Wl,--gc-sections)
  endif()
endif()

enable_testing()
add_executable(ax_tests tests/test_core.cpp)
target_link_libraries(ax_tests PRIVATE axcore)
add_test(NAME core COMMAND ax_tests)

option(AX_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
if(AX_SANITIZE)
  foreach(t axcore ax ax_tests)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
  endforeach()
endif()
