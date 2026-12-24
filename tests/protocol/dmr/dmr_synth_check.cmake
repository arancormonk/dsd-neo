# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs one DMR_SYNTH_* case (issue #729): generates a synthetic DMR BS WAV and
# its expectation file with dsd-neo_test_dmr_synth_gen, decodes the WAV with
# `dsd-neo -o null -fs -i <wav> --frame-log <log> -Z [keys]`, places every
# printed AMBE frame at its (slot, superframe, VC, frame) and compares it with
# the 49-bit plaintext the generator recorded.
#
# Placement: each frame follows the voice burst header the decoder printed
# ("[SLOTn] ... | VCv"). The superframe is tracked per slot (the next burst
# position whose VC number matches, counting frame-sync-miss bursts; after a
# BS loop drop-out the decoder can only re-enter at a later VC1) and is
# re-anchored to the superframe whose expected frames the burst matches best
# when a run of bursts went missing unseen. An MS transmission (--ms, issue
# #834) prints one "DMR MS/DM MODE/MONO ... | VC*" line per superframe, at
# burst A; its frames are slot 1's, VC1 to VC6 in order, three per burst. A
# direct mode sync word's line has "| DM TS1" or "| DM TS2" after the colour
# code.
#
# Held bursts (discussion #958): a burst the voice gate holds is printed under
# -Z as received, after a line marked "(held)": BS "| VC1* (held)" (the
# bootstrap's burst A) and "| VCn (held)", MS "| VC* (held)" on burst A's line,
# "(held, frames 2-3)" or "(held, frame 3)" when only those frames were read
# back, and "| VCn (held)" for a later burst. A held burst is matched by content
# to the transmitted burst it is and never placed by sequence (noise held before
# the polarity is proven matches none); it is not a decoded frame and counts
# toward no decoded total and no drop-out check.
#
# The expectation file's rows: slot superframe vc frame plaintext transmitted
# (the ciphertext of an encrypted call).
#
# Required -D inputs: DSD_BIN, GEN_BIN, WORK_DIR, CASE, GEN_ARGS; or, to check
# the parser on a decoder output given as text, CASE, DEC_STDERR (the -Z stderr)
# and EXPECTATION (an expectation file), which run neither the generator nor
# the decoder.
# Optional -D inputs:
#   DEC_ARGS          extra decoder arguments (keys), shell-quoted
#   MATCH             all (default): every decoded frame equals its plaintext;
#                     after_fault: every frame decoded after the first fault
#                     burst does; transmitted: every decoded frame equals the
#                     bits transmitted (a run without the key, which passes an
#                     encrypted call's frames as received); none: no check
#   HELD              the bursts printed held, in order, as slot:superframe:vc
#                     for all three frames, or slot:superframe:vc:F for an MS
#                     burst A read back from frame F (2 or 3) on
#                     (space-separated; "" for none): no other burst may be,
#                     and every held frame must equal the bits transmitted
#   HELD_FORM         bs or ms: the reader whose held lines the run must print
#                     (BS slot lights, or MS/DM MODE/MONO)
#   BEFORE_HELD_REGEX a regex a stderr line before the first held burst's must
#                     match (the PI header that gives the held frames' MI); the
#                     lines it sees read ";" as "," and "[" "]" as "<" ">"
#   MAX_MISSING       per voice slot, decoded frames >= expected - MAX_MISSING
#   MIN_PERCENT       per voice slot, decoded frames >= MIN_PERCENT% of expected
#   RECOVER           next_superframe: on the fault slot, the first frame
#                     decoded after the fault is in the next superframe and
#                     every frame from it to the end of the call is decoded;
#                     immediate: every frame after the fault burst is decoded,
#                     on every voice slot
#   MAX_CORRECTIONS   sum of the AMBE corrections (second err field, both
#                     slots) in the frame log must stay below this
#   NO_DROPOUT        1: no "CACH/EMB ERR" / "CACH/SYNC ERR" BS loop drop-out
#                     before the last decoded voice frame
#   REQUIRE_REGEX     the decoder output must match this regex
#   FORBID_REGEX      neither decoder stream (stderr, stdout) may match this
#                     regex
#   DEC_STDOUT        with DEC_STDERR: the decoder's stdout as text (FORBID_REGEX
#                     reads it too)
if(DEFINED DEC_STDERR)
    set(_required CASE EXPECTATION)
else()
    set(_required
        DSD_BIN
        GEN_BIN
        WORK_DIR
        CASE
        GEN_ARGS
    )
endif()
foreach(_var IN LISTS _required)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "dmr_synth_check: missing -D${_var}")
    endif()
endforeach()
if(NOT DEFINED MATCH)
    set(MATCH all)
endif()
# The expectation column a decoded frame is compared with: plaintext (E) or the
# bits transmitted (T).
set(_V E)
if(MATCH STREQUAL "transmitted")
    set(_V T)
endif()

if(DEFINED DEC_STDERR)
    set(_exp "${EXPECTATION}")
    set(_flog "")
    file(READ "${DEC_STDERR}" _err_text)
    set(_out_text "")
    if(DEFINED DEC_STDOUT)
        file(READ "${DEC_STDOUT}" _out_text)
    endif()
else()
    file(REMOVE_RECURSE "${WORK_DIR}")
    file(MAKE_DIRECTORY "${WORK_DIR}")
    set(_wav "${WORK_DIR}/signal.wav")
    set(_exp "${WORK_DIR}/expected.txt")
    set(_flog "${WORK_DIR}/frames.log")
    set(_dec_out "${WORK_DIR}/decoder.stdout")
    set(_dec_err "${WORK_DIR}/decoder.stderr")

    separate_arguments(_gen_args UNIX_COMMAND "${GEN_ARGS}")
    set(_dec_args)
    if(DEFINED DEC_ARGS)
        separate_arguments(_dec_args UNIX_COMMAND "${DEC_ARGS}")
    endif()

    string(TIMESTAMP _t0 "%s" UTC)
    execute_process(
        COMMAND "${GEN_BIN}" -o signal.wav -e expected.txt ${_gen_args}
        WORKING_DIRECTORY "${WORK_DIR}"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
        TIMEOUT 60
    )
    if(NOT "${_rc}" STREQUAL "0")
        message(
            FATAL_ERROR
            "${CASE}: generator failed (exit ${_rc}):\n${_out}\n${_err}"
        )
    endif()
    string(TIMESTAMP _t1 "%s" UTC)
    # The decoder reads no user config: the operator's would change what is decoded, and its save on exit would
    # overwrite that file.
    unset(ENV{DSD_NEO_CONFIG})
    execute_process(
        COMMAND
            "${DSD_BIN}" --frontend none -o null -fs -i "${_wav}" --frame-log
            "${_flog}" -Z ${_dec_args}
        RESULT_VARIABLE _rc
        OUTPUT_FILE "${_dec_out}"
        ERROR_FILE "${_dec_err}"
        TIMEOUT 100
    )
    string(TIMESTAMP _t2 "%s" UTC)
    math(EXPR _gen_s "${_t1} - ${_t0}")
    math(EXPR _dec_s "${_t2} - ${_t1}")
    message(STATUS "${CASE}: generator ${_gen_s} s, decoder ${_dec_s} s")

    file(READ "${_dec_err}" _err_text)
    file(READ "${_dec_out}" _out_text)
    set(_all_text "${_out_text}\n${_err_text}")
    if(
        "${_all_text}"
            MATCHES
            "AddressSanitizer|ThreadSanitizer|UndefinedBehaviorSanitizer|LeakSanitizer|runtime error:"
    )
        message(FATAL_ERROR "${CASE}: sanitizer report in ${_dec_err}")
    endif()
    if(NOT "${_rc}" STREQUAL "0")
        message(
            FATAL_ERROR
            "${CASE}: decoder exited with '${_rc}' (output in ${WORK_DIR})"
        )
    endif()
endif()

# Decoder text -> CMake list: brackets and semicolons would change how CMake
# splits a list, and ANSI colour sequences carry unbalanced brackets.
function(_dmr_synth_to_lines text out_var)
    string(ASCII 27 _esc)
    string(REPLACE "${_esc}" "" text "${text}")
    string(REPLACE "\\" "/" text "${text}")
    string(REPLACE ";" "," text "${text}")
    string(REPLACE "[" "<" text "${text}")
    string(REPLACE "]" ">" text "${text}")
    string(REPLACE "\r" "" text "${text}")
    string(REPLACE "\n" ";" text "${text}")
    set(${out_var} "${text}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------- expectation
file(STRINGS "${_exp}" _exp_lines)
set(_nsf 0)
set(_voice_slots)
set(_fault_slot "")
# A superframe the generator destroyed entirely cannot be decoded: placement
# starts after the lost ones.
set(_last_pos_1 -1)
set(_last_pos_2 -1)
foreach(_line IN LISTS _exp_lines)
    if(_line MATCHES "^# superframes ([0-9]+)$")
        set(_nsf ${CMAKE_MATCH_1})
    elseif(_line MATCHES "^# lost ([12]) ([0-9]+)$")
        math(EXPR _lost_end "(${CMAKE_MATCH_2} + 1) * 6 - 1")
        if(_lost_end GREATER _last_pos_${CMAKE_MATCH_1})
            set(_last_pos_${CMAKE_MATCH_1} ${_lost_end})
        endif()
    elseif(_line MATCHES "^# voice_slot ([12])$")
        list(APPEND _voice_slots ${CMAKE_MATCH_1})
    elseif(_line MATCHES "^# fault ([12]) ([0-9]+) ([1-6]) ([a-z]+)$")
        if("${_fault_slot}" STREQUAL "")
            set(_fault_slot ${CMAKE_MATCH_1})
            set(_fault_sf ${CMAKE_MATCH_2})
            set(_fault_vc ${CMAKE_MATCH_3})
            set(_fault_mode ${CMAKE_MATCH_4})
        endif()
    elseif(
        _line
            MATCHES
            "^([12]) ([0-9]+) ([1-6]) ([0-2]) ([0-9A-F]+) ([0-9A-F]+)$"
    )
        set(_E_${CMAKE_MATCH_1}_${CMAKE_MATCH_2}_${CMAKE_MATCH_3}_${CMAKE_MATCH_4}
            ${CMAKE_MATCH_5}
        )
        set(_T_${CMAKE_MATCH_1}_${CMAKE_MATCH_2}_${CMAKE_MATCH_3}_${CMAKE_MATCH_4}
            ${CMAKE_MATCH_6}
        )
    elseif(_line MATCHES "^[12] ")
        message(FATAL_ERROR "${CASE}: malformed expectation row '${_line}'")
    endif()
endforeach()
if(_nsf EQUAL 0 OR NOT _voice_slots)
    message(FATAL_ERROR "${CASE}: malformed expectation file ${_exp}")
endif()
math(EXPR _nexp_per_slot "${_nsf} * 18")
if(MATCH STREQUAL "after_fault" OR DEFINED RECOVER)
    if("${_fault_slot}" STREQUAL "")
        message(FATAL_ERROR "${CASE}: MATCH/RECOVER need a generator fault")
    endif()
    math(EXPR _fault_burst "${_fault_sf} * 6 + ${_fault_vc} - 1")
endif()

# ---------------------------------------------------------------- placement
set(_skipped_1 0)
set(_skipped_2 0)
set(_dropped_1 0)
set(_dropped_2 0)
set(_have_1 0) # a burst of the slot has been placed
set(_have_2 0)
set(_cur_slot "")
set(_cur_vc "")
set(_ms_vc "") # the MS superframe's next burst number after a flush, "" outside one
set(_ms_first 0) # the MS superframe's first decoded burst is still to be placed
set(_cur_held 0) # the burst being read was printed held
set(_cur_first 0) # the first of its frames printed (0-2): an MS burst A read back in part
set(_pending)
set(_decoded) # entries "slot|sf|vc|frame|hex|line"
set(_held_groups) # one entry per held burst printed, in order: "slot:sf:vc:first:frames"
set(_parse_failures)
set(_unplaced 0) # AMBE lines outside any burst
set(_first_held_ln "") # the line of the first held burst's header
set(_before_held_seen 0) # BEFORE_HELD_REGEX matched a line before it
set(_held_form "") # bs or ms: the form of the run's first held line

# The superframe of the pending frames on slot _s at burst _cur_vc: the next position whose VC number matches,
# re-anchored on content when a run of bursts went missing unseen. Sets _est, and _bestm to the most pending frames any
# candidate superframe's expected frames matched.
macro(_dmr_synth_place)
    math(EXPR _min_pos "${_last_pos_${_s}} + 1 + ${_skipped_${_s}}")
    if(_dropped_${_s} AND _have_${_s})
        # the loop ended after the last decoded burst; re-entry is at a later VC1
        math(EXPR _vc1 "((${_last_pos_${_s}} + 1) / 6 + 1) * 6")
        if(_vc1 GREATER _min_pos)
            set(_min_pos ${_vc1})
        endif()
    endif()
    math(
        EXPR _pos
        "${_min_pos} + ((((${_cur_vc} - 1 - ${_min_pos}) % 6) + 6) % 6)"
    )
    math(EXPR _est "${_pos} / 6")
    # re-anchor on content when a run of bursts went missing unseen
    set(_best ${_est})
    set(_bestm -1)
    math(EXPR _cand "${_est} - 1")
    if(_cand LESS 0)
        set(_cand 0)
    endif()
    math(EXPR _cand_end "${_est} + 5")
    while(_cand LESS_EQUAL _cand_end)
        set(_m 0)
        set(_i ${_cur_first})
        foreach(_hx IN LISTS _pending)
            if(
                DEFINED _${_V}_${_s}_${_cand}_${_cur_vc}_${_i}
                AND "${_${_V}_${_s}_${_cand}_${_cur_vc}_${_i}}" STREQUAL "${_hx}"
            )
                math(EXPR _m "${_m} + 1")
            endif()
            math(EXPR _i "${_i} + 1")
        endforeach()
        # the sequence's own position wins a tie (identical frames in consecutive superframes)
        if(_m GREATER _bestm OR (_m EQUAL _bestm AND _cand EQUAL _est))
            set(_best ${_cand})
            set(_bestm ${_m})
        endif()
        math(EXPR _cand "${_cand} + 1")
    endwhile()
    if(_bestm GREATER_EQUAL 2 AND NOT _best EQUAL _est)
        set(_est ${_best})
    endif()
endmacro()

# The first burst an MS superframe decodes after its burst A line (issue #834): burst A, or a later one when the voice
# gate held the bursts before it (an MS call plays from its first EMB that agrees with an earlier colour code, so from
# B or C at call start; the gate holds at most A and B). It is the burst of A to C whose expected frames the pending
# ones match best, at least two; the earliest on a tie. A decoder that started a superframe at a later burst, or
# placed frames at the wrong one, is still caught: no candidate past C is tried.
macro(_dmr_synth_ms_anchor)
    set(_s ${_cur_slot})
    # the burst the lines name next (A, or the one after a held burst) wins a tie
    set(_ms_known ${_cur_vc})
    set(_ms_best_vc ${_cur_vc})
    set(_ms_best_m -1)
    set(_ms_cands 1 2 3)
    if(_ms_known GREATER 3)
        list(APPEND _ms_cands ${_ms_known})
    endif()
    foreach(_ms_v IN LISTS _ms_cands)
        set(_cur_vc ${_ms_v})
        _dmr_synth_place()
        if(
            _bestm GREATER _ms_best_m
            OR (_bestm EQUAL _ms_best_m AND _ms_v EQUAL _ms_known)
        )
            set(_ms_best_vc ${_ms_v})
            set(_ms_best_m ${_bestm})
        endif()
    endforeach()
    if(_ms_best_m GREATER_EQUAL 2)
        set(_cur_vc ${_ms_best_vc})
    else()
        set(_cur_vc ${_ms_known})
    endif()
    math(EXPR _ms_vc "${_cur_vc} + 1")
    set(_ms_first 0)
endmacro()

# A held burst is recorded as printed, with its frames; it is matched to the transmitted burst it is once every
# decoded burst is placed (evaluation). It is never placed by sequence, so it moves no placement cursor, and a held
# burst with no frames still counts.
macro(_dmr_synth_flush_held)
    list(LENGTH _pending _np)
    string(REPLACE ";" "," _hxs "${_pending}")
    list(
        APPEND _held_groups
        "${_cur_slot}|${_cur_vc}|${_cur_first}|${_np}|${_hxs}"
    )
endmacro()

# A decoded burst is placed by sequence and re-anchored on content (_dmr_synth_place()); it may print at most three
# frames.
macro(_dmr_synth_flush)
    list(LENGTH _pending _np)
    if(NOT "${_cur_slot}" STREQUAL "" AND _cur_held)
        _dmr_synth_flush_held()
    elseif(NOT "${_cur_slot}" STREQUAL "" AND _np GREATER 0)
        set(_s ${_cur_slot})
        _dmr_synth_place()
        math(EXPR _last_pos_${_s} "${_est} * 6 + ${_cur_vc} - 1")
        set(_skipped_${_s} 0)
        set(_dropped_${_s} 0)
        set(_have_${_s} 1)
        if(_np GREATER 3)
            list(
                APPEND _parse_failures
                "${CASE}: slot ${_s} superframe ${_est} vc ${_cur_vc}: ${_np} AMBE frames printed for one burst"
            )
        endif()
        set(_i 0)
        foreach(_hx IN LISTS _pending)
            list(GET _pending_lines ${_i} _pl)
            math(EXPR _fr "${_i} + ${_cur_first}")
            list(
                APPEND _decoded
                "${_s}|${_est}|${_cur_vc}|${_fr}|${_hx}|${_pl}"
            )
            math(EXPR _i "${_i} + 1")
        endforeach()
    endif()
    set(_pending)
    set(_pending_lines)
    set(_cur_slot "")
    set(_cur_held 0)
    set(_cur_first 0)
endmacro()

# Every held mark on a sync line, as printed (the lines below read ";" as ","), is one of the three the decoder prints,
# ending its line.
string(REPLACE ";" "<semicolon>" _raw_text "${_err_text}")
string(REGEX MATCHALL "Sync:[^\n]*\\(held[^\n]*" _marks "${_raw_text}")
foreach(_mk IN LISTS _marks)
    string(REGEX REPLACE "^.*(\\(held)" "\\1" _mk "${_mk}")
    string(REPLACE "\r" "" _mk "${_mk}")
    string(STRIP "${_mk}" _mk)
    if(
        NOT _mk STREQUAL "(held)"
        AND NOT _mk STREQUAL "(held, frames 2-3)"
        AND NOT _mk STREQUAL "(held, frame 3)"
    )
        list(APPEND _parse_failures "${CASE}: unrecognised held mark '${_mk}'")
    endif()
endforeach()
_dmr_synth_to_lines("${_err_text}" _lines)
set(_ln 0)
set(_last_ambe_ln 0)
set(_dropout_lns)
set(_pending_lines)
# An MS/DM line up to its burst: the colour code, then direct mode's slot when the sync word named one.
set(_ms_head
    "DMR MS/DM MODE/MONO \\| Color Code=(XX|[0-9][0-9]) (\\| DM TS[12] )?"
)
foreach(_line IN LISTS _lines)
    math(EXPR _ln "${_ln} + 1")
    # A held mark counts only on a DMR voice burst's line, in a form the decoder prints: BS "VC1* (held)" (the
    # bootstrap's burst A) or "VCn (held)", MS "VC* (held)" (or "(held, frames 2-3)", "(held, frame 3)") or "VCn
    # (held)" for B to F. Any other is a failure, and no burst.
    set(_held_line 0)
    set(_bad_held 0)
    if(_line MATCHES "Sync:.*\\| VC.*\\(held")
        if(
            _line
                MATCHES
                "Sync: [+-]DMR .*<SLOT[12]>.*\\| VC(1\\*|[1-6]) \\(held\\)$"
            OR _line
                MATCHES
                "Sync: [+-]${_ms_head}\\| VC\\* \\(held(, frames 2-3|, frame 3)?\\) $"
            OR _line MATCHES "Sync: [+-]${_ms_head}\\| VC[2-6] \\(held\\)$"
        )
            set(_held_line 1)
            if("${_first_held_ln}" STREQUAL "")
                set(_first_held_ln ${_ln})
            endif()
            # one reader prints a run's held lines: BS (slot lights) or MS, not both
            set(_form bs)
            if(_line MATCHES "DMR MS/DM MODE/MONO")
                set(_form ms)
            endif()
            if(DEFINED HELD_FORM AND NOT _form STREQUAL HELD_FORM)
                list(
                    APPEND _parse_failures
                    "${CASE}: ${_form} held line, HELD_FORM ${HELD_FORM} (stderr line ${_ln}): ${_line}"
                )
            endif()
            if("${_held_form}" STREQUAL "")
                set(_held_form ${_form})
            elseif(NOT _form STREQUAL _held_form)
                list(
                    APPEND _parse_failures
                    "${CASE}: ${_form} held line among ${_held_form} ones (stderr line ${_ln}): ${_line}"
                )
            endif()
        else()
            set(_bad_held 1)
            list(
                APPEND _parse_failures
                "${CASE}: unrecognised held mark (stderr line ${_ln}): ${_line}"
            )
        endif()
    endif()
    # strictly before the first held burst's line
    if(
        DEFINED BEFORE_HELD_REGEX
        AND "${_first_held_ln}" STREQUAL ""
        AND _line MATCHES "${BEFORE_HELD_REGEX}"
    )
        set(_before_held_seen 1)
    endif()
    if(_bad_held)
        # no burst: its frames are outside any
        _dmr_synth_flush()
        set(_ms_vc "")
        set(_ms_first 0)
    elseif(_held_line AND _line MATCHES "<SLOT([12])>.*\\| VC([1-6])")
        _dmr_synth_flush()
        set(_ms_vc "")
        set(_ms_first 0)
        set(_cur_slot ${CMAKE_MATCH_1})
        set(_cur_vc ${CMAKE_MATCH_2})
        set(_cur_held 1)
    elseif(_line MATCHES "<SLOT([12])>.*\\| VC([1-6])")
        _dmr_synth_flush()
        set(_ms_vc "")
        set(_ms_first 0)
        set(_cur_slot ${CMAKE_MATCH_1})
        set(_cur_vc ${CMAKE_MATCH_2})
    elseif(_held_line AND _line MATCHES "\\| VC\\* \\(held(, frames? ([23]))?")
        # burst A held: its frames, then the superframe's first decoded burst, which anchors on content as an
        # unmarked burst A's does
        _dmr_synth_flush()
        set(_cur_slot 1)
        set(_cur_vc 1)
        set(_ms_vc 2)
        set(_ms_first 1)
        set(_cur_held 1)
        if(NOT "${CMAKE_MATCH_2}" STREQUAL "")
            math(EXPR _cur_first "${CMAKE_MATCH_2} - 1")
        endif()
    elseif(_held_line AND _line MATCHES "\\| VC([2-6]) \\(held\\)")
        _dmr_synth_flush()
        set(_cur_slot 1)
        set(_cur_vc ${CMAKE_MATCH_1})
        math(EXPR _ms_vc "${CMAKE_MATCH_1} + 1")
        set(_cur_held 1)
    elseif(_line MATCHES "${_ms_head}\\| VC\\*")
        _dmr_synth_flush()
        set(_cur_slot 1)
        set(_cur_vc 1)
        set(_ms_vc 2)
        set(_ms_first 1)
    elseif(_line MATCHES "^ *AMBE ([0-9A-F]+) err")
        set(_frame_hx ${CMAKE_MATCH_1})
        if(NOT _cur_held)
            set(_last_ambe_ln ${_ln})
        elseif(
            NOT _line MATCHES "^ AMBE [0-9A-F]+ err = <[0-9A-F]+> <[0-9A-F]+> *$"
        )
            list(
                APPEND _parse_failures
                "${CASE}: held AMBE line not one whole record (stderr line ${_ln}): ${_line}"
            )
        endif()
        if("${_cur_slot}" STREQUAL "")
            math(EXPR _unplaced "${_unplaced} + 1")
            if(_unplaced LESS_EQUAL 8)
                list(
                    APPEND _parse_failures
                    "${CASE}: AMBE frame outside any burst (stderr line ${_ln})"
                )
            endif()
        else()
            list(APPEND _pending ${_frame_hx})
            list(APPEND _pending_lines ${_ln})
            list(LENGTH _pending _np)
            math(EXPR _need "3 - ${_cur_first}")
            # A BS burst's frames run to the next line that ends a burst; an MS superframe's decoded bursts print no
            # line of their own, so its bursts advance by count.
            if(_np EQUAL _need AND NOT "${_ms_vc}" STREQUAL "")
                if(_ms_first AND NOT _cur_held)
                    _dmr_synth_ms_anchor()
                endif()
                _dmr_synth_flush()
                if(NOT "${_ms_vc}" STREQUAL "" AND _ms_vc LESS_EQUAL 6)
                    set(_cur_slot 1)
                    set(_cur_vc ${_ms_vc})
                    math(EXPR _ms_vc "${_ms_vc} + 1")
                endif()
            endif()
        endif()
    elseif(_line MATCHES "Frame Sync Err")
        _dmr_synth_flush()
        if(_line MATCHES "<SLOT1>")
            math(EXPR _skipped_1 "${_skipped_1} + 1")
        else()
            math(EXPR _skipped_2 "${_skipped_2} + 1")
        endif()
    elseif(_line MATCHES "CACH/EMB ERR|CACH/SYNC ERR")
        _dmr_synth_flush()
        set(_dropped_1 1)
        set(_dropped_2 1)
        list(APPEND _dropout_lns ${_ln})
    elseif(_line MATCHES "Sync:")
        _dmr_synth_flush()
        set(_ms_vc "")
        set(_ms_first 0)
    endif()
endforeach()
_dmr_synth_flush()

# ---------------------------------------------------------------- evaluation
set(_failures ${_parse_failures})
set(_summary)
set(_nbad 0)
foreach(_entry IN LISTS _decoded)
    string(REPLACE "|" ";" _f "${_entry}")
    list(GET _f 0 _s)
    list(GET _f 1 _sf)
    list(GET _f 2 _vc)
    list(GET _f 3 _fr)
    list(GET _f 4 _hx)
    list(GET _f 5 _l)
    set(_key ${_s}_${_sf}_${_vc}_${_fr})
    if(DEFINED _D_${_key})
        list(
            APPEND _failures
            "${CASE}: slot ${_s} superframe ${_sf} vc ${_vc} frame ${_fr} decoded twice (stderr line ${_l})"
        )
    endif()
    set(_D_${_key} 1)
    set(_exp_hx "<none: outside the call>")
    if(DEFINED _${_V}_${_key})
        set(_exp_hx "${_${_V}_${_key}}")
    endif()
    set(_check 0)
    if(MATCH STREQUAL "all" OR MATCH STREQUAL "transmitted")
        set(_check 1)
    elseif(MATCH STREQUAL "after_fault")
        math(EXPR _burst "${_sf} * 6 + ${_vc} - 1")
        if(_s EQUAL _fault_slot AND _burst GREATER _fault_burst)
            set(_check 1)
        elseif(NOT _s EQUAL _fault_slot AND _burst GREATER_EQUAL _fault_burst)
            set(_check 1)
        endif()
    endif()
    if(_check AND NOT "${_exp_hx}" STREQUAL "${_hx}")
        math(EXPR _nbad "${_nbad} + 1")
        if(_nbad LESS_EQUAL 24)
            list(
                APPEND _failures
                "${CASE}: wrong plaintext: slot ${_s} superframe ${_sf} vc ${_vc} frame ${_fr}: expected ${_exp_hx}, got ${_hx} (stderr line ${_l})"
            )
        endif()
    endif()
endforeach()
if(_nbad GREATER 24)
    math(EXPR _more "${_nbad} - 24")
    list(APPEND _failures "${CASE}: ... and ${_more} more wrong frames")
endif()

# Held bursts, in the order printed: slot:superframe:vc, and :F when the burst's mark says only frames from F (2 or 3)
# on were read back. Each is the transmitted burst on the slot and VC its line names whose frames, from the first its
# mark names, are the ones printed: the first such superframe no earlier held burst took and no decoded frame was
# placed in, else the first such at all (and then a decoded frame in it fails); "?" for none (noise, such as a burst
# held before the polarity was proven). Each must print exactly the frames its mark names.
set(_held_bursts)
foreach(_g IN LISTS _held_groups)
    string(REPLACE "|" ";" _f "${_g}")
    list(GET _f 0 _s)
    list(GET _f 1 _vc)
    list(GET _f 2 _first)
    list(GET _f 3 _n)
    list(GET _f 4 _hxs)
    string(REPLACE "," ";" _hxl "${_hxs}")
    set(_free "?")
    set(_any "?")
    set(_sf 0)
    while(_sf LESS _nsf AND "${_free}" STREQUAL "?" AND _n GREATER 0)
        set(_all 1)
        set(_i ${_first})
        foreach(_hx IN LISTS _hxl)
            if(NOT "${_T_${_s}_${_sf}_${_vc}_${_i}}" STREQUAL "${_hx}")
                set(_all 0)
            endif()
            math(EXPR _i "${_i} + 1")
        endforeach()
        if(_all AND NOT DEFINED _HB_${_s}_${_sf}_${_vc})
            if("${_any}" STREQUAL "?")
                set(_any ${_sf})
            endif()
            if(
                NOT DEFINED _D_${_s}_${_sf}_${_vc}_0
                AND NOT DEFINED _D_${_s}_${_sf}_${_vc}_1
                AND NOT DEFINED _D_${_s}_${_sf}_${_vc}_2
            )
                set(_free ${_sf})
            endif()
        endif()
        math(EXPR _sf "${_sf} + 1")
    endwhile()
    set(_sf ${_free})
    if("${_sf}" STREQUAL "?")
        set(_sf ${_any})
    endif()
    if(NOT "${_sf}" STREQUAL "?")
        set(_HB_${_s}_${_sf}_${_vc} 1)
        foreach(_fr RANGE 0 2)
            if(DEFINED _D_${_s}_${_sf}_${_vc}_${_fr})
                list(
                    APPEND _failures
                    "${CASE}: slot ${_s} superframe ${_sf} vc ${_vc} frame ${_fr}: decoded in a burst printed held"
                )
            endif()
        endforeach()
    endif()
    set(_b "${_s}:${_sf}:${_vc}")
    if(_first GREATER 0)
        math(EXPR _first1 "${_first} + 1")
        string(APPEND _b ":${_first1}")
    endif()
    list(APPEND _held_bursts "${_b}")
    math(EXPR _want "3 - ${_first}")
    if(NOT _n EQUAL _want)
        list(
            APPEND _failures
            "${CASE}: held burst ${_b} printed ${_n} frames, its mark names ${_want}"
        )
    endif()
    if(DEFINED HELD AND "${_sf}" STREQUAL "?")
        list(
            APPEND _failures
            "${CASE}: held burst on slot ${_s} vc ${_vc} matches no transmitted burst"
        )
    endif()
endforeach()
string(REPLACE ";" " " _held_text "${_held_bursts}")
list(APPEND _summary "${CASE}: held bursts: ${_held_text}")
if(DEFINED HELD)
    string(STRIP "${HELD}" _held_want)
    if(NOT "${_held_text}" STREQUAL "${_held_want}")
        list(
            APPEND _failures
            "${CASE}: held bursts '${_held_text}', expected '${_held_want}'"
        )
    endif()
endif()
if(DEFINED BEFORE_HELD_REGEX)
    if("${_first_held_ln}" STREQUAL "")
        list(
            APPEND _failures
            "${CASE}: BEFORE_HELD_REGEX given, but no burst was printed held"
        )
    elseif(NOT _before_held_seen)
        list(
            APPEND _failures
            "${CASE}: no line before the first held burst (stderr line ${_first_held_ln}) matches /${BEFORE_HELD_REGEX}/"
        )
    endif()
endif()

foreach(_s IN LISTS _voice_slots)
    set(_ndec 0)
    set(_nok 0)
    set(_sf 0)
    set(_rows)
    while(_sf LESS _nsf)
        set(_n 0)
        set(_k 0)
        foreach(_vc RANGE 1 6)
            foreach(_fr RANGE 0 2)
                set(_key ${_s}_${_sf}_${_vc}_${_fr})
                if(DEFINED _D_${_key})
                    math(EXPR _n "${_n} + 1")
                endif()
            endforeach()
        endforeach()
        if(NOT _n EQUAL 18)
            list(APPEND _rows "sf${_sf}:${_n}/18")
        endif()
        math(EXPR _ndec "${_ndec} + ${_n}")
        math(EXPR _sf "${_sf} + 1")
    endwhile()
    string(REPLACE ";" " " _rows "${_rows}")
    list(
        APPEND _summary
        "${CASE}: slot ${_s}: expected ${_nexp_per_slot} frames, decoded ${_ndec}; superframes not fully decoded: ${_rows}"
    )
    if(DEFINED MAX_MISSING)
        math(EXPR _need "${_nexp_per_slot} - ${MAX_MISSING}")
        if(_ndec LESS _need)
            list(
                APPEND _failures
                "${CASE}: slot ${_s}: decoded ${_ndec} of ${_nexp_per_slot} frames, need at least ${_need}"
            )
        endif()
    endif()
    if(DEFINED MIN_PERCENT)
        math(EXPR _need "(${_nexp_per_slot} * ${MIN_PERCENT} + 99) / 100")
        if(_ndec LESS _need)
            list(
                APPEND _failures
                "${CASE}: slot ${_s}: decoded ${_ndec} of ${_nexp_per_slot} frames, need at least ${_need} (${MIN_PERCENT}%)"
            )
        endif()
    endif()
endforeach()

# Frames from @first_pos (slot frame index) to the end of the call that were not decoded.
function(_dmr_synth_missing slot first_pos out_var)
    set(_missing)
    math(EXPR _end "${_nsf} * 18")
    set(_p ${first_pos})
    while(_p LESS _end)
        math(EXPR _sf "${_p} / 18")
        math(EXPR _vc "(${_p} % 18) / 3 + 1")
        math(EXPR _fr "${_p} % 3")
        if(NOT DEFINED _D_${slot}_${_sf}_${_vc}_${_fr})
            list(APPEND _missing "sf${_sf}/vc${_vc}/f${_fr}")
        endif()
        math(EXPR _p "${_p} + 1")
    endwhile()
    set(${out_var} "${_missing}" PARENT_SCOPE)
endfunction()

if(DEFINED RECOVER)
    if(RECOVER STREQUAL "next_superframe")
        math(EXPR _next_sf "${_fault_sf} + 1")
        math(EXPR _p "${_next_sf} * 18")
        math(EXPR _p_end "${_p} + 18")
        set(_first "")
        while(_p LESS _p_end AND "${_first}" STREQUAL "")
            math(EXPR _vc "(${_p} % 18) / 3 + 1")
            math(EXPR _fr "${_p} % 3")
            if(DEFINED _D_${_fault_slot}_${_next_sf}_${_vc}_${_fr})
                set(_first ${_p})
            endif()
            math(EXPR _p "${_p} + 1")
        endwhile()
        if("${_first}" STREQUAL "")
            list(
                APPEND _failures
                "${CASE}: slot ${_fault_slot}: no frame of superframe ${_next_sf} (the one after the fault) was decoded"
            )
        else()
            _dmr_synth_missing(${_fault_slot} ${_first} _miss)
            list(LENGTH _miss _nmiss)
            if(_nmiss GREATER 0)
                list(SUBLIST _miss 0 12 _shown)
                string(REPLACE ";" " " _shown "${_shown}")
                list(
                    APPEND _failures
                    "${CASE}: slot ${_fault_slot}: ${_nmiss} frames missing after recovery in superframe ${_next_sf}: ${_shown}"
                )
            endif()
        endif()
    elseif(RECOVER STREQUAL "immediate")
        foreach(_s IN LISTS _voice_slots)
            if(_s EQUAL _fault_slot)
                math(EXPR _first "(${_fault_burst} + 1) * 3")
            else()
                math(EXPR _first "${_fault_burst} * 3")
            endif()
            _dmr_synth_missing(${_s} ${_first} _miss)
            list(LENGTH _miss _nmiss)
            if(_nmiss GREATER 0)
                list(SUBLIST _miss 0 12 _shown)
                string(REPLACE ";" " " _shown "${_shown}")
                list(
                    APPEND _failures
                    "${CASE}: slot ${_s}: ${_nmiss} frames missing (muted or lost) after the ${_fault_mode} fault at slot ${_fault_slot} superframe ${_fault_sf} vc ${_fault_vc}: ${_shown}"
                )
            endif()
        endforeach()
    else()
        message(FATAL_ERROR "${CASE}: unknown RECOVER '${RECOVER}'")
    endif()
endif()

if(DEFINED MAX_CORRECTIONS)
    set(_corr 0)
    if(NOT "${_flog}" STREQUAL "" AND EXISTS "${_flog}")
        file(READ "${_flog}" _flog_text)
        _dmr_synth_to_lines("${_flog_text}" _flog_lines)
        foreach(_line IN LISTS _flog_lines)
            if(
                _line
                    MATCHES
                    "FRAME AMBE slot=[12] data=[0-9A-F]+ err=<([0-9A-F]+)> <([0-9A-F]+)>"
            )
                math(EXPR _corr "${_corr} + 0x${CMAKE_MATCH_2}")
            endif()
        endforeach()
    endif()
    list(APPEND _summary "${CASE}: AMBE corrections (both slots): ${_corr}")
    if(_corr GREATER_EQUAL MAX_CORRECTIONS)
        list(
            APPEND _failures
            "${CASE}: ${_corr} AMBE corrections, bound ${MAX_CORRECTIONS}"
        )
    endif()
endif()

if(NO_DROPOUT)
    set(_early)
    foreach(_d IN LISTS _dropout_lns)
        if(_d LESS _last_ambe_ln)
            list(APPEND _early ${_d})
        endif()
    endforeach()
    list(LENGTH _early _nearly)
    if(_nearly GREATER 0)
        string(REPLACE ";" " " _early "${_early}")
        list(
            APPEND _failures
            "${CASE}: ${_nearly} BS loop drop-outs (CACH/EMB or CACH/SYNC ERR) before the end of the call, at stderr lines ${_early}"
        )
    endif()
endif()

if(DEFINED REQUIRE_REGEX AND NOT "${_err_text}" MATCHES "${REQUIRE_REGEX}")
    list(
        APPEND _failures
        "${CASE}: decoder output does not match '${REQUIRE_REGEX}'"
    )
endif()

if(DEFINED FORBID_REGEX)
    if("${_err_text}" MATCHES "${FORBID_REGEX}")
        list(
            APPEND _failures
            "${CASE}: decoder stderr matches '${FORBID_REGEX}'"
        )
    endif()
    if("${_out_text}" MATCHES "${FORBID_REGEX}")
        list(
            APPEND _failures
            "${CASE}: decoder stdout matches '${FORBID_REGEX}'"
        )
    endif()
endif()

foreach(_l IN LISTS _summary)
    message(STATUS "${_l}")
endforeach()
if(_failures)
    string(REPLACE ";" "\n" _msg "${_failures}")
    if(DEFINED DEC_STDERR)
        message(FATAL_ERROR "${_msg}\n(decoder output: ${DEC_STDERR})")
    endif()
    message(FATAL_ERROR "${_msg}\n(decoder output in ${WORK_DIR})")
endif()
message(STATUS "${CASE}: passed")
