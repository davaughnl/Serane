# Optional runtime helpers. Never fetch packages or launch a UI at configure time.
set(automation_dir "${CMAKE_CURRENT_BINARY_DIR}/automation")
file(MAKE_DIRECTORY "${automation_dir}")

# Browser control: the script ships with serane. Playwright is most of a download that few need: it's a release file
# of its own, which serane gets when browser control is first used, with the fetch script. A build folder uses npm's copy.
function(serane_browser_helper)
  set(source "${CMAKE_CURRENT_SOURCE_DIR}/automation")
  file(REAL_PATH "${CMAKE_CURRENT_BINARY_DIR}" build_root)
  file(READ automation/package.json package)
  string(JSON playwright_version GET "${package}" dependencies playwright-core)
  target_compile_definitions(axcore PRIVATE SERANE_BUILD_DIR="${build_root}"
                             SERANE_PLAYWRIGHT_VERSION="${playwright_version}")
  file(READ packaging/fetch-playwright.sh SERANE_FETCH_PLAYWRIGHT)
  configure_file(src/fetch_playwright.hpp.in generated/fetch_playwright.hpp @ONLY)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS automation/package.json packaging/fetch-playwright.sh)

  configure_file(automation/browser.mjs "${automation_dir}/browser.mjs" COPYONLY)
  install(FILES automation/browser.mjs DESTINATION libexec/serane COMPONENT serane)
  if(EXISTS "${source}/node_modules/playwright-core/package.json")
    file(CREATE_LINK "${source}/node_modules" "${automation_dir}/node_modules" SYMBOLIC)
  endif()
endfunction()

# The swiftc flags that build for serane's architecture and oldest macOS, so release builds (such as x86_64 made on an
# Apple silicon runner) run where serane runs. With neither setting, none: swiftc's defaults apply.
function(serane_swift_target out)
  set(${out} "" PARENT_SCOPE)
  if(NOT CMAKE_OSX_ARCHITECTURES AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    return()
  endif()
  set(arch "${CMAKE_OSX_ARCHITECTURES}")
  list(LENGTH arch arch_count)
  if(arch_count GREATER 1)
    message(FATAL_ERROR "serane-computer builds for one architecture at a time; got ${arch}")
  endif()
  if(NOT arch)
    set(arch "${CMAKE_HOST_SYSTEM_PROCESSOR}")
  endif()
  set(macos "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  if(NOT macos)
    execute_process(COMMAND sw_vers -productVersion OUTPUT_VARIABLE macos OUTPUT_STRIP_TRAILING_WHITESPACE)
  endif()
  set(${out} -target "${arch}-apple-macos${macos}" PARENT_SCOPE)
endfunction()

# Computer control: a Swift program, built only where there is a Swift compiler.
function(serane_computer_helper)
  find_program(SERANE_SWIFTC swiftc)
  if(NOT SERANE_SWIFTC)
    return()
  endif()
  set(source "${CMAKE_CURRENT_SOURCE_DIR}/automation/Computer.swift")
  set(helper "${automation_dir}/serane-computer")
  serane_swift_target(target_flags)
  add_custom_command(OUTPUT "${helper}"
    COMMAND "${SERANE_SWIFTC}" -O -parse-as-library ${target_flags}
      -module-cache-path "${CMAKE_CURRENT_BINARY_DIR}/swift-modules" "${source}" -o "${helper}"
    DEPENDS "${source}" VERBATIM)
  add_custom_target(serane_computer DEPENDS "${helper}")
  add_dependencies(serane serane_computer)
  install(PROGRAMS "${helper}" DESTINATION libexec/serane COMPONENT serane)
endfunction()

serane_browser_helper()
if(APPLE)
  serane_computer_helper()
endif()
