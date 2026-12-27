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

# DejaVu Sans 2.37: the runtime's stand-in for the console's shared fonts (pl:u, docs/design/
# 05-runtime-os.md), which are system data Biwa does not ship. Only DejaVuSans.ttf is used; the
# runtime carries it (cmake/BiwaEmbed.cmake).
FetchContent_Declare(dejavu
    URL https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-2.37.tar.bz2
    URL_HASH SHA256=fa9ca4d13871dd122f61258a80d01751d603b4d3ee14095d65453b4e846e17d7
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(dejavu)
set(BIWA_STANDARD_FONT ${dejavu_SOURCE_DIR}/ttf/DejaVuSans.ttf)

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

# SDL 2.32.10: the game's window, its Vulkan surface, the keyboard, mouse and game controllers the
# runtime reads as the players' controllers, the key-map editor's window, and the audio device
# (src/window). Built static, with only what that needs: video, events, the Vulkan surface, the
# software renderer (the editor's), joysticks with SDL's game controller mappings (XInput, RawInput,
# Windows.Gaming.Input and HIDAPI's drivers on Windows; the virtual joystick tests use), the host's
# languages and audio; no haptics (controllers rumble without). Audio on Windows through WASAPI (WinMM as SDL's fallback). On Linux, besides the offscreen
# and dummy drivers tests use: X11 for the window (Wayland desktops run it through XWayland), and
# PulseAudio (which PipeWire desktops serve too) or ALSA for sound, each loaded when the game starts
# (SDL's *_SHARED defaults), so a machine without them still runs Biwa, windowless and silent.
FetchContent_Declare(sdl2
    URL https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-2.32.10.tar.gz
    URL_HASH SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
    EXCLUDE_FROM_ALL
    SYSTEM)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
set(SDL_WERROR OFF CACHE BOOL "" FORCE)
foreach(subsystem HAPTIC POWER SENSOR MISC)
    set(SDL_${subsystem} OFF CACHE BOOL "" FORCE)
endforeach()
set(SDL_OPENGL OFF CACHE BOOL "" FORCE)
set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
set(SDL_DIRECTX OFF CACHE BOOL "" FORCE)
set(SDL_RENDER_D3D OFF CACHE BOOL "" FORCE)
set(SDL_VULKAN ON CACHE BOOL "" FORCE)
foreach(subsystem LOCALE RENDER JOYSTICK HIDAPI HIDAPI_JOYSTICK VIRTUAL_JOYSTICK)
    set(SDL_${subsystem} ON CACHE BOOL "" FORCE)
endforeach()
set(SDL_HIDAPI_LIBUSB OFF CACHE BOOL "" FORCE)
set(SDL_AUDIO ON CACHE BOOL "" FORCE)
set(SDL_DISKAUDIO OFF CACHE BOOL "" FORCE)
if(NOT WIN32)
    foreach(driver WAYLAND KMSDRM VIVANTE RPI JACK ESD PIPEWIRE ARTS NAS SNDIO OSS FUSIONSOUND LIBSAMPLERATE LIBUDEV)
        set(SDL_${driver} OFF CACHE BOOL "" FORCE)
    endforeach()
    foreach(driver X11 PULSEAUDIO ALSA)
        set(SDL_${driver} ON CACHE BOOL "" FORCE)
    endforeach()
endif()
FetchContent_MakeAvailable(sdl2)

# Dear ImGui 1.93.1: the key-map editor's window (src/window), drawn with SDL's renderer. Built static:
# the library with its SDL 2 and SDL_Renderer 2 backends, without its Win32 functions (SDL gives the
# clipboard; nothing opens a shell).
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG 1ddd7ee13d12cf2663ca175141e38398fab39711  # v1.93.1
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(imgui)
add_library(biwa_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer2.cpp)
target_include_directories(biwa_imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(biwa_imgui PUBLIC IMGUI_DISABLE_WIN32_FUNCTIONS IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
target_link_libraries(biwa_imgui PUBLIC SDL2::SDL2-static)

# nanosvg (2026-07-10): the key-map editor's controller picture, parsed and rasterized (src/window,
# which compiles its implementation). Header-only, with no releases, so pinned to a commit; only
# fetched, not its own CMake project (SOURCE_SUBDIR names no CMakeLists.txt).
FetchContent_Declare(nanosvg
    GIT_REPOSITORY https://github.com/memononen/nanosvg.git
    GIT_TAG 239e102ec2c691f2902e20ace2ed36ee4a35cfe6
    SOURCE_SUBDIR none
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(nanosvg)
add_library(biwa_nanosvg INTERFACE)
target_include_directories(biwa_nanosvg SYSTEM INTERFACE ${nanosvg_SOURCE_DIR}/src)

# stb (2026): stb_image, which reads a game's icon, a JPEG, for the game executable's (src/tools/biwa,
# which compiles its implementation). Header-only, with no releases, so pinned to a commit.
FetchContent_Declare(stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 21866938dc8288aec83f31bb02e655a0d3847cd7
    SOURCE_SUBDIR none
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(stb)
add_library(biwa_stb INTERFACE)
target_include_directories(biwa_stb SYSTEM INTERFACE ${stb_SOURCE_DIR})

# libopus 1.5.2: Opus decoding for hwopus (src/rt). Built static, the decoder's library only: no
# programs, tests, installation or the 1.5 deep-learning extensions (DRED, OSCE). Release asset
# opus-1.5.2.tar.gz.
FetchContent_Declare(opus
    URL https://github.com/xiph/opus/releases/download/v1.5.2/opus-1.5.2.tar.gz
    URL_HASH SHA256=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
    EXCLUDE_FROM_ALL
    SYSTEM)
foreach(option BUILD_SHARED_LIBRARY BUILD_TESTING BUILD_PROGRAMS INSTALL_PKG_CONFIG_MODULE INSTALL_CMAKE_CONFIG_MODULE
               DRED OSCE STACK_PROTECTOR FORTIFY_SOURCE)
    set(OPUS_${option} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_MakeAvailable(opus)

# Vulkan-Headers and volk at Vulkan SDK 1.4.363.0: the Vulkan API, and loading its entry points
# from the driver when the game first needs them (no import library: an executable starts on a
# machine without Vulkan and says so only then). Neither publishes release files, so each is cloned
# at its tag, and the commit that comes out must be the one pinned here.
find_package(Git REQUIRED)
function(biwa_check_commit name commit)
    string(TOUPPER ${name} upper)
    if(FETCHCONTENT_SOURCE_DIR_${upper})
        return()  # a local copy, chosen by whoever configures
    endif()
    execute_process(COMMAND ${GIT_EXECUTABLE} -C ${${name}_SOURCE_DIR} rev-parse HEAD
        OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE result)
    if(NOT result EQUAL 0 OR NOT head STREQUAL commit)
        message(FATAL_ERROR "${name}: checked out '${head}', not the pinned commit ${commit}")
    endif()
endfunction()

FetchContent_Declare(vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG vulkan-sdk-1.4.363.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR none  # the headers only, not its CMake project
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(vulkan_headers)
biwa_check_commit(vulkan_headers 6802bb4733b63ed5efd3adb308a6c885ef180ea1)
add_library(biwa_vulkan_headers INTERFACE)
target_include_directories(biwa_vulkan_headers SYSTEM INTERFACE ${vulkan_headers_SOURCE_DIR}/include)

FetchContent_Declare(volk
    GIT_REPOSITORY https://github.com/zeux/volk.git
    GIT_TAG vulkan-sdk-1.4.363.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR none  # volk.c is built here
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(volk)
biwa_check_commit(volk 54fc0d7a72887cbfc5b030d26897b2b40ac53fb8)
add_library(biwa_volk STATIC ${volk_SOURCE_DIR}/volk.c)
target_include_directories(biwa_volk SYSTEM PUBLIC ${volk_SOURCE_DIR})
target_link_libraries(biwa_volk PUBLIC biwa_vulkan_headers ${CMAKE_DL_LIBS})

# Vulkan Memory Allocator 3.3.0: images and buffers share blocks of the device's memory (src/gpu,
# which compiles its implementation). Header-only; it publishes no release files.
FetchContent_Declare(vma
    GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git
    GIT_TAG v3.3.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR none
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(vma)
biwa_check_commit(vma 1d8f600fd424278486eade7ed3e877c99f0846b1)
add_library(biwa_vma INTERFACE)
target_include_directories(biwa_vma SYSTEM INTERFACE ${vma_SOURCE_DIR}/include)
target_compile_definitions(biwa_vma INTERFACE VMA_STATIC_VULKAN_FUNCTIONS=0 VMA_DYNAMIC_VULKAN_FUNCTIONS=1)
target_link_libraries(biwa_vma INTERFACE biwa_vulkan_headers)

# xxHash 0.8.3: XXH3, which src/gpu hashes textures' storage with to see whether it changed.
# Header-only as used (XXH_INLINE_ALL), its vectors those the build's flags allow. It publishes no
# release files.
FetchContent_Declare(xxhash
    GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
    GIT_TAG v0.8.3
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR none
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(xxhash)
biwa_check_commit(xxhash e626a72bc2321cd320e953a0ccf1584cad60f363)
add_library(biwa_xxhash INTERFACE)
target_include_directories(biwa_xxhash SYSTEM INTERFACE ${xxhash_SOURCE_DIR})

# libvpx 1.17.0: the VP9 decoder, for movies (src/rt). It publishes no release files either. Its own
# build (configure, make) is not used: third_party/libvpx builds the decoder from this source.
FetchContent_Declare(libvpx
    GIT_REPOSITORY https://github.com/webmproject/libvpx.git
    GIT_TAG v1.17.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR none
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(libvpx)
biwa_check_commit(libvpx 6df3ec34557879fff673706f4a1d9fbd0f3a6f0e)

# The ported shader recompiler's dependencies (third_party/yuzu/UPSTREAM.md): fmt 12.1.0, Boost's
# Container and Intrusive libraries (1.84.0, from the full release: Boost's CMake builds only those
# two and what they need), and sirit, its SPIR-V emitter, with the SPIRV-Headers commit sirit pins.
# sirit is its author's master (7b9a59b): yuzu pinned ab75463, a merge only in yuzu's own fork, now
# gone, which differs by two subgroup instructions the recompiler does not use and by a fix master
# has (OpImageSparseRead). Neither publishes release files.
FetchContent_Declare(fmt
    URL https://github.com/fmtlib/fmt/releases/download/12.1.0/fmt-12.1.0.zip
    URL_HASH SHA256=695fd197fa5aff8fc67b5f2bbc110490a875cdf7a41686ac8512fb480fa8ada7
    EXCLUDE_FROM_ALL
    SYSTEM)
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(fmt)

FetchContent_Declare(boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.84.0/boost-1.84.0.tar.xz
    URL_HASH SHA256=2e64e5d79a738d0fa6fb546c6e5c2bd28f88d268a2a080546f74e5ff98f29d0e
    EXCLUDE_FROM_ALL
    SYSTEM)
set(BOOST_INCLUDE_LIBRARIES container intrusive CACHE STRING "" FORCE)
set(BOOST_ENABLE_CMAKE ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(boost)

FetchContent_Declare(spirv_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git
    GIT_TAG 126038020c2bd47efaa942ccc364ca5353ffccde
    SOURCE_SUBDIR none  # the headers only
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(spirv_headers)
biwa_check_commit(spirv_headers 126038020c2bd47efaa942ccc364ca5353ffccde)

FetchContent_Declare(sirit
    GIT_REPOSITORY https://github.com/ReinUsesLisp/sirit.git
    GIT_TAG 7b9a59b7c803df9f861b6d5619a75ef3e46bbed5
    SOURCE_SUBDIR none  # built here: its own CMake wants its SPIRV-Headers submodule
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(sirit)
biwa_check_commit(sirit 7b9a59b7c803df9f861b6d5619a75ef3e46bbed5)
file(GLOB biwa_sirit_sources ${sirit_SOURCE_DIR}/src/*.cpp ${sirit_SOURCE_DIR}/src/instructions/*.cpp)
add_library(biwa_sirit STATIC ${biwa_sirit_sources})
target_include_directories(biwa_sirit SYSTEM PUBLIC ${sirit_SOURCE_DIR}/include ${spirv_headers_SOURCE_DIR}/include)
target_include_directories(biwa_sirit PRIVATE ${sirit_SOURCE_DIR}/src)
target_compile_options(biwa_sirit PRIVATE -w)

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
