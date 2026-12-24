// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/bit_packing.h>

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/ysf/ysf.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/audio/voice_chain_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#ifdef DSD_YSF_TEST_REAL_VOCODER
/* The real-vocoder build (YSF_MBE_CAPTURE) runs only its capture cases; the stubbed-vocoder cases stay compiled. */
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#ifndef DSD_YSF_TEST_REAL_VOCODER
#include "dsp/symbol_anchor_internal.h" /* the stubbed-vocoder cases' arm checks */
#endif
#include "scan_activity_capture.h"
#include "test_support.h"
#include "ysf_frame.h"
#include "ysf_internal.h"

void LFSRN(const char* buffer_in, char* buffer_out, dsd_state* state); // NOLINT(misc-use-internal-linkage)
int Connect(char* hostname, int portno);                               // NOLINT(misc-use-internal-linkage)
int __wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state,
                                       int* out_analog_signal); // NOLINT(misc-use-internal-linkage)
void __wrap_processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23],
                            char ambe_fr[4][24], char imbe7100_fr[7][24]); // NOLINT(misc-use-internal-linkage)
int __wrap_getDibitSoft(dsd_opts* opts, dsd_state* state,
                        dsd_dibit_soft_t* out_soft); // NOLINT(misc-use-internal-linkage)
void __wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count);
void __wrap_processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol,
                                dsd_vocoder_soft_bit imbe_fr[8][23], dsd_vocoder_soft_bit ambe_fr[4][24],
                                dsd_vocoder_soft_bit imbe7100_fr[7][24]); // NOLINT(misc-use-internal-linkage)
int __wrap_mbe_processAmbe2450Dataf(float* aout_buf, mbe_process_result* result, const char ambe_d[49],
                                    mbe_parms* cur_mp, mbe_parms* prev_mp,
                                    mbe_parms* prev_mp_enhanced); // NOLINT(misc-use-internal-linkage)

static uint8_t g_dibit_stream[4096];
/* The magnitude of each stream dibit's two LLRs ([0] the high bit's, [1] the low bit's), signed by its bits when read
   soft; 255 unless a case sets its own. */
static int16_t g_llr_magnitude[4096][2];
static size_t g_dibit_stream_len;
static size_t g_dibit_stream_pos;
/* The dibits read with their confidences (getDibitSoft()). */
static size_t g_soft_dibit_reads;
/* The read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); SIZE_MAX for none. */
static size_t g_boundary_at = SIZE_MAX;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; SIZE_MAX for none. The stub goes on handing out the frame's real
   dibits, the worst case of erasures that pass the FICH's Golay and CRC. */
static size_t g_interrupt_at = SIZE_MAX;
static int g_mbe_call_count;
static int g_process_mbe_call_count;
/* The frames the vocoder took by entry point: hard (bits alone) or soft (each bit with its confidence), the soft ones
   kept whole. g_process_mbe_call_count counts both. */
static int g_process_mbe_hard_count;
static int g_process_mbe_soft_count;
static dsd_vocoder_soft_bit g_process_mbe_soft_ambe[5][4][24];
static dsd_vocoder_soft_bit g_process_mbe_soft_imbe[5][8][23];
static int g_process_mbe_synctype[5];
static dsd_voice_protocol g_process_mbe_protocol[5];
static int g_process_mbe_ambe_nonnull[5];
/* The AMBE frame each stubbed processMbeFrame() call received, for V/D1 (issue #660). */
static char g_process_mbe_ambe[5][4][24];
static int g_mbe_inbound_errs2[5];
/* The whole result each stubbed mbelib call was handed. */
static mbe_process_result g_mbe_inbound[5];
/* The AMBE frame each stubbed mbelib call decoded, and the call that fails (-1: none), for the V/D2 capture. */
static char g_mbe_ambe[5][49];
static int g_mbe_fail_at = -1;
/* Synthesis flags each stubbed call reports. */
static unsigned g_mbe_flags[5];
/* The stub counts four errors and more of its own (mbelib-neo passes on the total it was given), or passes it on. */
static int g_mbe_keep_total;
#ifdef DSD_YSF_TEST_REAL_VOCODER
/* Set: the calls reach mbelib-neo itself, uncounted. */
static int g_mbe_real;
int __real_mbe_processAmbe2450Dataf(float* aout_buf, mbe_process_result* result, const char ambe_d[49],
                                    mbe_parms* cur_mp, mbe_parms* prev_mp, mbe_parms* prev_mp_enhanced);
#endif

static void
begin_test_ysf_call(dsd_state* state) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_YSF_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

static dsd_call_snapshot
get_test_ysf_call(const dsd_state* state) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    return call;
}

/* The hunt between frames (issue #1056): processYSF() names the sync word the hunt just accepted first, and the symbol
   clock then stands at that word's end. Frames follow one another a frame (480 symbols) apart unless a test moves the
   next one off that chain by g_next_sync_shift symbols, or onto another clock epoch. */
static uint64_t g_next_sync_clock = 20U;
static size_t g_epoch_bump_at = SIZE_MAX;
static size_t g_exit_at = SIZE_MAX;
static int64_t g_next_sync_shift;
void __real_dsd_symbol_note_walked_sync_anchor(dsd_state* state, const char* sync_dibits, int count);
void __wrap_dsd_symbol_note_walked_sync_anchor(dsd_state* state, const char* sync_dibits, int count);

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_symbol_note_walked_sync_anchor(dsd_state* state, const char* sync_dibits, int count) {
    g_next_sync_clock = (uint64_t)((int64_t)g_next_sync_clock + g_next_sync_shift);
    g_next_sync_shift = 0;
    state->symbol_clock = g_next_sync_clock;
    g_next_sync_clock += 480U;
    __real_dsd_symbol_note_walked_sync_anchor(state, sync_dibits, count);
}

/* Issue #1035: the frames that end the YSF sub-sample instant (a verified terminator), and how many of the frame's
   dibits had been read when the last one did. */
static int g_end_ysf_transmissions;
static size_t g_end_ysf_at;
void __real_dsd_symbol_end_ysf_transmission(const dsd_state* state);
void __wrap_dsd_symbol_end_ysf_transmission(const dsd_state* state);

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_symbol_end_ysf_transmission(const dsd_state* state) {
    g_end_ysf_transmissions++;
    g_end_ysf_at = g_dibit_stream_pos;
    __real_dsd_symbol_end_ysf_transmission(state);
}

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)out_analog_signal;
    if (g_dibit_stream_pos == g_boundary_at && state != NULL) {
        /* As dsd_engine_carrier_boundary() does: the count moves and the carrier's YSF confirmation goes with it
           (carrier_boundary_forget_evidence()). */
        state->carrier_seq++;
        state->ysf_fich_confirmed = 0;
    }
    if (g_dibit_stream_pos == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    if (g_dibit_stream_pos == g_epoch_bump_at && state != NULL) {
        /* A TCP reconnect inside the read: the clock's epoch moves, nothing else (issue #1056). */
        state->symbol_clock_epoch++;
    }
    if (g_dibit_stream_pos == g_exit_at) {
        /* An I/Q replay ends: the session stops and the reader stands in erasures (issue #1056). */
        dsd_exitflag_store(1);
    }
    if (g_dibit_stream_pos >= g_dibit_stream_len) {
        return 0;
    }
    return g_dibit_stream[g_dibit_stream_pos++];
}

/* skipDibit() reads within its own file, past the reader's wrapper: the skipped dibits come from the stream too. */
void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    for (int i = 0; i < count; i++) {
        (void)__wrap_get_dibit_and_analog_signal(opts, state, NULL);
    }
}

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23],
                       char ambe_fr[4][24], char imbe7100_fr[7][24]) {
    (void)opts;
    (void)imbe_fr;
    (void)imbe7100_fr;

    assert(g_process_mbe_call_count < 5);
    g_process_mbe_synctype[g_process_mbe_call_count] = state->synctype;
    g_process_mbe_protocol[g_process_mbe_call_count] = protocol;
    g_process_mbe_ambe_nonnull[g_process_mbe_call_count] = (ambe_fr != NULL);
    if (ambe_fr != NULL) {
        DSD_MEMCPY(g_process_mbe_ambe[g_process_mbe_call_count], ambe_fr, sizeof(g_process_mbe_ambe[0]));
    }
    g_process_mbe_hard_count++;
    g_process_mbe_call_count++;
}

/* The same stream with each dibit's confidences (g_llr_magnitude), past its end a full-weight 0. */
int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    const size_t pos = g_dibit_stream_pos;
    const int has = pos < g_dibit_stream_len;
    const int dibit = __wrap_get_dibit_and_analog_signal(opts, state, NULL);
    g_soft_dibit_reads++;
    if (out_soft != NULL) {
        const int16_t high = has ? g_llr_magnitude[pos][0] : (int16_t)255;
        const int16_t low = has ? g_llr_magnitude[pos][1] : (int16_t)255;
        out_soft->llr[0] = (int16_t)((dibit & 2) ? high : -high);
        out_soft->llr[1] = (int16_t)((dibit & 1) ? low : -low);
        const int high_conf = high > 255 ? 255 : high;
        const int low_conf = low > 255 ? 255 : low;
        out_soft->reliability = (uint8_t)(high_conf < low_conf ? high_conf : low_conf);
    }
    return dibit;
}

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol,
                           dsd_vocoder_soft_bit imbe_fr[8][23], dsd_vocoder_soft_bit ambe_fr[4][24],
                           dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    (void)opts;
    assert(imbe7100_fr == NULL);
    assert(g_process_mbe_call_count < 5);
    const int n = g_process_mbe_call_count;
    g_process_mbe_synctype[n] = state->synctype;
    g_process_mbe_protocol[n] = protocol;
    g_process_mbe_ambe_nonnull[n] = (ambe_fr != NULL);
    if (ambe_fr != NULL) {
        DSD_MEMCPY(g_process_mbe_soft_ambe[n], ambe_fr, sizeof(g_process_mbe_soft_ambe[0]));
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                g_process_mbe_ambe[n][row][col] = (char)ambe_fr[row][col].bit;
            }
        }
    }
    if (imbe_fr != NULL) {
        DSD_MEMCPY(g_process_mbe_soft_imbe[n], imbe_fr, sizeof(g_process_mbe_soft_imbe[0]));
    }
    g_process_mbe_soft_count++;
    g_process_mbe_call_count++;
}

static int
parity32(uint32_t value) {
    value ^= value >> 16;
    value ^= value >> 8;
    value ^= value >> 4;
    value &= 0xFU;
    return (0x6996U >> value) & 1U;
}

static void
encode_k5_bits_to_dibits(const uint8_t* bits, size_t bit_count, uint8_t* dibits) {
    uint32_t reg = 0U;

    for (size_t i = 0; i < bit_count; i++) {
        reg = (reg << 1U) | (uint32_t)(bits[i] & 1U);
        uint8_t b0 = (uint8_t)parity32(reg & 0x19U);
        uint8_t b1 = (uint8_t)parity32(reg & 0x17U);
        dibits[i] = (uint8_t)((b0 << 1U) | b1);
    }
}

void
LFSRN(const char* buffer_in, char* buffer_out, dsd_state* state) {
    (void)buffer_in;
    (void)buffer_out;
    (void)state;
}

int
Connect(char* hostname, int portno) {
    (void)hostname;
    (void)portno;
    return -1;
}

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_mbe_processAmbe2450Dataf(float* aout_buf, mbe_process_result* result, const char ambe_d[49], mbe_parms* cur_mp,
                                mbe_parms* prev_mp, mbe_parms* prev_mp_enhanced) {
#ifdef DSD_YSF_TEST_REAL_VOCODER
    if (g_mbe_real) {
        return __real_mbe_processAmbe2450Dataf(aout_buf, result, ambe_d, cur_mp, prev_mp, prev_mp_enhanced);
    }
#endif
    (void)cur_mp;
    (void)prev_mp;
    (void)prev_mp_enhanced;

    assert(g_mbe_call_count < 5);
    g_mbe_inbound_errs2[g_mbe_call_count] = result->total_errors;
    g_mbe_inbound[g_mbe_call_count] = *result;
    DSD_MEMCPY(g_mbe_ambe[g_mbe_call_count], ambe_d, sizeof(g_mbe_ambe[0]));
    if (g_mbe_call_count == g_mbe_fail_at) {
        g_mbe_call_count++;
        return -1;
    }
    if (!g_mbe_keep_total) {
        result->total_errors = 4 + g_mbe_call_count;
        result->protected_errors = result->total_errors;
    }
    result->flags |= g_mbe_flags[g_mbe_call_count];
    for (size_t i = 0; i < 160U; i++) {
        aout_buf[i] = (float)(g_mbe_call_count + 1);
    }
    g_mbe_call_count++;
    return result->total_errors;
}

static void
pack_bytes_to_bits(const char* bytes, size_t byte_count, uint8_t* bits) {
    for (size_t i = 0; i < byte_count; i++) {
        uint8_t value = (uint8_t)bytes[i];
        for (size_t bit = 0; bit < 8U; bit++) {
            bits[(i * 8U) + bit] = (uint8_t)((value >> (7U - bit)) & 1U);
        }
    }
}

static void
set_bits_msb(uint8_t* bits, size_t offset, size_t width, uint32_t value) {
    for (size_t i = 0; i < width; i++) {
        bits[offset + i] = (uint8_t)((value >> (width - 1U - i)) & 1U);
    }
}

static void
append_ysf_crc(uint8_t fich_bits[48]) {
    for (uint32_t crc = 0; crc <= 0xFFFFU; crc++) {
        for (size_t bit = 0; bit < 16U; bit++) {
            fich_bits[32U + bit] = (uint8_t)((crc >> (15U - bit)) & 1U);
        }
        if (ysf_crc16(fich_bits, 48) == 0U) {
            return;
        }
    }

    assert(!"reachable CRC value not found");
}

static uint8_t
test_ysf_pn95_bit(size_t bit_index) {
    uint16_t lfsr = 0x1C9U;
    bit_index %= 512U;

    for (size_t i = 0; i <= bit_index; i++) {
        uint8_t bit = (uint8_t)(lfsr & 1U);
        uint16_t feedback = (uint16_t)(((lfsr >> 4U) ^ lfsr) & 1U);
        lfsr = (uint16_t)((lfsr >> 1U) | (feedback << 8U));
        if (i == bit_index) {
            return bit;
        }
    }

    return 0U;
}

static void
append_crc_to_payload(uint8_t* bits, size_t total_bits) {
    assert(total_bits >= 16U);

    for (uint32_t crc = 0; crc <= 0xFFFFU; crc++) {
        for (size_t bit = 0; bit < 16U; bit++) {
            bits[(total_bits - 16U) + bit] = (uint8_t)((crc >> (15U - bit)) & 1U);
        }
        if (ysf_crc16(bits, (int)total_bits) == 0U) {
            return;
        }
    }

    assert(!"reachable DCH CRC value not found");
}

static void
encode_dch_payload_to_input(const char* payload, size_t byte_count, uint8_t* input, size_t total_bits, size_t columns,
                            int corrupt_crc) {
    uint8_t bits[180];
    uint8_t dibits[180];
    size_t payload_bits = byte_count * 8U;
    size_t interleaved_slots = columns * 20U;

    assert(total_bits <= sizeof(bits));
    assert(total_bits <= sizeof(dibits));
    assert(total_bits <= interleaved_slots);
    assert(interleaved_slots <= sizeof(dibits));

    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(dibits, 0, sizeof(dibits));
    DSD_MEMSET(input, 0, interleaved_slots);
    pack_bytes_to_bits(payload, byte_count, bits);

    for (size_t i = 0; i < payload_bits; i++) {
        bits[i] ^= test_ysf_pn95_bit(i);
    }
    append_crc_to_payload(bits, total_bits);
    if (corrupt_crc) {
        bits[3] ^= 1U;
    }

    encode_k5_bits_to_dibits(bits, interleaved_slots, dibits);
    for (size_t i = 0; i < 20U; i++) {
        for (size_t j = 0; j < columns; j++) {
            input[i + (j * 20U)] = dibits[j + (i * columns)];
        }
    }
}

static void
make_fich_bits(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 1U);   // fi
    set_bits_msb(fich_bits, 4U, 2U, 3U);   // cm
    set_bits_msb(fich_bits, 6U, 2U, 2U);   // bn
    set_bits_msb(fich_bits, 8U, 2U, 1U);   // bt
    set_bits_msb(fich_bits, 10U, 3U, 5U);  // fn
    set_bits_msb(fich_bits, 13U, 3U, 6U);  // ft
    set_bits_msb(fich_bits, 18U, 3U, 4U);  // mr
    set_bits_msb(fich_bits, 21U, 1U, 1U);  // vp
    set_bits_msb(fich_bits, 22U, 2U, 2U);  // dt
    set_bits_msb(fich_bits, 24U, 1U, 1U);  // st
    set_bits_msb(fich_bits, 25U, 7U, 42U); // sc
    append_ysf_crc(fich_bits);
}

static void
make_fich_bits_for_full_rate_data(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 0U);  // fi: header communication channel
    set_bits_msb(fich_bits, 4U, 2U, 0U);  // cm: group/CQ
    set_bits_msb(fich_bits, 6U, 2U, 0U);  // bn
    set_bits_msb(fich_bits, 8U, 2U, 1U);  // bt
    set_bits_msb(fich_bits, 10U, 3U, 0U); // fn
    set_bits_msb(fich_bits, 13U, 3U, 1U); // ft
    set_bits_msb(fich_bits, 18U, 3U, 1U); // mr
    set_bits_msb(fich_bits, 21U, 1U, 0U); // vp
    set_bits_msb(fich_bits, 22U, 2U, 1U); // dt: full-rate data
    set_bits_msb(fich_bits, 24U, 1U, 0U); // st
    set_bits_msb(fich_bits, 25U, 7U, 0U); // sc
    append_ysf_crc(fich_bits);
}

static void
make_fich_bits_for_vd_type1(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 1U);  // fi: V/D mode
    set_bits_msb(fich_bits, 4U, 2U, 0U);  // cm: group/CQ
    set_bits_msb(fich_bits, 6U, 2U, 0U);  // bn
    set_bits_msb(fich_bits, 8U, 2U, 0U);  // bt
    set_bits_msb(fich_bits, 10U, 3U, 0U); // fn: destination/source
    set_bits_msb(fich_bits, 13U, 3U, 0U); // ft
    set_bits_msb(fich_bits, 18U, 3U, 1U); // mr
    set_bits_msb(fich_bits, 21U, 1U, 0U); // vp
    set_bits_msb(fich_bits, 22U, 2U, 0U); // dt: V/D Type 1
    set_bits_msb(fich_bits, 24U, 1U, 0U); // st
    set_bits_msb(fich_bits, 25U, 7U, 0U); // sc
    append_ysf_crc(fich_bits);
}

static void
make_fich_bits_for_vd_type2(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 1U);  // fi: V/D mode
    set_bits_msb(fich_bits, 4U, 2U, 0U);  // cm: group/CQ
    set_bits_msb(fich_bits, 6U, 2U, 0U);  // bn
    set_bits_msb(fich_bits, 8U, 2U, 0U);  // bt
    set_bits_msb(fich_bits, 10U, 3U, 1U); // fn: source
    set_bits_msb(fich_bits, 13U, 3U, 5U); // ft
    set_bits_msb(fich_bits, 18U, 3U, 1U); // mr
    set_bits_msb(fich_bits, 21U, 1U, 0U); // vp
    set_bits_msb(fich_bits, 22U, 2U, 2U); // dt: V/D Type 2
    set_bits_msb(fich_bits, 24U, 1U, 0U); // st
    set_bits_msb(fich_bits, 25U, 7U, 0U); // sc
    append_ysf_crc(fich_bits);
}

static void
make_fich_bits_for_full_rate_voice(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 1U);  // fi: communication channel
    set_bits_msb(fich_bits, 4U, 2U, 0U);  // cm: group/CQ
    set_bits_msb(fich_bits, 6U, 2U, 0U);  // bn
    set_bits_msb(fich_bits, 8U, 2U, 0U);  // bt
    set_bits_msb(fich_bits, 10U, 3U, 1U); // fn: not the CSD3 frame
    set_bits_msb(fich_bits, 13U, 3U, 5U); // ft
    set_bits_msb(fich_bits, 18U, 3U, 1U); // mr
    set_bits_msb(fich_bits, 21U, 1U, 0U); // vp
    set_bits_msb(fich_bits, 22U, 2U, 3U); // dt: voice full rate
    set_bits_msb(fich_bits, 24U, 1U, 0U); // st
    set_bits_msb(fich_bits, 25U, 7U, 0U); // sc
    append_ysf_crc(fich_bits);
}

static void
make_fich_bits_for_terminator(uint8_t fich_bits[48]) {
    DSD_MEMSET(fich_bits, 0, 48U);
    set_bits_msb(fich_bits, 0U, 2U, 2U);  // fi: terminator communication channel
    set_bits_msb(fich_bits, 4U, 2U, 0U);  // cm: group/CQ
    set_bits_msb(fich_bits, 6U, 2U, 0U);  // bn
    set_bits_msb(fich_bits, 8U, 2U, 0U);  // bt
    set_bits_msb(fich_bits, 10U, 3U, 0U); // fn
    set_bits_msb(fich_bits, 13U, 3U, 0U); // ft
    set_bits_msb(fich_bits, 18U, 3U, 1U); // mr
    set_bits_msb(fich_bits, 21U, 1U, 0U); // vp
    set_bits_msb(fich_bits, 22U, 2U, 0U); // dt: V/D Type 1
    set_bits_msb(fich_bits, 24U, 1U, 0U); // st
    set_bits_msb(fich_bits, 25U, 7U, 0U); // sc
    append_ysf_crc(fich_bits);
}

static void
encode_fich_input(const uint8_t fich_bits[48], int corrupt_payload_crc, int corrupt_golay, uint8_t input[100]) {
    uint8_t encoded_words[96];
    uint8_t source_bits[48];
    uint8_t dibits[100];

    for (size_t i = 0; i < 100U; i++) {
        input[i] = 0U;
        dibits[i] = 0U;
    }
    DSD_MEMCPY(source_bits, fich_bits, 48U);
    if (corrupt_payload_crc) {
        source_bits[7] ^= 1U;
    }

    for (size_t word = 0; word < 4U; word++) {
        uint8_t msg[12];
        for (size_t bit = 0; bit < 12U; bit++) {
            msg[bit] = source_bits[(word * 12U) + bit];
        }
        Golay_24_12_encode(msg, &encoded_words[word * 24U]);
    }

    if (corrupt_golay) {
        encoded_words[12] ^= 1U;
        encoded_words[13] ^= 1U;
        encoded_words[14] ^= 1U;
        encoded_words[15] ^= 1U;
        encoded_words[16] ^= 1U;
    }

    encode_k5_bits_to_dibits(encoded_words, 96U, dibits);
    for (size_t i = 0; i < 20U; i++) {
        for (size_t j = 0; j < 5U; j++) {
            input[i + (j * 20U)] = dibits[j + (i * 5U)];
        }
    }
}

static void
append_dibits_to_stream(const uint8_t* dibits, size_t count) {
    assert(g_dibit_stream_len + count <= sizeof(g_dibit_stream));
    DSD_MEMCPY(&g_dibit_stream[g_dibit_stream_len], dibits, count);
    for (size_t i = 0; i < count; i++) {
        g_llr_magnitude[g_dibit_stream_len + i][0] = 255;
        g_llr_magnitude[g_dibit_stream_len + i][1] = 255;
    }
    g_dibit_stream_len += count;
}

static void
append_interleaved_full_rate_dch_blocks(const uint8_t dch0[180], const uint8_t dch1[180]) {
    for (size_t block = 0; block < 5U; block++) {
        append_dibits_to_stream(&dch0[block * 36U], 36U);
        append_dibits_to_stream(&dch1[block * 36U], 36U);
    }
}

/* Dibit i of a V/D1 frame's VCH `block`. Every block of a frame differs (a pattern that only shifted by the block would
   repeat block 0 as block 4), so a VCH decoded twice, out of order or not at all shows (issue #660). */
static uint8_t
vd_type1_voice_dibit(uint8_t voice_seed, size_t block, size_t i) {
    uint32_t x = ((uint32_t)voice_seed * 131U) + ((uint32_t)block * 977U) + ((uint32_t)i * 31U) + 1U;
    x ^= x >> 7U;
    x *= 0x9E3779B1U;
    return (uint8_t)((x >> 15U) & 3U);
}

static void
append_vd_type1_blocks(const uint8_t dch[180], uint8_t voice_seed) {
    uint8_t voice[DSD_AMBE_2450_DIBITS];

    for (size_t block = 0; block < 5U; block++) {
        append_dibits_to_stream(&dch[block * 36U], 36U);
        for (size_t i = 0; i < sizeof(voice); i++) {
            voice[i] = vd_type1_voice_dibit(voice_seed, block, i);
        }
        append_dibits_to_stream(voice, sizeof(voice));
    }
}

/* Each of the five processMbeFrame() calls carried its own VCH, in air order: the frame's AMBE bits, read back through
   the AMBE 2450 interleave, are that VCH's dibits. */
static void
assert_vd_type1_calls_carry_each_vch(uint8_t voice_seed) {
    for (size_t a = 0; a < 5U; a++) {
        for (size_t b = a + 1U; b < 5U; b++) {
            int same = 1;
            for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
                same &= vd_type1_voice_dibit(voice_seed, a, i) == vd_type1_voice_dibit(voice_seed, b, i);
            }
            assert(!same);
        }
    }

    assert(g_process_mbe_call_count == 5);
    for (size_t call = 0; call < 5U; call++) {
        assert(g_process_mbe_ambe_nonnull[call] == 1);
        for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
            const uint8_t high = (uint8_t)g_process_mbe_ambe[call][map->high_row][map->high_col];
            const uint8_t low = (uint8_t)g_process_mbe_ambe[call][map->low_row][map->low_col];
            assert(high <= 1U && low <= 1U);
            assert((uint8_t)((high << 1U) | low) == vd_type1_voice_dibit(voice_seed, call, i));
        }
    }
}

/* One V/D type 2 voice block of the 104 bits @p vech, whitened and interleaved as sent. */
static void
append_type2_vech_bits(const uint8_t vech[104]) {
    for (size_t i = 0; i < 52U; i++) {
        uint8_t msb_index = dsd_ysf_vd2_interleave_index(i * 2U);
        uint8_t lsb_index = dsd_ysf_vd2_interleave_index((i * 2U) + 1U);
        uint8_t source_msb = vech[msb_index] ^ test_ysf_pn95_bit(msb_index);
        uint8_t source_lsb = vech[lsb_index] ^ test_ysf_pn95_bit(lsb_index);
        uint8_t dibit = (uint8_t)((source_msb << 1U) | source_lsb);
        append_dibits_to_stream(&dibit, 1U);
    }
}

/* A block of zeros whose added bit (the 104th, sent as 0) reads @p filler. */
static void
append_type2_vech_dibits(uint8_t filler) {
    uint8_t vech[104];
    DSD_MEMSET(vech, 0, sizeof(vech));
    vech[103] = filler;
    append_type2_vech_bits(vech);
}

/* The 104 bits that carry @p ambe_d: 27 bits three times each, 22 once, and the added 0. */
static void
build_type2_vech(const char ambe_d[49], uint8_t vech[104]) {
    for (size_t i = 0; i < 27U; i++) {
        for (size_t copy = 0; copy < 3U; copy++) {
            vech[(i * 3U) + copy] = (uint8_t)ambe_d[i];
        }
    }
    for (size_t i = 0; i < 22U; i++) {
        vech[81U + i] = (uint8_t)ambe_d[27U + i];
    }
    vech[103] = 0U;
}

/* One wrong copy in each of the first @p triplets triplets, the first, second and third copy by turns. */
static void
damage_type2_triplets(uint8_t vech[104], size_t triplets) {
    for (size_t i = 0; i < triplets; i++) {
        vech[(i * 3U) + (i % 3U)] ^= 1U;
    }
}

static void
test_dch_csd1_tracks_destination_and_source(void) {
    static dsd_state state;
    uint8_t bits[160];
    const char payload[] = "DESTCALL01SRCCALL02";

    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);
    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_bytes_to_bits(payload, 20U, bits);

    ysf_dch_decode(&state, 0, 0, 0, 0, 0, bits);

    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "DESTCALL01") == 0);
    assert(strcmp(call.source_text, "SRCCALL02") == 0);
}

static void
test_dch_rid_mode_preserves_target_and_source_state(void) {
    static dsd_state state;
    uint8_t bits[160];

    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);
    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_bytes_to_bits("DSTR1SRCR2FULLSRC003", 20U, bits);

    ysf_dch_decode(&state, 0, 0, 0, 0, 1, bits);

    dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "DSTR1SRCR2") == 0);
    assert(strcmp(call.source_text, "FULLSRC003") == 0);
    const uint64_t first_epoch = call.epoch;

    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_bytes_to_bits("RID01RID02", 10U, bits);

    ysf_dch_decode2(&state, 0, 0, 0, 5, 1, bits);

    call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "RID01RID02") == 0);
    assert(call.source_text[0] == '\0');
    assert(call.epoch != first_epoch);
}

/* CSD2 is the downlink repeater's callsign, then the uplink's (Yaesu "Amateur Radio Digital Standards" Table 4-2;
   MMDVMHost and DSDcc read it so). route_text[0] is the uplink, route_text[1] the downlink. Before, the first ten bytes
   were taken for the uplink, so the two read swapped. */
static void
test_dch_csd2_tracks_uplink_and_downlink(void) {
    static dsd_state state;
    uint8_t bits[160];
    const char payload[] = "DOWNLINK02UPLINK0001";

    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);
    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_bytes_to_bits(payload, 20U, bits);

    ysf_dch_decode(&state, 1, 0, 0, 0, 0, bits);

    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.route_text[0], "UPLINK0001") == 0);
    assert(strcmp(call.route_text[1], "DOWNLINK02") == 0);
}

static void
test_dch_text_clears_and_sanitizes_segments(void) {
    static dsd_state state;
    uint8_t bits[160];
    char payload[20] = {'A', '\n', 0x19, 0x7F, 'Z', ' ', '1', '2', '3', '4',
                        'b', 'a',  'd',  0x01, 'x', 'y', 'z', '!', '?', '~'};

    DSD_MEMSET(&state, 0x5A, sizeof(state));
    state.event_history_s = NULL;
    DSD_MEMSET(bits, 0, sizeof(bits));
    pack_bytes_to_bits(payload, sizeof(payload), bits);

    ysf_dch_decode(&state, 2, 0, 0, 1, 0, bits);

    assert(state.ysf_txt[0][0] == 'A');
    assert(state.ysf_txt[0][1] == ' ');
    assert(state.ysf_txt[0][2] == ' ');
    assert(state.ysf_txt[0][3] == ' ');
    assert(state.ysf_txt[0][4] == 'Z');
    assert(state.ysf_txt[0][13] == ' ');
    assert(state.ysf_txt[0][19] == '~');
}

static void
test_dch2_tracks_destination_source_links_and_remarks(void) {
    static dsd_state state;
    uint8_t bits[80];

    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);

    pack_bytes_to_bits("DEST2CALL3", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 0, 5, 0, bits);
    dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "DEST2CALL3") == 0);

    pack_bytes_to_bits("SRC2CALL45", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 1, 5, 0, bits);
    call = get_test_ysf_call(&state);
    assert(strcmp(call.source_text, "SRC2CALL45") == 0);

    /* V/D type 2 sends the downlink in frame 2 and the uplink in frame 3 (Table 4-4). */
    pack_bytes_to_bits("DN2CALL901", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 2, 5, 0, bits);
    call = get_test_ysf_call(&state);
    assert(strcmp(call.route_text[1], "DN2CALL901") == 0);

    pack_bytes_to_bits("UP2CALL678", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 3, 5, 0, bits);
    call = get_test_ysf_call(&state);
    assert(strcmp(call.route_text[0], "UP2CALL678") == 0);

    pack_bytes_to_bits("RM1AARM2BB", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 4, 5, 0, bits);
    assert(strcmp(state.ysf_rm1, "RM1AA") == 0);
    assert(strcmp(state.ysf_rm2, "RM2BB") == 0);

    pack_bytes_to_bits("RM3CCRM4DD", 10U, bits);
    ysf_dch_decode2(&state, 0, 0, 5, 5, 0, bits);
    assert(strcmp(state.ysf_rm3, "RM3CC") == 0);
    assert(strcmp(state.ysf_rm4, "RM4DD") == 0);
}

static void
test_ysf_crc16_known_values(void) {
    uint8_t bits[48];

    DSD_MEMSET(bits, 0, sizeof(bits));
    assert(ysf_crc16(bits, 0) == 0xFFFFU);
    assert(ysf_crc16(bits, 48) == 0xFFFFU);

    for (size_t i = 0; i < sizeof(bits); i++) {
        bits[i] = (uint8_t)((i * 3U) & 1U);
    }
    assert(ysf_crc16(bits, 48) == 0x2DF0U);
}

static void
test_ysf_fich_conv_decodes_fields_and_failures(void) {
    uint8_t fich_bits[48];
    uint8_t input[100];
    uint8_t dest[32];
    uint32_t v_error = UINT32_MAX;

    InitAllFecFunction();
    make_fich_bits(fich_bits);

    encode_fich_input(fich_bits, 0, 0, input);
    DSD_MEMSET(dest, 0xA5, sizeof(dest));
    assert(ysf_conv_fich(input, dest, &v_error) == 0);
    assert(v_error != UINT32_MAX);
    assert(memcmp(dest, fich_bits, 32U) == 0);
    assert(convert_bits_into_output(&dest[0], 2U) == 1U);
    assert(convert_bits_into_output(&dest[4], 2U) == 3U);
    assert(convert_bits_into_output(&dest[6], 2U) == 2U);
    assert(convert_bits_into_output(&dest[8], 2U) == 1U);
    assert(convert_bits_into_output(&dest[10], 3U) == 5U);
    assert(convert_bits_into_output(&dest[13], 3U) == 6U);
    assert(convert_bits_into_output(&dest[18], 3U) == 4U);
    assert(dest[21] == 1U);
    assert(convert_bits_into_output(&dest[22], 2U) == 2U);
    assert(dest[24] == 1U);
    assert(convert_bits_into_output(&dest[25], 7U) == 42U);

    encode_fich_input(fich_bits, 1, 0, input);
    assert(ysf_conv_fich(input, dest, NULL) == -2);

    encode_fich_input(fich_bits, 0, 1, input);
    assert(ysf_conv_fich(input, dest, NULL) != 0);
}

static void
test_ysf_type2_ambe_majority_and_tail_bits(void) {
    uint8_t vech_bits[104];
    uint8_t temp[512];
    char ambe_d[49];

    DSD_MEMSET(vech_bits, 0, sizeof(vech_bits));
    DSD_MEMSET(temp, 0xA5, sizeof(temp));
    DSD_MEMSET(ambe_d, 0x5A, sizeof(ambe_d));

    vech_bits[0] = 1U;
    vech_bits[1] = 1U;
    vech_bits[2] = 0U;
    vech_bits[3] = 1U;
    vech_bits[4] = 0U;
    vech_bits[5] = 0U;
    for (size_t i = 0; i < 22U; i++) {
        vech_bits[81U + i] = (uint8_t)(i & 1U);
    }

    /* Both of the first two triplets disagree. */
    assert(ysf_build_type2_ambe(vech_bits, temp, ambe_d) == 2);

    assert(temp[0] == 1U);
    assert(temp[1] == 0U);
    for (size_t i = 0; i < 22U; i++) {
        assert(temp[27U + i] == (uint8_t)(i & 1U));
    }
    for (size_t i = 0; i < 49U; i++) {
        assert((uint8_t)ambe_d[i] == temp[i]);
    }
    assert(temp[49] == 0U);
}

/* Issue #1122: the errors of a V/D type 2 block are the triplets whose three copies disagree, 0 to 27. The added bit
   carries nothing and the 22 bits sent once cannot be checked, so neither is counted. */
static void
test_ysf_type2_ambe_counts_the_triplets_that_disagree(void) {
    uint8_t vech[104];
    uint8_t temp[512];
    char ambe_d[49];

    /* Each pattern of three copies, in the first, a middle and the last triplet. */
    static const size_t k_triplets[3] = {0U, 13U, 26U};
    for (size_t t = 0; t < 3U; t++) {
        for (unsigned pattern = 0; pattern < 8U; pattern++) {
            const unsigned ones = (pattern >> 2U) + ((pattern >> 1U) & 1U) + (pattern & 1U);
            DSD_MEMSET(vech, 0, sizeof(vech));
            for (size_t copy = 0; copy < 3U; copy++) {
                vech[(k_triplets[t] * 3U) + copy] = (uint8_t)((pattern >> (2U - copy)) & 1U);
            }
            assert(ysf_build_type2_ambe(vech, temp, ambe_d) == ((ones == 1U || ones == 2U) ? 1 : 0));
            for (size_t i = 0; i < 49U; i++) {
                assert(ambe_d[i] == (char)(i == k_triplets[t] && ones >= 2U));
            }
        }
    }

    /* One wrong copy in some, most and all of the triplets of a block: every one is counted and corrected. */
    char sent[49];
    for (size_t i = 0; i < 49U; i++) {
        sent[i] = (char)(((i * 7U) + 2U) % 3U == 1U);
    }
    static const int k_counts[4] = {0, 1, 9, 27};
    for (size_t c = 0; c < 4U; c++) {
        build_type2_vech(sent, vech);
        damage_type2_triplets(vech, (size_t)k_counts[c]);
        assert(ysf_build_type2_ambe(vech, temp, ambe_d) == k_counts[c]);
        assert(memcmp(ambe_d, sent, sizeof(sent)) == 0);
        /* The added bit received as 1 is no error of the voice. */
        vech[103] = 1U;
        assert(ysf_build_type2_ambe(vech, temp, ambe_d) == k_counts[c]);
        assert(memcmp(ambe_d, sent, sizeof(sent)) == 0);
    }

    /* Nor can a wrong bit among the 22 sent once be seen. */
    for (size_t i = 0; i < 22U; i++) {
        build_type2_vech(sent, vech);
        vech[81U + i] ^= 1U;
        assert(ysf_build_type2_ambe(vech, temp, ambe_d) == 0);
        assert(ambe_d[27U + i] != sent[27U + i]);
    }
}

static void
test_ysf_conv_dch_decodes_valid_csd1_and_rejects_crc_error(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t input[180];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);
    encode_dch_payload_to_input("DCHDST0001DCHSRC0002", 20U, input, 176U, 9U, 0);

    assert(ysf_conv_dch(&opts, &state, 0, 0, 0, 0, 0, input) == 0);
    dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "DCHDST0001") == 0);
    assert(strcmp(call.source_text, "DCHSRC0002") == 0);

    encode_dch_payload_to_input("BADDST0001BADSRC0002", 20U, input, 176U, 9U, 1);

    assert(ysf_conv_dch(&opts, &state, 0, 0, 0, 0, 0, input) == -2);
    call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "DCHDST0001") == 0);
    assert(strcmp(call.source_text, "DCHSRC0002") == 0);
}

static void
test_ysf_conv_dch2_decodes_valid_source_and_rejects_crc_error(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t input[100];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    begin_test_ysf_call(&state);
    encode_dch_payload_to_input("DCH2SRC789", 10U, input, 96U, 5U, 0);

    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == 0);
    dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.source_text, "DCH2SRC789") == 0);

    encode_dch_payload_to_input("DCH2BAD789", 10U, input, 96U, 5U, 1);

    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == -2);
    call = get_test_ysf_call(&state);
    assert(strcmp(call.source_text, "DCH2SRC789") == 0);
}

/* What the signal search's confirmation can read when the evidence hook fires: the app-control observer copies the
 * active call's callsigns inside the hook, from state, and only on that confirmation. The last report a frame makes is
 * the freshest view the search keeps. */
static struct {
    int calls;
    int call_active;
    char source_text[DSD_CALL_IDENTITY_TEXT_SIZE];
    char target_text[DSD_CALL_IDENTITY_TEXT_SIZE];
} g_search_evidence;

static void
capture_search_evidence(const dsd_state* state, const char* protocol, int sync, int slot, uint32_t target,
                        uint32_t source, const char* access) {
    (void)sync;
    (void)slot;
    (void)target;
    (void)source;
    (void)access;
    assert(protocol != NULL && strcmp(protocol, "YSF") == 0);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    g_search_evidence.calls++;
    const int active = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                       && call.protocol == state->synctype;
    g_search_evidence.call_active = active;
    DSD_SNPRINTF(g_search_evidence.source_text, sizeof(g_search_evidence.source_text), "%s",
                 active ? call.source_text : "");
    DSD_SNPRINTF(g_search_evidence.target_text, sizeof(g_search_evidence.target_text), "%s",
                 active ? call.target_text : "");
}

/* Call notes a signal search hears, and the source the slot-0 call record named when each arrived. */
static int g_call_notes;
static char g_call_note_source[64];

static void
capture_call_note(const dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    g_call_notes++;
    g_call_note_source[0] = '\0';
    if (slot == 0U && dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
        DSD_SNPRINTF(g_call_note_source, sizeof(g_call_note_source), "%s", call.source_text);
    }
}

/* A V/D2 DCH whose CRC passes reports to the search after its callsign is on the call, so the last DCH of a
 * transmission still names the station; a damaged one reports nothing. */
static void
test_ysf_conv_dch2_search_evidence_follows_the_callsign(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t input[100];

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&g_search_evidence, 0, sizeof(g_search_evidence));
    state.synctype = DSD_SYNC_YSF_POS;
    begin_test_ysf_call(&state);
    dsd_signal_search_evidence_set(capture_search_evidence);
    dsd_signal_search_call_set(capture_call_note);
    g_call_notes = 0;

    encode_dch_payload_to_input("DCH2BAD789", 10U, input, 96U, 5U, 1);
    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == -2);
    assert(g_search_evidence.calls == 0 && g_call_notes == 0);

    encode_dch_payload_to_input("DCH2SRC789", 10U, input, 96U, 5U, 0);
    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == 0);
    dsd_signal_search_evidence_set(NULL);
    dsd_signal_search_call_set(NULL);

    assert(g_search_evidence.calls == 1);
    assert(g_call_notes == 1 && strcmp(g_call_note_source, "DCH2SRC789") == 0);
    assert(g_search_evidence.call_active == 1);
    assert(strcmp(g_search_evidence.source_text, "DCH2SRC789") == 0);
    dsd_state_ext_free_all(&state);
}

/* A header frame's FICH reports before the frame opens its call, and the callsigns arrive in its CRC-checked DCH: each
 * DCH reports to the search once its callsigns are on the call, so a header followed by nothing decodable still
 * names the stations. */
static void
test_process_ysf_header_search_evidence_follows_the_callsigns(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&g_search_evidence, 0, sizeof(g_search_evidence));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    state.synctype = DSD_SYNC_YSF_POS;

    make_fich_bits_for_full_rate_data(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("SRCHDST001SRCHSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("SRCHDNL004SRCHUPL003", 20U, dch1, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch0, dch1);

    dsd_signal_search_evidence_set(capture_search_evidence);
    processYSF(&opts, &state);
    dsd_signal_search_evidence_set(NULL);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_search_evidence.calls >= 1);
    assert(g_search_evidence.call_active == 1);
    assert(strcmp(g_search_evidence.target_text, "SRCHDST001") == 0);
    assert(strcmp(g_search_evidence.source_text, "SRCHSRC002") == 0);
    dsd_state_ext_free_all(&state);
}

static void
test_process_ysf_full_rate_data_routes_fich_and_dch_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;

    make_fich_bits_for_full_rate_data(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("PYSFDST001PYSFSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("PYSFDNL004PYSFUPL003", 20U, dch1, 176U, 9U, 0);

    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch0, dch1);

    processYSF(&opts, &state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(state.ysf_fi == 0U);
    assert(state.ysf_dt == 1U);
    assert(state.ysf_cm == 0U);
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.kind == DSD_CALL_KIND_DATA);
    assert(strcmp(call.target_text, "PYSFDST001") == 0);
    assert(strcmp(call.source_text, "PYSFSRC002") == 0);
    assert(strcmp(call.route_text[0], "PYSFUPL003") == 0);
    assert(strcmp(call.route_text[1], "PYSFDNL004") == 0);
}

static void
test_process_ysf_vd_type1_routes_ehr_voice_and_dch_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    DSD_MEMSET(g_process_mbe_synctype, 0, sizeof(g_process_mbe_synctype));
    DSD_MEMSET(g_process_mbe_ambe_nonnull, 0, sizeof(g_process_mbe_ambe_nonnull));
    DSD_MEMSET(g_process_mbe_ambe, 0, sizeof(g_process_mbe_ambe));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);

    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);

    processYSF(&opts, &state);

    /* Issue #660: all five VCHs reach the vocoder, the fifth included, each with its own bits. */
    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_call_count == 5);
    for (size_t i = 0; i < 5U; i++) {
        assert(g_process_mbe_synctype[i] == DSD_SYNC_NXDN_POS);
        // The NXDN decoder is borrowed; the frame stays YSF's, so no NXDN cipher touches it (issue #656).
        assert(g_process_mbe_protocol[i] == DSD_VOICE_PROTOCOL_YSF);
        assert(g_process_mbe_ambe_nonnull[i] == 1);
    }
    assert_vd_type1_calls_carry_each_vch(1U);
    assert(state.synctype == 0);
    assert(state.ysf_fi == 1U);
    assert(state.ysf_dt == 0U);
    assert(state.ysf_cm == 0U);
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.target_text, "VD1DST0001") == 0);
    assert(strcmp(call.source_text, "VD1SRC0002") == 0);
}

/* The LLR magnitude a V/D1 case gives bit @p low (0 the high bit, 1 the low bit) of dibit @p i of VCH @p block: every
   bit of a VCH its own, every VCH its own range, one erasure (0) and one past 255. */
static int16_t
vd_type1_voice_magnitude(size_t block, size_t i, int low) {
    if (block == 1U && i == 4U && low) {
        return 0;
    }
    if (block == 3U && i == 9U && !low) {
        return 400;
    }
    return (int16_t)(1U + (block * 40U) + (i * 2U) + (unsigned)low);
}

/* Where dibit @p i of VCH @p block sits in a V/D1 frame's stream: after the 100-dibit FICH, each VCH behind its DCH. */
static size_t
vd_type1_voice_position(size_t block, size_t i) {
    return 100U + (block * 72U) + 36U + i;
}

/* Issue #1123: each of the five VCHs reaches the vocoder soft, every bit in its AMBE 2450 interleave cell with its own
   dibit's confidence for that bit (the high bit's from llr[0], the low bit's from llr[1], 255 from there up), the cells
   the interleave never reaches bit 0 at confidence 0; the DCH stays hard. */
static void
test_process_ysf_vd_type1_voice_reaches_the_vocoder_soft(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    DSD_MEMSET(g_process_mbe_soft_ambe, 0xA5, sizeof(g_process_mbe_soft_ambe));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;
    g_process_mbe_hard_count = 0;
    g_process_mbe_soft_count = 0;
    g_soft_dibit_reads = 0;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 2U);
    for (size_t block = 0; block < 5U; block++) {
        for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
            const size_t pos = vd_type1_voice_position(block, i);
            assert(g_dibit_stream[pos] == vd_type1_voice_dibit(2U, block, i));
            g_llr_magnitude[pos][0] = vd_type1_voice_magnitude(block, i, 0);
            g_llr_magnitude[pos][1] = vd_type1_voice_magnitude(block, i, 1);
        }
    }

    processYSF(opts, state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_hard_count == 0);
    assert(g_process_mbe_soft_count == 5);
    assert(g_soft_dibit_reads == (size_t)5U * DSD_AMBE_2450_DIBITS);
    for (size_t call = 0; call < 5U; call++) {
        assert(g_process_mbe_protocol[call] == DSD_VOICE_PROTOCOL_YSF);
        assert(g_process_mbe_synctype[call] == DSD_SYNC_NXDN_POS);
        dsd_vocoder_soft_bit want[4][24];
        DSD_MEMSET(want, 0, sizeof(want));
        for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
            const uint8_t dibit = vd_type1_voice_dibit(2U, call, i);
            const int16_t high = vd_type1_voice_magnitude(call, i, 0);
            const int16_t low = vd_type1_voice_magnitude(call, i, 1);
            want[map->high_row][map->high_col].bit = (uint8_t)(dibit >> 1U);
            want[map->high_row][map->high_col].reliability = (uint8_t)(high > 255 ? 255 : high);
            want[map->low_row][map->low_col].bit = (uint8_t)(dibit & 1U);
            want[map->low_row][map->low_col].reliability = (uint8_t)(low > 255 ? 255 : low);
        }
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 24; col++) {
                assert(g_process_mbe_soft_ambe[call][row][col].bit == want[row][col].bit);
                assert(g_process_mbe_soft_ambe[call][row][col].reliability == want[row][col].reliability);
            }
        }
    }
    const dsd_call_snapshot call = get_test_ysf_call(state);
    assert(strcmp(call.target_text, "VD1DST0001") == 0);
    assert(strcmp(call.source_text, "VD1SRC0002") == 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #1123: a payload dibit read soft carries its two bits' confidences; one the fallback layout stands in for after
   the stream changed (issue #1056) is read from nothing and is an erasure, both bits at confidence 0. */
static void
test_ysf_payload_dibit_stand_in_is_an_erasure(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_soft_dibit_reads = 0;
    const uint8_t dibits[2] = {2U, 3U};
    append_dibits_to_stream(dibits, 2U);
    g_llr_magnitude[0][0] = 17;
    g_llr_magnitude[0][1] = 300;

    uint8_t conf[2] = {0x77U, 0x77U};
    assert(ysf_read_payload_dibit_soft(opts, state, true, conf) == 0);
    assert(conf[0] == 0U && conf[1] == 0U);
    assert(g_dibit_stream_pos == 0U && g_soft_dibit_reads == 0U);

    assert(ysf_read_payload_dibit_soft(opts, state, false, conf) == 2);
    assert(conf[0] == 17U && conf[1] == 255U);
    assert(g_dibit_stream_pos == 1U && g_soft_dibit_reads == 1U);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void prepare_gain_stage(dsd_state* state);

/* The LLR magnitude a full-rate case gives bit @p low of dibit @p d of voice slot @p slot: every bit of a slot its
   own, every slot its own range, one erasure (0) and one past 255. */
static int16_t
full_rate_voice_magnitude(size_t slot, size_t d, int low) {
    if (slot == 2U && d == 40U && !low) {
        return 0;
    }
    if (slot == 4U && d == 11U && low) {
        return 500;
    }
    return (int16_t)(1U + (slot * 20U) + (d * 2U) + (unsigned)low);
}

/* Issue #1123: each full-rate voice slot reaches the vocoder soft under the borrowed P25 Phase 1 synctype, every raw
   bit with its own dibit's confidence for that bit, taken through the full-rate interleave and rows with the bit
   (dsd_ysf_unpack_full_rate_imbe_soft(), whose layout YSF_FRAME states on its own). */
static void
test_process_ysf_full_rate_voice_reaches_the_vocoder_soft(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    uint8_t fich_bits[48];
    uint8_t fich_input[100];

    InitAllFecFunction();
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->floating_point = 1;
    prepare_gain_stage(state);
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    DSD_MEMSET(g_process_mbe_soft_imbe, 0xA5, sizeof(g_process_mbe_soft_imbe));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;
    g_process_mbe_hard_count = 0;
    g_process_mbe_soft_count = 0;
    g_soft_dibit_reads = 0;

    make_fich_bits_for_full_rate_voice(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    append_dibits_to_stream(fich_input, 100U);
    for (size_t slot = 0; slot < 5U; slot++) {
        uint8_t voice[72];
        for (size_t d = 0; d < sizeof(voice); d++) {
            voice[d] = (uint8_t)(((slot * 3U) + (d * 7U) + (d / 5U)) & 3U);
        }
        const size_t at = g_dibit_stream_len;
        append_dibits_to_stream(voice, sizeof(voice));
        for (size_t d = 0; d < sizeof(voice); d++) {
            g_llr_magnitude[at + d][0] = full_rate_voice_magnitude(slot, d, 0);
            g_llr_magnitude[at + d][1] = full_rate_voice_magnitude(slot, d, 1);
        }
    }

    processYSF(opts, state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_hard_count == 0);
    assert(g_process_mbe_soft_count == 5);
    assert(g_soft_dibit_reads == (size_t)5U * 72U);
    for (size_t slot = 0; slot < 5U; slot++) {
        assert(g_process_mbe_protocol[slot] == DSD_VOICE_PROTOCOL_YSF);
        assert(g_process_mbe_synctype[slot] == DSD_SYNC_P25P1_POS);
        uint8_t imbe_raw[144];
        uint8_t raw_conf[144];
        for (size_t d = 0; d < 72U; d++) {
            const uint8_t dibit = g_dibit_stream[100U + (slot * 72U) + d];
            const int16_t high = full_rate_voice_magnitude(slot, d, 0);
            const int16_t low = full_rate_voice_magnitude(slot, d, 1);
            imbe_raw[2U * d] = (uint8_t)(dibit >> 1U);
            imbe_raw[(2U * d) + 1U] = (uint8_t)(dibit & 1U);
            raw_conf[2U * d] = (uint8_t)(high > 255 ? 255 : high);
            raw_conf[(2U * d) + 1U] = (uint8_t)(low > 255 ? 255 : low);
        }
        dsd_vocoder_soft_bit want[8][23];
        dsd_ysf_unpack_full_rate_imbe_soft(imbe_raw, raw_conf, want);
        assert(memcmp(g_process_mbe_soft_imbe[slot], want, sizeof(want)) == 0);
    }
    assert(state->synctype == 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #575: the carrier boundary moved the carrier count while the V/D type 1 payload was read (a replay read adopting
   a recorded retune), in its last voice channel. The data channel and the first four voice channels were read whole
   before the move but decode only after the payload, so they would publish the carrier left's callsigns and play its
   voice after the boundary ended its call: nothing of the payload decodes, as on a sync loss. */
static void
test_process_ysf_vd_type1_split_by_a_carrier_boundary_publishes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    g_boundary_at = 100U + (4U * 72U) + 36U + 10U;

    const int verdict = processYSF(&opts, &state);
    g_boundary_at = SIZE_MAX;

    assert(state.carrier_seq == 1U);
    /* The FICH that checked out was the carrier left's: the frame confirms nothing, and reports nothing decoded, so the
       boundary's restart of the verdict stands and the next carrier's bad-FICH frames are not taken as productive. */
    assert(verdict == 0);
    assert(state.ysf_fich_confirmed == 0);
    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_call_count == 0);
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(call.target_text[0] == '\0');
    assert(call.source_text[0] == '\0');
}

static int g_ysf_search_evidence;

static void
count_ysf_search_evidence(const dsd_state* state, const char* protocol, int sync, int slot, uint32_t target,
                          uint32_t source, const char* access) {
    (void)sync;
    (void)slot;
    (void)state;
    (void)target;
    (void)source;
    (void)access;
    assert(strcmp(protocol, "YSF") == 0);
    g_ysf_search_evidence++;
}

/* A Signal search that leaves the frame (its visit ended, or a command came), or a live read that gives up on a stalled
   input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. A cut FICH decodes nothing, so it
   reports no YSF evidence to the search and observes no call on the fallback dt/fi, and nothing of the payload plays.
   A cut later in the frame leaves the FICH, read whole before it, as it was, and drops the payload. */
static void
test_process_ysf_frame_cut_by_an_input_interruption_publishes_nothing(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_YSF_POS;
    g_ysf_search_evidence = 0;
    dsd_signal_search_evidence_set(count_ysf_search_evidence);
    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);

    /* A whole frame confirms the transmission and plays; its call then ends. */
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    assert(processYSF(&opts, &state) == 1);
    assert(g_process_mbe_call_count == 5);
    const int whole_frame_evidence = g_ysf_search_evidence;
    assert(whole_frame_evidence > 0);
    assert(dsd_call_state_end(&state, 0U, 0.0) == 1);

    static const size_t cuts[2] = {50U, 100U + (4U * 72U) + 36U + 10U}; /* inside the FICH; in the last voice channel */
    static const int fich_evidence[2] = {0, 1};
    for (size_t c = 0; c < 2U; c++) {
        state.input_interrupted = 0;
        g_dibit_stream_len = 0U;
        g_dibit_stream_pos = 0U;
        g_process_mbe_call_count = 0;
        g_ysf_search_evidence = 0;
        append_dibits_to_stream(fich_input, 100U);
        append_vd_type1_blocks(dch, 1U);
        g_interrupt_at = cuts[c];

        (void)processYSF(&opts, &state);
        g_interrupt_at = SIZE_MAX;

        assert(state.input_interrupted == 1);
        assert(state.carrier_seq == 0U);
        assert(g_process_mbe_call_count == 0);
        assert(g_ysf_search_evidence == fich_evidence[c]);
        if (c == 0U) {
            const dsd_call_snapshot call = get_test_ysf_call(&state);
            assert(call.phase != DSD_CALL_PHASE_ACTIVE);
        }
    }
    /* A carrier boundary inside the FICH (issue #575) drops the frame the same way, its evidence too. */
    state.input_interrupted = 0;
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    g_ysf_search_evidence = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    g_boundary_at = 50U;
    (void)processYSF(&opts, &state);
    g_boundary_at = SIZE_MAX;
    assert(state.carrier_seq == 1U);
    assert(g_process_mbe_call_count == 0);
    assert(g_ysf_search_evidence == 0);
    dsd_signal_search_evidence_set(NULL);
    dsd_state_ext_free_all(&state);
}

/* Issue #834: the PROVEN content notes a scan quiet check hears through the content-evidence hook. */
static int g_quiet_proven;
static int g_quiet_other;

static void
record_quiet_note(dsd_state* state, int level, uint32_t hold_ms) {
    (void)state;
    (void)hold_ms;
    if (level == DSD_CONTENT_EVIDENCE_PROVEN) {
        g_quiet_proven++;
    } else {
        g_quiet_other++;
    }
}

/* A header frame through processYSF(), skip-silent @p on, cut by an input interruption at dibit @p cut (SIZE_MAX for
   none): the PROVEN notes it made. */
static int
quiet_ysf_header(int on, size_t cut) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    opts.scan_skip_silent = on;
    state.synctype = DSD_SYNC_YSF_POS;
    make_fich_bits_for_full_rate_data(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("QYSFDST001QYSFSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("QYSFDNL004QYSFUPL003", 20U, dch1, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch0, dch1);
    g_quiet_proven = 0;
    g_quiet_other = 0;
    g_interrupt_at = cut;
    (void)processYSF(&opts, &state);
    g_interrupt_at = SIZE_MAX;
    dsd_state_ext_free_all(&state);
    assert(g_quiet_other == 0);
    return g_quiet_proven;
}

/* A FICH that passed its Golay and CRC-16, and each DCH whose CRC passed, is PROVEN content to a scan quiet check; a
   DCH whose CRC failed and a FICH an input interruption cut are none, and nothing is noted with the setting off. */
static void
test_ysf_checked_fich_and_dch_are_proven_content(void) {
    InitAllFecFunction();
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.content_evidence = record_quiet_note;
    dsd_frame_sync_hooks_set(&hooks);
    assert(quiet_ysf_header(1, SIZE_MAX) >= 2); /* the FICH and the DCH */
    assert(quiet_ysf_header(0, SIZE_MAX) == 0);
    assert(quiet_ysf_header(1, 50U) == 0);

    static dsd_opts opts;
    static dsd_state state;
    uint8_t input[100];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.scan_skip_silent = 1;
    state.synctype = DSD_SYNC_YSF_POS;
    begin_test_ysf_call(&state);
    g_quiet_proven = 0;
    encode_dch_payload_to_input("DCH2BAD789", 10U, input, 96U, 5U, 1);
    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == -2);
    assert(g_quiet_proven == 0);
    encode_dch_payload_to_input("DCH2SRC789", 10U, input, 96U, 5U, 0);
    assert(ysf_conv_dch2(&opts, &state, 0, 0, 1, 5, 0, input) == 0);
    assert(g_quiet_proven == 1);
    dsd_frame_sync_hooks_set(NULL);
    dsd_state_ext_free_all(&state);
}

static void
test_process_ysf_bad_fich_fallback_reopens_ysf_epoch(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    state.synctype = DSD_SYNC_YSF_NEG;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);

    encode_fich_input(fich_bits, 0, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    processYSF(&opts, &state);

    dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.protocol == DSD_SYNC_YSF_NEG);
    const uint64_t first_epoch = call.epoch;
    assert(dsd_call_state_end(&state, 0U, 0.0) == 1);

    encode_fich_input(fich_bits, 1, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    processYSF(&opts, &state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_call_count == 5);
    for (size_t i = 0U; i < 5U; i++) {
        assert(g_process_mbe_synctype[i] == DSD_SYNC_NXDN_POS);
        // The NXDN decoder is borrowed; the frame stays YSF's, so no NXDN cipher touches it (issue #656).
        assert(g_process_mbe_protocol[i] == DSD_VOICE_PROTOCOL_YSF);
    }
    call = get_test_ysf_call(&state);
    assert(call.phase == DSD_CALL_PHASE_ACTIVE);
    assert(call.epoch != first_epoch);
    assert(call.protocol == DSD_SYNC_YSF_NEG);
    assert(call.kind == DSD_CALL_KIND_VOICE);
    dsd_state_ext_free_all(&state);
}

/* #391: processYSF()'s verdict is sticky for the transmission, not per frame. A FICH failure
 * before any FICH has held means the ~460 dibits behind it were laid out by nothing read off
 * the air, so the SPS hunt must refuse them their dwell. After one has held, the same failure
 * falls back to a confirmed frame's dt/fi and still synthesizes and plays voice -- a frame
 * that produced audio must not report having validated nothing. */
static void
test_process_ysf_fich_verdict_is_sticky_per_transmission(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    state.synctype = DSD_SYNC_YSF_NEG;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);

    /* Nothing has confirmed yet, so a failed FICH validated nothing. */
    encode_fich_input(fich_bits, 1, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    assert(processYSF(&opts, &state) == 0);
    assert(state.ysf_fich_confirmed == 0U);

    /* A FICH that holds confirms the transmission. */
    encode_fich_input(fich_bits, 0, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    assert(processYSF(&opts, &state) == 1);
    assert(state.ysf_fich_confirmed == 1U);

    /* The same failure as the first frame, but the fallback dt/fi now come from a frame that
     * did check out, and the payload still reaches the vocoder. */
    encode_fich_input(fich_bits, 1, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    assert(processYSF(&opts, &state) == 1);
    assert(g_process_mbe_call_count == 5);

    /* The flag alone gates the verdict: cleared, the very frame that just reported productive
     * reports unproductive again, so a new transmission cannot inherit the last one's
     * confidence. This binary links only dsd-neo_proto_ysf, so noCarrier() -- which is what
     * clears the flag in the running decoder -- is not reachable here; ENGINE_NO_CARRIER_RESET
     * pins that reset against the real function. */
    state.ysf_fich_confirmed = 0U;
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
    assert(processYSF(&opts, &state) == 0);

    dsd_state_ext_free_all(&state);
}

/* Issue #1056. The fallback layout serves only the frame directly after one of the confirmed transmission that laid out
 * its payload (one frame on, within two symbols), read on the same stream in the same polarity. A sync matched on the
 * noise in a gap after a call (the flag lasts until noCarrier(), which a short gap does not reach) lands anywhere, and
 * the payload the fallback laid out over it ran into the next transmission's header; a frame after a missed one is not
 * told apart from the next transmission's first across a gap one frame long. Otherwise the frame reads its FICH and
 * stops, and reports itself unproductive. */
typedef enum {
    CHAIN_NEXT,              /* the frame directly after */
    CHAIN_SLIP,              /* one symbol more between the syncs */
    CHAIN_MISSED,            /* the hunt missed a frame */
    CHAIN_OFF,               /* a sync matched on noise inside the gap */
    CHAIN_EPOCH,             /* a retune between them */
    CHAIN_POLARITY,          /* the next word matched the other polarity */
    CHAIN_EPOCH_IN_FICH,     /* a stream change while the FICH is read */
    CHAIN_EPOCH_AT_FICH_END, /* a stream change as the FICH's last dibit is read, the FICH itself whole */
    CHAIN_INTERRUPT,         /* an input interruption the engine took up between them */
    CHAIN_TERMINATOR,        /* the frame before was the transmission's terminator */
    CHAIN_INPUT_END,         /* the input ended inside the FICH */
    CHAIN_EPOCH_IN_PAYLOAD,  /* a stream change (a replay reset) inside the payload of the fallback frame */
    CHAIN_NOTHING_LAID,      /* the layout the frame before verified lays nothing out (a test frame) */
    CHAIN_CASES,
} chain_case;

/* A verified FICH of V/D1 voice with @p fi and @p dt. */
static void
make_fich_bits_with(uint8_t fich_bits[48], uint32_t fi, uint32_t dt) {
    make_fich_bits_for_vd_type1(fich_bits);
    set_bits_msb(fich_bits, 0U, 2U, fi);
    set_bits_msb(fich_bits, 22U, 2U, dt);
    append_ysf_crc(fich_bits);
}

static void
test_process_ysf_fich_fallback_follows_the_frame_chain(void) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    state->synctype = DSD_SYNC_YSF_NEG;
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);

    for (int k = 0; k < (int)CHAIN_CASES; k++) {
        /* A verified frame first, which starts a fresh chain. */
        if (k == (int)CHAIN_TERMINATOR) {
            make_fich_bits_with(fich_bits, 2U, 0U);
        } else if (k == (int)CHAIN_NOTHING_LAID) {
            make_fich_bits_with(fich_bits, 3U, 2U);
        } else {
            make_fich_bits_for_vd_type1(fich_bits);
        }
        encode_fich_input(fich_bits, 0, 0, fich_input);
        g_dibit_stream_len = 0U;
        g_dibit_stream_pos = 0U;
        g_process_mbe_call_count = 0;
        append_dibits_to_stream(fich_input, 100U);
        append_vd_type1_blocks(dch, 1U);
        assert(processYSF(opts, state) == 1);
        assert(state->ysf_fich_confirmed == 1U);

        switch ((chain_case)k) {
            case CHAIN_SLIP: g_next_sync_shift = 1; break;
            case CHAIN_MISSED: g_next_sync_shift = 480; break;
            case CHAIN_OFF: g_next_sync_shift = -173; break;
            case CHAIN_EPOCH: state->symbol_clock_epoch++; break;
            case CHAIN_POLARITY: state->synctype = DSD_SYNC_YSF_POS; break;
            case CHAIN_EPOCH_IN_FICH: g_epoch_bump_at = 35U; break;
            case CHAIN_EPOCH_AT_FICH_END: g_epoch_bump_at = 99U; break;
            case CHAIN_INTERRUPT: state->input_interrupt_seq++; break;
            case CHAIN_INPUT_END: g_exit_at = 60U; break;
            case CHAIN_EPOCH_IN_PAYLOAD: g_epoch_bump_at = 130U; break;
            default: break;
        }
        make_fich_bits_for_vd_type1(fich_bits);
        /* The FICH fails, but for the case whose stream changes as its last dibit is read: it verifies. */
        encode_fich_input(fich_bits, k == (int)CHAIN_EPOCH_AT_FICH_END ? 0 : 1, 0, fich_input);
        g_dibit_stream_len = 0U;
        g_dibit_stream_pos = 0U;
        g_process_mbe_call_count = 0;
        append_dibits_to_stream(fich_input, 100U);
        append_vd_type1_blocks(dch, 1U);
        const int productive = processYSF(opts, state);
        g_epoch_bump_at = SIZE_MAX;
        g_exit_at = SIZE_MAX;
        dsd_exitflag_store(0);
        state->input_interrupted = 0;
        state->input_interrupt_reason = 0;
        state->synctype = DSD_SYNC_YSF_NEG;
        if (k == (int)CHAIN_NEXT || k == (int)CHAIN_SLIP) {
            /* The fallback layout: the payload read and voiced, the frame productive. */
            assert(g_dibit_stream_pos == g_dibit_stream_len);
            assert(g_process_mbe_call_count == 5);
            assert(productive == 1);
        } else if (k == (int)CHAIN_EPOCH_IN_PAYLOAD) {
            /* Laid out, but the stream changed inside the payload: none of it is the transmission's, the read stops
               at the change (the dibit read as the epoch moved is the last), nothing is voiced, and the frame validated
               nothing. */
            assert(g_dibit_stream_pos == 131U);
            assert(g_process_mbe_call_count == 0);
            assert(productive == 0);
        } else if (k == (int)CHAIN_EPOCH_AT_FICH_END) {
            /* The FICH is whole and verifies, but the stream changed as its last dibit was read: the payload would be
               the new stream's, and the frame is dropped there. */
            assert(g_dibit_stream_pos == 100U);
            assert(g_process_mbe_call_count == 0);
            assert(productive == 0);
        } else if (k == (int)CHAIN_EPOCH_IN_FICH) {
            /* The stream changed inside the FICH: the read stops at the change (the dibit read as the epoch moved is
               the last), and the frame is dropped. */
            assert(g_dibit_stream_pos == 36U);
            assert(g_process_mbe_call_count == 0);
            assert(productive == 0);
        } else {
            /* The FICH only: the hunt reads on from there, and the frame validated nothing. */
            assert(g_dibit_stream_pos == 100U);
            assert(g_process_mbe_call_count == 0);
            assert(productive == 0);
        }
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* The FICH-failure fallback is each carrier's own (issue #890): two decoder states interleaved, A confirmed on V/D1
 * voice and B on full-rate data. A loses a FICH and lays its frame out as voice, not as the data layout B last
 * verified. */
static void
test_process_ysf_fich_fallback_is_per_decoder_state(void) {
    static dsd_opts opts;
    static dsd_state state_a;
    static dsd_state state_b;
    uint8_t fich_vd1[48];
    uint8_t fich_data[48];
    uint8_t fich_input[100];
    uint8_t dch_vd1[180];
    uint8_t dch_data0[180];
    uint8_t dch_data1[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state_a, 0, sizeof(state_a));
    DSD_MEMSET(&state_b, 0, sizeof(state_b));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    state_a.synctype = DSD_SYNC_YSF_NEG;
    state_b.synctype = DSD_SYNC_YSF_NEG;

    make_fich_bits_for_vd_type1(fich_vd1);
    make_fich_bits_for_full_rate_data(fich_data);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch_vd1, 176U, 9U, 0);
    encode_dch_payload_to_input("PYSFDST001PYSFSRC002", 20U, dch_data0, 176U, 9U, 0);
    encode_dch_payload_to_input("PYSFUPL003PYSFDNL004", 20U, dch_data1, 176U, 9U, 0);

    /* A verifies a V/D1 FICH. */
    encode_fich_input(fich_vd1, 0, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch_vd1, 1U);
    assert(processYSF(&opts, &state_a) == 1);
    assert(state_a.ysf_dt == 0U);

    /* B verifies a full-rate data FICH. */
    encode_fich_input(fich_data, 0, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch_data0, dch_data1);
    assert(processYSF(&opts, &state_b) == 1);
    assert(state_b.ysf_dt == 1U);

    /* A's next FICH fails, its frame directly after A's last on A's own carrier (the harness's one modelled clock went
       a frame on for B): its own V/D1 layout plays, not B's data layout. */
    g_next_sync_shift = -480;
    encode_fich_input(fich_vd1, 1, 0, fich_input);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_process_mbe_call_count = 0;
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch_vd1, 1U);
    assert(processYSF(&opts, &state_a) == 1);
    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_process_mbe_call_count == 5);
    assert(state_a.ysf_dt == 0U);
    assert(state_b.ysf_dt == 1U);

    dsd_state_ext_free_all(&state_a);
    dsd_state_ext_free_all(&state_b);
}

/* The output buffers the gain stage (dsd_voice_chain_run()) and short staging write, for a zeroed state: V/D2 frames
   run it in either output format (issue #652). */
static void
prepare_gain_stage(dsd_state* state) {
    static short out_buf[100 + (160 * 96)];
    state->audio_out_buf = out_buf;
    state->audio_out_buf_p = out_buf + 100;
}

static void
test_process_ysf_vd_type2_routes_dch2_voice_and_audio_errors(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch2[100];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    DSD_MEMSET(g_mbe_inbound_errs2, 0, sizeof(g_mbe_inbound_errs2));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_mbe_call_count = 0;
    opts.floating_point = 1;
    /* A fixed gain of 3, so the staged frame shows the gain stage ran exactly once (issue #652: float output skipped it;
       twice would stage 9x). */
    opts.audio_gain = 3.0F;
    prepare_gain_stage(&state);

    make_fich_bits_for_vd_type2(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);

    append_dibits_to_stream(fich_input, 100U);
    for (size_t block = 0; block < 5U; block++) {
        append_dibits_to_stream(&dch2[block * 20U], 20U);
        append_type2_vech_dibits((block % 2U) == 0U ? 1U : 0U);
    }

    processYSF(&opts, &state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_mbe_call_count == 5);
    /* The blocks' added bit reads 1, 0, 1, 0, 1: an error of nothing, to the vocoder and to the count (issue #1122). */
    for (size_t block = 0; block < 5U; block++) {
        assert(g_mbe_inbound_errs2[block] == 0);
    }
    assert(state.debug_audio_errors == 0U);
    assert(state.ysf_fi == 1U);
    assert(state.ysf_dt == 2U);
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(strcmp(call.source_text, "VD2SRC4444") == 0);
    /* Issue #890: with no scan running nobody reads checked media, so the voice path keeps none. */
    assert(call.checked_media_updated_m <= 0.0);
    assert(state.errs == 0 && state.errs2 == 0);
    assert(strcmp(state.err_str, "") == 0);
    // The fifth stubbed frame (5.0), scaled to the int16 scale of the voice buffers and gained once (x3) into the short
    // frame the mixers play, in float output as in 16-bit output.
    const short once = (short)(3.0F * 5.0F * DSD_MBE_PCM16_PER_FLOAT);
    assert(state.s_l[0] == once);
    assert(state.s_l[159] == once);
    assert(fabsf(state.audio_out_temp_buf[0] - (3.0F * 5.0F * DSD_MBE_PCM16_PER_FLOAT)) <= 1e-6F);
}

/* What the state shows of each V/D type 2 block as its audio reaches the voice chain. */
typedef struct {
    int errs;
    int errs2;
    char err_str[sizeof(((dsd_state*)0)->err_str)];
} vd2_shown;

static vd2_shown g_vd2_shown[5];
static int g_vd2_shown_count;

static void
vd2_shown_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    const dsd_state* state = (const dsd_state*)ctx;
    (void)slot;
    (void)frame;
    (void)info;
    assert(g_vd2_shown_count < 5);
    vd2_shown* shown = &g_vd2_shown[g_vd2_shown_count++];
    shown->errs = state->errs;
    shown->errs2 = state->errs2;
    DSD_SNPRINTF(shown->err_str, sizeof(shown->err_str), "%s", state->err_str);
}

/* A V/D type 2 frame of five zero blocks, block n with one wrong copy in @p triplets[n] triplets and an added bit of
   1. */
static void
append_vd_type2_damaged_frame(const int triplets[5]) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch2[100];
    make_fich_bits_for_vd_type2(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);
    append_dibits_to_stream(fich_input, 100U);
    for (size_t block = 0; block < 5U; block++) {
        uint8_t vech[104];
        DSD_MEMSET(vech, 0, sizeof(vech));
        damage_type2_triplets(vech, (size_t)triplets[block]);
        vech[103] = 1U;
        append_dibits_to_stream(&dch2[block * 20U], 20U);
        append_type2_vech_bits(vech);
    }
}

/* Issue #1122: a block shows the errors its votes corrected, in both counts, as "=" marks beside what the vocoder did
   with the frame, and in the session's total. The vocoder hears of none: the votes left nothing wrong, and its own code
   words are not sent, so a count would only make it drop frames that were repaired. A block whose synthesis failed
   counts none, in the total either. */
static void
test_process_ysf_vd_type2_shows_the_errors_its_votes_corrected(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static const int k_triplets[5] = {0, 4, 9, 27, 16};

    InitAllFecFunction();
    for (int fail_at = -1; fail_at < 5; fail_at++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
        g_dibit_stream_len = 0U;
        g_dibit_stream_pos = 0U;
        g_mbe_call_count = 0;
        g_mbe_keep_total = 1;
        g_mbe_fail_at = fail_at;
        g_mbe_flags[2] = MBE_PROCESS_FLAG_REPEAT;
        opts->audio_gain = 1.0F;
        prepare_gain_stage(state);
        append_vd_type2_damaged_frame(k_triplets);

        g_vd2_shown_count = 0;
        dsd_voice_chain_set_observer_for_test(vd2_shown_observe, state);
        processYSF(opts, state);
        dsd_voice_chain_set_observer_for_test(NULL, NULL);
        g_mbe_keep_total = 0;
        g_mbe_fail_at = -1;
        DSD_MEMSET(g_mbe_flags, 0, sizeof(g_mbe_flags));

        assert(g_mbe_call_count == 5 && g_vd2_shown_count == 5);
        uint64_t total = 0U;
        for (int block = 0; block < 5; block++) {
            const int want = block == fail_at ? 0 : k_triplets[block];
            const mbe_process_result* told = &g_mbe_inbound[block];
            assert(told->total_errors == 0 && told->protected_errors == 0 && told->c0_errors == 0
                   && told->c4_errors == 0);
            assert(told->flags == 0U);
            /* Every wrong copy was outvoted. */
            for (size_t i = 0; i < 49U; i++) {
                assert(g_mbe_ambe[block][i] == 0);
            }
            assert(g_vd2_shown[block].errs == want);
            assert(g_vd2_shown[block].errs2 == want);
            char marks[64];
            DSD_MEMSET(marks, 0, sizeof(marks));
            DSD_MEMSET(marks, '=', (size_t)want);
            if (block == 2 && block != fail_at) {
                marks[want] = 'R';
            }
            assert(strcmp(g_vd2_shown[block].err_str, marks) == 0);
            total += (uint64_t)want;
        }
        assert(state->debug_audio_errors == total);
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

/* A block an input interruption cuts is dropped, so the last whole block's counts and marks stay on screen together;
   the counts alone used to go to 0 as the block began. */
static void
test_process_ysf_vd_type2_cut_block_keeps_the_last_blocks_status(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static const int k_triplets[5] = {1, 9, 3, 3, 3};

    InitAllFecFunction();
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;
    g_mbe_call_count = 0;
    g_mbe_keep_total = 1;
    opts->audio_gain = 1.0F;
    prepare_gain_stage(state);
    append_vd_type2_damaged_frame(k_triplets);
    /* Ten dibits into the third block's voice. */
    g_interrupt_at = 100U + (2U * 72U) + 20U + 10U;
    (void)processYSF(opts, state);
    g_interrupt_at = SIZE_MAX;
    g_mbe_keep_total = 0;

    assert(g_mbe_call_count == 2);
    assert(state->errs == 9 && state->errs2 == 9);
    assert(strcmp(state->err_str, "=========") == 0);
    assert(state->debug_audio_errors == 10U);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void reset_ysf_stream(void);

/* A frame of a voice layout whose data channel decodes: the call's source in V/D type 1 and 2, text in the full-rate
   frame that carries CSD3 (two voice slots behind it). V/D type 2's blocks have @p triplets errors to correct. */
enum { CUT_VD1, CUT_VD2, CUT_FULL_RATE, CUT_FULL_RATE_CSD3 };

static void
append_frame_to_cut(int layout, const int triplets[5]) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];
    uint8_t zeros[5 * 72];
    DSD_MEMSET(zeros, 0, sizeof(zeros));
    if (layout == CUT_VD2) {
        append_vd_type2_damaged_frame(triplets);
        return;
    }
    if (layout == CUT_VD1) {
        make_fich_bits_for_vd_type1(fich_bits);
        encode_fich_input(fich_bits, 0, 0, fich_input);
        encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);
        append_dibits_to_stream(fich_input, 100U);
        append_vd_type1_blocks(dch, 1U);
        return;
    }
    make_fich_bits_for_full_rate_voice(fich_bits);
    if (layout == CUT_FULL_RATE_CSD3) {
        set_bits_msb(fich_bits, 10U, 3U, 0U); /* fn */
        set_bits_msb(fich_bits, 13U, 3U, 1U); /* ft */
        append_ysf_crc(fich_bits);
    }
    encode_fich_input(fich_bits, 0, 0, fich_input);
    append_dibits_to_stream(fich_input, 100U);
    if (layout == CUT_FULL_RATE_CSD3) {
        encode_dch_payload_to_input("CSD3TEXT01CSD3TEXT02", 20U, dch, 176U, 9U, 0);
        append_dibits_to_stream(dch, sizeof(dch));
        append_dibits_to_stream(zeros, 36U + (2U * 72U));
    } else {
        append_dibits_to_stream(zeros, sizeof(zeros));
    }
}

/* An input that ends inside a frame's voice (a symbol capture, a WAV, an I/Q replay) leaves the reader standing in for
   the rest of it, and a stream that changes there (a symbol capture replayed from its start) puts another stream's
   symbols in it. A voice channel so cut, and those behind it, are not voiced and not counted; those before it play. The
   data channel, whole before the last voice channel, still decodes. A frame that ends with the input plays whole. */
static void
test_process_ysf_voice_the_stream_does_not_finish_is_not_voiced(void) {
    static const struct {
        int layout;
        size_t at; /* the dibits received whole; SIZE_MAX: all of them */
        int voiced;
        int data; /* the data channel was received whole */
    } k_cases[] = {
        {CUT_VD1, 100U + (2U * 72U) + 36U + 10U, 2, 0},
        {CUT_VD1, 100U + (4U * 72U) + 36U + 10U, 4, 1},
        {CUT_VD1, SIZE_MAX, 5, 1},
        {CUT_VD2, 100U + (2U * 72U) + 20U + 10U, 2, 0},
        {CUT_VD2, 100U + (3U * 72U) + 5U, 3, 0}, /* in the fourth block's data */
        {CUT_VD2, 100U + (4U * 72U) + 20U + 42U, 4, 1},
        {CUT_VD2, SIZE_MAX, 5, 1},
        {CUT_FULL_RATE, 100U + (2U * 72U) + 30U, 2, 0},
        {CUT_FULL_RATE, SIZE_MAX, 5, 0},
        {CUT_FULL_RATE_CSD3, 100U + 216U + 72U + 30U, 1, 1},
        {CUT_FULL_RATE_CSD3, SIZE_MAX, 2, 1},
    };

    static const int k_triplets[5] = {1, 2, 3, 4, 5};
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    InitAllFecFunction();

    /* Each cut twice: the input ends there, and the stream's epoch moves there. */
    for (size_t k = 0; k < 2U * sizeof(k_cases) / sizeof(k_cases[0]); k++) {
        const size_t c = k / 2U;
        const int stream_moves = (int)(k % 2U);
        const int layout = k_cases[c].layout;
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        reset_ysf_stream();
        g_mbe_keep_total = 1;
        opts->audio_gain = 1.0F;
        prepare_gain_stage(state);
        state->synctype = DSD_SYNC_YSF_POS;
        append_frame_to_cut(layout, k_triplets);
        assert(g_dibit_stream_len == 460U); /* a frame less its sync */
        if (k_cases[c].at != SIZE_MAX && stream_moves) {
            g_epoch_bump_at = k_cases[c].at;
        } else if (k_cases[c].at != SIZE_MAX) {
            /* Past the end the reader raises the exit flag and stands in zeros. */
            g_dibit_stream_len = k_cases[c].at;
            g_exit_at = k_cases[c].at;
        }
        (void)processYSF(opts, state);
        g_epoch_bump_at = SIZE_MAX;
        g_exit_at = SIZE_MAX;
        dsd_exitflag_store(0);
        g_mbe_keep_total = 0;

        const int voiced = layout == CUT_VD2 ? g_mbe_call_count : g_process_mbe_call_count;
        if (voiced != k_cases[c].voiced) {
            DSD_FPRINTF(stderr, "cut voice, case %zu, stream moves %d: %d voiced, want %d\n", c, stream_moves, voiced,
                        k_cases[c].voiced);
        }
        assert(voiced == k_cases[c].voiced);
        if (k_cases[c].data && layout == CUT_FULL_RATE_CSD3) {
            assert(memcmp(state->ysf_txt[0], "CSD3TEXT01CSD3TEXT02", 20U) == 0);
        } else if (k_cases[c].data) {
            const dsd_call_snapshot call = get_test_ysf_call(state);
            assert(strcmp(call.source_text, layout == CUT_VD2 ? "VD2SRC4444" : "VD1SRC0002") == 0);
        }
        if (layout == CUT_VD2) {
            uint64_t total = 0U;
            for (int block = 0; block < voiced; block++) {
                total += (uint64_t)k_triplets[block];
            }
            assert(state->debug_audio_errors == total);
            assert(state->errs == k_triplets[voiced - 1] && state->errs2 == state->errs);
        }
        dsd_state_ext_free_all(state);
    }
    free(state);
    free(opts);
}

/* What V/D2 tells the voice chain about each frame it decodes itself, the vocoder bypassed: the media mbelib's result
   says (speech, a tone, a repeat, a mute, and a frame whose synthesis failed), decodable (YSF voice is never
   encrypted) and admitted. */
static dsd_voice_frame_info g_ysf_info_seen[5];
static int g_ysf_info_count;
static int g_ysf_info_bad_calls;

static void
ysf_info_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    (void)ctx;
    (void)frame;
    if (slot != 0 || !info || g_ysf_info_count >= 5) {
        g_ysf_info_bad_calls++;
        return;
    }
    g_ysf_info_seen[g_ysf_info_count++] = *info;
}

/* @p refused: V/D2 decodes inside a receive context whose verdict refuses the traffic. YSF itself carries no identity
   the receive policy names, so the policy admits YSF's own traffic; a context naming NXDN with every RAN blocked
   stands in for a refusal, to show V/D2 passes on the receive verdict it is given. */
static void
run_vd_type2_frame_info(int refused) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch2[100];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_mbe_call_count = 0;
    opts.audio_gain = 1.0F;
    prepare_gain_stage(&state);
    g_mbe_flags[0] = MBE_PROCESS_FLAG_C0_VALID;
    g_mbe_flags[1] = MBE_PROCESS_FLAG_TONE;
    g_mbe_flags[2] = MBE_PROCESS_FLAG_REPEAT;
    g_mbe_flags[3] = MBE_PROCESS_FLAG_REPEAT | MBE_PROCESS_FLAG_MUTE;
    g_mbe_fail_at = 4;
    if (refused) {
        opts.receive.filters[DSD_RECEIVE_RAN].enabled = 1;
        DSD_MEMSET(&opts.receive.filters[DSD_RECEIVE_RAN].block, 0xFF, sizeof(opts.receive.filters[0].block));
        (void)dsd_receive_context_begin(&state, DSD_SYNC_NXDN_POS);
    }

    make_fich_bits_for_vd_type2(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);
    append_dibits_to_stream(fich_input, 100U);
    for (size_t block = 0; block < 5U; block++) {
        append_dibits_to_stream(&dch2[block * 20U], 20U);
        append_type2_vech_dibits(0U);
    }

    g_ysf_info_count = 0;
    g_ysf_info_bad_calls = 0;
    opts.trunk_scan_enabled = 1; /* a scan that reads checked media (issue #890) */
    begin_test_ysf_call(&state);
    dsd_voice_chain_set_observer_for_test(ysf_info_observe, NULL);
    processYSF(&opts, &state);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    DSD_MEMSET(g_mbe_flags, 0, sizeof(g_mbe_flags));
    g_mbe_fail_at = -1;

    assert(g_mbe_call_count == 5);
    assert(g_ysf_info_count == 5 && g_ysf_info_bad_calls == 0);
    static const uint8_t want_media[5] = {DSD_VOICE_MEDIA_SPEECH, DSD_VOICE_MEDIA_TONE, DSD_VOICE_MEDIA_CONCEALED,
                                          DSD_VOICE_MEDIA_CONCEALED, DSD_VOICE_MEDIA_NONE};
    for (int i = 0; i < 5; i++) {
        assert(g_ysf_info_seen[i].media == want_media[i]);
        assert(g_ysf_info_seen[i].decodable == 1U);
        assert(g_ysf_info_seen[i].admitted == (refused ? 0U : 1U));
        assert(g_ysf_info_seen[i].talkspurt == 0U);
    }
    /* Issue #890: only the speech mbelib-neo returned is the call's checked media, the scan's voice credit, and only
       for admitted traffic; the tone, the repeat, the mute and the failed frame are none, though they marked media. */
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(call.media_updated_m > 0.0);
    if (refused) {
        assert(call.checked_media_updated_m <= 0.0);
    } else {
        assert(call.checked_media_started_m > 0.0);
        assert(fabs(call.checked_media_updated_m - call.checked_media_started_m) < 1e-9);
    }
    dsd_state_ext_free_all(&state);
}

static void
test_process_ysf_vd_type2_tells_the_chain_each_frame(void) {
    run_vd_type2_frame_info(0);
    run_vd_type2_frame_info(1);
}

static void
test_process_ysf_terminator_enriches_identity_before_call_end(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I event_history[2];
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(event_history, 0, sizeof(event_history));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    state.event_history_s = event_history;
    init_event_history(&event_history[0], 0U, 255U);
    init_event_history(&event_history[1], 0U, 255U);
    begin_test_ysf_call(&state);
    g_dibit_stream_len = 0U;
    g_dibit_stream_pos = 0U;

    make_fich_bits_for_terminator(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("TERMDST001TERMSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("TERMDNL004TERMUPL003", 20U, dch1, 176U, 9U, 0);

    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch0, dch1);

    processYSF(&opts, &state);

    assert(g_dibit_stream_pos == g_dibit_stream_len);
    const dsd_call_snapshot call = get_test_ysf_call(&state);
    assert(call.phase == DSD_CALL_PHASE_ENDED);
    assert(strcmp(call.target_text, "TERMDST001") == 0);
    assert(strcmp(call.source_text, "TERMSRC002") == 0);
    assert(strcmp(call.route_text[0], "TERMUPL003") == 0);
    assert(strcmp(call.route_text[1], "TERMDNL004") == 0);

    const Event_History* committed = &event_history[0].Event_History_Items[1];
    assert(strcmp(committed->tgt_str, "TERMDST001") == 0);
    assert(strcmp(committed->src_str, "TERMSRC002") == 0);
}

/* Issue #1035: a terminator whose FICH verified ends the frame's sub-sample instant, so the hunt after it reads with
   the window until a word of the next transmission places its own; the same terminator with a FICH that fails its CRC
   and a communications frame end nothing. */
static void
test_process_ysf_verified_terminator_ends_the_instant(void) {
    for (int way = 0; way < 3; way++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        assert(opts != NULL && state != NULL);
        uint8_t fich_bits[48];
        uint8_t fich_input[100];
        uint8_t dch0[180];
        uint8_t dch1[180];

        InitAllFecFunction();
        DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
        begin_test_ysf_call(state);
        g_dibit_stream_len = 0U;
        g_dibit_stream_pos = 0U;
        g_process_mbe_call_count = 0;
        g_end_ysf_transmissions = 0;
        g_end_ysf_at = 0U;

        if (way == 2) {
            make_fich_bits_for_vd_type1(fich_bits);
        } else {
            make_fich_bits_for_terminator(fich_bits);
        }
        encode_fich_input(fich_bits, way == 1, 0, fich_input);
        encode_dch_payload_to_input("TERMDST001TERMSRC002", 20U, dch0, 176U, 9U, 0);
        encode_dch_payload_to_input("TERMDNL004TERMUPL003", 20U, dch1, 176U, 9U, 0);
        append_dibits_to_stream(fich_input, 100U);
        append_interleaved_full_rate_dch_blocks(dch0, dch1);

        (void)processYSF(opts, state);

        assert(g_end_ysf_transmissions == (way == 0 ? 1 : 0));
        /* At the frame's end: its payload is read at the instant first. */
        assert(way != 0 || (g_end_ysf_at == g_dibit_stream_len && g_dibit_stream_len == 460U));
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
}

/* The vocoder writes each voice frame's per-call WAV block (-P) behind its record
 * gate; YSF must not write a second copy of the same frame. The vocoder is stubbed
 * here, so nothing may reach the WAV. */
static void
test_process_ysf_ehr_voice_leaves_call_wav_to_vocoder(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];

    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;

    char wav_path[] = "dsdneo_ysf_wav_XXXXXX";
    const int fd = dsd_mkstemp(wav_path);
    assert(fd >= 0);
    (void)dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 8000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
    assert(opts.wav_out_f != NULL);
    opts.dmr_stereo_wav = 1;

    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);

    processYSF(&opts, &state);
    assert(g_process_mbe_call_count == 5);

    sf_close(opts.wav_out_f);
    opts.wav_out_f = NULL;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
    assert(written != NULL);
    sf_close(written);
    assert(info.frames == 0);
    (void)remove(wav_path);
    dsd_state_ext_free_all(&state);
}

/* V/D2 decodes straight through mbelib and never reaches the vocoder's per-call
 * WAV write, so YSF writes those frames itself, under the call's record policy:
 * an allowed call records, and an allow-list (-W) no YSF call can match does not. */
static void
test_process_ysf_vd_type2_writes_call_wav_under_record_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch2[100];

    for (int blocked = 1; blocked >= 0; --blocked) {
        InitAllFecFunction();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
        DSD_MEMSET(g_mbe_inbound_errs2, 0, sizeof(g_mbe_inbound_errs2));
        g_dibit_stream_len = 0;
        g_dibit_stream_pos = 0;
        g_mbe_call_count = 0;
        opts.floating_point = 1;
        prepare_gain_stage(&state);
        opts.dmr_stereo_wav = 1;
        opts.trunk_use_allow_list = blocked;

        char wav_path[] = "dsdneo_ysf_vd2_wav_XXXXXX";
        const int fd = dsd_mkstemp(wav_path);
        assert(fd >= 0);
        (void)dsd_close(fd);
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof(info));
        info.samplerate = 8000;
        info.channels = 1;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
        opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
        assert(opts.wav_out_f != NULL);

        make_fich_bits_for_vd_type2(fich_bits);
        encode_fich_input(fich_bits, 0, 0, fich_input);
        encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);
        append_dibits_to_stream(fich_input, 100U);
        for (size_t block = 0; block < 5U; block++) {
            append_dibits_to_stream(&dch2[block * 20U], 20U);
            append_type2_vech_dibits((block % 2U) == 0U ? 1U : 0U);
        }

        processYSF(&opts, &state);
        assert(g_mbe_call_count == 5);

        sf_close(opts.wav_out_f);
        opts.wav_out_f = NULL;
        DSD_MEMSET(&info, 0, sizeof(info));
        SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
        assert(written != NULL);
        sf_close(written);
        assert(blocked ? info.frames == 0 : info.frames == (sf_count_t)5 * 160);
        (void)remove(wav_path);
        dsd_state_ext_free_all(&state);
    }
}

/* Issue #661: MBE capture of YSF frames. */
static char g_capture_dir[DSD_TEST_PATH_MAX];

typedef struct {
    int count;
    char name[256];
} capture_dir_ctx;

static int
capture_dir_entry(const char* name, void* user) {
    capture_dir_ctx* ctx = (capture_dir_ctx*)user;
    ctx->count++;
    DSD_SNPRINTF(ctx->name, sizeof ctx->name, "%s", name);
    return 0;
}

static int
remove_capture_dir_entry(const char* name, void* user) {
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", (const char*)user, dsd_test_path_sep(), name);
    (void)remove(path);
    return 0;
}

static void
capture_dir_begin(dsd_opts* opts, const char* prefix) {
    assert(dsd_test_mkdtemp(g_capture_dir, sizeof g_capture_dir, prefix) != NULL);
    DSD_SNPRINTF(opts->mbe_out_dir, sizeof opts->mbe_out_dir, "%s", g_capture_dir);
}

static void
capture_dir_end(void) {
    (void)dsd_dir_list(g_capture_dir, remove_capture_dir_entry, (void*)g_capture_dir);
    (void)dsd_test_rmdir(g_capture_dir);
}

static int
capture_dir_count(char* name, size_t name_size) {
    capture_dir_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof ctx);
    (void)dsd_dir_list(g_capture_dir, capture_dir_entry, &ctx);
    if (name) {
        DSD_SNPRINTF(name, name_size, "%s", ctx.name);
    }
    return ctx.count;
}

static size_t
read_capture_file(const char* name, unsigned char* out, size_t out_size) {
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", g_capture_dir, dsd_test_path_sep(), name);
    FILE* f = fopen(path, "rb");
    assert(f != NULL);
    size_t n = fread(out, 1, out_size, f);
    fclose(f);
    return n;
}

static void
append_vd_type2_frame(int corrupt_fich_crc) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch2[100];
    make_fich_bits_for_vd_type2(fich_bits);
    encode_fich_input(fich_bits, corrupt_fich_crc, 0, fich_input);
    encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);
    append_dibits_to_stream(fich_input, 100U);
    for (size_t block = 0; block < 5U; block++) {
        append_dibits_to_stream(&dch2[block * 20U], 20U);
        append_type2_vech_dibits((block % 2U) == 0U ? 1U : 0U);
    }
}

static void
reset_ysf_stream(void) {
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_mbe_call_count = 0;
    g_process_mbe_call_count = 0;
    g_mbe_fail_at = -1;
}

/* A FICH with fields @p fi, @p cm, @p fn, @p ft and @p dt, the rest as a V/D type 1 frame's. */
static void
make_ysf_fich(uint8_t fich_bits[48], uint8_t fi, uint8_t cm, uint8_t fn, uint8_t ft, uint8_t dt) {
    make_fich_bits_for_vd_type1(fich_bits);
    set_bits_msb(fich_bits, 0U, 2U, fi);
    set_bits_msb(fich_bits, 4U, 2U, cm);
    set_bits_msb(fich_bits, 10U, 3U, fn);
    set_bits_msb(fich_bits, 13U, 3U, ft);
    set_bits_msb(fich_bits, 22U, 2U, dt);
    append_ysf_crc(fich_bits);
}

/* The header (@p fi 0) or terminator (2) of a V/D type 1 call in call mode @p cm, carrying CSD1 @p csd1 (destination,
   source) and CSD2 @p csd2 (downlink, uplink), twenty characters each; with @p corrupt_dch, both DCH blocks fail their
   CRC while the FICH verifies. */
static void
append_ysf_bound_frame_ex(uint8_t fi, uint8_t cm, const char* csd1, const char* csd2, int corrupt_dch) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];
    make_ysf_fich(fich_bits, fi, cm, 0U, 1U, 0U);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input(csd1, 20U, dch0, 176U, 9U, corrupt_dch);
    encode_dch_payload_to_input(csd2, 20U, dch1, 176U, 9U, corrupt_dch);
    append_dibits_to_stream(fich_input, 100U);
    append_interleaved_full_rate_dch_blocks(dch0, dch1);
}

static void
append_ysf_bound_frame(uint8_t fi, uint8_t cm, const char* csd1, const char* csd2) {
    append_ysf_bound_frame_ex(fi, cm, csd1, csd2, 0);
}

/* V/D type 1 voice frame @p fn of a call in call mode @p cm, its DCH @p dch_text (twenty characters): CSD1 in frame 0,
   CSD2 in frame 1. */
static void
append_ysf_vd1_frame(uint8_t cm, uint8_t fn, const char* dch_text) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];
    make_ysf_fich(fich_bits, 1U, cm, fn, 6U, 0U);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input(dch_text, 20U, dch, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    append_vd_type1_blocks(dch, 1U);
}

/* A YSF decoder on the heap, its history kept, with --rdio-unknown-talkgroup 4242. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    Event_History_I* history;
} ysf_call_rig;

static void
ysf_call_rig_open(ysf_call_rig* rig) {
    InitAllFecFunction();
    rig->opts = (dsd_opts*)calloc(1, sizeof(*rig->opts));
    rig->state = (dsd_state*)calloc(1, sizeof(*rig->state));
    rig->history = (Event_History_I*)calloc(2, sizeof(*rig->history));
    assert(rig->opts != NULL && rig->state != NULL && rig->history != NULL);
    init_event_history(&rig->history[0], 0U, 255U);
    init_event_history(&rig->history[1], 0U, 255U);
    rig->state->event_history_s = rig->history;
    rig->opts->rdio_unknown_talkgroup = 4242;
}

static void
ysf_call_rig_close(ysf_call_rig* rig) {
    dsd_state_ext_free_all(rig->state);
    free(rig->history);
    free(rig->state);
    free(rig->opts);
}

/* Plays the frame the stream holds and syncs the slot's history, as the frame sync does before the next frame, then
   empties the stream. */
static void
ysf_call_rig_play(ysf_call_rig* rig) {
    processYSF(rig->opts, rig->state);
    assert(g_dibit_stream_pos == g_dibit_stream_len);
    dsd_event_sync_slot(rig->opts, rig->state, 0U);
    reset_ysf_stream();
}

/* The talkgroup the export gives committed row @p n (1 the latest), the fallback allowed: 4242 when the row takes
   it. */
static uint32_t
ysf_committed_talkgroup(const ysf_call_rig* rig, int n) {
    return dsd_rdio_call_talkgroup(rig->opts, &rig->history[0].Event_History_Items[n], 1);
}

/* Issue #888: an ordinary V/D type 1 call through a repeater, between a header and a terminator: frame 1's DCH (CSD2)
   names the repeaters, which the call keeps as its route; its endpoints stay the caller's. The call is one row, the
   caller's, and, ended by its terminator, it takes the fallback talkgroup. Before, every V/D type 1 frame's DCH was
   read as CSD1, so frame 1 named the repeaters as the call's endpoints and began another call. */
static void
test_process_ysf_repeater_call_is_one_row_that_takes_the_fallback(void) {
    ysf_call_rig rig;
    ysf_call_rig_open(&rig);
    reset_ysf_stream();
    append_ysf_bound_frame(0U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
    ysf_call_rig_play(&rig);
    append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
    ysf_call_rig_play(&rig);
    append_ysf_vd1_frame(0U, 1U, "RPTDNL0004RPTUPL0003");
    ysf_call_rig_play(&rig);
    const dsd_call_snapshot call = get_test_ysf_call(rig.state);
    assert(strcmp(call.source_text, "CALLSRC002") == 0);
    assert(strcmp(call.target_text, "CALLDST001") == 0);
    assert(strcmp(call.route_text[0], "RPTUPL0003") == 0);
    append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
    ysf_call_rig_play(&rig);
    append_ysf_bound_frame(2U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
    ysf_call_rig_play(&rig);
    const dsd_call_snapshot ended = get_test_ysf_call(rig.state);
    assert(ended.epoch == call.epoch && ended.phase == DSD_CALL_PHASE_ENDED);
    assert(rig.history[0].push_seq == 1U);
    assert(strcmp(rig.history[0].Event_History_Items[1].src_str, "CALLSRC002") == 0);
    assert(ysf_committed_talkgroup(&rig, 1) == 4242U);
    ysf_call_rig_close(&rig);
}

/* Issue #888: a YSF call takes the fallback talkgroup only when it has ended on a decoded terminator, as the export
   reads its row. A call ended by a sync loss, or by a change of call mode in band (a group call, then a private one
   with no header or terminator between them), does not: its recording may also hold the start of what came next. The
   private call, ended by its terminator, does. Before, every committed YSF row took the fallback. */
static void
test_process_ysf_call_takes_the_fallback_only_after_a_terminator(void) {
    for (int sync_loss = 1; sync_loss >= 0; sync_loss--) {
        ysf_call_rig rig;
        ysf_call_rig_open(&rig);
        reset_ysf_stream();
        append_ysf_bound_frame(0U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
        ysf_call_rig_play(&rig);
        append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
        ysf_call_rig_play(&rig);
        if (sync_loss) {
            assert(dsd_call_state_end_ex(rig.state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) > 0);
            dsd_event_sync_slot(rig.opts, rig.state, 0U);
            assert(rig.history[0].push_seq == 1U);
            assert(ysf_committed_talkgroup(&rig, 1) == 0U);
        } else {
            append_ysf_vd1_frame(3U, 0U, "CALLDST001CALLSRC002");
            ysf_call_rig_play(&rig);
            assert(get_test_ysf_call(rig.state).kind == DSD_CALL_KIND_PRIVATE_VOICE);
            assert(rig.history[0].push_seq == 1U);
            assert(rig.history[0].Event_History_Items[1].gi == 0);
            assert(ysf_committed_talkgroup(&rig, 1) == 0U);
            append_ysf_bound_frame(2U, 3U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
            ysf_call_rig_play(&rig);
            assert(rig.history[0].push_seq == 2U);
            assert(rig.history[0].Event_History_Items[1].gi == 1);
            assert(ysf_committed_talkgroup(&rig, 1) == 4242U);
        }
        ysf_call_rig_close(&rig);
    }
}

/* Issue #888: a YSF call takes the fallback talkgroup only on its own terminator, decoded by YSF. A call that another
   protocol's terminator ends on the slot (as a P25 Phase 1 TDU heard next in Auto mode ends slot 0 on a terminator,
   whatever call it holds) does not. Before, any terminator end let the YSF row take the fallback. */
static void
test_process_ysf_call_takes_the_fallback_only_on_its_own_terminator(void) {
    ysf_call_rig rig;
    ysf_call_rig_open(&rig);
    reset_ysf_stream();
    append_ysf_bound_frame(0U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
    ysf_call_rig_play(&rig);
    append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
    ysf_call_rig_play(&rig);
    assert(dsd_call_state_end_ex(rig.state, 0U, 0.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_event_sync_slot(rig.opts, rig.state, 0U);
    const dsd_call_snapshot ended = get_test_ysf_call(rig.state);
    assert(ended.phase == DSD_CALL_PHASE_ENDED && ended.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
    assert(rig.history[0].push_seq == 1U);
    assert(strcmp(rig.history[0].Event_History_Items[1].src_str, "CALLSRC002") == 0);
    assert(ysf_committed_talkgroup(&rig, 1) == 0U);
    ysf_call_rig_close(&rig);
}

/* Issue #888: a YSF terminator is the call's own only when its verified FICH's call mode is the one the call's own
   verified FICHs last named. An open group call (CM 0), then a terminator whose FICH verifies but whose DCH fails, so no
   callsign names another call: a private call's (CM 3) or a Radio ID call's (CM 1). The group call ends on that
   terminator, but its row does not take the fallback talkgroup. The group call's own terminator (CM 0), its DCH failed
   too, still gives it the fallback. Before, only the terminator's protocol was checked, so the group row took the
   fallback on the other call's terminator; and then only the call kind its mode maps to, so a Radio ID terminator,
   generic voice, still did. */
static void
test_process_ysf_call_takes_the_fallback_only_on_a_terminator_of_its_call_mode(void) {
    static const uint8_t k_modes[] = {3U, 1U, 0U};
    for (size_t m = 0; m < sizeof k_modes; m++) {
        const uint8_t mode = k_modes[m];
        ysf_call_rig rig;
        ysf_call_rig_open(&rig);
        reset_ysf_stream();
        append_ysf_bound_frame(0U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
        ysf_call_rig_play(&rig);
        append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
        ysf_call_rig_play(&rig);
        const dsd_call_snapshot call = get_test_ysf_call(rig.state);
        assert(call.kind == DSD_CALL_KIND_GROUP_VOICE);
        append_ysf_bound_frame_ex(2U, mode, "CALLDST009CALLSRC008", "RPTDNL0007RPTUPL0006", 1);
        ysf_call_rig_play(&rig);
        const dsd_call_snapshot ended = get_test_ysf_call(rig.state);
        assert(ended.epoch == call.epoch && ended.phase == DSD_CALL_PHASE_ENDED);
        assert(ended.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
        assert(ended.own_terminator == (mode == 0U ? 1U : 0U));
        assert(rig.history[0].push_seq == 1U);
        assert(strcmp(rig.history[0].Event_History_Items[1].src_str, "CALLSRC002") == 0);
        assert(ysf_committed_talkgroup(&rig, 1) == (mode == 0U ? 4242U : 0U));
        ysf_call_rig_close(&rig);
    }
}

/* Issue #888: a terminator heard after a call faded is that call's own only when its verified callsigns, where it has
   them, are the call's. A group call from CALLSRC002 ends on a sync loss (its YSF strings cleared, as noCarrier() does),
   then a group terminator (CM 0) arrives whose verified DCH names another caller, CALLSRC008: the faded call's end
   becomes a terminator end, but not its own. The caller's own terminator, and one whose DCH failed (no callsign to
   compare), still mark it as its own. Before, the faded call was marked by any terminator of its call mode. */
static void
test_process_ysf_faded_call_takes_no_other_callers_terminator(void) {
    static const struct {
        const char* csd1;
        int corrupt_dch;
        uint8_t own;
    } k_cases[] = {
        {"CALLDST001CALLSRC008", 0, 0U},
        {"CALLDST001CALLSRC002", 0, 1U},
        {"CALLDST001CALLSRC008", 1, 1U},
    };

    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        ysf_call_rig rig;
        ysf_call_rig_open(&rig);
        reset_ysf_stream();
        append_ysf_bound_frame(0U, 0U, "CALLDST001CALLSRC002", "RPTDNL0004RPTUPL0003");
        ysf_call_rig_play(&rig);
        append_ysf_vd1_frame(0U, 0U, "CALLDST001CALLSRC002");
        ysf_call_rig_play(&rig);
        const dsd_call_snapshot call = get_test_ysf_call(rig.state);
        assert(strcmp(call.source_text, "CALLSRC002") == 0);
        assert(dsd_call_state_end_ex(rig.state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) > 0);
        dsd_event_sync_slot(rig.opts, rig.state, 0U);
        rig.state->ysf_dt = 9U;
        rig.state->ysf_fi = 9U;
        rig.state->ysf_cm = 9U;
        rig.state->ysf_fich_confirmed = 0U;
        append_ysf_bound_frame_ex(2U, 0U, k_cases[c].csd1, "RPTDNL0004RPTUPL0003", k_cases[c].corrupt_dch);
        ysf_call_rig_play(&rig);
        const dsd_call_snapshot ended = get_test_ysf_call(rig.state);
        assert(ended.epoch == call.epoch && ended.phase == DSD_CALL_PHASE_ENDED);
        assert(strcmp(ended.source_text, "CALLSRC002") == 0);
        assert(ended.end_reason == (uint8_t)DSD_CALL_END_TERMINATOR);
        if (ended.own_terminator != k_cases[c].own) {
            DSD_FPRINTF(stderr, "faded call, terminator %s (DCH %s): own %u, want %u\n", k_cases[c].csd1,
                        k_cases[c].corrupt_dch ? "failed" : "verified", (unsigned)ended.own_terminator,
                        (unsigned)k_cases[c].own);
        }
        assert(ended.own_terminator == k_cases[c].own);
        ysf_call_rig_close(&rig);
    }
}

#ifndef DSD_YSF_TEST_REAL_VOCODER
/* V/D2 decodes straight through mbelib: each block is captured after the vocoder settled its error counts (0 for a
   block mbelib refused), in the record format -r reads back. The synthesis is given a total alone, no C0 context, so
   the record keeps the total alone too, below DSD_MBE_AMB_ERR_FLAG: a replay then judges the block by the rule the
   live decode judged it by (issue #1127; a count behind the flag would be replayed as the errors of the first code
   word). Its last byte carries the marks of a hard-decision decode. */
static void
test_process_ysf_vd_type2_captures_each_block(void) {
    static dsd_opts opts;
    static dsd_state state;
    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_ysf_stream();
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    state.synctype = DSD_SYNC_YSF_POS;
    capture_dir_begin(&opts, "dsdneo_ysf_vd2_capture");
    g_mbe_fail_at = 3;

    append_vd_type2_frame(0);
    processYSF(&opts, &state);
    assert(g_mbe_call_count == 5);
    closeMbeOutFile(&opts, &state);

    char name[256];
    assert(capture_dir_count(name, sizeof name) == 1);
    unsigned char bytes[64];
    const size_t n = read_capture_file(name, bytes, sizeof bytes);
    assert(n == 4U + (5U * 8U));
    assert(memcmp(bytes, ".amb", 4) == 0);
    for (int block = 0; block < 5; block++) {
        const unsigned char* rec = &bytes[4 + (block * 8)];
        const unsigned total = block == 3 ? 0U : (unsigned)(4 + block);
        assert(rec[0] == (unsigned char)total);
        unsigned char want[7];
        DSD_MEMSET(want, 0, sizeof want);
        for (int i = 0; i < 48; i++) {
            want[i / 8] = (unsigned char)((want[i / 8] << 1) | (unsigned char)(g_mbe_ambe[block][i] & 1));
        }
        want[6] = (unsigned char)(((unsigned)g_mbe_ambe[block][48] & DSD_MBE_AMB_TAIL_BIT) | DSD_MBE_AMB_TAIL_MARKED);
        assert(memcmp(&rec[1], want, sizeof want) == 0);
    }
    capture_dir_end();
    dsd_state_ext_free_all(&state);
}

/* A FICH that failed lays the payload out from the last one that passed, which is this transmission's only once one of
   its own FICHs verified. Before that the layout is an earlier transmission's: a YSF sync word matched on noise after a
   V/D2 call played that call's layout as five frames of voice, and opened a call. Such a frame lays out, plays, captures
   and publishes nothing, and the hunt reads on through it; once a FICH verifies this transmission, its own frame
   included, the fallback frames play and are captured. */
static void
test_process_ysf_capture_waits_for_a_verified_fich(void) {
    static dsd_opts opts;
    static dsd_state state;
    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    state.synctype = DSD_SYNC_YSF_POS;

    /* An earlier transmission leaves V/D2 as the fallback layout; its carrier then dropped. */
    reset_ysf_stream();
    append_vd_type2_frame(0);
    processYSF(&opts, &state);
    state.ysf_fich_confirmed = 0;

    assert(dsd_call_state_end(&state, 0U, 0.0) == 1);

    capture_dir_begin(&opts, "dsdneo_ysf_fich_capture");
    reset_ysf_stream();
    append_vd_type2_frame(1);
    assert(processYSF(&opts, &state) == 0);
    assert(g_mbe_call_count == 0);
    assert(g_dibit_stream_pos == 100U);
    assert(capture_dir_count(NULL, 0) == 0);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(&state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE);

    reset_ysf_stream();
    append_vd_type2_frame(0);
    processYSF(&opts, &state);
    reset_ysf_stream();
    append_vd_type2_frame(1);
    processYSF(&opts, &state);
    closeMbeOutFile(&opts, &state);

    char name[256];
    assert(capture_dir_count(name, sizeof name) == 1);
    unsigned char bytes[128];
    assert(read_capture_file(name, bytes, sizeof bytes) == 4U + (10U * 8U));
    capture_dir_end();
    dsd_state_ext_free_all(&state);
}

/* A verified header or terminator bounds the transmission: the capture ends there. */
static void
test_process_ysf_header_and_terminator_end_the_capture(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];
    InitAllFecFunction();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    state.synctype = DSD_SYNC_YSF_POS;
    capture_dir_begin(&opts, "dsdneo_ysf_end_capture");
    encode_dch_payload_to_input("TERMDST001TERMSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("TERMDNL004TERMUPL003", 20U, dch1, 176U, 9U, 0);

    for (int header = 1; header >= 0; --header) {
        reset_ysf_stream();
        append_vd_type2_frame(0);
        processYSF(&opts, &state);
        assert(opts.mbe_out_f != NULL);

        reset_ysf_stream();
        if (header) {
            make_fich_bits_for_full_rate_data(fich_bits);
        } else {
            make_fich_bits_for_terminator(fich_bits);
        }
        encode_fich_input(fich_bits, 0, 0, fich_input);
        append_dibits_to_stream(fich_input, 100U);
        append_interleaved_full_rate_dch_blocks(dch0, dch1);
        processYSF(&opts, &state);
        assert(opts.mbe_out_f == NULL);
    }
    assert(capture_dir_count(NULL, 0) == 2);
    capture_dir_end();
    dsd_state_ext_free_all(&state);
}

/* Whether the frame just read armed the recording of the next frame's sync word (ysf_arm_next_sync_anchor()). */
static int
next_word_armed(dsd_state* state) {
    const dsd_symbol_anchor* anchor = DSD_STATE_EXT_GET_AS(dsd_symbol_anchor, state, DSD_STATE_EXT_DSP_SYMBOL_ANCHOR);
    return anchor != NULL && dsd_symbol_anchor_recording(anchor);
}

/* Issue #661: a voice block read across the carrier boundary is dropped with the rest of the frame, as V/D1 drops it,
   in V/D2 and in full rate alike. Issue #938: the cut frame arms no recording of a next word, which does not follow it
   (the hunt goes on inside the new carrier); a whole frame arms one. */
static void
test_process_ysf_voice_split_by_a_carrier_boundary_drops_the_rest(void) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    InitAllFecFunction();

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    reset_ysf_stream();
    append_vd_type2_frame(0);
    (void)processYSF(&opts, &state);
    assert(state.carrier_seq == 0U);
    assert(next_word_armed(&state));
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    reset_ysf_stream();
    append_vd_type2_frame(0);
    /* Inside the third block's VeCH. */
    g_boundary_at = 100U + (2U * 72U) + 20U + 10U;
    (void)processYSF(&opts, &state);
    g_boundary_at = SIZE_MAX;
    assert(state.carrier_seq == 1U);
    assert(g_mbe_call_count == 2);
    assert(!next_word_armed(&state));
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.floating_point = 1;
    prepare_gain_stage(&state);
    reset_ysf_stream();
    make_fich_bits_for_full_rate_voice(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    append_dibits_to_stream(fich_input, 100U);
    uint8_t zeros[72];
    DSD_MEMSET(zeros, 0, sizeof zeros);
    for (int slot = 0; slot < 5; slot++) {
        append_dibits_to_stream(zeros, sizeof zeros);
    }
    /* Inside the third voice slot. */
    g_boundary_at = 100U + (2U * 72U) + 30U;
    (void)processYSF(&opts, &state);
    g_boundary_at = SIZE_MAX;
    assert(state.carrier_seq == 1U);
    assert(g_process_mbe_call_count == 2);
    assert(!next_word_armed(&state));
    dsd_state_ext_free_all(&state);
}
#else
/* Built with the real vocoder (YSF_MBE_CAPTURE): the frames YSF hands the borrowed NXDN and P25 Phase 1 decoders are
   captured, V/D1 in AMBE records and full rate in IMBE records. Driven through processYSF(), which knows no dispatch,
   as on the revision before issue #661, where nothing of either was captured. */
/* A V/D1 frame whose five VCHs are clean AMBE 3600x2450 code words, each of its own parameters: a soft decode at full
   confidence corrects nothing and rejects none (issue #1123; random VCH bits are no code words, which the soft decoder
   rejects). */
static void
append_vd_type1_frame(void) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch[180];
    make_fich_bits_for_vd_type1(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, dch, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    for (size_t block = 0; block < 5U; block++) {
        char ambe_d[49];
        char ambe_fr[4][24];
        for (size_t k = 0; k < sizeof(ambe_d); k++) {
            ambe_d[k] = (char)(((block * 7U) + (k * 3U)) % 5U == 0U);
        }
        assert(mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr) == 0);
        uint8_t voice[DSD_AMBE_2450_DIBITS];
        for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
            const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
            voice[i] = (uint8_t)((ambe_fr[map->high_row][map->high_col] << 1) | ambe_fr[map->low_row][map->low_col]);
        }
        append_dibits_to_stream(&dch[block * 36U], 36U);
        append_dibits_to_stream(voice, sizeof(voice));
    }
}

static void
append_full_rate_voice_frame(void) {
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    make_fich_bits_for_full_rate_voice(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    append_dibits_to_stream(fich_input, 100U);
    uint8_t zeros[72];
    DSD_MEMSET(zeros, 0, sizeof zeros);
    for (int slot = 0; slot < 5; slot++) {
        append_dibits_to_stream(zeros, sizeof zeros);
    }
}

/* Zeroed options and state with the vocoder parameters the real processMbeFrame() synthesizes into, float audio. */
static void
begin_real_vocoder_test(dsd_opts* opts, dsd_state* state) {
    static mbe_parms cur, prev, prev_enhanced, cur2, prev2, prev_enhanced2;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    mbe_initMbeParms(&cur2, &prev2, &prev_enhanced2);
    state->cur_mp = &cur;
    state->prev_mp = &prev;
    state->prev_mp_enhanced = &prev_enhanced;
    state->cur_mp2 = &cur2;
    state->prev_mp2 = &prev2;
    state->prev_mp_enhanced2 = &prev_enhanced2;
    opts->floating_point = 1;
    prepare_gain_stage(state);
}

static void
test_process_ysf_borrowed_decoder_frames_are_captured(void) {
    static dsd_opts opts;
    static dsd_state state;
    InitAllFecFunction();

    for (int full_rate = 0; full_rate <= 1; full_rate++) {
        begin_real_vocoder_test(&opts, &state);
        state.synctype = DSD_SYNC_YSF_POS;
        capture_dir_begin(&opts, "dsdneo_ysf_borrowed_capture");
        reset_ysf_stream();
        if (full_rate) {
            append_full_rate_voice_frame();
        } else {
            append_vd_type1_frame();
        }
        processYSF(&opts, &state);
        closeMbeOutFile(&opts, &state);

        char name[256];
        assert(capture_dir_count(name, sizeof name) == 1);
        unsigned char bytes[128];
        const size_t n = read_capture_file(name, bytes, sizeof bytes);
        /* Full rate: IMBE records with their context byte (.imc, issue #1127). */
        const size_t record = full_rate ? 13U : 8U;
        assert(memcmp(bytes, full_rate ? ".imc" : ".amb", 4) == 0);
        assert(n > 4U && ((n - 4U) % record) == 0U);
        /* Five frames a YSF frame in both: V/D1 lost its fifth VCH before issue #660. */
        assert((n - 4U) / record == 5U);
        for (size_t i = 0; i < 5U; i++) {
            const unsigned char* rec = &bytes[4U + (i * record)];
            if (full_rate) {
                /* A soft-decision decode (issue #1123) with its C0 and C4 context, and no ProVoice frame. */
                assert((rec[12] & (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | DSD_MBE_IMC_PROVOICE))
                       == (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT));
            } else {
                /* A soft-decision decode (issue #1123) with its C0 count, which the decoder did not reject. */
                assert((rec[0] & DSD_MBE_AMB_ERR_FLAG) != 0U);
                assert((rec[7] & ~DSD_MBE_AMB_TAIL_BIT) == (DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT));
            }
        }
        if (!full_rate) {
            assert(g_mbe_call_count == 5);
        }
        capture_dir_end();
        dsd_state_ext_free_all(&state);
    }
}

enum { VD2_TRACE_BLOCKS = 40 };

/* What mbelib-neo made of each V/D2 block, as it reaches the voice chain. */
typedef struct {
    int frames;
    float samples[VD2_TRACE_BLOCKS][160];
    int media[VD2_TRACE_BLOCKS];
} vd2_voice_trace;

enum { VD2_TRACE_SEED = 0x1122 };

static void
vd2_voice_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    vd2_voice_trace* trace = (vd2_voice_trace*)ctx;
    (void)slot;
    assert(trace->frames < VD2_TRACE_BLOCKS);
    DSD_MEMCPY(trace->samples[trace->frames], frame, sizeof(trace->samples[0]));
    trace->media[trace->frames] = info != NULL ? (int)info->media : -1;
    trace->frames++;
    mbe_setThreadRngSeed((uint32_t)(VD2_TRACE_SEED + trace->frames));
}

/* A decoder whose voice chain passes frames through to @p trace, and a vocoder that last played a frame of @p past_errors errors (0: none played). */
static void
begin_vd2_voice_trace(dsd_opts* opts, dsd_state* state, vd2_voice_trace* trace, int past_errors) {
    begin_real_vocoder_test(opts, state);
    opts->audio_gain = -1.0F;
    opts->audio_gainR = -1.0F;
    opts->use_hpf_d = 0;
    /* The past frame is muted too, and its noise stays in the vocoder's output filter. */
    mbe_setThreadRngSeed((uint32_t)VD2_TRACE_SEED);
    if (past_errors > 0) {
        static const char k_past[49] = {0};
        mbe_process_result past;
        mbe_initProcessResult(&past);
        past.total_errors = past_errors;
        past.protected_errors = past_errors;
        past.flags = MBE_PROCESS_FLAG_C0_VALID;
        assert(__real_mbe_processAmbe2450Dataf(state->audio_out_temp_buf, &past, k_past, state->cur_mp, state->prev_mp,
                                               state->prev_mp_enhanced)
               >= 0);
        assert((past.flags & MBE_PROCESS_FLAG_MUTE) != 0U);
    }
    DSD_MEMSET(trace, 0, sizeof(*trace));
    dsd_voice_chain_set_observer_for_test(vd2_voice_observe, trace);
}

/* VD2_TRACE_BLOCKS blocks of voice through processYSF(), each with one wrong copy in @p triplets triplets and an added
   bit of @p filler; with @p capture they are saved there (capture_dir_begin()). */
static void
decode_vd2_voice(vd2_voice_trace* trace, size_t triplets, uint8_t filler, int past_errors, const char* capture) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    begin_vd2_voice_trace(opts, state, trace, past_errors);
    state->synctype = DSD_SYNC_YSF_POS;
    if (capture != NULL) {
        capture_dir_begin(opts, capture);
    }
    g_mbe_real = 1;
    for (size_t frame = 0; frame < (size_t)VD2_TRACE_BLOCKS / 5U; frame++) {
        uint8_t fich_bits[48];
        uint8_t fich_input[100];
        uint8_t dch2[100];
        reset_ysf_stream();
        make_fich_bits_for_vd_type2(fich_bits);
        encode_fich_input(fich_bits, 0, 0, fich_input);
        encode_dch_payload_to_input("VD2SRC4444", 10U, dch2, 96U, 5U, 0);
        append_dibits_to_stream(fich_input, 100U);
        for (size_t block = 0; block < 5U; block++) {
            char ambe_d[49];
            uint8_t vech[104];
            for (size_t i = 0; i < 49U; i++) {
                ambe_d[i] = (char)(((i * 7U) + frame + block) % 3U == 1U);
            }
            ambe_d[0] = 0; /* a voice frame's pitch, never a tone's or an erasure's */
            build_type2_vech(ambe_d, vech);
            damage_type2_triplets(vech, triplets);
            vech[103] = filler;
            append_dibits_to_stream(&dch2[block * 20U], 20U);
            append_type2_vech_bits(vech);
        }
        processYSF(opts, state);
        assert(state->errs2 == (int)triplets);
    }
    g_mbe_real = 0;
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    closeMbeOutFile(opts, state);
    dsd_state_ext_free_all(state);
    assert(trace->frames == VD2_TRACE_BLOCKS);
    free(state);
    free(opts);
}

/* The same synthesis from the same inputs: the frame's bytes are compared, not values within a tolerance. */
static int
same_vd2_samples(const void* a, const void* b) {
    return memcmp(a, b, 160U * sizeof(float)) == 0;
}

static void
assert_same_vd2_voice(const vd2_voice_trace* got, const vd2_voice_trace* want) {
    assert(got->frames == want->frames);
    for (int i = 0; i < want->frames; i++) {
        assert(got->media[i] == want->media[i]);
        assert(same_vd2_samples(got->samples[i], want->samples[i]));
    }
}

/* The capture @p name of the capture folder played back as -r plays it, from a fresh speech decoder. */
static void
replay_vd2_voice(const char* name, vd2_voice_trace* trace) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    char path[DSD_TEST_PATH_MAX * 2];
    char program[] = "dsd-neo";
    char* argv[] = {program, path};
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", g_capture_dir, dsd_test_path_sep(), name);
    begin_vd2_voice_trace(opts, state, trace, 0);
    state->optind = 1;
    g_mbe_real = 1;
    playMbeFiles(opts, state, 2, argv);
    g_mbe_real = 0;
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #1122: errors the votes corrected, and an added bit received as 1, change nothing the vocoder plays: a block
   damaged in any number of triplets sounds as the clean one, live and played back from its capture (-r). The added bit
   used to count as an error of the voice, which nudged the vocoder's error rate: just below the rate at which it
   mutes, a repaired frame was dropped for it. */
static void
test_process_ysf_vd_type2_votes_leave_the_voice_as_sent(void) {
    static vd2_voice_trace clean;
    static vd2_voice_trace damaged;
    static vd2_voice_trace replayed;
    static const size_t k_triplets[2] = {9U, 27U};
    /* After a frame of 94 errors the vocoder's error rate is 0.1000. A frame without errors takes it to 0.0950 and
       plays; one of a single error to 0.0961, over the 0.096 at which it mutes. */
    static const int k_past_errors[2] = {94, 0};
    InitAllFecFunction();

    for (size_t r = 0; r < 2U; r++) {
        decode_vd2_voice(&clean, 0U, 0U, k_past_errors[r], NULL);
        for (int i = 0; i < clean.frames; i++) {
            assert(clean.media[i] == (int)DSD_VOICE_MEDIA_SPEECH);
        }
        for (size_t t = 0; t < 2U; t++) {
            decode_vd2_voice(&damaged, k_triplets[t], 1U, k_past_errors[r], "dsdneo_ysf_vd2_votes");
            assert_same_vd2_voice(&damaged, &clean);

            char name[256];
            assert(capture_dir_count(name, sizeof name) == 1);
            static unsigned char bytes[8 + (VD2_TRACE_BLOCKS * 8)];
            assert(read_capture_file(name, bytes, sizeof bytes) == 4U + ((size_t)VD2_TRACE_BLOCKS * 8U));
            for (size_t i = 0; i < (size_t)VD2_TRACE_BLOCKS; i++) {
                const unsigned char* rec = &bytes[4U + (i * 8U)];
                assert(rec[0] == 0U);
                assert((rec[7] & ~DSD_MBE_AMB_TAIL_BIT) == DSD_MBE_AMB_TAIL_MARKED);
            }

            /* A file replays from a fresh speech decoder (dsd_mbe_file_end_replayed_call()). */
            if (k_past_errors[r] == 0) {
                replay_vd2_voice(name, &replayed);
                assert_same_vd2_voice(&replayed, &damaged);
            }
            capture_dir_end();
        }
    }
}

/* Under processFrame()'s dispatch context the borrowed frames belong to YSF: one capture owner, rotated on the format
   change from V/D1 to full rate, and nothing before a FICH has verified the transmission. */
static void
test_process_ysf_borrowed_frames_belong_to_ysf(void) {
    static dsd_opts opts;
    static dsd_state state;
    InitAllFecFunction();
    begin_real_vocoder_test(&opts, &state);
    capture_dir_begin(&opts, "dsdneo_ysf_owner_capture");
    state.synctype = DSD_SYNC_YSF_POS;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = DSD_SYNC_YSF_POS;
    state.frame_dispatch_carrier_seq = state.carrier_seq;

    reset_ysf_stream();
    append_vd_type1_frame();
    processYSF(&opts, &state);
    assert(opts.mbe_out_f != NULL);
    assert(opts.mbe_out_owner == dsd_mbe_out_owner_of(DSD_SYNC_YSF_NEG));
    assert(opts.mbe_out_format == DSD_MBE_OUT_FORMAT_AMBE);
    /* The verified FICH admits the frame's every VCH to the YSF capture (issue #660). */
    (void)fflush(opts.mbe_out_f);
    char vd1_name[256];
    assert(capture_dir_count(vd1_name, sizeof vd1_name) == 1);
    unsigned char vd1_bytes[128];
    assert(read_capture_file(vd1_name, vd1_bytes, sizeof vd1_bytes) == 4U + (5U * 8U));

    reset_ysf_stream();
    append_full_rate_voice_frame();
    processYSF(&opts, &state);
    assert(opts.mbe_out_owner == dsd_mbe_out_owner_of(DSD_SYNC_YSF_NEG));
    assert(opts.mbe_out_format == DSD_MBE_OUT_FORMAT_IMBE);
    closeMbeOutFile(&opts, &state);
    assert(capture_dir_count(NULL, 0) == 2);
    capture_dir_end();
    dsd_state_ext_free_all(&state);
}

/* A P25 Phase 1 call's teardown frame in IMBE 7200x4400 rows (test_core_mbe_transform_context.c): the FEC yields
   FC000... with ten corrections, which a clear P25 call mutes as its tail. */
static const uint32_t k_full_rate_tail_shaped_rows[8] = {
    0x0A313EU, 0x20C3CFU, 0x44347CU, 0x1FA29DU, 0x235500U, 0x208200U, 0x3C2200U, 0x000000U,
};

/* The 72 dibits of full-rate voice slot that carry IMBE frame @p rows: the full-rate layout run backwards. Bit j of the
   de-interleaved order fills row cells 23, 23, 23, 23, 15, 15, 15, 7 long, each from its top column, and comes from
   raw bit 12 * (c / 2) + r (even c) or 12 * (c / 2) + 6 + (r ^ 1) (odd c) of the 6x24 table at row j / 24, column
   j % 24. */
static void
full_rate_slot_dibits(const uint32_t rows[8], uint8_t dibits[72]) {
    static const int k_lengths[8] = {23, 23, 23, 23, 15, 15, 15, 7};
    uint8_t raw[144];
    int j = 0;
    for (int row = 0; row < 8; row++) {
        for (int col = k_lengths[row] - 1; col >= 0; col--) {
            const int r = j / 24;
            const int c = j % 24;
            const int p = (c % 2 == 0) ? (12 * (c / 2)) + r : (12 * (c / 2)) + 6 + (r ^ 1);
            raw[p] = (uint8_t)((rows[row] >> (22 - col)) & 1U);
            j++;
        }
    }
    for (int d = 0; d < 72; d++) {
        dibits[d] = (uint8_t)((raw[(size_t)d * 2] << 1) | raw[((size_t)d * 2) + 1]);
    }
}

/* Issue #1123 (B4): YSF full rate borrows the P25 Phase 1 decoder, not P25's rules. A full-rate frame of five slots
   shaped like a P25 call's tail (FC000..., ten corrections), under the dispatch of a verified FICH with the P25 crypto
   state clear, is YSF voice: each slot reaches synthesis and the YSF capture, an .imc record of a soft decode with its
   ten corrections and context, and no P25 Phase 1 counter or error history entry moves. */
static void
test_process_ysf_full_rate_tail_shaped_frames_are_ysf_voice(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    InitAllFecFunction();
    begin_real_vocoder_test(opts, state);
    capture_dir_begin(opts, "dsdneo_ysf_full_rate_tail");
    state->synctype = DSD_SYNC_YSF_POS;
    state->frame_dispatch_active = 1;
    state->frame_dispatch_synctype = DSD_SYNC_YSF_POS;
    state->frame_dispatch_carrier_seq = state->carrier_seq;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25_p1_accepted_frames = 7U;
    state->p25_p1_accepted_corrections = 11U;
    state->p25_p1_clean_frames = 1U;
    state->p25_p1_corrected_frames = 2U;
    state->p25_p1_concealed_frames = 4U;
    state->p25_p1_suppressed_tail_frames = 3U;
    state->p25_p1_excluded_tail_corrections = 5U;
    state->p25_p1_voice_err_hist_len = 4;

    reset_ysf_stream();
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    make_fich_bits_for_full_rate_voice(fich_bits);
    encode_fich_input(fich_bits, 0, 0, fich_input);
    append_dibits_to_stream(fich_input, 100U);
    uint8_t slot_dibits[72];
    full_rate_slot_dibits(k_full_rate_tail_shaped_rows, slot_dibits);
    for (int slot = 0; slot < 5; slot++) {
        append_dibits_to_stream(slot_dibits, sizeof slot_dibits);
    }
    processYSF(opts, state);
    closeMbeOutFile(opts, state);
    assert(g_dibit_stream_pos == g_dibit_stream_len);

    char name[256];
    assert(capture_dir_count(name, sizeof name) == 1);
    unsigned char bytes[128];
    const size_t n = read_capture_file(name, bytes, sizeof bytes);
    assert(n == 4U + (5U * 13U));
    assert(memcmp(bytes, ".imc", 4) == 0);
    for (size_t i = 0; i < 5U; i++) {
        const unsigned char* rec = &bytes[4U + (i * 13U)];
        assert(rec[0] == 10U);
        assert(rec[1] == 0xFCU);
        assert((rec[12] & (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | DSD_MBE_IMC_PROVOICE))
               == (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT));
    }
    assert(state->p25_p1_accepted_frames == 7U);
    assert(state->p25_p1_accepted_corrections == 11U);
    assert(state->p25_p1_clean_frames == 1U);
    assert(state->p25_p1_corrected_frames == 2U);
    assert(state->p25_p1_concealed_frames == 4U);
    assert(state->p25_p1_suppressed_tail_frames == 3U);
    assert(state->p25_p1_excluded_tail_corrections == 5U);
    /* The YSF call's start clears the window (call_state_reset_voice_errors()); no frame wrote to it after. */
    uint8_t hist_cleared[sizeof(state->p25_p1_voice_err_hist)];
    DSD_MEMSET(hist_cleared, 0, sizeof(hist_cleared));
    assert(state->p25_p1_voice_err_hist_len == 4);
    assert(state->p25_p1_voice_err_hist_count == 0);
    assert(state->p25_p1_voice_err_hist_pos == 0);
    assert(state->p25_p1_voice_err_hist_sum == 0U);
    assert(memcmp(state->p25_p1_voice_err_hist, hist_cleared, sizeof(hist_cleared)) == 0);
    capture_dir_end();
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #660: a V/D1 frame is 100 ms of voice, so its five VCHs write five 160-sample blocks to the per-call WAV (-P)
   through the vocoder; before, the fifth was never synthesized and each frame recorded 80 ms. mbelib's synthesis is
   still the stub here, so this pins the frame count reaching the recording, not the speech. */
static void
test_process_ysf_vd_type1_records_five_frames_to_call_wav(void) {
    static dsd_opts opts;
    static dsd_state state;
    InitAllFecFunction();
    begin_real_vocoder_test(&opts, &state);
    opts.dmr_stereo_wav = 1;
    state.synctype = DSD_SYNC_YSF_POS;

    char wav_path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(wav_path, sizeof wav_path, "dsdneo_ysf_vd1_wav");
    assert(fd >= 0);
    (void)dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 8000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
    assert(opts.wav_out_f != NULL);

    reset_ysf_stream();
    append_vd_type1_frame();
    processYSF(&opts, &state);
    assert(g_dibit_stream_pos == g_dibit_stream_len);
    assert(g_mbe_call_count == 5);

    sf_close(opts.wav_out_f);
    opts.wav_out_f = NULL;
    DSD_MEMSET(&info, 0, sizeof(info));
    SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
    assert(written != NULL);
    sf_close(written);
    assert(info.frames == (sf_count_t)5 * 160);
    (void)remove(wav_path);
    dsd_state_ext_free_all(&state);
}

/* --- Speech of one transmission after another's --- */

enum { VOICE_VD1, VOICE_VD2, VOICE_FULL_RATE, VOICE_MODES };

enum { NEXT_VOICE_FRAMES = 8, NEXT_VOICE_BLOCKS = NEXT_VOICE_FRAMES * 5 };

/* The voice of a transmission's first frames as it reaches the voice chain; counting starts at @p armed. */
typedef struct {
    int armed;
    int frames;
    float samples[NEXT_VOICE_BLOCKS][160];
    int media[NEXT_VOICE_BLOCKS];
} next_voice_trace;

static void
next_voice_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    next_voice_trace* trace = (next_voice_trace*)ctx;
    (void)slot;
    if (!trace->armed) {
        return;
    }
    assert(trace->frames < NEXT_VOICE_BLOCKS);
    DSD_MEMCPY(trace->samples[trace->frames], frame, sizeof(trace->samples[0]));
    trace->media[trace->frames] = info != NULL ? (int)info->media : -1;
    trace->frames++;
    mbe_setThreadRngSeed((uint32_t)(VD2_TRACE_SEED + trace->frames));
}

/* Voice parameters of real calls: the half rate's are those of tests/fixtures/iq/ysf.iq, the full rate's those of the
   transmission in SDRTrunk's YSFTestVectors.java (GPL-3.0-or-later, Copyright (C) 2014-2026 Dennis Sheirer), as in
   test_core_sdrtrunk_provoice_ysf.c. */
static const uint8_t k_half_rate_voice[][7] = {
    {0xA0, 0x87, 0x5D, 0x7E, 0xCB, 0x57, 0x00}, {0xB0, 0x99, 0x2D, 0x7F, 0xA0, 0x78, 0x00},
    {0xB0, 0x81, 0x1C, 0x7E, 0x22, 0x73, 0x80}, {0xB1, 0x40, 0x98, 0x31, 0xEB, 0xD7, 0x00},
    {0x90, 0x95, 0x7D, 0x7E, 0xAC, 0x19, 0x80}, {0x90, 0x8B, 0x5D, 0x7D, 0xA4, 0x50, 0x80},
};
static const uint8_t k_full_rate_voice[][11] = {
    {0x18, 0x3E, 0x92, 0x32, 0x1E, 0x40, 0x00, 0x24, 0x0B, 0x00, 0x52},
    {0xA0, 0x46, 0x5A, 0x51, 0x2A, 0x72, 0x00, 0x02, 0x55, 0x5A, 0xD1},
    {0x18, 0x60, 0x3F, 0x5F, 0x7D, 0xCC, 0x04, 0x1F, 0xB2, 0xFE, 0x6A},
    {0x18, 0x70, 0x0F, 0x1F, 0x7B, 0xDC, 0x04, 0x84, 0x3E, 0xEA, 0x4B},
    {0x18, 0x51, 0x5D, 0xAD, 0x9F, 0x38, 0x04, 0x2E, 0x5A, 0x01, 0x9A},
    {0x18, 0x51, 0x5D, 0xCD, 0xB8, 0x04, 0xC5, 0xC3, 0x95, 0xF6, 0x03},
    {0x18, 0x51, 0xDC, 0x8C, 0xFF, 0x1C, 0x05, 0x55, 0x98, 0x2E, 0x02},
};

static void
unpack_voice(const uint8_t* bytes, size_t bits, char* out) {
    for (size_t i = 0; i < bits; i++) {
        out[i] = (char)((bytes[i / 8U] >> (7U - (i % 8U))) & 1U);
    }
}

/* Voice block @p n in the channel code of mode @p mode. A @p damaged one has the errors of a weak signal, which the code
   corrects and counts: after some of them the speech decoder mutes. Full rate: three in each Golay word and one in each
   Hamming word. V/D type 1: three in the first Golay word and five in the second. V/D type 2, whose votes repair them
   and count for nothing in the speech decoder: nine triplets. */
static void
append_voice_block(int mode, size_t n, int damaged) {
    if (mode == VOICE_FULL_RATE) {
        char imbe_d[88];
        char imbe_fr[8][23];
        uint32_t rows[8] = {0};
        uint8_t dibits[72];
        unpack_voice(k_full_rate_voice[n % (sizeof k_full_rate_voice / sizeof k_full_rate_voice[0])], 88U, imbe_d);
        assert(mbe_encodeImbe7200x4400Frame(imbe_d, imbe_fr) == 0);
        for (int e = 0; damaged && e < 15; e++) {
            imbe_fr[e < 12 ? e % 4 : e - 8][11 + (e / 4)] ^= 1; /* data bits: parity bits put right are not counted */
        }
        for (int row = 0; row < 8; row++) {
            const int len = row < 4 ? 23 : (row < 7 ? 15 : 7);
            for (int col = 0; col < len; col++) {
                rows[row] |= (uint32_t)(imbe_fr[row][col] & 1) << (22 - col);
            }
        }
        full_rate_slot_dibits(rows, dibits);
        append_dibits_to_stream(dibits, sizeof(dibits));
        return;
    }
    char ambe_d[49];
    unpack_voice(k_half_rate_voice[n % (sizeof k_half_rate_voice / sizeof k_half_rate_voice[0])], 49U, ambe_d);
    if (mode == VOICE_VD2) {
        uint8_t vech[104];
        build_type2_vech(ambe_d, vech);
        damage_type2_triplets(vech, damaged ? 9U : 0U);
        append_type2_vech_bits(vech);
        return;
    }
    char ambe_fr[4][24];
    uint8_t voice[DSD_AMBE_2450_DIBITS];
    assert(mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr) == 0);
    for (int e = 0; damaged && e < 8; e++) {
        ambe_fr[e < 3 ? 0 : 1][4 + (2 * e)] ^= 1;
    }
    for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        voice[i] = (uint8_t)((ambe_fr[map->high_row][map->high_col] << 1) | ambe_fr[map->low_row][map->low_col]);
    }
    append_dibits_to_stream(voice, sizeof(voice));
}

/* What each of a mode's voice frames opens with, encoded once: the CRCs are searched for (append_ysf_crc()). */
typedef struct {
    int ready;
    uint8_t fich[100];
    uint8_t dch[180];
} voice_frame_code;

static const voice_frame_code*
voice_frame_code_of(int mode) {
    static voice_frame_code codes[VOICE_MODES];
    static const uint8_t k_dt[VOICE_MODES] = {0U, 2U, 3U};
    voice_frame_code* code = &codes[mode];
    if (!code->ready) {
        uint8_t fich_bits[48];
        make_ysf_fich(fich_bits, 1U, 0U, 4U, 6U, k_dt[mode]);
        encode_fich_input(fich_bits, 0, 0, code->fich);
        if (mode == VOICE_VD2) {
            encode_dch_payload_to_input("VD2SRC4444", 10U, code->dch, 96U, 5U, 0);
        } else if (mode == VOICE_VD1) {
            encode_dch_payload_to_input("VD1DST0001VD1SRC0002", 20U, code->dch, 176U, 9U, 0);
        }
        code->ready = 1;
    }
    return code;
}

/* @p count voice frames of a transmission in mode @p mode, each block @p damaged or clean. */
static void
play_voice_frames(const ysf_call_rig* rig, int mode, int count, int damaged) {
    const voice_frame_code* code = voice_frame_code_of(mode);
    const size_t dch_width = mode == VOICE_FULL_RATE ? 0U : (mode == VOICE_VD2 ? 20U : 36U);
    for (int i = 0; i < count; i++) {
        reset_ysf_stream();
        append_dibits_to_stream(code->fich, sizeof(code->fich));
        for (size_t block = 0; block < 5U; block++) {
            append_dibits_to_stream(&code->dch[block * dch_width], dch_width);
            append_voice_block(mode, ((size_t)i * 5U) + block, damaged);
        }
        prepare_gain_stage(rig->state); /* the output played, as between frames of a live decode */
        processYSF(rig->opts, rig->state);
        assert(g_dibit_stream_pos == g_dibit_stream_len);
    }
}

static void
play_bound_frame(const ysf_call_rig* rig, uint8_t fi) {
    static uint8_t codes[3][sizeof(g_dibit_stream)];
    static size_t lengths[3];
    reset_ysf_stream();
    if (lengths[fi] == 0U) {
        append_ysf_bound_frame(fi, 0U, "ALL       CALLER0001", "                    ");
        lengths[fi] = g_dibit_stream_len;
        DSD_MEMCPY(codes[fi], g_dibit_stream, g_dibit_stream_len);
        reset_ysf_stream();
    }
    append_dibits_to_stream(codes[fi], lengths[fi]);
    prepare_gain_stage(rig->state);
    processYSF(rig->opts, rig->state);
    assert(g_dibit_stream_pos == g_dibit_stream_len);
}

/* What is received between two transmissions. */
enum { BOUND_NONE = 0, BOUND_TERMINATOR = 1, BOUND_HEADER = 2 };

typedef struct {
    const char* label;
    int first;         /* the mode of the transmission before */
    int first_damaged; /* and whether its blocks are damaged */
    int bounds;
    int next;         /* the mode of the one listened to */
    int lead_damaged; /* and whether its first frame is damaged */
    int same;         /* it sounds as on a fresh decoder */
} next_voice_case;

/* The voice of @p c's second transmission, with @p first_frames voice frames of the first before it (0: on a fresh
   decoder). */
static void
trace_next_transmission(next_voice_trace* trace, const next_voice_case* c, int first_frames) {
    ysf_call_rig rig;
    ysf_call_rig_open(&rig);
    begin_real_vocoder_test(rig.opts, rig.state);
    rig.state->event_history_s = rig.history;
    rig.opts->audio_gain = -1.0F;
    rig.opts->audio_gainR = -1.0F;
    rig.opts->use_hpf_d = 0;
    rig.state->synctype = DSD_SYNC_YSF_POS;
    DSD_MEMSET(trace, 0, sizeof(*trace));
    dsd_voice_chain_set_observer_for_test(next_voice_observe, trace);
    g_mbe_real = 1;
    mbe_setThreadRngSeed((uint32_t)VD2_TRACE_SEED);
    if (first_frames > 0) {
        play_bound_frame(&rig, 0U);
        play_voice_frames(&rig, c->first, first_frames, c->first_damaged);
        if ((c->bounds & BOUND_TERMINATOR) != 0) {
            play_bound_frame(&rig, 2U);
        }
    }
    if (first_frames == 0 || (c->bounds & BOUND_HEADER) != 0) {
        play_bound_frame(&rig, 0U);
    }
    trace->armed = 1;
    mbe_setThreadRngSeed((uint32_t)VD2_TRACE_SEED);
    play_voice_frames(&rig, c->next, 1, c->lead_damaged);
    play_voice_frames(&rig, c->next, NEXT_VOICE_FRAMES - 1, 0);
    g_mbe_real = 0;
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    assert(trace->frames == NEXT_VOICE_BLOCKS);
    ysf_call_rig_close(&rig);
}

static int
same_next_voice(const next_voice_trace* a, const next_voice_trace* b) {
    for (int i = 0; i < NEXT_VOICE_BLOCKS; i++) {
        if (a->media[i] != b->media[i] || !same_vd2_samples(a->samples[i], b->samples[i])) {
            return 0;
        }
    }
    return 1;
}

/* A transmission sounds as it does on a fresh speech decoder, whatever was heard before it: a verified terminator or
   header between the two is enough, and where all were lost, so is the other rate. Before, the errors of a weak
   transmission muted the start of the one behind it (200 ms of full rate), and a damaged first frame was filled with the
   last caller's speech. Within a transmission frames still follow on each other, V/D type 1 and 2 alike. */
static void
test_process_ysf_transmission_starts_a_fresh_speech_decoder(void) {
    static const next_voice_case k_cases[] = {
        {"full rate behind weak V/D1, bounds lost", VOICE_VD1, 1, BOUND_NONE, VOICE_FULL_RATE, 0, 1},
        {"full rate behind weak V/D1, header", VOICE_VD1, 1, BOUND_HEADER, VOICE_FULL_RATE, 0, 1},
        {"full rate behind clean V/D2, bounds lost", VOICE_VD2, 0, BOUND_NONE, VOICE_FULL_RATE, 0, 1},
        {"damaged full rate behind clean V/D2, header", VOICE_VD2, 0, BOUND_HEADER, VOICE_FULL_RATE, 1, 1},
        {"V/D2 behind weak full rate, bounds lost", VOICE_FULL_RATE, 1, BOUND_NONE, VOICE_VD2, 0, 1},
        {"V/D1 behind weak V/D1, terminator", VOICE_VD1, 1, BOUND_TERMINATOR, VOICE_VD1, 0, 1},
        {"V/D1 behind weak V/D1, header", VOICE_VD1, 1, BOUND_HEADER, VOICE_VD1, 0, 1},
        {"V/D2 behind weak V/D1, header", VOICE_VD1, 1, BOUND_HEADER, VOICE_VD2, 0, 1},
        {"V/D2 behind clean V/D2, both", VOICE_VD2, 0, BOUND_TERMINATOR | BOUND_HEADER, VOICE_VD2, 0, 1},
        {"full rate behind weak full rate, terminator", VOICE_FULL_RATE, 1, BOUND_TERMINATOR, VOICE_FULL_RATE, 0, 1},
        {"full rate behind weak full rate, header", VOICE_FULL_RATE, 1, BOUND_HEADER, VOICE_FULL_RATE, 0, 1},
        {"damaged full rate behind clean, header", VOICE_FULL_RATE, 0, BOUND_HEADER, VOICE_FULL_RATE, 1, 1},
        /* One transmission as far as the decoder can tell. */
        {"V/D1 after damaged V/D1", VOICE_VD1, 1, BOUND_NONE, VOICE_VD1, 0, 0},
        {"V/D2 after clean V/D1", VOICE_VD1, 0, BOUND_NONE, VOICE_VD2, 0, 0},
        {"full rate after damaged full rate", VOICE_FULL_RATE, 1, BOUND_NONE, VOICE_FULL_RATE, 0, 0},
    };
    static next_voice_trace alone;
    static next_voice_trace behind;
    int failed = 0;
    InitAllFecFunction();
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        const next_voice_case* c = &k_cases[i];
        trace_next_transmission(&alone, c, 0);
        trace_next_transmission(&behind, c, 20);
        for (int n = 5; n < NEXT_VOICE_BLOCKS; n++) {
            assert(alone.media[n] == (int)DSD_VOICE_MEDIA_SPEECH);
        }
        if (same_next_voice(&behind, &alone) != c->same) {
            DSD_FPRINTF(stderr, "%s: %s\n", c->label, c->same ? "not as on a fresh decoder" : "decoder restarted");
            failed++;
        }
        /* The damage is enough to mute what follows it on the same decoder. */
        if (!c->same && c->first_damaged && behind.media[0] != (int)DSD_VOICE_MEDIA_CONCEALED) {
            DSD_FPRINTF(stderr, "%s: not muted\n", c->label);
            failed++;
        }
    }
    assert(failed == 0);
}
#endif

/* One full-rate data or V/D type 1 frame with FICH fields @p fi, @p dt and @p cm (its CRC broken when @p bad_fich),
   decoded on a row of scan class @p row (INHERIT: none entered): the PROVEN notes a quiet check heard, the -Y content
   it moved (@p content_moved), and the trunk scan reports it made (g_test_scan_activity). */
static int
ysf_scan_frame(uint32_t fi, uint32_t dt, uint32_t cm, int bad_fich, dsd_scan_mode row, uint32_t* content_moved) {
    static dsd_opts opts;
    static dsd_state state;
    uint8_t fich_bits[48];
    uint8_t fich_input[100];
    uint8_t dch0[180];
    uint8_t dch1[180];
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    g_dibit_stream_len = 0;
    g_dibit_stream_pos = 0;
    g_process_mbe_call_count = 0;
    if (row != DSD_SCAN_MODE_INHERIT) {
        assert(dsd_scan_mode_enter(&opts, &state, row) == 0);
    }
    opts.scan_skip_silent = 1;
    state.synctype = DSD_SYNC_YSF_POS;
    make_fich_bits_for_full_rate_data(fich_bits);
    set_bits_msb(fich_bits, 0U, 2U, fi);
    set_bits_msb(fich_bits, 4U, 2U, cm);
    set_bits_msb(fich_bits, 22U, 2U, dt);
    /* Some words this fixture's FICH encoder does not round-trip (its convolutional tail): the squelch code, which no
       case reads, is stepped until the word decodes. */
    for (uint32_t sc = 0U; sc < 128U; sc++) {
        set_bits_msb(fich_bits, 25U, 7U, sc);
        append_ysf_crc(fich_bits);
        encode_fich_input(fich_bits, 0, 0, fich_input);
        uint8_t probe[32];
        if (ysf_conv_fich(fich_input, probe, NULL) == 0) {
            break;
        }
    }
    encode_fich_input(fich_bits, bad_fich, 0, fich_input);
    encode_dch_payload_to_input("SCANDST001SCANSRC002", 20U, dch0, 176U, 9U, 0);
    encode_dch_payload_to_input("SCANUPL003SCANDNL004", 20U, dch1, 176U, 9U, 0);
    append_dibits_to_stream(fich_input, 100U);
    if (fi == 1U && dt == 0U) {
        append_vd_type1_blocks(dch0, 3U);
    } else {
        append_interleaved_full_rate_dch_blocks(dch0, dch1);
    }
    dsd_frame_sync_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.content_evidence = record_quiet_note;
    dsd_frame_sync_hooks_set(&hooks);
    dsd_test_scan_activity_install();
    g_quiet_proven = 0;
    const uint32_t content = state.scan_y_content_seq;
    (void)processYSF(&opts, &state);
    *content_moved = state.scan_y_content_seq - content;
    dsd_frame_sync_hooks_set(NULL);
    dsd_trunk_scan_hooks_set(NULL);
    dsd_state_ext_free_all(&state);
    return g_quiet_proven;
}

/* Issue #890: a FICH whose CRC passed reports its frame to trunk scan's policy table when it is a header (FI 0) or a
   communication frame (FI 1): DT 1 a data call, CM 3 an individual one, CM 1 (radio ID) and CM 2 of unknown party,
   never encrypted. A terminator (FI 2), a test frame (FI 3) and a failed FICH report nothing. */
static void
test_process_ysf_reports_checked_calls_to_trunk_scan(void) {
    InitAllFecFunction();
    uint32_t moved = 0U;
    (void)ysf_scan_frame(0U, 1U, 3U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 1 && DSD_SYNC_IS_YSF(g_test_scan_activity.protocol));
    assert(g_test_scan_activity.slot == -1);
    const dsd_trunk_scan_activity_identity* id = &g_test_scan_activity.last;
    assert(id->known
           == (DSD_SCAN_ACTIVITY_KNOWN_DATA | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED | DSD_SCAN_ACTIVITY_KNOWN_PARTY));
    assert(id->data_call == 1U && id->is_private == 1U && id->encrypted == 0U);
    (void)ysf_scan_frame(1U, 0U, 0U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 1 && g_test_scan_activity.last.data_call == 0U
           && g_test_scan_activity.last.is_private == 0U);
    (void)ysf_scan_frame(0U, 1U, 2U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 1 && (g_test_scan_activity.last.known & DSD_SCAN_ACTIVITY_KNOWN_PARTY) == 0U);
    /* Radio ID mode (CM 1) addresses a destination radio ID: neither a group nor an individual call. */
    (void)ysf_scan_frame(0U, 1U, 1U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 1 && (g_test_scan_activity.last.known & DSD_SCAN_ACTIVITY_KNOWN_PARTY) == 0U);
    (void)ysf_scan_frame(2U, 1U, 0U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 0);
    (void)ysf_scan_frame(3U, 1U, 0U, 0, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 0);
    (void)ysf_scan_frame(0U, 1U, 0U, 1, DSD_SCAN_MODE_INHERIT, &moved);
    assert(g_test_scan_activity.count == 0);
}

/* Issue #890 F3: a test frame (FI 3) is channel activity to an untyped row, its FICH and each DCH PROVEN, but to a
   row of the ysf class it proves the profile only: no PROVEN note and no -Y content. A header on that row is content as
   ever. */
static void
test_process_ysf_test_frame_is_no_traffic_for_a_typed_row(void) {
    InitAllFecFunction();
    uint32_t moved = 0U;
    assert(ysf_scan_frame(3U, 1U, 0U, 0, DSD_SCAN_MODE_INHERIT, &moved) >= 2 && moved >= 2U);
    assert(ysf_scan_frame(3U, 1U, 0U, 0, DSD_SCAN_MODE_YSF, &moved) == 0 && moved == 0U);
    assert(ysf_scan_frame(0U, 1U, 0U, 0, DSD_SCAN_MODE_YSF, &moved) >= 2 && moved >= 2U);
}

int
main(void) {
#ifdef DSD_YSF_TEST_REAL_VOCODER
    test_process_ysf_borrowed_decoder_frames_are_captured();
    test_process_ysf_borrowed_frames_belong_to_ysf();
    test_process_ysf_vd_type1_records_five_frames_to_call_wav();
    test_process_ysf_full_rate_tail_shaped_frames_are_ysf_voice();
    test_process_ysf_vd_type2_votes_leave_the_voice_as_sent();
    test_process_ysf_transmission_starts_a_fresh_speech_decoder();
    return 0;
#else
    test_dch_csd1_tracks_destination_and_source();
    test_dch_rid_mode_preserves_target_and_source_state();
    test_dch_csd2_tracks_uplink_and_downlink();
    test_dch_text_clears_and_sanitizes_segments();
    test_dch2_tracks_destination_source_links_and_remarks();
    test_ysf_crc16_known_values();
    test_ysf_fich_conv_decodes_fields_and_failures();
    test_ysf_type2_ambe_majority_and_tail_bits();
    test_ysf_type2_ambe_counts_the_triplets_that_disagree();
    test_ysf_conv_dch_decodes_valid_csd1_and_rejects_crc_error();
    test_ysf_conv_dch2_decodes_valid_source_and_rejects_crc_error();
    test_ysf_conv_dch2_search_evidence_follows_the_callsign();
    test_process_ysf_header_search_evidence_follows_the_callsigns();
    test_process_ysf_full_rate_data_routes_fich_and_dch_state();
    test_process_ysf_vd_type1_routes_ehr_voice_and_dch_state();
    test_process_ysf_vd_type1_voice_reaches_the_vocoder_soft();
    test_ysf_payload_dibit_stand_in_is_an_erasure();
    test_process_ysf_full_rate_voice_reaches_the_vocoder_soft();
    test_process_ysf_vd_type1_split_by_a_carrier_boundary_publishes_nothing();
    test_process_ysf_frame_cut_by_an_input_interruption_publishes_nothing();
    test_process_ysf_bad_fich_fallback_reopens_ysf_epoch();
    test_ysf_checked_fich_and_dch_are_proven_content();
    test_process_ysf_reports_checked_calls_to_trunk_scan();
    test_process_ysf_test_frame_is_no_traffic_for_a_typed_row();
    test_process_ysf_fich_verdict_is_sticky_per_transmission();
    test_process_ysf_fich_fallback_follows_the_frame_chain();
    test_process_ysf_fich_fallback_is_per_decoder_state();
    test_process_ysf_vd_type2_routes_dch2_voice_and_audio_errors();
    test_process_ysf_vd_type2_shows_the_errors_its_votes_corrected();
    test_process_ysf_vd_type2_cut_block_keeps_the_last_blocks_status();
    test_process_ysf_voice_the_stream_does_not_finish_is_not_voiced();
    test_process_ysf_vd_type2_tells_the_chain_each_frame();
    test_process_ysf_terminator_enriches_identity_before_call_end();
    test_process_ysf_verified_terminator_ends_the_instant();
    test_process_ysf_repeater_call_is_one_row_that_takes_the_fallback();
    test_process_ysf_call_takes_the_fallback_only_after_a_terminator();
    test_process_ysf_call_takes_the_fallback_only_on_its_own_terminator();
    test_process_ysf_call_takes_the_fallback_only_on_a_terminator_of_its_call_mode();
    test_process_ysf_faded_call_takes_no_other_callers_terminator();
    test_process_ysf_ehr_voice_leaves_call_wav_to_vocoder();
    test_process_ysf_vd_type2_writes_call_wav_under_record_policy();
    test_process_ysf_vd_type2_captures_each_block();
    test_process_ysf_capture_waits_for_a_verified_fich();
    test_process_ysf_header_and_terminator_end_the_capture();
    test_process_ysf_voice_split_by_a_carrier_boundary_drops_the_rest();
    return 0;
#endif
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
