# SPDX-License-Identifier: GPL-3.0-or-later
#
# Console line starts (issue #1037): a diagnostic printed while a decoded line is still open on stderr starts a line of
# its own, and everything else keeps its bytes. Each case replays an I/Q fixture through the CLI in a fresh folder, with
# no config (DSD_NEO_CONFIG unset, HOME and the config folders pointing at the case) and no sound server, and looks for
# exact byte sequences in the real stderr.
#
# Expected -D inputs: DSD_BIN, FIXTURE_DIR, WORK_DIR, COLORS (the COLORSLOGS build option).

# A script run with -P takes no policy settings from the project: the project's own minimum here, so CMake 3.x reads
# if() and while() conditions as the project does (CMP0012: while(TRUE) is the constant, not a variable).
cmake_minimum_required(VERSION 3.20)

foreach(_var DSD_BIN FIXTURE_DIR WORK_DIR COLORS)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "console_line_check: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

# A failure is reported and the cases go on, so one run lists every failure; the work folder is removed at the end,
# passing or not, and any failure makes the script exit nonzero.
function(_cl_fail text)
    message(SEND_ERROR "console_line_check: ${text}")
endfunction()

# How many times @p needle occurs in @p text, into @p out.
function(_cl_count text needle out)
    set(_n 0)
    string(LENGTH "${needle}" _len)
    while(TRUE)
        string(FIND "${text}" "${needle}" _at)
        if(_at EQUAL -1)
            break()
        endif()
        math(EXPR _n "${_n} + 1")
        math(EXPR _next "${_at} + ${_len}")
        string(SUBSTRING "${text}" ${_next} -1 text)
    endwhile()
    set(${out} ${_n} PARENT_SCOPE)
endfunction()

set(_case_no 0)

# Replays @p fixture with ARGN in a fresh case folder. Sets _rc, _err and _dir in the caller's scope.
macro(_cl_replay fixture)
    math(EXPR _case_no "${_case_no} + 1")
    set(_dir "${WORK_DIR}/case${_case_no}")
    file(MAKE_DIRECTORY "${_dir}/cap")
    file(
        COPY "${FIXTURE_DIR}/${fixture}.iq" "${FIXTURE_DIR}/${fixture}.iq.json"
        DESTINATION "${_dir}"
    )
    file(WRITE "${_dir}/stdin.txt" "")
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG "HOME=${_dir}"
            "XDG_CONFIG_HOME=${_dir}" "APPDATA=${_dir}"
            "PULSE_RUNTIME_PATH=${_dir}" "PULSE_SERVER=unix:${_dir}/no-server"
            "${DSD_BIN}" --frontend none -o null ${ARGN} --iq-replay
            "${fixture}.iq.json"
        WORKING_DIRECTORY "${_dir}"
        INPUT_FILE "${_dir}/stdin.txt"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
        TIMEOUT 120
    )
    if(
        "${_out}${_err}"
            MATCHES
            "AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:"
    )
        _cl_fail("${fixture}: sanitizer report\n${_err}")
    endif()
    if(NOT "${_rc}" STREQUAL "0")
        _cl_fail("${fixture}: exit '${_rc}', expected 0\n${_err}")
    endif()
endmacro()

# The last run's stderr holds @p needle exactly @p want times.
function(_cl_expect_count what needle want)
    _cl_count("${_err}" "${needle}" _n)
    if(NOT _n EQUAL want)
        _cl_fail("${what}: '${needle}' printed ${_n} times, expected ${want}\n${_err}")
    endif()
endfunction()

# DMR voice (new): the MBE capture file closes with a NOTICE that used to run into the decoded "Sync: +DMR  " line.
_cl_replay(dmr_voice_synth -fs -Z -d cap/)
file(GLOB _captures "${_dir}/cap/*")
if(NOT _captures)
    _cl_fail("dmr_voice_synth: no MBE capture file in cap/")
endif()
_cl_count("${_err}" "Sync: +DMR" _syncs)
if(_syncs EQUAL 0)
    _cl_fail("dmr_voice_synth: no DMR sync decoded\n${_err}")
endif()
_cl_count("${_err}" "Closing MBE out file 1." _closes)
if(_closes LESS 1)
    _cl_fail("dmr_voice_synth: the capture file was never closed\n${_err}")
endif()
_cl_expect_count("dmr_voice_synth" "Sync: +DMR  \nNOTICE: \nClosing MBE out file 1.\n" ${_closes})
_cl_expect_count("dmr_voice_synth" "+DMR  NOTICE:" 0)
_cl_expect_count("dmr_voice_synth" "\n\nNOTICE: \nClosing" 0)

# P25 trunking on an I/Q replay (new): the engine refuses each retune with a notice, which used to run into the open
# "P25 FREQ: map ... MHz" line. Every notice starts a line. (What precedes it depends on when the trunking watchdog's
# real-time beat lands, which -T replay does not pin down: the check holds for any order.)
_cl_replay(p25p1_cqpsk_cc -f1 -mq -T)
_cl_count("${_err}" "Retune ignored during IQ replay." _notices)
if(_notices LESS 1)
    _cl_fail("p25p1_cqpsk_cc: no retune notice\n${_err}")
endif()
_cl_expect_count(
    "p25p1_cqpsk_cc"
    "\nNOTICE: Retune ignored during IQ replay.\n"
    ${_notices}
)
_cl_expect_count("p25p1_cqpsk_cc" "MHzNOTICE:" 0)

# M17 (control): the decoded fields after CAN/DST/SRC continue their line.
_cl_replay(m17 -fz -Z)
_cl_count("${_err}" " CAN: 7 DST: BROADCAST SRC: N0CALL Voice (3200bps)" _m17)
if(_m17 LESS 1)
    _cl_fail("m17: the LSF line is no longer one line\n${_err}")
endif()

# -F (control): each of its notices is one whole line carrying its own colour, and the next notice starts a line of
# its own (issue #1138; it printed "NOTICE: <colour>NOTICE: Relax ..." and left "NOTICE: <reset>" in front of the next
# notice), with colours on and off.
string(ASCII 27 _esc)
if(COLORS)
    set(_kyel "${_esc}[33m")
    set(_knrm "${_esc}[0m")
else()
    set(_kyel "")
    set(_knrm "")
endif()
_cl_replay(dmr_t3_ras_cc -fs -F -Z)
_cl_expect_count(
    "-F"
    "\nNOTICE: ${_kyel}Relax P25 Phase 1 Data Header/Block CRC Pass/Fail${_knrm}\nNOTICE: ${_kyel}Relax P25 Phase 2 MAC_SIGNAL CRC Checksum Pass/Fail${_knrm}\nNOTICE: ${_kyel}Relax DMR RAS/CRC CSBK/DATA Pass/Fail${_knrm}\nNOTICE: ${_kyel}Relax M17 LSF/PKT CRC Pass/Fail${_knrm}\nNOTICE: "
    1
)
_cl_expect_count("-F" "NOTICE: NOTICE:" 0)
_cl_expect_count("-F" "NOTICE: ${_knrm}NOTICE:" 0)

file(REMOVE_RECURSE "${WORK_DIR}")
