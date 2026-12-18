# SPDX-License-Identifier: GPL-3.0-or-later
#
# A dsd-neo run that stops before decoding leaves no per-call recording behind (#782 gate r2 H3). The -P option once
# opened each slot's WAV under a TEMP_ name while the options were parsed, and only the engine's cleanup closed it; it
# now opens them when the run starts (issue #708, issue #1023: no option opens an output while it is parsed; see
# cli_outputs_untouched_check.cmake for the other outputs). MODE names
# how the run stops before the engine: PARSE_ERROR (a value the parser refuses after -P, -U's port; an unknown option
# is refused by the structural check, and a number the value pass checks, such as -s, by that pass, both before -P is
# read, issue #1037), AIRSPY_LIST (--airspy-list, which
# lists and exits) or RTL_LIST (--rtl-list, the same for RTL-SDR dongles: exit 0 with a list or "No RTL-SDR devices
# found.", exit 1 only without RTL-SDR support).
#
# Expected -D inputs: DSD_BIN, MODE, WORK_DIR.
foreach(_var DSD_BIN MODE WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "cli_unrun_outputs_check: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/wav")

if(MODE STREQUAL "PARSE_ERROR")
    set(_args
        -i
        -
        -7
        "${WORK_DIR}/wav"
        -P
        -U
        70000
    )
    set(_want_rc_nonzero TRUE)
elseif(MODE STREQUAL "AIRSPY_LIST")
    set(_args
        -i
        -
        -7
        "${WORK_DIR}/wav"
        -P
        --airspy-list
    )
    set(_want_rc_nonzero FALSE)
elseif(MODE STREQUAL "RTL_LIST")
    set(_args
        -i
        -
        -7
        "${WORK_DIR}/wav"
        -P
        --rtl-list
    )
    set(_want_rc_nonzero FALSE)
else()
    message(FATAL_ERROR "cli_unrun_outputs_check: unknown MODE ${MODE}")
endif()

execute_process(
    COMMAND "${DSD_BIN}" ${_args}
    WORKING_DIRECTORY "${WORK_DIR}"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    TIMEOUT 60
)
if(
    "${_err}"
        MATCHES
        "AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:"
)
    message(
        FATAL_ERROR
        "cli_unrun_outputs_check ${MODE}: sanitizer report\n${_err}"
    )
endif()
if(NOT "${_rc}" MATCHES "^[0-9]+$")
    message(
        FATAL_ERROR
        "cli_unrun_outputs_check ${MODE}: dsd-neo did not exit normally: ${_rc}\n${_err}"
    )
endif()
if(_want_rc_nonzero AND _rc EQUAL 0)
    message(
        FATAL_ERROR
        "cli_unrun_outputs_check ${MODE}: the unknown option was accepted\n${_err}"
    )
endif()
if(MODE STREQUAL "RTL_LIST")
    # The list, an empty one (exit 0), or no RTL-SDR support in this build (exit 1); never the decoder running.
    if("${_err}" MATCHES "RTL-SDR support unavailable")
        set(_rtl_list_rc_ok 1)
    elseif(
        "${_err}${_out}" MATCHES "No RTL-SDR devices found\\.|RTL-SDR [0-9]+: "
    )
        set(_rtl_list_rc_ok 0)
    else()
        message(
            FATAL_ERROR
            "cli_unrun_outputs_check RTL_LIST: no list and no reason\n${_out}\n${_err}"
        )
    endif()
    if(NOT _rc EQUAL _rtl_list_rc_ok)
        message(
            FATAL_ERROR
            "cli_unrun_outputs_check RTL_LIST: exit ${_rc}, expected ${_rtl_list_rc_ok}\n${_err}"
        )
    endif()
endif()
if(NOT "${_err}${_out}" MATCHES "Per Call Wav File Enabled")
    message(
        FATAL_ERROR
        "cli_unrun_outputs_check ${MODE}: -P was not parsed before the run stopped\n${_err}"
    )
endif()

file(GLOB _left RELATIVE "${WORK_DIR}/wav" "${WORK_DIR}/wav/*")
if(_left)
    message(
        FATAL_ERROR
        "cli_unrun_outputs_check ${MODE}: recordings left behind: ${_left}"
    )
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
