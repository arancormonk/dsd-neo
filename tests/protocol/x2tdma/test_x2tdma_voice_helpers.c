// SPDX-License-Identifier: ISC
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-signed-char-misuse,cert-str34-c,bugprone-suspicious-include)
/*
 * Focused coverage for X2-TDMA voice slot state, signaling, and AMBE dispatch.
 */

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "x2tdma_frame.h"

static int g_get_queue[2048];
static int g_get_len;
static int g_get_pos;
static int g_skip_calls;
static int g_skip_total;
static int g_mbe_calls;
static int g_hard_calls;
/* Every frame the soft vocoder entry point received: its bits and each bit's confidence. */
static dsd_vocoder_soft_bit g_mbe_frames[32][4][24];
/* The soft metric getDibitSoft() gives each stream dibit, by queue position; unset ones weigh 255. */
static dsd_dibit_soft_t g_get_soft[2048];
static int g_get_soft_set;
/* The queue position of each dibit getDibitSoft() gave, in the order it gave them. */
static int g_soft_read_pos[2048];
static int g_soft_reads;
static int g_play_calls[2];
/* The read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); -1 for none. */
static int g_boundary_at = -1;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; -1 for none. */
static int g_interrupt_at = -1;

static void
reset_stubs(void) {
    g_interrupt_at = -1;
    DSD_MEMSET(g_get_queue, 0, sizeof(g_get_queue));
    DSD_MEMSET(g_mbe_frames, 0, sizeof(g_mbe_frames));
    DSD_MEMSET(g_get_soft, 0, sizeof(g_get_soft));
    g_get_soft_set = 0;
    DSD_MEMSET(g_soft_read_pos, 0, sizeof(g_soft_read_pos));
    g_soft_reads = 0;
    g_hard_calls = 0;
    DSD_MEMSET(g_play_calls, 0, sizeof(g_play_calls));
    g_get_len = 0;
    g_get_pos = 0;
    g_skip_calls = 0;
    g_skip_total = 0;
    g_mbe_calls = 0;
    g_boundary_at = -1;
}

static int
dibit_for_sync_char(char ch, int inverted) {
    const int decoded = (ch == '3') ? 2 : 0;
    return inverted ? (decoded ^ 2) : decoded;
}

static void
append_dibit(int dibit) {
    assert(g_get_len < (int)(sizeof(g_get_queue) / sizeof(g_get_queue[0])));
    g_get_queue[g_get_len++] = dibit;
}

static void
append_zeros(int count) {
    for (int i = 0; i < count; i++) {
        append_dibit(0);
    }
}

static void
append_sync(const char sync[25], int inverted) {
    for (int i = 0; i < 24; i++) {
        append_dibit(dibit_for_sync_char(sync[i], inverted));
    }
}

int
get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)out_analog_signal;
    if (g_boundary_at >= 0 && g_get_pos == g_boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (g_interrupt_at >= 0 && g_get_pos == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    assert(g_get_pos >= 0 && g_get_pos < g_get_len);
    if (state != NULL) {
        state->symbolcnt++;
    }
    return g_get_queue[g_get_pos++];
}

/* The stream's next dibit, as digitize() returned it, with the soft metric the slicer measured for it. */
int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    const int pos = g_get_pos;
    const int dibit = get_dibit_and_analog_signal(opts, state, NULL);
    if (g_soft_reads < (int)(sizeof(g_soft_read_pos) / sizeof(g_soft_read_pos[0]))) {
        g_soft_read_pos[g_soft_reads++] = pos;
    }
    if (out_soft != NULL) {
        if (g_get_soft_set) {
            *out_soft = g_get_soft[pos];
        } else {
            out_soft->reliability = 255U;
            out_soft->llr[0] = (int16_t)((dibit & 2) ? 255 : -255);
            out_soft->llr[1] = (int16_t)((dibit & 1) ? 255 : -255);
        }
    }
    return dibit;
}

void
skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    (void)opts;
    (void)state;
    g_skip_calls++;
    g_skip_total += count;
}

/* X2-TDMA voice decodes from soft decisions: a frame here is one decoded from its hard bits alone. */
void
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    (void)opts;
    (void)state;
    (void)protocol;
    (void)imbe_fr;
    (void)ambe_fr;
    (void)imbe7100_fr;
    g_hard_calls++;
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_X2TDMA);
    (void)opts;
    (void)state;
    (void)imbe_fr;
    (void)imbe7100_fr;
    assert(ambe_fr != NULL);
    assert(g_mbe_calls < (int)(sizeof(g_mbe_frames) / sizeof(g_mbe_frames[0])));
    DSD_MEMCPY(g_mbe_frames[g_mbe_calls++], ambe_fr, sizeof(g_mbe_frames[0]));
}

void
playSynthesizedVoiceMS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_play_calls[0]++;
}

void
playSynthesizedVoiceSS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_play_calls[1]++;
}

#include "../../../src/protocol/x2tdma/x2tdma_voice.c"

/* The frame sync accepted a voice sync with the 144 dibits of @p dibits read back: the 120 before the sync word as its
   re-read gives them (dsd_state::x2tdma_reread, the newest @p reread of them, each a hard decision), the sync word in
   dibit_buf. */
static void
use_readback_count(dsd_state* state, int dibits[144], int reread) {
    dsd_x2tdma_reread* rr = &state->x2tdma_reread;
    DSD_MEMSET(rr, 0, sizeof(*rr));
    rr->span = 120U;
    rr->count = (uint16_t)reread;
    rr->clock = state->symbol_clock;
    rr->epoch = state->symbol_clock_epoch;
    for (int i = 120 - reread; i < 120; i++) {
        rr->dibit[i] = (uint8_t)(dibits[i] & 3);
        rr->soft[i].reliability = 255U;
        rr->soft[i].llr[0] = (int16_t)((dibits[i] & 2) ? 255 : -255);
        rr->soft[i].llr[1] = (int16_t)((dibits[i] & 1) ? 255 : -255);
    }
    state->dibit_buf_p = dibits + 144;
}

static void
use_readback(dsd_state* state, int dibits[144]) {
    use_readback_count(state, dibits, 120);
}

static void
set_syncdata_from_sync(x2tdma_voice_ctx* ctx, const char sync[25]) {
    for (int i = 0; i < 24; i++) {
        ctx->syncdata[i] = dibit_for_sync_char(sync[i], 0);
        ctx->sync[i] = sync[i];
    }
    ctx->sync[24] = '\0';
    ctx->syncdata[24] = '\0';
}

static void
set_slot_from_cach(int dibits[144], int slot, int inverted) {
    int decoded = (slot == 0) ? 0 : 2;
    dibits[54 + 2] = inverted ? (decoded ^ 2) : decoded;
}

static void
set_slot_sync(int dibits[144], const char sync[25], int inverted) {
    for (int i = 0; i < 24; i++) {
        dibits[54 + 12 + 36 + 18 + i] = dibit_for_sync_char(sync[i], inverted);
    }
}

static void
set_slot_ambe_seed(int dibits[144]) {
    for (int i = 0; i < 36; i++) {
        dibits[54 + 12 + i] = (i & 1) ? 1 : 2;
    }
    for (int i = 0; i < 18; i++) {
        dibits[54 + 12 + 36 + i] = (i & 1) ? 3 : 0;
    }
}

static void
prepare_stream_after_slot(const char next_sync[25], int inverted) {
    append_zeros(18 + 36);
    append_zeros(12);
    append_sync(next_sync, inverted);
}

static void
test_slot_light_and_mute_helpers(void) {
    static dsd_state state;
    x2tdma_voice_ctx ctx;

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));

    x2tdma_update_currentslot_from_cach(&state, 0);
    assert(state.currentslot == 0);
    assert(state.slot0light[0] == '[');
    assert(state.slot0light[6] == ']');
    assert(state.slot1light[0] == ' ');
    assert(state.slot1light[6] == ' ');

    x2tdma_update_currentslot_from_cach(&state, 2);
    assert(state.currentslot == 1);
    assert(state.slot1light[0] == '[');
    assert(state.slot1light[6] == ']');
    assert(state.slot0light[0] == ' ');
    assert(state.slot0light[6] == ' ');

    set_syncdata_from_sync(&ctx, X2TDMA_BS_DATA_SYNC);
    x2tdma_update_mute_and_lights(&ctx, &state);
    assert(ctx.mutecurrentslot == 1);
    assert(strcmp(state.slot1light, "[slot1]") == 0);

    set_syncdata_from_sync(&ctx, X2TDMA_BS_VOICE_SYNC);
    x2tdma_update_mute_and_lights(&ctx, &state);
    assert(ctx.mutecurrentslot == 0);
    assert(strcmp(state.slot1light, "[SLOT1]") == 0);

    ctx.msMode = 0;
    set_syncdata_from_sync(&ctx, X2TDMA_MS_VOICE_SYNC);
    x2tdma_update_ms_mode(&ctx);
    assert(ctx.msMode == 1);
}

static void
test_signaling_extracts_lc_mi_and_encryption_fields(void) {
    static dsd_state state;
    x2tdma_voice_ctx ctx;

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    DSD_MEMSET(ctx.lcformat, '_', 8);
    DSD_MEMSET(ctx.mfid, '_', 8);
    DSD_MEMSET(ctx.lcinfo, '_', 56);
    dsd_x2tdma_init_mi_placeholder(ctx.mi);
    set_syncdata_from_sync(&ctx, X2TDMA_BS_VOICE_SYNC);
    ctx.syncdata[1] = 0;
    ctx.syncdata[2] = 0;

    ctx.eeei = 0;
    ctx.aiei = 0;
    x2tdma_decode_signal_j1(&ctx);
    x2tdma_decode_signal_j2(&ctx);
    x2tdma_decode_signal_j4(&ctx);
    assert(ctx.lcformat[0] == '1');
    assert(ctx.lcformat[7] == '1');
    assert(ctx.mfid[0] == '1');
    assert(ctx.lcinfo[55] == '0');
    assert(ctx.mi[0] == '_');

    dsd_x2tdma_init_mi_placeholder(ctx.mi);
    ctx.syncdata[1] = 1;
    ctx.syncdata[2] = 0;
    x2tdma_decode_signal_j1(&ctx);
    x2tdma_decode_signal_j2(&ctx);
    x2tdma_decode_signal_j4(&ctx);
    assert(ctx.mi[0] == '1');
    assert(ctx.mi[71] == '0');

    ctx.syncdata[1] = 0;
    x2tdma_decode_signal_j3(&ctx, &state);
    assert(strcmp(state.algid, "10001010") == 0);
    assert(strcmp(state.keyid, "1000100010101000") == 0);

    ctx.syncdata[1] = 1;
    x2tdma_decode_signal_j3(&ctx, &state);
    assert(strcmp(state.algid, "________") == 0);
    assert(strcmp(state.keyid, "________________") == 0);
}

/* Float output (-y) plays through the same mono mixer as 16-bit output (#652). */
static void
test_voice_frame_dispatch_gates_first_frame_and_mute(void) {
    static dsd_opts opts;
    static dsd_state state;
    x2tdma_voice_ctx ctx;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    reset_stubs();
    append_zeros(18 + 36);

    state.firstframe = 1;
    ctx.mutecurrentslot = 0;
    ctx.corroborating_syncs = 1;
    x2tdma_process_voice_frames(&opts, &state, &ctx);
    assert(state.firstframe == 0);
    assert(g_mbe_calls == 1);
    assert(g_play_calls[0] == 1);
    assert(g_get_pos == 54);

    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    reset_stubs();
    append_zeros(18 + 36);
    state.firstframe = 0;
    ctx.mutecurrentslot = 0;
    ctx.corroborating_syncs = 1;
    x2tdma_process_voice_frames(&opts, &state, &ctx);
    assert(g_mbe_calls == 3);
    assert(g_play_calls[0] == 3);
    assert(g_get_pos == 54);

    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    reset_stubs();
    append_zeros(18 + 36);
    ctx.mutecurrentslot = 1;
    ctx.corroborating_syncs = 1;
    x2tdma_process_voice_frames(&opts, &state, &ctx);
    assert(g_mbe_calls == 0);
    /* Issue #654: a data or idle timeslot calls no mixer; there is no pending frame to drain. */
    assert(g_play_calls[0] == 0);
    assert(g_get_pos == 54);
}

static void
test_slot_iteration_voice_and_data_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    x2tdma_voice_ctx ctx;
    int dibits[144];
    int pos;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    DSD_MEMSET(dibits, 0, sizeof(dibits));
    reset_stubs();
    set_slot_from_cach(dibits, 0, opts.inverted_x2tdma);
    set_slot_ambe_seed(dibits);
    set_slot_sync(dibits, X2TDMA_BS_VOICE_SYNC, opts.inverted_x2tdma);
    prepare_stream_after_slot(X2TDMA_BS_DATA_SYNC, opts.inverted_x2tdma);
    use_readback(&state, dibits);
    pos = 0;

    ctx.follows_superframe = 1;
    x2tdma_process_slot_iteration(&opts, &state, &ctx, 0, &pos);
    assert(pos == 144);
    assert(g_hard_calls == 0);
    assert(state.currentslot == 0);
    assert(strcmp(state.slot0light, "[SLOT0]") == 0);
    assert(strcmp(state.slot1light, " slot1 ") == 0);
    assert(ctx.mutecurrentslot == 0);
    assert(g_mbe_calls == 3);
    assert(g_play_calls[1] == 3);
    assert(g_skip_calls == 1);
    assert(g_skip_total == 54);
    assert(g_get_pos == g_get_len);

    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    DSD_MEMSET(dibits, 0, sizeof(dibits));
    reset_stubs();
    set_slot_from_cach(dibits, 1, opts.inverted_x2tdma);
    set_slot_sync(dibits, X2TDMA_MS_DATA_SYNC, opts.inverted_x2tdma);
    prepare_stream_after_slot(X2TDMA_BS_VOICE_SYNC, opts.inverted_x2tdma);
    use_readback(&state, dibits);
    pos = 0;

    x2tdma_process_slot_iteration(&opts, &state, &ctx, 0, &pos);
    assert(state.currentslot == 1);
    assert(strcmp(state.slot1light, "[slot1]") == 0);
    assert(strcmp(state.slot0light, " slot0 ") == 0);
    assert(ctx.mutecurrentslot == 1);
    assert(ctx.msMode == 1);
    assert(g_mbe_calls == 0);
    assert(g_play_calls[1] == 0);
    assert(g_skip_calls == 1);
    assert(g_skip_total == 54);
}

/* A whole superframe: six slots, the first from the frame sync's buffer, each on the sync @p syncs gives it. */
static void
prepare_superframe(int dibits[144], const char* const syncs[6]) {
    DSD_MEMSET(dibits, 0, sizeof(int) * 144U);
    set_slot_sync(dibits, syncs[0], 0);
    prepare_stream_after_slot(X2TDMA_BS_VOICE_SYNC, 0);
    for (int j = 1; j < 6; j++) {
        append_zeros(54 + 12 + 36 + 18);
        append_sync(syncs[j], 0);
        prepare_stream_after_slot(X2TDMA_BS_VOICE_SYNC, 0);
    }
}

/* A whole voice superframe: six slots on slot 0's voice sync. */
static void
prepare_voice_superframe(int dibits[144]) {
    static const char* const voice[6] = {X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_VOICE_SYNC,
                                         X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_VOICE_SYNC};
    prepare_superframe(dibits, voice);
}

static int
total_play_calls(void) {
    return g_play_calls[0] + g_play_calls[1];
}

/* The superframe about to be read follows a whole one on this carrier with no hunt gap, as every superframe of a call
   after its first does: corroborated from its first burst (x2tdma_superframe_corroborated()). */
static void
follow_a_superframe(dsd_state* state) {
    state->x2tdma_superframe_valid = 1U;
    state->x2tdma_superframe_carrier_seq = state->carrier_seq;
    state->x2tdma_superframe_end_symbol = state->symbolcnt - 24U;
}

/* Issue #654: every mixer call carries the frame the vocoder just synthesized. A superframe whose slots alternate
   between voice and data mixes exactly its voice frames, in every output format: a data slot no longer drains the
   mono buffer a second time. */
static void
test_superframe_mixes_only_synthesized_frames(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];
    static const char* const mixed[6] = {X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_DATA_SYNC,  X2TDMA_BS_VOICE_SYNC,
                                         X2TDMA_BS_DATA_SYNC,  X2TDMA_BS_VOICE_SYNC, X2TDMA_BS_DATA_SYNC};

    for (int format = 0; format < 4; format++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.floating_point = format >= 2 ? 1 : 0;
        opts.pulse_digi_out_channels = (format & 1) ? 2 : 1;
        state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;

        reset_stubs();
        prepare_voice_superframe(dibits);
        use_readback(&state, dibits);
        follow_a_superframe(&state);
        processX2TDMAvoice(&opts, &state);
        assert(g_mbe_calls == 18);
        assert(total_play_calls() == g_mbe_calls);
        assert(g_play_calls[format & 1] == g_mbe_calls);

        reset_stubs();
        prepare_superframe(dibits, mixed);
        use_readback(&state, dibits);
        follow_a_superframe(&state);
        processX2TDMAvoice(&opts, &state);
        assert(g_mbe_calls == 9);
        assert(total_play_calls() == g_mbe_calls);
    }
}

/* The frame sync accepted the superframe's first slot with the oldest of its 144 dibits read back not the stream's
   (dsd_state_sync_readback_invalid(), as the accept noted it). 60 reach its CACH, which names the slot: nothing of that
   slot decodes, neither its three AMBE frames nor the call it would observe, and the other five slots decode as before.
   54 reach only the other slot's half the read skips: everything decodes. */
static void
test_voice_slot_not_read_back_whole_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    follow_a_superframe(&state);
    state.currentslot = 1;
    dsd_state_note_sync_readback(&state, 60);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 15);
    assert(g_get_pos == g_get_len);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    follow_a_superframe(&state);
    dsd_state_note_sync_readback(&state, 54);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 18);
}

/* What the accept's re-read rebuilt decides the same way (dsd_x2tdma_readback_invalid()): the newest 66 of the 120
   before the sync word (the CACH, the first frame and half of the second) are all the first slot decodes from, so with
   them it decodes; with 65 its CACH is not the stream's and nothing of it decodes. A re-read of another accept (a data
   sync's 66, or one a symbol was read since) is none: nothing of the first slot decodes, whatever dibit_buf holds. */
static void
test_voice_slot_decodes_only_what_the_reread_rebuilt(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int dibits[144];

    static const struct {
        const char* what;
        int count;
        int span;
        int clock_moved;
        int want_frames;
    } k_cases[] = {
        {"66 re-read", 66, 120, 0, 18},
        {"65 re-read", 65, 120, 0, 15},
        {"all re-read", 120, 120, 0, 18},
        {"a data sync's re-read", 66, 66, 0, 15},
        {"a re-read a symbol ago", 120, 120, 1, 15},
    };

    for (size_t c = 0; c < sizeof(k_cases) / sizeof(k_cases[0]); c++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->pulse_digi_out_channels = 2;
        state->synctype = DSD_SYNC_X2TDMA_VOICE_POS;
        reset_stubs();
        prepare_voice_superframe(dibits);
        use_readback_count(state, dibits, k_cases[c].count);
        state->x2tdma_reread.span = (uint16_t)k_cases[c].span;
        if (k_cases[c].clock_moved) {
            state->symbol_clock = state->x2tdma_reread.clock + 1U;
            state->sync_readback_clock = state->symbol_clock;
        }
        follow_a_superframe(state);
        processX2TDMAvoice(opts, state);
        if (g_mbe_calls != k_cases[c].want_frames) {
            DSD_FPRINTF(stderr, "%s: %d frames decoded, want %d\n", k_cases[c].what, g_mbe_calls,
                        k_cases[c].want_frames);
        }
        assert(g_mbe_calls == k_cases[c].want_frames);
        assert(g_get_pos == g_get_len);
    }
    free(state);
    free(opts);
}

/* The soft metric of read-back position @p pos as the accept's re-read gave it: two magnitudes of their own. */
static dsd_dibit_soft_t
reread_soft(int pos, int dibit) {
    dsd_dibit_soft_t soft;
    const int hi = 1 + ((pos * 37) % 200);
    const int lo = 1 + ((pos * 53 + 17) % 200);
    soft.llr[0] = (int16_t)((dibit & 2) ? hi : -hi);
    soft.llr[1] = (int16_t)((dibit & 1) ? lo : -lo);
    soft.reliability = (uint8_t)(hi < lo ? hi : lo);
    return soft;
}

/* The soft metric of stream dibit @p pos, as getDibitSoft() gives it. */
static dsd_dibit_soft_t
stream_soft(int pos, int dibit) {
    dsd_dibit_soft_t soft;
    const int hi = 100 + (pos % 50);
    const int lo = 20 + ((pos * 7) % 60);
    soft.llr[0] = (int16_t)((dibit & 2) ? hi : -hi);
    soft.llr[1] = (int16_t)((dibit & 1) ? lo : -lo);
    soft.reliability = (uint8_t)(hi < lo ? hi : lo);
    return soft;
}

/* Frame @p n's dibit @p index went to the vocoder as @p dibit, its bits weighing @p conf_high and @p conf_low. */
static int
frame_dibit_is(int n, int index, int dibit, int conf_high, int conf_low) {
    const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[index];
    const dsd_vocoder_soft_bit* hi = &g_mbe_frames[n][map->high_row][map->high_col];
    const dsd_vocoder_soft_bit* lo = &g_mbe_frames[n][map->low_row][map->low_col];
    if (hi->bit != ((dibit >> 1) & 1) || lo->bit != (dibit & 1) || hi->reliability != conf_high
        || lo->reliability != conf_low) {
        DSD_FPRINTF(stderr, "frame %d dibit %d: bits %u%u at %u/%u, want %d%d at %d/%d\n", n + 1, index, hi->bit,
                    lo->bit, hi->reliability, lo->reliability, (dibit >> 1) & 1, dibit & 1, conf_high, conf_low);
        return 0;
    }
    return 1;
}

/* Frame @p n's dibit @p index is the stream's dibit that getDibitSoft() gave as its @p read'th, at the confidences of
   its soft metric: the high bit's from the first LLR, the low bit's from the second. */
static int
frame_dibit_is_stream_read(int n, int index, int read) {
    if (read >= g_soft_reads) {
        DSD_FPRINTF(stderr, "frame %d dibit %d: getDibitSoft() gave only %d dibits\n", n + 1, index, g_soft_reads);
        return 0;
    }
    const int pos = g_soft_read_pos[read];
    const dsd_dibit_soft_t soft = stream_soft(pos, g_get_queue[pos]);
    const int hi = soft.llr[0] < 0 ? -soft.llr[0] : soft.llr[0];
    const int lo = soft.llr[1] < 0 ? -soft.llr[1] : soft.llr[1];
    return frame_dibit_is(n, index, g_get_queue[pos], hi, lo);
}

/* The first burst's frames as the vocoder got them: the read-back dibits @p dibits[66..119] (the first frame and half
   of the second) at the re-read's confidences, inverted in the high bit under -xx (@p inverted), then the stream's
   (the second half of the second, the third) at getDibitSoft()'s. */
static int
first_burst_bits_carry_their_confidences(const int dibits[144], int inverted) {
    int ok = 1;
    for (int i = 0; i < 54; i++) {
        const int received = dibits[66 + i];
        const dsd_dibit_soft_t soft = reread_soft(66 + i, received);
        const int want = inverted ? (received ^ 2) : received;
        const int hi = soft.llr[0] < 0 ? -soft.llr[0] : soft.llr[0];
        const int lo = soft.llr[1] < 0 ? -soft.llr[1] : soft.llr[1];
        ok &= frame_dibit_is(i < 36 ? 0 : 1, i < 36 ? i : i - 36, want, hi, lo);
    }
    for (int i = 0; i < 54; i++) {
        ok &= frame_dibit_is_stream_read(i < 18 ? 1 : 2, i < 18 ? 18 + i : i - 18, i);
    }
    return ok;
}

/* The second burst's frames, all read from the stream: its first frame (frame 4) and the first half of its second
   (frame 5) through the slot reader, the 55th to 108th dibits getDibitSoft() gave; the second half of frame 5 and frame
   6 after them. Every dibit of the 15 later frames, like the first burst's stream half, came through getDibitSoft(). */
static int
second_burst_bits_carry_their_confidences(void) {
    int ok = 1;
    for (int i = 0; i < 36; i++) {
        ok &= frame_dibit_is_stream_read(3, i, 54 + i);
        ok &= frame_dibit_is_stream_read(4, i, 54 + 36 + i);
        ok &= frame_dibit_is_stream_read(5, i, 54 + 54 + 18 + i);
    }
    if (g_soft_reads != 54 + (5 * 108)) {
        DSD_FPRINTF(stderr, "getDibitSoft() gave %d dibits, want %d\n", g_soft_reads, 54 + (5 * 108));
        ok = 0;
    }
    return ok;
}

/* The 24 cells of each of the first burst's frames the interleave never reaches: bit 0 with no confidence. */
static int
first_burst_unmapped_cells_are_empty(void) {
    int ok = 1;
    for (int n = 0; n < 3; n++) {
        int unmapped = 0;
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 24; c++) {
                unmapped += g_mbe_frames[n][r][c].bit == 0U && g_mbe_frames[n][r][c].reliability == 0U;
            }
        }
        ok &= unmapped >= 24;
    }
    return ok;
}

/* Each bit of the first burst's frames carries its own confidence: the read-back's from the accept's re-read (the
   first frame and half of the second), the stream's from getDibitSoft() (the second half of the second, the third),
   the high bit's from the first LLR, the low bit's from the second. So does each bit of a later burst's, all read
   from the stream: its first frame and the first half of its second through the slot reader (each the stream's next
   dibit, x2tdma_read_slot_dibit()), the rest as the first burst's are. Under -xx the read-back dibits are inverted in the
   high bit only (the stream's digitize() corrected already), their confidences staying with their bits. Frames go to
   the vocoder as soft decisions only, the 24 cells the interleave never reaches at bit 0 with no confidence. */
static void
test_first_burst_carries_each_bits_confidence(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int dibits[144];

    for (int inverted = 0; inverted <= 1; inverted++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->pulse_digi_out_channels = 2;
        opts->inverted_x2tdma = inverted;
        state->synctype = inverted ? DSD_SYNC_X2TDMA_VOICE_NEG : DSD_SYNC_X2TDMA_VOICE_POS;
        reset_stubs();
        prepare_voice_superframe(dibits);
        for (int i = 0; i < 54; i++) {
            dibits[66 + i] = (i * 5 + 1) & 3; /* the first frame and half of the second, received */
        }
        set_slot_sync(dibits, X2TDMA_BS_VOICE_SYNC, inverted);
        use_readback(state, dibits);
        for (int i = 0; i < 120; i++) {
            state->x2tdma_reread.soft[i] = reread_soft(i, dibits[i]);
        }
        for (int i = 0; i < 54; i++) {
            g_get_queue[i] = (i * 3 + 2) & 3; /* the second half of the second frame, then the third */
        }
        for (int i = 0; i < g_get_len; i++) {
            g_get_soft[i] = stream_soft(i, g_get_queue[i]);
        }
        g_get_soft_set = 1;
        follow_a_superframe(state);
        processX2TDMAvoice(opts, state);
        assert(g_hard_calls == 0);
        assert(g_mbe_calls == 18);
        int ok = first_burst_bits_carry_their_confidences(dibits, inverted);
        ok &= second_burst_bits_carry_their_confidences();
        ok &= first_burst_unmapped_cells_are_empty();
        assert(ok);
    }
    free(state);
    free(opts);
}

/* Issue #575: the carrier boundary moved the carrier count while the superframe was read (a replay read adopting a
   recorded retune). The call's encryption, assembled from the slots' signalling, is published only after the sixth slot,
   so signalling read whole before the move would label the carrier left's call after the boundary ended it; the slot
   read across the move would decode AMBE frames read before it. From that slot on, nothing decodes or publishes, as on
   a sync loss. */
static void
test_voice_superframe_split_by_a_carrier_boundary_publishes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    follow_a_superframe(&state);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 18);
    assert(dsd_call_state_get(&state, 0, &call) > 0);
    assert(call.crypto != DSD_CALL_CRYPTO_UNKNOWN);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    follow_a_superframe(&state);
    /* Inside the sixth slot's second AMBE half: its first frame and its signalling were read before the move. */
    g_boundary_at = 90 + (4 * 234) + 144 + 10;
    processX2TDMAvoice(&opts, &state);
    assert(state.carrier_seq == 1U);
    assert(g_mbe_calls == 15);
    assert(dsd_call_state_get(&state, 0, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_UNKNOWN);
}

/* A Signal search that leaves the superframe (its visit ended, or a command came), or a live read that gives up on a
   stalled input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. From the slot it cut, nothing
   decodes, plays or publishes, as from the slot a carrier boundary splits. */
static void
test_voice_superframe_cut_by_an_input_interruption_publishes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    follow_a_superframe(&state);
    /* Inside the sixth slot's second AMBE half: its first frame and its signalling were read before the cut. */
    g_interrupt_at = 90 + (4 * 234) + 144 + 10;
    processX2TDMAvoice(&opts, &state);
    assert(state.input_interrupted == 1);
    assert(state.carrier_seq == 0U);
    assert(g_mbe_calls == 15);
    assert(total_play_calls() == g_mbe_calls);
    assert(dsd_call_state_get(&state, 0, &call) > 0);
    assert(call.crypto == DSD_CALL_CRYPTO_UNKNOWN);
}

/* A voice superframe whose only X2-TDMA sync word is the one that started it: every later sync position reads noise. */
static void
prepare_lone_sync_superframe(int dibits[144], const char sync[25]) {
    DSD_MEMSET(dibits, 0, sizeof(int) * 144U);
    set_slot_sync(dibits, sync, 0);
    append_zeros(18 + 36 + 12 + 24);
    for (int j = 1; j < 6; j++) {
        append_zeros(54 + 12 + 36 + 18 + 24);
        append_zeros(18 + 36 + 12 + 24);
    }
}

static void
prepare_uncorroborated_superframe(int dibits[144]) {
    prepare_lone_sync_superframe(dibits, X2TDMA_BS_VOICE_SYNC);
}

/* Nothing in an X2-TDMA superframe can fail a check: what tells it from noise that passed one sync word is that the
   sync words read in their later places (the other timeslot's, this timeslot's) agree. Only a whole superframe on one
   carrier with one of them marks the carrier two-slot TDMA (dsd_state::tdma_carrier); a lone sync word, or a
   superframe a carrier boundary split or an input interruption cut, does not. */
static void
test_corroborated_superframe_marks_two_slot_carrier(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.pulse_digi_out_channels = 2;
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_uncorroborated_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(g_get_pos == g_get_len);
    assert(state.tdma_carrier == 0U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(state.tdma_carrier == 1U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    g_boundary_at = 90 + (4 * 234) + 144 + 10;
    processX2TDMAvoice(&opts, &state);
    assert(state.carrier_seq == 1U);
    assert(state.tdma_carrier == 0U);

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    g_interrupt_at = 90 + (4 * 234) + 144 + 10;
    processX2TDMAvoice(&opts, &state);
    assert(state.input_interrupted == 1);
    assert(state.tdma_carrier == 0U);
}

/* One direct-mode (MS) voice superframe read from its sync word, @p symbols_before symbols after the last whole one
   ended (the frame sync's read of this one's sync word, plus any hunt before it). */
static void
read_ms_superframe(dsd_opts* opts, dsd_state* state, int* dibits, uint32_t symbols_before) {
    state->symbolcnt += symbols_before;
    reset_stubs();
    prepare_lone_sync_superframe(dibits, X2TDMA_MS_VOICE_SYNC);
    use_readback(state, dibits);
    processX2TDMAvoice(opts, state);
}

/* Direct mode leaves the other timeslot silent, so no later sync word corroborates a superframe. Two whole superframes
   back to back on one carrier do: the second's sync word follows the first with no hunt gap, which noise passing one
   sync word does not repeat. One superframe, or two with a gap, a carrier boundary, an acquisition reset or a cut
   between them, proves nothing. */
static void
test_back_to_back_direct_mode_superframes_mark_two_slot_carrier(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.pulse_digi_out_channels = 2;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 0U);
    assert(state.x2tdma_superframe_valid == 1U);
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 1U);

    /* A hunt gap before the second: its sync was found after other symbols. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    read_ms_superframe(&opts, &state, dibits, 24U);
    read_ms_superframe(&opts, &state, dibits, 48U);
    assert(state.tdma_carrier == 0U);
    /* The chain restarts from there: the next back-to-back one proves it. */
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 1U);

    /* A carrier boundary between them. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    read_ms_superframe(&opts, &state, dibits, 24U);
    state.carrier_seq++;
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 0U);

    /* A first superframe an input interruption cut is no whole superframe to chain to. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    state.symbolcnt += 24U;
    reset_stubs();
    prepare_lone_sync_superframe(dibits, X2TDMA_MS_VOICE_SYNC);
    use_readback(&state, dibits);
    g_interrupt_at = 400;
    processX2TDMAvoice(&opts, &state);
    assert(state.x2tdma_superframe_valid == 0U);
    state.input_interrupted = 0;
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 0U);

    /* An acquisition reset between them (dsd_frame_sync_reset_acquisition() drops the chain). */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    read_ms_superframe(&opts, &state, dibits, 24U);
    state.x2tdma_superframe_valid = 0U;
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(state.tdma_carrier == 0U);
}

/* One X2-TDMA sync word is no call. Nothing in a superframe can fail a check, so voice plays and a voice call is
   observed only once something beyond the sync that started it says X2-TDMA: a later sync word in its place, or a whole
   superframe before it with no hunt gap. A lone sync word on noise played the superframe behind it, 18 frames, and
   opened a call. A repeater's other timeslot corroborates after the first burst, which is read past; direct mode,
   whose other timeslot is silent, plays from its second superframe. Once a superframe proved itself the transmission
   is corroborated, so a hunt gap later in the call (a missed sync) mutes nothing, until the carrier goes. */
static void
test_uncorroborated_superframe_plays_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int dibits[144];
    dsd_call_snapshot call;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.pulse_digi_out_channels = 2;

    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_uncorroborated_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 0);
    assert(total_play_calls() == 0);
    assert(dsd_call_state_get(&state, 0, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
    assert(dsd_call_state_get(&state, 1, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);

    /* A repeater's superframe heard from its first sync: the other timeslot's sync after the first burst. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 15);
    assert(total_play_calls() == g_mbe_calls);
    assert(dsd_call_state_get(&state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);

    /* Direct mode: the first superframe plays nothing, the one that follows it with no gap plays whole. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(g_mbe_calls == 0);
    assert(dsd_call_state_get(&state, 0, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);
    read_ms_superframe(&opts, &state, dibits, 24U);
    assert(g_mbe_calls == 18);
    assert(dsd_call_state_get(&state, 0, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE);
    /* The transmission stays corroborated: a superframe after a hunt gap (a missed sync mid-call) plays whole too. */
    read_ms_superframe(&opts, &state, dibits, 48U);
    assert(g_mbe_calls == 18);
    /* Until the carrier goes (noCarrier() forgets it): then a lone superframe proves nothing again. */
    state.x2tdma_corroborated = 0U;
    read_ms_superframe(&opts, &state, dibits, 48U);
    assert(g_mbe_calls == 0);
    /* Nor does a corroboration on another carrier count. */
    state.x2tdma_corroborated = 1U;
    state.x2tdma_corroborated_carrier_seq = state.carrier_seq + 1U;
    read_ms_superframe(&opts, &state, dibits, 48U);
    assert(g_mbe_calls == 0);

    /* A repeater call after a hunt gap: its first burst plays, the transmission having proved itself before. */
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 15 && state.x2tdma_corroborated == 1U);
    state.symbolcnt += 500U;
    reset_stubs();
    prepare_voice_superframe(dibits);
    use_readback(&state, dibits);
    processX2TDMAvoice(&opts, &state);
    assert(g_mbe_calls == 18);
}

int
main(void) {
    test_voice_slot_not_read_back_whole_decodes_nothing();
    test_voice_slot_decodes_only_what_the_reread_rebuilt();
    test_first_burst_carries_each_bits_confidence();
    test_slot_light_and_mute_helpers();
    test_signaling_extracts_lc_mi_and_encryption_fields();
    test_voice_frame_dispatch_gates_first_frame_and_mute();
    test_slot_iteration_voice_and_data_state();
    test_voice_superframe_split_by_a_carrier_boundary_publishes_nothing();
    test_voice_superframe_cut_by_an_input_interruption_publishes_nothing();
    test_superframe_mixes_only_synthesized_frames();
    test_corroborated_superframe_marks_two_slot_carrier();
    test_back_to_back_direct_mode_superframes_mark_two_slot_carrier();
    test_uncorroborated_superframe_plays_nothing();
    printf("X2TDMA_VOICE_HELPERS: OK\n");
    return 0;
}

// NOLINTEND(bugprone-signed-char-misuse,cert-str34-c,bugprone-suspicious-include)
