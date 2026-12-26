cmake_minimum_required(VERSION 3.20)
project(serane VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(cmake/static.cmake)  # finds the system libcurl, or builds a static one

# The core library, by subsystem: each name is src/<name>.cpp.
add_library(axcore STATIC)
function(serane_sources)
  list(TRANSFORM ARGN PREPEND src/)
  list(TRANSFORM ARGN APPEND .cpp)
  target_sources(axcore PRIVATE ${ARGN})
endfunction()
# data formats and the network
serane_sources(json http websocket tls_roots rpc ssh ssh_scripts relay relay_tunnel web media)
# model providers, their wire formats and sign-in
serane_sources(responses_socket stream responses completions completions_stream provider provider_config chatgpt
               credentials model_list connect catalog)
# the agent loop, its context and helpers
serane_sources(agent agent_automation agent_context agent_mcp agent_request agent_turn agent_warming agent_feedback
               agent_team agent_task agent_hooks agent_exec browser_helper image_context fold compaction calls
               instructions notes mentions permissions roles task_group project_copy team_cli team_file)
# tools: files, search, patches, scripts and processes
serane_sources(tools edit_hint patch script discovery regex_search read_batch file_io file_index read_ledger diff
               run_process process process_control process_os process_text mcp mcp_catalog defaults digest)
# approvals and safety
serane_sources(path_policy private_keys shell_policy change_commands danger read_only_commands approvals)
# watching, checking and undoing changes
serane_sources(git_changes change_observer snapshot_update workspace syntax_checks feedback feedback_state
               verification undo_queue undo undo_scan undo_actions)
# terminal, sessions and editor front ends
serane_sources(writing_progress turn_summary notify term_markdown term_ui terminal_host session_status display_path
               composer dialog team_dialog choices session history events wakes repl repl_settings repl_models
               repl_plugins repl_handoff handoff acp_agent acp_client acp_agents login_env ask)
# updates, diagnostics, plugins and hooks
serane_sources(update update_cli doctor plugins plugin_prompts plugin_cli hooks usage_report)
target_include_directories(axcore PUBLIC src)
# Builds a file's text into generated/<header>, and reconfigures when the file changes.
function(serane_embed variable file header)
  file(READ ${file} ${variable})
  configure_file(src/${header}.in generated/${header} @ONLY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${file})
endfunction()
# install.sh is built in, so an update runs the installer this version was tested with.
serane_embed(SERANE_INSTALLER install.sh installer.hpp)
serane_embed(SERANE_FETCH_REMOTE packaging/fetch-remote.sh fetch_remote.hpp)
target_include_directories(axcore PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
if(APPLE)
  target_sources(axcore PRIVATE src/watcher_fsevents.cpp)
  target_link_libraries(axcore PUBLIC "-framework CoreServices")
else()
  target_sources(axcore PRIVATE src/watcher_none.cpp)
endif()
target_link_libraries(axcore PUBLIC CURL::libcurl)
target_compile_options(axcore PRIVATE -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
target_compile_definitions(axcore PUBLIC SERANE_VERSION="${PROJECT_VERSION}")
include(cmake/quickjs.cmake)


# Its files are in ~/.serane. axcore and ax_tests keep the old name.
add_executable(serane src/main.cpp)
target_link_libraries(serane PRIVATE axcore)
install(TARGETS serane RUNTIME DESTINATION bin COMPONENT serane)
include(cmake/automation.cmake)
if(SERANE_STATIC)
  serane_static_targets()
endif()
target_compile_options(serane PRIVATE -Wall -Wextra -Wpedantic)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  # For size: serane waits for the network, the disk and other programs, not for its own code.
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-Oz SERANE_HAS_OZ)  # clang, and gcc 12 or later
  # -Oz where the compiler has it. Then more size, no behavior change: one section per function/datum so the
  # linker drops what nothing reaches, hidden visibility, merged constants, no compiler ident string. The C++
  # targets also drop RTTI (nothing here uses dynamic_cast or typeid); qjs is C, so it does not get that flag.
  foreach(t axcore serane qjs)
    if(NOT TARGET ${t})
      continue()
    endif()
    target_compile_options(${t} PRIVATE $<IF:$<BOOL:${SERANE_HAS_OZ}>,-Oz,-Os> -ffunction-sections
      -fdata-sections -fvisibility=hidden -fmerge-all-constants -fno-ident)
    if(NOT t STREQUAL "qjs")
      target_compile_options(${t} PRIVATE -fno-rtti)
    endif()
    if(NOT APPLE)
      # ELF-only: no semantic interposition (calls stay inside the binary), and no asynchronous
      # unwind tables (exception unwinding keeps its own tables). Mach-O has neither concept.
      target_compile_options(${t} PRIVATE -fno-semantic-interposition -fno-asynchronous-unwind-tables)
    endif()
  endforeach()
  set_property(TARGET axcore serane PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  if(APPLE)
    # Export nothing: one exported weak symbol (such as std::piecewise_construct from libc++ headers) marks the
    # executable WEAK_DEFINES, and dyld then coalesces weak binds across every loaded image at each launch (~0.2 ms).
    target_link_options(serane PRIVATE -Wl,-dead_strip -Wl,-exported_symbol,__mh_execute_header)
  else()
    target_link_options(serane PRIVATE -Wl,--gc-sections)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_options(serane PRIVATE -Wl,--build-id=none)
    endif()
  endif()
endif()

enable_testing()
# C++ tests: tests/test_<name>.cpp builds <prefix>_tests; written name:prefix where the two differ.
foreach(spec core:ax provider_protocols:provider_protocol compaction feedback events:event watch mentions:mention
        media wakes:wake approvals:approval patch script terminal_host live update git_changes team plugins:plugin
        web ssh catalog doctor)
  if(spec MATCHES "^(.*):(.*)$")
    set(name ${CMAKE_MATCH_1})
    set(target ${CMAKE_MATCH_2}_tests)
  else()
    set(name ${spec})
    set(target ${spec}_tests)
  endif()
  add_executable(${target} tests/test_${name}.cpp)
  target_link_libraries(${target} PRIVATE axcore)
  # axcore is LTO bitcode; Apple's linker can fail on typeinfo references from a non-LTO object ("ADRP out of range").
  if(APPLE AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set_property(TARGET ${target} PROPERTY INTERPROCEDURAL_OPTIMIZATION ON)
  endif()
  add_test(NAME ${name} COMMAND ${target})
endforeach()

# End-to-end tests: tests/e2e/<script>_test.py, run against the built binary.
function(serane_e2e name script)
  cmake_parse_arguments(E2E "" "TIMEOUT;SKIP_CODE" "ENV;ARGS" ${ARGN})
  add_test(NAME ${name} COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/${script}_test.py
    $<TARGET_FILE:serane> ${E2E_ARGS})
  if(E2E_TIMEOUT)
    set_tests_properties(${name} PROPERTIES TIMEOUT ${E2E_TIMEOUT})
  endif()
  if(E2E_SKIP_CODE)
    set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE ${E2E_SKIP_CODE})
  endif()
  if(E2E_ENV)
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${E2E_ENV}")
  endif()
endfunction()
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  serane_e2e(automation_disabled automation)
  serane_e2e(dont_ask_again dont_ask_again)
  serane_e2e(mcp_trust mcp_trust)
  serane_e2e(browser_restart browser_restart SKIP_CODE 77)
  serane_e2e(automation_input automation_input)
  serane_e2e(playwright_download playwright ARGS ${CMAKE_SOURCE_DIR})
  option(SERANE_TEST_BROWSER "Run a local fixture in isolated Chrome" OFF)
  if(SERANE_TEST_BROWSER)
    serane_e2e(automation_browser automation ARGS --browser)
  endif()
  serane_e2e(browser_names browser_names SKIP_CODE 77)
  serane_e2e(feedback_integration feedback TIMEOUT 90)
  # The same tests in a git repository, where change reports come from the file watcher, each checked
  # against a full listing (SERANE_WATCH_VERIFY aborts serane on a mismatch).
  serane_e2e(feedback_integration_watch feedback TIMEOUT 90 ENV SERANE_TEST_GIT=1 SERANE_WATCH_VERIFY=1)
  serane_e2e(wake wake TIMEOUT 120)
  serane_e2e(websocket websocket)
  serane_e2e(cli cli TIMEOUT 400)
  serane_e2e(command_help command_help TIMEOUT 30)
  serane_e2e(defaults defaults)
  serane_e2e(queue queue TIMEOUT 200)
  serane_e2e(draft draft TIMEOUT 90)
  serane_e2e(rename rename)
  serane_e2e(usage usage)
  serane_e2e(undo undo TIMEOUT 200)
  serane_e2e(undo-cleanup undo_cleanup)
  serane_e2e(mcp mcp TIMEOUT 200)
  serane_e2e(web_integration web TIMEOUT 120)
  serane_e2e(ssh_integration ssh TIMEOUT 180 SKIP_CODE 77)
  serane_e2e(calls calls TIMEOUT 200)
  serane_e2e(providers provider TIMEOUT 180)
  serane_e2e(headless headless TIMEOUT 120)
  serane_e2e(completions completions TIMEOUT 180)
  serane_e2e(status status TIMEOUT 120)
  serane_e2e(live_integration live TIMEOUT 120)
  serane_e2e(update_integration update TIMEOUT 120)
  serane_e2e(team_integration team TIMEOUT 180)
  serane_e2e(rex_plugin rex_plugin TIMEOUT 120)
  serane_e2e(plugins_integration plugin TIMEOUT 120)
  serane_e2e(hooks_integration hook TIMEOUT 120)
  serane_e2e(connect connect TIMEOUT 120)
  serane_e2e(handoff handoff TIMEOUT 120)
  serane_e2e(team_editor team_editor TIMEOUT 120)
  serane_e2e(skills skills TIMEOUT 120)
  serane_e2e(nested_instructions nested_instructions)
  serane_e2e(login_env login_env)
  serane_e2e(ask ask TIMEOUT 120)
endif()

option(SERANE_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
if(SERANE_SANITIZE)
  foreach(t axcore serane ax_tests provider_protocol_tests compaction_tests feedback_tests event_tests watch_tests wake_tests team_tests)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  endforeach()
  # Everything that links the instrumented axcore needs the runtime.
  target_link_options(axcore INTERFACE -fsanitize=address,undefined)
endif()
