# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Homebrew test programs (docs/design/09-testing-and-debugging.md): small AArch64 programs built
# with the same Clang (--target=aarch64-none-elf) and LLD, packed by guest_pack into a work folder
# and the test port (ports/test), lifted by `biwa build`, compiled by Ninja into lifted.a, and run
# by guest_<name>, which links that archive and compares the lifted run with the interpreter's.

get_filename_component(biwa_compiler_dir ${CMAKE_C_COMPILER} DIRECTORY)
find_program(BIWA_LLD NAMES ld.lld ld.lld-18 HINTS ${biwa_compiler_dir} /usr/lib/llvm-18/bin)
if(NOT BIWA_LLD OR NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(STATUS "Homebrew test programs: off (they need Clang and LLD)")
    return()
endif()

add_executable(guest_pack pack.cpp)
target_include_directories(guest_pack PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(guest_pack PRIVATE biwa::core LZ4::lz4)
biwa_warnings(guest_pack)

# The build runs the tools it makes (guest_pack, biwa, a guest program for its coverage) by their
# paths, through the emulator (Wine) when there is one.
# Not by target name: CMake puts a target's path in for its name only when not cross-compiling or
# with an emulator, and the llvm-mingw toolchain makes even a build on Windows a cross build.
set(run_built ${CMAKE_CROSSCOMPILING_EMULATOR})

set(guest_flags --target=aarch64-none-elf -mcpu=cortex-a57 -O2 -ffreestanding -fPIE -fno-stack-protector
    -funwind-tables -fno-omit-frame-pointer -Wall -Wextra -Werror)  # frame records, as the SDK's code has
set(guest_c_flags ${guest_flags} -std=c17)
# C++ with exceptions; the program brings its own runtime for them (unwind.c, cxa.c).
set(guest_cxx_flags ${guest_flags} -std=c++20 -fexceptions -fno-rtti -nostdinc++)
set(guest_link_flags -pie --no-dynamic-linker --hash-style=sysv --eh-frame-hdr --build-id=sha1
    -z max-page-size=0x1000 -z norelro --export-dynamic -e __module_start -T ${CMAKE_CURRENT_SOURCE_DIR}/link.ld)
if(BIWA_GUEST_OFFSET)
    set(guest_cflags -DBIWA_GUEST_OFFSET)
else()
    set(guest_cflags "")
endif()

# biwa_lifted_runner(<runner> <port> <work> [KEEP_COVERAGE] <depends...>): lifts the work folder with the port into
# <work>/build/lifted.a and links runner.cpp with it into <runner>.
# Builds a work folder with the test port as a player's build does: `target` runs biwa build and
# Ninja, which make ${work}/build/lifted.a and the game executable, linked with this build's runtime.
# (Ninja runs from here: under Wine, biwa.exe would look for a Windows Ninja.)
set(guest_game 0100000000001000${CMAKE_EXECUTABLE_SUFFIX})  # the test port's title ID
# The work folder's coverage/ is removed first: it holds what the tests' runs found, which would
# change what is lifted; KEEP_COVERAGE keeps it, for a build that is to read it.
function(biwa_lifted target port work)
    cmake_parse_arguments(PARSE_ARGV 3 ARG "KEEP_COVERAGE" "" "")
    set(lifted ${work}/build/lifted.a)
    set(logged ${CMAKE_COMMAND} -DLOG=${work}/build.log -P ${CMAKE_CURRENT_SOURCE_DIR}/logged.cmake --)
    set(clear ${CMAKE_COMMAND} -E rm -rf ${work}/coverage)
    if(ARG_KEEP_COVERAGE)
        set(clear ${CMAKE_COMMAND} -E true)
    endif()
    add_custom_command(OUTPUT ${lifted} ${work}/build/${guest_game}
        COMMAND ${clear}
        COMMAND ${CMAKE_COMMAND} -E rm -f ${work}/build.log
        COMMAND ${logged} ${run_built} $<TARGET_FILE:biwa> build --no-ninja --cc ${CMAKE_C_COMPILER}
                --cxx ${CMAKE_CXX_COMPILER} --ar ${CMAKE_AR} --cflags "${guest_cflags}" ${port} ${work}
        COMMAND ${logged} ${CMAKE_MAKE_PROGRAM} -C ${work}/build
        COMMAND ${CMAKE_COMMAND} -E touch ${lifted}
        DEPENDS biwa ${ARG_UNPARSED_ARGUMENTS}
        COMMENT "Lifting ${target}"
        VERBATIM)
    add_custom_target(${target} ALL DEPENDS ${lifted} ${work}/build/${guest_game})
endfunction()

function(biwa_lifted_runner runner port work)
    set(lifted ${work}/build/lifted.a)
    biwa_lifted(${runner}_lifted ${port} ${work} ${ARGN})
    add_executable(${runner} runner.cpp)
    add_dependencies(${runner} ${runner}_lifted)
    target_compile_definitions(${runner} PRIVATE BIWA_GUEST_NSO="${work}/exefs/main")
    target_link_libraries(${runner} PRIVATE ${lifted} biwa::rt biwa::lift)
    biwa_warnings(${runner})
endfunction()

# biwa_guest_program(<name> SOURCES <files...> [INTERPRETED <n>] [ARGS <runner arguments...>])
# guest.<name> runs the program lifted and on the interpreter; the lifted run must start the
# interpreter n times (0 by default). With n > 0, guest.<name>.relifted runs it again after a build
# that read the coverage of the first run: the interpreter must not start at all.
function(biwa_guest_program name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "INTERPRETED" "SOURCES;ARGS")
    if(NOT ARG_INTERPRETED)
        set(ARG_INTERPRETED 0)
    endif()
    set(dir ${CMAKE_CURRENT_BINARY_DIR}/${name})
    set(objects "")
    foreach(source crt0.S support.c ${ARG_SOURCES})
        set(object ${dir}/obj/${source}.o)
        if(source MATCHES "\\.cpp$")
            set(compile ${CMAKE_CXX_COMPILER} ${guest_cxx_flags})
        else()
            set(compile ${CMAKE_C_COMPILER} ${guest_c_flags})
        endif()
        add_custom_command(OUTPUT ${object}
            COMMAND ${compile} -c ${CMAKE_CURRENT_SOURCE_DIR}/${source} -o ${object}
            DEPENDS ${source} unwind.h
            COMMENT "Building guest object ${name}/${source}"
            VERBATIM)
        list(APPEND objects ${object})
    endforeach()
    add_custom_command(OUTPUT ${dir}/${name}.elf
        COMMAND ${BIWA_LLD} ${guest_link_flags} ${objects} -o ${dir}/${name}.elf
        DEPENDS ${objects} link.ld
        COMMENT "Linking guest program ${name}"
        VERBATIM)
    add_custom_command(OUTPUT ${dir}/work/exefs/main ${dir}/work/manifest.json ${dir}/port/port.json
        COMMAND ${run_built} $<TARGET_FILE:guest_pack> ${dir}/work ${PROJECT_SOURCE_DIR}/ports/test ${dir}/port
                main=${dir}/${name}.elf
        DEPENDS guest_pack ${dir}/${name}.elf ${PROJECT_SOURCE_DIR}/ports/test/port.json.in
        COMMENT "Packing guest program ${name}"
        VERBATIM)
    biwa_lifted_runner(guest_${name} ${dir}/port ${dir}/work ${dir}/work/exefs/main ${dir}/port/port.json)
    add_test(NAME guest.${name} COMMAND guest_${name} --interpreted ${ARG_INTERPRETED} ${ARG_ARGS})

    if(ARG_INTERPRETED GREATER 0)
        # A run's coverage, then a work folder with it, lifted again.
        set(relift ${dir}/relift)
        add_custom_command(OUTPUT ${relift}/exefs/main ${relift}/coverage/main.tsv
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${relift}
            COMMAND ${CMAKE_COMMAND} -E copy ${dir}/work/exefs/main ${relift}/exefs/main
            COMMAND ${CMAKE_COMMAND} -E copy ${dir}/work/manifest.json ${relift}/manifest.json
            COMMAND ${run_built} $<TARGET_FILE:guest_${name}> --interpreted ${ARG_INTERPRETED}
                    --coverage ${relift}/coverage > ${dir}/run.log
            DEPENDS guest_${name}
            COMMENT "Running guest program ${name} for its coverage"
            VERBATIM)
        biwa_lifted_runner(guest_${name}_relifted ${dir}/port ${relift} KEEP_COVERAGE ${relift}/exefs/main
            ${relift}/coverage/main.tsv ${dir}/port/port.json)
        add_test(NAME guest.${name}.relifted COMMAND guest_${name}_relifted --interpreted 0)
    endif()
endfunction()

biwa_guest_program(calls SOURCES calls.c)
biwa_guest_program(hidden SOURCES hidden.c INTERPRETED 1)
biwa_guest_program(longjmp SOURCES longjmp.c setjmp.S ARGS --most-guards 1)
biwa_guest_program(exceptions SOURCES exceptions.cpp cxa.c unwind.c unwind_install.S ARGS --most-guards 2)

# biwa_guest_game(<name> MAIN <source> [GPU] [COVERAGE <n>] [EXPECT <file>] [ROMFS <bytes>] [STOPS <case>...]): a game
# of two modules, built into a game executable by biwa build and Ninja and run as the runtime runs
# a game: the runtime maps them from the work folder and starts the main thread at rtld
# (boot_rtld.c), which finds main (<source>) with svcQueryMemory, relocates both, binds main's
# imports and calls it. The modules are shared objects, as the SDK's are. guest.<name> runs it with
# the lifted code, guest.<name>.interpreted on the interpreter alone. With EXPECT, it must also
# print what <file> gives as stop_<name> (check_stop.cmake). With STOPS, the game must stop
# instead, once per case: case n (from 1) runs with a work folder whose program ID ends in byte n,
# and guest.<name>.<case> (and .interpreted) check the exit code and the report against
# <name>_expect.cmake. With ROMFS, the work folder has a romfs.bin of that size (guest_pack's
# pattern, which fs_main.c checks). With GPU, the game needs a Vulkan device: without one it stops
# saying so, and the test is skipped. With COVERAGE, the lifted game starts the interpreter at n
# addresses: the build runs it once in a copy of the work folder (relift/), guest.<name>.coverage
# checks the n offsets it wrote to coverage/main.tsv as it found them, and guest.<name>.relifted runs
# the game built again from that folder, which must not start the interpreter at all.
set(game_link_flags -shared -Bsymbolic --hash-style=sysv --eh-frame-hdr --build-id=sha1 -z max-page-size=0x1000
    -z norelro -T ${CMAKE_CURRENT_SOURCE_DIR}/link.ld)
function(biwa_guest_game name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "GPU;AUDIO" "MAIN;EXPECT;ROMFS;COVERAGE" "STOPS")
    set(dir ${CMAKE_CURRENT_BINARY_DIR}/${name})
    set(modules "")
    foreach(module rtld main)
        if(module STREQUAL "rtld")
            set(source boot_rtld.c)
        else()
            set(source ${ARG_MAIN})
        endif()
        set(objects "")
        foreach(file crt0.S support.c ${source})
            set(object ${dir}/obj/${module}/${file}.o)
            add_custom_command(OUTPUT ${object}
                COMMAND ${CMAKE_C_COMPILER} ${guest_c_flags} -fPIC -c ${CMAKE_CURRENT_SOURCE_DIR}/${file} -o ${object}
                DEPENDS ${file} ipc.h nv.h nvn.h vi.h
                COMMENT "Building guest object ${name}/${module}/${file}"
                VERBATIM)
            list(APPEND objects ${object})
        endforeach()
        add_custom_command(OUTPUT ${dir}/${module}.elf
            COMMAND ${BIWA_LLD} ${game_link_flags} ${objects} -o ${dir}/${module}.elf
            DEPENDS ${objects} link.ld
            COMMENT "Linking guest module ${name}/${module}"
            VERBATIM)
        list(APPEND modules ${module}=${dir}/${module}.elf)
    endforeach()
    set(romfs "")
    if(ARG_ROMFS)
        set(romfs --romfs=${ARG_ROMFS})
    endif()
    add_custom_command(OUTPUT ${dir}/work/exefs/rtld ${dir}/work/exefs/main ${dir}/port/port.json
        COMMAND ${run_built} $<TARGET_FILE:guest_pack> ${dir}/work ${PROJECT_SOURCE_DIR}/ports/test ${dir}/port
                ${modules} ${romfs}
        DEPENDS guest_pack ${dir}/rtld.elf ${dir}/main.elf ${PROJECT_SOURCE_DIR}/ports/test/port.json.in
        COMMENT "Packing guest game ${name}"
        VERBATIM)
    biwa_lifted(guest_${name}_lifted ${dir}/port ${dir}/work ${dir}/work/exefs/rtld ${dir}/work/exefs/main
        ${dir}/port/port.json)
    set(game ${dir}/work/build/${guest_game})
    if(ARG_EXPECT)  # exit code 0, and the output <EXPECT> gives as stop_<name>
        set(check ${CMAKE_COMMAND} -DGAME=${game} -DWORK=${dir}/work -DCASE=${name} -DEXIT_CODE=0
            -DEXPECT=${CMAKE_CURRENT_SOURCE_DIR}/${ARG_EXPECT} "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}")
        add_test(NAME guest.${name} COMMAND ${check} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stop.cmake)
        add_test(NAME guest.${name}.interpreted
            COMMAND ${check} -DINTERP=--interp -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stop.cmake)
        return()
    endif()
    if(ARG_AUDIO)  # the run's audio output, checked by check_audio.cmake
        set(check ${CMAKE_COMMAND} -DGAME=${game} -DWORK=${dir}/work "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}")
        add_test(NAME guest.${name}
                 COMMAND ${check} -DWAV=${dir}/audio.wav -P ${CMAKE_CURRENT_SOURCE_DIR}/check_audio.cmake)
        add_test(NAME guest.${name}.interpreted COMMAND ${check} -DWAV=${dir}/audio-interpreted.wav -DINTERP=--interp
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/check_audio.cmake)
        set_tests_properties(guest.${name} guest.${name}.interpreted PROPERTIES RESOURCE_LOCK guest_${name}_work)
        return()
    endif()
    if(NOT ARG_STOPS)
        add_test(NAME guest.${name} COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${game} --headless ${dir}/work)
        add_test(NAME guest.${name}.interpreted COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR} ${game} --interp --headless
                 ${dir}/work)
        # Both runs share the work folder, and what the game keeps there (save/).
        set_tests_properties(guest.${name} guest.${name}.interpreted PROPERTIES RESOURCE_LOCK guest_${name}_work)
        if(ARG_GPU)
            set_tests_properties(guest.${name} guest.${name}.interpreted PROPERTIES
                SKIP_REGULAR_EXPRESSION "no Vulkan 1.3 device" ENVIRONMENT ${biwa_vulkan_test_environment})
        endif()
        if(ARG_COVERAGE)
            # A run in a copy of the work folder writes its coverage; the copy is built again with it.
            set(relift ${dir}/relift)
            add_custom_command(OUTPUT ${relift}/exefs/rtld ${relift}/exefs/main ${relift}/coverage/main.tsv
                COMMAND ${CMAKE_COMMAND} -E rm -rf ${relift}
                COMMAND ${CMAKE_COMMAND} -E copy_directory ${dir}/work/exefs ${relift}/exefs
                COMMAND ${CMAKE_COMMAND} -E copy_directory ${dir}/work/modules ${relift}/modules
                COMMAND ${CMAKE_COMMAND} -E copy ${dir}/work/manifest.json ${dir}/work/npdm.json ${relift}
                COMMAND ${run_built} ${game} --headless ${relift} > ${dir}/coverage_run.log 2>&1
                DEPENDS guest_${name}_lifted
                COMMENT "Running guest game ${name} for its coverage"
                VERBATIM)
            biwa_lifted(guest_${name}_relifted ${dir}/port ${relift} KEEP_COVERAGE ${relift}/exefs/rtld
                ${relift}/exefs/main ${relift}/coverage/main.tsv ${dir}/port/port.json)
            add_test(NAME guest.${name}.coverage COMMAND ${CMAKE_COMMAND} -DFILE=${relift}/coverage/main.tsv
                -DCOUNT=${ARG_COVERAGE} -DLOG=${dir}/coverage_run.log -P ${CMAKE_CURRENT_SOURCE_DIR}/check_coverage.cmake)
            add_test(NAME guest.${name}.relifted COMMAND ${CMAKE_CROSSCOMPILING_EMULATOR}
                ${relift}/build/${guest_game} --headless ${relift})
            set_tests_properties(guest.${name}.relifted PROPERTIES FAIL_REGULAR_EXPRESSION "the interpreter started")
        endif()
        return()
    endif()
    set(number 0)
    set(case_files "")
    foreach(case IN LISTS ARG_STOPS)
        math(EXPR number "${number} + 1")
        set(case_work ${dir}/work-${case})
        add_custom_command(OUTPUT ${case_work}/npdm.json
            COMMAND ${CMAKE_COMMAND} -DWORK=${dir}/work -DOUT=${case_work} -DNUMBER=${number}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/stop_work.cmake
            DEPENDS ${dir}/work/exefs/rtld ${dir}/work/exefs/main stop_work.cmake
            COMMENT "Making the work folder of ${name}.${case}"
            VERBATIM)
        list(APPEND case_files ${case_work}/npdm.json)
        set(check ${CMAKE_COMMAND} -DGAME=${game} -DWORK=${case_work} -DCASE=${case}
            -DEXPECT=${CMAKE_CURRENT_SOURCE_DIR}/${name}_expect.cmake "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}")
        add_test(NAME guest.${name}.${case} COMMAND ${check} -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stop.cmake)
        add_test(NAME guest.${name}.${case}.interpreted
            COMMAND ${check} -DINTERP=--interp -P ${CMAKE_CURRENT_SOURCE_DIR}/check_stop.cmake)
    endforeach()
    add_custom_target(guest_${name}_cases ALL DEPENDS ${case_files})
endfunction()

biwa_guest_game(boot MAIN boot_main.c)
biwa_guest_game(threads MAIN threads_main.c)
biwa_guest_game(sync MAIN sync_main.c)
biwa_guest_game(locks MAIN locks_main.c)
biwa_guest_game(arbiter MAIN arbiter_main.c)
biwa_guest_game(memory MAIN memory_main.c)
biwa_guest_game(ipc MAIN ipc_main.c EXPECT ipc_expect.cmake)
biwa_guest_game(services AUDIO MAIN services_main.c)
biwa_guest_game(fs MAIN fs_main.c ROMFS 1572864)
biwa_guest_game(hid MAIN hid_main.c)
biwa_guest_game(coverage MAIN hidden_main.c COVERAGE 1)
biwa_guest_game(nvn MAIN nvn_main.c)
biwa_guest_game(vi MAIN vi_main.c)
biwa_guest_game(gfx MAIN gfx_main.c GPU)
biwa_guest_game(stops MAIN stops_main.c
    STOPS lent no_access read_only break svc info thread panic port service command shared_twice transferred
          in_object shared_write nvn_unimplemented nvn_uninitialized vi_transact
          vi_binder)

# What the `dev` pre-release packs builds a game by itself. (Not under Wine, where biwa cannot start
# the host's Clang and Ninja, nor again for the sanitizers' libraries.)
if(NOT CMAKE_CROSSCOMPILING_EMULATOR AND NOT BIWA_SANITIZE)
    add_test(NAME package
        COMMAND ${CMAKE_COMMAND} -DBUILD=${CMAKE_BINARY_DIR} -DSOURCE=${PROJECT_SOURCE_DIR}
                -DOUT=${CMAKE_BINARY_DIR}/tests/package -DPORT=${CMAKE_CURRENT_BINARY_DIR}/boot/port
                -DWORK=${CMAKE_CURRENT_BINARY_DIR}/boot/work -DCC=${CMAKE_C_COMPILER} -DCXX=${CMAKE_CXX_COMPILER}
                -DAR=${CMAKE_AR} -DNINJA=${CMAKE_MAKE_PROGRAM} -DSUFFIX=${CMAKE_EXECUTABLE_SUFFIX}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/../package.cmake)
endif()
