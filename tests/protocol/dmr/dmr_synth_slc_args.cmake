# SPDX-License-Identifier: GPL-3.0-or-later
# The generator's --slc SLCO:CODE is read whole or refused: an argument with another count of fields, an empty field or
# more than its buffer holds ends in the usage message, never in a signal built from part of it.
foreach(_var GEN_BIN WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "dmr_synth_slc_args: missing -D${_var}")
    endif()
endforeach()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(run_slc case slc expect_ok)
    file(MAKE_DIRECTORY "${WORK_DIR}/${case}")
    execute_process(
        COMMAND "${GEN_BIN}" -t 1 --lead 0 --tail 0 --slc "${slc}" -o signal.wav
        WORKING_DIRECTORY "${WORK_DIR}/${case}"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
        TIMEOUT 15
    )
    if(expect_ok)
        if(
            NOT "${_rc}" STREQUAL "0"
            OR NOT EXISTS "${WORK_DIR}/${case}/signal.wav"
        )
            message(
                FATAL_ERROR
                "${case}: '${slc}' refused: ${_rc}\n${_out}\n${_err}"
            )
        endif()
    else()
        if(NOT "${_rc}" STREQUAL "2" OR NOT _err MATCHES "usage:")
            message(
                FATAL_ERROR
                "${case}: '${slc}' accepted or failed otherwise: ${_rc}\n${_out}\n${_err}"
            )
        endif()
        if(EXISTS "${WORK_DIR}/${case}/signal.wav")
            message(FATAL_ERROR "${case}: '${slc}' wrote a signal")
        endif()
    endif()
endfunction()

run_slc(whole "3:0x2307" TRUE)
run_slc(extra_field "3:0x2307:x" FALSE)
run_slc(two_separators "3::0x2307" FALSE)
run_slc(no_separator "3" FALSE)
run_slc(empty_slco ":0x2307" FALSE)
run_slc(empty_code "3:" FALSE)
# Longer than the 64-byte buffer: cut to it, it would read as SLCO 3 with code 0.
string(REPEAT "0" 64 _zeros)
run_slc(too_long "3:0x${_zeros}2307" FALSE)
