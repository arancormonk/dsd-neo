# SPDX-License-Identifier: GPL-3.0-or-later
#
# DMR_SYNTH_CHECK_PARSER (discussion #958): dmr_synth_check.cmake's reading of
# held bursts, on decoder text written here rather than decoded, for one
# superframe on slot 1 whose transmitted frames (the ciphertext) differ from
# their plaintext.
#
# A held burst is matched by content to the transmitted burst it is, and the
# decoded bursts are placed as without held ones.
#
# MS: burst A read back only in part and held, its line marked
# "(held, frame 3)" with one frame after it, then burst B's frames decoded at
# once (B has no line of its own in MS), then C to F. The held frame matches
# A's third and the frames after it are placed at B; HELD must name the part
# ("1:0:1:3"): the same text against HELD "1:0:1" fails, and so does text
# whose mark claims all three frames, a mark the decoder does not print, or a
# numbered burst A.
#
# BS: VC1* and VC2 held with their transmitted frames, then VC3 to VC6
# decoded. The checker fails a held group printed twice, a held line with no
# frames, a fourth frame in one burst, decoded frames in a burst printed held
# (after it or before it), a held mark the decoder never prints, and the PI
# line on or after the first held burst's line; "(held" in a startup path is
# no held burst, and two superframes with the same frames decode as two.
#
# Required -D inputs: CHECK_SCRIPT (dmr_synth_check.cmake), WORK_DIR.
foreach(_var CHECK_SCRIPT WORK_DIR)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "dmr_synth_check_parser: missing -D${_var}")
    endif()
endforeach()

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

# One superframe on slot 1: plaintext Avf00000000000, transmitted Cvf00000000000.
set(_exp
    "# dmr_synth expectation v1\n# alg 21\n# superframes 1\n# voice_slot 1\n"
)
foreach(_vc RANGE 1 6)
    foreach(_f RANGE 0 2)
        string(
            APPEND _exp
            "1 0 ${_vc} ${_f} A${_vc}${_f}00000000000 C${_vc}${_f}00000000000\n"
        )
    endforeach()
endforeach()
file(WRITE "${WORK_DIR}/expected.txt" "${_exp}")

# The AMBE lines of burst @p vc's frames @p first to 2, as @p kind (A plaintext, C transmitted).
function(ambe_lines out_var kind vc first)
    set(_t "")
    foreach(_f RANGE ${first} 2)
        string(APPEND _t " AMBE ${kind}${vc}${_f}00000000000 err = [0] [0] \n")
    endforeach()
    set(${out_var} "${_t}" PARENT_SCOPE)
endfunction()

function(bs_header out_var vc mark)
    set(${out_var}
        "00:00:00 Sync: +DMR  [SLOT1]  slot2  | Color Code=01 | VC${vc} ${mark}\n"
        PARENT_SCOPE
    )
endfunction()

# The decoded bursts C to F of a BS superframe, their frames as @p kind.
function(bs_decoded out_var kind)
    set(_t "")
    foreach(_vc RANGE 3 6)
        bs_header(_h ${_vc} "")
        ambe_lines(_a ${kind} ${_vc} 0)
        string(APPEND _t "${_h}${_a}")
    endforeach()
    set(${out_var} "${_t}" PARENT_SCOPE)
endfunction()

# MS text: burst A held under @p mark with its frames from @p first on, then B to F decoded.
function(write_ms name mark first)
    set(_t
        "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC* ${mark}\n"
    )
    ambe_lines(_a C 1 ${first})
    string(APPEND _t "${_a}")
    foreach(_vc RANGE 2 6)
        ambe_lines(_a A ${_vc} 0)
        string(APPEND _t "${_a}")
    endforeach()
    file(WRITE "${WORK_DIR}/${name}" "${_t}")
endfunction()

# Runs the checker on @p name under HELD @p held and MATCH @p match, with any further -D arguments after them; the
# checker's output is left in _last_out, its errors in _last_err.
function(run_check name held match expect_pass)
    set(_expectation "${WORK_DIR}/expected.txt")
    if(name MATCHES "^twice_sf")
        set(_expectation "${WORK_DIR}/expected2.txt")
    elseif(name MATCHES "^ms_tie_c")
        set(_expectation "${WORK_DIR}/expected4.txt")
    elseif(name MATCHES "^ms_tie")
        set(_expectation "${WORK_DIR}/expected3.txt")
    endif()
    execute_process(
        COMMAND
            "${CMAKE_COMMAND}" "-DCASE=${name}"
            "-DDEC_STDERR=${WORK_DIR}/${name}" "-DEXPECTATION=${_expectation}"
            "-DHELD=${held}" "-DMATCH=${match}" -DMAX_MISSING=6 ${ARGN} -P
            "${CHECK_SCRIPT}"
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
    )
    if(expect_pass AND NOT _rc EQUAL 0)
        message(FATAL_ERROR "${name}: the checker failed:\n${_out}\n${_err}")
    endif()
    if(NOT expect_pass AND _rc EQUAL 0)
        message(
            FATAL_ERROR
            "${name}: the checker passed a misread held group:\n${_out}"
        )
    endif()
    if(expect_pass AND NOT _out MATCHES "held bursts: ${held}\n")
        message(FATAL_ERROR "${name}: held bursts not '${held}':\n${_out}")
    endif()
    set(_last_out "${_out}" PARENT_SCOPE)
    set(_last_err "${_err}" PARENT_SCOPE)
endfunction()

# MS
write_ms(ms_partial.stderr "(held, frame 3) " 2)
run_check(ms_partial.stderr "1:0:1:3" all TRUE)
run_check(ms_partial.stderr "1:0:1" all FALSE)
write_ms(ms_misread.stderr "(held) " 2)
run_check(ms_misread.stderr "1:0:1:3" all FALSE)
write_ms(ms_whole.stderr "(held) " 0)
run_check(ms_whole.stderr "1:0:1" all TRUE)

# BS
bs_header(_h1 "1*" "(held)")
bs_header(_d1 1 "")
bs_header(_d1_early "1*" "")
ambe_lines(_a1 C 1 0)
bs_header(_h2 2 "(held)")
ambe_lines(_a2 C 2 0)
bs_decoded(_rest A)
bs_decoded(_rest_sent C)
file(WRITE "${WORK_DIR}/bs.stderr" "${_h1}${_a1}${_h2}${_a2}${_rest}")
run_check(bs.stderr "1:0:1 1:0:2" all TRUE)
if(NOT _last_out MATCHES "decoded 12\n")
    message(FATAL_ERROR "bs.stderr: not 12 frames decoded:\n${_last_out}")
endif()
# The PI line must come on a line of its own before the first held burst's.
set(_pi
    "00:00:00  Slot 1 DMR PI H- ALG ID: 21; KEY ID: 01; MI(32): 12345678;\n"
)
set(_pi_re
    "-DBEFORE_HELD_REGEX=Slot 1 DMR PI H- ALG ID: 21, KEY ID: 01, MI.32.: 12345678,"
)
file(WRITE "${WORK_DIR}/bs_pi.stderr" "${_pi}${_h1}${_a1}${_h2}${_a2}${_rest}")
run_check(bs_pi.stderr "1:0:1 1:0:2" all TRUE "${_pi_re}")
# The MI printed for the other slot is not the held frames' MI.
string(REPLACE "Slot 1" "Slot 2" _pi_slot2 "${_pi}")
file(
    WRITE "${WORK_DIR}/bs_pi_slot2.stderr"
    "${_pi_slot2}${_h1}${_a1}${_h2}${_a2}${_rest}"
)
run_check(bs_pi_slot2.stderr "1:0:1 1:0:2" all FALSE "${_pi_re}")
# A held line in the other mode's form (MS in a BS call).
file(
    WRITE "${WORK_DIR}/bs_ms_line.stderr"
    "${_h1}${_a1}00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC2 (held)\n${_a2}${_rest}"
)
run_check(bs_ms_line.stderr "1:0:1 1:0:2" all FALSE)
# Both held lines in MS form where the run must print BS ones.
string(
    REPLACE "+DMR  [SLOT1]  slot2  | Color Code=01 | VC1* (held)"
    "+DMR MS/DM MODE/MONO | Color Code=01 | VC* (held) "
    _ms_h1
    "${_h1}"
)
string(
    REPLACE "+DMR  [SLOT1]  slot2  | Color Code=01 | VC2 (held)"
    "+DMR MS/DM MODE/MONO | Color Code=01 | VC2 (held)"
    _ms_h2
    "${_h2}"
)
file(
    WRITE "${WORK_DIR}/bs_ms_form.stderr"
    "${_ms_h1}${_a1}${_ms_h2}${_a2}${_rest}"
)
run_check(bs_ms_form.stderr "1:0:1 1:0:2" all TRUE)
run_check(bs_ms_form.stderr "1:0:1 1:0:2" all FALSE -DHELD_FORM=bs)
file(WRITE "${WORK_DIR}/bs_form.stderr" "${_h1}${_a1}${_h2}${_a2}${_rest}")
run_check(bs_form.stderr "1:0:1 1:0:2" all TRUE -DHELD_FORM=bs)
# A held mark on a sync line with no polarity sign: no burst, not a decoded one.
string(
    REPLACE "+DMR  [SLOT1]  slot2  | Color Code=01 | VC3 "
    " DMR  [SLOT1]  slot2  | Color Code=01 | VC3 (held)"
    _rest_nosign
    "${_rest_sent}"
)
file(
    WRITE "${WORK_DIR}/bs_nosign.stderr"
    "${_h1}${_a1}${_h2}${_a2}${_rest_nosign}"
)
run_check(bs_nosign.stderr "1:0:1 1:0:2" transmitted FALSE)
# A held mark after two spaces: not a held line the decoder prints, and not a decoded burst.
string(REPLACE "| VC3 \n" "| VC3  (held)\n" _rest_two_spaces "${_rest_sent}")
file(
    WRITE "${WORK_DIR}/bs_two_spaces.stderr"
    "${_h1}${_a1}${_h2}${_a2}${_rest_two_spaces}"
)
run_check(bs_two_spaces.stderr "1:0:1 1:0:2" transmitted FALSE)
# Two AMBE records run together on one held line.
string(
    REPLACE " AMBE C1200000000000 err = [0] [0] \n"
    " AMBE C1200000000000 err = [0] [0]  AMBE C1200000000000 err = [0] [0] \n"
    _a1_joined
    "${_a1}"
)
file(
    WRITE "${WORK_DIR}/bs_joined.stderr"
    "${_h1}${_a1_joined}${_h2}${_a2}${_rest}"
)
run_check(bs_joined.stderr "1:0:1 1:0:2" all FALSE)
string(REPLACE "\n" "" _pi_tail "${_pi}")
set(_h1_pi "${_pi_tail} ${_h1}")
file(
    WRITE "${WORK_DIR}/bs_pi_joined.stderr"
    "${_h1_pi}${_a1}${_h2}${_a2}${_rest}"
)
run_check(bs_pi_joined.stderr "1:0:1 1:0:2" all FALSE "${_pi_re}")
file(
    WRITE "${WORK_DIR}/bs_pi_late.stderr"
    "${_h1}${_a1}${_h2}${_a2}${_pi}${_rest}"
)
run_check(bs_pi_late.stderr "1:0:1 1:0:2" all FALSE "${_pi_re}")
# Held mark forms the decoder never prints: a starred burst other than the BS bootstrap's VC1, and a numbered MS
# burst A.
string(REPLACE "VC2 (held)" "VC2* (held)" _h2_star "${_h2}")
file(WRITE "${WORK_DIR}/bs_star.stderr" "${_h1}${_a1}${_h2_star}${_a2}${_rest}")
run_check(bs_star.stderr "1:0:1 1:0:2" all FALSE)
# "(held" in a path the decoder prints at startup is no held burst.
file(
    WRITE "${WORK_DIR}/bs_path.stderr"
    "NOTICE: frame log /tmp/| VC1 (held-tests)/frames.log\n${_pi}${_h1}${_a1}${_h2}${_a2}${_rest}"
)
run_check(bs_path.stderr "1:0:1 1:0:2" all TRUE "${_pi_re}")
# Three wrong frames decoded as VC1 before the held VC1: not frames the call decoded.
ambe_lines(_bad B 1 0)
file(
    WRITE "${WORK_DIR}/bs_noise_on_held.stderr"
    "${_d1_early}${_bad}${_h1}${_a1}${_h2}${_a2}${_rest}"
)
run_check(bs_noise_on_held.stderr "1:0:1 1:0:2" none FALSE)
# Held marks the decoder never prints.
string(REPLACE "VC3 " "VC3 (held, frame 3)" _rest_bad_mark "${_rest_sent}")
file(
    WRITE "${WORK_DIR}/bs_bad_mark.stderr"
    "${_h1}${_a1}${_h2}${_a2}${_rest_bad_mark}"
)
run_check(bs_bad_mark.stderr "1:0:1 1:0:2" transmitted FALSE)
write_ms(ms_bad_mark.stderr "(held, frame 2) " 1)
run_check(ms_bad_mark.stderr "1:0:1:2" all FALSE)
file(READ "${WORK_DIR}/ms_whole.stderr" _ms_whole)
string(REPLACE "| VC* (held)" "| VC1 (held)" _ms_numbered "${_ms_whole}")
file(WRITE "${WORK_DIR}/ms_numbered_a.stderr" "${_ms_numbered}")
run_check(ms_numbered_a.stderr "1:0:1" all FALSE)
# Direct mode's slot after the colour code, held and decoded; a slot that does not exist, or one before the colour code,
# is on no line the decoder prints.
foreach(_label "| DM TS1 " "| DM TS2 " "| DM TS3 " "| DM TS1 | DM TS2 ")
    set(_valid FALSE)
    if(_label MATCHES "^\\| DM TS[12] $")
        set(_valid TRUE)
    endif()
    string(
        REPLACE "Color Code=01 "
        "Color Code=01 ${_label}"
        _ms_label
        "${_ms_whole}"
    )
    file(WRITE "${WORK_DIR}/ms_label.stderr" "${_ms_label}")
    run_check(ms_label.stderr "1:0:1" all ${_valid})
    string(REPLACE "VC* (held)" "VC*" _ms_label "${_ms_label}")
    file(WRITE "${WORK_DIR}/ms_label_decoded.stderr" "${_ms_label}")
    run_check(ms_label_decoded.stderr "" none ${_valid})
endforeach()
string(
    REPLACE "| Color Code=01 "
    "| DM TS1 | Color Code=01 "
    _ms_label
    "${_ms_whole}"
)
file(WRITE "${WORK_DIR}/ms_label_first.stderr" "${_ms_label}")
run_check(ms_label_first.stderr "1:0:1" all FALSE)
file(READ "${WORK_DIR}/ms_partial.stderr" _ms_part)
string(REPLACE "(held, frame 3)" "(held; frame 3)" _ms_semi "${_ms_part}")
file(WRITE "${WORK_DIR}/ms_semicolon.stderr" "${_ms_semi}")
run_check(ms_semicolon.stderr "1:0:1:3" all FALSE)
# C's frames decoded between held A and held B, then C again: one position decoded twice.
set(_dup "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC* (held) \n")
ambe_lines(_a C 1 0)
ambe_lines(_c3 A 3 0)
string(APPEND _dup "${_a}${_c3}")
ambe_lines(_a C 2 0)
string(
    APPEND _dup
    "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC2 (held)\n${_a}"
)
foreach(_vc RANGE 3 6)
    ambe_lines(_a A ${_vc} 0)
    string(APPEND _dup "${_a}")
endforeach()
file(WRITE "${WORK_DIR}/ms_decoded_twice.stderr" "${_dup}")
run_check(ms_decoded_twice.stderr "1:0:1 1:0:2" all FALSE)
# Two superframes with the same frames, decoded in order: each burst is its own.
set(_exp2
    "# dmr_synth expectation v1\n# alg 0\n# superframes 2\n# voice_slot 1\n"
)
set(_text2 "")
foreach(_sf RANGE 0 1)
    foreach(_vc RANGE 1 6)
        bs_header(_h ${_vc} "")
        ambe_lines(_a A ${_vc} 0)
        string(APPEND _text2 "${_h}${_a}")
        foreach(_f RANGE 0 2)
            string(
                APPEND _exp2
                "1 ${_sf} ${_vc} ${_f} A${_vc}${_f}00000000000 A${_vc}${_f}00000000000\n"
            )
        endforeach()
    endforeach()
endforeach()
file(WRITE "${WORK_DIR}/expected2.txt" "${_exp2}")
file(WRITE "${WORK_DIR}/twice_sf.stderr" "${_text2}")
run_check(twice_sf.stderr "" all TRUE)
if(NOT _last_out MATCHES "decoded 36\n")
    message(FATAL_ERROR "twice_sf.stderr: not 36 frames decoded:\n${_last_out}")
endif()
# The same, the second superframe's VC1 and VC2 held: the held bursts are the second superframe's, which no decoded
# frame took, though the first's frames are the same.
set(_text3 "")
foreach(_sf RANGE 0 1)
    foreach(_vc RANGE 1 6)
        set(_mark "")
        if(_sf EQUAL 1 AND _vc LESS 3)
            set(_mark "(held)")
        endif()
        bs_header(_h ${_vc} "${_mark}")
        ambe_lines(_a A ${_vc} 0)
        string(APPEND _text3 "${_h}${_a}")
    endforeach()
endforeach()
file(WRITE "${WORK_DIR}/twice_sf_held.stderr" "${_text3}")
run_check(twice_sf_held.stderr "1:1:1 1:1:2" all TRUE)
if(NOT _last_out MATCHES "decoded 30\n")
    message(
        FATAL_ERROR
        "twice_sf_held.stderr: not 30 frames decoded:\n${_last_out}"
    )
endif()
# MS: burst A held whole, and B's expected frames the same as A's: the burst after a held A is B on a tie.
set(_exp3
    "# dmr_synth expectation v1\n# alg 21\n# superframes 1\n# voice_slot 1\n"
)
foreach(_vc RANGE 1 6)
    set(_pvc ${_vc})
    if(_vc EQUAL 1)
        set(_pvc 2)
    endif()
    foreach(_f RANGE 0 2)
        string(
            APPEND _exp3
            "1 0 ${_vc} ${_f} A${_pvc}${_f}00000000000 C${_vc}${_f}00000000000\n"
        )
    endforeach()
endforeach()
file(WRITE "${WORK_DIR}/expected3.txt" "${_exp3}")
write_ms(ms_tie.stderr "(held) " 0)
run_check(ms_tie.stderr "1:0:1" all TRUE)
if(NOT _last_out MATCHES "decoded 15\n")
    message(FATAL_ERROR "ms_tie.stderr: not 15 frames decoded:\n${_last_out}")
endif()
# A, B and C held (an unlocked gate), and D's expected frames the same as A's: the burst after the held C is D.
set(_exp4
    "# dmr_synth expectation v1\n# alg 21\n# superframes 1\n# voice_slot 1\n"
)
foreach(_vc RANGE 1 6)
    set(_pvc ${_vc})
    if(_vc EQUAL 4)
        set(_pvc 1)
    endif()
    foreach(_f RANGE 0 2)
        string(
            APPEND _exp4
            "1 0 ${_vc} ${_f} A${_pvc}${_f}00000000000 C${_vc}${_f}00000000000\n"
        )
    endforeach()
endforeach()
file(WRITE "${WORK_DIR}/expected4.txt" "${_exp4}")
set(_tc "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC* (held) \n")
ambe_lines(_a C 1 0)
string(APPEND _tc "${_a}")
foreach(_vc RANGE 2 3)
    ambe_lines(_a C ${_vc} 0)
    string(
        APPEND _tc
        "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC${_vc} (held)\n${_a}"
    )
endforeach()
foreach(_vc RANGE 4 6)
    set(_pvc ${_vc})
    if(_vc EQUAL 4)
        set(_pvc 1)
    endif()
    ambe_lines(_a A ${_pvc} 0)
    string(APPEND _tc "${_a}")
endforeach()
file(WRITE "${WORK_DIR}/ms_tie_c.stderr" "${_tc}")
run_check(ms_tie_c.stderr "1:0:1 1:0:2 1:0:3" all TRUE -DMAX_MISSING=9)
if(NOT _last_out MATCHES "decoded 9\n")
    message(FATAL_ERROR "ms_tie_c.stderr: not 9 frames decoded:\n${_last_out}")
endif()
file(
    WRITE "${WORK_DIR}/bs_twice.stderr"
    "${_h1}${_a1}${_h1}${_a1}${_h2}${_a2}${_rest}"
)
run_check(bs_twice.stderr "1:0:1 1:0:2" all FALSE)
file(
    WRITE "${WORK_DIR}/bs_empty.stderr"
    "${_h1}${_a1}${_h2}${_h2}${_a2}${_rest}"
)
run_check(bs_empty.stderr "1:0:1 1:0:2" all FALSE)
file(
    WRITE "${WORK_DIR}/bs_fourth.stderr"
    "${_h1}${_a1} AMBE C1200000000000 err = [0] [0] \n${_h2}${_a2}${_rest}"
)
run_check(bs_fourth.stderr "1:0:1 1:0:2" all FALSE)
# Without the key, decoded frames are the transmitted bits: the decoded copy of
# VC1 matches the held one's position by content, which it must not take.
file(
    WRITE "${WORK_DIR}/bs_overlap.stderr"
    "${_h1}${_a1}${_d1}${_a1}${_h2}${_a2}${_rest_sent}"
)
run_check(bs_overlap.stderr "1:0:1 1:0:2" transmitted FALSE)
file(WRITE "${WORK_DIR}/bs_sent.stderr" "${_h1}${_a1}${_h2}${_a2}${_rest_sent}")
run_check(bs_sent.stderr "1:0:1 1:0:2" transmitted TRUE)
# FORBID_REGEX reads both decoder streams: the same clean stderr fails with a
# forbidden line on stdout alone, and passes with a clean stdout.
file(WRITE "${WORK_DIR}/clean.stdout" "")
file(WRITE "${WORK_DIR}/leak.stdout" " SLOT 1 TGT=100 SRC=1001 (OTA)\n")
run_check(bs_sent.stderr "1:0:1 1:0:2" transmitted TRUE "-DFORBID_REGEX=[(]OTA[)]"
    "-DDEC_STDOUT=${WORK_DIR}/clean.stdout"
)
run_check(bs_sent.stderr "1:0:1 1:0:2" transmitted FALSE "-DFORBID_REGEX=[(]OTA[)]"
    "-DDEC_STDOUT=${WORK_DIR}/leak.stdout"
)
if(NOT _last_err MATCHES "decoder stdout matches")
    message(
        FATAL_ERROR
        "bs_sent.stderr: a stdout leak not named:\n${_last_err}"
    )
endif()
message(STATUS "DMR_SYNTH_CHECK_PARSER: passed")
