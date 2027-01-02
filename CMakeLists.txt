cmake_minimum_required(VERSION 3.21)
project(xone_native LANGUAGES CXX)
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
    if(NOT (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
            CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "23.1.7" AND
            CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND MSVC))
        message(FATAL_ERROR "Windows x64 requires clang-cl 23.1.7 with the MSVC ABI. Use tools/build-windows.ps1.")
    endif()
    # These __try blocks must catch faults in the same frame, including inlined
    # reads of title memory. Keep asynchronous handling local to those sources.
    set_source_files_properties(
        src/era/session/era_host.cpp
        src/era/session/era_main.cpp
        src/graphics/original/renderer.cpp
        src/graphics/original/shader_programs.cpp
        src/systemos/shell/compositor.cpp
        src/systemos/shell/compositor_application.cpp
        PROPERTIES COMPILE_OPTIONS /EHa)
endif()
set(NATIVE_VERSION "0.94.0-dev" CACHE STRING "Version supplied by the package workflow")


option(XBOXONE_NATIVE_BUILD_TESTS "Build M0 regression tests" ON)

add_library(xboxone_inspection STATIC
    src/content/inspection.cpp
    src/content/inventory.cpp
)
target_include_directories(xboxone_inspection PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_compile_features(xboxone_inspection PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(xboxone_inspection PRIVATE /W4 /permissive-)
else()
    target_compile_options(xboxone_inspection PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(xone-native src/main.cpp)
target_link_libraries(xone-native PRIVATE xboxone_inspection)
target_compile_definitions(xone-native PRIVATE NATIVE_VERSION="${NATIVE_VERSION}")

if(XBOXONE_NATIVE_BUILD_TESTS)
    enable_testing()
    add_executable(xboxone_inspection_tests tests/inspection_tests.cpp)
    target_link_libraries(xboxone_inspection_tests PRIVATE xboxone_inspection)
    add_test(NAME inspection_regressions COMMAND xboxone_inspection_tests)
    add_executable(xboxone_inventory_tests tests/inventory_tests.cpp)
    target_include_directories(xboxone_inventory_tests PRIVATE src)
    target_link_libraries(xboxone_inventory_tests PRIVATE xboxone_inspection)
    add_test(NAME inventory_regressions COMMAND xboxone_inventory_tests)
    add_test(NAME cli_help COMMAND xone-native --help)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME private_cmake_integrity
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/test_bootstrap_cmake.py")
        add_test(NAME update_zip_and_cli_regressions
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/update_zip_tests.py"
                    $<TARGET_FILE:xone-native>)
        add_test(NAME xvd_crypto_regressions
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/xvd_crypto_tests.py"
                    $<TARGET_FILE:xone-native>)
        add_test(NAME systemos_preflight_regressions
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/systemos_preflight_tests.py"
                    $<TARGET_FILE:xone-native>)
    endif()
endif()

include(cmake/SystemOS.cmake)
include(cmake/Era.cmake)

# Shared console state, library catalog, session supervisor and the original dashboard host.
add_library(xboxone_console STATIC
    src/era/session/console_state.cpp
    src/content/title_catalog.cpp
    src/era/session/session_supervisor.cpp
    src/systemos/shell/original_shell.cpp
    src/launcher/library.cpp
)
target_include_directories(xboxone_console PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_features(xboxone_console PUBLIC cxx_std_20)
target_link_libraries(xboxone_console PUBLIC xboxone_inspection PRIVATE xboxone_systemos)
if(WIN32)
    target_sources(xboxone_console PRIVATE src/systemos/shell/shell_windows.cpp src/platform/diagnostic_console.cpp
        src/systemos/shell/compositor.cpp src/systemos/shell/compositor_modules.cpp src/systemos/shell/compositor_services.cpp
        src/systemos/shell/compositor_application.cpp src/systemos/shell/compositor_picture.cpp
        src/systemos/shell/compositor_server.cpp)
    target_link_libraries(xboxone_console PRIVATE user32 gdi32 advapi32 ole32 propsys runtimeobject shell32 userenv dcomp dwmapi)
endif()
if(MSVC)
    target_compile_options(xboxone_console PRIVATE /W4 /permissive- /utf-8)
    target_compile_definitions(xboxone_console PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(xboxone_console PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_link_libraries(xone-native PRIVATE xboxone_console)
if(TARGET xone_shell_provider)
    add_dependencies(xone-native xone_shell_provider)
endif()
if(MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    # The management window, drawn by the XAML that comes with Windows.
    enable_language(RC)
    add_executable(xone-launcher WIN32 src/launcher/launcher.cpp src/launcher/launcher.manifest src/launcher/app-icon.rc)
    set_property(SOURCE src/launcher/app-icon.rc APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/launcher/app-icon.ico")
    target_compile_options(xone-launcher PRIVATE /W4 /permissive- /utf-8 /bigobj)
    target_compile_definitions(xone-launcher PRIVATE NOMINMAX UNICODE NATIVE_VERSION="${NATIVE_VERSION}")
    target_link_libraries(xone-launcher PRIVATE xboxone_console windowsapp user32 dwmapi shell32 shcore shlwapi ole32 xinput)
    # Only the build machine fetches the private Python distribution.
    set(shell_tools "$<TARGET_FILE_DIR:xone-native>/tools")
    add_custom_target(xone_shell_tools
        COMMAND "${CMAKE_COMMAND}" "-DDEST=${shell_tools}" "-DCACHE_DIR=${CMAKE_BINARY_DIR}/_deps"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/stage_python.cmake"
        VERBATIM)
    add_dependencies(xone-launcher xone-native xone_shell_tools)
    if(XBOXONE_NATIVE_BUILD_TESTS)
        add_test(NAME launcher.private_python COMMAND "${shell_tools}/python/python.exe"
            -I -B "${shell_tools}/systemos_shell.py" --help)
        set_tests_properties(launcher.private_python PROPERTIES
            ENVIRONMENT "PATH=;PYTHONHOME=missing;PYTHONPATH=missing"
            PASS_REGULAR_EXPRESSION "usage:" TIMEOUT 15)
    endif()
endif()

if(XBOXONE_NATIVE_BUILD_TESTS)
    add_executable(xboxone_console_state_tests tests/console_state_tests.cpp)
    target_include_directories(xboxone_console_state_tests PRIVATE src)
    target_link_libraries(xboxone_console_state_tests PRIVATE xboxone_console)
    if(MSVC)
        target_compile_options(xboxone_console_state_tests PRIVATE /utf-8)
    endif()
    add_executable(xboxone_original_shell_tests tests/original_shell_tests.cpp $<$<BOOL:${WIN32}>:src/systemos/shell/provider_settings.cpp>)
    target_include_directories(xboxone_original_shell_tests PRIVATE src)
    target_link_libraries(xboxone_original_shell_tests PRIVATE xboxone_console)
    if(MSVC)
        target_compile_options(xboxone_original_shell_tests PRIVATE /utf-8)
    endif()
    add_test(NAME original_shell_regressions COMMAND xboxone_original_shell_tests
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/appmodel/AppxManifest.xml")
    set_tests_properties(original_shell_regressions PROPERTIES TIMEOUT 20 LABELS "synthetic;systemos")
    add_test(NAME console_state_regressions COMMAND xboxone_console_state_tests)
    set_tests_properties(console_state_regressions PROPERTIES TIMEOUT 20 LABELS "synthetic;session")
    if(Python3_Interpreter_FOUND)
        add_test(NAME library_cli_regressions COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/library_cli_tests.py"
                 $<TARGET_FILE:xone-native> "${CMAKE_CURRENT_SOURCE_DIR}/tests/appmodel/AppxManifest.xml")
        set_tests_properties(library_cli_regressions PROPERTIES TIMEOUT 60 LABELS "synthetic;session")
    endif()
    if(TARGET xone-era)
        add_executable(xboxone_session_surface_tests tests/session_surface_tests.cpp)
        target_include_directories(xboxone_session_surface_tests PRIVATE src)
        target_link_libraries(xboxone_session_surface_tests PRIVATE xboxone_console xboxone_era)
        target_compile_options(xboxone_session_surface_tests PRIVATE /utf-8)
        add_dependencies(xboxone_session_surface_tests xone-era era_component)
        add_test(NAME session_surface_lifecycle COMMAND xboxone_session_surface_tests
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/appmodel/AppxManifest.xml"
                 $<TARGET_FILE:xone-era> $<TARGET_FILE:era_component>)
        set_tests_properties(session_surface_lifecycle PROPERTIES TIMEOUT 60 LABELS "windows;synthetic;session")
        add_executable(xboxone_session_supervisor_tests tests/session_supervisor_tests.cpp)
        target_include_directories(xboxone_session_supervisor_tests PRIVATE src)
        target_link_libraries(xboxone_session_supervisor_tests PRIVATE xboxone_console)
        target_compile_options(xboxone_session_supervisor_tests PRIVATE /utf-8)
        add_dependencies(xboxone_session_supervisor_tests xone-era era_component era_suspend_component)
        add_test(NAME session_supervisor_lifecycle
            COMMAND xboxone_session_supervisor_tests $<TARGET_FILE:xone-era> $<TARGET_FILE:era_component>
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/appmodel/AppxManifest.xml" $<TARGET_FILE:era_suspend_component>)
        set_tests_properties(session_supervisor_lifecycle PROPERTIES TIMEOUT 60 LABELS "windows;synthetic;era;session")
        add_executable(xboxone_era_system_ui_tests tests/era_system_ui_tests.cpp)
        target_include_directories(xboxone_era_system_ui_tests PRIVATE src)
        target_link_libraries(xboxone_era_system_ui_tests PRIVATE xboxone_era)
        target_compile_options(xboxone_era_system_ui_tests PRIVATE /utf-8)
        add_test(NAME era_system_ui_lifecycle COMMAND xboxone_era_system_ui_tests
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/appmodel/AppxManifest.xml")
        set_tests_properties(era_system_ui_lifecycle PROPERTIES TIMEOUT 30 LABELS "windows;synthetic;era")
    endif()
endif()
