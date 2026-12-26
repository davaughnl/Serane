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

add_library(axcore STATIC
  src/json.cpp
  src/git_changes.cpp
  src/http.cpp
  src/websocket.cpp
  src/responses_socket.cpp
  src/tls_roots.cpp
  src/stream.cpp
  src/image_context.cpp
  src/tools.cpp
  src/web.cpp
  src/relay.cpp
  src/relay_tunnel.cpp
  src/ssh.cpp
  src/ssh_scripts.cpp
  src/media.cpp
  src/edit_hint.cpp
  src/patch.cpp
  src/script.cpp
  src/agent_exec.cpp
  src/discovery.cpp
  src/regex_search.cpp
  src/read_batch.cpp
  src/file_io.cpp
  src/defaults.cpp
  src/run_process.cpp
  src/diff.cpp
  src/path_policy.cpp
  src/shell_policy.cpp
  src/change_commands.cpp
  src/danger.cpp
  src/read_only_commands.cpp
  src/approvals.cpp
  src/agent.cpp
  src/agent_automation.cpp
  src/browser_helper.cpp
  src/agent_context.cpp
  src/agent_mcp.cpp
  src/agent_request.cpp
  src/agent_turn.cpp
  src/agent_warming.cpp
  src/agent_feedback.cpp
  src/agent_team.cpp
  src/writing_progress.cpp
  src/undo_queue.cpp
  src/turn_summary.cpp
  src/notify.cpp
  src/term_markdown.cpp
  src/roles.cpp
  src/task_group.cpp
  src/agent_task.cpp
  src/project_copy.cpp
  src/team_cli.cpp
  src/rpc.cpp
  src/mcp.cpp
  src/mcp_catalog.cpp
  src/catalog.cpp
  src/fold.cpp
  src/compaction.cpp
  src/calls.cpp
  src/term_ui.cpp
  src/terminal_host.cpp
  src/session_status.cpp
  src/display_path.cpp
  src/composer.cpp
  src/undo.cpp
  src/undo_scan.cpp
  src/undo_actions.cpp
  src/acp_agent.cpp
  src/acp_client.cpp
  src/acp_agents.cpp
  src/feedback.cpp
  src/events.cpp
  src/notes.cpp
  src/read_ledger.cpp
  src/mentions.cpp
  src/file_index.cpp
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
  src/process_control.cpp
  src/process_os.cpp
  src/process_text.cpp
  src/responses.cpp
  src/completions.cpp
  src/completions_stream.cpp
  src/provider.cpp
  src/provider_config.cpp
  src/chatgpt.cpp
  src/session.cpp
  src/history.cpp
  src/repl.cpp
  src/repl_settings.cpp
  src/repl_models.cpp
  src/repl_plugins.cpp
  src/repl_handoff.cpp
  src/handoff.cpp
  src/choices.cpp
  src/update.cpp
  src/update_cli.cpp
  src/doctor.cpp
  src/plugins.cpp
  src/plugin_prompts.cpp
  src/plugin_cli.cpp
  src/hooks.cpp
  src/agent_hooks.cpp
  src/credentials.cpp
  src/model_list.cpp
  src/dialog.cpp
  src/connect.cpp
  src/team_file.cpp
  src/team_dialog.cpp
)
target_include_directories(axcore PUBLIC src)
# install.sh is built in, so an update runs the installer this version was tested with.
file(READ install.sh SERANE_INSTALLER)
configure_file(src/installer.hpp.in generated/installer.hpp @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS install.sh)
file(READ packaging/fetch-remote.sh SERANE_FETCH_REMOTE)
configure_file(src/fetch_remote.hpp.in generated/fetch_remote.hpp @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS packaging/fetch-remote.sh)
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
install(TARGETS serane RUNTIME DESTINATION bin)
include(cmake/automation.cmake)
if(SERANE_STATIC)
  serane_static_targets()
endif()
target_compile_options(serane PRIVATE -Wall -Wextra -Wpedantic)

if(CMAKE_BUILD_TYPE STREQUAL "Release")
  # For size: serane waits for the network, the disk and other programs, not for its own code.
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-Oz SERANE_HAS_OZ)  # clang, and gcc 12 or later
  foreach(t axcore serane qjs)
    if(TARGET ${t})
      target_compile_options(${t} PRIVATE $<IF:$<BOOL:${SERANE_HAS_OZ}>,-Oz,-Os>)
    endif()
  endforeach()
  # More size, no behavior change: one section per function/datum so the linker drops what nothing
  # reaches, hidden visibility, merged constants, no compiler ident string. The C++ targets also
  # drop RTTI (nothing here uses dynamic_cast or typeid); qjs is C, so it does not get that flag.
  foreach(t axcore serane qjs)
    if(TARGET ${t})
      target_compile_options(${t} PRIVATE -ffunction-sections -fdata-sections -fvisibility=hidden
        -fmerge-all-constants -fno-ident)
    endif()
  endforeach()
  foreach(t axcore serane)
    if(TARGET ${t})
      target_compile_options(${t} PRIVATE -fno-rtti)
    endif()
  endforeach()
  if(NOT APPLE)
    # ELF-only: no semantic interposition (calls stay inside the binary), and no asynchronous
    # unwind tables (exception unwinding keeps its own tables). Mach-O has neither concept.
    foreach(t axcore serane qjs)
      if(TARGET ${t})
        target_compile_options(${t} PRIVATE -fno-semantic-interposition -fno-asynchronous-unwind-tables)
      endif()
    endforeach()
  endif()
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
function(serane_test target name source)
  add_executable(${target} ${source})
  target_link_libraries(${target} PRIVATE axcore)
  add_test(NAME ${name} COMMAND ${target})
endfunction()
serane_test(ax_tests core tests/test_core.cpp)
serane_test(provider_protocol_tests provider_protocols tests/test_provider_protocols.cpp)
serane_test(compaction_tests compaction tests/test_compaction.cpp)
serane_test(feedback_tests feedback tests/test_feedback.cpp)
serane_test(event_tests events tests/test_events.cpp)
serane_test(watch_tests watch tests/test_watch.cpp)
serane_test(mention_tests mentions tests/test_mentions.cpp)

serane_test(media_tests media tests/test_media.cpp)
serane_test(wake_tests wakes tests/test_wakes.cpp)
serane_test(approval_tests approvals tests/test_approvals.cpp)
serane_test(patch_tests patch tests/test_patch.cpp)
serane_test(script_tests script tests/test_script.cpp)
serane_test(terminal_host_tests terminal_host tests/test_terminal_host.cpp)
serane_test(live_tests live tests/test_live.cpp)
serane_test(update_tests update tests/test_update.cpp)
serane_test(git_changes_tests git_changes tests/test_git_changes.cpp)
serane_test(team_tests team tests/test_team.cpp)
serane_test(plugin_tests plugins tests/test_plugins.cpp)
serane_test(web_tests web tests/test_web.cpp)
serane_test(ssh_tests ssh tests/test_ssh.cpp)
serane_test(catalog_tests catalog tests/test_catalog.cpp)
serane_test(doctor_tests doctor tests/test_doctor.cpp)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME automation_disabled COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/automation_test.py $<TARGET_FILE:serane>)
  add_test(NAME playwright_download COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/playwright_test.py $<TARGET_FILE:serane> ${CMAKE_SOURCE_DIR})
  option(SERANE_TEST_BROWSER "Run a local fixture in isolated Chrome" OFF)
  if(SERANE_TEST_BROWSER)
    add_test(NAME automation_browser COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/automation_test.py $<TARGET_FILE:serane> --browser)
  endif()
  add_test(NAME feedback_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/feedback_test.py $<TARGET_FILE:serane>)
  set_tests_properties(feedback_integration PROPERTIES TIMEOUT 90)
  # The same tests in a git repository, where change reports come from the file watcher, each checked
  # against a full listing (SERANE_WATCH_VERIFY aborts serane on a mismatch).
  add_test(NAME feedback_integration_watch COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/feedback_test.py $<TARGET_FILE:serane>)
  set_tests_properties(feedback_integration_watch PROPERTIES TIMEOUT 90 ENVIRONMENT "SERANE_TEST_GIT=1;SERANE_WATCH_VERIFY=1")
  add_test(NAME wake COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/wake_test.py $<TARGET_FILE:serane>)
  set_tests_properties(wake PROPERTIES TIMEOUT 120)
  add_test(NAME websocket COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/websocket_test.py $<TARGET_FILE:serane>)
  add_test(NAME cli COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/cli_test.py $<TARGET_FILE:serane>)
  add_test(NAME defaults COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/defaults_test.py $<TARGET_FILE:serane>)
  set_tests_properties(cli PROPERTIES TIMEOUT 400)
  add_test(NAME queue COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/queue_test.py $<TARGET_FILE:serane>)
  set_tests_properties(queue PROPERTIES TIMEOUT 200)
  add_test(NAME undo COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/undo_test.py $<TARGET_FILE:serane>)
  add_test(NAME undo-cleanup COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/undo_cleanup_test.py $<TARGET_FILE:serane>)
  set_tests_properties(undo PROPERTIES TIMEOUT 200)
  add_test(NAME mcp COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/mcp_test.py $<TARGET_FILE:serane>)
  set_tests_properties(mcp PROPERTIES TIMEOUT 200)
  add_test(NAME web_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/web_test.py $<TARGET_FILE:serane>)
  set_tests_properties(web_integration PROPERTIES TIMEOUT 120)
  add_test(NAME ssh_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/ssh_test.py $<TARGET_FILE:serane>)
  set_tests_properties(ssh_integration PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
  add_test(NAME calls COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/calls_test.py $<TARGET_FILE:serane>)
  set_tests_properties(calls PROPERTIES TIMEOUT 200)
  add_test(NAME providers COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/provider_test.py $<TARGET_FILE:serane>)
  set_tests_properties(providers PROPERTIES TIMEOUT 180)
  add_test(NAME headless COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/headless_test.py $<TARGET_FILE:serane>)
  set_tests_properties(headless PROPERTIES TIMEOUT 120)
  add_test(NAME completions COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/completions_test.py $<TARGET_FILE:serane>)
  set_tests_properties(completions PROPERTIES TIMEOUT 180)
  add_test(NAME status COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/status_test.py $<TARGET_FILE:serane>)
  set_tests_properties(status PROPERTIES TIMEOUT 120)
  add_test(NAME live_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/live_test.py $<TARGET_FILE:serane>)
  set_tests_properties(live_integration PROPERTIES TIMEOUT 120)
  add_test(NAME update_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/update_test.py $<TARGET_FILE:serane>)
  set_tests_properties(update_integration PROPERTIES TIMEOUT 120)
  add_test(NAME team_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/team_test.py $<TARGET_FILE:serane>)
  set_tests_properties(team_integration PROPERTIES TIMEOUT 180)
  add_test(NAME rex_plugin COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/rex_plugin_test.py $<TARGET_FILE:serane>)
  set_tests_properties(rex_plugin PROPERTIES TIMEOUT 120)
  add_test(NAME plugins_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/plugin_test.py $<TARGET_FILE:serane>)
  set_tests_properties(plugins_integration PROPERTIES TIMEOUT 120)
  add_test(NAME hooks_integration COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/hook_test.py $<TARGET_FILE:serane>)
  set_tests_properties(hooks_integration PROPERTIES TIMEOUT 120)
  add_test(NAME connect COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/connect_test.py $<TARGET_FILE:serane>)
  set_tests_properties(connect PROPERTIES TIMEOUT 120)
  add_test(NAME handoff COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/e2e/handoff_test.py $<TARGET_FILE:serane>)
  set_tests_properties(handoff PROPERTIES TIMEOUT 120)
endif()

option(SERANE_SANITIZE "Build with AddressSanitizer + UBSan" OFF)
if(SERANE_SANITIZE)
  foreach(t axcore serane ax_tests provider_protocol_tests compaction_tests feedback_tests event_tests watch_tests wake_tests team_tests)
    target_compile_options(${t} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
  endforeach()
endif()
