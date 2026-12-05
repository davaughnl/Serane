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
  src/agent_feedback.cpp
  src/agent_team.cpp
  src/roles.cpp
  src/task_group.cpp
  src/team_cli.cpp
  src/rpc.cpp
  src/mcp.cpp
  src/mcp_catalog.cpp
  src/catalog.cpp
  src/fold.cpp
  src/compaction.cpp
  src/calls.cpp
  src/term_ui.cpp
  src/composer.cpp
  src/undo.cpp
  src/undo_scan.cpp
  src/undo_actions.cpp
  src/acp_agent.cpp
  src/acp_client.cpp
  src/feedback.cpp
  src/events.cpp
  src/notes.cpp
  src/read_ledger.cpp
  src/change_observer.cpp
  src/snapshot_update.cpp
  src/wakes.cpp
  src/workspace.cpp
  src/digest.cpp
  src/syntax_checks.cpp
  src/feedback_state.cpp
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
if(APPLE)
  target_sources(axcore PRIVATE src/watcher_fsevents.cpp)
  target_link_libraries(axcore PUBLIC "-framework CoreServices")
else()
  target_sources(axcore PRIVATE src/watcher_none.cpp)
endif()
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
add_executable(compaction_tests tests/test_compaction.cpp)
target_link_libraries(compaction_tests PRIVATE axcore)
add_test(NAME compaction COMMAND compaction_tests)
add_executable(feedback_tests tests/test_feedback.cpp)
target_link_libraries(feedback_tests PRIVATE axcore)
add_test(NAME feedback COMMAND feedback_tests)
add_executable(event_tests tests/test_events.cpp)
target_link_libraries(event_tests PRIVATE axcore)
add_test(NAME events COMMAND event_tests)
add_executable(watch_tests tests/test_watch.cpp)
target_link_libraries(watch_tests PRIVATE axcore)
add_test(NAME watch COMMAND watch_tests)
add_executable(wake_tests tests/test_wakes.cpp)
target_link_libraries(wake_tests PRIVATE axcore)
add_test(NAME wakes COMMAND wake_tests)
add_executable(team_tests tests/test_team.cpp)
target_link_libraries(team_tests PRIVATE axcore)
add_test(NAME team COMMAND team_tests)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME feedback_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/feedback_test.py $<TARGET_FILE:gx>)
  set_tests_properties(feedback_integration PROPERTIES TIMEOUT 90)
  # The same tests in a git repository, where change reports come from the file watcher, each checked
  # against a full listing (GX_WATCH_VERIFY aborts gx on a mismatch).
  add_test(NAME feedback_integration_watch COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/feedback_test.py $<TARGET_FILE:gx>)
  set_tests_properties(feedback_integration_watch PROPERTIES TIMEOUT 90 ENVIRONMENT "GX_TEST_GIT=1;GX_WATCH_VERIFY=1")
  add_test(NAME wake COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/wake_test.py $<TARGET_FILE:gx>)
  set_tests_properties(wake PROPERTIES TIMEOUT 120)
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
  add_test(NAME team_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/team_test.py $<TARGET_FILE:gx>)
  set_tests_properties(team_integration PROPERTIES TIMEOUT 180)
endif()

option(GX_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
if(GX_SANITIZE)
  foreach(t axcore gx ax_tests provider_protocol_tests compaction_tests feedback_tests event_tests watch_tests wake_tests team_tests)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
  endforeach()
endif()
