# SPDX-License-Identifier: GPL-3.0-or-later
#
# A terminal that cannot open fails the terminal frontend's start (issue #1023): `-N` with a TERM no terminfo entry
# names logs the reason and exits 1 through the start hook, which prints "Failed to start terminal frontend", before
# the run starts. curses must not end the process from the UI thread on the way ("cannot initialize terminal type",
# "Error opening terminal"), which skipped the engine's cleanup. Each run has no config (DSD_NEO_CONFIG unset, HOME
# and the config folders pointing at the work folder), no API settings from the environment and no sound server, so
# the caller's configuration can neither open outputs of its own nor change how the start fails.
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

# Runs dsd-neo -N with ARGN in the work folder and checks the terminal frontend's start failed as it should. Sets _rc,
# _out and _err in the caller's scope.
macro(_tsf_run_failed_start)
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG
            --unset=DSD_NEO_API_PORT --unset=DSD_NEO_API_BIND
            --unset=DSD_NEO_API_TOKEN --unset=DSD_NEO_API_TOKEN_FILE
            --unset=TERMINFO --unset=TERMINFO_DIRS
            "TERM=dsd-neo-missing-terminal" "HOME=${WORK_DIR}"
            "XDG_CONFIG_HOME=${WORK_DIR}" "APPDATA=${WORK_DIR}"
            "PULSE_RUNTIME_PATH=${WORK_DIR}"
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
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: ${ARGN}: sanitizer report\n${_err}"
        )
    endif()
    if(NOT "${_rc}" STREQUAL "1")
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: ${ARGN}: exit ${_rc}, want 1\nstdout:\n${_out}\nstderr:\n${_err}"
        )
    endif()
    if(
        NOT "${_err}"
            MATCHES
            "Cannot open the terminal UI: TERM names a terminal type with no terminfo entry; set TERM to your terminal's type, or use --frontend none"
    )
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: ${ARGN}: no reason given\nstderr:\n${_err}"
        )
    endif()
    if(NOT "${_err}" MATCHES "Failed to start terminal frontend")
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: ${ARGN}: no start failure reported\nstderr:\n${_err}"
        )
    endif()
    if(
        "${_out}${_err}"
            MATCHES
            "cannot initialize terminal type|Error opening terminal"
    )
        message(
            FATAL_ERROR
            "cli_terminal_start_failure_check: ${ARGN}: curses ended the process\nstdout:\n${_out}\nstderr:\n${_err}"
        )
    endif()
endmacro()

_tsf_run_failed_start(-i - -o null)
