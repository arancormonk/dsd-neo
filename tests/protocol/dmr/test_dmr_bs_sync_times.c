// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(performance-no-int-to-ptr)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/telemetry.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dmr_confidence.h"
#include "dmr_mono_slot.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

volatile uint8_t exitflag = 0;

static uint8_t g_dibits[144 * 16];
static int g_bootstrap_payload[90];
/* The soft history parallel to the bootstrap's read-back: its 90 entries, then room for the live dibits the soft reader
   appends, as digitize() appends them. Used where a test points dmr_soft_buf at it. */
static dsd_dibit_soft_t g_bootstrap_soft[90 + 144 * 16];
static size_t g_dibit_index = 0;
/* The read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); SIZE_MAX for none. */
static size_t g_boundary_at = SIZE_MAX;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; SIZE_MAX for none. */
static size_t g_interrupt_at = SIZE_MAX;
static int g_epoch_moves_tuner;
static int g_epoch_moves_rig;
static unsigned int g_reception_ends;
static int g_followed_since;
static int g_active_protocol = DSD_SYNC_NONE; /* of the call on slot 2 */
static uint32_t g_follow_count;
static size_t g_follow_at = SIZE_MAX;
static unsigned int g_orphan_flushes;
static uint32_t g_applied_hz; /* the tuner's */
/* The read just before whose symbol the stream's timeline breaks (dsd_state_begin_symbol_epoch()); SIZE_MAX for none. */
static size_t g_epoch_at = SIZE_MAX;
static int g_continuous_voice;
static unsigned int g_open_left_calls;
static unsigned int g_open_right_calls;
static unsigned int g_close_left_calls;
static unsigned int g_close_right_calls;
static unsigned int g_process_mbe_calls;
/* The voice frames' entry points: processMbeFrame() (hard bits) and processMbeFrameSoft(), and each bit's confidence in
   the frames the soft one got, in order. */
static unsigned int g_mbe_hard_calls;
static unsigned int g_mbe_soft_calls;
static uint8_t g_mbe_conf[12][4][24];
static uint8_t g_mbe_is_soft[12];
/* Whether the TYT keystream stub flips the cells tyt_stub_flips() names, as a keystream that changes bits does. */
static int g_tyt_flips;
static uint8_t g_mbe_slots[64]; /* the slot each decoded frame went to, in order */
static int g_mbe_pos[64];       /* the superframe position published for it, 0..17; -1 for none */
/* The two slots' burst hints at the last frame decoded: the loop's end clears a voice hint. */
static unsigned int g_mbe_hint[2];
/* The first frames the vocoder decoded and the first a held burst logged under -Z (dsd_mbe_log_held_ambe_frame()),
   in order, with their counts. */
static char g_mbe_frames[12][4][24];
static char g_held_frames[12][4][24];
static unsigned int g_held_frame_calls;
/* The Hamming(7,4) call (1-based) that corrects a bit, a parity one, of the TACT it is given; 0 for none. */
static unsigned int g_hamming_calls;
static unsigned int g_hamming_corrects_at;
static unsigned int g_hamming_corrects_count;
static unsigned int g_qr_calls;
/* The QR(16,7,6) call (1-based) that fails, as an undecodable EMB does; 0 for none. */
static unsigned int g_qr_fail_at;
/* Fail every QR(16,7,6) decode of an EMB marked by load_burst_run()'s caller (its first two bits set: the sync field's
   first dibit 3), and count them. */
static int g_qr_fail_marked;
static unsigned int g_qr_marked_fails;
/* Reject every colour code but 0 (dmr_confidence_note_voice_burst()). */
static int g_confidence_reject_nonzero;
/* The dmr_confidence_note_voice_burst() call (1-based) that rejects its colour code; 0 for none. */
static unsigned int g_confidence_reject_at;
static unsigned int g_sbrc_calls;
/* The first SB/RC handled: its EMB power value and the QR calls made by then. */
static uint8_t g_sbrc_first_power;
static unsigned int g_sbrc_first_qr_calls;
static unsigned int g_sbrc_first_conf_calls;
static unsigned int g_play_ss3_calls;
static unsigned int g_ui_redraw_calls;
static unsigned int g_history_calls[2];
static unsigned int g_current_calls[2];
static unsigned int g_data_sync_calls;
/* Those of them that came with the loop's slot (dmr_data_sync_loop_slot()). */
static unsigned int g_data_sync_loop_slot_calls;
/* Where the symbol clock stood, and which slot the burst was on, at each dmr_data_sync() call. */
static uint64_t g_data_sync_clock[8];
static uint8_t g_data_sync_slot[8];
static uint8_t g_data_sync_reliability[144];
static unsigned int g_debug_dump_calls;
static uint8_t g_debug_dump_last_slot;
static uint8_t g_debug_dump_last_type;
static unsigned int g_cach_calls;
static unsigned int g_reset_blocks_calls;
static unsigned int g_ras_reset_calls;
static unsigned int g_alg_reset_calls;
static unsigned int g_vcrypt_start_calls;
static unsigned int g_vcrypt_end_calls;
static int g_vcrypt_last_pos;
static unsigned int g_anchor_calls;
static unsigned int g_anchor_arm_calls;
static unsigned int g_late_entry_calls;
static uint8_t g_late_entry_last_vc;
static unsigned int g_sm_voice_sync_calls;
static unsigned int g_sm_voice_sync_calls_at_first_mbe;
static int g_sm_voice_sync_last_slot;
static unsigned int g_sm_tick_calls;
static unsigned int g_confidence_reset_calls;
static unsigned int g_confidence_reset_slot_calls;
static unsigned int g_confidence_reset_last_slot;
static unsigned int g_confidence_voice_sync_calls;
static unsigned int g_confidence_voice_burst_calls;
static dmr_confidence_result g_confidence_result = DMR_CONFIDENCE_LOCKED;
static int g_voice_slot_open = 1;
/* The accepted EMBs (dmr_confidence_note_voice_burst() calls) after which the voice gates open; 0 for as set above. */
static unsigned int g_voice_open_after;
static int g_any_voice_open = 0;
/* Whether the vocoder stub stages decoded media for the stereo mixes, as the vocoder does while the audible-audio stamp
   is armed (issue #574). */
static int g_stage_mix_media = 0;
/* A Capacity Plus or XPT rest channel's retune, which the SLCO in a CACH makes: the dmr_cach() call that accepts it
   (1-based; 0 for none) requests the received identity's drop of the access code, as the engine's trunk tuning does. */
static unsigned int g_cach_retune_at = 0;
/* The state machine tick (1-based; 0 for none) that retunes the receiver. */
static unsigned int g_tick_retune_at = 0;
/* The tick by which the colour-code gate has locked on another system's code; 0 for none. */
static unsigned int g_tick_relock_at = 0;
/* The trunking tick, the voice burst's CACH, and the data burst whose dispatch leaves the stream on a new timeline, as a
   rigctl peer's confirmed move does at once (dsd_engine_note_rigctl_retune()); 0 for none. */
static unsigned int g_tick_epoch_at = 0;
static unsigned int g_cach_epoch_at = 0;
static unsigned int g_data_epoch_at = 0;
/* Whether burst F's embedded LC dispatch (dmr_data_burst_handler(), 0xEB) moves the receiver, as an encrypted call's
   forced release returning to the control channel does (an accepted trunking retune: rx_tune_seq). It also stands for
   the first fragment and continuation of a short LC held then (dsd_state::dmr_cach_counter). */
static int g_eb_moves_receiver = 0;
/* The symbol clock at the last 0xEB dispatch (0 for none), and the dmr_cach() calls made at that clock: the same
   burst's CACH. */
static uint64_t g_eb_clock = 0;
static unsigned int g_cach_calls_at_eb = 0;
/* The colour code each burst's checked EMB notes in the received identity, as the confidence gate's evidence does
   (dmr_confidence_note_evidence()); 0 entries note nothing. */
static uint8_t g_burst_colour_codes[8];
/* The received identity each frontend publication copied, in order. */
static dsd_received_identity g_published_rx_id[8];

static void
reset_spies(void) {
    g_dibit_index = 0;
    g_boundary_at = SIZE_MAX;
    g_interrupt_at = SIZE_MAX;
    g_epoch_moves_tuner = 0;
    g_epoch_moves_rig = 0;
    g_reception_ends = 0U;
    g_followed_since = 0;
    g_active_protocol = DSD_SYNC_NONE;
    g_follow_count = 0U;
    g_follow_at = SIZE_MAX;
    g_orphan_flushes = 0U;
    g_applied_hz = 0U;
    g_epoch_at = SIZE_MAX;
    g_continuous_voice = 0;
    g_open_left_calls = 0;
    g_open_right_calls = 0;
    g_close_left_calls = 0;
    g_close_right_calls = 0;
    g_process_mbe_calls = 0;
    DSD_MEMSET(g_mbe_hint, 0, sizeof(g_mbe_hint));
    g_mbe_hard_calls = 0;
    g_mbe_soft_calls = 0;
    DSD_MEMSET(g_mbe_conf, 0, sizeof(g_mbe_conf));
    DSD_MEMSET(g_mbe_is_soft, 0, sizeof(g_mbe_is_soft));
    g_tyt_flips = 0;
    DSD_MEMSET(g_mbe_slots, 0xFF, sizeof(g_mbe_slots));
    DSD_MEMSET(g_mbe_frames, 0, sizeof(g_mbe_frames));
    DSD_MEMSET(g_held_frames, 0, sizeof(g_held_frames));
    g_held_frame_calls = 0;
    g_hamming_calls = 0;
    g_hamming_corrects_at = 0;
    g_hamming_corrects_count = 1U;
    g_qr_calls = 0;
    g_qr_fail_at = 0;
    g_qr_fail_marked = 0;
    g_qr_marked_fails = 0U;
    g_confidence_reject_nonzero = 0;
    g_confidence_reject_at = 0U;
    g_sbrc_first_conf_calls = 0U;
    g_sbrc_calls = 0;
    g_sbrc_first_power = 0xFFU;
    g_sbrc_first_qr_calls = 0;
    g_play_ss3_calls = 0;
    g_ui_redraw_calls = 0;
    g_history_calls[0] = 0;
    g_history_calls[1] = 0;
    g_current_calls[0] = 0;
    g_current_calls[1] = 0;
    g_data_sync_calls = 0;
    g_data_sync_loop_slot_calls = 0;
    DSD_MEMSET(g_data_sync_reliability, 0, sizeof(g_data_sync_reliability));
    g_debug_dump_calls = 0;
    g_debug_dump_last_slot = 0xFFU;
    g_debug_dump_last_type = 0;
    g_cach_calls = 0;
    g_reset_blocks_calls = 0;
    g_ras_reset_calls = 0;
    g_alg_reset_calls = 0;
    g_vcrypt_start_calls = 0;
    g_vcrypt_end_calls = 0;
    g_vcrypt_last_pos = -2;
    g_anchor_calls = 0;
    g_anchor_arm_calls = 0;
    g_late_entry_calls = 0;
    g_late_entry_last_vc = 0;
    g_sm_voice_sync_calls = 0;
    g_sm_voice_sync_calls_at_first_mbe = 0;
    g_sm_voice_sync_last_slot = -1;
    g_sm_tick_calls = 0;
    g_confidence_reset_calls = 0;
    g_confidence_reset_slot_calls = 0;
    g_confidence_reset_last_slot = 0xFFU;
    g_confidence_voice_sync_calls = 0;
    g_confidence_voice_burst_calls = 0;
    g_confidence_result = DMR_CONFIDENCE_LOCKED;
    g_voice_slot_open = 1;
    g_voice_open_after = 0;
    g_any_voice_open = 0;
    g_stage_mix_media = 0;
    g_cach_retune_at = 0;
    g_tick_retune_at = 0;
    g_tick_relock_at = 0;
    g_tick_epoch_at = 0;
    g_cach_epoch_at = 0;
    g_data_epoch_at = 0;
    g_eb_moves_receiver = 0;
    g_eb_clock = 0;
    g_cach_calls_at_eb = 0;
    DSD_MEMSET(g_burst_colour_codes, 0, sizeof(g_burst_colour_codes));
    DSD_MEMSET(g_published_rx_id, 0, sizeof(g_published_rx_id));
    exitflag = 0;
}

static void
set_cach_tact_bit(size_t burst_start, uint8_t tact_index, uint8_t value) {
    static const int cach_interleave[24] = {
        0, 7, 8, 9, 1, 10, 11, 12, 2, 13, 14, 15, 3, 16, 4, 17, 18, 19, 5, 20, 21, 22, 6, 23,
    };
    for (size_t packed = 0; packed < 24U; packed++) {
        if (cach_interleave[packed] != tact_index) {
            continue;
        }
        uint8_t mask = (uint8_t)(packed % 2U == 0U ? 2U : 1U);
        if (value != 0U) {
            g_dibits[burst_start + (packed / 2U)] |= mask;
        } else {
            g_dibits[burst_start + (packed / 2U)] &= (uint8_t)~mask;
        }
        return;
    }
}

static void
set_sync_dibits(size_t burst_start, const char* sync) {
    const size_t sync_offset = burst_start + 12U + 36U + 18U;
    for (size_t i = 0; sync[i] != '\0'; i++) {
        g_dibits[sync_offset + i] = (sync[i] == '3') ? 2U : 0U;
    }
}

static void
load_single_burst_stream(uint8_t slot, const char* sync) {
    DSD_MEMSET(g_dibits, 0, sizeof(g_dibits));
    reset_spies();

    g_dibits[12U + 16U] = 1U;
    g_dibits[144U + 12U + 16U] = 1U;
    set_cach_tact_bit(0, 1, slot);
    set_sync_dibits(0, sync);
}

/* Three bursts with distinct leading payloads, so the redundant-carrier check lets the loop read each: burst A of
   @p slot0 with a voice sync, then two EMB bursts whose TACTs name @p slot1 and @p slot2. */
static void
load_three_burst_stream(uint8_t slot0, uint8_t slot1, uint8_t slot2) {
    load_single_burst_stream(slot0, DMR_BS_VOICE_SYNC);
    g_dibits[144U + 12U + 16U] = 2U;
    g_dibits[288U + 12U + 16U] = 1U;
    g_dibits[288U + 12U + 17U] = 1U;
    set_cach_tact_bit(144U, 1, slot1);
    set_cach_tact_bit(288U, 1, slot2);
}

/* @p count bursts on the slots @p slots names, each a burst A (voice sync) where @p burst_a says so and an EMB burst
   otherwise, with distinct leading payloads so the redundant-carrier check lets the loop read each. */
static void
load_burst_run(const uint8_t* slots, const uint8_t* burst_a, size_t count) {
    DSD_MEMSET(g_dibits, 0, sizeof(g_dibits));
    reset_spies();
    for (size_t k = 0; k < count; k++) {
        const size_t start = 144U * k;
        g_dibits[start + 12U + 16U] = (uint8_t)(1U + (k % 3U));
        g_dibits[start + 12U + 17U] = (uint8_t)(k / 3U);
        set_cach_tact_bit(start, 1, slots[k]);
        if (burst_a[k] != 0U) {
            set_sync_dibits(start, DMR_BS_VOICE_SYNC);
        }
    }
}

/* A dsd_opts and dsd_state for one test, zeroed on the heap; free_fixture() releases them. */
static void
new_fixture(dsd_opts** opts, dsd_state** state) {
    *opts = calloc(1, sizeof(**opts));
    *state = calloc(1, sizeof(**state));
    assert(*opts != NULL && *state != NULL);
}

static void
free_fixture(dsd_opts* opts, dsd_state* state) {
    free(state);
    free(opts);
}

static void
load_voice_burst_stream(void) {
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
}

static void
load_bootstrap_voice_stream(uint8_t slot) {
    load_single_burst_stream(slot, DMR_BS_VOICE_SYNC);
    for (size_t i = 0; i < 90U; i++) {
        g_bootstrap_payload[i] = g_dibits[i];
    }
    DSD_MEMSET(g_dibits + 144U, 0, 144U);
    g_dibit_index = 90U;
}

int
get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    (void)opts;
    (void)out_analog_signal;
    if (state != NULL) {
        state->symbol_clock++;
    }
    if (g_continuous_voice) {
        /* Bound a broken escape so this regression fails instead of hanging. */
        assert(g_dibit_index < (size_t)144U * 80U);
        return g_dibits[g_dibit_index++ % 288U] & 0x3U;
    }
    if (g_dibit_index >= sizeof(g_dibits)) {
        return 0;
    }
    return g_dibits[g_dibit_index++] & 0x3U;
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

/* As digitize() does: the soft history moves on with every dibit read, where a test gave the reader one. */
static void
append_soft_history(dsd_state* state, const dsd_dibit_soft_t* soft) {
    if (state != NULL && state->dmr_soft_buf == g_bootstrap_soft && state->dmr_soft_p != NULL
        && state->dmr_soft_p < g_bootstrap_soft + (sizeof(g_bootstrap_soft) / sizeof(g_bootstrap_soft[0]))) {
        *state->dmr_soft_p = *soft;
        state->dmr_soft_p++;
    }
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    if (g_dibit_index == g_follow_at) {
        g_follow_count++;
    }
    if (g_dibit_index == g_epoch_at && state != NULL) {
        dsd_state_begin_symbol_epoch(state);
        g_applied_hz += g_epoch_moves_tuner ? 1000000U : 0U;
        state->rig_move_seq += g_epoch_moves_rig ? 1U : 0U;
        g_follow_count += g_epoch_moves_tuner ? 1U : 0U; /* a follow under the reader landed */
    }
    if (state != NULL) {
        state->symbol_clock++;
    }
    if (g_dibit_index == g_boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (g_dibit_index == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    if (g_continuous_voice) {
        if (out_soft != NULL) {
            DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
            out_soft->reliability = 255U;
        }
        /* Bound a broken escape so this regression fails instead of hanging. */
        assert(g_dibit_index < (size_t)144U * 80U);
        return g_dibits[g_dibit_index++ % 288U] & 0x3U;
    }
    if (g_dibit_index >= sizeof(g_dibits)) {
        if (out_soft != NULL) {
            DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        }
        return 0;
    }
    dsd_dibit_soft_t soft;
    soft.reliability = (uint8_t)((g_dibit_index % 251U) + 1U);
    soft.llr[0] =
        (int16_t)((g_dibit_index & 1U) != 0U ? stream_conf_high(g_dibit_index) : -(int)stream_conf_high(g_dibit_index));
    soft.llr[1] =
        (int16_t)((g_dibit_index & 2U) != 0U ? -(int)stream_conf_low(g_dibit_index) : stream_conf_low(g_dibit_index));
    append_soft_history(state, &soft);
    if (out_soft != NULL) {
        *out_soft = soft;
    }
    return g_dibits[g_dibit_index++] & 0x3U;
}

bool
Hamming_7_4_decode(unsigned char* rxBits) {
    ++g_hamming_calls;
    if (g_hamming_corrects_at != 0U && g_hamming_calls >= g_hamming_corrects_at
        && g_hamming_calls < g_hamming_corrects_at + g_hamming_corrects_count) {
        rxBits[6] ^= 1U;
    }
    return true;
}

bool
QR_16_7_6_decode(unsigned char* rxBits) {
    g_qr_calls++;
    if (g_qr_fail_marked && rxBits[0] != 0U && rxBits[1] != 0U) {
        g_qr_marked_fails++;
        return 0;
    }
    return g_qr_calls != g_qr_fail_at;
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
dsd_request_shutdown(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    exitflag = 1;
}

int
dsd_format_local_datetime(time_t timestamp, dsd_local_datetime_format format, char* out, size_t out_size) {
    (void)timestamp;
    (void)format;
    DSD_SNPRINTF(out, out_size, "%s", "00:00:00");
    return 1;
}

FILE*
dsd_fopen_private(const char* path, const char* mode) {
    (void)path;
    (void)mode;
    return NULL;
}

/* The capture openers of the revision before issue #661, kept with their counters so this harness also links and runs
   against it: the first frame written creates the capture now, so a voice burst opens nothing here. */
// NOLINTNEXTLINE(misc-use-internal-linkage): main's dispatcher links against this stub.
void openMbeOutFile(dsd_opts* opts, dsd_state* state);
// NOLINTNEXTLINE(misc-use-internal-linkage): main's dispatcher links against this stub.
void openMbeOutFileR(dsd_opts* opts, dsd_state* state);

void
openMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_open_left_calls++;
    opts->mbe_out_f = (FILE*)(uintptr_t)1;
}

void
openMbeOutFileR(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_open_right_calls++;
    opts->mbe_out_fR = (FILE*)(uintptr_t)1;
}

void
closeMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_close_left_calls++;
    opts->mbe_out_f = NULL;
}

void
closeMbeOutFileR(dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_close_right_calls++;
    opts->mbe_out_fR = NULL;
}

/* DMR closes only its own captures, named as DMR whatever state->synctype holds (issue #661); the owner filter is
   tested in CORE_MBE_FILE_IO, and this counts the closes as the closers above do. */
void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    assert(DSD_SYNC_IS_DMR(synctype));
    if ((slot_mask & DSD_MBE_OUT_SLOT1) != 0 && opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
    if ((slot_mask & DSD_MBE_OUT_SLOT2) != 0 && opts->mbe_out_fR != NULL) {
        closeMbeOutFileR(opts, state);
    }
}

/* The vocoder's writer creates a slot's capture with the first frame it records (issue #661). Both entry points record
   the frame's bits here. */
static void
record_voice_frame(dsd_opts* opts, dsd_state* state, char ambe_fr[4][24]) {
    if (opts->mbe_out_dir[0] != 0) {
        if (state->currentslot == 1 && opts->mbe_out_fR == NULL) {
            opts->mbe_out_fR = (FILE*)(uintptr_t)1;
        } else if (state->currentslot == 0 && opts->mbe_out_f == NULL) {
            opts->mbe_out_f = (FILE*)(uintptr_t)1;
        }
    }
    if (ambe_fr != NULL && g_process_mbe_calls < 12U) {
        DSD_MEMCPY(g_mbe_frames[g_process_mbe_calls], ambe_fr, sizeof(g_mbe_frames[0]));
    }
    if (g_process_mbe_calls == 0U) {
        g_sm_voice_sync_calls_at_first_mbe = g_sm_voice_sync_calls;
    }
    if (g_process_mbe_calls < sizeof(g_mbe_slots)) {
        g_mbe_slots[g_process_mbe_calls] = (uint8_t)state->currentslot;
        g_mbe_pos[g_process_mbe_calls] = state->dmr_voice_ks_pos[state->currentslot & 1] - 1;
    }
    g_process_mbe_calls++;
    g_mbe_hint[0] = state->dmrburstL;
    g_mbe_hint[1] = state->dmrburstR;
    if (g_stage_mix_media) {
        dsd_audio_dmr_mix_media_staged(state->currentslot, DSD_DMR_MIX_MEDIA_SHORT);
    }
}

void
// cppcheck-suppress constParameterPointer -- stub; signature fixed by dsd-neo/core/vocoder.h
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DMR);
    (void)imbe_fr;
    (void)imbe7100_fr;
    g_mbe_hard_calls++;
    record_voice_frame(opts, state, ambe_fr);
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_DMR);
    assert(imbe_fr == NULL && imbe7100_fr == NULL && ambe_fr != NULL);
    char bits[4][24];
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            bits[row][col] = (char)ambe_fr[row][col].bit;
            if (g_process_mbe_calls < 12U) {
                g_mbe_conf[g_process_mbe_calls][row][col] = ambe_fr[row][col].reliability;
            }
        }
    }
    if (g_process_mbe_calls < 12U) {
        g_mbe_is_soft[g_process_mbe_calls] = 1U;
    }
    g_mbe_soft_calls++;
    record_voice_frame(opts, state, bits);
}

void
dsd_mbe_log_held_ambe_frame(const dsd_opts* opts, char ambe_fr[4][24]) {
    (void)opts;
    if (g_held_frame_calls < 12U) {
        DSD_MEMCPY(g_held_frames[g_held_frame_calls], ambe_fr, sizeof(g_held_frames[0]));
    }
    g_held_frame_calls++;
}

void
playSynthesizedVoiceSS3(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_play_ss3_calls++;
}

void
dsd_dmr_mix_store_frame(dsd_state* state, int slot, int frame) {
    (void)state;
    (void)slot;
    (void)frame;
}

int
dsd_telemetry_is_active(void) {
    return 1;
}

void
dsd_telemetry_publish_both_and_redraw(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    if (state != NULL && g_ui_redraw_calls < sizeof(g_published_rx_id) / sizeof(g_published_rx_id[0])) {
        g_published_rx_id[g_ui_redraw_calls] = state->rx_id;
    }
    g_ui_redraw_calls++;
}

void
dmr_sm_note_reception_end(dsd_opts* opts, dsd_state* state, int followed_since) {
    (void)opts;
    (void)state;
    g_reception_ends++;
    g_followed_since = followed_since;
}

uint32_t
dmr_sm_follow_count(void) {
    return g_follow_count;
}

int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    (void)state;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->phase = DSD_CALL_PHASE_ACTIVE;
    out->protocol = slot == 1U ? g_active_protocol : DSD_SYNC_NONE;
    return g_active_protocol != DSD_SYNC_NONE;
}

void
dsd_event_flush_orphan_recordings(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_orphan_flushes++;
}

int
dsd_rtl_stream_metrics_hook_applied_center_freq(uint32_t* out_freq_hz) {
    *out_freq_hz = g_applied_hz;
    return 0;
}

void
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    g_history_calls[slot & 1U]++;
    g_current_calls[slot & 1U]++;
}

/* Whether the keystream stub flips dibit @p k's high (@p low 0) or low bit. */
static int
tyt_stub_flips(int k, int low) {
    return k % 7 == 0 && ((k & 1) != 0) == (low != 0);
}

void
tyt16_ambe2_codeword_keystream(const dsd_state* state, char ambe_fr[4][24], int fnum) {
    (void)state;
    (void)fnum;
    if (!g_tyt_flips) {
        return;
    }
    for (int k = 0; k < 36; k++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
        if (tyt_stub_flips(k, 0)) {
            ambe_fr[map->high_row][map->high_col] ^= 1;
        }
        if (tyt_stub_flips(k, 1)) {
            ambe_fr[map->low_row][map->low_col] ^= 1;
        }
    }
}

void
csi72_ambe2_codeword_keystream(dsd_state* state, char ambe_fr[4][24]) {
    (void)state;
    (void)ambe_fr;
}

void
// cppcheck-suppress constParameterPointer -- stub; signature fixed by dsd-neo/protocol/dmr/dmr.h
dmr_data_sync(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    DSD_MEMCPY(g_data_sync_reliability, state->dmr_stereo_reliab, sizeof(g_data_sync_reliability));
    if (g_data_sync_calls < 8U) {
        g_data_sync_clock[g_data_sync_calls] = state->symbol_clock;
        g_data_sync_slot[g_data_sync_calls] = (uint8_t)state->currentslot;
    }
    g_data_sync_calls++;
    if (g_data_sync_calls == g_data_epoch_at) {
        dsd_state_begin_symbol_epoch(state);
    }
}

void
dmr_data_sync_loop_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    assert(slot == (uint8_t)state->currentslot);
    g_data_sync_loop_slot_calls++;
    dmr_data_sync(opts, state);
}

void
dmr_data_burst_handler(dsd_opts* opts, dsd_state* state, uint8_t info[196], uint8_t databurst,
                       const uint8_t* reliab98) {
    (void)opts;
    (void)info;
    (void)reliab98;
    if (databurst != 0xEBU) {
        return;
    }
    g_eb_clock = state->symbol_clock;
    state->dmr_cach_counter = 2;
    if (g_eb_moves_receiver) {
        state->rx_tune_seq++;
    }
}

void
dmr_debug_dump_burst(const dsd_opts* opts, const dsd_state* state, uint8_t slot_index, uint8_t burst_type) {
    (void)opts;
    (void)state;
    g_debug_dump_calls++;
    g_debug_dump_last_slot = slot_index;
    g_debug_dump_last_type = burst_type;
}

/* The burst readers hand a voice burst's CACH over as a voice burst's (dmr_cach_voice()): its short LC follows the
   burst's -Z frame lines. The data path's dmr_cach() is not linked here, so a reader that used it would not link. */
uint8_t
dmr_cach_voice(dsd_opts* opts, dsd_state* state, uint8_t cach_bits[25]) {
    (void)opts;
    (void)cach_bits;
    g_cach_calls++;
    if (g_eb_clock != 0U && state->symbol_clock == g_eb_clock) {
        g_cach_calls_at_eb++;
    }
    if (g_cach_calls == g_cach_retune_at) {
        dsd_rxid_request_trunk_tune(state);
    }
    if (g_cach_calls == g_cach_epoch_at) {
        dsd_state_begin_symbol_epoch(state);
    }
    return 0;
}

void
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_reset_blocks_calls++;
}

void
dmr_ras_reset(dsd_state* state) {
    (void)state;
    g_ras_reset_calls++;
}

void
dmr_alg_refresh(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
dmr_alg_reset(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_alg_reset_calls++;
}

/* The voice crypto continuity (dmr_vcrypt.c) and the symbol anchor are their own units' business: these spies only
   see that the loop reports its voice syncs, VC6s and frame positions (issue #729). */
void
dmr_vcrypt_superframe_start(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
    g_vcrypt_start_calls++;
}

void
dmr_vcrypt_hytera_vc6_step(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
}

void
dmr_vcrypt_superframe_end(dsd_state* state, uint8_t slot) {
    (void)state;
    (void)slot;
    g_vcrypt_end_calls++;
}

void
dmr_vcrypt_set_frame(dsd_state* state, uint8_t slot, uint8_t vc, uint8_t frame) {
    g_vcrypt_last_pos = (int)(vc - 1U) * 3 + (int)frame;
    state->dmr_voice_ks_pos[slot & 1U] = g_vcrypt_last_pos + 1; /* stored one up, as the decoder's own does */
}

void
dmr_vcrypt_clear_frame(dsd_state* state, uint8_t slot) {
    state->dmr_voice_ks_pos[slot & 1U] = 0;
}

void
dsd_symbol_arm_sync_anchor(dsd_state* state) {
    (void)state;
    g_anchor_arm_calls++;
}

void
dsd_symbol_note_sync_anchor(const dsd_state* state, const char* sync_dibits, int count) {
    (void)state;
    (void)sync_dibits;
    (void)count;
    g_anchor_calls++;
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
    g_late_entry_calls++;
    g_late_entry_last_vc = vc;
}

void
dmr_sbrc(dsd_opts* opts, dsd_state* state, uint8_t power) {
    (void)opts;
    (void)state;
    if (g_sbrc_calls == 0U) {
        g_sbrc_first_power = power;
        g_sbrc_first_qr_calls = g_qr_calls;
        g_sbrc_first_conf_calls = g_confidence_voice_burst_calls;
    }
    g_sbrc_calls++;
}

void
dmr_sm_emit_voice_sync(dsd_opts* opts, dsd_state* state, int slot) {
    (void)opts;
    (void)state;
    g_sm_voice_sync_calls++;
    g_sm_voice_sync_last_slot = slot;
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
    g_sm_tick_calls++;
    if (g_sm_tick_calls == g_tick_retune_at) {
        state->rx_tune_seq++;
    }
    if (g_sm_tick_calls == g_tick_epoch_at) {
        dsd_state_begin_symbol_epoch(state);
    }
    if (g_sm_tick_calls == g_tick_relock_at) {
        state->dmr_confidence_color_code = 9U;
    }
}

void
dmr_confidence_reset(dsd_state* state) {
    (void)state;
    g_confidence_reset_calls++;
}

void
dmr_confidence_reset_slot(dsd_state* state, unsigned int slot) {
    (void)state;
    g_confidence_reset_slot_calls++;
    g_confidence_reset_last_slot = slot;
}

void
dmr_confidence_note_voice_sync(dsd_state* state, unsigned int slot) {
    (void)state;
    (void)slot;
    g_confidence_voice_sync_calls++;
}

dmr_confidence_result
dmr_confidence_note_voice_burst(const dsd_opts* opts, dsd_state* state, unsigned int slot, unsigned int color_code) {
    (void)opts;
    (void)slot;
    if (g_confidence_voice_burst_calls < sizeof(g_burst_colour_codes)
        && g_burst_colour_codes[g_confidence_voice_burst_calls] != 0U) {
        dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE,
                             g_burst_colour_codes[g_confidence_voice_burst_calls]);
    }
    g_confidence_voice_burst_calls++;
    if (g_confidence_reject_at != 0U && g_confidence_voice_burst_calls == g_confidence_reject_at) {
        return DMR_CONFIDENCE_REJECT;
    }
    if (g_confidence_reject_nonzero && color_code != 0U) {
        return DMR_CONFIDENCE_REJECT;
    }
    return g_confidence_result;
}

int
dmr_confidence_voice_slot_open(const dsd_state* state, unsigned int slot) {
    (void)state;
    (void)slot;
    if (g_voice_open_after != 0U) {
        return g_confidence_voice_burst_calls >= g_voice_open_after;
    }
    return g_voice_slot_open;
}

int
dmr_confidence_any_voice_open(const dsd_state* state) {
    (void)state;
    return g_any_voice_open;
}

/* The receive policy's verdict for the burst's slot (issue #637): admitted unless a test rejects it. */
static int g_receive_rejects;

int
dsd_receive_allows(const dsd_opts* opts, const dsd_state* state, int protocol, int slot) {
    (void)opts;
    (void)state;
    (void)protocol;
    (void)slot;
    return !g_receive_rejects;
}

/* Issue #637: the single-slot lane's over-the-air slot. A repeater's is proven by two bursts in a row naming it and
   stays proven; a direct-mode sync word names its own; any other burst names none and stays Checking. */
static void
test_mono_lane_slot_proof(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dmr_mono_slot_begin(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
    dmr_mono_slot_note(&state, 1, 0U); /* A corrupted TACT can name the other slot once. */
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
    dmr_mono_slot_note(&state, 1, 1U);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
    dmr_mono_slot_note(&state, 1, 1U);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS2);
    dmr_mono_slot_note(&state, 0, 0U); /* A failed TACT changes nothing. */
    dmr_mono_slot_begin(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS2);
    /* A later call on the other timeslot: Checking at the first burst naming it, proven at the second. */
    dmr_mono_slot_note(&state, 1, 0U);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
    dmr_mono_slot_note(&state, 1, 0U);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);

    state.synctype = DSD_SYNC_DMR_MS_VOICE;
    state.dmr_dm_sync_slot = 2U;
    dmr_mono_slot_begin(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS2);
    dmr_mono_slot_note(&state, 1, 0U); /* No CACH on a direct-mode carrier: nothing to note. */
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS2);
    state.dmr_dm_sync_slot = 1U;
    dmr_mono_slot_begin(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_TS1);
    state.dmr_dm_sync_slot = 0U;
    dmr_mono_slot_begin(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_PENDING);
    dmr_mono_slot_forget(&state);
    assert(state.dmr_mono_rx_slot == DSD_DMR_MONO_RX_NONE);
}

/* Issue #637: rejected voice keeps the carrier alive but does not hold the voice channel, so a channel only rejected
   traffic holds is let go at its hangtime, a CSBK-followed one included. */
static void
test_bs_rejected_voice_does_not_hold_the_channel(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_is_tuned = 1;
    state.currentslot = 0;
    state.dmr_color_code = 16;
    load_voice_burst_stream();
    g_receive_rejects = 1;

    dmrBS(&opts, &state);

    g_receive_rejects = 0;
    assert(state.last_vc_sync_time == 0 && state.last_vc_sync_time_m == 0.0);
    assert(state.last_cc_sync_time > 0 && state.last_cc_sync_time_m > 0.0);
}

static void
test_bs_voice_sync_refreshes_when_trunk_tuned(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_is_tuned = 1;
    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_voice_burst_stream();

    dmrBS(&opts, &state);

    assert(state.last_vc_sync_time > 0);
    assert(state.last_cc_sync_time > 0);
    assert(state.last_vc_sync_time_m > 0.0);
    assert(state.last_cc_sync_time_m > 0.0);
}

/* Discussion #900 B7: an MBC is consecutive bursts on one slot, so a voice burst on a slot ends the MBC being assembled
   there (dsd_state::dmr_mbc_armed): read by the loop and by the bootstrap. */
static void
test_bs_voice_burst_disarms_its_slots_mbc(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 0;
    state.dmr_color_code = 16;
    state.dmr_mbc_armed[1] = 1U;
    load_single_burst_stream(1, DMR_BS_VOICE_SYNC);

    dmrBS(&opts, &state);

    assert(state.dmr_mbc_armed[1] == 0U);

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.dmr_color_code = 16;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    state.dmr_mbc_armed[1] = 1U;
    load_bootstrap_voice_stream(1);

    dmrBSBootstrap(&opts, &state);

    assert(state.dmr_mbc_armed[1] == 0U);
}

static void
test_bs_slot2_voice_routes_right_channel_and_post_skip_hooks(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof(opts.mbe_out_dir), "%s", "captures");
    /* No capture is open: the burst opens nothing, its first frame creates the slot 2 capture, and the end of the stream
       closes it (issue #661). */
    state.currentslot = 0; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_single_burst_stream(1, DMR_BS_VOICE_SYNC);
    g_any_voice_open = 1;

    dmrBS(&opts, &state);

    assert(g_mbe_hint[1] == 16U);
    assert(g_open_right_calls == 0U);
    assert(g_open_left_calls == 0U);
    assert(g_close_right_calls == 1U);
    assert(g_close_left_calls == 0U);
    assert(g_process_mbe_calls == 3U);
    // Float output (-y) plays through the same DMR stereo mix as 16-bit output (#652).
    assert(g_play_ss3_calls == 1U);
    assert(g_ui_redraw_calls == 1U);
    assert(g_history_calls[0] == 1U);
    assert(g_history_calls[1] == 1U);
    assert(g_current_calls[0] == 1U);
    assert(g_current_calls[1] == 1U);
    assert(g_debug_dump_calls == 1U);
    assert(g_debug_dump_last_slot == 1U);
    assert(g_debug_dump_last_type == 0x10U);
    assert(g_cach_calls == 1U);
    assert(g_late_entry_calls == 1U);
    assert(g_late_entry_last_vc == 1U);
    assert(g_sm_voice_sync_calls == 1U);
    assert(g_sm_voice_sync_last_slot == 1);
    assert(g_sm_tick_calls == 1U);
    assert(g_confidence_voice_sync_calls == 1U);
    /* Burst A carries the sync where B to F carry their EMB (TS 102 361-1 clause 5.1.2.1): nothing is decoded as one. */
    assert(g_qr_calls == 0U);
    assert(g_confidence_voice_burst_calls == 0U);
}

static void
test_bs_slot2_voice_integer_output_uses_ss3_playback(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 0;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 0; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_single_burst_stream(1, DMR_BS_VOICE_SYNC);
    g_any_voice_open = 1;

    dmrBS(&opts, &state);

    assert(g_mbe_hint[1] == 16U);
    assert(g_play_ss3_calls == 1U);
    assert(g_process_mbe_calls == 3U);
    // Burst A's three frames decode at superframe positions 0..2 (issue #729).
    assert(g_vcrypt_last_pos == 2);
    assert(g_sm_voice_sync_last_slot == 1);
}

/* The two-slot BS reader reads every burst whole into its buffer and hands a data burst over buffered, with voice on
   the companion slot (dmr_data_sync() with dmr_stereo set). A packet's next burst joins only as its slot's next burst,
   one TDMA frame (288 symbols) after the last (dmr_block.c), so the clock at each hand-over must stand one frame on from
   the slot's previous one: here data on TS2 alternating with voice (burst A) on TS1. */
static void
test_bs_buffered_data_bursts_are_a_frame_apart(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);

    state->currentslot = 0; /* the bootstrap read TS1's burst A */
    load_single_burst_stream(1, DMR_BS_DATA_SYNC);
    for (size_t b = 1; b < 5U; b++) {
        const size_t start = b * 144U;
        const uint8_t slot = (uint8_t)((b + 1U) & 1U);
        g_dibits[start + 12U + 16U] = 1U;
        g_dibits[start + 12U + b] = 3U; /* each burst's payload its own: a repeated one is a redundant carrier */
        set_cach_tact_bit(start, 1, slot);
        set_sync_dibits(start, slot == 1U ? DMR_BS_DATA_SYNC : DMR_BS_VOICE_SYNC);
    }
    DSD_MEMSET(g_data_sync_clock, 0, sizeof(g_data_sync_clock));
    DSD_MEMSET(g_data_sync_slot, 0xFF, sizeof(g_data_sync_slot));
    state->symbol_clock = 10000U;

    dmrBS(opts, state);

    assert(g_data_sync_calls >= 3U);
    assert(g_process_mbe_calls > 0U); /* the companion slot's voice decoded between them */
    for (unsigned i = 1; i < 3U; i++) {
        assert(g_data_sync_slot[i - 1U] == 1U && g_data_sync_slot[i] == 1U);
        assert(g_data_sync_clock[i] - g_data_sync_clock[i - 1U] == 288U);
    }
    /* Handed over once the burst is read whole, as the single-slot reader hands one over after its live half. */
    assert(g_data_sync_clock[0] == 10000U + 144U);
    free(state);
    free(opts);
}

static void
test_bs_data_sync_closes_slot_file_and_resets_error_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.mbe_out_fR = (FILE*)(uintptr_t)1;
    state.currentslot = 0; /* the bootstrap read the other slot's burst A */
    load_single_burst_stream(1, DMR_BS_DATA_SYNC);

    dmrBS(&opts, &state);

    assert(g_data_sync_calls == 1U);
    assert(g_data_sync_reliability[0] == 1U);
    assert(g_data_sync_reliability[60] == 61U);
    assert(g_data_sync_reliability[95] == 96U);
    assert(g_data_sync_reliability[143] == 144U);
    assert(g_close_right_calls == 1U);
    assert(opts.mbe_out_fR == NULL);
    assert(g_process_mbe_calls == 0U);
    assert(g_sm_voice_sync_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    // The error END takes no MI step of its own (issue #729): the next voice sync catches up what it costs.
    assert(g_vcrypt_start_calls == 0U);
    assert(g_vcrypt_end_calls == 0U);
    assert(g_anchor_calls == 1U); // the data sync placed the symbol grid
    assert(g_confidence_reset_calls == 1U);
}

static void
test_bs_confidence_reject_resets_slot_without_voice_decode(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    /* Slot 1's burst A has no EMB to check (TS 102 361-1 clause 5.1.2.1): slot 2's burst B, whose burst A the
       bootstrap read, is the first burst that has one. */
    load_three_burst_stream(0, 1, 0);
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    g_voice_slot_open = 0; /* not yet qualified: a mismatching colour code is no evidence to go on */

    dmrBS(&opts, &state);

    assert(g_confidence_voice_sync_calls == 1U);
    assert(g_confidence_voice_burst_calls == 1U);
    assert(g_confidence_reset_slot_calls == 1U);
    assert(g_confidence_reset_last_slot == 1U);
    assert(g_debug_dump_calls == 0U);
    assert(g_process_mbe_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    // Burst A started the slot's superframe; the error END advanced nothing (issue #729).
    assert(g_vcrypt_start_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
    assert(g_confidence_reset_calls == 1U);
}

/* On a slot whose gate is open, one EMB naming another colour code is taken for the QR miscorrection it most likely is
   (issue #729): it counts as an EMB miss and the burst's voice still decodes, as for an undecodable EMB. */
static void
test_bs_single_colour_code_mismatch_on_open_gate_is_an_emb_miss(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_three_burst_stream(0, 1, 0);
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    g_voice_slot_open = 1;

    dmrBS(&opts, &state);

    /* Burst A has no EMB (TS 102 361-1 clause 5.1.2.1); each slot's first mismatching EMB after it is a first miss whose
       frames still decode, and only the third burst checked, a slot's second miss, resets a slot. */
    assert(g_confidence_voice_burst_calls == 3U);
    assert(g_confidence_reset_slot_calls == 1U);
    assert(g_process_mbe_calls == 9U);
}

static void
test_bs_voice_gate_closed_skips_decode_but_keeps_loop_hooks(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
    g_voice_slot_open = 0;

    dmrBS(&opts, &state);

    assert(g_confidence_voice_sync_calls == 1U);
    assert(g_confidence_voice_burst_calls == 0U); /* burst A has no EMB: the closed gate alone holds it */
    assert(g_debug_dump_calls == 0U);
    assert(g_process_mbe_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_sm_voice_sync_calls == 0U);
    assert(g_ui_redraw_calls == 1U);
    assert(g_history_calls[0] == 1U);
    assert(g_history_calls[1] == 1U);
    assert(g_current_calls[0] == 1U);
    assert(g_current_calls[1] == 1U);
    assert(g_sm_tick_calls == 1U);
}

/* A call's first bursts are held until its slot qualifies. The frames decoded after them carry their own positions in
   the superframe, not the count of frames decoded, on both slots (issue #991: -9 and -A read their keystream there). */
static void
test_bs_frames_after_held_bursts_keep_their_positions(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    new_fixture(&opts, &state);
    state->currentslot = 1; /* the bootstrap read the other slot's burst A */
    state->dmr_color_code = 16;
    static const uint8_t slots[] = {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0};
    static const uint8_t burst_a[] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    load_burst_run(slots, burst_a, sizeof(slots));
    g_voice_open_after = 3U; /* slot 2's B, slot 1's B, slot 2's C: held up to there */

    dmrBS(opts, state);

    int next[2] = {6, 6}; /* both slots decode from VC3 */
    assert(g_process_mbe_calls >= 24U);
    for (unsigned int i = 0; i < 24U; i++) {
        const uint8_t slot = g_mbe_slots[i];
        assert(slot < 2U);
        assert(g_mbe_pos[i] == next[slot]);
        next[slot]++;
    }
    assert(next[0] == 18 && next[1] == 18);
    free_fixture(opts, state);
}

static void
test_bs_bootstrap_prefetched_voice_runs_first_frame_path(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_is_tuned = 1;
    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof(opts.mbe_out_dir), "%s", "captures");
    /* No capture is open: the bootstrap opens nothing, and its first frame creates the slot 2 capture (issue #661). */
    state.currentslot = 1;
    state.dmr_color_code = 16;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    load_bootstrap_voice_stream(1);
    g_any_voice_open = 1;

    dmrBSBootstrap(&opts, &state);

    assert(g_debug_dump_calls >= 1U);
    assert(g_alg_reset_calls == 1U);
    assert(g_process_mbe_calls >= 3U);
    assert(g_sm_voice_sync_calls == 1U);
    assert(g_sm_voice_sync_calls_at_first_mbe == 1U);
    assert(g_sm_voice_sync_last_slot == 1);
    assert(g_cach_calls >= 1U);
    assert(g_late_entry_calls >= 1U);
    assert(g_open_right_calls == 0U);
    assert(g_close_right_calls >= 1U);
    assert(g_play_ss3_calls >= 1U);
    assert(state.last_vc_sync_time > 0);
    assert(state.last_vc_sync_time_m > 0.0);
}

/* Issue #575: the carrier boundary moved the carrier count while a burst was read (a replay read adopting a recorded
   retune). The burst straddles two carriers, and what it carries from the carrier left (the first AMBE frames, the EMB
   colour code, the CACH fragment that may complete a short LC) would decode after the boundary ended that carrier's
   calls: nothing in it decodes, what earlier bursts gathered goes, and the loop ends as on a sync loss, without
   reporting a decode error. */
static void
test_bs_burst_split_by_a_carrier_boundary_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_voice_burst_stream();
    g_any_voice_open = 1;
    g_boundary_at = 100U; /* AMBE frame 2's second half: the EMB and frame 1 were read before it */

    dmrBS(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(g_dibit_index == 144U);
    assert(g_process_mbe_calls == 0U);
    assert(g_confidence_voice_burst_calls == 0U);
    assert(g_cach_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_sm_voice_sync_calls == 0U);
    assert(g_debug_dump_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
    assert(g_confidence_reset_calls == 1U);
    assert(state.dmr_stereo == 0);
}

/* The same for the burst the frame sync found: its second half is read after the boundary moved. */
/* The frame sync accepted burst A with the oldest of its 90 dibits read back not the stream's (a cold start or an
   acquisition reset: dsd_state_sync_readback_invalid()). Its CACH is among them, and the CACH names the burst's slot,
   so nothing of the burst decodes: no voice sync for a slot, no frame, no CACH fragment, no late-entry fragment. Its
   second half is read past, and the loop takes the next burst. */
static void
test_bs_bootstrap_decodes_nothing_it_did_not_read_back(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_is_tuned = 1;
    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1;
    state.dmr_color_code = 16;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    load_bootstrap_voice_stream(1);
    g_any_voice_open = 1;
    dsd_state_note_sync_readback(&state, 60);

    dmrBSBootstrap(&opts, &state);

    assert(g_dibit_index >= 144U);
    assert(g_sm_voice_sync_calls == 0U);
    assert(g_process_mbe_calls == 0U);
    assert(g_cach_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_alg_reset_calls == 0U);
    assert(state.last_vc_sync_time == 0);
}

static void
test_bs_bootstrap_split_by_a_carrier_boundary_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1;
    state.dmr_color_code = 16;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    load_bootstrap_voice_stream(1);
    g_any_voice_open = 1;
    g_boundary_at = 120U;

    dmrBSBootstrap(&opts, &state);

    assert(state.carrier_seq == 1U);
    assert(g_dibit_index == 144U);
    assert(g_process_mbe_calls == 0U);
    assert(g_cach_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_play_ss3_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
    assert(g_confidence_reset_calls == 1U);
}

/* A Signal search that leaves the burst (its visit ended, or a command came), or a live read that gives up on a stalled
   input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. The burst is dropped as one the carrier
   boundary splits is: nothing in it decodes or plays, and the loop ends without reporting a decode error. */
static void
test_bs_burst_cut_by_an_input_interruption_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_voice_burst_stream();
    g_any_voice_open = 1;
    g_interrupt_at = 100U;

    dmrBS(&opts, &state);

    assert(state.input_interrupted == 1);
    assert(state.carrier_seq == 0U);
    assert(g_dibit_index == 144U);
    assert(g_process_mbe_calls == 0U);
    assert(g_confidence_voice_burst_calls == 0U);
    assert(g_cach_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_sm_voice_sync_calls == 0U);
    assert(g_debug_dump_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
    assert(state.dmr_stereo == 0);
}

/* The same for the burst the frame sync found: its live second half is cut. */
static void
test_bs_bootstrap_cut_by_an_input_interruption_is_dropped(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1;
    state.dmr_color_code = 16;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    load_bootstrap_voice_stream(1);
    g_any_voice_open = 1;
    g_interrupt_at = 120U;

    dmrBSBootstrap(&opts, &state);

    assert(state.input_interrupted == 1);
    assert(state.carrier_seq == 0U);
    assert(g_process_mbe_calls == 0U);
    assert(g_cach_calls == 0U);
    assert(g_late_entry_calls == 0U);
    assert(g_play_ss3_calls == 0U);
    assert(g_reset_blocks_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
}

/* Issue #574: the loop's end drops the audio staged for the stereo mixes, and with it each slot's fresh-media mark. The
   slot 1 burst decoded here never reached a mix (the mixes follow slot 2's bursts), and slot 2 still held a mark from
   before the loop: the first mix of the next loop, a skipped burst's with nothing decoded yet, would otherwise stamp
   audible audio for buffers that now hold zeros. A mix stamps only for the marks it takes
   (dsd_audio_dmr_mix_media_take()); the mixes themselves are stubs here. */
static void
test_bs_loop_end_discards_the_mix_media(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.floating_point = 1;
    opts.pulse_digi_rate_out = 8000;
    state.currentslot = 1; /* the bootstrap read the other slot's burst A */
    state.dmr_color_code = 16;
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
    g_any_voice_open = 1;
    g_stage_mix_media = 1;
    dsd_audio_dmr_mix_media_discard(0);
    dsd_audio_dmr_mix_media_staged(1, DSD_DMR_MIX_MEDIA_SHORT);

    dmrBS(&opts, &state);

    assert(g_process_mbe_calls == 3U);
    assert(g_play_ss3_calls == 0U);
    assert(dsd_audio_dmr_mix_media_take(0) == 0U);
    assert(dsd_audio_dmr_mix_media_take(1) == 0U);
    g_stage_mix_media = 0;
}

static int
yield_after_one_second(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    /* 4800 dibits per second; the engine's deadline hook is tested separately. */
    return g_dibit_index >= 4800U;
}

/* The queued commands that need the frame loop (issue #637): none, or from @p g_frame_loop_command_at dibits on. */
static size_t g_frame_loop_command_at = SIZE_MAX;

int
dsd_runtime_controls_need_frame_loop(const dsd_state* state) {
    (void)state;
    return g_dibit_index >= g_frame_loop_command_at;
}

static void
test_continuous_voice_yields_at_burst_boundary(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.dmr_color_code = 16;
    load_voice_burst_stream();
    DSD_MEMCPY(g_dibits + 144U, g_dibits, 144U);
    set_cach_tact_bit(144U, 1, 1);
    /* Adjacent slots carry different payloads so the stuck-dibit guard stays open. */
    g_dibits[144U + 12U + 16U] = 2U;
    g_continuous_voice = 1;
    dsd_frame_sync_hooks_set(&(dsd_frame_sync_hooks){.scan_visit_should_yield = yield_after_one_second});
    dmrBS(&opts, &state);
    assert(g_dibit_index >= 4800U && g_dibit_index < 4800U + 144U);
    assert(g_dibit_index % 144U == 0U);
    assert(g_process_mbe_calls > 0U);
    assert(g_sm_tick_calls > 1U);
    assert(g_confidence_reset_calls == 1U);
    assert(g_vcrypt_end_calls == 0U);
    assert(state.dmr_stereo == 0);
    dsd_frame_sync_hooks_set(NULL);
    g_continuous_voice = 0;
}

/* A command the frame loop must apply (a scan advance, a retune) waits only for the next burst boundary, not for the
   carrier to end (issue #637); the loop leaves as it does for a scan departure. */
static void
test_continuous_voice_yields_to_a_frame_loop_command(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.dmr_color_code = 16;
    load_voice_burst_stream();
    DSD_MEMCPY(g_dibits + 144U, g_dibits, 144U);
    set_cach_tact_bit(144U, 1, 1);
    g_dibits[144U + 12U + 16U] = 2U;
    g_continuous_voice = 1;
    g_frame_loop_command_at = 4800U;
    dmrBS(&opts, &state);
    assert(g_dibit_index >= 4800U && g_dibit_index < 4800U + 144U);
    assert(g_dibit_index % 144U == 0U);
    assert(g_process_mbe_calls > 0U);
    assert(g_vcrypt_end_calls == 0U);
    g_frame_loop_command_at = SIZE_MAX;
    g_continuous_voice = 0;
}

/* One TACT naming the slot alternation does not expect is the Hamming(7,4) miscorrection it most likely is: the burst
   stays with alternation from the bootstrap's burst (issue #729). */
static void
test_bs_one_tact_disagreement_keeps_alternation(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 1; /* the bootstrap read slot 2's burst A */
    state.dmr_color_code = 16;
    load_three_burst_stream(0, 0, 0); /* the second burst's TACT is wrong */
    g_any_voice_open = 1;

    dmrBS(&opts, &state);

    assert(g_process_mbe_calls >= 9U);
    assert(g_mbe_slots[0] == 0U);
    assert(g_mbe_slots[3] == 1U);
    assert(g_mbe_slots[6] == 0U);
}

/* A bootstrap that could not read burst A's CACH back (dsd_state_sync_readback_invalid()) names no slot, so the loop
   has none to alternate from: its first burst takes the slot its own TACT names, not the one alternation from a stale
   currentslot (a slot of before the carrier was lost) would give it. Here the stale slot is 1's, the next burst's TACT
   names slot 1 (index 0), and alternation from the stale slot would put it on slot 2. */
static void
test_bs_loop_after_an_unread_burst_a_takes_the_tact_slot(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 0; /* stale */
    state.dmr_color_code = 16;
    load_three_burst_stream(1, 0, 1);
    /* Each of the loop's bursts opens its slot's superframe (burst A), so its frames decode on the slot it is given. */
    set_sync_dibits(144U, DMR_BS_VOICE_SYNC);
    set_sync_dibits(288U, DMR_BS_VOICE_SYNC);
    for (size_t i = 0; i < 90U; i++) {
        g_bootstrap_payload[i] = g_dibits[i];
    }
    g_dibit_index = 90U;
    state.dmr_payload_p = g_bootstrap_payload + 90U;
    g_any_voice_open = 1;
    dsd_state_note_sync_readback(&state, 60);

    dmrBSBootstrap(&opts, &state);

    assert(g_process_mbe_calls >= 6U);
    assert(g_mbe_slots[0] == 0U);
    assert(g_mbe_slots[3] == 1U);
}

/* Two TACTs in a row against alternation say the alternation started wrong (the bootstrap's own TACT was miscorrected):
   it takes the TACT's slot from the second of them (issue #729). */
static void
test_bs_two_tact_disagreements_reanchor_alternation(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 0; /* wrong: the bootstrap's burst was slot 2's */
    state.dmr_color_code = 16;
    load_three_burst_stream(0, 1, 0);
    g_any_voice_open = 1;

    dmrBS(&opts, &state);

    assert(g_process_mbe_calls >= 9U);
    assert(g_mbe_slots[0] == 1U); /* one disagreement: alternation holds */
    assert(g_mbe_slots[3] == 1U); /* the second: the TACT's slot */
    assert(g_mbe_slots[6] == 0U); /* and alternation from there */
}

/* Once two TACTs confirmed alternation, two miscorrected ones in a row no longer move it: only the start may be
   corrected by the TACT (issue #729). The bursts alternate slot 2, 1, 2, 1, 2; the third's and fourth's TACTs read
   wrong. */
static void
test_bs_confirmed_alternation_ignores_two_wrong_tacts(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 0; /* the bootstrap read slot 1's burst A */
    state.dmr_color_code = 16;
    load_single_burst_stream(1, DMR_BS_VOICE_SYNC);
    static const uint8_t tact[5] = {1U, 0U, 0U, 1U, 1U}; /* bursts 3 and 4 miscorrected */
    for (size_t b = 1; b < 5U; b++) {
        g_dibits[(b * 144U) + 12U + 16U] = (uint8_t)((b % 3U) + 1U);
        g_dibits[(b * 144U) + 12U + 17U] = (uint8_t)(b & 3U);
        set_cach_tact_bit(b * 144U, 1, tact[b]);
    }
    g_any_voice_open = 1;
    g_hamming_corrects_at = 3U; /* a miscorrected TACT is one the code corrected */
    g_hamming_corrects_count = 2U;

    dmrBS(&opts, &state);

    assert(g_process_mbe_calls >= 15U);
    static const uint8_t want[5] = {1U, 0U, 1U, 0U, 1U};
    for (size_t b = 0; b < 5U; b++) {
        assert(g_mbe_slots[b * 3U] == want[b]);
    }
}

/* EMBs that decode but name another colour code are misses in a row on their slot: only an accepted EMB ends the
   streak, so the slot's second rejected EMB ends the loop as two undecodable ones do (issue #729). */
static void
test_bs_consecutive_colour_code_rejections_end_the_loop(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 1;
    state.dmr_color_code = 16;
    load_three_burst_stream(0, 1, 0);
    g_dibits[432U + 12U + 16U] = 3U; /* a fourth burst, slot 2's next */
    set_cach_tact_bit(432U, 1, 1U);
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    g_voice_slot_open = 1;

    dmrBS(&opts, &state);

    /* Slot 1's burst A has no EMB (TS 102 361-1 clause 5.1.2.1) and decodes; slot 2's burst and slot 1's next are each
       a first miss and decode; slot 2's next is its second. */
    assert(g_confidence_voice_burst_calls == 3U);
    assert(g_process_mbe_calls == 9U);
    assert(g_confidence_reset_slot_calls == 1U);
    assert(g_confidence_reset_last_slot == 1U);
}

/* Voice sync on four adjacent bursts with no voice gate open is data at the other polarity; the run counts only
   adjacent bursts, so burst A syncs a superframe apart (bursts B lost) never make one (issue #729). */
static void
test_bs_polarity_run_needs_adjacent_bursts(void) {
    static dsd_opts opts;
    static dsd_state state;
    for (int adjacent = 0; adjacent < 2; adjacent++) {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        state.currentslot = 1;
        state.dmr_color_code = 16;
        load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
        g_voice_slot_open = 0;
        state.symbol_clock = 10000U;
        /* The burst's sync field ends 90 symbols in; three runs' worth of voice syncs came before it. */
        state.dmr_voice_sync_run = 3U;
        state.dmr_voice_sync_clock = 10000U + 90U - (adjacent ? 144U : 864U);

        dmrBS(&opts, &state);

        assert(opts.inverted_dmr == (adjacent ? 1 : 0));
        if (!adjacent) {
            assert(state.dmr_voice_sync_run >= 1U && state.dmr_voice_sync_run < 4U);
        }
    }
    /* A burst adjacent on the symbol clock across a timeline break (an RTL stream flush, a rigctl peer's confirmed
       retune: issue #834) is another carrier's: the run starts over at it, and nothing flips. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    state.currentslot = 1;
    state.dmr_color_code = 16;
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
    g_voice_slot_open = 0;
    state.symbol_clock = 10000U;
    state.dmr_voice_sync_run = 3U;
    state.dmr_voice_sync_clock = 10000U + 90U - 144U;
    state.dmr_voice_sync_epoch = state.symbol_clock_epoch;
    state.symbol_clock_epoch++;
    dmrBS(&opts, &state);
    assert(opts.inverted_dmr == 0);
    assert(state.dmr_voice_sync_run >= 1U && state.dmr_voice_sync_run < 4U);
}

/* A Capacity Plus rest channel's SLCO in the first burst's CACH makes a tune that does not break the stream's timeline (to the
   channel the receiver is on), so the loop goes on, all within one dispatch (processFrame() marks it). The drop of the access
   code is applied at the retune: the publication after the retuning burst shows no colour code of the carrier left,
   and the next burst's checked colour code is the reached carrier's first, not another system on the carrier, so the
   system (the rest channel's LSN) and the identity's epoch stay, and the code stays noted when the loop ends. */
static void
test_bs_retune_in_a_burst_keeps_the_next_bursts_colour_code(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    state.currentslot = 1; /* the bootstrap read slot 2's burst A */
    state.dmr_color_code = 16;
    load_three_burst_stream(0, 1, 0);
    g_any_voice_open = 1;
    dsd_rxid_note_access(&state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    dsd_rxid_note_dmr_rest_lsn(&state, 3U);
    const uint32_t epoch = state.rx_id.epoch;
    /* The first burst is slot 1's burst A, which has no EMB (TS 102 361-1 clause 5.1.2.1): it notes nothing, and the
       carrier left's colour code is the one noted above. The next two bursts' EMBs are the carrier reached's. */
    g_burst_colour_codes[0] = 2U; /* the carrier reached */
    g_burst_colour_codes[1] = 2U;
    g_cach_retune_at = 1U;
    state.frame_dispatch_active = 1;

    dmrBS(&opts, &state);

    state.frame_dispatch_active = 0;
    assert(g_confidence_voice_burst_calls >= 2U && g_ui_redraw_calls >= 3U);
    const dsd_received_identity* after_retune = &g_published_rx_id[0];
    assert((after_retune->valid & DSD_RXID_ACCESS) == 0U);
    assert((after_retune->valid & DSD_RXID_DMR_REST_LSN) != 0U && after_retune->dmr_rest_lsn == 3U);
    for (size_t i = 1; i < 3U; i++) {
        assert((g_published_rx_id[i].valid & DSD_RXID_ACCESS) != 0U && g_published_rx_id[i].access == 2U);
    }
    assert(state.rx_id_trunk_tune_pending == 0U);
    assert((state.rx_id.valid & DSD_RXID_ACCESS) != 0U && state.rx_id.access == 2U);
    assert((state.rx_id.valid & DSD_RXID_DMR_REST_LSN) != 0U && state.rx_id.dmr_rest_lsn == 3U);
    assert(state.rx_id.epoch == epoch);
}

/* After a tune with no break in the timeline, which left the receiver on its channel or has not landed yet, the loop goes on,
   but the alternation confirmed before it goes over no data burst's TACT. */
static void
test_bs_tune_withholds_the_loop_slot(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 0U, 1U, 0U};
    static const uint8_t burst_a[6] = {1U, 1U, 0U, 0U, 0U, 0U};
    for (int tuned = 0; tuned < 2; tuned++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 16;
        load_burst_run(slots, burst_a, 6U);
        set_sync_dibits((size_t)144U * 4U, DMR_BS_DATA_SYNC);
        g_any_voice_open = 1;
        state->dmr_confidence_locked = 1U;
        g_tick_retune_at = tuned ? 3U : 0U;

        dmrBS(opts, state);

        assert(g_data_sync_calls == 1U);
        assert(g_data_sync_slot[0] == 1U);
        assert(g_data_sync_loop_slot_calls == (tuned ? 0U : 1U));
        free_fixture(opts, state);
    }
}

/* The loop ends where the stream's timeline breaks (issue #1176): the next stream's bursts begin anywhere, so nothing of the
   burst the break fell in decodes, and the loop reads no further than the first dibit past it. Three voice bursts
   come before it. The break falls before the fourth burst (the tick, or the third burst's dispatch, moved the receiver)
   or on a dibit of it. */
static void
test_bs_loop_ends_where_the_timeline_breaks(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 0U, 1U, 0U};
    /* The burst before the break is a burst A too: what is left of its sync must not stand in for the one cut. */
    static const uint8_t burst_a[6] = {1U, 1U, 1U, 1U, 0U, 0U};

    enum { NO_BREAK = -3, BY_TICK = -2, BY_DISPATCH = -1 };

    static const struct {
        size_t read_to;  /* the dibits of the fourth burst the loop reads */
        int at;          /* the dibit of it the break falls before, or one of the above */
        unsigned int as; /* its voice syncs taken for a superframe's start */
    } k_case[] = {{0U, NO_BREAK, 1U}, {0U, BY_TICK, 0U}, {0U, BY_DISPATCH, 0U}, {1U, 0, 0U},   {7U, 6, 0U},
                  {31U, 30, 0U},      {61U, 60, 0U},     {81U, 80, 0U},         {91U, 90, 1U}, {144U, 143, 1U}};

    for (size_t c = 0; c < sizeof(k_case) / sizeof(k_case[0]); c++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 5;
        load_burst_run(slots, burst_a, 6U);
        g_any_voice_open = 1;
        const int at = k_case[c].at;
        g_tick_epoch_at = at == BY_TICK ? 3U : 0U;
        g_cach_epoch_at = at == BY_DISPATCH ? 3U : 0U;
        g_epoch_at = at >= 0 ? ((size_t)144U * 3U) + (size_t)at : SIZE_MAX;

        dmrBS(opts, state);

        assert(g_confidence_reset_calls == 1U);
        assert(g_vcrypt_start_calls == 3U + k_case[c].as && g_anchor_calls == 3U + k_case[c].as);
        if (at == NO_BREAK) {
            assert(g_process_mbe_calls > 9U && state->dmr_color_code == 5 && g_ras_reset_calls == 0U);
        } else {
            assert(g_dibit_index == ((size_t)144U * 3U) + k_case[c].read_to);
            assert(g_process_mbe_calls == 9U && g_cach_calls == 3U);
            assert(g_anchor_arm_calls == (at > 48 ? 4U : 3U)); /* armed in the stream it reads */
            assert(g_reset_blocks_calls == 1U && g_ras_reset_calls == 1U);
            /* A CACH the break split names no slot: the third burst's, slot 2, stays. One read whole names slot 1. */
            assert(state->currentslot == (at >= 12 ? 0 : 1));
            assert(state->dmr_color_code == 16); /* the next stream's bursts are named by their own code */
        }
        free_fixture(opts, state);
    }
}

/* A break a data burst's dispatch leaves is seen also when that burst is the fourth in a row, which ends the loop anyway. */
static void
test_bs_break_on_the_last_data_burst_is_seen(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 0U, 1U, 0U};
    static const uint8_t burst_a[6] = {0U, 0U, 0U, 0U, 0U, 0U};
    for (int breaks = 0; breaks < 2; breaks++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 5;
        load_burst_run(slots, burst_a, 6U);
        for (size_t b = 0; b < 6U; b++) {
            set_sync_dibits(b * 144U, DMR_BS_DATA_SYNC);
        }
        g_data_epoch_at = breaks ? 4U : 0U;

        dmrBS(opts, state);

        assert(g_data_sync_calls == 4U);
        assert(g_dibit_index == (size_t)144U * 4U);
        assert(state->dmr_color_code == (breaks ? 16 : 5));
        assert(g_reset_blocks_calls == (breaks ? 1U : 0U));
        free_fixture(opts, state);
    }
}

/* Slot 1's superframe from the bootstrap's burst A through F, the loop's tenth burst: with a break between E and F, no
   burst of the next stream is taken for F, so the embedded LC the left call's B to E began is not completed. */
static void
test_bs_break_before_burst_f_completes_no_lc(void) {
    for (int breaks = 0; breaks < 2; breaks++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        DSD_MEMSET(g_dibits, 0, sizeof(g_dibits));
        reset_spies();
        state->currentslot = 0;
        state->dmr_color_code = 16;
        g_dibits[12U + 16U] = 1U;
        g_dibits[144U + 12U + 16U] = 2U;
        set_cach_tact_bit(0U, 1, 1);
        set_cach_tact_bit(144U, 1, 0);
        g_continuous_voice = 1;
        g_any_voice_open = 1;
        g_epoch_at = breaks ? (size_t)144U * 9U : SIZE_MAX;

        dmrBS(opts, state);

        g_continuous_voice = 0;
        assert((g_eb_clock != 0U) == !breaks);
        free_fixture(opts, state);
    }
}

/* The bootstrap's burst A, its read-back whole or not: a break in the half it reads live drops the burst, and one its CACH's
   dispatch leaves keeps the loop from starting on the next stream. */
static void
test_bs_bootstrap_ends_where_the_timeline_breaks(void) {
    enum { READ_BACK = 0, NOT_READ_BACK, BY_DISPATCH, CASES };

    for (int which = READ_BACK; which < CASES; which++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 1;
        state->dmr_color_code = 5;
        state->dmr_payload_p = g_bootstrap_payload + 90U;
        load_bootstrap_voice_stream(1);
        g_any_voice_open = 1;
        if (which == NOT_READ_BACK) {
            dsd_state_note_sync_readback(state, 60);
        }
        state->dmrburstL = 16; /* an MS superframe before it */
        g_epoch_at = which == BY_DISPATCH ? SIZE_MAX : 120U;
        g_cach_epoch_at = which == BY_DISPATCH ? 1U : 0U;

        dmrBSBootstrap(opts, state);

        assert(g_dibit_index == (which == BY_DISPATCH ? 144U : 121U));
        assert(g_process_mbe_calls == (which == BY_DISPATCH ? 3U : 0U));
        assert(which != BY_DISPATCH || (g_mbe_hint[0] == 17U && g_mbe_hint[1] == 16U)); /* slot 2 sounds, slot 1 not */
        assert(g_reset_blocks_calls == 1U && g_confidence_reset_calls == 1U && g_ras_reset_calls == 1U);
        assert(state->dmrburstL == 17);
        assert(g_sm_voice_sync_calls == (which == BY_DISPATCH ? 1U : 0U)); /* a dropped burst is no activity */
        assert(state->dmr_color_code == 16);
        free_fixture(opts, state);
    }
}

/* A break and an input interruption on one read. The engine settles a gap in the radio stream itself, and keeps the carrier's
   colour code and RAS evidence over it; a command or a search's yield that comes right after a break settles nothing, so the
   reader clears them. In the loop and in its bootstrap. */
static void
test_bs_break_with_an_interruption_is_settled_once(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 0U, 1U, 0U};
    static const uint8_t burst_a[6] = {1U, 1U, 0U, 1U, 0U, 0U};
    for (int which = 0; which < 4; which++) {
        const int gap = which & 1;
        const int bootstrap = which >> 1;
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 5;
        state->dmrburstL = 16;
        if (bootstrap) {
            state->dmr_payload_p = g_bootstrap_payload + 90U;
            load_bootstrap_voice_stream(1);
        } else {
            load_burst_run(slots, burst_a, 6U);
        }
        g_any_voice_open = 1;
        state->input_interrupt_reason = gap ? DSD_INTERRUPT_STREAM_GAP : DSD_INTERRUPT_SEARCH;
        g_epoch_at = bootstrap ? 120U : ((size_t)144U * 3U) + 100U;
        g_interrupt_at = g_epoch_at;

        if (bootstrap) {
            dmrBSBootstrap(opts, state);
        } else {
            dmrBS(opts, state);
        }

        assert(g_process_mbe_calls == (bootstrap ? 0U : 9U));
        assert(g_confidence_reset_calls == 1U && g_reset_blocks_calls >= 1U);
        assert(state->dmr_color_code == (gap ? 5 : 16) && g_ras_reset_calls == (gap ? 0U : 1U));
        assert(state->dmrburstL == 17);
        free_fixture(opts, state);
    }
}

/* Two TACTs received whole, on adjacent bursts, against the confirmed order: another system took the frequency over with no
   break in the stream, or a burst was lost. The loop ends before it reads the second burst, which the hunt then finds. One such
   TACT, two with an agreeing burst between them, and one beside a corrected one do not end it. */
static void
test_bs_two_whole_contrary_tacts_end_the_loop(void) {
    static const uint8_t burst_a[8] = {1U, 1U, 0U, 0U, 0U, 0U, 0U, 0U};

    static const struct {
        uint8_t slots[8];
        unsigned int corrected; /* the burst whose TACT needed a correction, from 1; 0 for none */
        size_t ends_at;         /* the burst the loop ends in, from 0; 0 for none */
    } k_case[] = {{{1U, 0U, 1U, 1U, 0U, 1U, 0U, 1U}, 0U, 4U}, /* the order turned over at the fourth burst */
                  {{1U, 0U, 1U, 1U, 1U, 0U, 1U, 0U}, 0U, 0U},
                  {{1U, 0U, 1U, 1U, 1U, 1U, 1U, 0U}, 0U, 0U},
                  {{1U, 0U, 1U, 1U, 0U, 0U, 1U, 0U}, 4U, 0U},
                  {{1U, 0U, 1U, 1U, 0U, 1U, 1U, 0U}, 5U, 0U}};

    for (size_t c = 0; c < sizeof(k_case) / sizeof(k_case[0]); c++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 5;
        load_burst_run(k_case[c].slots, burst_a, 8U);
        g_any_voice_open = 1;
        g_hamming_corrects_at = k_case[c].corrected;

        dmrBS(opts, state);

        assert(g_confidence_reset_calls == 1U);
        if (k_case[c].ends_at != 0U) {
            assert(g_dibit_index == ((size_t)144U * k_case[c].ends_at) + 12U);
            assert(g_process_mbe_calls == 3U * (unsigned int)k_case[c].ends_at);
            assert(g_reset_blocks_calls == 1U && g_ras_reset_calls == 1U && state->dmr_color_code == 16);
        } else {
            assert(g_process_mbe_calls >= 24U && g_ras_reset_calls == 0U && state->dmr_color_code == 5);
        }
        free_fixture(opts, state);
    }
}

/* A TACT received whole that contradicts the confirmed alternation: the input may have lost a burst unseen, so no data
   burst after it comes with the loop's slot, whatever agrees with the old order later (another system's burst may). */
static void
test_bs_clean_contradiction_withholds_the_loop_slot(void) {
    static const uint8_t burst_a[8] = {1U, 1U, 0U, 0U, 0U, 0U, 0U, 0U};
    static const uint8_t slots[2][8] = {{1U, 0U, 1U, 1U, 1U, 0U, 1U, 0U}, {1U, 0U, 1U, 0U, 1U, 0U, 1U, 0U}};
    for (int agrees = 0; agrees < 2; agrees++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 16;
        load_burst_run(slots[agrees], burst_a, 8U);
        g_hamming_corrects_at = 7U; /* the data burst's own TACT needs a correction, which says nothing either way */
        set_sync_dibits((size_t)144U * 6U, DMR_BS_DATA_SYNC);
        state->dmr_confidence_locked = 1U;
        g_any_voice_open = 1;

        dmrBS(opts, state);

        assert(g_data_sync_calls == 1U);
        assert(g_data_sync_loop_slot_calls == (agrees ? 1U : 0U));
        free_fixture(opts, state);
    }
}

/* A data burst comes with the loop's slot once two voice bursts of the locked system agreed with the confirmed alternation,
   and without it on less: bursts of a system the gate rejects, or of the one it was locked on before, say nothing of this one's
   slot phase (what the reader does with it: DMR_DATA_SYNC). */
static void
test_bs_data_burst_takes_the_confirmed_slot(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 0U, 0U, 0U}; /* the fifth burst's TACT is wrong */
    static const uint8_t burst_a[6] = {1U, 1U, 0U, 0U, 0U, 0U};

    enum { AGREED = 0, NO_LOCK, ONE_REJECTED, OTHER_LOCK, RELOCKED, ONE_SINCE_RELOCK, ONE_DISAGREED, CASES };

    for (int evidence = AGREED; evidence < CASES; evidence++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        state->dmr_color_code = 16;
        load_burst_run(slots, burst_a, 6U);
        set_sync_dibits((size_t)144U * 4U, DMR_BS_DATA_SYNC);
        g_any_voice_open = 1;
        g_hamming_corrects_at = 5U;
        state->dmr_confidence_locked = evidence == NO_LOCK ? 0U : 1U;
        state->dmr_confidence_color_code = evidence == OTHER_LOCK ? 3U : 0U; /* the bursts' EMBs name 0 */
        g_confidence_reject_at = evidence == ONE_REJECTED ? 1U : 0U;
        g_tick_relock_at = evidence == RELOCKED ? 4U : 0U;
        if (evidence == ONE_DISAGREED) {
            g_hamming_corrects_at =
                4U; /* the fourth burst's TACT, which names the wrong slot; the data burst's is right */
            set_cach_tact_bit((size_t)144U * 3U, 1, 1U);
            set_cach_tact_bit((size_t)144U * 4U, 1, 1U);
        }
        if (evidence == ONE_SINCE_RELOCK) {
            g_tick_relock_at = 3U;
            g_dibits[((size_t)144U * 3U) + 66U] = 2U; /* the fourth burst's EMB names colour code 9 */
            g_dibits[((size_t)144U * 3U) + 67U] = 1U;
        }

        dmrBS(opts, state);

        assert(g_data_sync_calls == 1U);
        assert(g_data_sync_slot[0] == 1U);
        assert(g_data_sync_loop_slot_calls == (evidence == AGREED ? 1U : 0U));
        free_fixture(opts, state);
    }
}

/* Voice bursts that agreed with an order the loop then left do not count for the one it took. */
static void
test_bs_reanchored_order_needs_its_own_evidence(void) {
    /* The third and fourth burst, both against it, move the order. */
    static const uint8_t slots[6] = {0U, 0U, 0U, 1U, 0U, 0U};
    static const uint8_t burst_a[6] = {1U, 0U, 0U, 0U, 0U, 0U};
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    state->currentslot = 0;
    state->dmr_color_code = 16;
    load_burst_run(slots, burst_a, 6U);
    set_sync_dibits((size_t)144U * 4U, DMR_BS_DATA_SYNC);
    g_any_voice_open = 1;
    state->dmr_confidence_locked = 1U;

    dmrBS(opts, state);

    assert(g_data_sync_calls == 1U);
    assert(g_data_sync_loop_slot_calls == 0U);
    free_fixture(opts, state);
}

/* A burst's CACH is read after its voice and, on burst F, its embedded LC: a dispatch there that moved the receiver
   leaves a CACH of the carrier left, which is dropped with the short LC fragments held before it; one that moved
   nothing hands the CACH on. Slot 1's superframe continues from the bootstrap's burst A through burst F, the loop's
   tenth burst, on a stream of two EMB bursts. */
static void
test_bs_burst_f_dispatch_that_moved_the_receiver_drops_its_cach(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    for (int moves = 0; moves < 2; moves++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_MEMSET(g_dibits, 0, sizeof(g_dibits));
        reset_spies();
        state->currentslot = 0; /* the bootstrap read slot 1's burst A */
        state->dmr_color_code = 16;
        g_dibits[12U + 16U] = 1U;
        g_dibits[144U + 12U + 16U] = 2U;
        set_cach_tact_bit(0U, 1, 1);
        set_cach_tact_bit(144U, 1, 0);
        g_continuous_voice = 1;
        g_any_voice_open = 1;
        g_eb_moves_receiver = moves;

        dmrBS(opts, state);

        g_continuous_voice = 0;
        assert(g_eb_clock != 0U);
        if (moves) {
            assert(g_cach_calls_at_eb == 0U);
            assert(state->dmr_cach_counter == 0);
        } else {
            assert(g_cach_calls_at_eb == 1U);
            assert(state->dmr_cach_counter == 2);
        }
    }
    free(state);
    free(opts);
}

/* Burst A has no EMB (TS 102 361-1 clause 5.1.2.1): on a slot still qualifying, one the colour-code check would reject
   is held like any burst A on a closed gate, and the loop goes on. Read as an EMB (a noisy A's sync field can decode as
   one: FEC_BLOCK_CODES), it ended the loop and reset the slot's qualification. */
static void
test_bs_burst_a_on_a_qualifying_slot_is_no_emb(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);

    state->currentslot = 1; /* the bootstrap read slot 2's burst A */
    state->dmr_color_code = 16;
    opts->payload = 1;
    load_three_burst_stream(0, 1, 0);
    g_confidence_result = DMR_CONFIDENCE_REJECT;
    g_voice_slot_open = 0;

    dmrBS(opts, state);

    /* Slot 1's burst A is held; slot 2's burst B is the first EMB checked, and the first rejected. Under -Z only the held
       A's frames print: a rejected burst is not held. */
    assert(g_confidence_voice_sync_calls == 1U);
    assert(g_confidence_voice_burst_calls == 1U);
    assert(g_confidence_reset_slot_calls == 1U);
    assert(g_confidence_reset_last_slot == 1U);
    assert(g_qr_calls == 1U);
    assert(g_process_mbe_calls == 0U);
    assert(g_held_frame_calls == 3U);
    free_fixture(opts, state);
}

/* On an open gate, burst A starts its slot's EMB miss streak afresh. Slot 1 (the even bursts): A, B to E, F whose EMB
   does not decode, A, then B whose EMB does not decode either: a first miss, so every burst decodes. Slot 2 (the odd
   ones): B to F, A, B, C, every EMB colour code 0. Burst A's sync field read as an EMB names colour code 2, which the
   colour-code check rejects: slot 1's second miss in a row, which ended the loop at its second A. */
static void
test_bs_burst_a_restarts_the_emb_miss_streak(void) {
    uint8_t slots[16];
    uint8_t burst_a[16];
    for (size_t k = 0; k < 16U; k++) {
        slots[k] = (uint8_t)(k & 1U);
        burst_a[k] = (uint8_t)(k == 0U || k == 12U || k == 11U);
    }
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);

    state->currentslot = 1; /* the bootstrap read slot 2's burst A */
    state->dmr_color_code = 16;
    load_burst_run(slots, burst_a, 16U);
    g_dibits[144U * 10U + 66U] = 3U; /* slot 1's F */
    g_dibits[144U * 14U + 66U] = 3U; /* slot 1's B after its second A */
    g_qr_fail_marked = 1;
    g_confidence_reject_nonzero = 1;
    g_voice_slot_open = 1;

    dmrBS(opts, state);

    assert(g_qr_marked_fails == 2U);
    assert(g_confidence_reset_slot_calls == 0U);
    assert(g_process_mbe_calls >= 48U); /* all sixteen bursts */
    free_fixture(opts, state);
}

/* The decoder state a voice burst's handling writes, compared field by field (the struct's padding is not part of its
   value): its counters and codes, then its frames and embedded signalling. */
static int
same_burst_counters(const dsd_state* a, const dsd_state* b) {
    return a->errs == b->errs && a->errs2 == b->errs2 && a->errsR == b->errsR && a->errs2R == b->errs2R
           && a->color_code == b->color_code && a->dmr_color_code == b->dmr_color_code
           && a->currentslot == b->currentslot && a->dmr_stereo == b->dmr_stereo;
}

static int
same_burst_sync(const dsd_state* a, const dsd_state* b) {
    return a->dmr_cach_counter == b->dmr_cach_counter && a->symbol_clock == b->symbol_clock
           && a->lastsynctype == b->lastsynctype && a->synctype == b->synctype
           && memcmp(a->dmr_emb_err, b->dmr_emb_err, sizeof a->dmr_emb_err) == 0;
}

static int
same_burst_frames(const dsd_state* a, const dsd_state* b) {
    return memcmp(a->s_l4, b->s_l4, sizeof a->s_l4) == 0 && memcmp(a->s_l4u, b->s_l4u, sizeof a->s_l4u) == 0
           && memcmp(a->s4_fresh, b->s4_fresh, sizeof a->s4_fresh) == 0
           && memcmp(a->dmr_embedded_signalling, b->dmr_embedded_signalling, sizeof a->dmr_embedded_signalling) == 0;
}

static int
same_burst_state(const dsd_state* a, const dsd_state* b) {
    return same_burst_counters(a, b) && same_burst_sync(a, b) && same_burst_frames(a, b);
}

/* Under -Z, a burst the closed gate holds prints its three AMBE frames as received, in order (discussion #958): they
   are the frames the vocoder would decode on an open gate. Without -Z nothing is logged, and -Z changes nothing else. */
static void
test_bs_held_burst_logs_its_frames_under_payload(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    dsd_state* state_without_payload = calloc(1, sizeof(*state_without_payload));
    assert(state_without_payload != NULL);
    static char decoded[3][4][24];

    state->currentslot = 1;
    state->dmr_color_code = 16;
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
    for (size_t i = 0; i < 108U; i += 7U) {
        g_dibits[12U + (i < 54U ? i : i + 24U)] = (uint8_t)(i & 3U); /* distinct frames, the sync field untouched */
    }
    g_voice_slot_open = 1;
    dmrBS(opts, state);
    assert(g_process_mbe_calls >= 3U);
    DSD_MEMCPY(decoded, g_mbe_frames, sizeof(decoded));

    for (int payload = 0; payload < 2; payload++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        state->currentslot = 1;
        state->dmr_color_code = 16;
        load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
        for (size_t i = 0; i < 108U; i += 7U) {
            g_dibits[12U + (i < 54U ? i : i + 24U)] = (uint8_t)(i & 3U);
        }
        g_voice_slot_open = 0;
        opts->payload = payload;
        dmrBS(opts, state);

        assert(g_process_mbe_calls == 0U);
        if (!payload) {
            assert(g_held_frame_calls == 0U);
            DSD_MEMCPY(state_without_payload, state, sizeof(*state));
            continue;
        }
        /* Burst A's frames first; the next bursts, held on the closed gate too, follow theirs. */
        assert(g_held_frame_calls >= 3U && g_held_frame_calls % 3U == 0U);
        assert(memcmp(g_held_frames, decoded, sizeof(decoded)) == 0);
        assert(same_burst_state(state, state_without_payload));
    }
    free(state_without_payload);
    free_fixture(opts, state);
}

/* The bootstrap's burst A on a closed gate: under -Z its three frames are logged as held, as the loop's are. */
static void
test_bs_bootstrap_held_burst_logs_its_frames_under_payload(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    for (int payload = 0; payload < 2; payload++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->payload = payload;
        state->currentslot = 1;
        state->dmr_color_code = 16;
        state->dmr_payload_p = g_bootstrap_payload + 90U;
        load_bootstrap_voice_stream(1);
        g_voice_slot_open = 0;

        dmrBSBootstrap(opts, state);

        assert(g_process_mbe_calls == 0U);
        assert(g_held_frame_calls == (payload ? 3U : 0U));
    }
    free_fixture(opts, state);
}

/* The loop's end clears all four AMBE error counters, both slots' (errsR was left as it was). */
static void
test_bs_loop_end_clears_every_ambe_error_counter(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);

    state->currentslot = 1;
    state->dmr_color_code = 16;
    state->errs = 3;
    state->errs2 = 4;
    state->errsR = 5;
    state->errs2R = 6;
    load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
    g_voice_slot_open = 0; /* nothing decodes, so only the loop's end touches the counters */

    dmrBS(opts, state);

    assert(state->errs == 0 && state->errs2 == 0 && state->errsR == 0 && state->errs2R == 0);
    free_fixture(opts, state);
}

/* Burst F's SB/RC takes the power value of the burst's own EMB: when that EMB did not decode, it gets none (9), not
   the power an earlier burst's EMB left. */
static void
test_bs_burst_f_without_an_emb_hands_sbrc_no_power(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    unsigned int f_qr_call = 0;
    unsigned int f_conf_call = 0;
    /* Burst F's EMB decodes; then it does not; then it decodes to a colour code the check rejects (a miss too). */
    for (int fail = 0; fail < 3; fail++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        DSD_MEMSET(g_dibits, 0, sizeof(g_dibits));
        reset_spies();
        state->currentslot = 0; /* the bootstrap read slot 1's burst A */
        state->dmr_color_code = 16;
        g_dibits[12U + 16U] = 1U;
        g_dibits[144U + 12U + 16U] = 2U;
        /* Every EMB's PI/power bit: the sync field's third dibit, high bit. */
        g_dibits[12U + 54U + 2U] = 2U;
        g_dibits[144U + 12U + 54U + 2U] = 2U;
        set_cach_tact_bit(0U, 1, 1);
        set_cach_tact_bit(144U, 1, 0);
        g_continuous_voice = 1;
        g_any_voice_open = 1;
        g_qr_fail_at = fail == 1 ? f_qr_call : 0U;
        g_confidence_reject_at = fail == 2 ? f_conf_call : 0U;

        dmrBS(opts, state);

        g_continuous_voice = 0;
        assert(g_sbrc_calls >= 1U);
        if (!fail) {
            assert(g_sbrc_first_power == 1U);
            f_qr_call = g_sbrc_first_qr_calls; /* burst F's EMB is the last decoded before its SB/RC */
            f_conf_call = g_sbrc_first_conf_calls;
            assert(f_qr_call >= 2U && f_conf_call >= 1U);
        } else {
            assert(g_sbrc_first_qr_calls == f_qr_call);
            assert(g_sbrc_first_power == 9U);
        }
    }
    free(state);
    free(opts);
}

/* ---- Issue #1123: every voice frame reaches the vocoder soft, each bit with its own confidence ---- */

/* Where each of a frame's 36 dibits came from: its dibit as the reader should decode it, and its two bits'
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

static void
live_cell(frame_source* src, int k, size_t idx) {
    src->dibit[k] = g_dibits[idx] & 3;
    src->high[k] = stream_conf_high(idx);
    src->low[k] = stream_conf_low(idx);
}

/* Stream index of dibit @p k of frame @p frame (0-2) of the burst whose CACH starts at @p start: frame 2 is split by
   the sync field, its 18th dibit read after the sync anchor is armed. */
static size_t
burst_frame_index(size_t start, int frame, int k) {
    if (frame == 0) {
        return start + 12U + (size_t)k;
    }
    if (frame == 1) {
        return k < 18 ? start + 48U + (size_t)k : start + 90U + (size_t)(k - 18);
    }
    return start + 108U + (size_t)k;
}

/* The bootstrap's frame @p frame: frame 0 and the first half of frame 1 read back from g_bootstrap_payload (high bits
   flipped when @p flip), at their soft history entries' confidences or, with @p no_soft, at full weight; the rest
   read live from stream index 90 on. */
static void
bootstrap_frame_source(int frame, int flip, int no_soft, frame_source* src) {
    for (int k = 0; k < 36; k++) {
        const size_t idx = burst_frame_index(0U, frame, k);
        if (idx >= 90U) {
            live_cell(src, k, idx);
            continue;
        }
        src->dibit[k] = (g_bootstrap_payload[idx] & 3) ^ (flip ? 2 : 0);
        src->high[k] = no_soft ? 255U : llr_conf(g_bootstrap_soft[idx].llr[0]);
        src->low[k] = no_soft ? 255U : llr_conf(g_bootstrap_soft[idx].llr[1]);
    }
}

/* The vocoder's frame @p call is @p src's, soft, cell by cell; the 24 cells the interleave never reaches are bit 0 at
   confidence 0. With @p keyed, the bits the keystream stub flipped are flipped and keep their confidences. */
static void
expect_soft_frame(unsigned int call, const frame_source* src, int keyed) {
    assert(call < 12U && call < g_process_mbe_calls);
    assert(g_mbe_is_soft[call] == 1U);
    uint8_t mapped[4][24];
    DSD_MEMSET(mapped, 0, sizeof(mapped));
    for (int k = 0; k < 36; k++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[k];
        const int high = ((src->dibit[k] >> 1) & 1) ^ (keyed && tyt_stub_flips(k, 0) ? 1 : 0);
        const int low = (src->dibit[k] & 1) ^ (keyed && tyt_stub_flips(k, 1) ? 1 : 0);
        assert(g_mbe_frames[call][map->high_row][map->high_col] == high);
        assert(g_mbe_frames[call][map->low_row][map->low_col] == low);
        assert(g_mbe_conf[call][map->high_row][map->high_col] == src->high[k]);
        assert(g_mbe_conf[call][map->low_row][map->low_col] == src->low[k]);
        mapped[map->high_row][map->high_col] = 1U;
        mapped[map->low_row][map->low_col] = 1U;
    }
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            if (mapped[row][col] == 0U) {
                assert(g_mbe_frames[call][row][col] == 0 && g_mbe_conf[call][row][col] == 0U);
            }
        }
    }
}

/* Payload dibits without a short period in @p buf's voice positions (the CACH and sync fields left alone). */
static void
fill_aperiodic_payload(uint8_t* buf, size_t start, size_t end) {
    for (size_t i = start; i < end; i++) {
        if (i < 66U || i >= 90U) {
            buf[i] = (uint8_t)((i * 7U + i / 5U + 1U) & 3U);
        }
    }
}

/* Every read-back entry with two different confidences, one of them 0 (an erasure, which stays 0), one beyond 255
   and one at INT16_MIN (both 255). */
static void
seed_bootstrap_soft_bits(void) {
    DSD_MEMSET(g_bootstrap_soft, 0, sizeof(g_bootstrap_soft));
    for (size_t i = 0; i < 90U; i++) {
        g_bootstrap_soft[i].llr[0] = (int16_t)((i & 1U) != 0U ? -(int)(20U + i) : (int)(20U + i));
        g_bootstrap_soft[i].llr[1] = (int16_t)((i & 2U) != 0U ? (int)(250U - i) : -(int)(250U - i));
    }
    g_bootstrap_soft[20].llr[0] = 0;
    g_bootstrap_soft[31].llr[1] = 300;
    g_bootstrap_soft[50].llr[0] = INT16_MIN;
}

/* A burst the loop reads: its three frames, frame 2 across the sync field, each bit at the confidence the soft reader
   gave it, the TYT keystream's flips on the bits with their confidences kept. */
static void
test_bs_loop_frames_carry_each_bits_confidence(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    for (int keyed = 0; keyed < 2; keyed++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        load_single_burst_stream(0, DMR_BS_VOICE_SYNC);
        uint8_t burst[144];
        DSD_MEMCPY(burst, g_dibits, sizeof(burst));
        fill_aperiodic_payload(burst, 12U, 144U);
        burst[12U + 16U] = 1U; /* not the redundant carrier */
        DSD_MEMCPY(g_dibits, burst, sizeof(burst));
        state->currentslot = 1; /* the bootstrap read the other slot's burst A */
        state->dmr_color_code = 16;
        state->tyt_bp = keyed;
        g_tyt_flips = keyed;

        dmrBS(opts, state);

        assert(g_mbe_hard_calls == 0U);
        assert(g_mbe_soft_calls == g_process_mbe_calls && g_mbe_soft_calls >= 3U);
        for (int f = 0; f < 3; f++) {
            frame_source src;
            for (int k = 0; k < 36; k++) {
                live_cell(&src, k, burst_frame_index(0U, f, k));
            }
            expect_soft_frame((unsigned int)f, &src, keyed);
        }
    }
    free_fixture(opts, state);
}

/* The bootstrap's burst A: frame 1 and the first half of frame 2 read back, each bit at its soft history entry's
   confidences, the rest read live at the soft reader's. Inverted, the read-back dibits (stored at the received
   polarity) have their high bits flipped and the confidences stay; the live ones the digitizer already corrected.
   Without a soft history, or one short of the read-back's 90 dibits, the read-back cells weigh 255. */
static void
test_bs_bootstrap_frames_carry_each_bits_confidence(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    for (int inverted = 0; inverted < 2; inverted++) {
        for (int history = 0; history < 3; history++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            DSD_MEMSET(state, 0, sizeof(*state));
            load_bootstrap_voice_stream(1);
            for (size_t i = 12U; i < 66U; i++) {
                g_bootstrap_payload[i] = (int)((i * 5U + i / 3U) & 3U);
            }
            fill_aperiodic_payload(g_dibits, 90U, 144U);
            if (inverted) {
                for (size_t i = 0; i < 90U; i++) {
                    g_bootstrap_payload[i] ^= 2;
                }
            }
            seed_bootstrap_soft_bits();
            opts->inverted_dmr = inverted;
            state->currentslot = 1;
            state->dmr_color_code = 16;
            state->dmr_payload_p = g_bootstrap_payload + 90U;
            if (history < 2) {
                state->dmr_soft_buf = g_bootstrap_soft;
                state->dmr_soft_p = g_bootstrap_soft + (history == 0 ? 90 : 89);
            }

            dmrBSBootstrap(opts, state);

            assert(g_mbe_hard_calls == 0U);
            assert(g_mbe_soft_calls == g_process_mbe_calls && g_mbe_soft_calls >= 3U);
            for (int f = 0; f < 3; f++) {
                frame_source src;
                bootstrap_frame_source(f, inverted, history != 0, &src);
                expect_soft_frame((unsigned int)f, &src, 0);
            }
        }
    }
    free_fixture(opts, state);
}

/* The calls of a reception that ended on a break or a lost slot order end with it. A loop that ends otherwise, or where
   the engine settles the calls, leaves them, and so does a break under which the tuner stayed on the carrier: an RTL stream
   flushes for a grant on it and for a PPM correction. */
static void
test_bs_ended_reception_ends_its_calls(void) {
    static const uint8_t contrary[6] = {1U, 0U, 1U, 1U, 0U, 1U};
    static const uint8_t in_order[6] = {1U, 0U, 1U, 0U, 1U, 0U};
    static const uint8_t burst_a[6] = {1U, 1U, 0U, 0U, 0U, 0U};

    enum {
        ORDER_LOST = 0,
        ORDER_LOST_ON_TUNER,
        ORDER_LOST_UNLOCKED,
        ORDER_LOST_UNPROVEN,
        BROKEN,
        TUNER_MOVED,
        RIG_MOVED,
        REPLAY_BEGAN_AGAIN,
        TUNER_STAYED,
        RIG_STAYED,
        STREAM_GAP,
        INPUT_ENDS,
        CASES
    };

    for (int which = ORDER_LOST; which < CASES; which++) {
        dsd_opts* opts;
        dsd_state* state;
        new_fixture(&opts, &state);
        state->currentslot = 0;
        load_burst_run(which <= ORDER_LOST_UNPROVEN ? contrary : in_order, burst_a, 6U);
        g_any_voice_open = 1;
        /* Unlocked, the loss ends a DMR call, not another protocol's: the TACTs may be a false sync's. */
        state->dmr_confidence_locked = which == ORDER_LOST_UNLOCKED || which == ORDER_LOST_UNPROVEN ? 0U : 1U;
        g_active_protocol = which == ORDER_LOST_UNPROVEN ? DSD_SYNC_YSF_POS : DSD_SYNC_DMR_BS_VOICE_POS;
        if (which == ORDER_LOST_ON_TUNER) {
            g_active_protocol = DSD_SYNC_NONE; /* locked, it ends one a sync loss ended too, which could be reopened */
        }
        const int broken = which >= BROKEN && which <= STREAM_GAP;
        g_epoch_at = broken ? (size_t)144U * 4U : SIZE_MAX;
        if (which == ORDER_LOST_ON_TUNER || (which >= TUNER_MOVED && which <= RIG_STAYED)) {
            opts->audio_in_type = AUDIO_IN_RTL;
            opts->rtlsdr_center_freq = 450000000U; /* asked for: says nothing of where the tuner is */
            g_applied_hz = 450000000U;
            DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "%s",
                         which == REPLAY_BEGAN_AGAIN ? "iqreplay" : "rtl:0:450M");
            g_epoch_moves_tuner = which == TUNER_MOVED;
            opts->use_rigctl = which == RIG_MOVED || which == RIG_STAYED ? 1 : 0; /* the dongle stays on the rig's IF */
            g_epoch_moves_rig = which == RIG_MOVED;
        }
        if (which == STREAM_GAP) {
            state->input_interrupt_reason = DSD_INTERRUPT_STREAM_GAP;
            g_interrupt_at = g_epoch_at;
        }

        g_follow_at = which == ORDER_LOST_ON_TUNER ? (size_t)144U * 2U
                                                   : SIZE_MAX; /* in flight yet: says nothing of the takeover */

        dmrBS(opts, state);

        assert(state->dmr_lane_voice_held == g_reception_ends); /* a direct-mode call may come next */
        assert(g_reception_ends == (which <= REPLAY_BEGAN_AGAIN && which != ORDER_LOST_UNPROVEN ? 1U : 0U)
               && g_orphan_flushes == g_reception_ends);
        assert(g_followed_since == (which == TUNER_MOVED));
        free_fixture(opts, state);
    }
}

/* An input interruption inside a CACH leaves erasures, whose constant dibits can read as a TACT received whole: after one real
   TACT against the order it is no second one, and the reception goes on being the carrier's. */
static void
test_bs_cut_cach_is_no_contrary_tact(void) {
    static const uint8_t slots[6] = {1U, 0U, 1U, 1U, 1U, 0U};
    static const uint8_t burst_a[6] = {1U, 1U, 0U, 0U, 0U, 0U};
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    state->currentslot = 0;
    state->dmr_color_code = 5;
    load_burst_run(slots, burst_a, 6U);
    set_cach_tact_bit((size_t)144U * 4U, 1, 0U); /* the fifth burst's, against the order too, but cut */
    g_any_voice_open = 1;
    state->input_interrupt_reason = DSD_INTERRUPT_YIELD;
    g_interrupt_at = (size_t)144U * 4U;

    dmrBS(opts, state);

    assert(g_dibit_index == (size_t)144U * 5U); /* the cut burst is read past, as on a sync loss */
    assert(g_process_mbe_calls == 12U && g_reset_blocks_calls == 1U);
    assert(state->dmr_color_code == 5 && g_ras_reset_calls == 0U);
    free_fixture(opts, state);
}

/* Nor does a cut CACH name a slot while the order is not confirmed: the slot stays the one the bootstrap named. */
static void
test_bs_cut_cach_names_no_slot(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    state->currentslot = 1;
    state->dmr_color_code = 5;
    load_three_burst_stream(0, 1, 0);
    g_any_voice_open = 1;
    state->input_interrupt_reason = DSD_INTERRUPT_YIELD;
    g_interrupt_at = 5U;

    dmrBS(opts, state);

    assert(state->currentslot == 1 && g_process_mbe_calls == 0U);
    assert(state->dmr_color_code == 5);
    free_fixture(opts, state);
}

/* The end of the loop throws both slots' staged audio away, so neither slot's burst hint may go on saying voice: the mixer's
   slot preference would play the silence left over the other slot's next call. A data burst's hint says what it did. */
static void
test_bs_loop_end_leaves_no_voice_hint(void) {
    dsd_opts* opts;
    dsd_state* state;
    new_fixture(&opts, &state);
    state->currentslot = 1;
    state->dmr_color_code = 16;
    load_three_burst_stream(0, 1, 0);
    g_any_voice_open = 1;

    dmrBS(opts, state);

    assert(g_process_mbe_calls >= 6U); /* voice on both slots */
    assert(state->dmrburstL == 17 && state->dmrburstR == 17);

    state->currentslot = 0;
    state->dmrburstL = 9;
    load_single_burst_stream(1, DMR_BS_VOICE_SYNC);
    g_any_voice_open = 1;
    g_epoch_at = 144U;

    dmrBS(opts, state);

    assert(g_process_mbe_calls == 3U); /* slot 2's burst A alone */
    assert(state->dmrburstL == 9 && state->dmrburstR == 17);
    free_fixture(opts, state);
}

int
main(void) {
    dsd_decode_clock_use_test(1234567890ULL);
    test_continuous_voice_yields_at_burst_boundary();
    test_bs_voice_sync_refreshes_when_trunk_tuned();
    test_bs_voice_burst_disarms_its_slots_mbc();
    test_bs_rejected_voice_does_not_hold_the_channel();
    test_mono_lane_slot_proof();
    test_bs_slot2_voice_routes_right_channel_and_post_skip_hooks();
    test_bs_slot2_voice_integer_output_uses_ss3_playback();
    test_bs_data_sync_closes_slot_file_and_resets_error_state();
    test_bs_buffered_data_bursts_are_a_frame_apart();
    test_bs_confidence_reject_resets_slot_without_voice_decode();
    test_bs_single_colour_code_mismatch_on_open_gate_is_an_emb_miss();
    test_bs_voice_gate_closed_skips_decode_but_keeps_loop_hooks();
    test_bs_frames_after_held_bursts_keep_their_positions();
    test_bs_burst_a_on_a_qualifying_slot_is_no_emb();
    test_bs_burst_a_restarts_the_emb_miss_streak();
    test_bs_held_burst_logs_its_frames_under_payload();
    test_bs_bootstrap_held_burst_logs_its_frames_under_payload();
    test_bs_loop_end_clears_every_ambe_error_counter();
    test_bs_burst_f_without_an_emb_hands_sbrc_no_power();
    test_bs_bootstrap_prefetched_voice_runs_first_frame_path();
    test_bs_burst_split_by_a_carrier_boundary_is_dropped();
    test_bs_bootstrap_split_by_a_carrier_boundary_is_dropped();
    test_bs_bootstrap_decodes_nothing_it_did_not_read_back();
    test_bs_loop_after_an_unread_burst_a_takes_the_tact_slot();
    test_bs_burst_cut_by_an_input_interruption_is_dropped();
    test_bs_bootstrap_cut_by_an_input_interruption_is_dropped();
    test_bs_loop_end_discards_the_mix_media();
    test_bs_one_tact_disagreement_keeps_alternation();
    test_bs_two_tact_disagreements_reanchor_alternation();
    test_bs_confirmed_alternation_ignores_two_wrong_tacts();
    test_bs_consecutive_colour_code_rejections_end_the_loop();
    test_bs_polarity_run_needs_adjacent_bursts();
    test_bs_retune_in_a_burst_keeps_the_next_bursts_colour_code();
    test_bs_tune_withholds_the_loop_slot();
    test_bs_loop_ends_where_the_timeline_breaks();
    test_bs_break_on_the_last_data_burst_is_seen();
    test_bs_break_before_burst_f_completes_no_lc();
    test_bs_bootstrap_ends_where_the_timeline_breaks();
    test_bs_break_with_an_interruption_is_settled_once();
    test_bs_two_whole_contrary_tacts_end_the_loop();
    test_bs_ended_reception_ends_its_calls();
    test_bs_cut_cach_is_no_contrary_tact();
    test_bs_cut_cach_names_no_slot();
    test_bs_loop_end_leaves_no_voice_hint();
    test_bs_clean_contradiction_withholds_the_loop_slot();
    test_bs_data_burst_takes_the_confirmed_slot();
    test_bs_reanchored_order_needs_its_own_evidence();
    test_bs_burst_f_dispatch_that_moved_the_receiver_drops_its_cach();
    test_bs_loop_frames_carry_each_bits_confidence();
    test_bs_bootstrap_frames_carry_each_bits_confidence();
    reset_spies();
    test_continuous_voice_yields_to_a_frame_loop_command();
    dsd_decode_clock_use_system();
    printf("DMR BS sync times: OK\n");
    return 0;
}

// NOLINTEND(performance-no-int-to-ptr)
