# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# libvpx's VP9 decoder (UPSTREAM.md), built from its source with the configuration its own build
# would generate (config/, written by generate.sh): x86-64's with the SSE2, SSSE3 and AVX2 versions
# of the functions that have them in C (chosen at run time by what the processor has), other
# processors' with the C versions only.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(arch x86_64)
else()
    set(arch generic)
endif()
include(config/${arch}/sources.cmake)
set(sources ${BIWA_VPX_SOURCES_${arch}})
list(TRANSFORM sources PREPEND ${libvpx_SOURCE_DIR}/)
add_library(biwa_vpx STATIC ${sources} vpx_config.c)
target_include_directories(biwa_vpx SYSTEM PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/config/${arch} ${CMAKE_CURRENT_SOURCE_DIR}/config ${libvpx_SOURCE_DIR})
target_compile_options(biwa_vpx PRIVATE -w)  # libvpx's code, as libvpx builds it
foreach(source IN LISTS sources)
    if(source MATCHES "_ssse3\\.c$")
        set_source_files_properties(${source} PROPERTIES COMPILE_OPTIONS -mssse3)
    elseif(source MATCHES "_sse4\\.c$")
        set_source_files_properties(${source} PROPERTIES COMPILE_OPTIONS -msse4.1)
    elseif(source MATCHES "_avx2\\.c$")
        set_source_files_properties(${source} PROPERTIES COMPILE_OPTIONS -mavx2)
    endif()
endforeach()
if(WIN32)
    # libvpx's Win32 threads (vpx_util/vpx_pthread.h) use EBUSY without including errno.h.
    target_compile_options(biwa_vpx PRIVATE -include errno.h)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(biwa_vpx PUBLIC Threads::Threads)
endif()
