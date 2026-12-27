// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Focused coverage for the DMR MS/direct-mode data collector.
 */

#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/safe_api.h"

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dmr_confidence.h"
#include "dmr_vcrypt.h"
#include "test_support.h"

static int g_stream[4096];
static size_t g_stream_index;
static int g_skip_calls;
static int g_skip_total;
static int g_reset_blocks_calls;
static int g_reception_ends;
static int g_capture_closes;
static int g_orphan_flushes;
static uint32_t g_applied_hz; /* the tuner's */
static int g_data_sync_calls;
static int g_data_sync_stereo;
static int g_data_sync_ms_mode;
static int g_data_sync_directmode;
static int g_data_sync_payload[144];
static uint8_t g_data_sync_reliability[144];
/* The soft history parallel to the read-back payload: its 90 entries, then room for the live dibits the soft reader
   appends, as digitize() appends them (getDibitSoft()). */
static dsd_dibit_soft_t g_cached_soft[90 + 2048];
static int g_mark_vc_sync_calls;
static int g_process_mbe_calls;
/* The voice frames the vocoder got, through either entry point: their bits in order (the first 24), and, for those
   processMbeFrameSoft() got, each bit's confidence. */
static int g_mbe_hard_calls;
static int g_mbe_soft_calls;
static char g_mbe_bits[24][4][24];
static int g_mbe_pos[24]; /* the superframe position published for each frame decoded, 0..17; -1 for none */
static uint8_t g_mbe_conf[24][4][24];
static int g_mbe_is_soft[24];
/* Whether the TYT keystream stub flips the cells tyt_flip_cell() names, as a keystream that changes bits does. */
static int g_tyt_flips;
static int g_play_ss3_calls;
static int g_ui_calls;
static int g_watchdog_history_calls;
static int g_watchdog_current_calls;
static int g_tyt_keystream_calls;
static int g_csi_keystream_calls;
static int g_data_burst_calls;
static int g_debug_dump_calls;
static int g_debug_format_calls;
static int g_alg_refresh_calls;
static int g_hytera_refresh_calls;
static int g_late_entry_calls;
/* The voice burst number and the three frames each late-entry MI call received, for the first ones. */
static uint8_t g_late_entry_vc[8];
static uint8_t g_late_entry_frames[8][3][4][24];
static int g_sbrc_calls;
static uint8_t g_sbrc_last_power;
static int g_held_frame_calls;
/* The frames held bursts logged, in order (the first 16). */
static char g_held_frames[16][4][24];
static int g_voice_sync_calls;
static int g_sm_tick_calls;
static int g_qr_ok = 1;
/* Colour codes the EMBs decode to, one per QR(16,7,6) decode in order (above 15: the decode fails), as noise gives
   them; NULL for the stream's own (load_voice_stream(): 11 in every EMB). */
static const uint8_t* g_qr_script;
static size_t g_qr_script_len;
static size_t g_qr_script_next;
/* The read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); SIZE_MAX for none. A skip over it counts too. */
static size_t g_boundary_at = SIZE_MAX;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; SIZE_MAX for none. */
static size_t g_interrupt_at = SIZE_MAX;
/* The read before which the stream's timeline breaks (dsd_state::symbol_clock_epoch), as an RTL landing's flush, a rigctl
   peer's move or a replay starting over breaks it; SIZE_MAX for none. A skip over it counts too. */
static size_t g_epoch_at = SIZE_MAX;
/* The sync anchor's calls (issue #834): the stream index each recording was armed at, and the word last named. */
static int g_hunt_arm_calls;
static size_t g_hunt_arm_at[8];
static int g_note_calls;
static int g_note_count;
static char g_note_sync[DSD_SYMBOL_ANCHOR_MAX_SYMS + 1];

static void
reset_fixture(void) {
    g_interrupt_at = SIZE_MAX;
    g_epoch_at = SIZE_MAX;
    g_stream_index = 0U;
    g_skip_calls = 0;
    g_skip_total = 0;
    g_reset_blocks_calls = 0;
    g_reception_ends = 0;
    g_capture_closes = 0;
    g_orphan_flushes = 0;
    g_applied_hz = 0U;
    g_data_sync_calls = 0;
    g_data_sync_stereo = 0;
    g_data_sync_ms_mode = 0;
    g_data_sync_directmode = 0;
    g_mark_vc_sync_calls = 0;
    g_process_mbe_calls = 0;
    g_mbe_hard_calls = 0;
    g_mbe_soft_calls = 0;
    DSD_MEMSET(g_mbe_bits, 0, sizeof(g_mbe_bits));
    DSD_MEMSET(g_mbe_conf, 0, sizeof(g_mbe_conf));
    DSD_MEMSET(g_mbe_is_soft, 0, sizeof(g_mbe_is_soft));
    g_tyt_flips = 0;
    g_play_ss3_calls = 0;
    g_ui_calls = 0;
    g_watchdog_history_calls = 0;
    g_watchdog_current_calls = 0;
    g_tyt_keystream_calls = 0;
    g_csi_keystream_calls = 0;
    g_data_burst_calls = 0;
    g_debug_dump_calls = 0;
    g_debug_format_calls = 0;
    g_alg_refresh_calls = 0;
    g_hytera_refresh_calls = 0;
    g_late_entry_calls = 0;
    DSD_MEMSET(g_late_entry_vc, 0, sizeof(g_late_entry_vc));
    DSD_MEMSET(g_late_entry_frames, 0, sizeof(g_late_entry_frames));
    g_sbrc_calls = 0;
    g_held_frame_calls = 0;
    DSD_MEMSET(g_held_frames, 0, sizeof(g_held_frames));
    g_voice_sync_calls = 0;
    g_sm_tick_calls = 0;
    g_qr_ok = 1;
    g_qr_script = NULL;
    g_qr_script_len = 0U;
    g_qr_script_next = 0U;
    g_boundary_at = SIZE_MAX;
    g_hunt_arm_calls = 0;
    g_note_calls = 0;
    g_note_count = 0;
    DSD_MEMSET(g_hunt_arm_at, 0, sizeof(g_hunt_arm_at));
    DSD_MEMSET(g_note_sync, 0, sizeof(g_note_sync));
    DSD_MEMSET(g_stream, 0, sizeof(g_stream));
    DSD_MEMSET(g_data_sync_payload, 0, sizeof(g_data_sync_payload));
    DSD_MEMSET(g_data_sync_reliability, 0, sizeof(g_data_sync_reliability));
    DSD_MEMSET(g_cached_soft, 0, sizeof(g_cached_soft));
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)out_analog_signal;
    if (g_stream_index == g_epoch_at && state != NULL) {
        dsd_state_begin_symbol_epoch(state);
    }
    if (state != NULL) {
        state->symbol_clock++; /* as the reader does: a read-back's invalid count lasts until the next symbol */
    }
    if (g_stream_index == g_boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (g_stream_index == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    assert(g_stream_index < (sizeof(g_stream) / sizeof(g_stream[0])));
    return g_stream[g_stream_index++] & 3;
}

/* The confidences the soft reader gives the two bits of the dibit at stream index @p i: never equal, and both move
   with the index. */
static uint8_t
stream_conf_high(size_t i) {
    return (uint8_t)(10U + (i % 200U));
}

static uint8_t
stream_conf_low(size_t i) {
    return (uint8_t)(245U - (i % 200U));
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    const size_t index = g_stream_index;
    int dibit = get_dibit_and_analog_signal(opts, state, NULL);
    dsd_dibit_soft_t soft;
    soft.reliability = (uint8_t)(150U + (index % 80U));
    soft.llr[0] = (int16_t)((index & 1U) != 0U ? stream_conf_high(index) : -(int)stream_conf_high(index));
    soft.llr[1] = (int16_t)((index & 2U) != 0U ? -(int)stream_conf_low(index) : stream_conf_low(index));
    /* As digitize() does: the soft history moves on with every dibit read. */
    if (state != NULL && state->dmr_soft_buf == g_cached_soft && state->dmr_soft_p != NULL
        && state->dmr_soft_p < g_cached_soft + (sizeof(g_cached_soft) / sizeof(g_cached_soft[0]))) {
        *state->dmr_soft_p = soft;
        state->dmr_soft_p++;
    }
    if (out_soft != NULL) {
        *out_soft = soft;
    }
    return dibit;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    (void)opts;
    if (g_boundary_at >= g_stream_index && g_boundary_at < g_stream_index + (size_t)count && state != NULL) {
        state->carrier_seq++;
    }
    if (g_interrupt_at >= g_stream_index && g_interrupt_at < g_stream_index + (size_t)count && state != NULL) {
        state->input_interrupted = 1;
    }
    if (g_epoch_at >= g_stream_index && g_epoch_at < g_stream_index + (size_t)count && state != NULL) {
        dsd_state_begin_symbol_epoch(state);
    }
    g_skip_calls++;
    g_skip_total += count;
    g_stream_index += (size_t)count;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_format_local_datetime(time_t timestamp, dsd_local_datetime_format format, char* out, size_t out_size) {
    (void)timestamp;
    (void)format;
    DSD_SNPRINTF(out, out_size, "%s", "00:00:00");
    return 1;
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
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_reset_blocks_calls++;
}

void
dsd_symbol_arm_hunt_sync_anchor(dsd_state* state) {
    (void)state;
    if (g_hunt_arm_calls < (int)(sizeof(g_hunt_arm_at) / sizeof(g_hunt_arm_at[0]))) {
        g_hunt_arm_at[g_hunt_arm_calls] = g_stream_index;
    }
    g_hunt_arm_calls++;
}

void
dsd_symbol_note_sync_anchor(const dsd_state* state, const char* sync_dibits, int count) {
    (void)state;
    assert(count > 0 && count <= DSD_SYMBOL_ANCHOR_MAX_SYMS);
    g_note_calls++;
    g_note_count = count;
    DSD_MEMCPY(g_note_sync, sync_dibits, (size_t)count);
    g_note_sync[count] = '\0';
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_data_sync(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    g_data_sync_calls++;
    g_data_sync_stereo = state->dmr_stereo;
    g_data_sync_ms_mode = state->dmr_ms_mode;
    g_data_sync_directmode = state->directmode;
    assert(strcmp(state->slot1light, "") == 0);
    assert(strcmp(state->slot2light, "") == 0);
    DSD_MEMCPY(g_data_sync_payload, state->dmr_stereo_payload, sizeof(g_data_sync_payload));
    DSD_MEMCPY(g_data_sync_reliability, state->dmr_stereo_reliab, sizeof(g_data_sync_reliability));
}

bool
// NOLINTNEXTLINE(misc-use-internal-linkage)
Hamming_7_4_decode(unsigned char* rx_bits) {
    (void)rx_bits;
    return true;
}

bool
// NOLINTNEXTLINE(misc-use-internal-linkage)
QR_16_7_6_decode(unsigned char* rx_bits) {
    if (g_qr_script != NULL && g_qr_script_next < g_qr_script_len) {
        const uint8_t cc = g_qr_script[g_qr_script_next++];
        if (cc > 15U) {
            return false;
        }
        for (int i = 0; i < 4; i++) {
            rx_bits[i] = (unsigned char)((cc >> (3 - i)) & 1U);
        }
        rx_bits[4] = 1U; /* the PI/power bit */
        return true;
    }
    return g_qr_ok != 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_signal_search_note_evidence(const dsd_state* state, const char* protocol, uint32_t target, uint32_t source,
                                const char* access) {
    (void)state;
    (void)protocol;
    (void)target;
    (void)source;
    (void)access;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_mark_vc_sync(dsd_state* state) {
    (void)state;
    g_mark_vc_sync_calls++;
}

/* The voice crypto continuity is dmr_vcrypt.c's business (issue #729); MS data never decodes voice. */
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
    state->dmr_voice_ks_pos[slot & 1U] = (int)(vc - 1U) * 3 + (int)frame + 1; /* as the decoder's own does */
}

void
dmr_vcrypt_clear_frame(dsd_state* state, uint8_t slot) {
    state->dmr_voice_ks_pos[slot & 1U] = 0;
}

static void
note_frame_position(const dsd_state* state) {
    if (g_process_mbe_calls < 24) {
        g_mbe_pos[g_process_mbe_calls] = state->dmr_voice_ks_pos[state->currentslot & 1] - 1;
    }
}

/* The @p count frames decoded carry superframe positions @p first on, one after the other. */
static void
expect_positions_from(int first, int count) {
    assert(g_process_mbe_calls == count);
    for (int i = 0; i < count; i++) {
        assert(g_mbe_pos[i] == first + i);
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DMR);
    (void)opts;
    (void)imbe_fr;
    (void)imbe7100_fr;
    assert(ambe_fr != NULL);
    note_frame_position(state);
    if (g_process_mbe_calls < 24) {
        DSD_MEMCPY(g_mbe_bits[g_process_mbe_calls], ambe_fr, sizeof(g_mbe_bits[0]));
    }
    g_mbe_hard_calls++;
    g_process_mbe_calls++;
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DMR);
    (void)opts;
    assert(imbe_fr == NULL && imbe7100_fr == NULL && ambe_fr != NULL);
    note_frame_position(state);
    if (g_process_mbe_calls < 24) {
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                g_mbe_bits[g_process_mbe_calls][row][col] = (char)ambe_fr[row][col].bit;
                g_mbe_conf[g_process_mbe_calls][row][col] = ambe_fr[row][col].reliability;
            }
        }
        g_mbe_is_soft[g_process_mbe_calls] = 1;
    }
    g_mbe_soft_calls++;
    g_process_mbe_calls++;
}

void
dsd_mbe_log_held_ambe_frame(const dsd_opts* opts, char ambe_fr[4][24]) {
    (void)opts;
    if (g_held_frame_calls < 16) {
        DSD_MEMCPY(g_held_frames[g_held_frame_calls], ambe_fr, sizeof(g_held_frames[0]));
    }
    g_held_frame_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
playSynthesizedVoiceSS3(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_play_ss3_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_dmr_mix_store_frame(dsd_state* state, int slot, int frame) {
    (void)state;
    (void)slot;
    (void)frame;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_telemetry_is_active(void) {
    return 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_telemetry_publish_both_and_redraw(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    g_ui_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_note_reception_end(dsd_opts* opts, dsd_state* state, int followed_since, int receiver_left) {
    (void)opts;
    (void)state;
    assert(followed_since == 0 && receiver_left == 1);
    g_reception_ends++;
}

uint32_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_follow_count(void) {
    return 3U;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    (void)opts;
    (void)state;
    assert(slot_mask == DSD_MBE_OUT_BOTH && DSD_SYNC_IS_DMR(synctype));
    g_capture_closes++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_flush_orphan_recordings(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_orphan_flushes++;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_rtl_stream_metrics_hook_applied_center_freq(uint32_t* out_freq_hz) {
    *out_freq_hz = g_applied_hz;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
    g_watchdog_history_calls++;
    g_watchdog_current_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
tyt16_ambe2_codeword_keystream(const dsd_state* state, char ambe_fr[4][24], int fnum) {
    (void)state;
    (void)fnum;
    if (g_tyt_flips) {
        for (int k = 0; k < 36; k += 7) {
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
            if ((k & 1) != 0) {
                ambe_fr[map->low_row][map->low_col] ^= 1;
            } else {
                ambe_fr[map->high_row][map->high_col] ^= 1;
            }
        }
    }
    g_tyt_keystream_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
csi72_ambe2_codeword_keystream(dsd_state* state, char ambe_fr[4][24]) {
    (void)state;
    (void)ambe_fr;
    g_csi_keystream_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_data_burst_handler(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst,
                       const uint8_t* reliab98) {
    (void)opts;
    (void)state;
    (void)info;
    (void)reliab98;
    if (databurst == 0xEBU) {
        DSD_FPRINTF(stderr, "<EB>"); /* stands for the embedded LC's prints, which leave their line open */
    }
    g_data_burst_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_debug_dump_burst(const dsd_opts* opts, const dsd_state* state, uint8_t slot_index, uint8_t burst_type) {
    (void)opts;
    (void)state;
    (void)slot_index;
    (void)burst_type;
    g_debug_dump_calls++;
}

size_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_debug_format_burst_payload(char* out, size_t out_size, const int payload[144], uint8_t slot_index,
                               uint8_t burst_type) {
    (void)payload;
    (void)slot_index;
    (void)burst_type;
    if (out_size == 0U) {
        return 0U;
    }
    g_debug_format_calls++;
    out[0] = '\0';
    return 0U;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_alg_refresh(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_alg_refresh_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
hytera_enhanced_alg_refresh(dsd_state* state) {
    (void)state;
    g_hytera_refresh_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_late_entry_mi_fragment(dsd_opts* opts, dsd_state* state, uint8_t vc, uint8_t ambe_fr[4][24],
                           uint8_t ambe_fr2[4][24], uint8_t ambe_fr3[4][24]) {
    (void)opts;
    (void)state;
    if (g_late_entry_calls < 8) {
        g_late_entry_vc[g_late_entry_calls] = vc;
        DSD_MEMCPY(g_late_entry_frames[g_late_entry_calls][0], ambe_fr, sizeof(g_late_entry_frames[0][0]));
        DSD_MEMCPY(g_late_entry_frames[g_late_entry_calls][1], ambe_fr2, sizeof(g_late_entry_frames[0][1]));
        DSD_MEMCPY(g_late_entry_frames[g_late_entry_calls][2], ambe_fr3, sizeof(g_late_entry_frames[0][2]));
    }
    g_late_entry_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sbrc(dsd_opts* opts, dsd_state* state, uint8_t power) {
    (void)state;
    /* Every SB/RC print ends its line under -Z; without it the burst's caller ends it. With no power value (9: burst
       F's EMB gave none) dmr_sbrc() prints nothing. */
    if (power != 9U) {
        DSD_FPRINTF(stderr, opts->payload == 1 ? "<SBRC>\n" : "<SBRC>");
    }
    g_sbrc_calls++;
    g_sbrc_last_power = power;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_emit_voice_sync(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    (void)slot;
    g_voice_sync_calls++;
}

dmr_sm_ctx_t*
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_get_ctx(void) {
    static dmr_sm_ctx_t ctx;
    return &ctx;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_sm_tick_ctx(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    (void)ctx;
    (void)opts;
    (void)state;
    g_sm_tick_calls++;
}

/* A call already under way on colour code @p cc: the colour-code gate locked on it and slot 1's voice gate open
   (dmr_confidence.c), as the call's earlier bursts left them. load_voice_stream() puts colour code 11 in the EMBs
   dmrMS() reads from the start of the stream, and 1 in those dmrMSBootstrap() reads after its burst's live half. */
static void
open_voice_gate(dsd_state* state, uint8_t cc) {
    state->dmr_confidence_locked = 1U;
    state->dmr_confidence_color_code = cc;
    state->dmr_confidence_candidate_cc = 16U;
    state->dmr_confidence_candidate_count = 0U;
    state->dmr_confidence_voice_sync_seen[0] = 1U;
    state->dmr_confidence_voice_open[0] = 1U;
    state->dmr_confidence_voice_count[0] = 2U;
}

static void
script_embs(const uint8_t* ccs, size_t count) {
    g_qr_script = ccs;
    g_qr_script_len = count;
    g_qr_script_next = 0U;
}

/* The DSP output file (-Q) the bursts write to: dmr_ms_dump_dsp_output() appends one line per burst. */
static char g_dsp_out_path[DSD_TEST_PATH_MAX];

static void
use_dsp_output(dsd_opts* opts) {
    const int fd = dsd_test_mkstemp(g_dsp_out_path, sizeof(g_dsp_out_path), "dmr_ms_dsp_out");
    assert(fd >= 0);
    (void)dsd_close(fd);
    opts->use_dsp_output = 1;
    DSD_SNPRINTF(opts->dsp_out_file, sizeof(opts->dsp_out_file), "%s", g_dsp_out_path);
}

/* The lines the bursts wrote to the DSP output file; the file is removed. */
static int
dsp_output_lines(void) {
    FILE* f = dsd_fopen_private(g_dsp_out_path, "rb");
    assert(f != NULL);
    int lines = 0;
    for (int c = fgetc(f); c != EOF; c = fgetc(f)) {
        lines += c == '\n';
    }
    (void)fclose(f);
    (void)dsd_remove_file(g_dsp_out_path);
    return lines;
}

static void
load_voice_stream(void) {
    for (size_t i = 0; i < (sizeof(g_stream) / sizeof(g_stream[0])); i++) {
        g_stream[i] = (int)(i & 3U);
    }
}

static void
prepare_state(dsd_state* state, int payload[90]) {
    DSD_MEMSET(state, 0, sizeof(*state));
    for (size_t i = 0; i < 90U; i++) {
        payload[i] = (int)(i & 3U);
        g_cached_soft[i].reliability = (uint8_t)(40U + i);
    }
    state->dmr_payload_p = payload + 90;
    state->dmr_soft_buf = g_cached_soft;
    state->dmr_soft_p = g_cached_soft + 90;
    state->dmr_color_code = 16;
    state->dmr_stereo = 7;
    state->dmr_ms_mode = 8;
    state->directmode = 1;
    DSD_SNPRINTF(state->slot1light, sizeof(state->slot1light), "%s", "stale1");
    DSD_SNPRINTF(state->slot2light, sizeof(state->slot2light), "%s", "stale2");
}

static void
load_live_half(void) {
    for (size_t i = 0; i < 54U; i++) {
        g_stream[i] = (int)((i + 1U) & 3U);
    }
    for (size_t i = 54U; i < 264U; i++) {
        g_stream[i] = 3;
    }
}

static void
test_ms_data_collects_payload_and_cleans_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_live_half();

    dmrMSData(&opts, &state);

    assert(g_data_sync_calls == 1);
    assert(g_data_sync_stereo == 1);
    assert(g_data_sync_ms_mode == 1);
    assert(g_data_sync_directmode == 1);
    assert(g_stream_index == 264U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
    assert(g_data_sync_payload[0] == payload[0]);
    assert(g_data_sync_payload[89] == payload[89]);
    assert(g_data_sync_payload[90] == g_stream[0]);
    assert(g_data_sync_payload[143] == g_stream[53]);
    assert(g_data_sync_reliability[0] == g_cached_soft[0].reliability);
    assert(g_data_sync_reliability[89] == g_cached_soft[89].reliability);
    assert(g_data_sync_reliability[90] == 150U);
    assert(g_data_sync_reliability[143] == 203U);
    for (size_t i = 0; i < 144U; i++) {
        assert(state.dmr_stereo_payload[i] == 1);
    }
}

static void
test_ms_data_applies_inversion_to_cached_and_live_halves(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_live_half();
    opts.inverted_dmr = 1;

    dmrMSData(&opts, &state);

    assert(g_data_sync_calls == 1);
    assert(g_data_sync_payload[0] == ((payload[0] ^ 2) & 3));
    assert(g_data_sync_payload[1] == ((payload[1] ^ 2) & 3));
    assert(g_data_sync_payload[89] == ((payload[89] ^ 2) & 3));
    assert(g_data_sync_payload[90] == ((g_stream[0] ^ 2) & 3));
    assert(g_data_sync_payload[143] == ((g_stream[53] ^ 2) & 3));
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
}

static void
test_ms_voice_cycle_processes_frames_and_cleans_mode_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();

    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 2;
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    state.payload_algid = 0x02;
    state.static_ks_counter[0] = 7;
    state.vertex_ks_counter[0] = 8;
    state.vertex_ks_active_idx[0] = 2;
    state.vertex_ks_warned[0] = 1;
    state.tyt_bp = 1;
    state.csi_ee = 1;
    open_voice_gate(&state, 11U);

    dmrMS(&opts, &state);

    assert(g_voice_sync_calls == 5);
    assert(g_process_mbe_calls == 15);
    assert(g_play_ss3_calls == 5);
    assert(g_late_entry_calls == 5);
    assert(g_tyt_keystream_calls == 15);
    assert(g_csi_keystream_calls == 15);
    assert(g_data_burst_calls == 1);
    assert(g_sbrc_calls == 1);
    assert(g_alg_refresh_calls == 1);
    assert(g_hytera_refresh_calls == 1);
    assert(g_ui_calls == 4);
    assert(g_watchdog_history_calls == 4);
    assert(g_watchdog_current_calls == 4);
    assert(g_sm_tick_calls == 4);
    assert(g_mark_vc_sync_calls == 5);
    assert(g_debug_dump_calls == 5);
    assert(g_skip_total == 720);
    assert(g_stream_index == 1506U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
    assert(state.static_ks_counter[0] == 0);
    assert(state.vertex_ks_counter[0] == 0);
    assert(state.vertex_ks_active_idx[0] == -1);
    assert(state.vertex_ks_warned[0] == 0);
}

/* Issue #637: a CACH an input interruption cut is erasures: it never completes the two TACTs that prove the lane's
   over-the-air slot. */
static void
test_interrupted_cach_proves_no_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    /* Whichever slot the cut CACH would name, an earlier burst naming it must not be completed by it. */
    for (int candidate = DSD_DMR_MONO_RX_TS1; candidate <= DSD_DMR_MONO_RX_TS2; candidate++) {
        reset_fixture();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        load_voice_stream();
        state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
        state.dmr_mono_rx_slot = DSD_DMR_MONO_RX_PENDING;
        state.dmr_mono_rx_candidate = (uint8_t)candidate;
        g_interrupt_at = g_stream_index + 5U;

        dmrMS(&opts, &state);

        assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
        g_interrupt_at = SIZE_MAX;
    }
}

/* Float output (-y) plays through the same DMR stereo mix as 16-bit output (#652). */
static void
test_ms_voice_cycle_plays_float_on_one_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();

    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    open_voice_gate(&state, 11U);

    dmrMS(&opts, &state);

    assert(g_process_mbe_calls == 15);
    assert(g_play_ss3_calls == 5);
}

static void
test_ms_bootstrap_uses_cached_payload_then_enters_voice_cycle(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();

    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    use_dsp_output(&opts);
    opts.dmr_debug_burst = 1;
    state.dmr_color_code = 5;
    open_voice_gate(&state, 1U);

    dmrMSBootstrap(&opts, &state);

    assert(g_voice_sync_calls == 6);
    assert(g_process_mbe_calls == 18);
    assert(g_play_ss3_calls == 6);
    expect_positions_from(0, 18);
    // Every voice burst hands its fragments over; dmr_late_entry_mi_fragment() itself skips a Hytera Enhanced call
    // (issue #657), so the MS path no longer reads a session-wide setting for it.
    assert(g_late_entry_calls == 6);
    assert(g_debug_format_calls == 1);
    assert(dsp_output_lines() == 6);
    assert(g_skip_total == 864);
    assert(g_stream_index == 1704U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
}

/* Discussion #900 B7: an MBC is consecutive bursts, so the voice burst the bootstrap reads ends the one being assembled
   (dsd_state::dmr_mbc_armed). */
static void
test_ms_bootstrap_voice_disarms_the_mbc(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    state.dmr_color_code = 5;
    open_voice_gate(&state, 1U);
    state.dmr_mbc_armed[0] = 1U;

    dmrMSBootstrap(&opts, &state);

    assert(state.dmr_mbc_armed[0] == 0U);
}

/* The frame sync accepted the burst with the oldest of its 90 dibits read back not the stream's (a cold start or an
   acquisition reset: dsd_state_sync_readback_invalid()). 60 of them reach into the second AMBE frame's buffered part:
   the first two frames are not decoded, nor the burst's late-entry fragments, its debug dump or its DSP output line,
   which carry them; the third, read live, decodes, and the voice cycle goes on as before. 12 reach only the CACH, which
   the bootstrap takes nothing from: every frame decodes, the late-entry fragments too. */
static void
test_ms_bootstrap_decodes_no_frame_it_did_not_read_back(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 2;
    use_dsp_output(&opts);
    opts.dmr_debug_burst = 1;
    state.dmr_color_code = 5;
    open_voice_gate(&state, 1U);
    dsd_state_note_sync_readback(&state, 60);

    dmrMSBootstrap(&opts, &state);

    assert(g_voice_sync_calls == 6);
    assert(g_process_mbe_calls == 16);
    expect_positions_from(2, 16); /* the third frame first, at its own place in the superframe */
    assert(g_play_ss3_calls == 6);
    assert(g_late_entry_calls == 5);
    assert(g_debug_format_calls == 0);
    assert(dsp_output_lines() == 5);
    assert(g_stream_index == 1704U);

    reset_fixture();
    prepare_state(&state, payload);
    load_voice_stream();
    state.dmr_color_code = 5;
    open_voice_gate(&state, 1U);
    dsd_state_note_sync_readback(&state, 12);
    use_dsp_output(&opts);

    dmrMSBootstrap(&opts, &state);

    assert(g_process_mbe_calls == 18);
    assert(g_late_entry_calls == 6);
    assert(g_debug_format_calls == 0);
    assert(dsp_output_lines() == 5);
    assert(g_stream_index == 1704U);
}

/* A data burst accepted with any of its 90 dibits read back not the stream's: its CACH and the first halves of its
   payload and slot type are among them, so nothing of it decodes; it is read past as a decoded burst is. */
static void
test_ms_data_not_read_back_whole_decodes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_live_half();
    dsd_state_note_sync_readback(&state, 1);

    dmrMSData(&opts, &state);

    assert(g_data_sync_calls == 0);
    assert(g_stream_index == 264U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
}

static void
test_ms_bootstrap_plays_short_on_one_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();

    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 1;
    open_voice_gate(&state, 1U);

    dmrMSBootstrap(&opts, &state);

    assert(g_process_mbe_calls == 18);
    assert(g_play_ss3_calls == 6);
}

/* Issue #575: the engine puts dmr_color_code back to 16 ("not decoded") at every carrier boundary, and only the
 * colour-code gate's lock on decoded EMBs sets it again (issue #834). A failed decode must leave the unknown value,
 * never invent one, and the gate's lock on the next good ones sets this carrier's code. load_voice_stream() puts colour
 * code 11 in every embedded signalling field. */
static void
test_ms_colour_code_stays_unknown_until_the_embedded_code_decodes(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    state.dmr_color_code = 16;

    g_qr_ok = 0;
    dmrMS(&opts, &state);
    assert(state.dmr_color_code == 16);

    reset_fixture();
    load_voice_stream();
    g_qr_ok = 1;
    dmr_confidence_note_voice_sync(&state, 0U); /* the superframe's burst A, as dmrMSBootstrap() notes it */
    dmrMS(&opts, &state);
    assert(state.dmr_color_code == 11);
    assert(state.color_code == 11);
}

/* The embedded colour code of a direct-mode or mobile carrier the gate locked on is the carrier's: another one than a
   decoded one is another system on the carrier, so the RAS evidence goes (dmr_ras_reset()); the same code keeps it.
   load_voice_stream() puts colour code 11 in every embedded signalling field. */
static void
test_ms_embedded_colour_change_resets_ras(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    g_qr_ok = 1;
    state.dmr_color_code = 11;
    dmr_ras_note_signature(&state);
    dmr_ras_note_signature(&state);
    assert(dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
    dmr_confidence_note_voice_sync(&state, 0U);
    dmrMS(&opts, &state);
    assert(state.dmr_color_code == 11);
    assert(dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) != 0U);

    reset_fixture();
    load_voice_stream();
    g_qr_ok = 1;
    /* Colour code 3 decoded (an MS data burst's slot type publishes it), the gate yet to lock on this transmission. */
    dmr_confidence_reset(&state);
    state.dmr_color_code = 3;
    dmr_confidence_note_voice_sync(&state, 0U);
    dmrMS(&opts, &state);
    assert(state.dmr_color_code == 11);
    assert(!dmr_ras_confirmed(&state) && (state.rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
}

/* Issue #575: the carrier boundary moved the carrier count (a replay read adopting a recorded retune) while a voice
   superframe was collected. The sixth burst assembles the embedded LC from the four before it, which belong to the
   carrier left whether the boundary came inside the sixth burst's read or in the other slot's burst skipped before it:
   decoding it would publish the old call after the boundary ended it. The burst read across or after the move is
   dropped with the rest of the superframe, as on a sync loss. */
static void
test_ms_voice_superframe_split_by_a_carrier_boundary_is_dropped(void) {
    static const size_t boundaries[2] = {1152U + 100U, 1100U}; /* inside the sixth burst; inside the skip before it */
    for (size_t b = 0; b < 2U; b++) {
        static dsd_opts opts;
        static dsd_state state;
        reset_fixture();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        load_voice_stream();
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        open_voice_gate(&state, 11U);
        g_boundary_at = boundaries[b];

        dmrMS(&opts, &state);

        assert(state.carrier_seq == 1U);
        assert(g_data_burst_calls == 0);
        assert(g_sbrc_calls == 0);
        assert(g_process_mbe_calls == 12);
        assert(g_late_entry_calls == 4);
        assert(state.dmr_stereo == 0);
        assert(state.dmr_ms_mode == 0);
    }
}

/* A break in the stream's timeline does the same (issue #1176): what comes after it is another reception's. The sixth burst
   completes no embedded LC of the left call, wherever the break falls before its end, and the reader reads one
   dibit of the next stream. The voice gate closes, also when the break falls in
   what is read ahead after a whole superframe, so the next burst A plays nothing before its own bursts open the gate. */
static void
test_ms_voice_superframe_split_by_a_timeline_break_is_dropped(void) {
    static const struct {
        size_t at;                      /* the read the break falls before; SIZE_MAX for none */
        size_t read_to;                 /* the dibits read, the skipped ones among them */
        int lcs;                        /* the embedded LCs burst F dispatched */
    } k_case[] = {{SIZE_MAX, 1506U, 1}, /* the control: five bursts, then the read-ahead */
                  {1100U, 1101U, 0},    /* the skip before the sixth burst */
                  {1152U, 1153U, 0},    /* its first dibit */
                  {1152U + 30U, 1183U, 0},  {1152U + 70U, 1223U, 0},
                  {1152U + 100U, 1253U, 0}, {1350U, 1351U, 1}, /* the read-ahead's skip */
                  {1470U, 1471U, 1}};

    for (size_t c = 0; c < sizeof(k_case) / sizeof(k_case[0]); c++) {
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        reset_fixture();
        load_voice_stream();
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        open_voice_gate(state, 11U);
        state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_TS1; /* proven by the call, and a TACT seen toward another proof */
        state->dmr_mono_rx_candidate = DSD_DMR_MONO_RX_TS2;
        g_epoch_at = k_case[c].at;

        dmrMS(opts, state);

        const int broken = k_case[c].at != SIZE_MAX;
        assert(g_data_burst_calls == k_case[c].lcs && g_sbrc_calls == k_case[c].lcs);
        assert(g_process_mbe_calls == 12 + (3 * k_case[c].lcs));
        assert(g_stream_index == k_case[c].read_to);
        assert(state->dmr_confidence_voice_open[0] == (broken ? 0U : 1U));
        assert(state->dmr_confidence_locked == (broken ? 0U : 1U));
        assert(state->dmr_color_code == 11); /* until the gate locks again */
        assert(g_reset_blocks_calls == broken);
        assert(state->dmr_mono_rx_slot == (broken ? DSD_DMR_MONO_RX_PENDING : DSD_DMR_MONO_RX_TS1));
        assert(state->dmr_mono_rx_candidate == (broken ? DSD_DMR_MONO_RX_NONE : DSD_DMR_MONO_RX_TS2));
        assert(g_reception_ends == broken); /* the next reception's voice is not this call's */
        assert(state->dmr_lane_voice_held == broken && g_capture_closes == broken && g_orphan_flushes == broken);
        assert(state->dmrburstL == (broken ? 17U : 16U));
        assert(state->dmr_stereo == 0 && state->dmr_ms_mode == 0);
        free(state);
        free(opts);
    }
}

/* The tuner stayed on the carrier under the break (an RTL stream's flush for a PPM correction): the call goes on, not held. */
static void
test_ms_break_on_the_same_carrier_keeps_the_call(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    reset_fixture();
    load_voice_stream();
    opts->pulse_digi_out_channels = 1;
    opts->audio_in_type = AUDIO_IN_RTL;
    g_applied_hz = 450000000U;
    open_voice_gate(state, 11U);
    g_epoch_at = 1152U + 30U;

    dmrMS(opts, state);

    assert(state->dmr_confidence_locked == 0U); /* the reception is found again */
    assert(g_reception_ends == 0 && state->dmr_lane_voice_held == 0U);
    free(state);
    free(opts);
}

/* One EMB before a break and one after it are two receptions': the second must not complete the lock the first began. */
static void
test_ms_break_ends_an_unproven_colour_code(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    reset_fixture();
    load_voice_stream();
    opts->pulse_digi_out_channels = 1;
    state->dmr_color_code = 16;
    dmr_confidence_note_voice_sync(state, 0U);
    g_epoch_at = 288U + 40U; /* in the second burst */

    dmrMS(opts, state);

    assert(state->dmr_confidence_locked == 0U && state->dmr_confidence_candidate_count == 0U);
    dmr_confidence_note_voice_sync(state, 0U);
    assert(dmr_confidence_note_voice_burst(NULL, state, 0U, 11U) == DMR_CONFIDENCE_PENDING);
    assert(state->dmr_confidence_voice_open[0] == 0U && g_process_mbe_calls == 0);
    free(state);
    free(opts);
}

/* A break and an input interruption on one read: a gap in the radio stream is the engine's to settle, a command's or a search's
   yield is not, so after one the reader still resets the gate and clears its hint. */
static void
test_ms_break_with_an_interruption_is_settled_once(void) {
    for (int gap = 0; gap < 2; gap++) {
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        reset_fixture();
        load_voice_stream();
        opts->floating_point = 1;
        opts->pulse_digi_out_channels = 1;
        open_voice_gate(state, 11U);
        state->input_interrupt_reason = gap ? DSD_INTERRUPT_STREAM_GAP : DSD_INTERRUPT_SEARCH;
        g_epoch_at = 1152U + 30U;
        g_interrupt_at = g_epoch_at;

        dmrMS(opts, state);

        assert(g_data_burst_calls == 0 && g_process_mbe_calls == 12);
        assert(state->dmr_confidence_voice_open[0] == (gap ? 1U : 0U));
        assert(state->dmrburstL == (gap ? 16U : 17U) && g_reset_blocks_calls == (gap ? 0 : 1));
        free(state);
        free(opts);
    }
}

/* A carrier boundary begins a new timeline too (dsd_engine_carrier_boundary()), but settles what the carrier left itself: the
   reader still reads on to the next sync and arms its recording there, and clears nothing. */
static void
test_ms_carrier_boundary_with_its_timeline_primes_the_next_sync(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    reset_fixture();
    load_voice_stream();
    opts->floating_point = 1;
    opts->pulse_digi_out_channels = 1;
    open_voice_gate(state, 11U);
    state->dmr_ras_signatures = 1U;
    g_boundary_at = 1152U + 100U;
    g_epoch_at = 1152U + 100U;

    dmrMS(opts, state);

    assert(state->carrier_seq == 1U && g_data_burst_calls == 0);
    assert(g_stream_index == 1506U && g_hunt_arm_calls == 1);
    assert(state->dmr_confidence_voice_open[0] == 1U && state->dmr_ras_signatures == 1U && g_reset_blocks_calls == 0);
    free(state);
    free(opts);
}

/* Burst A of the frame sync's find, and the other slot's time after it: a break in either ends the superframe there. */
static void
test_ms_bootstrap_split_by_a_timeline_break_is_dropped(void) {
    static const struct {
        size_t at;
        size_t read_to;
        int frames;
    } k_case[] = {{30U, 31U, 0}, {100U, 101U, 3}};

    for (size_t c = 0; c < sizeof(k_case) / sizeof(k_case[0]); c++) {
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        static int payload[90];
        reset_fixture();
        prepare_state(state, payload);
        load_voice_stream();
        opts->pulse_digi_out_channels = 1;
        open_voice_gate(state, 1U);
        state->dmr_color_code = 1;
        g_epoch_at = k_case[c].at;

        dmrMSBootstrap(opts, state);

        assert(g_process_mbe_calls == k_case[c].frames);
        assert(g_stream_index == k_case[c].read_to);
        assert(state->dmr_confidence_voice_open[0] == 0U);
        assert(state->dmr_confidence_locked == 0U && state->dmr_color_code == 1);
        assert(state->dmr_stereo == 0 && state->dmr_ms_mode == 0);
        free(state);
        free(opts);
    }
}

/* The carrier boundary moved while the first burst's EMB was read: the EMB straddles two carriers, so its colour code is
   neither the carrier's (dmr_color_code) nor the new carrier's received identity, and the superframe plays nothing. */
static void
test_ms_voice_emb_split_by_a_carrier_boundary_notes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();
    opts.floating_point = 1;
    opts.pulse_digi_out_channels = 1;
    state.dmr_color_code = 16;
    g_boundary_at = 70U;

    dmrMS(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(state.dmr_color_code == 16);
    assert(state.rx_id.valid == 0U);
    assert(g_process_mbe_calls == 0);
}

/* The burst the frame sync found: its live second half comes after the move, so nothing in it decodes and the voice
   cycle does not start on it. */
static void
test_ms_bootstrap_split_by_a_carrier_boundary_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 1;
    g_boundary_at = 30U;

    dmrMSBootstrap(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(g_process_mbe_calls == 0);
    assert(g_play_ss3_calls == 0);
    assert(g_late_entry_calls == 0);
    assert(g_skip_calls == 0);
    assert(g_stream_index == 54U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
}

/* A data burst whose live half came after the move: its slot type, read whole before the move once the boundary falls in
   the second half's payload, would publish the carrier left's colour code after the boundary forgot it. */
static void
test_ms_data_split_by_a_carrier_boundary_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_live_half();
    g_boundary_at = 20U;

    dmrMSData(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(g_data_sync_calls == 0);
    assert(g_stream_index == 264U);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
    assert(state.directmode == 0);
}

/* A Signal search that leaves the superframe (its visit ended, or a command came), or a live read that gives up on a
   stalled input, cuts a burst: from the cut every symbol is an erasure getSymbol() stood in. All-zero bits are a valid
   QR(16,7,6) codeword, so a cut EMB must not set the colour code; the burst it cut and every burst after it plays
   nothing. The bursts read whole before the cut stand. */
static void
test_ms_voice_superframe_cut_by_an_input_interruption_is_dropped(void) {
    static const size_t cuts[3] = {70U, 576U + 10U,
                                   1100U}; /* the first EMB; the third burst; the skip before the last */
    static const int frames_before[3] = {0, 6, 12};
    for (size_t c = 0; c < 3U; c++) {
        static dsd_opts opts;
        static dsd_state state;
        reset_fixture();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        load_voice_stream();
        opts.floating_point = 1;
        opts.pulse_digi_out_channels = 1;
        open_voice_gate(&state, 11U);
        state.dmr_color_code = 16;
        g_interrupt_at = cuts[c];

        dmrMS(&opts, &state);

        assert(state.input_interrupted == 1);
        assert(state.carrier_seq == 0U);
        assert(state.dmr_color_code == (frames_before[c] != 0 ? 11 : 16));
        assert(g_process_mbe_calls == frames_before[c]);
        assert(g_play_ss3_calls == frames_before[c] / 3);
        assert(g_data_burst_calls == 0);
        assert(g_sbrc_calls == 0);
        assert(state.dmr_stereo == 0);
        assert(state.dmr_ms_mode == 0);
    }
}

/* The burst the frame sync found, and a data burst, whose live halves an input interruption cut: each is dropped as one
   the carrier boundary splits is. */
static void
test_ms_bootstrap_and_data_cut_by_an_input_interruption_are_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];

    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    opts.floating_point = 0;
    opts.pulse_digi_out_channels = 1;
    g_interrupt_at = 30U;
    dmrMSBootstrap(&opts, &state);
    assert(state.input_interrupted == 1);
    assert(state.carrier_seq == 0U);
    assert(g_process_mbe_calls == 0);
    assert(g_play_ss3_calls == 0);
    assert(g_late_entry_calls == 0);
    assert(g_skip_calls == 0);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);

    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_live_half();
    g_interrupt_at = 20U;
    dmrMSData(&opts, &state);
    assert(state.input_interrupted == 1);
    assert(state.carrier_seq == 0U);
    assert(g_data_sync_calls == 0);
    assert(state.dmr_stereo == 0);
    assert(state.dmr_ms_mode == 0);
}

/* The sync the hunt accepted, as the anchor is told it: the last 24 dibits written below dmr_payload_p, by sign. */
static void
expected_hunt_sync(const int payload[90], char out[25]) {
    for (int i = 0; i < 24; i++) {
        out[i] = (char)((payload[66 + i] | 1) + '0');
    }
    out[24] = '\0';
}

/* Issue #834: the MS path places the symbol grid on each burst the hunt accepts, as the BS loop does on every burst's
   sync. The hunt re-acquires each voice superframe on its burst A (and every data burst), and its crossing loop left
   the grid a sample or two late on that sync, a phase the bursts behind it kept. The bootstrap and the data collector
   name the sync the hunt just read; the reads that end a superframe or a data burst arm the recording one dibit before
   the next burst's sync, so the hunt reads that sync on the grid the bursts left. */
static void
test_ms_bursts_place_the_grid_on_the_hunts_sync(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    char want[25];

    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    state.dmr_payload_buf = payload;
    load_voice_stream();
    expected_hunt_sync(payload, want);
    dmrMSBootstrap(&opts, &state);
    assert(g_note_calls == 1);
    assert(g_note_count == 24);
    assert(strcmp(g_note_sync, want) == 0);
    /* The voice cycle ends 144 dibits past burst F, then reads the next burst's CACH and first half: armed before the
       last of them, the dibit ahead of burst A's sync. */
    assert(g_stream_index == 1704U);
    assert(g_hunt_arm_calls == 1);
    assert(g_hunt_arm_at[0] == 1703U);

    reset_fixture();
    prepare_state(&state, payload);
    state.dmr_payload_buf = payload;
    load_live_half();
    dmrMSData(&opts, &state);
    assert(g_note_calls == 1);
    assert(strcmp(g_note_sync, want) == 0);
    assert(g_stream_index == 264U);
    assert(g_hunt_arm_calls == 1);
    assert(g_hunt_arm_at[0] == 263U);

    /* Without the payload buffer's floor there is no read-back to name. */
    reset_fixture();
    prepare_state(&state, payload);
    load_live_half();
    dmrMSData(&opts, &state);
    assert(g_note_calls == 0);
    assert(g_hunt_arm_calls == 1);
}

/* Issue #834: an MS voice sync that noise passed, followed by noise. Its EMBs decode now and then, each to another
   colour code (QR(16,7,6) corrects two bit errors and has no checksum, so about one random word in four decodes): none
   of them is the carrier's code, and the superframe neither plays nor records, which would open a call whose recording
   names a random colour code and no one. EMBs that do not decode at all end the voice cycle at the first one. */
static void
test_ms_noise_sync_plays_and_names_nothing(void) {
    static const uint8_t noise[5] = {8U, 3U, 13U, 0U, 15U};
    static const uint8_t undecodable[5] = {16U, 16U, 16U, 16U, 16U};
    static const uint8_t* const scripts[2] = {noise, undecodable};
    static const int bursts_read[2] = {6, 2};
    for (size_t k = 0; k < 2U; k++) {
        static dsd_opts opts;
        static dsd_state state;
        static int payload[90];
        reset_fixture();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        prepare_state(&state, payload);
        load_voice_stream();
        opts.pulse_digi_out_channels = 1;
        opts.payload =
            (int)k; /* -Z on the undecodable run: only burst A is held, never the burst that ends the cycle */
        script_embs(scripts[k], 5U);

        dmrMSBootstrap(&opts, &state);

        assert(g_voice_sync_calls == bursts_read[k]);
        assert(g_held_frame_calls == (k == 1U ? 3 : 0));
        assert(g_process_mbe_calls == 0);
        assert(g_play_ss3_calls == 0);
        assert(g_late_entry_calls == 0);
        assert(g_data_burst_calls == 0);
        assert(g_sbrc_calls == 0);
        assert(state.dmr_color_code == 16);
        assert((state.rx_id.valid & DSD_RXID_ACCESS) == 0U);
        assert(state.dmr_confidence_locked == 0U);
        assert(state.dmr_confidence_voice_open[0] == 0U);
    }
}

/* Issue #834: a call on colour code 2 whose carrier dropped inside a superframe, so the bursts after the drop are
   noise. Their EMBs that decode name random colour codes: none of them becomes the carrier's code or its received
   access code, which would end the call there and publish the noise as a recording of another one. As on BS (issue
   #729), the first such EMB is a miss whose burst still plays into the call, and the second in a row ends the voice
   cycle and closes the slot's voice gate: at most one noise burst reaches the call. */
static void
test_ms_noise_after_a_carrier_drop_keeps_the_calls_colour_code(void) {
    static const uint8_t noise[5] = {8U, 0U, 15U, 16U, 10U};
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();
    opts.pulse_digi_out_channels = 1;
    open_voice_gate(&state, 2U);
    state.dmr_color_code = 2;
    dsd_rxid_note_access(&state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 2U);
    const uint32_t epoch = state.rx_id.epoch;
    script_embs(noise, 5U);

    dmrMS(&opts, &state);

    assert(state.dmr_color_code == 2);
    assert(state.dmr_confidence_color_code == 2U);
    assert((state.rx_id.valid & DSD_RXID_ACCESS) != 0U && state.rx_id.access == 2U);
    assert(state.rx_id.epoch == epoch);
    assert(g_process_mbe_calls == 3);
    assert(g_play_ss3_calls == 1);
    assert(g_qr_script_next == 2U);
    assert(state.dmr_confidence_voice_open[0] == 0U);
}

/* One EMB of a call that fails its decode, or names another colour code, between ones that agree is a single miss: the
   call's voice cycle goes on and every burst plays. */
static void
test_ms_call_survives_a_single_emb_miss(void) {
    static const uint8_t one_bad[5] = {11U, 16U, 11U, 4U, 11U};
    static dsd_opts opts;
    static dsd_state state;
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    load_voice_stream();
    opts.pulse_digi_out_channels = 1;
    open_voice_gate(&state, 11U);
    script_embs(one_bad, 5U);

    dmrMS(&opts, &state);

    assert(g_process_mbe_calls == 15);
    assert(g_data_burst_calls == 1);
    assert(state.dmr_confidence_voice_open[0] == 1U);
    assert(state.dmr_color_code == 11);
}

/* Issue #834: a carrier drop closes the gate (two noise EMBs in a row) while the colour code stays locked on the
   call's, and a voice sync that noise passes next plays nothing: burst A waits for the gate, and noise EMBs do not open
   it, even one that happens to name the locked colour code. */
static void
test_ms_noise_sync_after_the_gate_closed_plays_nothing(void) {
    static const uint8_t noise[7] = {8U, 0U, 2U, 8U, 13U, 3U, 0U};
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    opts.pulse_digi_out_channels = 1;
    open_voice_gate(&state, 2U);
    state.dmr_color_code = 2;
    script_embs(noise, 7U);

    dmrMS(&opts, &state);
    assert(g_process_mbe_calls == 3);
    assert(state.dmr_confidence_voice_open[0] == 0U);

    dmrMSBootstrap(&opts, &state);

    assert(g_process_mbe_calls == 3);
    assert(g_play_ss3_calls == 1);
    assert(g_late_entry_calls == 1);
    assert(g_data_burst_calls == 0);
    assert(state.dmr_confidence_voice_open[0] == 0U);
    assert(state.dmr_color_code == 2);
}

/* A voice LC header's slot type counts toward the colour-code lock (dmr_data.c): after one, burst A waits (it has no
   EMB) and B's EMB, agreeing with the header, opens the gate, so the call plays from B. After two data bursts (a PI
   header and a voice LC header, or a repeated header) the code is already locked at B, and the voice gate wants two of
   the call's own EMBs: B waits and C opens it. dmrMSBootstrap() reads colour code 1 in this stream's EMBs. */
static void
test_ms_headers_open_the_gate(void) {
    static const int frames[2] = {15, 12};
    for (int headers = 1; headers <= 2; headers++) {
        static dsd_opts opts;
        static dsd_state state;
        static int payload[90];
        reset_fixture();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        prepare_state(&state, payload);
        load_voice_stream();
        opts.pulse_digi_out_channels = 1;
        for (int h = 0; h < headers; h++) {
            (void)dmr_confidence_note_data_burst(NULL, &state, 1U);
        }

        dmrMSBootstrap(&opts, &state);

        assert(g_process_mbe_calls == frames[headers - 1]);
        assert(state.dmr_confidence_voice_open[0] == 1U);
        assert(state.dmr_color_code == 1);
    }
}

/* A call joined at a superframe with no header before it: burst A has no EMB and B's is the first colour code, so the
   call plays from C, the first EMB that agrees with one before it, as a BS call does (at most two bursts). Its code is
   the carrier's from there. */
static void
test_ms_call_plays_from_its_second_agreeing_emb(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int payload[90];
    reset_fixture();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    prepare_state(&state, payload);
    load_voice_stream();
    opts.pulse_digi_out_channels = 1;

    dmrMSBootstrap(&opts, &state);

    assert(g_process_mbe_calls == 12);
    assert(g_play_ss3_calls == 4);
    assert(g_late_entry_calls == 4);
    assert(g_data_burst_calls == 1);
    expect_positions_from(6, 12); /* the two held bursts' frames keep their places (issue #991) */
    assert(state.dmr_color_code == 1);
    assert((state.rx_id.valid & DSD_RXID_ACCESS) != 0U && state.rx_id.access == 1U);
    assert(state.dmr_confidence_voice_open[0] == 1U);
    assert(g_stream_index == 1704U);
}

/* Runs the bootstrap on a fresh stream whose gate is not open, with -Z set by @p payload and stderr in @p out. */
static void
run_held_bootstrap(int payload, int headers, unsigned int invalid, char* out, size_t out_size) {
    static int burst[90];
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    reset_fixture();
    prepare_state(state, burst);
    /* Burst A's read-back without a period, so its three frames differ. */
    for (size_t i = 0; i < 90U; i++) {
        burst[i] = (int)((i * 7U + i / 5U) & 3U);
    }
    load_voice_stream();
    opts->pulse_digi_out_channels = 1;
    opts->payload = payload;
    for (int h = 0; h < headers; h++) {
        (void)dmr_confidence_note_data_burst(NULL, state, 1U);
    }
    if (invalid != 0U) {
        dsd_state_note_sync_readback(state, (int)invalid);
    }

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_ms_held") == 0);
    dmrMSBootstrap(opts, state);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free(state);
    free(opts);
}

static size_t
count_text(const char* haystack, const char* needle) {
    size_t n = 0;
    for (const char* p = strstr(haystack, needle); p != NULL; p = strstr(p + 1, needle)) {
        n++;
    }
    return n;
}

/* Discussion #958: under -Z, the bursts the voice gate holds at a call's start print as held, with their AMBE frames as
   received: burst A on the bootstrap's line, a held B on a line of its own. After one header only A is held; after two,
   A and B (test_ms_headers_open_the_gate()). Without -Z nothing more is printed, and what decodes is the same. */
static void
test_ms_held_bursts_log_their_frames_under_payload(void) {
    static char out[16384];
    static const int decoded[2] = {15, 12};
    for (int headers = 1; headers <= 2; headers++) {
        run_held_bootstrap(0, headers, 0U, out, sizeof(out));
        assert(g_process_mbe_calls == decoded[headers - 1]);
        assert(g_held_frame_calls == 0);
        assert(strstr(out, "held") == NULL);
        assert(strstr(out, " Sync: +DMR MS/DM MODE/MONO | Color Code=") != NULL);
        assert(strstr(out, " | VC* \n") != NULL);

        run_held_bootstrap(1, headers, 0U, out, sizeof(out));
        assert(g_process_mbe_calls == decoded[headers - 1]);
        assert(g_held_frame_calls == 3 * headers);
        assert(strstr(out, " | VC* (held) \n") != NULL);
        assert(count_text(out, "(held") == (size_t)headers);
        if (headers == 2) {
            assert(strstr(out, " Sync: +DMR MS/DM MODE/MONO | Color Code=01 | VC2 (held)\n") != NULL);
        }
    }
}

/* What dmrMSBootstrap() (@p data 0) or dmrMSData() prints for a burst whose sync word named direct mode's slot
   @p dm_slot (1 or 2; 0 for an ordinary MS sync word, dsd_state::dmr_dm_sync_slot). @p known gives the colour code. */
static void
run_ms_sync_lines(int dm_slot, int known, int payload, int data, char* out, size_t out_size) {
    static int burst[90];
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    reset_fixture();
    prepare_state(state, burst);
    load_voice_stream();
    opts->pulse_digi_out_channels = 1;
    opts->payload = payload;
    state->dmr_dm_sync_slot = (uint8_t)dm_slot;
    if (known) {
        /* Two data bursts lock colour code 1, and the voice gate still holds bursts A and B. */
        (void)dmr_confidence_note_data_burst(NULL, state, 1U);
        (void)dmr_confidence_note_data_burst(NULL, state, 1U);
    }

    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "dmr_ms_lines") == 0);
    if (data) {
        dmrMSData(opts, state);
    } else {
        dmrMSBootstrap(opts, state);
    }
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    assert(dsd_test_capture_stderr_read(&cap, out, out_size) == 0);
    free(state);
    free(opts);
}

/* A direct mode sync word names its slot (ETSI TS 102 361-1 table 9.2), and the three MS/DM sync lines say it after the
   colour code: burst A's, a held burst's under -Z and a data burst's. An ordinary MS sync word names none, and its lines
   carry no label. */
static void
test_ms_sync_lines_name_the_direct_mode_slot(void) {
    static char out[16384];
    static const char* const labels[3] = {"", "| DM TS1 ", "| DM TS2 "};
    for (int run = 0; run < 6; run++) {
        const int dm_slot = run % 3;
        const int known = run / 3;
        const char* code = known ? "01" : "XX";
        char want[128];

        run_ms_sync_lines(dm_slot, known, 0, 0, out, sizeof(out));
        DSD_SNPRINTF(want, sizeof(want), "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=%s %s| VC* \n", code,
                     labels[dm_slot]);
        assert(strncmp(out, want, strlen(want)) == 0);
        assert(count_text(out, "DM TS") == (dm_slot != 0 ? 1U : 0U));

        run_ms_sync_lines(dm_slot, known, 1, 0, out, sizeof(out));
        DSD_SNPRINTF(want, sizeof(want), "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=%s %s| VC* (held) \n", code,
                     labels[dm_slot]);
        assert(strncmp(out, want, strlen(want)) == 0);
        DSD_SNPRINTF(want, sizeof(want), "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=%s %s| VC2 (held)\n", code,
                     labels[dm_slot]);
        assert(count_text(out, want) == 1U);
        assert(count_text(out, "DM TS") == (dm_slot != 0 ? 2U : 0U));

        run_ms_sync_lines(dm_slot, known, 0, 1, out, sizeof(out));
        DSD_SNPRINTF(want, sizeof(want), "00:00:00 Sync: +DMR MS/DM MODE/MONO | Color Code=%s %s", code,
                     labels[dm_slot]);
        assert(strcmp(out, want) == 0);
    }
}

/* A held burst A whose read-back was not all the stream's: only the frames it holds are logged, and its line says
   which (dmr_ms_process_audio_frames_after()'s boundaries: 12, 48 and 90 dibits). Burst B, held too (no header), logs
   its three. */
static void
test_ms_held_bootstrap_logs_only_the_frames_read_back(void) {
    static char out[16384];

    static const struct {
        unsigned int invalid;
        int frames;
        const char* mark;
    } cases[] = {
        {12U, 3, "| VC* (held) \n"},
        {13U, 2, "| VC* (held, frames 2-3) \n"},
        {48U, 2, "| VC* (held, frames 2-3) \n"},
        {49U, 1, "| VC* (held, frame 3) \n"},
        {60U, 1, "| VC* (held, frame 3) \n"},
    };

    /* Burst A's three frames, all read back: the ones a partial read-back logs are its last ones, in order. */
    static char whole[3][4][24];
    run_held_bootstrap(1, 0, 0U, out, sizeof(out));
    assert(g_held_frame_calls == 6);
    DSD_MEMCPY(whole, g_held_frames, sizeof(whole));
    assert(memcmp(whole[0], whole[1], sizeof(whole[0])) != 0 && memcmp(whole[1], whole[2], sizeof(whole[0])) != 0
           && memcmp(whole[0], whole[2], sizeof(whole[0])) != 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        run_held_bootstrap(1, 0, cases[i].invalid, out, sizeof(out));
        assert(strstr(out, cases[i].mark) != NULL);
        assert(g_held_frame_calls == cases[i].frames + 3);
        const int first = 3 - cases[i].frames;
        assert(memcmp(g_held_frames, whole[first], (size_t)cases[i].frames * sizeof(whole[0])) == 0);
        assert(strstr(out, "| VC2 (held)\n") != NULL);
    }
}

/* Burst F's line under -Z: the embedded LC's prints leave the line open and the SB/RC's end their own, so the line is
   ended between the two; without -Z it is ended once, after both, as before. */
static void
test_ms_burst_f_line_ends_between_the_embedded_lc_and_the_sbrc(void) {
    static char out[16384];
    /* Burst F's EMB decodes (B to F all name colour code 11), or fails (a single miss: F still decodes, and its SB/RC,
       with no power value, prints nothing). */
    static const uint8_t f_fails[5] = {11U, 11U, 11U, 11U, 16U};
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (int run = 0; run < 4; run++) {
        const int payload = run & 1;
        const int f_failed = run >> 1;
        reset_fixture();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        load_voice_stream();
        opts->pulse_digi_out_channels = 1;
        opts->payload = payload;
        open_voice_gate(state, 11U);
        if (f_failed) {
            script_embs(f_fails, 5U);
        }

        dsd_test_capture_stderr cap;
        assert(dsd_test_capture_stderr_begin(&cap, "dmr_ms_vc6") == 0);
        dmrMS(opts, state);
        assert(dsd_test_capture_stderr_end(&cap) == 0);
        assert(dsd_test_capture_stderr_read(&cap, out, sizeof(out)) == 0);

        assert(g_sbrc_calls >= 1);
        if (f_failed) {
            assert(strstr(out, "<SBRC>") == NULL);
            assert(strstr(out, "<EB>\n") != NULL && count_text(out, "<EB>") == count_text(out, "<EB>\n"));
        } else {
            assert(strstr(out, payload ? "<EB>\n<SBRC>\n" : "<EB><SBRC>\n") != NULL);
        }
        assert(strstr(out, "\n\n") == NULL);
    }
    free(state);
    free(opts);
}

/* Burst F's SB/RC takes its EMB's power bit only from an EMB the colour-code check accepts: one naming another colour
   code is a miss (F still decodes on the open gate) and gives it none (9), as BS does. */
static void
test_ms_burst_f_with_a_rejected_colour_code_hands_sbrc_no_power(void) {
    static const uint8_t f_accepted[5] = {11U, 11U, 11U, 11U, 11U};
    static const uint8_t f_rejected[5] = {11U, 11U, 11U, 11U, 4U};
    static const uint8_t* const scripts[2] = {f_accepted, f_rejected};
    static const uint8_t want_power[2] = {1U, 9U};
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (size_t k = 0; k < 2U; k++) {
        reset_fixture();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        load_voice_stream();
        opts->pulse_digi_out_channels = 1;
        open_voice_gate(state, 11U);
        script_embs(scripts[k], 5U);
        g_sbrc_last_power = 0xFFU;

        dsd_test_quiet_stderr quiet;
        assert(dsd_test_quiet_stderr_begin(&quiet) == 0);
        dmrMS(opts, state);
        assert(dsd_test_quiet_stderr_end(&quiet) == 0);

        assert(g_sbrc_calls == 1);
        assert(g_sbrc_last_power == want_power[k]);
    }
    free(state);
    free(opts);
}

/* ---- Issue #1123: every voice frame reaches the vocoder soft, each bit with its own confidence ---- */

/* Where each of a frame's 36 dibits came from: its dibit (as the reader should decode it) and its two bits'
   confidences. */
typedef struct {
    int dibit[36];
    uint8_t high[36];
    uint8_t low[36];
} frame_source;

/* The magnitude of an LLR as a confidence, written out apart from the reader's helper: 255 from there up. */
static uint8_t
llr_conf(int16_t llr) {
    const int m = llr < 0 ? -(int)llr : (int)llr;
    return (uint8_t)(m > 255 ? 255 : m);
}

/* Frame @p frame (0-2) of the burst whose CACH starts at stream index @p start, read live, with every high bit
   flipped when @p flip. */
static void
live_frame_source(size_t start, int frame, int flip, frame_source* src) {
    for (int k = 0; k < 36; k++) {
        size_t idx;
        if (frame == 0) {
            idx = start + 12U + (size_t)k;
        } else if (frame == 1) {
            idx = k < 18 ? start + 48U + (size_t)k : start + 90U + (size_t)(k - 18);
        } else {
            idx = start + 108U + (size_t)k;
        }
        src->dibit[k] = (g_stream[idx] & 3) ^ (flip ? 2 : 0);
        src->high[k] = stream_conf_high(idx);
        src->low[k] = stream_conf_low(idx);
    }
}

/* Read-back dibit @p entry (0-89 of @p payload) into position @p k of @p src, its confidences from g_cached_soft or,
   with @p no_soft, at full weight. */
static void
readback_cell(frame_source* src, int k, const int* payload, size_t entry, int flip, int no_soft) {
    src->dibit[k] = (payload[entry] & 3) ^ (flip ? 2 : 0);
    src->high[k] = no_soft ? 255U : llr_conf(g_cached_soft[entry].llr[0]);
    src->low[k] = no_soft ? 255U : llr_conf(g_cached_soft[entry].llr[1]);
}

/* The bootstrap burst's frame @p frame: frame 0 and the first half of frame 1 read back from @p payload, the rest read
   live from stream index 0. */
static void
bootstrap_frame_source(const int* payload, int frame, int flip, int no_soft, frame_source* src) {
    for (int k = 0; k < 36; k++) {
        if (frame == 0) {
            readback_cell(src, k, payload, 12U + (size_t)k, flip, no_soft);
        } else if (frame == 1 && k < 18) {
            readback_cell(src, k, payload, 48U + (size_t)k, flip, no_soft);
        } else {
            const size_t idx = frame == 1 ? (size_t)(k - 18) : 18U + (size_t)k;
            src->dibit[k] = (g_stream[idx] & 3) ^ (flip ? 2 : 0);
            src->high[k] = stream_conf_high(idx);
            src->low[k] = stream_conf_low(idx);
        }
    }
}

/* Whether the keystream stub flipped dibit @p k's high (@p low 0) or low bit. */
static int
tyt_stub_flips(int k, int low) {
    return k % 7 == 0 && ((k & 1) != 0) == (low != 0);
}

/* The vocoder's frame @p call is @p src's, soft, cell by cell; the 24 cells the interleave never reaches are bit 0 at
   confidence 0. With @p keyed, the bits the keystream stub flipped are flipped and keep their confidences. */
static void
expect_soft_frame(int call, const frame_source* src, int keyed) {
    assert(call >= 0 && call < 24 && call < g_process_mbe_calls);
    assert(g_mbe_is_soft[call] == 1);
    uint8_t mapped[4][24];
    DSD_MEMSET(mapped, 0, sizeof(mapped));
    for (int k = 0; k < 36; k++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
        const int high = ((src->dibit[k] >> 1) & 1) ^ (keyed && tyt_stub_flips(k, 0) ? 1 : 0);
        const int low = (src->dibit[k] & 1) ^ (keyed && tyt_stub_flips(k, 1) ? 1 : 0);
        assert(g_mbe_bits[call][map->high_row][map->high_col] == high);
        assert(g_mbe_bits[call][map->low_row][map->low_col] == low);
        assert(g_mbe_conf[call][map->high_row][map->high_col] == src->high[k]);
        assert(g_mbe_conf[call][map->low_row][map->low_col] == src->low[k]);
        mapped[map->high_row][map->high_col] = 1U;
        mapped[map->low_row][map->low_col] = 1U;
    }
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            if (mapped[row][col] == 0U) {
                assert(g_mbe_bits[call][row][col] == 0 && g_mbe_conf[call][row][col] == 0U);
            }
        }
    }
}

/* Payload dibits without a short period in every burst of the stream, CACH and sync fields left as
   load_voice_stream() has them (colour code 11 in every EMB). */
static void
load_aperiodic_voice_payload(void) {
    load_voice_stream();
    for (size_t start = 0; start + 288U <= (sizeof(g_stream) / sizeof(g_stream[0])); start += 288U) {
        for (size_t i = 12U; i < 144U; i++) {
            if (i < 66U || i >= 90U) {
                g_stream[start + i] = (int)(((start + i) * 7U + (start + i) / 5U) & 3U);
            }
        }
    }
}

/* Every entry of the read-back's soft history with two different confidences, one of them 0 (an erasure, which
   stays 0), one beyond 255 and one at INT16_MIN (both 255). */
static void
seed_cached_soft_bits(void) {
    for (size_t i = 0; i < 90U; i++) {
        g_cached_soft[i].llr[0] = (int16_t)((i & 1U) != 0U ? -(int)(20U + i) : (int)(20U + i));
        g_cached_soft[i].llr[1] = (int16_t)((i & 2U) != 0U ? (int)(250U - i) : -(int)(250U - i));
    }
    g_cached_soft[20].llr[0] = 0;
    g_cached_soft[31].llr[1] = 300;
    g_cached_soft[50].llr[0] = INT16_MIN;
}

static void
test_ms_voice_frames_carry_each_bits_confidence(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static const uint8_t cc11[8] = {11, 11, 11, 11, 11, 11, 11, 11};

    /* Normal polarity; inverted on an MS sync, which the digitizer leaves as received, so the reader flips every high
       bit; inverted on a BS sync the single-slot reader took, which the digitizer already corrected (B6). */
    static const struct {
        int inverted;
        int synctype;
        int flip;
    } cases[] = {
        {0, DSD_SYNC_DMR_MS_VOICE, 0},
        {1, DSD_SYNC_DMR_MS_VOICE, 1},
        {1, DSD_SYNC_DMR_BS_VOICE_NEG, 0},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (int keyed = 0; keyed < 2; keyed++) {
            reset_fixture();
            DSD_MEMSET(opts, 0, sizeof(*opts));
            DSD_MEMSET(state, 0, sizeof(*state));
            load_aperiodic_voice_payload();
            opts->inverted_dmr = cases[c].inverted;
            state->synctype = cases[c].synctype;
            state->tyt_bp = keyed;
            g_tyt_flips = keyed;
            open_voice_gate(state, 11U);
            script_embs(cc11, sizeof(cc11));

            dmrMS(opts, state);

            assert(g_mbe_hard_calls == 0);
            assert(g_mbe_soft_calls == 15);
            for (int burst = 0; burst < 2; burst++) {
                for (int f = 0; f < 3; f++) {
                    frame_source src;
                    live_frame_source((size_t)burst * 288U, f, cases[c].flip, &src);
                    expect_soft_frame(burst * 3 + f, &src, keyed);
                }
            }
        }
    }
    free(state);
    free(opts);
}

/* The late-entry MI call for burst A (voice burst 1) got its three frames as received, before any keystream: each
   frame's 36 dibits at their interleaved places, @p frame_src[f] for frame f. */
static void
expect_late_entry_frames_as_received(const frame_source frame_src[3]) {
    assert(g_late_entry_calls >= 1);
    assert(g_late_entry_vc[0] == 1U);
    for (int f = 0; f < 3; f++) {
        for (int k = 0; k < 36; k++) {
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
            assert(g_late_entry_frames[0][f][map->high_row][map->high_col] == ((frame_src[f].dibit[k] >> 1) & 1));
            assert(g_late_entry_frames[0][f][map->low_row][map->low_col] == (frame_src[f].dibit[k] & 1));
        }
    }
}

/* Burst A: frame 1 and the first half of frame 2 read back, each bit at its own entry's confidences, the rest read
   live; a read-back whose oldest dibits are not the stream's decodes only the frames after them (12, 13, 48, 49
   invalid dibits). Inverted (an MS sync: the digitizer leaves the live dibits as received) every high bit flips and the
   confidences stay. Keyed (a TYT keystream that changes bits), the frames reach the vocoder keystreamed, each bit at
   the confidence it was received with, and the late-entry MI call, made when every frame was read back (no more than
   12 invalid dibits), gets them as received. */
static void
test_ms_bootstrap_frames_carry_each_bits_confidence(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int payload[90];

    static const struct {
        unsigned int invalid;
        int first_frame;
    } cases[] = {{0U, 0}, {12U, 0}, {13U, 1}, {48U, 1}, {49U, 2}};

    for (int keyed = 0; keyed < 2; keyed++) {
        for (int inverted = 0; inverted < 2; inverted++) {
            for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
                reset_fixture();
                DSD_MEMSET(opts, 0, sizeof(*opts));
                prepare_state(state, payload);
                for (size_t i = 0; i < 90U; i++) {
                    payload[i] = (int)((i * 5U + i / 3U) & 3U);
                }
                seed_cached_soft_bits();
                load_aperiodic_voice_payload();
                opts->inverted_dmr = inverted;
                state->synctype = DSD_SYNC_DMR_MS_VOICE;
                state->dmr_color_code = 5;
                state->tyt_bp = keyed;
                g_tyt_flips = keyed;
                open_voice_gate(state, 1U);
                if (cases[c].invalid != 0U) {
                    dsd_state_note_sync_readback(state, (long)cases[c].invalid);
                }

                dmrMSBootstrap(opts, state);

                assert(g_mbe_hard_calls == 0);
                assert(g_mbe_soft_calls == g_process_mbe_calls);
                assert(g_mbe_soft_calls >= 3 - cases[c].first_frame);
                frame_source src[3];
                for (int f = 0; f < 3; f++) {
                    bootstrap_frame_source(payload, f, inverted, 0, &src[f]);
                }
                for (int f = cases[c].first_frame; f < 3; f++) {
                    expect_soft_frame(f - cases[c].first_frame, &src[f], keyed);
                }
                if (cases[c].invalid <= 12U) {
                    expect_late_entry_frames_as_received(src);
                } else {
                    /* The bursts after A make their own calls, from voice burst 2 on. */
                    assert(g_late_entry_calls == 0 || g_late_entry_vc[0] != 1U);
                }
            }
        }
    }
    free(state);
    free(opts);
}

/* No soft history behind the read-back, or fewer than its 90 dibits: the read-back cells weigh 255 each, a hard
   decision's weight; the live ones keep theirs. */
static void
test_ms_bootstrap_without_soft_history_weighs_full(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static int payload[90];
    for (int short_history = 0; short_history < 2; short_history++) {
        reset_fixture();
        DSD_MEMSET(opts, 0, sizeof(*opts));
        prepare_state(state, payload);
        seed_cached_soft_bits();
        if (short_history) {
            state->dmr_soft_p = g_cached_soft + 89;
        } else {
            state->dmr_soft_buf = NULL;
            state->dmr_soft_p = NULL;
        }
        load_aperiodic_voice_payload();
        state->synctype = DSD_SYNC_DMR_MS_VOICE;
        open_voice_gate(state, 1U);

        dmrMSBootstrap(opts, state);

        assert(g_mbe_hard_calls == 0 && g_mbe_soft_calls >= 3);
        for (int f = 0; f < 3; f++) {
            frame_source src;
            bootstrap_frame_source(payload, f, 0, 1, &src);
            expect_soft_frame(f, &src, 0);
        }
    }
    free(state);
    free(opts);
}

int
main(void) {
    test_ms_data_collects_payload_and_cleans_state();
    test_ms_data_applies_inversion_to_cached_and_live_halves();
    test_ms_voice_cycle_processes_frames_and_cleans_mode_state();
    test_ms_voice_cycle_plays_float_on_one_channel();
    test_interrupted_cach_proves_no_slot();
    test_ms_bootstrap_uses_cached_payload_then_enters_voice_cycle();
    test_ms_bootstrap_plays_short_on_one_channel();
    test_ms_bootstrap_voice_disarms_the_mbc();
    test_ms_bootstrap_decodes_no_frame_it_did_not_read_back();
    test_ms_data_not_read_back_whole_decodes_nothing();
    test_ms_colour_code_stays_unknown_until_the_embedded_code_decodes();
    test_ms_embedded_colour_change_resets_ras();
    test_ms_voice_superframe_split_by_a_carrier_boundary_is_dropped();
    test_ms_voice_superframe_split_by_a_timeline_break_is_dropped();
    test_ms_break_ends_an_unproven_colour_code();
    test_ms_break_on_the_same_carrier_keeps_the_call();
    test_ms_break_with_an_interruption_is_settled_once();
    test_ms_carrier_boundary_with_its_timeline_primes_the_next_sync();
    test_ms_bootstrap_split_by_a_timeline_break_is_dropped();
    test_ms_voice_emb_split_by_a_carrier_boundary_notes_nothing();
    test_ms_bootstrap_split_by_a_carrier_boundary_is_dropped();
    test_ms_data_split_by_a_carrier_boundary_is_dropped();
    test_ms_voice_superframe_cut_by_an_input_interruption_is_dropped();
    test_ms_bootstrap_and_data_cut_by_an_input_interruption_are_dropped();
    test_ms_bursts_place_the_grid_on_the_hunts_sync();
    test_ms_noise_sync_plays_and_names_nothing();
    test_ms_noise_after_a_carrier_drop_keeps_the_calls_colour_code();
    test_ms_call_survives_a_single_emb_miss();
    test_ms_noise_sync_after_the_gate_closed_plays_nothing();
    test_ms_headers_open_the_gate();
    test_ms_call_plays_from_its_second_agreeing_emb();
    test_ms_held_bursts_log_their_frames_under_payload();
    test_ms_sync_lines_name_the_direct_mode_slot();
    test_ms_held_bootstrap_logs_only_the_frames_read_back();
    test_ms_burst_f_line_ends_between_the_embedded_lc_and_the_sbrc();
    test_ms_burst_f_with_a_rejected_colour_code_hands_sbrc_no_power();
    test_ms_voice_frames_carry_each_bits_confidence();
    test_ms_bootstrap_frames_carry_each_bits_confidence();
    test_ms_bootstrap_without_soft_history_weighs_full();
    DSD_FPRINTF(stdout, "DMR_MS_DATA: OK\n");
    return 0;
}
