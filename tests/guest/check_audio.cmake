# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# cmake -DGAME=<game> -DWORK=<work> -DWAV=<file> [-DINTERP=--interp] [-DEMULATOR=<runner>] -P check_audio.cmake:
# the services game runs headless with its audio output going to WAV, and the file holds what
# services_main.c's voices mix to, frame by frame (240 samples each, 48 kHz stereo, 16-bit): a
# sample behind, 280 samples of 4096 on the left and 2048 on the right, then 440 of 4096 on the
# left alone, then silence for as many frames as the renderer rendered before the game stopped it;
# then the audio out's samples (see below).
file(REMOVE ${WAV})
execute_process(COMMAND ${EMULATOR} ${GAME} ${INTERP} --headless --audio-dump ${WAV} ${WORK} RESULT_VARIABLE code)
if(NOT code EQUAL 0)
    message(FATAL_ERROR "the game exited with ${code}")
endif()
file(READ ${WAV} header LIMIT 44 HEX)
file(SIZE ${WAV} size)
math(EXPR data "${size} - 44")
math(EXPR frames "${data} / 4")
# RIFF <size - 8> WAVE, "fmt " of 16 bytes: PCM, 2 channels, 48000 Hz, 192000 bytes a second, 4 a sample, 16 bits;
# "data" <its size>.
math(EXPR riff "${size} - 8" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR data_hex "${data}" OUTPUT_FORMAT HEXADECIMAL)
function(little_endian value out)
    string(SUBSTRING "${value}" 2 -1 digits)
    string(LENGTH "${digits}" length)
    math(EXPR pad "8 - ${length}")
    string(REPEAT "0" ${pad} zeros)
    set(digits "${zeros}${digits}")
    set(bytes "")
    foreach(at 6 4 2 0)
        string(SUBSTRING "${digits}" ${at} 2 byte)
        string(APPEND bytes "${byte}")
    endforeach()
    string(TOLOWER "${bytes}" bytes)
    set(${out} "${bytes}" PARENT_SCOPE)
endfunction()
little_endian(${riff} riff_le)
little_endian(${data_hex} data_le)
set(expected_header
    "52494646${riff_le}57415645666d7420100000000100020080bb000000ee02000400100064617461${data_le}")
if(NOT header STREQUAL expected_header)
    message(FATAL_ERROR "${WAV}: the header ${header}, not ${expected_header}")
endif()
math(EXPR whole "${frames} % 240")
if(frames LESS 720 OR NOT whole EQUAL 0)
    message(FATAL_ERROR "${WAV}: ${frames} samples, not three frames or more of 240")
endif()
string(REPEAT "00100008" 280 both)
string(REPEAT "00100000" 439 left)
set(expected "00000000${both}${left}")
file(READ ${WAV} samples OFFSET 44 LIMIT 2880 HEX)
if(NOT samples STREQUAL expected)
    message(FATAL_ERROR "${WAV}: the first three frames are not the voices' mix:\n${samples}")
endif()
# Then, if the renderer rendered more than those three frames, the PCM16 voice's last sample, a
# sample behind, and silence, for as many frames as it rendered before the game stopped it; then, from the start of a frame, the audio out's 500 samples
# of 1000 left and -1000 right, and silence until the game stopped it.
file(READ ${WAV} after OFFSET 2924 HEX)
string(FIND "${after}" "e80318fc" out_at)
math(EXPR out_sample "${out_at} / 8 + 720")
math(EXPR misaligned "(${out_at} % 8) + (${out_sample} % 240)")
if(out_at EQUAL -1 OR NOT misaligned EQUAL 0)
    message(FATAL_ERROR "${WAV}: no audio out's frame after the renderer's (at ${out_at})")
endif()
set(renderer_rest "")
if(out_sample GREATER 720)  # the renderer rendered more than three frames
    math(EXPR between "${out_sample} - 721")
    string(REPEAT "00000000" ${between} silence)
    set(renderer_rest "00100000${silence}")
endif()
math(EXPR after_out "${frames} - ${out_sample} - 500")
string(REPEAT "00000000" ${after_out} out_silence)
string(REPEAT "e80318fc" 500 out_samples)
if(NOT after STREQUAL "${renderer_rest}${out_samples}${out_silence}")
    message(FATAL_ERROR "${WAV}: the frames after the renderer's voices are not silence, then the audio out's:\n${after}")
endif()
message(STATUS "${WAV}: ${frames} samples as mixed")
