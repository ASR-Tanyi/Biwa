# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Every third-party project is pinned by release and SHA-256 (docs/design/02-dependencies.md).
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

# Mbed TLS 3.6.8 (LTS): AES and SHA-256. Only the crypto library is built.
FetchContent_Declare(mbedtls
    URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
    URL_HASH SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
    EXCLUDE_FROM_ALL
    SYSTEM)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(mbedtls)

# LZ4 1.10.0: LZ4 blocks in NSO segments and compressed NCA sections. The library is one file,
# lib/lz4.c, built here; LZ4's own CMake project (under build/cmake) is not used.
FetchContent_Declare(lz4
    URL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
    URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(lz4)
add_library(biwa_lz4 STATIC ${lz4_SOURCE_DIR}/lib/lz4.c)
target_include_directories(biwa_lz4 SYSTEM PUBLIC ${lz4_SOURCE_DIR}/lib)
add_library(LZ4::lz4 ALIAS biwa_lz4)

# nlohmann/json 3.12.0: manifests, profiles, cache indexes.
FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
    EXCLUDE_FROM_ALL
    SYSTEM)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

# Capstone 5.0.9: disassembly in `biwa lift --explain`, and the reference disassembler the A64
# decoder is checked against in tests. Only its AArch64 part is built; the runtime never links it.
FetchContent_Declare(capstone
    URL https://github.com/capstone-engine/capstone/releases/download/5.0.9/capstone-5.0.9.tar.xz
    URL_HASH SHA256=1b70351879f6998998ebcbe09bd5f3c5e27127e985af14722cbe52c11c35178e
    EXCLUDE_FROM_ALL
    SYSTEM)
set(CAPSTONE_ARCHITECTURE_DEFAULT OFF CACHE BOOL "" FORCE)
set(CAPSTONE_ARM64_SUPPORT ON CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CAPSTONE_BUILD_CSTOOL OFF CACHE BOOL "" FORCE)
set(CAPSTONE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(capstone)

if(BIWA_BUILD_TESTS)
    # GoogleTest 1.18.0
    FetchContent_Declare(googletest
        URL https://github.com/google/googletest/releases/download/v1.18.0/googletest-1.18.0.tar.gz
        URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
        EXCLUDE_FROM_ALL
        SYSTEM)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    include(GoogleTest)

    if(BIWA_UNICORN)
        # Unicorn 2.1.4: the reference CPU the A64 semantics are compared with. Tests only, Linux
        # only. The PyPI source package carries the C sources under src/ (no release asset).
        FetchContent_Declare(unicorn
            URL https://files.pythonhosted.org/packages/b2/1b/b4248aa8422e86de690cf8e85cf8feae4c33405a097d1ebe71570bdaa6f5/unicorn-2.1.4.tar.gz
            URL_HASH SHA256=00567a70e323f749b419cd86bee4f9115beab7ebba32194581c090cbb7c59cff
            SOURCE_SUBDIR src
            EXCLUDE_FROM_ALL
            SYSTEM)
        set(UNICORN_ARCH "aarch64" CACHE STRING "" FORCE)
        set(UNICORN_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(UNICORN_INSTALL OFF CACHE BOOL "" FORCE)
        set(UNICORN_LEGACY_STATIC_ARCHIVE OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(unicorn)
    endif()
endif()
