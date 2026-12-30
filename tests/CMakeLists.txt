# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# biwa_add_test(<name> SOURCES <files...> DEPS <modules...> [ENVIRONMENT <VAR=value>])
# A GoogleTest executable linked with the named Biwa modules. Tests are listed when ctest
# runs (PRE_TEST), so cross builds do not run Wine while building.
function(biwa_add_test name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "ENVIRONMENT" "SOURCES;DEPS")
    add_executable(${name} ${ARG_SOURCES})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})  # "support/..."
    list(TRANSFORM ARG_DEPS PREPEND biwa::)
    target_link_libraries(${name} PRIVATE ${ARG_DEPS} GTest::gtest_main)
    biwa_warnings(${name})
    set(properties "")
    if(ARG_ENVIRONMENT)
        set(properties PROPERTIES ENVIRONMENT ${ARG_ENVIRONMENT})
    endif()
    gtest_discover_tests(${name} DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 120 ${properties})  # Wine can start slowly
endfunction()

# Tests that use a Vulkan device keep its driver loaded until they end. The Vulkan loader unloads
# the driver in vkDestroyInstance; LeakSanitizer then finds what the driver's threads allocated
# without the pointers to it, which lived in the driver's memory, and reports it as leaked (as it does
# what lavapipe keeps of an AMD CPU's caches). Biwa's own leak checks stay as they are.
set(biwa_vulkan_test_environment VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING=1)

biwa_add_test(core_test
    SOURCES core/error_test.cpp core/file_test.cpp core/json_test.cpp core/log_test.cpp core/record_file_test.cpp
            core/sha256_test.cpp core/version_test.cpp
    DEPS core)
target_compile_definitions(core_test PRIVATE BIWA_TEST_PROJECT_VERSION="${PROJECT_VERSION}")

biwa_add_test(a64_test
    SOURCES a64/capstone_test.cpp a64/decoder_test.cpp a64/fast_test.cpp a64/guest_offset_test.cpp a64/interpreter_test.cpp
            a64/lowering_test.cpp a64/sem_c_test.c a64/sweep.cpp
    DEPS a64)
target_link_libraries(a64_test PRIVATE capstone_static)

if(BIWA_UNICORN)
    # The reference CPU harness and the tests that compare with it.
    biwa_add_test(a64_unicorn_test
        SOURCES a64/cpu_state.cpp a64/memory_rig.cpp a64/program_test.cpp a64/semantics_test.cpp a64/unicorn_cpu.cpp
                a64/unicorn_test.cpp
        DEPS a64)
    target_link_libraries(a64_unicorn_test PRIVATE unicorn)
endif()

if(NOT CMAKE_CROSSCOMPILING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Lifted code against the interpreter: a64_lowered_gen writes every lowered form as C, built
    # with the flags of lifted code (docs/design/01-build-and-toolchain.md), at the fixed guest
    # address the cases expect (Linux mmap).
    add_executable(a64_lowered_gen a64/lowered_gen.cpp)
    target_include_directories(a64_lowered_gen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(a64_lowered_gen PRIVATE biwa::a64)
    biwa_warnings(a64_lowered_gen)
    set(lowered_cases
        ${CMAKE_CURRENT_BINARY_DIR}/lowered_cases.c ${CMAKE_CURRENT_BINARY_DIR}/lowered_sequences.c
        ${CMAKE_CURRENT_BINARY_DIR}/lowered_fast_cases.c ${CMAKE_CURRENT_BINARY_DIR}/lowered_fast_sequences.c
        ${CMAKE_CURRENT_BINARY_DIR}/lowered_local_cases.c ${CMAKE_CURRENT_BINARY_DIR}/lowered_local_cases_2.c
        ${CMAKE_CURRENT_BINARY_DIR}/lowered_local_sequences.c ${CMAKE_CURRENT_BINARY_DIR}/lowered_local_fast_sequences.c)
    add_custom_command(OUTPUT ${lowered_cases}
        COMMAND a64_lowered_gen ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS a64_lowered_gen
        COMMENT "Writing the lowered forms as C"
        VERBATIM)
    set_source_files_properties(${lowered_cases} PROPERTIES
        COMPILE_OPTIONS "-O2;-march=x86-64-v3;-fno-strict-aliasing;-fexceptions;-w")
    biwa_add_test(a64_differential_test
        SOURCES a64/differential_test.cpp a64/cpu_state.cpp ${lowered_cases}
        DEPS a64)

    # The emitter end to end: lift_emit_gen writes a test program's functions as C, built with the
    # flags of lifted code and run against the interpreter at the program's fixed address.
    add_executable(lift_emit_gen lift/emit_gen.cpp lift/emit_program.cpp)
    target_include_directories(lift_emit_gen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(lift_emit_gen PRIVATE biwa::lift)
    biwa_warnings(lift_emit_gen)
    set(emitted ${CMAKE_CURRENT_BINARY_DIR}/emitted_strict.c ${CMAKE_CURRENT_BINARY_DIR}/emitted_fast.c
        ${CMAKE_CURRENT_BINARY_DIR}/emitted_locals_strict.c ${CMAKE_CURRENT_BINARY_DIR}/emitted_locals_fast.c)
    add_custom_command(OUTPUT ${emitted}
        COMMAND lift_emit_gen ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS lift_emit_gen
        COMMENT "Writing the emitter's test program as C"
        VERBATIM)
    # With the project's warnings as errors, but for GNU C (the emitter's `return f(c, ret);` in a
    # void function), functions that never read `ret`, and negative offsets as the lowering writes
    # them (`sem_address(sp, -32)`; lifted code is not built with -Wsign-conversion either).
    set_source_files_properties(${emitted} PROPERTIES
        COMPILE_OPTIONS
        "-O2;-march=x86-64-v3;-fno-strict-aliasing;-fexceptions;-Wno-pedantic;-Wno-unused-parameter;-Wno-sign-conversion")
    biwa_add_test(lift_emit_test
        SOURCES lift/emit_e2e_test.cpp lift/emit_program.cpp ${emitted}
        DEPS lift)
    # The runtime's dispatch with the same lifted code.
    biwa_add_test(rt_lifted_test
        SOURCES rt/lifted_test.cpp lift/emit_program.cpp ${emitted}
        DEPS lift rt)

endif()

# The full 2^32 comparison with Capstone; run by hand (it takes minutes).
add_executable(a64_sweep a64/sweep_main.cpp a64/sweep.cpp)
target_include_directories(a64_sweep PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(a64_sweep PRIVATE biwa::a64 capstone_static)
biwa_warnings(a64_sweep)

biwa_add_test(cli_test SOURCES cli/build_test.cpp cli/extract_test.cpp cli/lift_test.cpp cli/run_test.cpp DEPS cli)
target_link_libraries(cli_test PRIVATE LZ4::lz4)  # the builders compress test data
target_compile_definitions(cli_test PRIVATE BIWA_TEST_AR="${CMAKE_AR}")  # for biwa build's archive

# The GPU on whatever Vulkan device the machine has (lavapipe in CI); tests that need one skip
# without it.
biwa_add_test(gpu_test
    SOURCES gpu/block_linear_test.cpp gpu/device_test.cpp gpu/draw_test.cpp gpu/present_test.cpp gpu/submit_test.cpp
            gpu/cache_test.cpp gpu/compute_test.cpp gpu/texture_test.cpp gpu/translated_draw_test.cpp
    DEPS gpu shader platform
    ENVIRONMENT ${biwa_vulkan_test_environment})
target_include_directories(gpu_test PRIVATE ${PROJECT_SOURCE_DIR}/src/gpu/src)  # "shaders.h"
target_compile_definitions(gpu_test PRIVATE BIWA_SOURCES="${PROJECT_SOURCE_DIR}")

biwa_add_test(window_test SOURCES window/editor_test.cpp window/input_test.cpp window/window_test.cpp DEPS window)
target_include_directories(window_test PRIVATE ${PROJECT_SOURCE_DIR}/src/window/src)  # "editor.h"
target_link_libraries(window_test PRIVATE biwa_imgui)

biwa_add_test(shader_test
    SOURCES shader/cache_test.cpp shader/translate_test.cpp
    DEPS shader platform)

biwa_add_test(lift_test
    SOURCES lift/emit_program.cpp lift/emit_test.cpp lift/entries_test.cpp lift/functions_test.cpp
            lift/link_test.cpp lift/module_test.cpp lift/port_test.cpp
    DEPS lift)

biwa_add_test(platform_test
    SOURCES platform/fault_test.cpp platform/process_test.cpp platform/thread_test.cpp platform/virtual_memory_test.cpp
    DEPS platform)

biwa_add_test(rt_address_space_test
    SOURCES rt/address_space_test.cpp rt/kernel_test.cpp rt/kernel_memory_test.cpp rt/loader_test.cpp rt/nvn_test.cpp
            rt/report_test.cpp
    DEPS rt
    ENVIRONMENT ${biwa_vulkan_test_environment})
target_include_directories(rt_address_space_test PRIVATE ${PROJECT_SOURCE_DIR}/src/rt/src)  # "nvn/state.h"

biwa_add_test(rt_test
    SOURCES rt/audio_test.cpp rt/controller_applet_test.cpp rt/coverage_test.cpp rt/dispatch_test.cpp rt/handles_test.cpp rt/hipc_test.cpp
            rt/lm_test.cpp rt/memory_map_test.cpp rt/movie_test.cpp rt/save_folder_test.cpp rt/settings_test.cpp
            rt/video_test.cpp
    DEPS rt)
target_include_directories(rt_test PRIVATE ${PROJECT_SOURCE_DIR}/src/rt/src)  # "services/services.h"

biwa_add_test(nx_test
    SOURCES nx/bucket_tree_test.cpp nx/compressed_test.cpp nx/content_test.cpp nx/crypto_test.cpp
            nx/hash_test.cpp nx/keys_test.cpp nx/meta_test.cpp nx/nca_test.cpp nx/npdm_test.cpp
            nx/nso_test.cpp nx/package_test.cpp nx/patch_test.cpp nx/pfs0_test.cpp nx/romfs_test.cpp nx/section_test.cpp
            nx/storage_test.cpp nx/ticket_test.cpp
    DEPS nx)
target_link_libraries(nx_test PRIVATE LZ4::lz4)  # the builders compress test data

# The homebrew test programs: on x86-64 Linux, and on Windows (natively, or cross-built and run
# under Wine).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND CMAKE_SYSTEM_NAME MATCHES "Linux|Windows")
    add_subdirectory(guest)
endif()
