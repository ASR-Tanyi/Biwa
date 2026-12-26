# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# What the `biwa` component installs, which the `dev` pre-release packs: all that `biwa build` needs
# but the compiler, wherever it is put (docs/design/01-build-and-toolchain.md, "How a game is built"):
#   bin/       biwa (and its PDB on Windows)
#   include/   the C headers of lifted code and of ports' hooks
#   lib/       the runtime's libraries, and biwa-runtime.rsp, the link line that names them
#   licenses/  the licences of what those binaries hold
# The build folder has the same bin, include and lib, so biwa finds them the same way in both.

install(TARGETS biwa RUNTIME DESTINATION bin COMPONENT biwa)
if(WIN32)
    install(FILES ${CMAKE_BINARY_DIR}/bin/biwa.pdb DESTINATION bin COMPONENT biwa OPTIONAL)
endif()
install(DIRECTORY ${CMAKE_BINARY_DIR}/include/ DESTINATION include COMPONENT biwa)
install(FILES ${BIWA_RUNTIME_RSP} DESTINATION lib COMPONENT biwa)
foreach(library IN LISTS BIWA_RUNTIME_LIBRARIES)
    install(FILES $<TARGET_LINKER_FILE:${library}> DESTINATION lib COMPONENT biwa)
endforeach()

install(FILES ${PROJECT_SOURCE_DIR}/LICENSE ${PROJECT_SOURCE_DIR}/README.md DESTINATION . COMPONENT biwa)
function(biwa_install_licence name file)
    if(NOT EXISTS ${file})
        message(FATAL_ERROR "no licence of ${name} at ${file}")
    endif()
    install(FILES ${file} DESTINATION licenses RENAME ${name}.txt COMPONENT biwa)
endfunction()
biwa_install_licence(boost ${boost_SOURCE_DIR}/LICENSE_1_0.txt)
biwa_install_licence(capstone ${capstone_SOURCE_DIR}/LICENSE.TXT)
biwa_install_licence(capstone-llvm ${capstone_SOURCE_DIR}/LICENSE_LLVM.TXT)
biwa_install_licence(dejavu ${dejavu_SOURCE_DIR}/LICENSE)
biwa_install_licence(dynarmic ${PROJECT_SOURCE_DIR}/third_party/dynarmic/LICENSE.txt)
biwa_install_licence(fmt ${fmt_SOURCE_DIR}/LICENSE)
biwa_install_licence(imgui ${imgui_SOURCE_DIR}/LICENSE.txt)
biwa_install_licence(libvpx ${PROJECT_SOURCE_DIR}/third_party/libvpx/LICENSE)
biwa_install_licence(libvpx-patents ${PROJECT_SOURCE_DIR}/third_party/libvpx/PATENTS)
biwa_install_licence(lz4 ${lz4_SOURCE_DIR}/lib/LICENSE)
biwa_install_licence(mbedtls ${mbedtls_SOURCE_DIR}/LICENSE)
biwa_install_licence(nanosvg ${nanosvg_SOURCE_DIR}/LICENSE.txt)
biwa_install_licence(nlohmann-json ${nlohmann_json_SOURCE_DIR}/LICENSE.MIT)
biwa_install_licence(opus ${opus_SOURCE_DIR}/COPYING)
biwa_install_licence(sdl2 ${sdl2_SOURCE_DIR}/LICENSE.txt)
biwa_install_licence(sirit ${sirit_SOURCE_DIR}/LICENSE.txt)
biwa_install_licence(spirv-headers ${spirv_headers_SOURCE_DIR}/LICENSE)
biwa_install_licence(stb ${stb_SOURCE_DIR}/LICENSE)
biwa_install_licence(vma ${vma_SOURCE_DIR}/LICENSE.txt)
biwa_install_licence(volk ${volk_SOURCE_DIR}/LICENSE.md)
biwa_install_licence(vulkan-headers ${vulkan_headers_SOURCE_DIR}/LICENSE.md)
biwa_install_licence(xxhash ${xxhash_SOURCE_DIR}/LICENSE)
install(DIRECTORY ${PROJECT_SOURCE_DIR}/third_party/yuzu/LICENSES/ DESTINATION licenses/yuzu COMPONENT biwa)
