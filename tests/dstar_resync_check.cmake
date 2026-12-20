# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs one DECODE_IQ_DSTAR_RESYNC case (issue #1124): replays dstar_resync_synth
# (tools/build_iq_fixtures.py) through dsd-neo with -fd -Z and requires the
# whole run, in order: which voice frames reached the vocoder (each prints its
# own number), where a superframe's slow data was decoded, and where the call
# ended. The fixture's frames are AMBE code words whose decoded bits are 5A3,
# the frame's number in three hex digits and zeros (bit 24 is the code's own).
#
# Expected, and what each part pins:
#   slow data          the superframe behind word 0: read, not played (one
#                      exact word confirms nothing)
#   frames 22-42, slow data    behind word 1
#   frames 43-63, slow data    behind word 2, which has one wrong bit: taken at
#                      its place within the tolerance. Its slow data is
#                      decoded: a superframe coasted behind a word that was not
#                      there decodes none, so this tells the two apart.
#   frames 64-84, slow data    behind the intact word 3. An exact hunt lost
#                      both groups: the second to the no-carrier pass that
#                      followed the missed word and reset the confirmation.
#   frames 85-105      behind word 4, which has four wrong bits: no word at
#                      its place, the superframe read on the grid anyway, and
#                      no slow data
#   frames 106-126, slow data  behind word 5
#   end                the end pattern, three wrong bits, on the data frame
#                      behind frame 126; nothing after it
# Every frame once, with no bit corrected, and nothing else played.
#
# Expected -D inputs: DSD_BIN, FIXTURE.
foreach(_var DSD_BIN FIXTURE)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "dstar_resync_check: missing -D${_var}")
    endif()
endforeach()

execute_process(
    COMMAND
        "${DSD_BIN}" --frontend none -fd -Z --iq-replay "${FIXTURE}" -o null
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    TIMEOUT 110
)
set(_all "${_out}\n${_err}")
if(
    "${_all}"
        MATCHES
        "AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:"
)
    message(
        FATAL_ERROR
        "dstar_resync_check: sanitizer report detected:\n${_all}"
    )
endif()
if(NOT "${_rc}" STREQUAL "0")
    message(
        FATAL_ERROR
        "dstar_resync_check: dsd-neo exited with '${_rc}'\n${_all}"
    )
endif()

# The run as marks, in order: <NNN> a fixture frame decoded with no bit
# corrected, <BAD> any other voice frame, <SD> a superframe's slow data, <END>
# the end pattern. The marks hold no list separator or bracket.
string(
    REGEX REPLACE "AMBE 5A3([0-9A-F][0-9A-F][0-9A-F])[08]0000000 err = \\[0\\] \\[0\\]"
    "<\\1>"
    _marked
    "${_all}"
)
string(REGEX REPLACE "AMBE [0-9A-F]+ err = " "<BAD>" _marked "${_marked}")
string(REGEX REPLACE " SD: " "<SD>" _marked "${_marked}")
string(REGEX REPLACE " END" "<END>" _marked "${_marked}")
string(REGEX MATCHALL "<[0-9A-Z]+>" _marks "${_marked}")
string(REPLACE ";" "" _got "${_marks}")

function(dstar_resync_frames out first last)
    set(_frames "")
    foreach(_frame RANGE ${first} ${last})
        math(EXPR _hex "${_frame}" OUTPUT_FORMAT HEXADECIMAL)
        string(SUBSTRING "${_hex}" 2 -1 _hex)
        string(TOUPPER "${_hex}" _hex)
        string(LENGTH "${_hex}" _digits)
        while(_digits LESS 3)
            set(_hex "0${_hex}")
            string(LENGTH "${_hex}" _digits)
        endwhile()
        string(APPEND _frames "<${_hex}>")
    endforeach()
    set(${out} "${_frames}" PARENT_SCOPE)
endfunction()

dstar_resync_frames(_word1 22 42)
dstar_resync_frames(_word2 43 63)
dstar_resync_frames(_word3 64 84)
dstar_resync_frames(_word4 85 105)
dstar_resync_frames(_word5 106 126)
set(_want
    "<SD>${_word1}<SD>${_word2}<SD>${_word3}<SD>${_word4}${_word5}<SD><END>"
)
if(NOT "${_got}" STREQUAL "${_want}")
    message(
        FATAL_ERROR
        "dstar_resync_check: the run is not the fixture's\n got: ${_got}\nwant: ${_want}\n${_all}"
    )
endif()
