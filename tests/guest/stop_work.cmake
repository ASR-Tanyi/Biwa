# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# The work folder of one case of a stop test (biwa_guest_game ... STOPS): the game's modules and
# manifest, and its npdm.json with the case's number as the program ID's last byte, which the guest
# reads with svcGetInfo (ProgramId) to pick how it stops.
#   cmake -DWORK=<the game's work> -DOUT=<the case's work> -DNUMBER=<1 to 255> -P stop_work.cmake
file(REMOVE_RECURSE ${OUT})
file(MAKE_DIRECTORY ${OUT})
file(COPY ${WORK}/manifest.json ${WORK}/modules DESTINATION ${OUT})
file(READ ${WORK}/npdm.json npdm)
math(EXPR byte "256 + ${NUMBER}" OUTPUT_FORMAT HEXADECIMAL)  # 0x1NN: two digits after the 1
string(SUBSTRING ${byte} 3 2 byte)
string(REGEX REPLACE "(\"program_id\": \"[0-9a-fA-F]+)[0-9a-fA-F][0-9a-fA-F]\"" "\\1${byte}\"" npdm "${npdm}")
file(WRITE ${OUT}/npdm.json "${npdm}")
