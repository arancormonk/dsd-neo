// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Focused checks for D-STAR voice/header processing loop boundaries.
 */

#include "../../test_support/scan_activity_capture.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dstar_confirm.h"
#include "dstar_sd_state.h"

/* Trunk scan activity reports (issue #890), recorded. */
DSD_TEST_SCAN_ACTIVITY_DEFINE_HOOK()

#include <assert.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/protocol/dstar/dstar.h>
#include <dsd-neo/protocol/dstar/dstar_const.h>
#include <dsd-neo/protocol/dstar/dstar_header.h>
#include <dsd-neo/protocol/dstar/dstar_header_utils.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    DSTAR_VOICE_FRAMES = 21,
    DSTAR_VOICE_DIBITS_PER_FRAME = 72,
    DSTAR_SLOW_DATA_FRAMES = 20,
    DSTAR_SLOW_DATA_DIBITS_PER_FRAME = 24,
    DSTAR_FRAME_DIBITS = DSTAR_VOICE_DIBITS_PER_FRAME + DSTAR_SLOW_DATA_DIBITS_PER_FRAME,
    DSTAR_EXPECTED_VOICE_DIBITS = DSTAR_VOICE_FRAMES * DSTAR_VOICE_DIBITS_PER_FRAME,
    DSTAR_EXPECTED_SLOW_DIBITS = DSTAR_SLOW_DATA_FRAMES * DSTAR_SLOW_DATA_DIBITS_PER_FRAME,
    /* The superframe's symbols up to the data frame after its last voice frame (the next resynchronization word). */
    DSTAR_SUPERFRAME_DIBITS = DSTAR_EXPECTED_VOICE_DIBITS + DSTAR_EXPECTED_SLOW_DIBITS,
    /* What an RF header takes before voice frame 0. */
    DSTAR_HEADER_DIBITS = 660,
    /* Behind an RF header: voice frame 0, then the word, then the superframe. */
    DSTAR_HEADER_VOICE_FRAMES = DSTAR_VOICE_FRAMES + 1,
    /* The default stream's bits alternate from 0 (dibit pos & 3, the superframe's data frame on an even position), the
       end pattern's from 1: every bit there is wrong for the pattern, which may have three wrong (issue #1124), so the
       decoder reads four symbols and hands them back to the hunt. */
    DSTAR_DEFAULT_RESYNC_PROBE = 4,
    /* With the symbols it read of the data frame, the decoder hands back the 23 before it (issue #1124), so a word
       that arrives a few symbols early is in the hunt's window where it ends. Not on a symbol capture, and not once it
       read through the data frame. */
    DSTAR_SLOT_LEAD = 23,
    STREAM_SCRIPT_MAX = 8192,
};

/* JARL STD 6.0 section 4.1.2: the resynchronization word, and the end pattern's two 24-bit halves (0xAAAAAAAA135E). */
#define RESYNC_WORD   0xAAB468U
#define END_FIRST_24  0xAAAAAAU
#define END_SECOND_24 0xAA135EU

/* Both readers share one symbol stream, so the position of each read shows its order. A read at position `pos`
 * returns dibit `pos & 3`, and the soft reader also hands out the symbol (pos + 1) / 4, from which the reliability
 * stub below recovers `pos` and reports expected_reliability(pos). */
static int stream_pos;
/* What the stream holds at a position, when a test scripted it (a bit, 0 or 1); -1: the default, dibit pos & 3. */
static int8_t stream_script[STREAM_SCRIPT_MAX];
static int dibit_calls;
static int soft_symbol_calls;
static int mbe_frame_calls;
static int voice_play_calls;
static int slow_data_calls;
/* 1: the stubbed slow data holds a header rebroadcast whose CRC passed, strong evidence, as dstar_slow_data.c notes it. */
static int slow_data_proves;
static int ui_calls;
/* Publishing now follows the installed telemetry hooks, not the frontend kind. */
static int telemetry_active;
static int watchdog_history_calls;
static int watchdog_current_calls;
static int header_decode_soft_calls;
/* What the stubbed header CRC reports; processDSTAR_HD() must hand it straight back. */
static int header_decode_soft_result = 1;
static uint8_t captured_slow_data[DSTAR_EXPECTED_SLOW_DIBITS];
static dsd_vocoder_soft_bit captured_ambe_frames[DSTAR_HEADER_VOICE_FRAMES][4][24];
static float captured_soft_symbols[DSD_DSTAR_HEADER_CODED_BITS];
/* The stream position whose read adopts a retune its capture recorded, where the carrier boundary moves the carrier
   count (dsd_engine_carrier_boundary(), issue #575); -1 for none. */
static int boundary_at = -1;
/* The stream position whose read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the
   interruption there and stands erasures in for that symbol and every one after it; -1 for none. */
static int interrupt_at = -1;
/* What the decoder handed back to the hunt (dsd_frame_sync_hand_back_symbols(), or with a word expected or as a
   word), and where the stream then stood. */
static int hand_back_calls;
static int handed_back;
static int hand_back_pos;
/* The resynchronization word the decoder said to expect with them (dsd_frame_sync_hand_back_dstar_slot(), issue
   #1124): how often, how many symbols on it ends, its polarity and whether a missed one may be coasted. */
static int expect_calls;
static int expect_ends_in;
static int expect_inverted;
static int expect_coast;
/* The symbols handed back as a whole sync word (dsd_frame_sync_hand_back_word()). */
static int word_back_calls;
/* What the hunt reads at a position when it differs from the decoder's bit (a symbol on the far side of the slicer's
   centre): '1' or '3'; 0: the decoder's bit under positive polarity (a 1 is '3'). */
static char hunt_script[STREAM_SCRIPT_MAX];
/* The stream position whose read finds the stream skipped with no carrier boundary and no interruption (a TCP input
   reconnected, a replay loop restarted): the symbol clock's epoch moves there; -1 for none. */
static int stream_break_at = -1;
/* The stream position from which the reads commit no symbol (the input ended: the reader returns with the symbol
   clock where it was, and no interruption); -1 for none. */
static int uncommitted_from = -1;
/* The stream position whose read finds a file or TCP input ended, with a fallback input to switch to: from there the
   reader commits zeros until the frame ends and dsd_state::input_fallback_pending stands; -1 for none. */
static int fallback_from = -1;
/* The stream position whose read finds a symbol file ended: the reader commits the erasure it stands in and asks the
   run to stop (the exit flag); -1 for none. */
static int exit_from = -1;
volatile uint8_t exitflag = 0;
/* What a scan quiet check heard through the content-evidence hook: how many notes, and the last one's level. */
static int quiet_notes;
static int quiet_level;
/* The calls the end pattern ended (dsd_call_state_end_ex()), and the call slot 0 holds (dsd_call_state_get()). */
static int call_end_calls;
static int call_end_reason = -1;
static int call_present = 1;
static int call_protocol = DSD_SYNC_DSTAR_VOICE_POS;

static int
stream_value(int pos) {
    if (pos >= 0 && pos < STREAM_SCRIPT_MAX && stream_script[pos] >= 0) {
        return stream_script[pos];
    }
    return pos & 3;
}

/* @p count bits of @p bits, most significant first, from stream position @p at. */
static void
script_bits(int at, uint32_t bits, int count) {
    for (int i = 0; i < count; i++) {
        assert(at + i >= 0 && at + i < STREAM_SCRIPT_MAX);
        stream_script[at + i] = (int8_t)((bits >> (unsigned)(count - 1 - i)) & 1U);
    }
}

/* The 48-bit end pattern from @p at, with the bit @p flip of it (0-47) inverted, or none for -1. */
static void
script_end_pattern(int at, int flip) {
    script_bits(at, END_FIRST_24, 24);
    script_bits(at + 24, END_SECOND_24, 24);
    if (flip >= 0) {
        stream_script[at + flip] = (int8_t)(stream_script[at + flip] ^ 1);
    }
}

/* The decoder options and state the cases of issue #1124 run on: megabytes each, so one pair on the heap for all of
   them. Each call hands its object back zeroed, as a function's own static pair is when the function first runs. */
static dsd_opts* fixture_opts_mem;
static dsd_state* fixture_state_mem;

static dsd_opts*
fixture_opts(void) {
    if (fixture_opts_mem == NULL) {
        fixture_opts_mem = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        assert(fixture_opts_mem != NULL);
    }
    DSD_MEMSET(fixture_opts_mem, 0, sizeof(*fixture_opts_mem));
    return fixture_opts_mem;
}

static dsd_state*
fixture_state(void) {
    if (fixture_state_mem == NULL) {
        fixture_state_mem = (dsd_state*)calloc(1, sizeof(dsd_state));
        assert(fixture_state_mem != NULL);
    }
    dsd_state_ext_free_all(fixture_state_mem);
    DSD_MEMSET(fixture_state_mem, 0, sizeof(*fixture_state_mem));
    return fixture_state_mem;
}

/* A state a case used goes back to zero: what the decoder attached to it (the D-STAR state extension, which every
   D-STAR read creates) is freed first, since zeroing the state would drop the only pointer to it. */
static void
state_reset(dsd_state* state) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
}

static void
fixture_free(void) {
    if (fixture_state_mem != NULL) {
        dsd_state_ext_free_all(fixture_state_mem);
    }
    free(fixture_state_mem);
    free(fixture_opts_mem);
    fixture_state_mem = NULL;
    fixture_opts_mem = NULL;
}

static int
float_near(float a, float b) {
    return fabsf(a - b) < 1e-4F;
}

static void
note_read(dsd_state* state) {
    if (stream_pos == boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (stream_pos == interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    if (stream_pos == stream_break_at && state != NULL) {
        state->symbol_clock_epoch++;
    }
    if (state != NULL && fallback_from >= 0 && stream_pos >= fallback_from) {
        state->input_fallback_pending = 1;
    }
    if (exit_from >= 0 && stream_pos >= exit_from) {
        exitflag = 1;
    }
    /* What dsd_symbol.c's read leaves behind for a symbol it committed. */
    if (state != NULL && (uncommitted_from < 0 || stream_pos < uncommitted_from)) {
        state->symbol_clock++;
    }
}

/* Never 0, so a cell the reader left untouched ({0, 0}) cannot pass for one it filled. */
static uint8_t
expected_reliability(int pos) {
    return (uint8_t)(1 + ((pos * 37) % 254));
}

static void
reset_counters(void) {
    stream_pos = 0;
    dibit_calls = 0;
    soft_symbol_calls = 0;
    mbe_frame_calls = 0;
    voice_play_calls = 0;
    slow_data_calls = 0;
    ui_calls = 0;
    telemetry_active = 0;
    watchdog_history_calls = 0;
    watchdog_current_calls = 0;
    header_decode_soft_calls = 0;
    boundary_at = -1;
    interrupt_at = -1;
    DSD_MEMSET(stream_script, 0xFF, sizeof(stream_script));
    hand_back_calls = 0;
    handed_back = 0;
    hand_back_pos = -1;
    expect_calls = 0;
    expect_ends_in = 0;
    expect_inverted = -1;
    expect_coast = -1;
    word_back_calls = 0;
    DSD_MEMSET(hunt_script, 0, sizeof(hunt_script));
    stream_break_at = -1;
    uncommitted_from = -1;
    fallback_from = -1;
    exit_from = -1;
    exitflag = 0;
    quiet_notes = 0;
    quiet_level = 0;
    call_end_calls = 0;
    call_end_reason = -1;
    call_present = 1;
    call_protocol = DSD_SYNC_DSTAR_VOICE_POS;
    slow_data_proves = 0;
    DSD_MEMSET(captured_slow_data, 0, sizeof(captured_slow_data));
    DSD_MEMSET(captured_ambe_frames, 0, sizeof(captured_ambe_frames));
    DSD_MEMSET(captured_soft_symbols, 0, sizeof(captured_soft_symbols));
}

/* Only the slow data is read hard (issue #599). */
int
get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)out_analog_signal;
    note_read(state);
    int value = stream_value(stream_pos);
    stream_pos++;
    dibit_calls++;
    return value;
}

int
getDibitAndSoftSymbol(dsd_opts* opts, dsd_state* state, float* out_soft_symbol) {
    (void)opts;
    note_read(state);
    assert(out_soft_symbol != NULL);
    *out_soft_symbol = (float)(stream_pos + 1) * 0.25F;
    int value = stream_value(stream_pos);
    stream_pos++;
    soft_symbol_calls++;
    return value;
}

uint8_t
dsd_two_level_symbol_reliability(const dsd_opts* opts, const dsd_state* state, float symbol) {
    assert(opts != NULL);
    assert(state != NULL);
    return expected_reliability((int)(symbol * 4.0F) - 1);
}

/* The soft path is D-STAR voice's only way into the vocoder: no processMbeFrame stub exists, so a hard call fails to
 * link. */
void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DSTAR);
    (void)opts;
    (void)state;
    assert(imbe_fr == NULL);
    assert(ambe_fr != NULL);
    assert(imbe7100_fr == NULL);
    assert(mbe_frame_calls < DSTAR_HEADER_VOICE_FRAMES);
    DSD_MEMCPY(captured_ambe_frames[mbe_frame_calls], ambe_fr, sizeof(captured_ambe_frames[0]));
    mbe_frame_calls++;
}

/* The ends of the protocol's voice that the decoder reported (dsd_mbe_end_voice()), and the last one's slot. */
static int g_voice_ends;
static int g_voice_end_slot = -1;

void
dsd_mbe_end_voice(dsd_state* state, int slot, dsd_voice_protocol owner) {
    (void)state;
    if (owner != DSD_VOICE_PROTOCOL_DSTAR) {
        return;
    }
    g_voice_ends++;
    g_voice_end_slot = slot;
}

/* A verified header ends the capture of the transmission before it (issue #661). */
static int capture_close_calls;
static int capture_close_voice_frames_before = -1;
static int capture_close_synctype = -1;

void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    (void)opts;
    (void)state;
    assert(slot_mask == DSD_MBE_OUT_SLOT1);
    capture_close_calls++;
    capture_close_voice_frames_before = mbe_frame_calls;
    capture_close_synctype = synctype;
}

void
playSynthesizedVoiceMS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    voice_play_calls++;
}

void
playSynthesizedVoiceSS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    voice_play_calls++;
}

void
processDSTAR_SD(const dsd_opts* opts, dsd_state* state, uint8_t* sd) {
    (void)opts;
    (void)state;
    assert(sd != NULL);
    DSD_MEMCPY(captured_slow_data, sd, sizeof(captured_slow_data));
    slow_data_calls++;
    if (slow_data_proves) {
        dstar_confirm_note_evidence(opts, state, DSTAR_EVIDENCE_STRONG);
    }
}

int
dsd_telemetry_is_active(void) {
    return telemetry_active;
}

void
dsd_telemetry_publish_both_and_redraw(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    ui_calls++;
}

void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    assert(slot == 0);
    watchdog_history_calls++;
    watchdog_current_calls++;
}

void
dsd_frame_sync_hand_back_symbols(dsd_state* state, int symbols) {
    assert(state != NULL);
    hand_back_calls++;
    handed_back = symbols;
    hand_back_pos = stream_pos;
}

void
dsd_frame_sync_hand_back_dstar_slot(dsd_state* state, int symbols, int word_ends_in, int inverted, int coast) {
    dsd_frame_sync_hand_back_symbols(state, symbols);
    expect_calls++;
    expect_ends_in = word_ends_in;
    expect_inverted = inverted;
    expect_coast = coast;
}

void
dsd_frame_sync_hand_back_word(dsd_state* state, int symbols) {
    dsd_frame_sync_hand_back_symbols(state, symbols);
    word_back_calls++;
}

char
dsd_frame_sync_symbol_sign_back(const dsd_state* state, int back) {
    assert(state != NULL);
    const int pos = stream_pos - 1 - back;
    if (pos >= 0 && pos < STREAM_SCRIPT_MAX && hunt_script[pos] != 0) {
        return hunt_script[pos];
    }
    return (stream_value(pos) & 1) ? '3' : '1';
}

static void
record_quiet_note(dsd_state* state, int level, uint32_t hold_ms) {
    (void)state;
    (void)hold_ms;
    quiet_notes++;
    quiet_level = level;
}

/* The content-evidence recorder installed (@p on), for a superframe read with dsd_opts::scan_skip_silent set. */
static void
quiet_notes_install(int on) {
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.content_evidence = on ? record_quiet_note : NULL;
    dsd_frame_sync_hooks_set(on ? &hooks : NULL);
    quiet_notes = 0;
    quiet_level = 0;
}

/* The bits of @p word (24, most significant first) from stream position @p at with those at @p flips[0..count)
   (0-23) inverted. */
static void
script_word_with_flips(int at, uint32_t word, const int* flips, int count) {
    script_bits(at, word, 24);
    for (int i = 0; i < count; i++) {
        stream_script[at + flips[i]] = (int8_t)(stream_script[at + flips[i]] ^ 1);
    }
}

/* The 48-bit end pattern from @p at with the bits at @p flips[0..count) (0-47) inverted. */
static void
script_end_pattern_with_flips(int at, const int* flips, int count) {
    script_end_pattern(at, -1);
    for (int i = 0; i < count; i++) {
        stream_script[at + flips[i]] = (int8_t)(stream_script[at + flips[i]] ^ 1);
    }
}

/* The hunt's reading of the 24 symbols from @p at: @p word's signs ('1' and '3'), whatever the decoder's bits are. */
static void
script_hunt_word(int at, const char* word) {
    for (int i = 0; i < 24; i++) {
        assert(at + i >= 0 && at + i < STREAM_SCRIPT_MAX);
        hunt_script[at + i] = word[i];
    }
}

int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    assert(state != NULL);
    assert(slot == 0U);
    DSD_MEMSET(out, 0, sizeof(*out));
    out->protocol = call_protocol;
    out->phase = DSD_CALL_PHASE_ACTIVE;
    return call_present;
}

int
dsd_call_state_end_ex(dsd_state* state, uint8_t slot, double observed_m, dsd_call_end_reason reason) {
    assert(state != NULL);
    assert(slot == 0U);
    (void)observed_m;
    call_end_calls++;
    call_end_reason = (int)reason;
    return 1;
}

/* The DATA flag the stubbed header carries. */
static int header_decode_soft_data_flag = 0;

int
dstar_header_decode_soft_data(struct dsd_state* state, const float soft_symbols[DSD_DSTAR_HEADER_CODED_BITS],
                              int* data) {
    (void)state;
    assert(soft_symbols != NULL);
    DSD_MEMCPY(captured_soft_symbols, soft_symbols, sizeof(captured_soft_symbols));
    header_decode_soft_calls++;
    if (data != NULL && header_decode_soft_result) {
        *data = header_decode_soft_data_flag;
    }
    return header_decode_soft_result;
}

/* A superframe read whole (@p header: behind an RF header, so voice frame 0 and the resynchronization word first):
 * @p voice_frames of its voice frames reached the vocoder and the speaker (all of a confirmed transmission's, none of
 * another), every symbol was read and the slow data decoded either way, and the start of the next word went back to
 * the hunt. */
static void
assert_voice_loop_counts(int header, int expected_ui_calls, int voice_frames) {
    const int frames = header ? DSTAR_HEADER_VOICE_FRAMES : DSTAR_VOICE_FRAMES;
    assert(soft_symbol_calls == (header ? DSTAR_HEADER_DIBITS : 0) + (frames * DSTAR_VOICE_DIBITS_PER_FRAME));
    assert(dibit_calls
           == (header ? DSTAR_SLOW_DATA_DIBITS_PER_FRAME : 0) + DSTAR_EXPECTED_SLOW_DIBITS
                  + DSTAR_DEFAULT_RESYNC_PROBE);
    assert(mbe_frame_calls == voice_frames);
    assert(voice_play_calls == voice_frames);
    assert(slow_data_calls == 1);
    assert(ui_calls == expected_ui_calls);
    assert(watchdog_history_calls == frames);
    assert(watchdog_current_calls == frames);
    assert(hand_back_calls == 1);
    assert(handed_back == DSTAR_DEFAULT_RESYNC_PROBE + DSTAR_SLOT_LEAD);
    assert(call_end_calls == 0);
}

/* Every voice frame's 72 symbols land on the interleave schedule, each cell with its symbol's dibit folded to one bit
 * (dibits 2 and 3 exercise the fold) and the reliability reported for that symbol. The 24 cells the schedule never
 * reaches stay {0, 0}. `start` is the stream position of the first voice symbol: 0, or the header's length. */
static void
assert_ambe_frames_follow_interleave(int start, int frames) {
    for (int frame = 0; frame < frames; frame++) {
        dsd_vocoder_soft_bit expected[4][24];
        DSD_MEMSET(expected, 0, sizeof(expected));
        for (int i = 0; i < DSTAR_VOICE_DIBITS_PER_FRAME; i++) {
            const int pos = start + (frame * DSTAR_FRAME_DIBITS) + i;
            expected[dstar_interleave_w[i]][dstar_interleave_x[i]].bit = (uint8_t)(stream_value(pos) & 1);
            expected[dstar_interleave_w[i]][dstar_interleave_x[i]].reliability = expected_reliability(pos);
        }
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                assert(captured_ambe_frames[frame][row][col].bit == expected[row][col].bit);
                assert(captured_ambe_frames[frame][row][col].reliability == expected[row][col].reliability);
            }
        }
    }
}

/* Each voice frame but the last is followed by 24 hard slow-data symbols. */
static void
assert_slow_data_follows_each_voice_frame(int start) {
    for (int frame = 0; frame < DSTAR_SLOW_DATA_FRAMES; frame++) {
        for (int i = 0; i < DSTAR_SLOW_DATA_DIBITS_PER_FRAME; i++) {
            const int pos = start + (frame * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + i;
            assert(captured_slow_data[(frame * DSTAR_SLOW_DATA_DIBITS_PER_FRAME) + i] == (uint8_t)stream_value(pos));
        }
    }
}

static void
test_voice_process_without_telemetry(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();

    /* Unconfirmed on its own: one superframe whose slow data checked nothing is weak
     * evidence, and weak evidence has to repeat (#421). Its voice plays nothing and opens no call: one sync word on
     * receiver noise is no call. */
    assert(processDSTAR(&opts, &state) == 0);

    assert_voice_loop_counts(0, 0, 0);
    assert(header_decode_soft_calls == 0);
    assert_slow_data_follows_each_voice_frame(0);
    assert(hand_back_pos == DSTAR_SUPERFRAME_DIBITS + DSTAR_DEFAULT_RESYNC_PROBE);

    /* The next superframe confirms the transmission as it starts, and plays. */
    reset_counters();
    assert(processDSTAR(&opts, &state) == 1);
    assert_voice_loop_counts(0, 0, DSTAR_VOICE_FRAMES);
    assert_ambe_frames_follow_interleave(0, DSTAR_VOICE_FRAMES);
}

static void
test_voice_process_with_telemetry_attached(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    reset_counters();
    telemetry_active = 1;
    state.dstar_confirmed = 1; // a transmission its header confirmed

    processDSTAR(&opts, &state);

    assert_voice_loop_counts(0, DSTAR_VOICE_FRAMES, DSTAR_VOICE_FRAMES);
    assert(header_decode_soft_calls == 0);
}

static void
test_header_process_captures_header_then_voice(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();

    header_decode_soft_result = 1;
    assert(processDSTAR_HD(&opts, &state) == 1);

    assert(header_decode_soft_calls == 1);
    assert(float_near(captured_soft_symbols[0], 0.25F));
    assert(float_near(captured_soft_symbols[DSD_DSTAR_HEADER_CODED_BITS - 1], 165.0F));
    /* Voice frame 0 and the 21 behind its word: no 20 ms lost. */
    assert_voice_loop_counts(1, 0, DSTAR_HEADER_VOICE_FRAMES);
    assert_ambe_frames_follow_interleave(DSTAR_HEADER_DIBITS, DSTAR_HEADER_VOICE_FRAMES);
    /* The slow data starts behind the word, in voice frame 1's data frame. */
    assert_slow_data_follows_each_voice_frame(DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS);
    assert(hand_back_pos
           == DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS + DSTAR_SUPERFRAME_DIBITS + DSTAR_DEFAULT_RESYNC_PROBE);
}

/* #391: the header CRC is the only verdict the D-STAR data path has, and processDSTAR_HD()
 * must report it unchanged -- it decodes the voice frame behind a failed header either way,
 * so the caller's only way to know those 1992 symbols validated nothing is this return. */
static void
test_header_process_reports_the_header_crc_verdict(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();

    header_decode_soft_result = 0;
    assert(processDSTAR_HD(&opts, &state) == 0);

    assert(header_decode_soft_calls == 1);
    /* The voice frame is consumed regardless: that is the point of reporting the failure. Nothing confirmed it, so
     * none of it plays. */
    assert_voice_loop_counts(1, 0, 0);
    header_decode_soft_result = 1;
}

/* #421: the 1992 symbols a superframe takes are the largest block any handler consumes, on
 * the profile where D-STAR is the only candidate. One is weak evidence -- an exact 24-symbol
 * sync word was matched, nothing more -- so the verdict only turns productive when a second
 * arrives before the carrier drops. */
static void
test_voice_process_confirms_on_the_second_superframe(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;

    reset_counters();
    assert(processDSTAR(&opts, &state) == 0);
    assert(state.dstar_confirm_weak_streak == 1);

    reset_counters();
    assert(processDSTAR(&opts, &state) == 1);
    assert(state.dstar_confirmed == 1);

    /* Sticky: a third superframe that proves nothing of its own stays productive, because a
     * confirmed transmission that fades is still decoding (#391). */
    reset_counters();
    assert(processDSTAR(&opts, &state) == 1);

    /* And it clears with the carrier. */
    dstar_confirm_reset(&state);
    assert(state.dstar_confirmed == 0);
    assert(state.dstar_confirm_weak_streak == 0);
}

/* A passing header CRC-16/X.25 is proof on its own, so the voice superframe behind it is
 * productive on the first call rather than the second (#421). */
static void
test_passing_header_confirms_the_voice_frame_behind_it(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();

    capture_close_calls = 0;
    g_voice_ends = 0;
    capture_close_voice_frames_before = -1;
    state.synctype = DSD_SYNC_DSTAR_HD_NEG;
    header_decode_soft_result = 1;
    assert(processDSTAR_HD(&opts, &state) == 1);
    assert(state.dstar_confirmed == 1);
    /* It also ends the capture before any voice frame of its own superframe is written (issue #661). */
    assert(capture_close_calls == 1);
    assert(g_voice_ends == capture_close_calls);
    assert(capture_close_voice_frames_before == 0);
    assert(DSD_SYNC_IS_DSTAR(capture_close_synctype));
    assert(g_voice_end_slot == 0);
}

/* A failed header leaves the transmission unproved: the superframe it consumed anyway is weak evidence only, and only
 * when the resynchronization word in voice frame 0's data frame was there (the header's own sync proves the header was
 * seen, not the word), so it reports unconfirmed and the header's own verdict stands. */
static void
test_failed_header_leaves_the_transmission_pending(void) {
    for (int word = 0; word <= 1; word++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        if (word) {
            script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
        }

        capture_close_calls = 0;
        g_voice_ends = 0;
        header_decode_soft_result = 0;
        assert(processDSTAR_HD(&opts, &state) == 0);
        assert(state.dstar_confirmed == 0);
        assert(state.dstar_confirm_weak_streak == (uint8_t)word);
        /* A header that fails its CRC bounds nothing: the capture goes on. */
        assert(capture_close_calls == 0);
        assert(g_voice_ends == capture_close_calls);
        header_decode_soft_result = 1;
    }
}

/* Issue #575: the carrier boundary moved the carrier count while the superframe was read (a replay read adopting a
   recorded retune). Its slow data decodes only after the twenty-first voice frame, so a header, text or position
   message read whole before the move would publish the carrier left's station after the boundary ended its call: the
   superframe is dropped from the voice frame read across or after the move, slow data and all, as on a sync loss. */
static void
test_voice_superframe_split_by_a_carrier_boundary_is_dropped(void) {
    static const int boundaries[3] = {
        (10 * DSTAR_FRAME_DIBITS) + 30,                                /* inside the eleventh voice frame */
        (19 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10, /* inside the last slow data */
        (20 * DSTAR_FRAME_DIBITS) + 5,                                 /* inside the last voice frame */
    };
    static const int voice_frames_before[3] = {10, 20, 20};
    /* A cut in a data frame drops the superframe there: the next voice frame is not read (issue #890). */
    static const int voice_frames_read[3] = {11, 20, 21};
    for (int b = 0; b < 3; b++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        state.dstar_confirmed = 1; // a confirmed transmission's superframe, whose voice plays up to the cut
        boundary_at = boundaries[b];

        (void)processDSTAR(&opts, &state);

        assert(state.carrier_seq == 1U);
        assert(slow_data_calls == 0);
        assert(mbe_frame_calls == voice_frames_before[b]);
        assert(voice_play_calls == voice_frames_before[b]);
        assert(soft_symbol_calls == voice_frames_read[b] * DSTAR_VOICE_DIBITS_PER_FRAME);
        assert(hand_back_calls == 0);
    }
}

/* A Signal search left the superframe (its visit ended, or a command came) or a live read gave up on a stalled input:
   getSymbol() stands 0 in for every symbol from there, and against thresholds that do not centre on 0 those read as
   confident bits. Nothing from the voice frame read across or after the cut reaches the vocoder or the speaker, and the
   slow data, which decodes only after the last voice frame, is dropped with it, as on a carrier boundary. */
static void
test_voice_superframe_cut_by_an_input_interruption_is_dropped(void) {
    static const int cuts[4] = {
        0,                                                             /* the first voice symbol */
        (10 * DSTAR_FRAME_DIBITS) + 30,                                /* inside the eleventh voice frame */
        (19 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10, /* inside the last slow data */
        (20 * DSTAR_FRAME_DIBITS) + 71,                                /* the last voice symbol */
    };
    static const int voice_frames_before[4] = {0, 10, 20, 20};
    static const int voice_frames_read[4] = {1, 11, 20, 21};
    for (int c = 0; c < 4; c++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        state.dstar_confirmed = 1; // a confirmed transmission's superframe, whose voice plays up to the cut
        interrupt_at = cuts[c];

        (void)processDSTAR(&opts, &state);

        assert(state.input_interrupted == 1);
        assert(state.carrier_seq == 0U);
        assert(slow_data_calls == 0);
        assert(mbe_frame_calls == voice_frames_before[c]);
        assert(voice_play_calls == voice_frames_before[c]);
        assert(soft_symbol_calls == voice_frames_read[c] * DSTAR_VOICE_DIBITS_PER_FRAME);
        assert(hand_back_calls == 0);
    }
}

/* The header's CRC-16 is checked after a soft Viterbi decode that reads the stood-in zeros as confident symbols. A
   header an interruption cut decodes nothing: no header, no proof of the transmission, no capture boundary, and the
   superframe behind it, which would read only erasures, is not read. */
static void
test_header_cut_by_an_input_interruption_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();
    capture_close_calls = 0;
    g_voice_ends = 0;
    header_decode_soft_result = 1;
    state.synctype = DSD_SYNC_DSTAR_HD_POS;
    interrupt_at = 400;

    assert(processDSTAR_HD(&opts, &state) == 0);

    assert(header_decode_soft_calls == 0);
    assert(capture_close_calls == 0);
    assert(g_voice_ends == capture_close_calls);
    assert(state.dstar_confirmed == 0);
    assert(state.dstar_confirm_weak_streak == 0);
    assert(soft_symbol_calls == DSD_DSTAR_HEADER_CODED_BITS);
    assert(mbe_frame_calls == 0);
    assert(voice_play_calls == 0);
    assert(slow_data_calls == 0);
}

/* A carrier boundary inside the header (issue #575) drops it the same way: the rest of it is another carrier's. */
static void
test_header_split_by_a_carrier_boundary_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();
    capture_close_calls = 0;
    g_voice_ends = 0;
    header_decode_soft_result = 1;
    state.synctype = DSD_SYNC_DSTAR_HD_POS;
    interrupt_at = -1;
    boundary_at = 400;

    assert(processDSTAR_HD(&opts, &state) == 0);

    assert(state.carrier_seq == 1U);
    assert(state.input_interrupted == 0);
    assert(header_decode_soft_calls == 0);
    assert(capture_close_calls == 0);
    assert(g_voice_ends == capture_close_calls);
    assert(state.dstar_confirmed == 0);
    assert(mbe_frame_calls == 0);
    assert(voice_play_calls == 0);
    assert(slow_data_calls == 0);
}

/* Issue #800 2.10: every RF header opens a transmission (dsd_state::dstar_tx_seq), whether its CRC passed or not, so
 * what slow data the one before it left half assembled -- a D-PRS record (one missing only its CR would otherwise be
 * finished by this transmission and published as its position) or a text message -- is forgotten, and no slow data
 * reaches a call until a checked header names the transmission's MY callsign (dsd_state::dstar_tx_call_epoch; the
 * real header decode names it: DSTAR_DPRS). */
static void
test_every_header_forgets_a_half_collected_dprs_record(void) {
    static dsd_opts opts;
    static dsd_state state;
    for (int verified = 0; verified <= 1; verified++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = verified;
        dstar_sd_state* sd = dstar_sd_st(&state);
        assert(sd != NULL);
        sd->dprs.collecting = 1U;
        sd->dprs.len = 12U;
        sd->dprs.bind.call_epoch = 7U;
        DSD_MEMCPY(sd->dprs.text, "$$CRC9E3E,N0", 12U);
        sd->text.places = 1U;
        state.dstar_tx_seq = 3U;
        state.dstar_tx_call_epoch = 7U;

        assert(processDSTAR_HD(&opts, &state) == verified);
        /* The stub decode names no callsign, so neither outcome names the transmission. */
        assert(state.dstar_tx_seq == 4U);
        assert(state.dstar_tx_call_epoch == 0U);
        assert(sd->dprs.collecting == 0U);
        assert(sd->dprs.len == 0U);
        assert(sd->dprs.bind.call_epoch == 0U);
        assert(sd->text.places == 0U);
        dsd_state_ext_free_all(&state);
    }
    header_decode_soft_result = 1;
}

/* Issue #890 (B11): behind an RF header the stream is voice frame 0 and then the resynchronization word in its data
 * frame (JARL STD 6.0 section 4.1.2 (c)). The header path reads both, so the superframe behind them starts at voice
 * frame 1 with every data frame where it belongs: the first 24 slow-data bits are voice frame 1's data frame, not the
 * word, and a header rebroadcast in the first superframe is read whole (DSTAR_HEADER_UTILS decodes it from these
 * bits). The 20th data frame and the voice frame after it, which the read used to leave to the hunt, are read too. */
static void
test_header_entry_reads_voice_zero_and_the_word_first(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();
    const int word_at = DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME;
    script_bits(word_at, RESYNC_WORD, 24);
    header_decode_soft_result = 0;

    assert(processDSTAR_HD(&opts, &state) == 0);

    /* The word was there: the superframe behind it is the weak evidence it always was. */
    assert(state.dstar_confirm_weak_streak == 1);
    assert_voice_loop_counts(1, 0, 0);
    assert_slow_data_follows_each_voice_frame(word_at + DSTAR_SLOW_DATA_DIBITS_PER_FRAME);
    for (int i = 0; i < DSTAR_SLOW_DATA_DIBITS_PER_FRAME; i++) {
        /* None of the word reached the slow data. */
        assert(captured_slow_data[i] == (uint8_t)stream_value(word_at + DSTAR_FRAME_DIBITS + i));
    }
    header_decode_soft_result = 1;
}

/* The end of a transmission as the decoder saw it: one call end, with the terminator's reason, its capture closed, a
 * new transmission begun, nothing read past @p pattern_end, nothing handed to the hunt. */
static void
assert_ended_at(const dsd_state* state, int pattern_end, uint32_t tx_before) {
    assert(stream_pos == pattern_end);
    assert(call_end_calls == 1);
    assert(call_end_reason == (int)DSD_CALL_END_TERMINATOR);
    assert(capture_close_calls >= 1);
    assert(g_voice_ends == capture_close_calls);
    assert(state->dstar_tx_seq == tx_before + 1U);
    assert(hand_back_calls == 0);
}

/* Issue #890 (B11): the end pattern (JARL STD 6.0 section 4.1.2 (g)-(h), 0xAAAAAAAA135E) ends the call as a terminator,
 * on the 48 bits ending on any step of the frames' 24-symbol grid: starting on a data frame (JARL's placement, the
 * DECODE_IQ_DSTAR capture's), on a voice frame (MMDVM's), 24 symbols into one, or ending with a data frame (MMDVMHost's end
 * frame). Nothing after it is read, so the next transmission's header is the hunt's. No CRC covers it: it is no
 * evidence, so an unconfirmed transmission stays unconfirmed. */
static void
test_end_pattern_ends_the_call_at_an_ordinary_position(void) {
    /* Where the pattern starts, how many voice frames played before it. Data frame 4 starts at 4 * 96 + 72. */
    static const int starts[4] = {
        (4 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME, /* on data frame 4 */
        5 * DSTAR_FRAME_DIBITS,                                  /* on voice frame 5 */
        (5 * DSTAR_FRAME_DIBITS) + 24,                           /* 24 symbols into it */
        (5 * DSTAR_FRAME_DIBITS) + 48,                           /* ending with data frame 5 */
    };
    static const int played[4] = {5, 5, 5, 6};
    for (int c = 0; c < 4; c++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        state.dstar_confirmed = 1; // a confirmed transmission: its voice plays up to the end
        state.dstar_tx_seq = 5U;
        script_end_pattern(starts[c], -1);

        assert(processDSTAR(&opts, &state) == 1);

        assert_ended_at(&state, starts[c] + 48, 5U);
        assert(mbe_frame_calls == played[c]);
        /* The superframe was cut: its slow data is dropped, as on a sync loss. */
        assert(slow_data_calls == 0);
        /* The verdict above was the transmission's; its confirmation ends with it. */
        assert(state.dstar_confirmed == 0);
        assert(state.dstar_confirm_weak_streak == 0);
    }

    /* Unconfirmed: the end proves nothing, and the weak streak of the superframe's own resynchronization word ends with
       the transmission. */
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    reset_counters();
    script_end_pattern(starts[0], -1);
    assert(processDSTAR(&opts, &state) == 0);
    assert(state.dstar_confirmed == 0);
    assert(state.dstar_confirm_weak_streak == 0);
    assert(mbe_frame_calls == 0);
    assert(call_end_calls == 1);

    /* Another protocol's call on the slot (a DMR call left open) is not D-STAR's to end. */
    reset_counters();
    state_reset(&state);
    call_protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    script_end_pattern(starts[0], -1);
    (void)processDSTAR(&opts, &state);
    assert(stream_pos == starts[0] + 48);
    assert(call_end_calls == 0);
    assert(state.dstar_tx_seq == 1U);
}

/* Issue #1124: an end pattern with one to three of its 48 bits wrong, anywhere in it, is the end (no code protects
 * it and it is sent once); with four it is none, and the superframe reads on whole. The 24 symbols read after a data
 * frame that held the pattern's first half are then the next voice frame's: they decode as its first 24 symbols
 * (lookahead kept). The next transmission is not touched either. */
static void
test_end_pattern_within_three_bits_ends_the_call(void) {
    static const int flips[4] = {0, 30, 47, 13};
    const int at = (4 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME;
    for (int count = 1; count <= 4; count++) {
        dsd_opts* const opts = fixture_opts();
        dsd_state* const state = fixture_state();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        state->dstar_confirmed = 1;
        script_end_pattern_with_flips(at, flips, count);

        assert(processDSTAR(opts, state) == 1);

        if (count <= 3) {
            assert_ended_at(state, at + 48, 0U);
            assert(mbe_frame_calls == 5);
            assert(slow_data_calls == 0);
            assert(state->dstar_confirmed == 0);
        } else {
            assert_voice_loop_counts(0, 0, DSTAR_VOICE_FRAMES);
            assert_ambe_frames_follow_interleave(0, DSTAR_VOICE_FRAMES);
            assert_slow_data_follows_each_voice_frame(0);
        }
    }
    /* Every single wrong bit ends it, at each of the three places a pattern can start on the grid. */
    static const int starts[4] = {
        (4 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME,
        5 * DSTAR_FRAME_DIBITS,
        (5 * DSTAR_FRAME_DIBITS) + 24,
        /* From a voice frame's last 24 symbols through its data frame: the end the data frame's read completes. */
        (5 * DSTAR_FRAME_DIBITS) + 48,
    };
    for (int c = 0; c < 4; c++) {
        for (int bit = 0; bit < 48; bit++) {
            dsd_opts* const opts = fixture_opts();
            dsd_state* const state = fixture_state();
            DSD_MEMSET(opts, 0, sizeof(*opts));
            state_reset(state);
            reset_counters();
            capture_close_calls = 0;
            g_voice_ends = 0;
            state->dstar_confirmed = 1;
            script_end_pattern(starts[c], bit);
            assert(processDSTAR(opts, state) == 1);
            assert_ended_at(state, starts[c] + 48, 0U);
        }
    }
    /* A symbol capture replays as it was decoded: its end pattern is matched exactly, and one wrong bit reads on. */
    {
        dsd_opts* const opts = fixture_opts();
        dsd_state* const state = fixture_state();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
        reset_counters();
        state->dstar_confirmed = 1;
        script_end_pattern(at, 30);
        assert(processDSTAR(opts, state) == 1);
        assert(call_end_calls == 0);
        assert(mbe_frame_calls == DSTAR_VOICE_FRAMES);
        /* And its slot read is today's: one symbol of the default stream goes back, with no word expected. */
        assert(hand_back_calls == 1 && handed_back == 1 && expect_calls == 0);
    }
}

/* The first data position behind an RF header is the word's: an end there (a header and one voice frame, a key-up
 * released at once) ends the call the header opened, as do the two placements around voice frame 0. Nothing after
 * the pattern is read: the next transmission's header is the hunt's, and a header read next starts right there. */
static void
test_end_pattern_ends_the_call_behind_a_header(void) {
    static const int starts[3] = {
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME,      /* on the word's data frame */
        DSTAR_HEADER_DIBITS,                                     /* on voice frame 0 */
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME - 24, /* ending with the word's data frame */
    };
    static const int played[3] = {1, 0, 1};
    for (int c = 0; c < 3; c++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        header_decode_soft_result = 1;
        script_end_pattern(starts[c], -1);

        assert(processDSTAR_HD(&opts, &state) == 1);

        /* The header began transmission 1, its end begins 2. */
        assert_ended_at(&state, starts[c] + 48, 1U);
        assert(mbe_frame_calls == played[c]);
        assert(slow_data_calls == 0);

        /* The next transmission's header is read from the symbol after the pattern. */
        const int next = stream_pos;
        mbe_frame_calls = 0;
        assert(processDSTAR_HD(&opts, &state) == 1);
        assert(float_near(captured_soft_symbols[0], (float)(next + 1) * 0.25F));
    }
}

/* The data frame after the superframe's last voice frame is the next resynchronization word, which the hunt matches,
 * or the end pattern, which only the decoder reads: it reads that frame one symbol at a time while an end can still
 * be there, and hands what it read back to the hunt once none can. A word goes back after its 15th symbol, the
 * fourth that is no end pattern's (three may be wrong, issue #1124); an end ending on the frame (behind a voice frame
 * whose last 24 bits begin it) or 24 symbols after it ends the call there; after a 24-bit first half that the rest
 * does not complete, every symbol read goes back, the last mismatch included. */
static void
test_end_pattern_at_the_hand_back_position(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int slot = DSTAR_SUPERFRAME_DIBITS;

    /* The word: matched by the hunt where it ends. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    reset_counters();
    state.dstar_confirmed = 1;
    script_bits(slot, RESYNC_WORD, 24);
    assert(processDSTAR(&opts, &state) == 1);
    assert(slow_data_calls == 1);
    assert(hand_back_calls == 1 && handed_back == 15 + DSTAR_SLOT_LEAD && hand_back_pos == slot + 15);
    assert(call_end_calls == 0);
    /* With them, where the word ends: nine symbols on, in the frames' polarity, coasted if it is not there. */
    assert(expect_calls == 1 && expect_ends_in == 9 && expect_inverted == 0 && expect_coast == 1);

    /* Ending on the frame: the last voice frame's last 24 bits and the frame. The superframe was whole: its slow data
       decodes before the call ends. */
    for (int after = 0; after <= 1; after++) {
        state_reset(&state);
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        state.dstar_confirmed = 1;
        script_end_pattern(after ? slot : slot - 24, -1);
        assert(processDSTAR(&opts, &state) == 1);
        assert(slow_data_calls == 1);
        assert(mbe_frame_calls == DSTAR_VOICE_FRAMES);
        assert_ended_at(&state, after ? slot + 48 : slot + 24, 0U);
    }
}

/* Ending on the frame with wrong bits (issue #1124): up to three anywhere in the 48, in the voice frame's half, the
 * frame's half or both, end the call there. A fourth leaves no end on the frame: nothing ends at its 24th symbol. */
static void
test_wrong_bits_in_an_end_on_the_hand_back_frame(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int slot = DSTAR_SUPERFRAME_DIBITS;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    /* The last three make bits 11 to 34 a header's sync word, which ends on the slot's 11th symbol: the end, still
       within its three bits there, is read out and ends the call. */
    static const int on_slot_flips[7][4] = {
        {5, -1, -1, -1}, {40, -1, -1, -1}, {2, 23, -1, -1},  {24, 47, -1, -1},
        {0, 11, 22, -1}, {3, 25, 44, -1},  {21, 25, 26, -1},
    };
    for (int f = 0; f < 7; f++) {
        int count = 0;
        while (count < 4 && on_slot_flips[f][count] >= 0) {
            count++;
        }
        state_reset(&state);
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        state.dstar_confirmed = 1;
        script_end_pattern_with_flips(slot - 24, on_slot_flips[f], count);
        assert(processDSTAR(&opts, &state) == 1);
        assert_ended_at(&state, slot + 24, 0U);
    }
    static const int on_slot_four[3][4] = {{1, 7, 13, 19}, {26, 31, 38, 45}, {4, 20, 30, 46}};
    for (int f = 0; f < 3; f++) {
        state_reset(&state);
        reset_counters();
        state.dstar_confirmed = 1;
        script_end_pattern_with_flips(slot - 24, on_slot_four[f], 4);
        assert(processDSTAR(&opts, &state) == 1);
        assert(call_end_calls == 0);
        assert(stream_pos != slot + 24 || hand_back_calls == 1);
    }
}

/* The first half, then a second half with four bits wrong, the fourth its last: all 48 read go back. The fourth
 * earlier, at its 6th bit: 30. A slot read that far expects no word: its place is behind what was read. */
static void
test_wrong_second_half_after_the_hand_back_frame(void) {
    static dsd_opts opts;
    static dsd_state state;
    const int slot = DSTAR_SUPERFRAME_DIBITS;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    static const int flips[2][4] = {{44, 45, 46, 47}, {26, 27, 28, 29}};
    static const int back[2] = {48, 30};
    for (int f = 0; f < 2; f++) {
        state_reset(&state);
        reset_counters();
        state.dstar_confirmed = 1;
        script_end_pattern_with_flips(slot, flips[f], 4);
        assert(processDSTAR(&opts, &state) == 1);
        assert(call_end_calls == 0);
        assert(hand_back_calls == 1 && handed_back == back[f] && hand_back_pos == slot + back[f]);
        assert(expect_calls == 0 && word_back_calls == 0);
    }
}

/* Issue #575 behind a header: one carrier count for the whole read the header leads. A carrier boundary inside voice
 * frame 0 drops it; one inside the word's data frame (its first, middle and last symbol) drops everything after voice
 * frame 0, which was read whole on the header's carrier and plays: none of the superframe is read, played or
 * published, and nothing goes back to the hunt. */
static void
test_header_led_read_split_by_a_carrier_boundary_drops_what_follows(void) {
    static const int boundaries[4] = {
        DSTAR_HEADER_DIBITS + 30,
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME,
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME + 23,
    };
    static const int played[4] = {0, 1, 1, 1};
    for (int b = 0; b < 4; b++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = 1;
        script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
        boundary_at = boundaries[b];

        assert(processDSTAR_HD(&opts, &state) == 1);

        assert(state.carrier_seq == 1U);
        assert(mbe_frame_calls == played[b]);
        assert(voice_play_calls == played[b]);
        assert(soft_symbol_calls == DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME);
        assert(slow_data_calls == 0);
        assert(hand_back_calls == 0);
        assert(call_end_calls == 0);
        /* No superframe was accounted: no weak evidence from a word read across the boundary. */
        assert(state.dstar_confirm_weak_streak == 0);
    }
}

/* Behind a header too (issue #1124): at the first data position, one to three wrong bits of the pattern end the call
 * the header opened; four are no end, the read goes on whole, and the 24 symbols after the pattern's first half decode
 * as voice frame 1's first 24. */
static void
test_end_pattern_within_three_bits_ends_the_call_behind_a_header(void) {
    static const int flips[4] = {0, 30, 47, 13};
    const int at = DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME;
    for (int count = 1; count <= 4; count++) {
        dsd_opts* const opts = fixture_opts();
        dsd_state* const state = fixture_state();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        header_decode_soft_result = 1;
        script_end_pattern_with_flips(at, flips, count);

        assert(processDSTAR_HD(opts, state) == 1);

        if (count <= 3) {
            assert_ended_at(state, at + 48, 1U);
            assert(mbe_frame_calls == 1);
            assert(slow_data_calls == 0);
        } else {
            assert_voice_loop_counts(1, 0, DSTAR_HEADER_VOICE_FRAMES);
            assert_ambe_frames_follow_interleave(DSTAR_HEADER_DIBITS, DSTAR_HEADER_VOICE_FRAMES);
            assert_slow_data_follows_each_voice_frame(DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS);
        }
    }
}

/* A superframe read by processDSTAR() on a fresh state: @p confirmed and @p streak as the transmission stood, entered
   as @p kind (dsd_state::dstar_resync_kind), with the resynchronization word in the data frame behind it. */
static int
run_superframe(dsd_opts* opts, dsd_state* state, int confirmed, int streak, int kind) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    opts->floating_point = 1;
    opts->pulse_digi_out_channels = 1;
    reset_counters();
    /* A transmission that is not the state's first, confirmed (if it is) by evidence of its own. */
    state->dstar_tx_seq = 7U;
    state->dstar_confirmed = (uint8_t)confirmed;
    state->dstar_confirmed_tx_seq = confirmed ? 7U : 0U;
    state->dstar_confirm_weak_streak = (uint8_t)streak;
    state->dstar_tx_weak_words = (uint8_t)streak;
    state->dstar_resync_kind = (uint8_t)kind;
    script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
    return processDSTAR(opts, state);
}

/* Issue #1124: with the symbols it hands back at the next word's data frame, the decoder says where the word ends, so
 * the hunt can take one with a few wrong bits there. The place is known on a confirmed transmission, and behind an
 * exact word on one not confirmed yet (so a late entry is confirmed by an exact word and one within tolerance); a
 * missed word may be coasted only on a confirmed transmission. */
static void
test_slot_read_says_where_the_next_word_ends(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();

    /* Late entry, first exact word: expected, never coasted. */
    assert(run_superframe(opts, state, 0, 0, DSD_DSTAR_RESYNC_EXACT) == 0);
    assert(state->dstar_confirm_weak_streak == 1);
    assert(expect_calls == 1 && expect_ends_in == 9 && expect_inverted == 0 && expect_coast == 0);

    /* The second word, within tolerance: weak evidence like an exact one, which confirms; from here a coast is allowed. */
    assert(run_superframe(opts, state, 0, 1, DSD_DSTAR_RESYNC_TOLERANT) == 1);
    assert(state->dstar_confirmed == 1 && state->dstar_confirm_weak_streak == 2);
    assert(mbe_frame_calls == DSTAR_VOICE_FRAMES);
    assert(expect_calls == 1 && expect_coast == 1);

    /* Inverted polarity is the frames'. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    state->synctype = DSD_SYNC_DSTAR_VOICE_NEG;
    script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
    assert(processDSTAR(opts, state) == 1);
    assert(expect_calls == 1 && expect_inverted == 1);

    /* A word with one, two or three wrong bits is handed back before its 24th symbol whatever the bits, so its place
       is always ahead of the hunt: every such word (24, 276 and 2024 of them). */
    int words = 0;
    for (int a = 0; a < 24; a++) {
        for (int b = a; b < 24; b++) {
            for (int c = b; c < 24; c++) {
                /* a == b == c: one wrong bit; a == b < c: two (a and c); a < b < c: three. a < b == c would be the
                   two-bit word (a, b) again. */
                if (a < b && b == c) {
                    continue;
                }
                const int flips[3] = {a, c, b};
                const int count = a == c ? 1 : (a == b ? 2 : 3);
                state_reset(state);
                reset_counters();
                state->dstar_confirmed = 1;
                script_word_with_flips(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, flips, count);
                assert(processDSTAR(opts, state) == 1);
                assert(call_end_calls == 0);
                const int read = handed_back - DSTAR_SLOT_LEAD;
                assert(hand_back_calls == 1 && read >= 12 && read <= 23);
                assert(hand_back_pos == DSTAR_SUPERFRAME_DIBITS + read);
                assert(expect_calls == 1 && expect_ends_in == 24 - read);
                words++;
            }
        }
    }
    assert(words == 24 + 276 + 2024);
}

/* Issue #1124: a superframe behind the place of a word the hunt did not receive (a coast). It plays, on the
 * confirmation the transmission holds; its slow data is not decoded (no word placed its grid, and a text block has no
 * check of its own) and what was being assembled is dropped; it is no evidence and no lack of it, so the weak streak
 * stands and nothing is reported; and the word behind it may be within tolerance but not missed again. */
static void
test_coasted_superframe_plays_and_proves_nothing(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int streak = 0; streak <= 2; streak++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        opts->scan_skip_silent = 1;
        reset_counters();
        quiet_notes_install(1);
        state->dstar_confirmed = 1;
        state->dstar_confirm_weak_streak = (uint8_t)streak;
        state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_MISSED;
        const uint32_t partial_before = state->scan_y_partial_seq;
        /* A D-PRS record half collected, and a text message's first block held. */
        dstar_sd_state* sd = dstar_sd_st(state);
        assert(sd != NULL);
        sd->dprs.collecting = 1;
        sd->dprs.len = 40;
        sd->text.places = 1;
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);

        assert(processDSTAR(opts, state) == 1);

        assert(mbe_frame_calls == DSTAR_VOICE_FRAMES && voice_play_calls == DSTAR_VOICE_FRAMES);
        assert(slow_data_calls == 0);
        assert(sd->dprs.collecting == 0 && sd->dprs.len == 0 && sd->text.places == 0);
        assert(state->dstar_confirmed == 1);
        assert(state->dstar_confirm_weak_streak == streak);
        assert(quiet_notes == 0);
        assert(state->scan_y_partial_seq == partial_before);
        assert(state->dstar_resync_missed == 1);
        /* Its own next word is expected, and not coasted a second time. */
        assert(expect_calls == 1 && expect_ends_in == 9 && expect_coast == 0);

        /* The word behind it, exact or within tolerance, counts as it would have without the gap: on a streak that had
           confirmed, SYNC_ONLY again and no PARTIAL hold. */
        const uint32_t tx = state->dstar_tx_seq;
        reset_counters();
        quiet_notes_install(1);
        state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_TOLERANT;
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        assert(processDSTAR(opts, state) == 1);
        assert(state->dstar_tx_seq == tx);
        assert(state->dstar_confirm_weak_streak == streak + 1);
        assert(state->dstar_resync_missed == 0);
        assert(slow_data_calls == 1);
        assert(expect_calls == 1 && expect_coast == 1);
        if (streak >= 1) {
            assert(quiet_notes == 1 && quiet_level == DSD_CONTENT_EVIDENCE_SYNC_ONLY);
            assert(state->scan_y_partial_seq == partial_before);
        } else {
            /* A streak at zero (a checked header confirmed it) starts at one, as it does without a coast. */
            assert(quiet_notes == 1 && quiet_level == DSD_CONTENT_EVIDENCE_PARTIAL);
        }
        quiet_notes_install(0);
        dsd_state_ext_free_all(state);
    }

    /* An end in the coasted superframe's last voice frame, after its last data frame (MMDVM's placement), decodes no
       slow data either, and ends the call. */
    for (int coasted = 0; coasted <= 1; coasted++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        state->dstar_confirmed = 1;
        state->dstar_resync_kind = (uint8_t)(coasted ? DSD_DSTAR_RESYNC_MISSED : DSD_DSTAR_RESYNC_EXACT);
        script_end_pattern(DSTAR_SLOW_DATA_FRAMES * DSTAR_FRAME_DIBITS, -1);
        assert(processDSTAR(opts, state) == 1);
        assert(call_end_calls == 1);
        assert(slow_data_calls == (coasted ? 0 : 1));
    }
}

/* Issue #1124: the word behind an RF header's voice frame 0 counts for the streak only when exact. One that is not
 * there even within the hunt's tolerance is the one missed word the transmission is read on behind: the superframe
 * behind it decodes as ever (the header's own sync placed its grid), but the next missed word is not coasted. */
static void
test_frame_zero_word_missed_behind_a_header_allows_no_coast(void) {
    static const int flips[4] = {12, 14, 17, 20};
    const int word_at = DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME;
    const int slot = word_at + DSTAR_SLOW_DATA_DIBITS_PER_FRAME + DSTAR_SUPERFRAME_DIBITS;
    for (int wrong = 0; wrong <= 4; wrong++) {
        dsd_opts* const opts = fixture_opts();
        dsd_state* const state = fixture_state();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = 1;
        state->dstar_resync_missed = 1; /* of the transmission before: a header begins another */
        script_word_with_flips(word_at, RESYNC_WORD, flips, wrong);
        script_bits(slot, RESYNC_WORD, 24);

        assert(processDSTAR_HD(opts, state) == 1);

        assert(mbe_frame_calls == DSTAR_HEADER_VOICE_FRAMES);
        assert(slow_data_calls == 1);
        assert(state->dstar_confirm_weak_streak == (wrong == 0 ? 1 : 0));
        assert(state->dstar_resync_missed == (wrong == 4 ? 1 : 0));
        assert(expect_calls == 1 && expect_ends_in == 9 && expect_coast == (wrong == 4 ? 0 : 1));
    }

    /* A header whose CRC failed, its frame-zero word not exact: nothing places the next word, unless a CRC in the
       superframe's slow data confirmed the transmission. */
    for (int proves = 0; proves <= 1; proves++) {
        dsd_opts* const opts = fixture_opts();
        dsd_state* const state = fixture_state();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        reset_counters();
        header_decode_soft_result = 0;
        slow_data_proves = proves;
        script_word_with_flips(word_at, RESYNC_WORD, flips, 1);
        script_bits(slot, RESYNC_WORD, 24);
        assert(processDSTAR_HD(opts, state) == proves);
        assert(hand_back_calls == 1 && handed_back == 15 + DSTAR_SLOT_LEAD);
        assert(expect_calls == proves);
        /* With an exact frame-zero word the superframe stands behind an exact word, as behind the hunt's. */
        state_reset(state);
        reset_counters();
        slow_data_proves = 0;
        script_bits(word_at, RESYNC_WORD, 24);
        script_bits(slot, RESYNC_WORD, 24);
        assert(processDSTAR_HD(opts, state) == 0);
        assert(expect_calls == 1 && expect_coast == 0);
    }
    header_decode_soft_result = 1;
}

/* Issue #1124: a slot the decoder reads as the end pattern's start through its 24th symbol is read on, for the end
 * that may follow. That must lose no sync word the hunt would have matched in those symbols: from the 24th on the
 * read stops as soon as the hunt's reading of the last 24 symbols is an exact D-STAR sync word and hands it back as
 * a word, to be scored where it ends. */
static void
test_slot_read_past_its_frame_stops_on_a_sync_word(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    const int slot = DSTAR_SUPERFRAME_DIBITS;

    /* Bit synchronization in the slot and no end behind it (the default stream follows): read on to the fourth wrong
       bit, all of it handed back, no word expected and none coasted. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    script_bits(slot, END_FIRST_24, 24);
    assert(processDSTAR(opts, state) == 1);
    assert(call_end_calls == 0);
    assert(hand_back_calls == 1 && handed_back == 28 && hand_back_pos == slot + 28);
    assert(expect_calls == 0 && word_back_calls == 0);

    /* A new transmission behind a lost end: eleven symbols of its bit synchronization, then its header's sync word,
       which ends 35 symbols into the slot. The read stops there and hands the word back. */
    static const char bit_sync[12] = "31313131313";
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    for (int i = 0; i < 11; i++) {
        stream_script[slot + i] = (int8_t)(bit_sync[i] == '3');
    }
    for (int i = 0; i < 24; i++) {
        stream_script[slot + 11 + i] = (int8_t)(DSTAR_HD[i] == '3');
    }
    assert(processDSTAR(opts, state) == 1);
    assert(call_end_calls == 0);
    assert(hand_back_calls == 1 && word_back_calls == 1 && handed_back == 24 && hand_back_pos == slot + 35);
    assert(expect_calls == 0);

    /* The same on an inverted transmission: the hunt reads the inverted header's signs. */
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    for (int i = 0; i < 11; i++) {
        stream_script[slot + i] = (int8_t)(bit_sync[i] == '3');
    }
    for (int i = 0; i < 24; i++) {
        stream_script[slot + 11 + i] = (int8_t)(DSTAR_HD[i] == '3');
    }
    script_hunt_word(slot + 11, INV_DSTAR_HD);
    assert(processDSTAR(opts, state) == 1);
    assert(hand_back_calls == 1 && word_back_calls == 1 && handed_back == 24 && hand_back_pos == slot + 35);

    /* The hunt reads the exact word in the slot where the decoder's slicer reads four of its symbols the other way,
       towards the pattern's start (a centre off zero): stopped at the 24th symbol, handed back as the word. */
    static const int towards_bit_sync[4] = {12, 14, 16, 22};
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    script_word_with_flips(slot, RESYNC_WORD, towards_bit_sync, 4);
    script_hunt_word(slot, DSTAR_SYNC);
    assert(processDSTAR(opts, state) == 1);
    assert(hand_back_calls == 1 && word_back_calls == 1 && handed_back == 24 && hand_back_pos == slot + 24);

    /* A resynchronization word that arrived early ends inside the slot, where its last bits can pass for the end
       pattern's start (16 symbols early they are three bits from it): the read stops on the symbol the word ends on,
       however few were read, and hands it back as the word. One the read stopped short of is the hunt's to find in
       the symbols handed back: all of them, with the 23 before the slot. */
    int stopped_on_word = 0;
    int left_to_hunt = 0;
    for (int shift = 1; shift <= 46; shift++) {
        /* Each shift on a transmission read as it is sent and on an inverted one, whose word the hunt reads as the
           inverted word's signs. */
        const int inverted = shift > 23;
        const int early = inverted ? shift - 23 : shift;
        const int ends = 24 - early;
        state_reset(state);
        reset_counters();
        state->dstar_confirmed = 1;
        script_bits(slot - early, RESYNC_WORD, 24);
        if (inverted) {
            state->synctype = DSD_SYNC_DSTAR_VOICE_NEG;
            script_hunt_word(slot - early, INV_DSTAR_SYNC);
        }
        /* The symbol the read stops on with no word seen: the first by which neither an end begun in the slot nor
           one begun 24 symbols before it has fewer than four wrong bits; 0 when the word ends first. */
        int probe = 0;
        for (int n = 1; n < ends && probe == 0; n++) {
            int wrong_in_slot = 0;
            int wrong_before = 0;
            for (int i = 0; i < 24 + n; i++) {
                const int end_bit = i < 24 ? (int)((END_FIRST_24 >> (unsigned)(23 - i)) & 1U)
                                           : (int)((END_SECOND_24 >> (unsigned)(47 - i)) & 1U);
                wrong_before += (stream_value(slot - 24 + i) & 1) != end_bit;
                if (i < n) {
                    wrong_in_slot += (stream_value(slot + i) & 1) != end_bit;
                }
            }
            if (wrong_in_slot > 3 && wrong_before > 3) {
                probe = n;
            }
        }
        assert(processDSTAR(opts, state) == 1);
        assert(call_end_calls == 0 && hand_back_calls == 1);
        if (probe == 0) {
            assert(word_back_calls == 1 && handed_back == 24 && hand_back_pos == slot + ends && expect_calls == 0);
            stopped_on_word++;
        } else {
            assert(word_back_calls == 0 && handed_back == probe + DSTAR_SLOT_LEAD && hand_back_pos == slot + probe);
            assert(expect_calls == 1);
            left_to_hunt++;
        }
        assert(early != 16 || probe == 0);
        assert(early < 20 || probe == 0);
    }
    assert(stopped_on_word >= 10 && left_to_hunt >= 10);

    /* Only this transmission's own word, in the polarity it is read in, is taken where it ends inside the data
       frame: a header's sync word or the other polarity's word there is the voice frame's last bits and the frame's
       first by chance (a clean signal would lose two superframes to it), and the read goes on as if it were not
       there. */
    static const char* const chance_words[3] = {INV_DSTAR_HD, DSTAR_HD, INV_DSTAR_SYNC};
    for (int k = 0; k < 3; k++) {
        for (int ends = 1; ends <= 23; ends += 11) {
            state_reset(state);
            reset_counters();
            state->dstar_confirmed = 1;
            script_bits(slot, RESYNC_WORD, 24);
            script_hunt_word(slot + ends - 24, chance_words[k]);
            assert(processDSTAR(opts, state) == 1);
            assert(word_back_calls == 0 && hand_back_calls == 1 && expect_calls == 1);
            assert(handed_back == 15 + DSTAR_SLOT_LEAD && hand_back_pos == slot + 15);
        }
        /* The same where the read gets as far as the chance word's last symbol: the frame holds bit synchronization
           as the decoder reads it, so it is read through to the fourth wrong bit behind it. */
        for (int ends = 1; ends <= 23; ends++) {
            state_reset(state);
            reset_counters();
            state->dstar_confirmed = 1;
            script_bits(slot, END_FIRST_24, 24);
            script_hunt_word(slot + ends - 24, chance_words[k]);
            assert(processDSTAR(opts, state) == 1);
            assert(call_end_calls == 0 && word_back_calls == 0 && hand_back_calls == 1 && expect_calls == 0);
            assert(handed_back == 28 && hand_back_pos == slot + 28);
        }
    }

    /* A symbol capture is matched as captures were before: an exact word that ends on the slot's first symbol stops
       nothing, and that symbol goes back as before. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
    reset_counters();
    state->dstar_confirmed = 1;
    script_bits(slot - 23, RESYNC_WORD, 24);
    assert(processDSTAR(opts, state) == 1);
    assert(word_back_calls == 0 && hand_back_calls == 1 && handed_back == 1 && expect_calls == 0);
    DSD_MEMSET(opts, 0, sizeof(*opts));

    /* A header's sync word 13 symbols early is the one word an end begun before the slot is still within three bits
       of where the word ends (behind the bit synchronization that precedes a header). The end is read out; when
       it does not complete, the word is behind the read, as it was for the exact hunt before, which never saw a
       word that begins before the slot. */
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    script_bits(slot - 24, END_FIRST_24, 24);
    for (int i = 0; i < 24; i++) {
        stream_script[slot - 13 + i] = (int8_t)(DSTAR_HD[i] == '3');
    }
    assert(processDSTAR(opts, state) == 1);
    assert(call_end_calls == 0 && word_back_calls == 0 && hand_back_calls == 1);

    /* Without the hunt's exact word there, that slot is read on and expects nothing. */
    state_reset(state);
    reset_counters();
    state->dstar_confirmed = 1;
    script_word_with_flips(slot, RESYNC_WORD, towards_bit_sync, 4);
    assert(processDSTAR(opts, state) == 1);
    assert(hand_back_calls == 1 && handed_back > 24 && expect_calls == 0 && word_back_calls == 0);
}

/* Issue #1124: the stream a D-STAR read takes its symbols from can skip with no carrier boundary and no interruption
 * (a TCP PCM input that reconnected, an I/Q replay loop restarting on the same centre): the symbol clock's epoch
 * moves. Frames read across it are no continuation: from the frame the break cut, nothing is played or decoded,
 * nothing goes back to the hunt, and the transmission ends there, with its confirmation, its streak and what it was
 * assembling, since no carrier boundary follows to end it. A word of the new stream then starts from nothing. */
static void
test_read_across_a_stream_break_is_dropped_and_retires_the_transmission(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    /* In a voice frame, in a data frame, in the last voice frame, in the slot. */
    static const int breaks[4] = {
        (5 * DSTAR_FRAME_DIBITS) + 30,
        (5 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
        (DSTAR_SLOW_DATA_FRAMES * DSTAR_FRAME_DIBITS) + 5,
        DSTAR_SUPERFRAME_DIBITS + 3,
    };
    static const int played[4] = {5, 6, 20, 21};
    for (int confirmed = 0; confirmed <= 1; confirmed++) {
        for (int b = 0; b < 4; b++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            state_reset(state);
            opts->floating_point = 1;
            opts->pulse_digi_out_channels = 1;
            reset_counters();
            capture_close_calls = 0;
            g_voice_ends = 0;
            state->dstar_confirmed = (uint8_t)confirmed;
            state->dstar_tx_seq = 7U;
            script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            stream_break_at = breaks[b];

            assert(processDSTAR(opts, state) == 0);

            assert(state->carrier_seq == 0U && state->input_interrupted == 0);
            /* The read stops on the first symbol of the new stream: what follows it is the hunt's. */
            assert(stream_pos == breaks[b] + 1);
            assert(mbe_frame_calls == (confirmed ? played[b] : 0));
            /* The slow data was whole before a break in the slot, and decoded. */
            assert(slow_data_calls == (b == 3 ? 1 : 0));
            assert(hand_back_calls == 0 && expect_calls == 0);
            /* The call on the slot ends as on a teardown, which the next call does not resume, and its capture
               closes: what the new stream plays is neither's. */
            assert(call_end_calls == 1 && call_end_reason == (int)DSD_CALL_END_EXPLICIT);
            assert(capture_close_calls == 1);
            assert(g_voice_ends == capture_close_calls);
            assert(state->dstar_confirmed == 0 && state->dstar_confirm_weak_streak == 0);
            assert(state->dstar_tx_seq == 8U);

            /* The next word, of the stream that follows, is a first one. */
            reset_counters();
            assert(processDSTAR(opts, state) == 0);
            assert(mbe_frame_calls == 0);
            assert(state->dstar_confirm_weak_streak == 1);
        }
    }

    /* Behind a header: in the header, in voice frame 0, in the word's data frame, in the superframe. */
    static const int header_breaks[4] = {
        300,
        DSTAR_HEADER_DIBITS + 30,
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
        DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS + (3 * DSTAR_FRAME_DIBITS) + 30,
    };
    static const int header_played[4] = {0, 0, 1, 4};
    for (int b = 0; b < 4; b++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = 1;
        script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
        stream_break_at = header_breaks[b];

        assert(processDSTAR_HD(opts, state) == 0);

        /* A header the break cut decodes nothing; one read whole before it confirmed the frames that played. */
        assert(header_decode_soft_calls == (b == 0 ? 0 : 1));
        assert(mbe_frame_calls == header_played[b]);
        assert(slow_data_calls == 0);
        assert(hand_back_calls == 0);
        assert(state->dstar_confirmed == 0 && state->dstar_confirm_weak_streak == 0);
    }
}

/* Issue #1124: the stream can also break while the hunt reads, between two D-STAR reads. The read that begins on
 * another stream than the last one ended on retires the transmission first: its call and capture end, and the word the
 * hunt matched on the new stream is a first one, whatever the old stream had confirmed. */
static void
test_read_that_begins_on_another_stream_retires_the_transmission(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int header = 0; header <= 1; header++) {
        (void)run_superframe(opts, state, 1, 2, DSD_DSTAR_RESYNC_EXACT);
        assert(mbe_frame_calls == DSTAR_VOICE_FRAMES && state->dstar_confirmed == 1);
        assert(expect_calls == 1 && expect_coast == 1);
        const uint32_t tx = state->dstar_tx_seq;

        /* The same stream: the transmission goes on. */
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        assert(processDSTAR(opts, state) == 1);
        assert(call_end_calls == 0 && state->dstar_tx_seq == tx);

        /* A reconnect or a loop restart while the hunt read: the epoch moved between the two reads. */
        state->symbol_clock_epoch++;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        header_decode_soft_result = 0;
        if (header) {
            script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
            script_bits(DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS + DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            assert(processDSTAR_HD(opts, state) == 0);
        } else {
            script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            assert(processDSTAR(opts, state) == 0);
        }
        assert(call_end_calls == 1 && call_end_reason == (int)DSD_CALL_END_EXPLICIT);
        assert(capture_close_calls == 1);
        assert(g_voice_ends == capture_close_calls);
        assert(mbe_frame_calls == 0 && voice_play_calls == 0);
        assert(state->dstar_confirmed == 0 && state->dstar_confirm_weak_streak == 1);
        /* Behind its exact word the place of the next is known, and nothing is coasted. */
        assert(expect_calls == 1 && expect_coast == 0);

        /* The input replaced (dsd_opts::pcm_input_generation, which the symbol clock follows) does the same. */
        state->dstar_confirmed = 1;
        state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        state->symbol_clock_input++;
        reset_counters();
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        assert(processDSTAR(opts, state) == 0);
        assert(call_end_calls == 1 && mbe_frame_calls == 0);

        /* A gap the engine acted on (its stream-gap boundary ends the calls as on a sync loss, which the same call
           resumes inside the healing window, forgets the confirmation and moves the epoch) is the engine's: the read
           behind it ends no call and closes no capture. */
        state->dstar_confirmed = 1;
        state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        reset_counters();
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        assert(processDSTAR(opts, state) == 1);
        dstar_confirm_reset(state);
        state->symbol_clock_epoch++;
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        header_decode_soft_result = 0;
        if (header) {
            script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
            script_bits(DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS + DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            (void)processDSTAR_HD(opts, state);
        } else {
            script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            (void)processDSTAR(opts, state);
        }
        assert(call_end_calls == 0 && capture_close_calls == 0);
    }
    header_decode_soft_result = 1;
}

/* Issue #1124: a coasted superframe is read where an exact hunt would be hunting, so an exact D-STAR sync word in the
 * hunt's reading of it stops the read on the word's last symbol, wherever in a voice or data frame that is, and the
 * word goes back to be scored: the header of a transmission that began behind a lost end, or a resynchronization
 * word off the grid the coast assumed. The frame it ended in is not played. A superframe behind a word reads on, as
 * it always did. */
static void
test_coasted_superframe_stops_on_an_exact_sync_word(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    static const char* const words[4] = {DSTAR_HD, INV_DSTAR_HD, DSTAR_SYNC, INV_DSTAR_SYNC};
    /* The word ends inside a voice frame, on a voice frame's last symbol, inside a data frame, on its last symbol. */
    static const int ends[4] = {
        (3 * DSTAR_FRAME_DIBITS) + 40,
        (3 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME,
        (3 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
        4 * DSTAR_FRAME_DIBITS,
    };
    static const int played[4] = {3, 3, 4, 4};
    for (int coasted = 0; coasted <= 1; coasted++) {
        for (int k = 0; k < 4; k++) {
            for (int e = 0; e < 4; e++) {
                DSD_MEMSET(opts, 0, sizeof(*opts));
                state_reset(state);
                opts->floating_point = 1;
                opts->pulse_digi_out_channels = 1;
                reset_counters();
                state->dstar_confirmed = 1;
                state->dstar_resync_kind = (uint8_t)(coasted ? DSD_DSTAR_RESYNC_MISSED : DSD_DSTAR_RESYNC_EXACT);
                script_hunt_word(ends[e] - 24, words[k]);

                assert(processDSTAR(opts, state) == 1);

                assert(call_end_calls == 0 && state->dstar_confirmed == 1);
                if (coasted) {
                    assert(word_back_calls == 1 && hand_back_calls == 1 && handed_back == 24);
                    assert(hand_back_pos == ends[e] && stream_pos == ends[e]);
                    assert(mbe_frame_calls == played[e] && voice_play_calls == played[e]);
                    assert(slow_data_calls == 0 && expect_calls == 0);
                } else {
                    assert(word_back_calls == 0 && mbe_frame_calls == DSTAR_VOICE_FRAMES);
                    assert(slow_data_calls == 1);
                }
            }
        }
    }

    /* The same in the data frame behind the coasted superframe, where the next word is due: a word that ends on its
       first symbols began in the last voice frame, which the exact hunt would have been reading. Any of the four is
       taken there (behind a word, only the transmission's own: test_slot_read_past_its_frame_stops_on_a_sync_word()).
       The frame's symbols are bit synchronization where the word ends late in it, so the read gets that far. */
    const int slot = DSTAR_SUPERFRAME_DIBITS;
    static const int slot_ends[4] = {1, 3, 12, 23};
    for (int k = 0; k < 4; k++) {
        for (int e = 0; e < 4; e++) {
            state_reset(state);
            reset_counters();
            state->dstar_confirmed = 1;
            state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_MISSED;
            if (slot_ends[e] > 3) {
                script_bits(slot, END_FIRST_24, 24);
            }
            script_hunt_word(slot + slot_ends[e] - 24, words[k]);

            assert(processDSTAR(opts, state) == 1);

            assert(call_end_calls == 0 && mbe_frame_calls == DSTAR_VOICE_FRAMES && slow_data_calls == 0);
            assert(word_back_calls == 1 && hand_back_calls == 1 && handed_back == 24 && expect_calls == 0);
            assert(hand_back_pos == slot + slot_ends[e] && stream_pos == slot + slot_ends[e]);
        }
    }

    /* A header's sync word 13 symbols early, behind its bit synchronization, is within three bits of an end that
       began 24 symbols before the data frame. Behind a word that end is read out; behind a coasted superframe the
       exact word wins, as it did for the exact hunt. */
    for (int coasted = 0; coasted <= 1; coasted++) {
        state_reset(state);
        reset_counters();
        state->dstar_confirmed = 1;
        state->dstar_resync_kind = (uint8_t)(coasted ? DSD_DSTAR_RESYNC_MISSED : DSD_DSTAR_RESYNC_EXACT);
        script_bits(slot - 24, END_FIRST_24, 24);
        for (int i = 0; i < 24; i++) {
            stream_script[slot - 13 + i] = (int8_t)(DSTAR_HD[i] == '3');
        }

        assert(processDSTAR(opts, state) == 1);

        assert(call_end_calls == 0 && hand_back_calls == 1);
        if (coasted) {
            assert(word_back_calls == 1 && handed_back == 24 && hand_back_pos == slot + 11);
        } else {
            assert(word_back_calls == 0);
        }
    }
}

/* Issue #1124: a transmission entered late earns its place and its coast with words of its own, on a transmission
 * that is not the state's first: an exact word (the place of the next is known), a word within the tolerance there
 * (the second in a row: confirmed, by this transmission), a missed word (coasted), a second missed word (not). */
static void
test_late_entry_earns_the_coast_with_its_own_words(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    opts->floating_point = 1;
    opts->pulse_digi_out_channels = 1;
    state->dstar_tx_seq = 7U;
    static const int kinds[4] = {
        DSD_DSTAR_RESYNC_EXACT,
        DSD_DSTAR_RESYNC_TOLERANT,
        DSD_DSTAR_RESYNC_MISSED,
        DSD_DSTAR_RESYNC_EXACT,
    };
    static const int holds[4] = {0, 1, 1, 1};
    static const int coast[4] = {0, 1, 0, 1};
    /* The second word in a row confirms the transmission as its superframe begins, which plays. */
    static const int frames[4] = {0, DSTAR_VOICE_FRAMES, DSTAR_VOICE_FRAMES, DSTAR_VOICE_FRAMES};
    for (int step = 0; step < 4; step++) {
        reset_counters();
        state->dstar_resync_kind = (uint8_t)kinds[step];
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        (void)processDSTAR(opts, state);
        assert(state->dstar_tx_seq == 7U);
        assert(dstar_confirm_holds_for_tx(state) == holds[step]);
        assert(mbe_frame_calls == frames[step]);
        /* The place is known at every step; the coast, once the transmission's own words confirmed it, and not
           behind a word that was missed. */
        assert(expect_calls == 1 && expect_coast == coast[step]);
    }
}

/* A break in the stream that comes with an input interruption is the engine's to act on first: the read is dropped
 * and ends nothing. If the engine's pass forgot the transmission (a stream gap: the calls ended as on a sync loss),
 * the next read ends nothing either; if it left the transmission standing, the next read retires it, though the read
 * itself begins and ends on the new stream. */
static void
test_stream_break_with_an_interruption_is_left_to_the_engine_first(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    for (int engine_forgot = 0; engine_forgot <= 1; engine_forgot++) {
        (void)run_superframe(opts, state, 1, 2, DSD_DSTAR_RESYNC_EXACT);
        state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        const uint32_t tx = state->dstar_tx_seq;

        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        stream_break_at = (5 * DSTAR_FRAME_DIBITS) + 30;
        interrupt_at = stream_break_at;
        assert(processDSTAR(opts, state) == 0);
        assert(mbe_frame_calls == 5 && hand_back_calls == 0);
        assert(call_end_calls == 0 && capture_close_calls == 0);
        assert(state->dstar_confirmed == 1 && state->dstar_tx_seq == tx);

        /* The engine loop takes the interruption up. */
        state->input_interrupted = 0;
        if (engine_forgot) {
            dstar_confirm_reset(state);
        }
        reset_counters();
        capture_close_calls = 0;
        g_voice_ends = 0;
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        assert(processDSTAR(opts, state) == 0);
        if (engine_forgot) {
            assert(call_end_calls == 0 && capture_close_calls == 0);
        } else {
            assert(call_end_calls == 1 && call_end_reason == (int)DSD_CALL_END_EXPLICIT);
            assert(capture_close_calls == 1 && mbe_frame_calls == 0);
        }
        assert(state->dstar_confirmed == 0);

        /* And the one after it reads on the stream that is now the transmission's. */
        reset_counters();
        script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
        (void)processDSTAR(opts, state);
        assert(call_end_calls == 0);
    }

    /* Behind a header whose CRC passed, in voice frame 0: the read validated nothing on either stream, whatever the
       header's CRC said, and the transmission the header opened is retired by the next read. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    state_reset(state);
    opts->floating_point = 1;
    opts->pulse_digi_out_channels = 1;
    reset_counters();
    capture_close_calls = 0;
    g_voice_ends = 0;
    header_decode_soft_result = 1;
    stream_break_at = DSTAR_HEADER_DIBITS + 30;
    interrupt_at = stream_break_at;
    assert(processDSTAR_HD(opts, state) == 0);
    assert(header_decode_soft_calls == 1 && mbe_frame_calls == 0);
    assert(call_end_calls == 0 && state->dstar_confirmed == 1);
    state->input_interrupted = 0;
    reset_counters();
    script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
    assert(processDSTAR(opts, state) == 0);
    assert(call_end_calls == 1 && call_end_reason == (int)DSD_CALL_END_EXPLICIT);
    assert(state->dstar_confirmed == 0 && mbe_frame_calls == 0);
}

/* Issue #1124: a reader whose input has ended returns with no symbol committed and no interruption raised. A frame
 * any of whose reads committed none is no frame of the transmission: it is not played, its slow data is not decoded
 * and nothing goes back to the hunt, in a superframe behind a word, in a coasted one and behind a header alike. The
 * transmission is not retired: the input's end is the engine's to act on. */
static void
test_frames_read_past_the_inputs_end_are_dropped(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    /* In a voice frame, in a data frame, in the last voice frame, in the data frame behind it. */
    static const int ends[4] = {
        (5 * DSTAR_FRAME_DIBITS) + 30,
        (5 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
        (DSTAR_SLOW_DATA_FRAMES * DSTAR_FRAME_DIBITS) + 5,
        DSTAR_SUPERFRAME_DIBITS + 2,
    };
    static const int played[4] = {5, 6, 20, 21};
    for (int kind = DSD_DSTAR_RESYNC_EXACT; kind <= 3 * DSD_DSTAR_RESYNC_MISSED + 2; kind++) {
        /* Each way of entering the superframe, with a headless input (no symbol committed past its end), with one
           that has a fallback (zeros committed, the fallback pending) and with a symbol file (an erasure committed,
           the exit flag raised). */
        const int how = kind / (DSD_DSTAR_RESYNC_MISSED + 1);
        const int fallback = how == 1;
        const int entered = kind % (DSD_DSTAR_RESYNC_MISSED + 1);
        for (int e = 0; e < 4; e++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            state_reset(state);
            opts->floating_point = 1;
            opts->pulse_digi_out_channels = 1;
            reset_counters();
            state->dstar_confirmed = 1;
            state->dstar_resync_kind = (uint8_t)entered;
            script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            if (fallback) {
                fallback_from = ends[e];
            } else if (how == 2) {
                exit_from = ends[e];
            } else {
                uncommitted_from = ends[e];
            }

            assert(processDSTAR(opts, state) == 1);

            assert(mbe_frame_calls == played[e] && voice_play_calls == played[e]);
            /* The read stops on the first symbol the input did not supply. */
            assert(stream_pos == ends[e] + 1);
            /* The slow data was whole when the input ended in the data frame behind the superframe; a coasted
               superframe decodes none either way. */
            assert(slow_data_calls == ((e == 3 && entered != DSD_DSTAR_RESYNC_MISSED) ? 1 : 0));
            assert(hand_back_calls == 0 && expect_calls == 0);
            assert(call_end_calls == 0 && state->dstar_confirmed == 1);
        }
    }

    /* The whole of a coasted superframe after the input's end: nothing of it is played, either way. */
    for (int fallback = 0; fallback <= 1; fallback++) {
        state_reset(state);
        reset_counters();
        state->dstar_confirmed = 1;
        state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_MISSED;
        if (fallback) {
            fallback_from = 0;
        } else {
            uncommitted_from = 0;
        }
        assert(processDSTAR(opts, state) == 1);
        assert(mbe_frame_calls == 0 && slow_data_calls == 0 && hand_back_calls == 0);
    }

    /* Behind a header: an end inside the header decodes nothing; one in voice frame 0 or its word's data frame plays
       no more than was read whole. */
    static const int header_ends[3] = {
        400,
        DSTAR_HEADER_DIBITS + 30,
        DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME + 10,
    };
    static const int header_played[3] = {0, 0, 1};
    for (int fallback = 0; fallback <= 1; fallback++) {
        for (int e = 0; e < 3; e++) {
            state_reset(state);
            reset_counters();
            header_decode_soft_result = 1;
            if (fallback) {
                fallback_from = header_ends[e];
            } else {
                uncommitted_from = header_ends[e];
            }
            assert(processDSTAR_HD(opts, state) == (e == 0 ? 0 : 1));
            assert(header_decode_soft_calls == (e == 0 ? 0 : 1));
            assert(mbe_frame_calls == header_played[e]);
            assert(slow_data_calls == 0 && hand_back_calls == 0);
        }
    }
}

/* Issue #1124: a header begins another transmission and leaves the confirmation standing (issue #890: the voice
 * behind a header whose CRC failed plays on it). That confirmation is the transmission before's: until this one earns
 * its own, by a CRC or by its words, no place is told for its next word and no missed one is coasted. */
static void
test_confirmation_of_the_transmission_before_places_and_coasts_nothing(void) {
    dsd_opts* const opts = fixture_opts();
    dsd_state* const state = fixture_state();
    static const int one_wrong[1] = {12};
    const int word_at = DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME;
    const int slot = word_at + DSTAR_SLOW_DATA_DIBITS_PER_FRAME + DSTAR_SUPERFRAME_DIBITS;
    for (int exact = 0; exact <= 1; exact++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        state_reset(state);
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        reset_counters();
        /* A transmission whose end was lost stands confirmed, by its words: its streak runs on across the header
           (issue #890), and is not the next transmission's. */
        state->dstar_confirmed = 1;
        state->dstar_confirmed_tx_seq = state->dstar_tx_seq;
        state->dstar_confirm_weak_streak = 2;
        state->dstar_tx_weak_words = 2;
        assert(dstar_confirm_holds_for_tx(state) == 1);
        header_decode_soft_result = 0;
        script_word_with_flips(word_at, RESYNC_WORD, one_wrong, exact ? 0 : 1);
        script_bits(slot, RESYNC_WORD, 24);

        assert(processDSTAR_HD(opts, state) == 0);

        /* The voice plays, as before. */
        assert(mbe_frame_calls == DSTAR_HEADER_VOICE_FRAMES);
        assert(state->dstar_confirmed == 1 && dstar_confirm_holds_for_tx(state) == 0);
        assert(hand_back_calls == 1 && handed_back == 15 + DSTAR_SLOT_LEAD);
        if (exact) {
            /* Behind an exact frame-zero word the next word's place is known, as behind the hunt's; no coast. */
            assert(expect_calls == 1 && expect_coast == 0);
        } else {
            assert(expect_calls == 0);
        }

        /* Its own words earn it: two in a row of this transmission. Behind the exact frame-zero word the superframe
           above was the first; behind the damaged one the streak broke, and two more are wanted. */
        for (int more = exact ? 1 : 2; more > 0; more--) {
            reset_counters();
            state->dstar_resync_kind = (uint8_t)DSD_DSTAR_RESYNC_EXACT;
            script_bits(DSTAR_SUPERFRAME_DIBITS, RESYNC_WORD, 24);
            assert(processDSTAR(opts, state) == 1);
            assert(dstar_confirm_holds_for_tx(state) == (more == 1 ? 1 : 0));
            assert(expect_calls == 1 && expect_coast == (more == 1 ? 1 : 0));
        }
    }
    header_decode_soft_result = 1;
}

/* Issue #890 (gate): the end pattern ends the transmission's confirmation with it. After a confirmed call's end, one
 * resynchronization word matched before the carrier drops (a stray match, or the next transmission joined late) plays
 * none of its 21 voice frames and reports unconfirmed: the next transmission earns its own confirmation. Behind an RF
 * header the header's own CRC confirms it again. */
static void
test_end_pattern_clears_the_transmission_confirmation(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();
    state.dstar_confirmed = 1;
    script_end_pattern((4 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME, -1);
    assert(processDSTAR(&opts, &state) == 1);
    assert(call_end_calls == 1);

    reset_counters();
    assert(processDSTAR(&opts, &state) == 0);
    assert(mbe_frame_calls == 0);
    assert(voice_play_calls == 0);
    assert(state.dstar_confirm_weak_streak == 1);

    /* An end right behind a header (voice frame 0, then the pattern on the word's frame) clears it as well. */
    state_reset(&state);
    reset_counters();
    header_decode_soft_result = 1;
    script_end_pattern(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, -1);
    assert(processDSTAR_HD(&opts, &state) == 1);
    assert(mbe_frame_calls == 1);
    assert(state.dstar_confirmed == 0);
    reset_counters();
    assert(processDSTAR(&opts, &state) == 0);
    assert(mbe_frame_calls == 0);
}

/* Issue #890 (gate): an end that begins in the next superframe's voice frame 0, after all 20 data frames (MMDVM's
 * placement, and 24 symbols into that frame), leaves the slow data whole and read on this carrier: it decodes before the
 * call ends, so a header, message or position in it is not lost. An end that holds the 20th data frame (JARL's
 * placement there) leaves it partial: dropped. */
static void
test_end_after_the_last_data_frame_decodes_the_slow_data(void) {
    const int voice_zero = 20 * DSTAR_FRAME_DIBITS;
    static const int starts[3] = {
        (20 * DSTAR_FRAME_DIBITS),                                /* on voice frame 0 */
        (20 * DSTAR_FRAME_DIBITS) + 24,                           /* 24 symbols into it */
        (19 * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME, /* on the 20th data frame */
    };
    static const int decoded[3] = {1, 1, 0};
    for (int c = 0; c < 3; c++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        state.dstar_confirmed = 1;
        script_end_pattern(starts[c], -1);

        assert(processDSTAR(&opts, &state) == 1);

        assert(stream_pos == starts[c] + 48);
        assert(stream_pos <= voice_zero + DSTAR_VOICE_DIBITS_PER_FRAME);
        assert(slow_data_calls == decoded[c]);
        if (decoded[c]) {
            assert_slow_data_follows_each_voice_frame(0);
        }
        /* Voice frame 0 held the pattern: it never plays. */
        assert(mbe_frame_calls == DSTAR_VOICE_FRAMES - 1);
        assert(call_end_calls == 1);
        /* The slow data decoded while the transmission was still its own: before the end cleared it. */
        assert(state.dstar_confirmed == 0);
    }
}

/* Issue #890 (gate r2): a carrier boundary inside any data frame of the superframe behind a header (the 20th among
 * them) drops the read at that frame's end: the voice frame after it, which is the new carrier's, is not read, so a
 * sync in it stays the hunt's; nothing more plays, the slow data is dropped and nothing goes back to the hunt. */
static void
test_header_led_superframe_split_in_a_data_frame_stops_there(void) {
    static const int frames[2] = {5, 19};
    for (int f = 0; f < 2; f++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = 1;
        const int superframe = DSTAR_HEADER_DIBITS + DSTAR_FRAME_DIBITS;
        boundary_at = superframe + (frames[f] * DSTAR_FRAME_DIBITS) + DSTAR_VOICE_DIBITS_PER_FRAME + 10;

        assert(processDSTAR_HD(&opts, &state) == 1);

        assert(state.carrier_seq == 1U);
        /* Voice frame 0 and the superframe's voice frames up to the cut data frame. */
        assert(mbe_frame_calls == frames[f] + 2);
        assert(soft_symbol_calls == DSTAR_HEADER_DIBITS + ((frames[f] + 2) * DSTAR_VOICE_DIBITS_PER_FRAME));
        assert(stream_pos == superframe + ((frames[f] + 1) * DSTAR_FRAME_DIBITS));
        assert(slow_data_calls == 0);
        assert(hand_back_calls == 0);
    }
}

/* Issue #890 (gate r2): behind an RF header that failed its CRC, a header rebroadcast whose CRC passes in the
 * superframe's slow data proves the read: processDSTAR_HD() reports it productive, as processDSTAR() would. The
 * resynchronization word does not, nor a weak streak it completes, which confirms the audio without checking content. */
static void
test_failed_header_read_is_productive_on_checked_slow_data_only(void) {
    for (int c = 0; c < 2; c++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        state_reset(&state);
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        reset_counters();
        header_decode_soft_result = 0;
        script_bits(DSTAR_HEADER_DIBITS + DSTAR_VOICE_DIBITS_PER_FRAME, RESYNC_WORD, 24);
        if (c == 0) {
            slow_data_proves = 1;
        } else {
            /* The superframe before ended on its word alone: this one's word completes the streak. */
            state.dstar_confirm_weak_streak = 1;
        }

        const int verdict = processDSTAR_HD(&opts, &state);

        assert(state.dstar_confirmed == 1);
        assert(verdict == (c == 0 ? 1 : 0));
    }
    header_decode_soft_result = 1;
}

/* Issue #890 D4: a header whose CRC passed reports the transmission to trunk scan's policy table, once, with its own
   checked DATA flag (voice, then data); one that failed reports nothing, and the
   resynchronization words' streak never reports, however long it runs. */
static void
test_only_a_checked_header_reports_to_trunk_scan(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state_reset(&state);
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_counters();
    dsd_test_scan_activity_reset();
    header_decode_soft_result = 1;
    assert(processDSTAR_HD(&opts, &state) == 1);
    assert(g_test_scan_activity.count == 1 && DSD_SYNC_IS_DSTAR(g_test_scan_activity.protocol));
    assert(g_test_scan_activity.last.known == (DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED));
    assert(g_test_scan_activity.last.data_call == 0U && g_test_scan_activity.last.encrypted == 0U);
    /* A data header: its own CRC-checked DATA flag, whatever the call state holds (here no D-STAR call at all). */
    reset_counters();
    dsd_test_scan_activity_reset();
    call_protocol = DSD_SYNC_YSF_POS;
    header_decode_soft_data_flag = 1;
    assert(processDSTAR_HD(&opts, &state) == 1);
    assert(g_test_scan_activity.count == 1 && (g_test_scan_activity.last.known & DSD_SCAN_ACTIVITY_KNOWN_DATA)
           && g_test_scan_activity.last.data_call == 1U);
    header_decode_soft_data_flag = 0;
    call_protocol = DSD_SYNC_DSTAR_VOICE_POS;
    reset_counters();
    dsd_test_scan_activity_reset();
    header_decode_soft_result = 0;
    assert(processDSTAR_HD(&opts, &state) == 0);
    assert(g_test_scan_activity.count == 0);
    header_decode_soft_result = 1;
    dstar_confirm_reset(&state);
    for (int superframe = 0; superframe < 4; superframe++) {
        reset_counters();
        (void)processDSTAR(&opts, &state);
    }
    assert(state.dstar_confirmed == 1);
    assert(g_test_scan_activity.count == 0);
}

int
main(void) {
    test_voice_process_without_telemetry();
    test_voice_process_with_telemetry_attached();
    test_header_process_captures_header_then_voice();
    test_header_process_reports_the_header_crc_verdict();
    test_voice_process_confirms_on_the_second_superframe();
    test_passing_header_confirms_the_voice_frame_behind_it();
    test_failed_header_leaves_the_transmission_pending();
    test_voice_superframe_split_by_a_carrier_boundary_is_dropped();
    test_voice_superframe_cut_by_an_input_interruption_is_dropped();
    test_header_cut_by_an_input_interruption_decodes_nothing();
    test_header_split_by_a_carrier_boundary_decodes_nothing();
    test_every_header_forgets_a_half_collected_dprs_record();
    test_header_entry_reads_voice_zero_and_the_word_first();
    test_end_pattern_ends_the_call_at_an_ordinary_position();
    test_end_pattern_within_three_bits_ends_the_call();
    test_end_pattern_ends_the_call_behind_a_header();
    test_end_pattern_at_the_hand_back_position();
    test_wrong_bits_in_an_end_on_the_hand_back_frame();
    test_wrong_second_half_after_the_hand_back_frame();
    test_header_led_read_split_by_a_carrier_boundary_drops_what_follows();
    test_end_pattern_within_three_bits_ends_the_call_behind_a_header();
    test_slot_read_says_where_the_next_word_ends();
    test_coasted_superframe_plays_and_proves_nothing();
    test_frame_zero_word_missed_behind_a_header_allows_no_coast();
    test_slot_read_past_its_frame_stops_on_a_sync_word();
    test_read_across_a_stream_break_is_dropped_and_retires_the_transmission();
    test_read_that_begins_on_another_stream_retires_the_transmission();
    test_stream_break_with_an_interruption_is_left_to_the_engine_first();
    test_coasted_superframe_stops_on_an_exact_sync_word();
    test_late_entry_earns_the_coast_with_its_own_words();
    test_frames_read_past_the_inputs_end_are_dropped();
    test_confirmation_of_the_transmission_before_places_and_coasts_nothing();
    test_end_pattern_clears_the_transmission_confirmation();
    test_end_after_the_last_data_frame_decodes_the_slow_data();
    test_header_led_superframe_split_in_a_data_frame_stops_there();
    test_failed_header_read_is_productive_on_checked_slow_data_only();
    test_only_a_checked_header_reports_to_trunk_scan();
    fixture_free();
    printf("DSTAR_PROCESS: OK\n");
    return 0;
}
