# SPDX-License-Identifier: GPL-3.0-or-later
#
# A terminal that cannot open fails the terminal frontend's start (issue #1023): `-N` with a TERM no terminfo entry
# names logs the reason and exits 1 through the start hook, which prints "Failed to start terminal frontend", before
# the run starts. curses must not end the process from the UI thread on the way ("cannot initialize terminal type",
# "Error opening terminal"), which skipped the engine's cleanup, and a start that failed writes no band plan export.
# Each run has no config (every DSD_NEO_* variable unset, HOME and the config folders pointing at the work folder), no
# API settings or overrides from the environment and no sound server, so the caller's configuration can neither open
# outputs of its own nor change how the start fails.
#
# Expected -D inputs: DSD_BIN, WORK_DIR.

# A script run with -P takes no policy settings from the project: the project's own minimum here.
cmake_minimum_required(VERSION 3.20)

foreach(_var DSD_BIN WORK_DIR)
    if(NOT DEFINED ${_var})
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: missing -D${_var}"
        )
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

# A failure removes the work folder before it stops the script, as a pass does at the end.
function(_tsf_fail text)
    file(REMOVE_RECURSE "${WORK_DIR}")
    message(FATAL_ERROR "cli_terminal_start_failure_check: ${text}")
endfunction()

# Every DSD_NEO_* variable the caller exported (the config path, the API settings, the DSP and file overrides such as
# DSD_NEO_DMR_T3_CALC_CSV) is removed from the runs' environment.
execute_process(
    COMMAND "${CMAKE_COMMAND}" -E environment
    OUTPUT_VARIABLE _caller_env
)
string(REGEX MATCHALL "(^|\n)DSD_NEO_[A-Za-z0-9_]*=" _dsd_vars "${_caller_env}")
set(_unset_dsd_vars)
foreach(_var IN LISTS _dsd_vars)
    string(REGEX REPLACE "^\n?(DSD_NEO_[A-Za-z0-9_]*)=$" "\\1" _name "${_var}")
    list(APPEND _unset_dsd_vars "--unset=${_name}")
endforeach()

# Runs dsd-neo -N with ARGN in the work folder and checks the terminal frontend's start failed as it should. Sets _rc,
# _out and _err in the caller's scope.
macro(_tsf_run_failed_start)
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env ${_unset_dsd_vars} --unset=TERMINFO
            --unset=TERMINFO_DIRS "TERM=dsd-neo-missing-terminal"
            "HOME=${WORK_DIR}" "XDG_CONFIG_HOME=${WORK_DIR}"
            "APPDATA=${WORK_DIR}" "PULSE_RUNTIME_PATH=${WORK_DIR}"
            "PULSE_SERVER=unix:${WORK_DIR}/no-server" "${DSD_BIN}" -N ${ARGN}
        WORKING_DIRECTORY "${WORK_DIR}"
        INPUT_FILE /dev/null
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
        _tsf_fail("${ARGN}: sanitizer report\n${_err}")
    endif()
    if(NOT "${_rc}" STREQUAL "1")
        _tsf_fail("${ARGN}: exit ${_rc}, want 1\nstdout:\n${_out}\nstderr:\n${_err}")
    endif()
    if(
        NOT "${_err}"
            MATCHES
            "Cannot open the terminal UI: TERM names a terminal type with no terminfo entry; set TERM to your terminal's type, or use --frontend none"
    )
        _tsf_fail("${ARGN}: no reason given\nstderr:\n${_err}")
    endif()
    if(NOT "${_err}" MATCHES "Failed to start terminal frontend")
        _tsf_fail("${ARGN}: no start failure reported\nstderr:\n${_err}")
    endif()
    if(
        "${_out}${_err}"
            MATCHES
            "cannot initialize terminal type|Error opening terminal"
    )
        _tsf_fail("${ARGN}: curses ended the process\nstdout:\n${_out}\nstderr:\n${_err}")
    endif()
endmacro()

_tsf_run_failed_start(-i - -o null)

# A failed start processed no input, so it leaves an existing --p25-bandplan-export as it was: the run's cleanup used
# to replace it with the imported --p25-bandplan's rows.
set(_plan_before "sentinel,row\n")
file(WRITE "${WORK_DIR}/plan.csv" "${_plan_before}")
_tsf_run_failed_start(
    -i - -o null
    --p25-bandplan "${CMAKE_CURRENT_LIST_DIR}/../examples/p25_bandplan.csv"
    --p25-bandplan-export plan.csv
)
file(READ "${WORK_DIR}/plan.csv" _plan_after)
if(NOT "${_plan_after}" STREQUAL "${_plan_before}")
    _tsf_fail("a failed start replaced the band plan export\nplan.csv:\n${_plan_after}\nstderr:\n${_err}")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
