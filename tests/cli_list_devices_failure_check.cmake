# SPDX-License-Identifier: GPL-3.0-or-later
#
# `dsd-neo -O` with no sound server to ask says so and exits 1: it used to report success with nothing listed.
#
# Expected -D inputs: DSD_BIN, WORK_DIR.

# A script run with -P takes no policy settings from the project: the project's own minimum here.
cmake_minimum_required(VERSION 3.20)

foreach(_var DSD_BIN WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "cli_list_devices_failure_check: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
file(WRITE "${WORK_DIR}/client.conf" "autospawn = no\n")

execute_process(
    COMMAND
        "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG --unset=DISPLAY
        "HOME=${WORK_DIR}" "XDG_CONFIG_HOME=${WORK_DIR}"
        "PULSE_RUNTIME_PATH=${WORK_DIR}"
        "PULSE_CLIENTCONFIG=${WORK_DIR}/client.conf"
        "PULSE_SERVER=unix:no-server" "${DSD_BIN}" -O
    WORKING_DIRECTORY "${WORK_DIR}"
    INPUT_FILE /dev/null
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    TIMEOUT 60
)
file(REMOVE_RECURSE "${WORK_DIR}")
if(NOT "${_rc}" STREQUAL "1")
    message(
        FATAL_ERROR
        "cli_list_devices_failure_check: exit ${_rc}, want 1\nstdout:\n${_out}\nstderr:\n${_err}"
    )
endif()
if(NOT "${_err}" MATCHES "Failed to enumerate audio devices: ")
    message(
        FATAL_ERROR
        "cli_list_devices_failure_check: no reason given\nstderr:\n${_err}"
    )
endif()
