# SPDX-License-Identifier: GPL-3.0-or-later
#
# The outcome of -r playback (issue #1037): which files play, what a file that plays nothing leaves, and the exit code.
# A missing, unreadable, empty or voiceless file is an error, named, and makes the run exit 1 while the other files still
# play; a raw file whose last frame is cut short plays its whole frames with a warning; -r with no file to play is
# refused before anything runs. Each case runs dsd-neo in a fresh folder holding the fixtures, with no config
# (DSD_NEO_CONFIG unset, HOME and the config folders pointing at the case) and no sound server, and counts the frame
# log's FRAME lines and the event log's rows. Raw records are printable bytes: only their count matters here.
#
# Expected -D inputs: DSD_BIN, WORK_DIR.

# A script run with -P takes no policy settings from the project: the project's own minimum here, so CMake 3.x reads
# if() and while() conditions as the project does (CMP0012: while(TRUE) is the constant, not a variable).
cmake_minimum_required(VERSION 3.20)

foreach(_var DSD_BIN WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "playback_outcome_check: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
set(_fixtures "${WORK_DIR}/fixtures")
file(MAKE_DIRECTORY "${_fixtures}")

# A failure is reported and the cases go on, so one run lists every failure; the work folder is removed at the end,
# passing or not, and any failure makes the script exit nonzero.
function(_po_fail text)
    message(SEND_ERROR "playback_outcome_check: ${text}")
endfunction()

set(_amb_record "AAAAAAAA")
set(_p25p1_frame "000000000000000000000000000000000000")
set(_p25p1_head
    [=[{"protocol":"APCO25-PHASE1","from":"1001","to":"2002","encrypted":false,"frames":]=]
)
file(WRITE "${_fixtures}/good.amb" ".amb${_amb_record}${_amb_record}")
file(WRITE "${_fixtures}/one.amb" ".amb${_amb_record}")
file(WRITE "${_fixtures}/trunc.amb" ".amb${_amb_record}${_amb_record}AAA")
file(WRITE "${_fixtures}/part.amb" ".ambAAAAA")
file(WRITE "${_fixtures}/cookie.imb" ".imb")
file(WRITE "${_fixtures}/short.amb" ".am")
file(WRITE "${_fixtures}/bad.amb" "junkjunk")
file(
    WRITE "${_fixtures}/good.mbe"
    "${_p25p1_head}[{\"hex\":\"${_p25p1_frame}\"}]}"
)
file(
    WRITE "${_fixtures}/nonstd.mbe"
    [=[{"protocol":"APCO25-PHASE1","to":"2002","from":"1001","encrypted":false,"frames":[{"hex":"]=]
    "${_p25p1_frame}"
    [=["}],"extra":1}]=]
)
file(WRITE "${_fixtures}/meta.mbe" "${_p25p1_head}[]}")
file(
    WRITE "${_fixtures}/goodmeta.mbe"
    "${_p25p1_head}[{\"hex\":\"${_p25p1_frame}\"}]}\n"
    [=[{"protocol":"APCO25-PHASE1","from":"1001","to":"2003","encrypted":false,"frames":[]}]=]
)
file(
    WRITE "${_fixtures}/metagood.mbe"
    "${_p25p1_head}[]}\n"
    [=[{"protocol":"APCO25-PHASE1","from":"1001","to":"2003","encrypted":false,"frames":[{"hex":"]=]
    "${_p25p1_frame}\"}]}"
)
file(WRITE "${_fixtures}/malonly.mbe" "${_p25p1_head}[{\"hex\":\"00zz\"}]}")
file(
    WRITE "${_fixtures}/malgood.mbe"
    "${_p25p1_head}[{\"hex\":\"00zz\"},{\"hex\":\"${_p25p1_frame}\"}]}"
)
# A frame of the length the DMR reader plays, in a record of a protocol the reader does not play.
file(
    WRITE "${_fixtures}/unsup.mbe"
    [=[{"protocol":"UNKNOWNPROTO","frames":[{"hex":"3ABF032D9ADEE4CB50"}]}]=]
)
file(
    WRITE "${_fixtures}/dmrgood.mbe"
    [=[{"protocol":"DMR","version":2,"call_type":"GROUP","from":"5678","to":"77","frames":[{"hex":"3ABF032D9ADEE4CB50"}]}]=]
)
# A regular file where a folder is needed: a frame log under it fails to open on every platform.
file(WRITE "${_fixtures}/blocker" "")
file(WRITE "${_fixtures}/bad.mbe" "not json at all")
file(WRITE "${_fixtures}/empty.mbe" "")
file(WRITE "${_fixtures}/stdin.txt" "")

set(_case_no 0)

# How many times @p needle occurs in @p text, into @p out.
function(_po_count text needle out)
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

# Runs dsd-neo with ARGN in a fresh case folder holding the fixtures. Sets _rc, _err (stderr), _out (stdout), _frames
# (FRAME lines in fl.txt), _events (rows in ev.txt) and _dir in the caller's scope.
macro(_po_run)
    math(EXPR _case_no "${_case_no} + 1")
    set(_dir "${WORK_DIR}/case${_case_no}")
    file(MAKE_DIRECTORY "${_dir}")
    file(GLOB _fixture_files "${_fixtures}/*")
    file(COPY ${_fixture_files} DESTINATION "${_dir}")
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG "HOME=${_dir}"
            "XDG_CONFIG_HOME=${_dir}" "APPDATA=${_dir}"
            "PULSE_RUNTIME_PATH=${_dir}" "PULSE_SERVER=unix:${_dir}/no-server"
            "${DSD_BIN}" ${ARGN}
        WORKING_DIRECTORY "${_dir}"
        INPUT_FILE "${_dir}/stdin.txt"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
        TIMEOUT 60
    )
    if(
        "${_out}${_err}"
            MATCHES
            "AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:"
    )
        _po_fail("${ARGN}: sanitizer report\n${_err}")
    endif()
    set(_frames 0)
    if(EXISTS "${_dir}/fl.txt")
        file(READ "${_dir}/fl.txt" _fl)
        _po_count("${_fl}" "FRAME " _frames)
    endif()
    set(_events 0)
    if(EXISTS "${_dir}/ev.txt")
        file(STRINGS "${_dir}/ev.txt" _ev_rows REGEX ".")
        list(LENGTH _ev_rows _events)
    endif()
endmacro()

# A playback run: the common options, then -r and ARGN.
macro(_po_play)
    _po_run(--frontend none -o null --frame-log fl.txt -J ev.txt -r ${ARGN})
endmacro()

# The last run's exit code, frame count and event row count.
function(_po_expect what want_rc want_frames want_events)
    if(NOT "${_rc}" STREQUAL "${want_rc}")
        _po_fail("${what}: exit '${_rc}', expected ${want_rc}\n${_err}")
    endif()
    if(NOT "${_frames}" STREQUAL "${want_frames}")
        _po_fail("${what}: ${_frames} frames logged, expected ${want_frames}\n${_err}")
    endif()
    if(NOT "${_events}" STREQUAL "${want_events}")
        _po_fail("${what}: ${_events} event rows, expected ${want_events}\n${_err}")
    endif()
endfunction()

# The last run's stderr holds @p needle exactly @p want_count times.
function(_po_expect_count what needle want_count)
    _po_count("${_err}" "${needle}" _n)
    if(NOT _n EQUAL want_count)
        _po_fail("${what}: '${needle}' printed ${_n} times, expected ${want_count}\n${_err}")
    endif()
endfunction()

# Controls: files that play.
_po_play(good.amb)
_po_expect("good.amb" 0 2 0)
_po_play(nonstd.mbe)
_po_expect("nonstd.mbe" 0 1 1)
foreach(_file goodmeta.mbe metagood.mbe)
    _po_play(${_file})
    _po_expect("${_file}" 0 1 1)
    file(READ "${_dir}/ev.txt" _ev)
    if(NOT "${_ev}" MATCHES "TGT: 00002003;")
        _po_fail("${_file}: the call's row does not take the last IDs\n${_ev}")
    endif()
endforeach()

# A raw file whose last frame is cut short plays its whole frames, with a warning.
_po_play(trunc.amb)
_po_expect("trunc.amb" 0 2 0)
_po_expect_count("trunc.amb" "Warning: the last frame of trunc.amb is cut short (3 of 8 bytes) and is not played" 1)

# Raw files that play nothing: each an error, named, exit 1.
foreach(
    _pair
    "part.amb|Error: MBE file part.amb holds no complete frame: not played"
    "cookie.imb|Error: MBE file cookie.imb holds no complete frame: not played"
    "short.amb|Error - incomplete MBE file header: short.amb"
    "missing.amb|Error: could not open missing.amb"
    "bad.amb|Error - unrecognized file type: bad.amb"
)
    string(REPLACE "|" ";" _pair "${_pair}")
    list(GET _pair 0 _file)
    list(GET _pair 1 _message)
    _po_play(${_file})
    _po_expect("${_file}" 1 0 0)
    _po_expect_count("${_file}" "${_message}" 1)
    _po_expect_count("${_file}" " playing " 0)
endforeach()

# The other files still play.
_po_play(missing.amb good.amb bad.amb)
_po_expect("missing.amb good.amb bad.amb" 1 2 0)
_po_expect_count("missing.amb good.amb bad.amb" "Error: could not open missing.amb" 1)
_po_expect_count("missing.amb good.amb bad.amb" "Error - unrecognized file type: bad.amb" 1)

# SDRTrunk exports with no frame the reader plays: an error, no call row, and no "playing" line.
foreach(
    _file
    meta.mbe
    malonly.mbe
    unsup.mbe
    bad.mbe
    empty.mbe
)
    _po_play(${_file})
    _po_expect("${_file}" 1 0 0)
    _po_expect_count(
        "${_file}"
        "SDRTrunk MBE file ${_file} holds no voice frame this reader plays: not played"
        1
    )
    _po_expect_count("${_file}" " playing " 0)
endforeach()

# After a file that plays, one with no voice leaves its call alone: one row, the run exits 1.
foreach(_file meta.mbe malonly.mbe)
    _po_play(good.mbe ${_file})
    _po_expect("good.mbe ${_file}" 1 1 1)
endforeach()

# A malformed frame in a file that plays is a lost frame: said once.
_po_play(malgood.mbe)
_po_expect("malgood.mbe" 0 1 1)
_po_expect_count("malgood.mbe" "Skipping malformed SDRTrunk MBE voice frame" 1)

# Under -Z, each diagnostic is printed once, naming its file.
_po_run(--frontend none -o null -Z -r one.amb missing.amb)
_po_expect("-Z one.amb missing.amb" 1 0 0)
_po_expect_count("-Z one.amb missing.amb" "Error: could not open missing.amb" 1)
_po_run(--frontend none -o null -Z -r trunc.amb)
_po_expect("-Z trunc.amb" 0 0 0)
_po_expect_count("-Z trunc.amb" "Warning: the last frame of trunc.amb is cut short (3 of 8 bytes) and is not played" 1)

# Line starts (#1037): a diagnostic printed while a payload or metadata line is still open on stderr starts a line of
# its own, right after that line: the line, one newline, the message, once.
function(_po_expect_line_start what line message)
    _po_expect_count("${what}" "${message}" 1)
    _po_expect_count("${what}" "${line}\n${message}" 1)
    _po_expect_count("${what}" "${line}\n\n${message}" 0)
endfunction()
_po_run(--frontend none -o null -Z -r one.amb missing.amb)
_po_expect_line_start("-Z one.amb missing.amb" " AMBE 414141414141 err = [41] [41] " "Error: could not open missing.amb")
_po_run(--frontend none -o null -Z -r trunc.amb)
_po_expect_line_start(
    "-Z trunc.amb"
    " AMBE 414141414141 err = [41] [41] "
    "Warning: the last frame of trunc.amb is cut short"
)
_po_play(malgood.mbe)
_po_expect_line_start("malgood.mbe" " Encryption: false" "Skipping malformed SDRTrunk MBE voice frame")
foreach(
    _row
    "good.mbe|| Encryption: false"
    "one.amb|-Z| AMBE 414141414141 err = [41] [41] "
    "good.mbe|-Z| IMBE 000D2C8B6A433D0B7B3400 err = [0] [8] "
    "dmrgood.mbe|-Z| AMBE 71F572C96B4300 err = [0] [0] "
)
    string(REPLACE "|" ";" _row "${_row}")
    list(GET _row 0 _file)
    list(GET _row 1 _payload_flag)
    list(GET _row 2 _line)
    _po_run(--frontend none -o null ${_payload_flag} --frame-log blocker/fl.txt -r ${_file})
    if(NOT "${_rc}" STREQUAL "0")
        _po_fail("frame log under a file, ${_payload_flag} ${_file}: exit '${_rc}', expected 0\n${_err}")
    endif()
    _po_expect_line_start(
        "frame log under a file, ${_payload_flag} ${_file}"
        "${_line}"
        "Unable to open frame log file: blocker/fl.txt\n"
    )
endforeach()
if(EXISTS "/dev/full")
    _po_run(--frontend none -o null -Z --frame-log /dev/full -r good.amb)
    if(NOT "${_rc}" STREQUAL "0")
        _po_fail("-Z frame log /dev/full: exit '${_rc}', expected 0\n${_err}")
    endif()
    _po_expect_line_start(
        "-Z frame log /dev/full"
        " AMBE 414141414141 err = [41] [41] "
        "Failed writing frame log file: /dev/full\n"
    )
else()
    message(
        STATUS
        "playback_outcome_check: no /dev/full here, the frame-log write error row is skipped"
    )
endif()

# -r with no file to play is refused before anything runs: no help, no config, no output file.
foreach(
    _args
    "-r"
    "-r;--"
    "-r;-h"
    "-h;-r"
    "-r;--print-config"
    "-r;-w;w.wav"
)
    _po_run(--frontend none -o null ${_args})
    _po_expect("${_args}" 1 0 0)
    _po_expect_count("${_args}" "-r needs at least one MBE file to play" 1)
    if("${_out}" MATCHES "Usage: dsd-neo" OR "${_out}" MATCHES "\\[input\\]")
        _po_fail("${_args}: help or config printed\n${_out}")
    endif()
    if(EXISTS "${_dir}/w.wav")
        _po_fail("${_args}: w.wav was created")
    endif()
endforeach()

# Controls: a file named, the one-shot runs; a missing value is refused as before.
_po_run(--frontend none -o null -r missing.amb --print-config)
_po_expect("-r missing.amb --print-config" 0 0 0)
if(NOT "${_out}" MATCHES "\\[input\\]")
    _po_fail("-r missing.amb --print-config: no config printed\n${_out}")
endif()
_po_run(--frontend none -o null -r -J)
_po_expect("-r -J" 1 0 0)
_po_expect_count("-r -J" "Option -J requires an argument" 1)

file(REMOVE_RECURSE "${WORK_DIR}")
