# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Homebrew test programs (docs/design/09-testing-and-debugging.md): small AArch64 programs built
# with the same Clang (--target=aarch64-none-elf) and LLD, packed by guest_pack into a work folder
# and the test port (ports/test), lifted by `biwa build`, compiled by Ninja into lifted.a, and run
# by guest_<name>, which links that archive and compares the lifted run with the interpreter's.

find_program(BIWA_LLD NAMES ld.lld ld.lld-18 HINTS /usr/lib/llvm-18/bin)
if(NOT BIWA_LLD OR NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(STATUS "Homebrew test programs: off (they need Clang and LLD)")
    return()
endif()

add_executable(guest_pack pack.cpp)
target_include_directories(guest_pack PRIVATE ${PROJECT_SOURCE_DIR}/tests)
target_link_libraries(guest_pack PRIVATE biwa::core LZ4::lz4)
biwa_warnings(guest_pack)

set(guest_flags --target=aarch64-none-elf -mcpu=cortex-a57 -O2 -ffreestanding -fPIE -fno-stack-protector
    -funwind-tables -std=c17 -Wall -Wextra -Werror)
set(guest_link_flags -pie --no-dynamic-linker --hash-style=sysv --eh-frame-hdr --build-id=sha1
    -z max-page-size=0x1000 -z norelro --export-dynamic -e __module_start -T ${CMAKE_CURRENT_SOURCE_DIR}/link.ld)
if(BIWA_GUEST_OFFSET)
    set(guest_cflags -DBIWA_GUEST_OFFSET)
else()
    set(guest_cflags "")
endif()

# biwa_guest_program(<name> SOURCES <files...> [ARGS <runner arguments...>])
function(biwa_guest_program name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "" "SOURCES;ARGS")
    set(dir ${CMAKE_CURRENT_BINARY_DIR}/${name})
    set(objects "")
    foreach(source crt0.S support.c ${ARG_SOURCES})
        set(object ${dir}/obj/${source}.o)
        add_custom_command(OUTPUT ${object}
            COMMAND ${CMAKE_C_COMPILER} ${guest_flags} -c ${CMAKE_CURRENT_SOURCE_DIR}/${source} -o ${object}
            DEPENDS ${source}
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
        COMMAND guest_pack ${dir}/${name}.elf ${dir}/work ${PROJECT_SOURCE_DIR}/ports/test ${dir}/port
        DEPENDS guest_pack ${dir}/${name}.elf ${PROJECT_SOURCE_DIR}/ports/test/port.json.in
        COMMENT "Packing guest program ${name}"
        VERBATIM)
    set(lifted ${dir}/work/build/lifted.a)
    add_custom_command(OUTPUT ${lifted}
        COMMAND biwa build --cc ${CMAKE_C_COMPILER} --ar ${CMAKE_AR} --cflags "${guest_cflags}"
                ${dir}/port ${dir}/work > ${dir}/build.log
        COMMAND ${CMAKE_MAKE_PROGRAM} -C ${dir}/work/build >> ${dir}/build.log
        COMMAND ${CMAKE_COMMAND} -E touch ${lifted}
        DEPENDS biwa ${dir}/work/exefs/main ${dir}/port/port.json
        COMMENT "Lifting guest program ${name}"
        VERBATIM)
    add_custom_target(guest_${name}_lifted DEPENDS ${lifted})

    add_executable(guest_${name} runner.cpp)
    add_dependencies(guest_${name} guest_${name}_lifted)
    target_compile_definitions(guest_${name} PRIVATE BIWA_GUEST_NSO="${dir}/work/exefs/main")
    target_link_libraries(guest_${name} PRIVATE ${lifted} biwa::rt biwa::lift)
    biwa_warnings(guest_${name})
    add_test(NAME guest.${name} COMMAND guest_${name} ${ARG_ARGS})
endfunction()

biwa_guest_program(calls SOURCES calls.c)
