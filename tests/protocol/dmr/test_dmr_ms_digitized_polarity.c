// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The single-slot DMR reader (dmrMSBootstrap(), dmrMS()) fed by the real digitizer: float symbols through digitize(),
 * which stores every dibit at the polarity received and returns it corrected for the sync types it inverts (a BS sync
 * at inverted polarity), and returns it as received for the others (MS and direct mode). The reader takes burst A's
 * first half back from the stored dibits and flips their high bits at inverted polarity; it flips a live dibit only
 * where the digitizer did not. Inverted BS voice reaches this reader with trunking off and mono on (or stereo off).
 * Every other decoder seam is a stub; the vocoder's two entry points record the frames they get.
 */

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/simd_stats.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dmr_cach.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

enum {
    SYMBOLS = 2048,
    ROLLING = 1000001, /* the rolling buffers' size, as dsd_init.c allocates them */
    FLOOR = 200,       /* where they start */
};

/* How the symbols reach the reader: live, through digitize() alone, or replayed from a symbol capture
   (AUDIO_IN_SYMBOL_BIN), whose recorded dibit replaces digitize()'s (get_dibit_and_analog_signal()). A headerless
   legacy capture holds the dibit at the polarity received and replays it as its ideal level; a soft-format capture
   holds the measured symbol and its soft metric, and here the dibit at the polarity received too, as re-recording a
   legacy capture (-i legacy.bin -c soft.bin) writes it. */
typedef enum { INPUT_LIVE, INPUT_LEGACY_CAPTURE, INPUT_SOFT_CAPTURE, INPUT_FLOAT_FILE } input_kind;

/* Under INPUT_FLOAT_FILE (a float symbol file, read live through digitize()), the symbol the reader found unusable
   (NaN) and stood 0 in for, as symbol_process_symbol_flt_input() marks it; SIZE_MAX for none. */
static size_t g_unusable_at = SIZE_MAX;

/* The symbols getSymbol() hands the digitizer, in order; 0 past the end. Under replay, the dibit each one's record
   holds, as getSymbol() leaves it in dsd_state::symbolc. */
static float g_symbols[SYMBOLS];
static int g_recorded_dibits[SYMBOLS];
static size_t g_symbol_index;
static input_kind g_input;

/* The soft metric a soft-format record carries for each replayed symbol. */
static const dsd_dibit_soft_t k_recorded_soft = {150U, {170, -130}};

/* The frames the vocoder got through either entry point, in order: their bits, and for processMbeFrameSoft()'s the
   confidence of each. */
static int g_hard_calls;
static int g_soft_calls;
static int g_frames;
static char g_bits[24][4][24];
static uint8_t g_conf[24][4][24];
static int g_is_soft[24];

float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) {
    (void)opts;
    (void)have_sync;
    if (state != NULL) {
        state->symbol_clock++;
    }
    if (g_symbol_index >= SYMBOLS) {
        return 0.0f;
    }
    const size_t i = g_symbol_index++;
    if (state != NULL && g_input == INPUT_FLOAT_FILE) {
        const int unusable = i == g_unusable_at;
        state->symbol_replay_symbol_unusable = (uint8_t)unusable;
        state->symbol_replay_fixup = (uint8_t)unusable;
        return unusable ? 0.0f : g_symbols[i];
    }
    if (state != NULL && g_input != INPUT_LIVE) {
        state->symbol_replay_fixup = 1U;
        state->symbolc = g_recorded_dibits[i];
        state->symbol_replay_has_soft = g_input == INPUT_SOFT_CAPTURE ? 1 : 0;
        state->symbol_replay_soft = k_recorded_soft;
    }
    return g_symbols[i];
}

void
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    (void)opts;
    (void)state;
    (void)imbe_fr;
    (void)imbe7100_fr;
    assert(protocol == DSD_VOICE_PROTOCOL_DMR && ambe_fr != NULL);
    if (g_frames < 24) {
        DSD_MEMCPY(g_bits[g_frames], ambe_fr, sizeof(g_bits[0]));
    }
    g_hard_calls++;
    g_frames++;
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    (void)opts;
    (void)state;
    assert(protocol == DSD_VOICE_PROTOCOL_DMR && imbe_fr == NULL && imbe7100_fr == NULL && ambe_fr != NULL);
    if (g_frames < 24) {
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                g_bits[g_frames][row][col] = (char)ambe_fr[row][col].bit;
                g_conf[g_frames][row][col] = ambe_fr[row][col].reliability;
            }
        }
        g_is_soft[g_frames] = 1;
    }
    g_soft_calls++;
    g_frames++;
}

/* ---- the reader's other seams, which this test does not look at ---- */

/* The digitizer's: the level tracking it runs only on QPSK and P25 Phase 1 symbols, its runtime configuration (all
   defaults) and the datascope's call lookup. */
void
dsd_simd_extrema_avg2(const float* samples, size_t count, float* out_min, float* out_max) {
    (void)samples;
    (void)count;
    *out_min = -3.0f;
    *out_max = 3.0f;
}

void
dsd_neo_config_init(void) {}

const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    static dsdneoRuntimeConfig cfg;
    return &cfg;
}

int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    (void)state;
    (void)slot;
    (void)out;
    return 0;
}

void
dmr_sm_note_reception_end(dsd_opts* opts, dsd_state* state, int followed_since, int receiver_left) {
    (void)opts;
    (void)state;
    (void)followed_since;
    (void)receiver_left;
}

uint32_t
dmr_sm_follow_count(void) {
    return 0U;
}

void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    (void)opts;
    (void)state;
    (void)slot_mask;
    (void)synctype;
}

void
dsd_event_flush_orphan_recordings(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

int
dsd_rtl_stream_metrics_hook_applied_center_freq(uint32_t* out_freq_hz) {
    *out_freq_hz = 0U;
    return 0;
}

int
dsd_format_local_datetime(time_t timestamp, dsd_local_datetime_format format, char* out, size_t out_size) {
    (void)timestamp;
    (void)format;
    DSD_SNPRINTF(out, out_size, "%s", "00:00:00");
    return 1;
}

void
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dmr_note_burst_lane(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dmr_note_unread_burst(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dsd_symbol_arm_hunt_sync_anchor(dsd_state* state) {
    (void)state;
}

void
dsd_symbol_note_sync_anchor(const dsd_state* state, const char* sync_dibits, int count) {
    (void)state;
    (void)sync_dibits;
    (void)count;
}

void
dmr_data_sync(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

/* The signalling words the reader decoded, as they reached the decoders: each CACH's TACT bits and each EMB's 16 bits,
   in order. */
enum { MAX_WORDS = 16 };

static int g_tact_calls;
static unsigned char g_tact[MAX_WORDS][7];
static int g_emb_calls;
static unsigned char g_emb[MAX_WORDS][16];

bool
Hamming_7_4_decode(unsigned char* rx_bits) {
    if (g_tact_calls < MAX_WORDS) {
        DSD_MEMCPY(g_tact[g_tact_calls], rx_bits, sizeof(g_tact[0]));
    }
    g_tact_calls++;
    return true;
}

/* Every EMB decodes, to the colour code the gate locked on (open_voice_gate()). */
bool
QR_16_7_6_decode(unsigned char* rx_bits) {
    if (g_emb_calls < MAX_WORDS) {
        DSD_MEMCPY(g_emb[g_emb_calls], rx_bits, sizeof(g_emb[0]));
    }
    g_emb_calls++;
    for (int i = 0; i < 4; i++) {
        rx_bits[i] = (unsigned char)((1U >> (3 - i)) & 1U);
    }
    return true;
}

void
dsd_signal_search_note_evidence(const dsd_state* state, const char* protocol, uint32_t target, uint32_t source,
                                const char* access) {
    (void)state;
    (void)protocol;
    (void)target;
    (void)source;
    (void)access;
}

void
dsd_mark_vc_sync(dsd_state* state) {
    (void)state;
}

void
dmr_vcrypt_superframe_start(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
}

void
dmr_vcrypt_superframe_end(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
}

void
dmr_vcrypt_set_frame(dsd_state* state, uint8_t slot, uint8_t vc, uint8_t frame) {
    (void)state;
    (void)slot;
    (void)vc;
    (void)frame;
}

void
dmr_vcrypt_clear_frame(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
}

void
dsd_mbe_log_held_ambe_frame(const dsd_opts* opts, char ambe_fr[4][24]) {
    (void)opts;
    (void)ambe_fr;
}

void
playSynthesizedVoiceSS3(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dsd_dmr_mix_store_frame(dsd_state* state, int slot, int frame) {
    (void)state;
    (void)slot;
    (void)frame;
}

int
dsd_telemetry_is_active(void) {
    return 0;
}

void
dsd_telemetry_publish_both_and_redraw(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

void
tyt16_ambe2_codeword_keystream(const dsd_state* state, char ambe_fr[4][24], int fnum) {
    (void)state;
    (void)ambe_fr;
    (void)fnum;
}

void
csi72_ambe2_codeword_keystream(dsd_state* state, char ambe_fr[4][24]) {
    (void)state;
    (void)ambe_fr;
}

void
dmr_data_burst_handler(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst,
                       const uint8_t* reliab98) {
    (void)opts;
    (void)state;
    (void)info;
    (void)databurst;
    (void)reliab98;
}

void
dmr_debug_dump_burst(const dsd_opts* opts, const dsd_state* state, uint8_t slot_index, uint8_t burst_type) {
    (void)opts;
    (void)state;
    (void)slot_index;
    (void)burst_type;
}

/* The burst payload burst A's debug line (-z, dmr_ms_dump_bootstrap_debug_burst()) was formatted from, and how many
   times one was. */
static int g_debug_format_calls;
static int g_debug_payload[144];

size_t
dmr_debug_format_burst_payload(char* out, size_t out_size, const int payload[144], uint8_t slot_index,
                               uint8_t burst_type) {
    (void)slot_index;
    (void)burst_type;
    assert(payload != NULL);
    DSD_MEMCPY(g_debug_payload, payload, sizeof(g_debug_payload));
    g_debug_format_calls++;
    if (out_size > 0U) {
        out[0] = '\0';
    }
    return 0U;
}

void
dmr_alg_refresh(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
hytera_enhanced_alg_refresh(dsd_state* state) {
    (void)state;
}

void
dmr_late_entry_mi_fragment(dsd_opts* opts, dsd_state* state, uint8_t vc, uint8_t ambe_fr[4][24],
                           uint8_t ambe_fr2[4][24], uint8_t ambe_fr3[4][24]) {
    (void)opts;
    (void)state;
    (void)vc;
    (void)ambe_fr;
    (void)ambe_fr2;
    (void)ambe_fr3;
}

void
dmr_sbrc(dsd_opts* opts, dsd_state* state, uint8_t power) {
    (void)opts;
    (void)state;
    (void)power;
}

void
dmr_sm_emit_voice_sync(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

dmr_sm_ctx_t*
dmr_sm_get_ctx(void) {
    static dmr_sm_ctx_t ctx;
    return &ctx;
}

void
dmr_sm_tick_ctx(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    (void)ctx;
    (void)opts;
    (void)state;
}

/* ---- the test ---- */

/* The transmitted level of each dibit (TS 102 361-1 Table 10.3: 01 +3, 00 +1, 10 -1, 11 -3). */
static float
dibit_level(int dibit) {
    static const float k_levels[4] = {1.0f, 3.0f, -1.0f, -3.0f};
    return k_levels[dibit & 3];
}

/* The transmitted dibit at burst position @p i (0-143 from the CACH): no short period. */
static int
sent_dibit(size_t i) {
    return (int)((i * 7U + i / 5U + 1U) & 3U);
}

/* A call already under way on colour code 1: the colour-code gate locked and slot 1's voice gate open. */
static void
open_voice_gate(dsd_state* state) {
    state->dmr_confidence_locked = 1U;
    state->dmr_confidence_color_code = 1U;
    state->dmr_confidence_candidate_cc = 16U;
    state->dmr_confidence_voice_sync_seen[0] = 1U;
    state->dmr_confidence_voice_open[0] = 1U;
    state->dmr_confidence_voice_count[0] = 2U;
}

static void
init_rolling_buffers(dsd_state* state) {
    state->dibit_buf = calloc(ROLLING, sizeof(int));
    state->dmr_payload_buf = calloc(ROLLING, sizeof(int));
    state->dmr_soft_buf = calloc(ROLLING, sizeof(dsd_dibit_soft_t));
    assert(state->dibit_buf != NULL && state->dmr_payload_buf != NULL && state->dmr_soft_buf != NULL);
    state->dibit_buf_p = state->dibit_buf + FLOOR;
    state->dmr_payload_p = state->dmr_payload_buf + FLOOR;
    state->dmr_soft_p = state->dmr_soft_buf + FLOOR;
}

static void
free_rolling_buffers(dsd_state* state) {
    free(state->dibit_buf);
    free(state->dmr_payload_buf);
    free(state->dmr_soft_buf);
}

/* Burst A's three frames as the vocoder got them: every frame the reader decoded went to the soft entry point and
   none to the hard one; every bit the transmitted one, read back or live; the read-back bits at the confidences the
   hunt stored and the live ones at those stored for them from @p live_floor on (the digitizer's, or a replayed
   record's). */
static void
expect_burst_a_frames(const dsd_state* state, long live_floor) {
    assert(g_frames >= 3);
    assert(g_hard_calls == 0);
    assert(g_soft_calls == g_frames);
    for (int f = 0; f < g_frames && f < 24; f++) {
        assert(g_is_soft[f] == 1);
    }
    for (int f = 0; f < 3; f++) {
        for (int k = 0; k < 36; k++) {
            size_t pos;
            if (f == 0) {
                pos = 12U + (size_t)k;
            } else if (f == 1) {
                pos = k < 18 ? 48U + (size_t)k : 90U + (size_t)(k - 18);
            } else {
                pos = 108U + (size_t)k;
            }
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
            const int dibit = sent_dibit(pos);
            assert(g_bits[f][map->high_row][map->high_col] == ((dibit >> 1) & 1));
            assert(g_bits[f][map->low_row][map->low_col] == (dibit & 1));
            if (pos < 90U) {
                assert(g_conf[f][map->high_row][map->high_col] == 180U);
                assert(g_conf[f][map->low_row][map->low_col] == 140U);
            } else {
                const dsd_dibit_soft_t* soft = &state->dmr_soft_buf[live_floor + (long)(pos - 90U)];
                const int high = soft->llr[0] < 0 ? -soft->llr[0] : soft->llr[0];
                const int low = soft->llr[1] < 0 ? -soft->llr[1] : soft->llr[1];
                assert(g_conf[f][map->high_row][map->high_col] == (high > 255 ? 255 : high));
                assert(g_conf[f][map->low_row][map->low_col] == (low > 255 ? 255 : low));
            }
        }
    }
}

/* The CACH and EMB words of bursts B-F as they reached their decoders: every bit the transmitted one, as the reader
   reads them live (dmr_ms_read_cach(), dmr_ms_collect_sync_bits()), with no soft metric. Every burst carries the same
   dibits at the same positions (sent_dibit()): the CACH at 0-11, the EMB at 66-69 and 86-89. */
static void
expect_signalling_words(void) {
    unsigned char cach_bits[DMR_CACH_INTERLEAVE_BITS];
    for (size_t i = 0; i < 12U; i++) {
        const int dibit = sent_dibit(i);
        cach_bits[dmr_cach_interleave[i * 2U]] = (unsigned char)((dibit >> 1) & 1);
        cach_bits[dmr_cach_interleave[(i * 2U) + 1U]] = (unsigned char)(dibit & 1);
    }
    unsigned char emb_bits[16];
    for (size_t i = 0; i < 4U; i++) {
        const int head = sent_dibit(66U + i);
        const int tail = sent_dibit(86U + i);
        emb_bits[i * 2U] = (unsigned char)((head >> 1) & 1);
        emb_bits[(i * 2U) + 1U] = (unsigned char)(head & 1);
        emb_bits[8U + (i * 2U)] = (unsigned char)((tail >> 1) & 1);
        emb_bits[8U + (i * 2U) + 1U] = (unsigned char)(tail & 1);
    }
    assert(g_tact_calls >= 5 && g_emb_calls >= 5);
    for (int w = 0; w < g_tact_calls && w < MAX_WORDS; w++) {
        assert(memcmp(g_tact[w], cach_bits, sizeof(g_tact[0])) == 0);
    }
    for (int w = 0; w < g_emb_calls && w < MAX_WORDS; w++) {
        assert(memcmp(g_emb[w], emb_bits, sizeof(g_emb[0])) == 0);
    }
}

/* The DSP output file (-Q) the reader appends a line to for each voice burst (dmr_ms_dump_dsp_output()). */
static char g_dsp_out_path[DSD_TEST_PATH_MAX];

static void
use_dsp_output(dsd_opts* opts) {
    const int fd = dsd_test_mkstemp(g_dsp_out_path, sizeof(g_dsp_out_path), "dmr_ms_polarity_dsp_out");
    assert(fd >= 0);
    (void)dsd_close(fd);
    opts->use_dsp_output = 1;
    DSD_SNPRINTF(opts->dsp_out_file, sizeof(opts->dsp_out_file), "%s", g_dsp_out_path);
}

/* Every burst of the superframe in the DSP output file as transmitted, burst A's too: one line each, slot 1, voice
   (0x10), then positions 12-143 as 66 hex nibbles, each two dibits at the polarity decoded. Every burst carries the
   same dibits at the same positions (sent_dibit()). The file is removed. */
static void
expect_dsp_output(void) {
    char expected[80];
    int n = DSD_SNPRINTF(expected, sizeof(expected), "%s", "1 10 ");
    assert(n == 5);
    for (size_t i = 6U; i < 72U; i++) {
        const int nibble = (sent_dibit(i * 2U) << 2) | sent_dibit((i * 2U) + 1U);
        n += DSD_SNPRINTF(expected + n, sizeof(expected) - (size_t)n, "%X", (unsigned int)nibble);
    }
    assert(n == 71);

    FILE* f = dsd_fopen_private(g_dsp_out_path, "r");
    assert(f != NULL);
    char text[1024];
    const size_t len = fread(text, 1U, sizeof(text) - 1U, f);
    (void)fclose(f);
    (void)dsd_remove_file(g_dsp_out_path);
    text[len] = '\0';

    /* Each burst's line starts with a newline. */
    int lines = 0;
    char* line = text;
    while (*line != '\0') {
        assert(*line == '\n');
        line++;
        char* end = strchr(line, '\n');
        if (end != NULL) {
            *end = '\0';
        }
        if (strcmp(line, expected) != 0) {
            DSD_FPRINTF(stderr, "DSP output line %d:\n  got      %s\n  expected %s\n", lines, line, expected);
        }
        assert(strcmp(line, expected) == 0);
        lines++;
        if (end == NULL) {
            break;
        }
        *end = '\n';
        line = end;
    }
    assert(lines == 6);
}

/* Burst A's debug burst line formatted once, from its positions 12-143 as transmitted (the polarity decoded); the
   format leaves out the CACH. */
static void
expect_debug_burst(void) {
    assert(g_debug_format_calls == 1);
    for (size_t i = 12U; i < 144U; i++) {
        assert(g_debug_payload[i] == sent_dibit(i));
    }
}

/* Burst A received at inverted polarity (@p inverted) and accepted by the hunt as @p synctype: its first 90 dibits as
   the hunt stored them (the polarity received, each with a soft metric), its last 54 as symbols the digitizer reads,
   then the rest of the superframe, through @p input. Runs the single-slot reader and checks burst A's three frames:
   every bit is the transmitted one, read back or live, at the confidence stored for it; and the burst the DSP output
   file and the debug burst line print: every position the transmitted dibit. */
static void
run_burst_a(input_kind input, int inverted, int synctype) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_rolling_buffers(state);
    g_hard_calls = 0;
    g_soft_calls = 0;
    g_frames = 0;
    DSD_MEMSET(g_bits, 0, sizeof(g_bits));
    DSD_MEMSET(g_conf, 0, sizeof(g_conf));
    DSD_MEMSET(g_is_soft, 0, sizeof(g_is_soft));

    opts->inverted_dmr = inverted;
    use_dsp_output(opts);
    opts->dmr_debug_burst = 1;
    g_debug_format_calls = 0;
    DSD_MEMSET(g_debug_payload, 0, sizeof(g_debug_payload));
    if (input != INPUT_LIVE) {
        opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
        state->symbol_replay_format =
            input == INPUT_SOFT_CAPTURE ? DSD_SYMBOL_REPLAY_FORMAT_SOFT : DSD_SYMBOL_REPLAY_FORMAT_LEGACY;
        state->symbol_replay_header_checked = 1;
    }
    state->synctype = synctype;
    state->lastsynctype = synctype;
    state->center = 0.0f;
    state->min = -3.0f;
    state->max = 3.0f;
    state->lmid = -2.0f;
    state->umid = 2.0f;
    state->dmr_color_code = 1;
    open_voice_gate(state);

    DSD_FPRINTF(stderr, "run_burst_a(input=%d, inverted=%d, synctype=%d)\n", (int)input, inverted, synctype);
    g_tact_calls = 0;
    g_emb_calls = 0;
    const int received_flip = inverted ? 2 : 0;
    for (size_t i = 0; i < 90U; i++) {
        *state->dmr_payload_p++ = sent_dibit(i) ^ received_flip;
        state->dmr_soft_p->reliability = 200U;
        state->dmr_soft_p->llr[0] = 180;
        state->dmr_soft_p->llr[1] = 140;
        state->dmr_soft_p++;
    }
    const long live_floor = (long)(state->dmr_soft_p - state->dmr_soft_buf);
    for (size_t i = 0; i < SYMBOLS; i++) {
        const int sent = sent_dibit((90U + i) % 144U);
        const int received = sent ^ received_flip;
        /* A capture's recorded dibit, at the polarity received; a legacy one replays it as its ideal level, which is
           also the level the symbol was received at. */
        g_recorded_dibits[i] = received;
        g_symbols[i] = dibit_level(received);
    }
    g_symbol_index = 0;
    g_input = input;

    dmrMSBootstrap(opts, state);

    expect_burst_a_frames(state, live_floor);
    expect_signalling_words();
    expect_dsp_output();
    expect_debug_burst();
    free_rolling_buffers(state);
    free(state);
    free(opts);
}

/* A NaN in a float symbol file inside burst A's live half (the second frame's dibit 28, burst position 100): the
   reader stands 0 in for it, and the vocoder gets both bits of that dibit at no confidence, where the thresholds
   centred on 0 measure an inner level at full confidence for the low bit. Its neighbours keep their measurements. */
static void
run_float_file_erasure(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    init_rolling_buffers(state);
    g_hard_calls = 0;
    g_soft_calls = 0;
    g_frames = 0;
    g_tact_calls = 0;
    g_emb_calls = 0;
    DSD_MEMSET(g_conf, 0, sizeof(g_conf));
    opts->audio_in_type = AUDIO_IN_SYMBOL_FLT;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->center = 0.0f;
    state->min = -3.0f;
    state->max = 3.0f;
    state->lmid = -2.0f;
    state->umid = 2.0f;
    state->dmr_color_code = 1;
    open_voice_gate(state);
    for (size_t i = 0; i < 90U; i++) {
        *state->dmr_payload_p++ = sent_dibit(i);
        state->dmr_soft_p->reliability = 200U;
        state->dmr_soft_p->llr[0] = 180;
        state->dmr_soft_p->llr[1] = 140;
        state->dmr_soft_p++;
    }
    for (size_t i = 0; i < SYMBOLS; i++) {
        g_symbols[i] = dibit_level(sent_dibit((90U + i) % 144U));
    }
    g_symbol_index = 0;
    g_input = INPUT_FLOAT_FILE;
    g_unusable_at = 10U;

    dmrMSBootstrap(opts, state);

    assert(g_frames >= 3 && g_soft_calls == g_frames);
    for (int k = 27; k <= 29; k++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
        const uint8_t high = g_conf[1][map->high_row][map->high_col];
        const uint8_t low = g_conf[1][map->low_row][map->low_col];
        if (k == 28) {
            assert(high == 0U && low == 0U);
        } else {
            assert(high == 255U && low == 255U);
        }
    }
    g_unusable_at = SIZE_MAX;
    g_input = INPUT_LIVE;
    free_rolling_buffers(state);
    free(state);
    free(opts);
}

int
main(void) {
    static const input_kind k_inputs[3] = {INPUT_LIVE, INPUT_LEGACY_CAPTURE, INPUT_SOFT_CAPTURE};
    for (size_t k = 0; k < 3U; k++) {
        /* Inverted BS voice on the single-slot reader: live, the digitizer corrects the live half and the reader
           the read-back; any symbol capture replays the live half as recorded, at the polarity received, and the
           reader flips both halves, the CACH and EMB too. */
        run_burst_a(k_inputs[k], 1, DSD_SYNC_DMR_BS_VOICE_NEG);
        /* Inverted MS voice: the digitizer leaves both halves as received, and the reader flips both. */
        run_burst_a(k_inputs[k], 1, DSD_SYNC_DMR_MS_VOICE);
        /* Normal polarity, on each sync. */
        run_burst_a(k_inputs[k], 0, DSD_SYNC_DMR_BS_VOICE_POS);
        run_burst_a(k_inputs[k], 0, DSD_SYNC_DMR_MS_VOICE);
    }
    run_float_file_erasure();
    DSD_FPRINTF(stdout, "DMR_MS_DIGITIZED_POLARITY: OK\n");
    return 0;
}
