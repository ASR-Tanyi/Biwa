# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# Shaders (docs/design/07-shaders.md): a game's Maxwell code translated to SPIR-V by the shader
# recompiler ported from yuzu (third_party/yuzu).
biwa_add_module(shader LAYER 2
    SOURCES src/cache.cpp src/translate.cpp
    DEPS core
    LIBS biwa_yuzu_shader)

# The translator's ID in the shader cache (src/cache.cpp): a hash of every source the translation
# depends on, made again whenever one changes, so that no cache of a translator built from other
# sources (an older Biwa, or a change not yet committed) is ever read.
file(GLOB_RECURSE biwa_translator_sources CONFIGURE_DEPENDS
    ${PROJECT_SOURCE_DIR}/src/shader/src/*.cpp ${PROJECT_SOURCE_DIR}/src/shader/include/*.h
    ${PROJECT_SOURCE_DIR}/third_party/yuzu/src/* ${PROJECT_SOURCE_DIR}/third_party/yuzu/biwa/*)
# (A shader of the GPU's, src/gpu/src/shaders.inc: no part of the translator.)
list(FILTER biwa_translator_sources EXCLUDE REGEX "/host_shaders/")
list(APPEND biwa_translator_sources ${PROJECT_SOURCE_DIR}/cmake/Dependencies.cmake)  # sirit's version
list(SORT biwa_translator_sources)
list(JOIN biwa_translator_sources "\n" biwa_translator_list)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/translator_sources.txt CONTENT "${biwa_translator_list}\n" @ONLY)
set(biwa_translator_hash_source ${CMAKE_CURRENT_BINARY_DIR}/generated/translator_hash.cpp)
add_custom_command(OUTPUT ${biwa_translator_hash_source}
    COMMAND ${CMAKE_COMMAND} -DLIST=${CMAKE_CURRENT_BINARY_DIR}/translator_sources.txt -DROOT=${PROJECT_SOURCE_DIR}
            -DOUTPUT=${biwa_translator_hash_source} -DNAME=TranslatorSourceHash -DNAMESPACE=biwa::shader
            -P ${PROJECT_SOURCE_DIR}/cmake/BiwaSourceHash.cmake
    DEPENDS ${biwa_translator_sources} ${PROJECT_SOURCE_DIR}/cmake/BiwaSourceHash.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/translator_sources.txt
    COMMENT "Hashing the shader translator's sources"
    VERBATIM)
target_sources(biwa_shader PRIVATE ${biwa_translator_hash_source})
