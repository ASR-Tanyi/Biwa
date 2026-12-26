# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

cmake_minimum_required(VERSION 3.28)
project(Biwa VERSION 0.0.1 LANGUAGES C CXX)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Biwa builds with Clang only (docs/design/01-build-and-toolchain.md); "
                        "found C: ${CMAKE_C_COMPILER_ID}, C++: ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)  # generated code uses Clang's GNU extensions
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

option(BIWA_BUILD_TESTS "Build Biwa's tests" ON)

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(BiwaOptions)
include(BiwaModule)
include(BiwaFormat)
include(BiwaTidy)
include(Dependencies)

add_subdirectory(third_party/yuzu)
add_subdirectory(third_party/libvpx)

add_subdirectory(src)
include(BiwaPackage)

if(BIWA_BUILD_TESTS)
    if(CMAKE_CROSSCOMPILING AND NOT CMAKE_HOST_WIN32 AND NOT BIWA_WINE)
        message(FATAL_ERROR "A cross build's tests run under Wine, which was not found: install it, or build "
                            "without the tests (-DBIWA_BUILD_TESTS=OFF, the *-notests presets)")
    endif()
    enable_testing()
    add_subdirectory(tests)
endif()
