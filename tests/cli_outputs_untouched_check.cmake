# SPDX-License-Identifier: GPL-3.0-or-later
#
# A start that ends before the run starts decoding leaves every output it names as it was (issue #1023): the options
# only record what they ask for, and the engine opens and creates the outputs once the run has passed every start step.
# Each case runs dsd-neo in a fresh folder holding the fixtures, with no config (DSD_NEO_CONFIG unset, HOME and the
# config folders pointing at the case), stdin from an empty file and every option before any operand, and checks the
# run's own exit status and message, every fixture's bytes, and that no file or folder appeared.
#
# MODE picks the cases:
# - STATIC: -c, -6, -w (an existing WAV with audio, and a new name), -d, -Q (./DSP absent), the event, frame and P25 SM
#   logs and --p25-bandplan-export, ahead of each ending. The getopt refusal, the one-shots and the config refusal end
#   before the engine, and so does --rtl-list, run once here (with -w on the existing WAV) rather than per ending:
#   librtlsdr opens each attached dongle to read its USB strings, and the CLI has no fake enumeration to point it at
#   (CLI_UNRUN_OUTPUTS_RTL_LIST runs it once too); a missing input and a symbol capture input with a header the reader
#   cannot use end in the engine's set-up; four -r files (missing, an unknown cookie, a raw file with no whole frame, an
#   SDRTrunk export with no frame) end the playlist before any file plays. Only the first five are red on the base for
#   the logs and the export: those reach no engine, so for them the logs and the export are controls; the -c, -6, -w
#   (new name), -d and -Q effects are red for every ending, and the missing input is red for the export (B3), the P25 SM
#   log and the INI-only WAVs.
# - PER_CALL: -P -7 with a journal that does not end in a newline, ahead of the same endings (-w and -P exclude each
#   other, so this is its own matrix). Only the endings in the engine's set-up are red on the base (the per-call folder,
#   its slot files and the journal's repair); the others are controls.
# - RUN: positive controls (a live run on a short WAV opens and creates everything, with the -J and frame-log start
#   lines; a playback run of a file that plays makes them too, with its two frame records, no event row and a static
#   WAV with audio), folder nesting both ways and in mixed spellings, each open failure said once with no success notice (B2),
#   a repeated -d (D11), and the band plan export of a processed run.
# - TERM (POSIX terminal builds): a terminal that cannot open fails the start with -c and -6 untouched.
#
# Expected -D inputs: DSD_BIN, MODE, WORK_DIR, EXAMPLES_DIR.

# A script run with -P takes no policy settings from the project: the project's own minimum here, so CMake 3.x reads
# if() and while() conditions as the project does.
cmake_minimum_required(VERSION 3.20)

foreach(_var DSD_BIN MODE WORK_DIR EXAMPLES_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "cli_outputs_untouched_check: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
set(_fixtures "${WORK_DIR}/fixtures")
file(MAKE_DIRECTORY "${_fixtures}")

# A failure is reported and the cases go on, so one run lists every failure.
function(_ou_fail text)
    message(SEND_ERROR "cli_outputs_untouched_check ${MODE}: ${text}")
endfunction()

# How many times @p needle occurs in @p text, into @p out.
function(_ou_count text needle out)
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

# Fixtures. Text files stand for an earlier capture and raw WAV (any bytes do: a truncation shows), and for logs, a
# journal whose last line is torn (no newline) and an earlier export.
string(REPEAT "x" 100 _saved)
string(REPEAT "y" 300 _raw)
file(WRITE "${_fixtures}/saved.bin" "${_saved}")
file(WRITE "${_fixtures}/raw.wav" "${_raw}")
file(WRITE "${_fixtures}/event.log" "an earlier event\n")
file(WRITE "${_fixtures}/frame.log" "an earlier frame\n")
file(WRITE "${_fixtures}/sm.log" "an earlier sm record\n")
file(WRITE "${_fixtures}/journal.jsonl" "{\"type\":\"torn\"")
file(WRITE "${_fixtures}/export.csv" "an earlier export\n")
file(WRITE "${_fixtures}/text.wav" "not a WAV\n")
file(WRITE "${_fixtures}/bad.bin" "DSDNSYM2")
file(WRITE "${_fixtures}/blocker" "a file, not a folder\n")
file(WRITE "${_fixtures}/stdin.txt" "")
file(
    WRITE "${_fixtures}/cfg.ini"
    "[mode]\ndecode = \"auto\"\n\n[profile.night]\nmode.decode = \"dmr\"\n"
)
file(
    WRITE "${_fixtures}/iqfile.ini"
    "[input]\nsource = \"file\"\nfile_path = \"iqtcp:127.0.0.1:1\"\n"
)
file(
    WRITE "${_fixtures}/wavs.ini"
    "[recording]\nstatic_wav = \"inistatic.wav\"\nraw_wav = \"iniraw.wav\"\n"
)
file(COPY "${EXAMPLES_DIR}/p25_bandplan.csv" DESTINATION "${_fixtures}")

# Playback files (as in playback_outcome_check.cmake): one that plays two frames, and three that open and play nothing
# (an unknown cookie, a raw cookie with no whole record, an SDRTrunk export with no frame).
set(_amb_record "AAAAAAAA")
file(WRITE "${_fixtures}/good.amb" ".amb${_amb_record}${_amb_record}")
file(WRITE "${_fixtures}/bad.amb" "junkjunk")
file(WRITE "${_fixtures}/cookie.imb" ".imb")
file(
    WRITE "${_fixtures}/meta.mbe"
    [=[{"protocol":"APCO25-PHASE1","from":"1001","to":"2002","encrypted":false,"frames":[]}]=]
)

# A WAV with audio (the static WAV's append target) and a short one-channel 48 kHz WAV (the live input), made by one
# playback run: a valid static WAV holds a header and payload, which no CMake command can write.
execute_process(
    COMMAND
        "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG "HOME=${WORK_DIR}"
        "XDG_CONFIG_HOME=${WORK_DIR}" "APPDATA=${WORK_DIR}" "${DSD_BIN}"
        --frontend none -o null -w "${_fixtures}/static.wav" -6
        "${_fixtures}/input.wav" -r "${_fixtures}/good.amb"
    WORKING_DIRECTORY "${WORK_DIR}"
    INPUT_FILE "${_fixtures}/stdin.txt"
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    TIMEOUT 60
)
set(_static_size 0)
if(EXISTS "${_fixtures}/static.wav")
    file(SIZE "${_fixtures}/static.wav" _static_size)
endif()
if(
    NOT _rc EQUAL 0
    OR NOT EXISTS "${_fixtures}/input.wav"
    OR _static_size LESS_EQUAL 44
)
    message(
        FATAL_ERROR
        "cli_outputs_untouched_check: fixture WAVs not made (exit ${_rc})\n${_err}"
    )
endif()

file(GLOB _fixture_files "${_fixtures}/*")
set(_tracked "")
foreach(_file ${_fixture_files})
    get_filename_component(_name "${_file}" NAME)
    file(SHA256 "${_file}" _hash_${_name})
    list(APPEND _tracked "${_name}")
endforeach()

set(_case_no 0)

# The folder's names, files and folders, recursively, into @p out.
function(_ou_list dir out)
    file(GLOB_RECURSE _names LIST_DIRECTORIES true RELATIVE "${dir}" "${dir}/*")
    list(SORT _names)
    set(${out} "${_names}" PARENT_SCOPE)
endfunction()

# Runs dsd-neo with ARGN in a fresh case folder holding the fixtures. Sets _rc, _out, _err and _dir in the caller's
# scope, with ENV_ARGS (a list of NAME=VALUE) added to the environment.
macro(_ou_run)
    math(EXPR _case_no "${_case_no} + 1")
    set(_dir "${WORK_DIR}/case${_case_no}")
    file(REMOVE_RECURSE "${_dir}")
    file(MAKE_DIRECTORY "${_dir}")
    file(COPY ${_fixture_files} DESTINATION "${_dir}")
    _ou_list("${_dir}" _before)
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" -E env --unset=DSD_NEO_CONFIG "HOME=${_dir}"
            "XDG_CONFIG_HOME=${_dir}" "APPDATA=${_dir}"
            "PULSE_RUNTIME_PATH=${_dir}" "PULSE_SERVER=unix:${_dir}/no-server"
            ${_ou_env} "${DSD_BIN}" ${ARGN}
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
        _ou_fail("${ARGN}: sanitizer report\n${_err}")
    endif()
endmacro()

# The last run left every fixture's bytes as they were and made no file or folder.
function(_ou_expect_untouched what)
    foreach(_name ${_tracked})
        if(NOT EXISTS "${_dir}/${_name}")
            _ou_fail("${what}: ${_name} was removed")
            continue()
        endif()
        file(SHA256 "${_dir}/${_name}" _now)
        if(NOT "${_now}" STREQUAL "${_hash_${_name}}")
            _ou_fail("${what}: ${_name} was changed\n${_err}")
        endif()
    endforeach()
    _ou_list("${_dir}" _after)
    if(NOT "${_after}" STREQUAL "${_before}")
        set(_new ${_after})
        list(REMOVE_ITEM _new ${_before})
        _ou_fail("${what}: made ${_new}\n${_err}")
    endif()
endfunction()

# The last run's exit status, and its stdout (OUT) or stderr (ERR) holding @p needle.
function(_ou_expect_end what want_rc stream needle)
    if(NOT "${_rc}" STREQUAL "${want_rc}")
        _ou_fail("${what}: exit '${_rc}', expected ${want_rc}\n${_out}\n${_err}")
    endif()
    if(stream STREQUAL "OUT")
        set(_text "${_out}")
    else()
        set(_text "${_err}")
    endif()
    string(FIND "${_text}" "${needle}" _at)
    if(_at EQUAL -1)
        _ou_fail("${what}: no '${needle}'\n${_out}\n${_err}")
    endif()
endfunction()

# --rtl-list lists, finds none (exit 0), or has no RTL-SDR support in this build (exit 1): never the decoder running.
# It enumerates the dongles and starts none, though librtlsdr opens each one to read its USB strings.
function(_ou_expect_rtl_list what)
    if("${_err}" MATCHES "RTL-SDR support unavailable")
        set(_want 1)
    elseif(
        "${_err}${_out}" MATCHES "No RTL-SDR devices found\\.|RTL-SDR [0-9]+: "
    )
        set(_want 0)
    else()
        _ou_fail("${what}: no list and no reason\n${_out}\n${_err}")
        return()
    endif()
    if(NOT "${_rc}" STREQUAL "${_want}")
        _ou_fail("${what}: exit '${_rc}', expected ${_want}\n${_err}")
    endif()
endfunction()

# Each ending: its label, its arguments (','-separated), exit status, stream and message. The -r files play nothing:
# playback opens the outputs at the first file that plays, as it commits (#1023 D8).
set(_endings
    "getopt refusal|-H,xyz|1|ERR|-H expects 10, 32, or 64 hex digits"
    "help|-h|0|OUT|Usage: dsd-neo"
    "print config|--print-config|0|OUT|[input]"
    "config template|--dump-config-template|0|OUT|DSD-neo configuration template"
    "validate config|--validate-config,cfg.ini|0|ERR|cfg.ini: OK"
    "list profiles|--config,cfg.ini,--list-profiles|0|OUT|night"
    "config refused after the parse|--config,iqfile.ini|1|ERR|[input] file_path is an I/Q stream"
    "missing input|-i,missing.wav|1|ERR|couldn't open input file missing.wav"
    "unusable symbol capture header|-i,bad.bin|1|ERR|Unsupported symbol capture header in bad.bin"
    "missing playback file|-r,missing.amb|1|ERR|Error: could not open missing.amb"
    "unknown playback cookie|-r,bad.amb|1|ERR|Error - unrecognized file type: bad.amb"
    "raw playback file with no frame|-r,cookie.imb|1|ERR|Error: MBE file cookie.imb holds no complete frame: not played"
    "SDRTrunk file with no frame|-r,meta.mbe|1|ERR|SDRTrunk MBE file meta.mbe holds no voice frame this reader plays"
)

# Every ending after @p outputs (a list): the run's own end, and nothing touched.
function(_ou_matrix tag outputs)
    foreach(_ending ${_endings})
        string(REPLACE "|" ";" _parts "${_ending}")
        list(GET _parts 0 _label)
        list(GET _parts 1 _args)
        list(GET _parts 2 _want)
        list(GET _parts 3 _stream)
        list(GET _parts 4 _needle)
        string(REPLACE "," ";" _args "${_args}")
        set(_what "${tag}, ${_label}")
        _ou_run(--frontend none -o null ${outputs} ${_args})
        _ou_expect_end("${_what}" "${_want}" "${_stream}" "${_needle}")
        _ou_expect_untouched("${_what}")
    endforeach()
    set(_case_no ${_case_no} PARENT_SCOPE)
endfunction()

set(_logs
    -J
    event.log
    --frame-log
    frame.log
    --p25-sm-log
    sm.log
    --p25-bandplan
    p25_bandplan.csv
    --p25-bandplan-export
    export.csv
)

if(MODE STREQUAL "STATIC")
    # -w names an existing WAV with audio, then a new name (an existing WAV opened to append can keep its bytes; the
    # new name shows an open).
    foreach(_wav static.wav new.wav)
        _ou_matrix(
            "-w ${_wav}"
            "-c;saved.bin;-6;raw.wav;-w;${_wav};-d;mbe;-Q;q.bin;${_logs}"
        )
    endforeach()
    # --rtl-list once (see the header).
    _ou_run(
        --frontend none -o null -c saved.bin -6 raw.wav -w static.wav -d mbe -Q q.bin ${_logs} --rtl-list
    )
    _ou_expect_rtl_list("-w static.wav, rtl list")
    _ou_expect_untouched("-w static.wav, rtl list")
    # The recordings a config names (static_wav, raw_wav), which only the engine's set-up opened.
    _ou_run(--frontend none -o null --config wavs.ini -i missing.wav)
    _ou_expect_end("INI-only WAVs, missing input" 1 ERR "couldn't open input file missing.wav")
    _ou_expect_untouched("INI-only WAVs, missing input")
elseif(MODE STREQUAL "PER_CALL")
    _ou_matrix("-P -7" "-P;-7;calls;--wav-journal;journal.jsonl;${_logs}")
elseif(MODE STREQUAL "RUN")
    # A live run on a short WAV: everything opens and is created, the capture gets its header, the logs their start
    # lines (a playback run writes no event row: it emits no start line).
    _ou_run(
        --frontend none -o null -c cap.bin -6 rawout.wav -w out.wav -d mbe -Q q.bin -J ev.txt --frame-log fl.txt -i
        input.wav
    )
    if(NOT _rc EQUAL 0)
        _ou_fail("live run: exit '${_rc}'\n${_err}")
    endif()
    file(READ "${_dir}/cap.bin" _cap HEX LIMIT 8)
    if(NOT _cap STREQUAL "4453444e53594d32") # DSDNSYM2
        _ou_fail("live run: the capture has no header\n${_err}")
    endif()
    foreach(_wav rawout.wav out.wav)
        if(NOT EXISTS "${_dir}/${_wav}")
            _ou_fail("live run: ${_wav} was not made\n${_err}")
        endif()
    endforeach()
    foreach(_folder mbe DSP)
        if(NOT IS_DIRECTORY "${_dir}/${_folder}")
            _ou_fail("live run: ${_folder}/ was not made\n${_err}")
        endif()
    endforeach()
    # The event log holds the run's two start records, once each and in order.
    set(_ev "")
    if(EXISTS "${_dir}/ev.txt")
        file(READ "${_dir}/ev.txt" _ev)
    endif()
    set(_started "DSD-neo Started and Event History Initialized;")
    set(_display "Any decoded voice calls or data calls display here;")
    _ou_count("${_ev}" "${_started}" _n_started)
    _ou_count("${_ev}" "${_display}" _n_display)
    string(FIND "${_ev}" "${_started}" _at_started)
    string(FIND "${_ev}" "${_display}" _at_display)
    if(
        NOT _n_started EQUAL 1
        OR NOT _n_display EQUAL 1
        OR NOT _at_started LESS _at_display
    )
        _ou_fail("live run: the event log's two start records, once each and in order\n${_ev}\n${_err}")
    endif()
    file(READ "${_dir}/fl.txt" _fl)
    string(FIND "${_fl}" "DSD-neo frame logging initialized" _at)
    if(_at EQUAL -1)
        _ou_fail("live run: no frame log start line\n${_fl}")
    endif()
    foreach(
        _notice
        "Saving symbol capture to cap.bin"
        "Raw audio WAV output: rawout.wav"
        "Static WAV output: out.wav"
        "Creating directory mbe "
        "Creating directory ./DSP "
    )
        _ou_count("${_err}" "${_notice}" _n)
        if(NOT _n EQUAL 1)
            _ou_fail("live run: '${_notice}' said ${_n} times\n${_err}")
        endif()
    endforeach()

    # A playback run whose file plays opens the same outputs at that file: the capture's header, the WAVs, the folders,
    # the file's two frame records and no event row (playback emits no start line), and a static WAV that holds the
    # file's audio, not only its header.
    _ou_run(
        --frontend none -o null -c cap.bin -6 rawout.wav -w out.wav -d mbe -Q q.bin -J ev.txt --frame-log fl.txt -r
        good.amb
    )
    if(NOT _rc EQUAL 0)
        _ou_fail("playback run: exit '${_rc}'\n${_err}")
    endif()
    set(_cap "")
    if(EXISTS "${_dir}/cap.bin")
        file(READ "${_dir}/cap.bin" _cap HEX LIMIT 8)
    endif()
    if(NOT _cap STREQUAL "4453444e53594d32") # DSDNSYM2
        _ou_fail("playback run: the capture has no header\n${_err}")
    endif()
    foreach(_wav rawout.wav out.wav)
        if(NOT EXISTS "${_dir}/${_wav}")
            _ou_fail("playback run: ${_wav} was not made\n${_err}")
        endif()
    endforeach()
    foreach(_folder mbe DSP)
        if(NOT IS_DIRECTORY "${_dir}/${_folder}")
            _ou_fail("playback run: ${_folder}/ was not made\n${_err}")
        endif()
    endforeach()
    set(_fl "")
    if(EXISTS "${_dir}/fl.txt")
        file(READ "${_dir}/fl.txt" _fl)
    endif()
    _ou_count("${_fl}" "FRAME " _frames)
    set(_events 0)
    if(EXISTS "${_dir}/ev.txt")
        file(STRINGS "${_dir}/ev.txt" _ev_rows REGEX ".")
        list(LENGTH _ev_rows _events)
    endif()
    set(_static_size 0)
    if(EXISTS "${_dir}/out.wav")
        file(SIZE "${_dir}/out.wav" _static_size)
    endif()
    if(NOT _frames EQUAL 2 OR NOT _events EQUAL 0 OR _static_size LESS_EQUAL 44)
        _ou_fail(
            "playback run: ${_frames} frame records, ${_events} event rows, static WAV ${_static_size} bytes\n${_err}"
        )
    endif()

    # Nesting, both ways and in mixed spellings: the folders a run asks for are created whichever is the other's parent,
    # and a journal inside one opens. The first and the third are controls (the base made the -d folder while it parsed);
    # in the second the -d folder is inside the per-call one.
    foreach(
        _row
        "-d,rec,-P,-7,rec/calls,--wav-journal,rec/calls/j.jsonl|rec/calls/j.jsonl"
        "-d,rec/mbe,-P,-7,rec|rec/mbe"
        "-d,@ABS@/rec,-P,-7,rec/calls,--wav-journal,rec/calls/j.jsonl|rec/calls/j.jsonl"
    )
        string(REPLACE "|" ";" _row "${_row}")
        list(GET _row 0 _args)
        list(GET _row 1 _made)
        math(EXPR _next_case "${_case_no} + 1")
        string(REPLACE "@ABS@" "${WORK_DIR}/case${_next_case}" _args "${_args}")
        string(REPLACE "," ";" _args "${_args}")
        _ou_run(--frontend none -o null ${_args} -i input.wav)
        if(NOT _rc EQUAL 0 OR NOT EXISTS "${_dir}/${_made}")
            _ou_fail("nesting ${_args}: exit '${_rc}', ${_made} not made\n${_err}")
        endif()
        _ou_count("${_err}" "could not create directory" _n)
        if(NOT _n EQUAL 0)
            _ou_fail("nesting ${_args}: a folder failed\n${_err}")
        endif()
    endforeach()

    # B2: an output that cannot open (its folder is a file) is said once by its opener, with no success notice, and
    # decoding goes on. The same for a -w that is not a WAV, which keeps its bytes.
    _ou_run(
        --frontend none -o null -6 blocker/raw.wav -w blocker/s.wav -c blocker/c.bin -i input.wav
    )
    if(NOT _rc EQUAL 0)
        _ou_fail("blocked outputs: exit '${_rc}'\n${_err}")
    endif()
    foreach(
        _pair
        "could not open raw wav output file blocker/raw.wav|1"
        "could not open wav output file blocker/s.wav|1"
        "could not open symbol capture file blocker/c.bin|1"
        "Raw audio WAV output|0"
        "Static WAV output|0"
        "Saving symbol capture|0"
    )
        string(REPLACE "|" ";" _pair "${_pair}")
        list(GET _pair 0 _needle)
        list(GET _pair 1 _want)
        _ou_count("${_err}" "${_needle}" _n)
        if(NOT _n EQUAL _want)
            _ou_fail("blocked outputs: '${_needle}' said ${_n} times, expected ${_want}\n${_err}")
        endif()
    endforeach()
    _ou_run(--frontend none -o null -w text.wav -i input.wav)
    _ou_count("${_err}" "could not open wav output file text.wav" _n)
    _ou_count("${_err}" "Static WAV output" _notices)
    file(SHA256 "${_dir}/text.wav" _now)
    if(
        NOT _rc EQUAL 0
        OR NOT _n EQUAL 1
        OR NOT _notices EQUAL 0
        OR NOT "${_now}" STREQUAL "${_hash_text.wav}"
    )
        _ou_fail("-w on a file that is not a WAV: exit '${_rc}', said ${_n} times, ${_notices} notices\n${_err}")
    endif()

    # D11: a repeated -d keeps its last value, and only that folder is created when the run starts: `-d a -d a/b`
    # used to create a while it parsed the first -d, so a/b could be made too. Now a/b's parent is missing; the folder
    # is reported once and decoding goes on.
    _ou_run(--frontend none -o null -d a -d a/b -i input.wav)
    _ou_count("${_err}" "could not create directory a/b" _n)
    if(NOT _rc EQUAL 0 OR EXISTS "${_dir}/a" OR NOT _n EQUAL 1)
        _ou_fail("-d a -d a/b: exit '${_rc}', a made or a/b said ${_n} times\n${_err}")
    endif()

    # The band plan export of a run that processed its input replaces the earlier export (the control for the
    # unprocessed runs above).
    _ou_run(
        --frontend none -o null --p25-bandplan p25_bandplan.csv --p25-bandplan-export export.csv -i input.wav
    )
    file(SHA256 "${_dir}/export.csv" _now)
    if(NOT _rc EQUAL 0 OR "${_now}" STREQUAL "${_hash_export.csv}")
        _ou_fail("processed run: exit '${_rc}', export not replaced\n${_err}")
    endif()
elseif(MODE STREQUAL "TERM")
    # A terminal that cannot open fails the frontend's start hook: the run never starts, so its outputs stay as they
    # were.
    set(_ou_env "TERM=dsd-neo-missing-terminal")
    _ou_run(-N -o null -c saved.bin -6 raw.wav -d mbe -i input.wav)
    set(_ou_env "")
    _ou_expect_end("invalid TERM" 1 ERR "Failed to start terminal frontend")
    _ou_expect_untouched("invalid TERM")
else()
    message(FATAL_ERROR "cli_outputs_untouched_check: unknown MODE ${MODE}")
endif()

file(REMOVE_RECURSE "${WORK_DIR}")
