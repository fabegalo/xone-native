# SPDX-License-Identifier: BSD-3-Clause
# GameOS/ERA titles: original AMD64 code mapped in-process and run natively;
# Xbox APIs are bound to host implementations. No CPU emulation.
if(NOT (WIN32 AND MSVC AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND
        CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$"))
    return()
endif()

add_library(xboxone_era STATIC
    src/era/audio/era_audio.cpp
    src/era/audio/era_xbox_media.cpp
    src/era/audio/era_xma.cpp
    src/era/kernel/era_etwplus.cpp
    src/era/kernel/era_kernelx.cpp
    src/era/loader/era_loader.cpp
    src/era/loader/title_files.cpp
    src/era/loader/title_kernel.cpp
    src/era/loader/title_module_calls.cpp
    src/era/loader/title_modules.cpp
    src/era/services/era_core_application.cpp
    src/era/services/era_winrt.cpp
    src/era/services/era_winrt_object.cpp
    src/era/services/era_xbox_deployment.cpp
    src/era/services/era_xbox_input.cpp
    src/era/services/era_xbox_party.cpp
    src/era/services/era_xbox_services.cpp
    src/era/services/era_xbox_system.cpp
    src/era/session/era_host.cpp
    src/era/session/era_session.cpp
    src/era/storage/era_xbox_storage.cpp
    src/graphics/commands/submission_queue.cpp
    src/graphics/descriptors/heaps.cpp
    src/graphics/descriptors/tables.cpp
    src/graphics/device/era_d3d11x.cpp
    src/graphics/memory/upload.cpp
    src/graphics/original/command_processor.cpp
    src/graphics/original/copy_engine.cpp
    src/graphics/original/driver_host.cpp
    src/graphics/original/shader_programs.cpp
    src/graphics/original/renderer.cpp
    src/graphics/pipeline/cache.cpp
    src/graphics/presentation/era_display.cpp
    src/graphics/presentation/present_clock.cpp
    src/graphics/resources/texture_input.cpp
    src/graphics/shaders/era_shader_translation.cpp
    src/graphics/synchronization/value_writes.cpp
    src/graphics/xg/layout.cpp
)
target_link_libraries(xboxone_era PRIVATE xboxone_inspection d3d12 dxgi dxguid runtimeobject oleaut32 xmllite shlwapi ole32 bcrypt version)
target_link_libraries(xboxone_era PRIVATE xboxone_systemos)
# Diagnostic vtable thunks need /bigobj to stay within COFF section limits.
set_source_files_properties(${PROJECT_SOURCE_DIR}/src/graphics/device/era_d3d11x.cpp PROPERTIES COMPILE_OPTIONS /bigobj)
target_include_directories(xboxone_era PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_compile_features(xboxone_era PUBLIC cxx_std_20)
target_compile_options(xboxone_era PRIVATE /W4 /permissive-)

# Static TLS slot for the title; must be deployed next to the launcher executable.
foreach(tls_helper xone-era-tls xone-era-tls-1 xone-era-tls-2)
    add_library(${tls_helper} SHARED ${PROJECT_SOURCE_DIR}/src/era/loader/era_tls_slot.cpp)
    target_compile_options(${tls_helper} PRIVATE /W4 /permissive- /GS- /Zl)
    target_link_libraries(${tls_helper} PRIVATE kernel32)
    target_link_options(${tls_helper} PRIVATE /NODEFAULTLIB /ENTRY:era_tls_dll_main /INCLUDE:_tls_used
                        /MANIFEST:NO /INCREMENTAL:NO)
    if(NOT tls_helper STREQUAL "xone-era-tls")
        target_compile_definitions(${tls_helper} PRIVATE ERA_TLS_MODULE_SLOT)
    endif()
    add_dependencies(xboxone_era ${tls_helper})
endforeach()

add_executable(xone-era ${PROJECT_SOURCE_DIR}/src/era/session/era_main.cpp)
target_link_libraries(xone-era PRIVATE xboxone_era)
# Titles choose addresses above 4 GiB. With 64-bit randomization Windows may start the process with a stack or a heap
# exactly there; without it all of that starts low, and keep_title_addresses() holds the rest.
target_link_options(xone-era PRIVATE /HIGHENTROPYVA:NO)

if(XBOXONE_NATIVE_BUILD_TESTS)
    # Import library naming kernelx.dll; only the in-process loader can satisfy it.
    set(era_kernelx_lib "${CMAKE_CURRENT_BINARY_DIR}/era_kernelx_imports.lib")
    add_custom_command(OUTPUT "${era_kernelx_lib}"
        COMMAND "${CMAKE_AR}" /NOLOGO /MACHINE:X64 "/DEF:${PROJECT_SOURCE_DIR}/tests/era_kernelx_imports.def"
                "/OUT:${era_kernelx_lib}"
        DEPENDS "${PROJECT_SOURCE_DIR}/tests/era_kernelx_imports.def" VERBATIM)
    add_custom_target(era_kernelx_imports DEPENDS "${era_kernelx_lib}")

    enable_language(RC)
    add_executable(xboxone_era_lz_tests ${PROJECT_SOURCE_DIR}/tests/era_lz_tests.cpp)
    target_compile_features(xboxone_era_lz_tests PRIVATE cxx_std_20)
    target_compile_options(xboxone_era_lz_tests PRIVATE /W4 /permissive-)
    add_test(NAME era_lz_regressions COMMAND xboxone_era_lz_tests)
    set_tests_properties(era_lz_regressions PROPERTIES TIMEOUT 10 LABELS "windows;synthetic;era")
    add_executable(era_component ${PROJECT_SOURCE_DIR}/tests/era_component.cpp ${PROJECT_SOURCE_DIR}/tests/era_component.rc)
    add_dependencies(era_component era_kernelx_imports)
    target_compile_options(era_component PRIVATE /GS- /Zl)
    target_link_libraries(era_component PRIVATE "${era_kernelx_lib}")
    target_link_options(era_component PRIVATE /NODEFAULTLIB /ENTRY:era_test_entry /SUBSYSTEM:CONSOLE
                        /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO)

    add_executable(era_suspend_component ${PROJECT_SOURCE_DIR}/tests/era_component.cpp)
    add_dependencies(era_suspend_component era_kernelx_imports)
    target_compile_definitions(era_suspend_component PRIVATE ERA_SUSPEND_FIXTURE)
    target_compile_options(era_suspend_component PRIVATE /GS- /Zl)
    target_link_libraries(era_suspend_component PRIVATE "${era_kernelx_lib}")
    target_link_options(era_suspend_component PRIVATE /NODEFAULTLIB /ENTRY:era_test_entry /SUBSYSTEM:CONSOLE
                        /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO)

    add_library(era_module_component SHARED ${PROJECT_SOURCE_DIR}/tests/era_component.cpp)
    add_dependencies(era_module_component era_kernelx_imports)
    target_compile_definitions(era_module_component PRIVATE ERA_MODULE_FIXTURE)
    target_compile_options(era_module_component PRIVATE /GS- /Zl)
    target_link_libraries(era_module_component PRIVATE "${era_kernelx_lib}")
    target_link_options(era_module_component PRIVATE /NODEFAULTLIB /ENTRY:era_test_dll_main
                        /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO)

    add_library(era_kernel_component SHARED ${PROJECT_SOURCE_DIR}/tests/era_kernel_component.cpp)
    target_compile_options(era_kernel_component PRIVATE /GS- /Zl)
    target_link_libraries(era_kernel_component PRIVATE ntdll)
    target_link_options(era_kernel_component PRIVATE /NODEFAULTLIB /ENTRY:era_kernel_main /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO
        /EXPORT:GetTickCount=era_kernel_answer /EXPORT:VirtualAlloc=era_kernel_answer /EXPORT:FlsAlloc=era_kernel_answer
        /EXPORT:FindClose=era_kernel_answer /EXPORT:CreateRemoteThread=era_kernel_answer /EXPORT:GetThreadPriority=era_kernel_started
        /EXPORT:HeapAlloc=NTDLL.RtlAllocateHeap)

    add_executable(era_tls_component ${PROJECT_SOURCE_DIR}/tests/era_tls_component.cpp)
    add_dependencies(era_tls_component era_kernelx_imports)
    target_compile_options(era_tls_component PRIVATE /GS- /Zl)
    target_link_libraries(era_tls_component PRIVATE "${era_kernelx_lib}")
    target_link_options(era_tls_component PRIVATE /NODEFAULTLIB /ENTRY:era_tls_entry /SUBSYSTEM:CONSOLE
                        /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO /INCLUDE:_tls_used)

    add_library(era_tls_module_component SHARED ${PROJECT_SOURCE_DIR}/tests/era_tls_module_component.cpp)
    target_compile_options(era_tls_module_component PRIVATE /GS- /Zl)
    target_link_options(era_tls_module_component PRIVATE /NODEFAULTLIB /ENTRY:era_tls_module_main /INCLUDE:_tls_used
                        /MANIFEST:NO /INCREMENTAL:NO /DYNAMICBASE /FIXED:NO)

    add_executable(xboxone_era_loader_tests ${PROJECT_SOURCE_DIR}/tests/era_loader_tests.cpp)
    add_dependencies(xboxone_era_loader_tests era_module_component era_tls_module_component era_kernel_component)
    target_link_libraries(xboxone_era_loader_tests PRIVATE xboxone_era)
    add_test(NAME era_graphics_stream_regressions COMMAND xboxone_era_loader_tests --graphics-stream)
    add_test(NAME era_transport_regressions COMMAND xboxone_era_loader_tests --game-transport)
    set_tests_properties(era_transport_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era;hle")
    set_tests_properties(era_graphics_stream_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era;graphics")
    add_test(NAME era_title_module_regressions COMMAND xboxone_era_loader_tests --title-modules $<TARGET_FILE:era_module_component>)
    set_tests_properties(era_title_module_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era")
    add_test(NAME era_title_kernel_regressions COMMAND xboxone_era_loader_tests --title-kernel $<TARGET_FILE:era_kernel_component>)
    set_tests_properties(era_title_kernel_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era")
    add_test(NAME era_module_tls_regressions COMMAND xboxone_era_loader_tests --tls-modules
             $<TARGET_FILE:era_tls_module_component> $<TARGET_FILE:era_tls_component>)
    set_tests_properties(era_module_tls_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era")
    add_executable(xboxone_era_memory_tests ${PROJECT_SOURCE_DIR}/tests/era_memory_tests.cpp)
    add_executable(xboxone_era_audio_tests ${PROJECT_SOURCE_DIR}/tests/era_audio_tests.cpp)
    target_link_libraries(xboxone_era_audio_tests PRIVATE xboxone_era)
    add_test(NAME era_audio_regressions COMMAND xboxone_era_audio_tests)
    set_tests_properties(era_audio_regressions PROPERTIES TIMEOUT 10 LABELS "windows;synthetic;era")
    target_link_libraries(xboxone_era_memory_tests PRIVATE xboxone_era)
    target_link_options(xboxone_era_memory_tests PRIVATE /HIGHENTROPYVA:NO)
    add_test(NAME era_memory_hardware COMMAND xboxone_era_memory_tests hardware)
    add_test(NAME era_memory_warp COMMAND xboxone_era_memory_tests warp)
    add_test(NAME era_large_buffer_hardware COMMAND xboxone_era_memory_tests hardware --large-buffer-ingress)
    add_test(NAME era_large_buffer_warp COMMAND xboxone_era_memory_tests warp --large-buffer-ingress)
    set_tests_properties(era_memory_hardware PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77 LABELS "windows;synthetic;era;hardware")
    set_tests_properties(era_memory_warp PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era;software-gpu")
    set_tests_properties(era_large_buffer_hardware PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77 LABELS "windows;synthetic;era;hardware")
    set_tests_properties(era_large_buffer_warp PROPERTIES TIMEOUT 45 LABELS "windows;synthetic;era;software-gpu")
    add_test(NAME era_loader_regressions COMMAND xboxone_era_loader_tests $<TARGET_FILE:era_component>
             $<TARGET_FILE:era_tls_component> $<TARGET_FILE:era_module_component>)
    set_tests_properties(era_loader_regressions PROPERTIES TIMEOUT 20 LABELS "windows;synthetic;era")
    add_test(NAME era_loader_warp_regressions COMMAND xboxone_era_loader_tests $<TARGET_FILE:era_component>
             $<TARGET_FILE:era_tls_component> $<TARGET_FILE:era_module_component> --warp)
    set_tests_properties(era_loader_warp_regressions PROPERTIES TIMEOUT 20 LABELS "windows;synthetic;era;software-gpu")
    add_executable(xboxone_era_storage_tests ${PROJECT_SOURCE_DIR}/tests/era_storage_tests.cpp)
    target_link_libraries(xboxone_era_storage_tests PRIVATE xboxone_era)
    add_test(NAME era_storage_regressions COMMAND xboxone_era_storage_tests)
    set_tests_properties(era_storage_regressions PROPERTIES TIMEOUT 15 LABELS "windows;synthetic;era")
    add_test(NAME era_storage_worker_regressions COMMAND xboxone_era_storage_tests --worker)
    add_test(NAME era_storage_worker_failure_regressions COMMAND xboxone_era_storage_tests --worker-failure)
    set_tests_properties(era_storage_worker_regressions era_storage_worker_failure_regressions PROPERTIES TIMEOUT 40 LABELS "windows;synthetic;era;storage")
    add_test(NAME era_storage_quota_regressions COMMAND xboxone_era_storage_tests --quota)
    set_tests_properties(era_storage_quota_regressions PROPERTIES TIMEOUT 120 LABELS "windows;synthetic;era;storage")
    add_test(NAME era_check_cli COMMAND xone-era check $<TARGET_FILE:era_component>)
    set_tests_properties(era_check_cli PROPERTIES TIMEOUT 10 PASS_REGULAR_EXPRESSION "resolved 2, unresolved 0")
    if(Python3_Interpreter_FOUND)
        add_test(NAME era_diagnostic_cli
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/era_cli_tests.py"
                    $<TARGET_FILE:xone-era> $<TARGET_FILE:era_component> $<TARGET_FILE:xboxone_era_loader_tests>)
        set_tests_properties(era_diagnostic_cli PROPERTIES TIMEOUT 20 LABELS "windows;synthetic;era")
    endif()
endif()
