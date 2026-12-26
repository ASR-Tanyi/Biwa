# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The package (cmake/BiwaPackage.cmake): installed into a folder of its own, its biwa builds a test
# program's game with its own headers and runtime, and nothing it writes names this build's.
#   cmake -DBUILD=<build folder> -DSOURCE=<source folder> -DOUT=<folder> -DPORT= -DWORK= -DCC= -DCXX= -DAR=
#         -DNINJA= -DSUFFIX= -P package.cmake

set(package "${OUT}/a package")
set(work ${OUT}/work)
file(REMOVE_RECURSE ${OUT})
execute_process(COMMAND ${CMAKE_COMMAND} --install ${BUILD} --component biwa --prefix ${package}
    OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)

file(GLOB programs RELATIVE ${package}/bin ${package}/bin/*)
list(REMOVE_ITEM programs biwa.pdb)
if(NOT programs STREQUAL "biwa${SUFFIX}")
    message(FATAL_ERROR "the package's programs: ${programs}")
endif()

file(COPY ${WORK}/exefs ${WORK}/manifest.json DESTINATION ${work})
execute_process(COMMAND ${package}/bin/biwa${SUFFIX} build --cc ${CC} --cxx ${CXX} --ar ${AR} --ninja ${NINJA}
    ${PORT} ${work} COMMAND_ERROR_IS_FATAL ANY)
if(NOT EXISTS ${work}/build/0100000000001000${SUFFIX})
    message(FATAL_ERROR "no game executable")
endif()
foreach(file build.ninja runtime.rsp)
    file(READ ${work}/build/${file} text)
    foreach(folder ${SOURCE}/src ${BUILD}/include ${BUILD}/lib)
        string(FIND "${text}" "${folder}" at)
        if(NOT at EQUAL -1)
            message(FATAL_ERROR "${file} names ${folder}")
        endif()
    endforeach()
endforeach()
file(REMOVE_RECURSE ${OUT})
