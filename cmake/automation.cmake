# Optional runtime helpers. Never fetch packages or launch a UI at configure time.
set(automation_dir "${CMAKE_CURRENT_BINARY_DIR}/automation")
file(MAKE_DIRECTORY "${automation_dir}")
file(REAL_PATH "${CMAKE_CURRENT_BINARY_DIR}" pikachu_build_root)
target_compile_definitions(axcore PRIVATE PIKACHU_BUILD_DIR="${pikachu_build_root}")
configure_file(automation/browser.mjs "${automation_dir}/browser.mjs" COPYONLY)
install(FILES automation/browser.mjs automation/package.json automation/package-lock.json DESTINATION libexec/pikachu)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/automation/node_modules/playwright-core/package.json")
  file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/automation/node_modules" "${automation_dir}/node_modules" SYMBOLIC)
  install(DIRECTORY automation/node_modules/playwright-core DESTINATION libexec/pikachu/node_modules)
endif()
if(APPLE)
  find_program(PIKACHU_SWIFTC swiftc)
  if(PIKACHU_SWIFTC)
    set(computer_helper "${automation_dir}/pikachu-computer")
    add_custom_command(OUTPUT "${computer_helper}"
      COMMAND "${PIKACHU_SWIFTC}" -O -parse-as-library -module-cache-path "${CMAKE_CURRENT_BINARY_DIR}/swift-modules"
        "${CMAKE_CURRENT_SOURCE_DIR}/automation/Computer.swift" -o "${computer_helper}"
      DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/automation/Computer.swift" VERBATIM)
    add_custom_target(pikachu_computer DEPENDS "${computer_helper}")
    add_dependencies(pikachu pikachu_computer)
    install(PROGRAMS "${computer_helper}" DESTINATION libexec/pikachu)
  endif()
endif()
