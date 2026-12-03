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
  src/mcp_catalog.cpp
  src/catalog.cpp
  src/fold.cpp
  src/calls.cpp
  src/term_ui.cpp
  src/composer.cpp
  src/undo.cpp
  src/undo_scan.cpp
  src/undo_actions.cpp
  src/acp_agent.cpp
  src/acp_client.cpp
  src/feedback.cpp
  src/verification.cpp
  src/instructions.cpp
  src/login_env.cpp
  src/process.cpp
  src/responses.cpp
  src/completions.cpp
  src/completions_stream.cpp
  src/provider.cpp
  src/provider_config.cpp
  src/chatgpt.cpp
  src/session.cpp
  src/history.cpp
)
target_include_directories(axcore PUBLIC src)
target_link_libraries(axcore PUBLIC CURL::libcurl)
target_compile_options(axcore PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
target_compile_definitions(axcore PUBLIC GX_VERSION="${PROJECT_VERSION}")

# Its files are in ~/.gx-cli, because ~/.gx is the gx desktop app's. axcore and ax_tests keep the old name.
add_executable(gx src/main.cpp)
target_link_libraries(gx PRIVATE axcore)
install(TARGETS gx RUNTIME DESTINATION bin)
target_compile_options(gx PRIVATE -Wall -Wextra -Wpedantic)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  set_property(TARGET axcore gx PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  if(APPLE)
    target_link_options(gx PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(gx PRIVATE -Wl,--gc-sections)
  endif()
endif()

enable_testing()
add_executable(ax_tests tests/test_core.cpp)
target_link_libraries(ax_tests PRIVATE axcore)
add_test(NAME core COMMAND ax_tests)
add_executable(provider_protocol_tests tests/test_provider_protocols.cpp)
target_link_libraries(provider_protocol_tests PRIVATE axcore)
add_test(NAME provider_protocols COMMAND provider_protocol_tests)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME cli COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/cli_test.py $<TARGET_FILE:gx>)
  set_tests_properties(cli PROPERTIES TIMEOUT 400)
  add_test(NAME queue COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/queue_test.py $<TARGET_FILE:gx>)
  set_tests_properties(queue PROPERTIES TIMEOUT 200)
  add_test(NAME undo COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/undo_test.py $<TARGET_FILE:gx>)
  add_test(NAME undo-cleanup COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/undo_cleanup_test.py $<TARGET_FILE:gx>)
  set_tests_properties(undo PROPERTIES TIMEOUT 200)
  add_test(NAME mcp COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/mcp_test.py $<TARGET_FILE:gx>)
  set_tests_properties(mcp PROPERTIES TIMEOUT 200)
  add_test(NAME calls COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/calls_test.py $<TARGET_FILE:gx>)
  set_tests_properties(calls PROPERTIES TIMEOUT 200)
  add_test(NAME providers COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/provider_test.py $<TARGET_FILE:gx>)
  set_tests_properties(providers PROPERTIES TIMEOUT 180)
  add_test(NAME completions COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/completions_test.py $<TARGET_FILE:gx>)
  set_tests_properties(completions PROPERTIES TIMEOUT 180)
endif()

option(GX_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
if(GX_SANITIZE)
  foreach(t axcore gx ax_tests provider_protocol_tests)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
  endforeach()
endif()
