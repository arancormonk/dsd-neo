// SPDX-License-Identifier: GPL-3.0-or-later

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/symbol_anchor.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>

#include <dsd-neo/protocol/nxdn/nxdn_deperm.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/protocol/nxdn/nxdn_voice.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "nxdn_confirm.h"
#include "nxdn_internal.h"

#ifdef LIMAZULUTWEAKS
#include <dsd-neo/core/keyring.h>

/* The LimaZulu tweak's key load (NXDN_FRAME_ROUTING_LZ): no key for the frequency's hash here. */
int
keyring_load_scalar_key(dsd_state* state, int slot, int key_id) {
    (void)state;
    (void)slot;
    (void)key_id;
    return 0;
}
#endif

static dsd_opts g_opts;
static dsd_state g_state;
static int g_lfsr_calls;
static int g_sacch_calls;
static int g_scch_calls;
static int g_cac_calls;
static int g_facch_calls;
static int g_facch_part_mask;
static int g_facch2_calls;
static int g_udch_calls;
static int g_facch3_calls;
static int g_udch2_calls;
static int g_sacch2_calls;
static int g_pich_tch_calls;
static int g_voice_calls;
static int g_last_voice;
static uint8_t g_dibit_stream[182];
static uint8_t g_dibit_reliab_stream[182];
/* The magnitudes of each stream dibit's two LLRs ([0] the high bit's, [1] the low bit's), signed by its bits. Set apart
   from g_dibit_reliab_stream, the dibit's shared value, so what reaches a decoder names which one it took. */
static int16_t g_dibit_llr_stream[182][2];
/* The per-bit confidences the last nxdn_voice() call was handed, and whether it was handed any. */
static uint8_t g_voice_bit_reliab[182][2];
static int g_voice_bit_reliab_given;
static size_t g_dibit_stream_pos;
/* The read that adopts a retune its capture recorded, where the carrier boundary moves the carrier count
   (dsd_engine_carrier_boundary(), issue #575); SIZE_MAX for none. */
static size_t g_boundary_at = SIZE_MAX;
/* The read a Signal search's yield (or a stalled live read) interrupts: getSymbol() records the interruption there and
   stands erasures in for every symbol after it; SIZE_MAX for none. */
static size_t g_interrupt_at = SIZE_MAX;
static uint8_t g_last_sacch_bit;
static uint8_t g_last_sacch_reliab;
static uint8_t g_last_facch_bit;
static uint8_t g_last_facch_reliab;
static uint8_t g_last_cac_bit;
static uint8_t g_last_cac_reliab;
static dsd_nxdn_variant g_active_nxdn_variant;
static char g_last_frame_type[16];
/* The frame channel each channel decoder saw while it ran (dsd_state::nxdn_frame_channel). */
static int g_cac_frame_channel;
static int g_facch_frame_channel;
static int g_sacch_frame_channel;
/* The sync anchor's calls (issue #834): where the recording for the next FSW was armed, and the word named. */
static int g_hunt_arm_calls;
static size_t g_hunt_arm_at;
static int g_note_calls;
static char g_note_word[DSD_SYMBOL_ANCHOR_MAX_SYMS + 1];
/* The FSW's move settled (dsd_symbol_settle_nxdn_sync_anchor()): calls, the LICH verdict and the dibit it came at, and
   what the stub answers; the slicer warm-started from the LICH: calls, the symbols and the dibit it came at. */
static int g_settle_calls;
static int g_settle_lich_ok;
static size_t g_settle_at;
static int g_settle_answer;
static int g_lich_warm_calls;
static int g_lich_warm_len;
static size_t g_lich_warm_at;

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* label, unsigned long long got, unsigned long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %llu want %llu\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_string(const char* label, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", label, got, want);
        return 1;
    }
    return 0;
}

/* What each stubbed channel decoder reports about its CRC, standing in for the real
 * decoders' verdicts. A frame proves itself the same way here as on the air: one strong
 * CRC, or two frames running of a short one (issue #398). */
static int g_stub_sacch_ok;
static int g_stub_scch_ok;
static int g_stub_cac_ok;
static int g_stub_facch_ok;
/* The CAC that makes the eleventh failure in a row: the real deperm resets the sync state, synctype included. */
static int g_stub_cac_resets_sync;
/* The SCCH's message retunes the receiver (a busy repeater message followed, a preemption): the tune's result, or
   -1 for no tune. */
static int g_stub_scch_tune = -1;
/* The SCCH stub's content is not defined by TS 1-E (nxdn_scch_content_valid(): it marks the frame's SCCH invalid). */
static int g_stub_scch_invalid;
/* The SCCH stub places the scrambler register at this frame's start, as a verified SCCH does (0: no). */
static unsigned long long g_stub_scch_places_register;
static int g_positioned_part = -1;
static unsigned g_positioned_cipher;
static int g_placements; /* nxdn_prepare_sacch_payload_seed() calls */
/* The superframe position + 1 a verified SCCH of the stub gives (1: the first frame; 4: structure 00). */
static uint8_t g_stub_scch_part;
/* A checked superframe SACCH's VCALL selects Scramble after the SACCH placed the register (its last segment). */
static int g_stub_sacch_selects_scramble;
/* The FACCH1 is a control channel's CCH_INFO: a Type-C site (as dsd_nxdn_note_type_c() notes it). */
static int g_stub_facch_notes_type_c;
/* The FACCH1 is a VCALL selecting Scramble (nxdn_cipher_observe() as a checked VCALL applies it). */
static int g_stub_facch_selects_scramble;
/* The FACCH1 is a VCALL selecting DES and its VCALL_IV (NXDN_decode_VCALL_IV(): the IV in the working register). */
static unsigned long long g_stub_facch_delivers_iv;
/* The FACCH1 is a VCALL whose key ID loads another Scramble key (R). */
static unsigned long long g_stub_facch_loads_key;
/* The DCR SACCH2 is a first block, which resets the scrambler register (nxdn_update_sacch2_identity_state()). */
static int g_stub_sacch2_resets_register;
/* Whether the FACCH1 decoder read the Type-D layout (dsd_state::nxdn_frame_type_d). */
static int g_facch_type_d;
/* What the 0x48 reading's checks say (nxdn_lich48_resolve(); the real one is tested in NXDN_DEPERM_PRIMITIVES), and
   how often a frame asked. */
static nxdn_lich48_reading g_stub_lich48;
/* The commits of the decodes a 0x48 reading kept (nxdn_frame.c commits them instead of decoding the fields again). */
static int g_facch2_commits;
static int g_sacch2_commits;
static int g_pich_tch_commits;
static int g_lich48_resolve_calls;
/* Where the last reading kept its decodes, and whether each commit handed on exactly those (its trellis, CRC and
   check), not a decode of its own. */
static const nxdn_lich48_probe* g_lich48_probe;
static int g_commits_from_other_decodes;

static dsd_trunk_tune_result
stub_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    (void)request_id;
    return (dsd_trunk_tune_result)g_stub_scch_tune;
}

static void
nxdn_stub_note_crc(dsd_state* state, int crc_ok, nxdn_evidence evidence) {
    if (crc_ok) {
        nxdn_confirm_note_evidence(state, evidence);
    }
}

static void
reset_state(void) {
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
    g_lfsr_calls = 0;
    g_sacch_calls = 0;
    g_scch_calls = 0;
    g_cac_calls = 0;
    g_facch_calls = 0;
    g_facch_part_mask = 0;
    g_facch2_calls = 0;
    g_udch_calls = 0;
    g_facch3_calls = 0;
    g_udch2_calls = 0;
    g_sacch2_calls = 0;
    g_pich_tch_calls = 0;
    g_voice_calls = 0;
    g_last_voice = 0;
    /* Existing cases are about routing, not the confirmation gate: give them a frame whose
     * FACCH checks out, which is what a real transmission looks like. */
    g_stub_sacch_ok = 0;
    g_stub_scch_ok = 0;
    g_stub_cac_ok = 1;
    g_stub_facch_ok = 1;
    g_stub_cac_resets_sync = 0;
    g_stub_scch_tune = -1;
    g_stub_scch_invalid = 0;
    g_stub_scch_places_register = 0ULL;
    g_positioned_part = -1;
    g_positioned_cipher = 0U;
    g_placements = 0;
    g_stub_scch_part = 1U;
    g_stub_sacch_selects_scramble = 0;
    g_stub_facch_notes_type_c = 0;
    g_stub_facch_selects_scramble = 0;
    g_stub_facch_delivers_iv = 0ULL;
    g_stub_facch_loads_key = 0ULL;
    g_stub_sacch2_resets_register = 0;
    g_facch_type_d = -1;
    g_stub_lich48 = NXDN_LICH48_FACCH2;
    g_lich48_resolve_calls = 0;
    g_facch2_commits = 0;
    g_sacch2_commits = 0;
    g_pich_tch_commits = 0;
    g_lich48_probe = NULL;
    g_commits_from_other_decodes = 0;
    DSD_MEMSET(g_dibit_stream, 0, sizeof(g_dibit_stream));
    DSD_MEMSET(g_dibit_reliab_stream, 255, sizeof(g_dibit_reliab_stream));
    g_dibit_stream_pos = 0U;
    g_boundary_at = SIZE_MAX;
    g_interrupt_at = SIZE_MAX;
    g_last_sacch_bit = 0;
    g_last_sacch_reliab = 0;
    g_last_facch_bit = 0;
    g_last_facch_reliab = 0;
    g_last_cac_bit = 0;
    g_last_cac_reliab = 0;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_NONE;
    g_last_frame_type[0] = '\0';
    g_cac_frame_channel = -1;
    g_facch_frame_channel = -1;
    g_sacch_frame_channel = -1;
    g_hunt_arm_calls = 0;
    g_hunt_arm_at = 0U;
    g_note_calls = 0;
    g_note_word[0] = '\0';
    g_settle_calls = 0;
    g_settle_lich_ok = -1;
    g_settle_at = 0U;
    g_settle_answer = 0;
    g_lich_warm_calls = 0;
    g_lich_warm_len = 0;
    g_lich_warm_at = 0U;
}

void
dsd_symbol_arm_hunt_sync_anchor(dsd_state* state) {
    (void)state;
    g_hunt_arm_calls++;
    g_hunt_arm_at = g_dibit_stream_pos;
}

void
dsd_symbol_note_nxdn_sync_anchor(const dsd_opts* opts, dsd_state* state, const char* fsw_dibits) {
    (void)opts;
    (void)state;
    g_note_calls++;
    DSD_SNPRINTF(g_note_word, sizeof(g_note_word), "%.*s", DSD_SYMBOL_ANCHOR_NXDN_FSW_SYMBOLS, fsw_dibits);
}

int
dsd_symbol_settle_nxdn_sync_anchor(dsd_state* state, int lich_ok) {
    (void)state;
    g_settle_calls++;
    g_settle_lich_ok = lich_ok;
    g_settle_at = g_dibit_stream_pos;
    return g_settle_answer;
}

dsd_warm_start_result_t
dsd_sync_widen_thresholds_outer_only(const dsd_opts* opts, dsd_state* state, int sync_len) {
    (void)opts;
    (void)state;
    g_lich_warm_calls++;
    g_lich_warm_len = sync_len;
    g_lich_warm_at = g_dibit_stream_pos;
    return DSD_WARM_START_OK;
}

void
LFSRN(const char* buffer_in, char* buffer_out, dsd_state* state) {
    (void)buffer_in;
    (void)buffer_out;
    g_lfsr_calls++;
    state->nxdn_payload_mi++;
}

void
nxdn_descramble_with_seed(uint8_t dibits[], int len, uint16_t seed) {
    (void)dibits;
    (void)len;
    (void)seed;
}

int
getDibitSoft(dsd_opts* opts, dsd_state* state, dsd_dibit_soft_t* out_soft) {
    (void)opts;
    if (g_dibit_stream_pos == g_boundary_at && state != NULL) {
        state->carrier_seq++;
    }
    if (g_dibit_stream_pos == g_interrupt_at && state != NULL) {
        state->input_interrupted = 1;
    }
    uint8_t dibit = 0U;
    uint8_t reliab = 255U;
    if (g_dibit_stream_pos < (sizeof(g_dibit_stream) / sizeof(g_dibit_stream[0]))) {
        dibit = g_dibit_stream[g_dibit_stream_pos];
        reliab = g_dibit_reliab_stream[g_dibit_stream_pos];
        g_dibit_stream_pos++;
    }
    if (out_soft != NULL) {
        DSD_MEMSET(out_soft, 0, sizeof(*out_soft));
        out_soft->reliability = reliab;
        if (g_dibit_stream_pos > 0U && g_dibit_stream_pos <= (sizeof(g_dibit_stream) / sizeof(g_dibit_stream[0]))) {
            const size_t at = g_dibit_stream_pos - 1U;
            out_soft->llr[0] = (int16_t)((dibit & 2U) ? g_dibit_llr_stream[at][0] : -g_dibit_llr_stream[at][0]);
            out_soft->llr[1] = (int16_t)((dibit & 1U) ? g_dibit_llr_stream[at][1] : -g_dibit_llr_stream[at][1]);
        }
    }
    return dibit;
}

dsd_nxdn_variant
dsd_frame_sync_active_nxdn_variant(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_active_nxdn_variant;
}

void
printFrameSync(const dsd_opts* opts, const dsd_state* state, const char* frametype, int offset,
               const char* modulation) {
    (void)opts;
    (void)state;
    (void)offset;
    (void)modulation;
    DSD_SNPRINTF(g_last_frame_type, sizeof(g_last_frame_type), "%s", frametype);
}

/* The capture opener of the revision before issue #661, kept so this harness also links and runs against it: the
   first frame written creates the capture now, so a voice frame opens nothing here. */
// NOLINTNEXTLINE(misc-use-internal-linkage): main's dispatcher links against this stub.
void openMbeOutFile(dsd_opts* opts, dsd_state* state);

void
openMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    opts->mbe_out_f = stdout;
}

void
closeMbeOutFile(dsd_opts* opts, dsd_state* state) {
    (void)state;
    opts->mbe_out_f = NULL;
}

/* NXDN closes only its own capture (issue #661). The owner filter itself is tested in CORE_MBE_FILE_IO; the capture
   here is an NXDN one, so a close named for any other protocol leaves it open, as the real filter would. */
void
dsd_mbe_out_close_protocol(dsd_opts* opts, dsd_state* state, int slot_mask, int synctype) {
    if (DSD_SYNC_IS_NXDN(synctype) && (slot_mask & DSD_MBE_OUT_SLOT1) != 0 && opts->mbe_out_f != NULL) {
        closeMbeOutFile(opts, state);
    }
}

/* A decoded field or FACCH1 half whose CRC passed (@p ok) or failed. */
static nxdn_field_decode
stub_field(int ok) {
    nxdn_field_decode out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.crc = ok ? 0U : 1U;
    return out;
}

nxdn_field_decode
nxdn_sacch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]) {
    g_last_sacch_bit = bits[0];
    g_last_sacch_reliab = reliab[0];
    return stub_field(g_stub_sacch_ok);
}

nxdn_channel_result
nxdn_handle_sacch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint8_t crc,
                  uint8_t check) {
    (void)opts;
    (void)trellis_buf;
    (void)m_data;
    nxdn_channel_result result = {0};
    const int ok = crc == check;
    nxdn_stub_note_crc(state, ok, NXDN_EVIDENCE_WEAK);
    if (ok && g_stub_scch_places_register != 0ULL) {
        /* A checked superframe SACCH (nxdn_handle_sacch_superframe()) gives its position to the frame, placing nothing
           itself: the first segment, or the fourth, which completes a VCALL selecting Scramble. */
        const int part = g_stub_sacch_selects_scramble ? 3 : 0;
        result.seed_part = (uint8_t)(part + 1); /* the position only: the frame places the register */
        if (g_stub_sacch_selects_scramble) {
            state->nxdn_cipher_type = 1U;
        }
    }
    g_sacch_calls++;
    g_sacch_frame_channel = state->nxdn_frame_channel;
    return result;
}

nxdn_field_decode
nxdn_scch_decode_soft(const uint8_t bits[60], const uint8_t reliab[60]) {
    (void)bits;
    (void)reliab;
    return stub_field(g_stub_scch_ok);
}

nxdn_channel_result
nxdn_scch_commit(dsd_opts* opts, dsd_state* state, const nxdn_field_decode* scch, uint8_t direction) {
    nxdn_channel_result result = {0};
    const int ok = scch->crc == scch->check;
    /* Content TS 1-E does not define is no evidence (nxdn_scch_commit()). */
    nxdn_stub_note_crc(state, ok && !g_stub_scch_invalid, NXDN_EVIDENCE_WEAK);
    g_scch_calls++;
    if (ok && g_stub_scch_invalid) {
        result.scch_invalid = 1U;
    }
    if (ok && g_stub_scch_places_register != 0ULL) {
        result.seed_part = g_stub_scch_part; /* a verified SCCH: the first frame unless a test names another */
    }
    if (g_stub_scch_tune >= 0) {
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = stub_tune_to_freq});
        (void)dsd_trunk_tuning_hook_tune_to_freq(opts, state, 938512500L, 0, NULL);
        dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    }
    g_facch_part_mask |= (int)direction << 8;
    return result;
}

/* The positioning a verified SCCH's frame position asks for (nxdn_deperm.c): here the register value the test names,
   recorded with the frame position and the cipher the frame chose by then. */
void
nxdn_prepare_sacch_payload_seed(dsd_state* state, int part_of_frame) {
    g_positioned_part = part_of_frame;
    g_positioned_cipher = state->nxdn_cipher_type;
    g_placements++;
    state->nxdn_payload_mi = g_stub_scch_places_register;
}

void
nxdn_deperm_cac_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[300], const uint8_t reliab[300]) {
    (void)opts;
    nxdn_stub_note_crc(state, g_stub_cac_ok, NXDN_EVIDENCE_STRONG);
    if (g_stub_cac_resets_sync) {
        state->synctype = DSD_SYNC_NONE;
    }
    g_cac_calls++;
    g_cac_frame_channel = state->nxdn_frame_channel;
    g_last_cac_bit = bits[0];
    g_last_cac_reliab = reliab[0];
}

/* The ends of NXDN's voice that the frame decoder reported (dsd_mbe_end_voice()). */
static int g_voice_ends;

void
dsd_mbe_end_voice(dsd_state* state, int slot, dsd_voice_protocol owner) {
    (void)state;
    g_voice_ends += slot == 0 && owner == DSD_VOICE_PROTOCOL_NXDN;
}

/* The stub's checked FACCH1 is a release (nxdn_note_voice_end()). */
static int g_stub_facch_releases;

nxdn_facch1_decode
nxdn_facch1_decode_soft(const uint8_t bits[144], const uint8_t reliab[144]) {
    nxdn_facch1_decode out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.crc = g_stub_facch_ok ? 0U : 1U;
    g_last_facch_bit = bits[0];
    g_last_facch_reliab = reliab[0];
    return out;
}

/* A FACCH1 the stub makes a CCH_INFO says Type-C (nxdn_facch1_says_type_c()). */
int
nxdn_facch1_says_type_c(const nxdn_facch1_decode* facch1) {
    return facch1->crc == facch1->check && g_stub_facch_notes_type_c;
}

void
nxdn_handle_facch1(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data, uint16_t crc,
                   uint16_t check, uint8_t frame) {
    (void)opts;
    (void)trellis_buf;
    (void)m_data;
    const int ok = crc == check;
    nxdn_stub_note_crc(state, ok, NXDN_EVIDENCE_STRONG);
    g_facch_calls++;
    g_facch_frame_channel = state->nxdn_frame_channel;
    g_facch_type_d = state->nxdn_frame_type_d;
    g_facch_part_mask |= 1 << frame;
    if (ok && g_stub_facch_selects_scramble) {
        state->nxdn_cipher_type = 1U;
    }
    if (ok && g_stub_facch_delivers_iv != 0ULL) {
        state->nxdn_cipher_type = 2U;
        state->nxdn_payload_mi = g_stub_facch_delivers_iv;
        state->nxdn_iv_on_air = 1U;
    }
    if (ok && g_stub_facch_loads_key != 0ULL) {
        state->R = g_stub_facch_loads_key;
    }
    if (ok && g_stub_facch_releases) {
        nxdn_note_voice_end(state);
    }
    if (ok && g_stub_facch_notes_type_c) {
        /* dsd_nxdn_note_type_c(): the site is Type-C, and the SCCH's "Type-D" layout goes. */
        state->nxdn_site.type_c = 1U;
        if (strcmp(state->nxdn_location_category, "Type-D") == 0) {
            DSD_SNPRINTF(state->nxdn_location_category, sizeof(state->nxdn_location_category), "%s", " ");
        }
    }
}

void
nxdn_deperm_facch2_udch_soft(dsd_opts* opts, dsd_state* state, uint8_t bits[348], const uint8_t reliab[348],
                             uint8_t is_facch2) {
    (void)opts;
    (void)state;
    (void)bits;
    (void)reliab;
    if (is_facch2 != 0U) {
        g_facch2_calls++;
    } else {
        g_udch_calls++;
    }
}

struct nxdn_facch3_udch2_message
nxdn_facch3_udch2_decode_soft(const uint8_t bits[288], const uint8_t reliab[288]) {
    (void)bits;
    (void)reliab;
    struct nxdn_facch3_udch2_message out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.crc[0] = out.crc[1] = 1U; /* failed: the routing cases classify by their SCCH stub */
    return out;
}

int
nxdn_facch3_udch2_crc_ok(const struct nxdn_facch3_udch2_message* message) {
    return message->crc[0] == message->check[0] && message->crc[1] == message->check[1];
}

void
nxdn_handle_facch3_udch2_soft(dsd_opts* opts, dsd_state* state, const struct nxdn_facch3_udch2_message* message,
                              uint8_t is_facch3) {
    (void)opts;
    (void)state;
    (void)message;
    if (is_facch3 != 0U) {
        g_facch3_calls++;
    } else {
        g_udch2_calls++;
    }
}

nxdn_lich48_reading
nxdn_lich48_resolve(const nxdn_lich48_fields* fields, nxdn_lich48_probe* probe) {
    (void)fields;
    g_lich48_resolve_calls++;
    g_lich48_probe = probe;
    DSD_MEMSET(probe, 0, sizeof(*probe));
    /* Decodes the commits can be told by: a CRC of their own, unlike any a field decode gives here. Both readings are
       decoded and every one of them checks, so only the reading decides what commits. */
    probe->facch2.crc = 0x1234U;
    probe->facch2.check = 0x1234U;
    probe->sacch2.crc = 0x11U;
    probe->sacch2.check = 0x11U;
    for (int half = 0; half < 2; half++) {
        probe->tch[half].crc = (uint16_t)(0x0A0U + (unsigned)half);
        probe->tch[half].check = (uint16_t)(0x0A0U + (unsigned)half);
    }
    return g_stub_lich48;
}

void
nxdn_handle_facch2_udch(dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                        uint16_t crc, uint16_t check, uint8_t type) {
    (void)opts;
    (void)state;
    if (type == 1U) {
        g_facch2_commits++;
        const nxdn_facch2_decode* const kept = g_lich48_probe != NULL ? &g_lich48_probe->facch2 : NULL;
        if (kept == NULL || trellis_buf != kept->trellis || m_data != kept->m_data || crc != kept->crc
            || check != kept->check) {
            g_commits_from_other_decodes++;
        }
    }
}

void
nxdn_handle_sacch2(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                   uint8_t crc, uint8_t check) {
    (void)opts;
    (void)state;
    g_sacch2_commits++;
    const nxdn_field_decode* const kept = g_lich48_probe != NULL ? &g_lich48_probe->sacch2 : NULL;
    if (kept == NULL || trellis_buf != kept->trellis || m_data != kept->m_data || crc != kept->crc
        || check != kept->check) {
        g_commits_from_other_decodes++;
    }
}

void
nxdn_handle_pich_tch(const dsd_opts* opts, dsd_state* state, const uint8_t* trellis_buf, const uint8_t* m_data,
                     uint16_t crc, uint16_t check, uint8_t lich) {
    (void)opts;
    (void)state;
    (void)lich;
    /* The halves in order, each the one the reading kept. */
    const int half = g_pich_tch_commits++;
    const nxdn_facch1_decode* const kept = g_lich48_probe != NULL && half < 2 ? &g_lich48_probe->tch[half] : NULL;
    if (kept == NULL || trellis_buf != kept->trellis || m_data != kept->m_data || crc != kept->crc
        || check != kept->check) {
        g_commits_from_other_decodes++;
    }
}

void
nxdn_deperm_sacch2_soft(const dsd_opts* opts, dsd_state* state, uint8_t bits[60], const uint8_t reliab[60]) {
    (void)opts;
    (void)bits;
    (void)reliab;
    if (g_stub_sacch2_resets_register) {
        state->nxdn_payload_mi = 0;
    }
    g_sacch2_calls++;
}

void
nxdn_deperm_pich_tch_soft(const dsd_opts* opts, dsd_state* state, uint8_t bits[144], const uint8_t reliab[144],
                          uint8_t lich) {
    (void)opts;
    (void)state;
    (void)bits;
    (void)reliab;
    (void)lich;
    g_pich_tch_calls++;
}

void
nxdn_cipher_force(dsd_state* state, uint8_t cipher) {
    state->nxdn_cipher_type = cipher;
}

int
nxdn_call_type_opens_call(uint8_t call_type) {
    return call_type != 2U;
}

void
nxdn_cipher_class_reset(dsd_state* state) {
    state->nxdn_cipher_class = 0U;
}

void
dsd_rxid_forget_nxdn_type_d(dsd_state* state) {
    (void)state;
}

void
nxdn_voice(dsd_opts* opts, dsd_state* state, int voice, uint8_t dbuf[182], const uint8_t (*bit_reliab)[2]) {
    (void)opts;
    (void)state;
    (void)dbuf;
    g_voice_bit_reliab_given = bit_reliab != NULL;
    if (bit_reliab != NULL) {
        DSD_MEMCPY(g_voice_bit_reliab, bit_reliab, sizeof(g_voice_bit_reliab));
    }
    g_voice_calls++;
    g_last_voice = voice;
}

static uint8_t
encoded_lich_full(uint8_t lich) {
    uint8_t full = (uint8_t)(lich << 1U);
    uint8_t parity = (uint8_t)(((full >> 7U) + (full >> 6U) + (full >> 5U) + (full >> 4U)) & 1U);
    if (lich == 0x08U || lich == 0x4AU || lich == 0x48U || lich == 0x46U) {
        parity = (uint8_t)(((full >> 7U) + (full >> 6U) + (full >> 5U) + (full >> 4U) + (full >> 3U) + (full >> 2U)
                            + (full >> 1U))
                           & 1U);
    }
    return (uint8_t)(full | parity);
}

static void
prepare_frame_stream(uint8_t lich, int force_bad_parity) {
    const uint8_t full = (uint8_t)(encoded_lich_full(lich) ^ (force_bad_parity ? 1U : 0U));
    for (size_t i = 0U; i < (sizeof(g_dibit_stream) / sizeof(g_dibit_stream[0])); i++) {
        if (i < 8U) {
            g_dibit_stream[i] = (uint8_t)((((full >> (7U - i)) & 1U) << 1U) | 1U);
        } else {
            g_dibit_stream[i] = (uint8_t)((((i * 3U) + 1U) & 0x3U));
        }
        g_dibit_reliab_stream[i] = (uint8_t)(240U - (i % 120U));
        g_dibit_llr_stream[i][0] = (int16_t)(1U + (i % 60U));  /* 1..60 */
        g_dibit_llr_stream[i][1] = (int16_t)(61U + (i % 60U)); /* 61..120, below every shared value (121..240) */
    }
    g_dibit_stream_pos = 0U;
}

static int
route_frame(uint8_t lich) {
    prepare_frame_stream(lich, 0);
    nxdn_frame(&g_opts, &g_state);
    return g_state.carrier != 0 ? 1 : 0;
}

/* A release ends the voice and its capture, on NXDN96 however recent the last voice, once its frame is read whole. Beside
   voice it ends nothing: that frame's own voice would follow it. A frame that carries none leaves both, also behind one
   that did. */
static int
test_release_ends_the_voice(void) {
    static const struct {
        const char* tag;
        uint8_t lich;
        int releases;
        int ends;
    } k_cases[] = {
        {"release", 0x20U, 1, 1},
        {"no release behind it", 0x20U, 0, 0},
        {"release beside voice", 0x32U, 1, 0},
        {"no release behind that", 0x20U, 0, 0},
    };

    int rc = 0;
    reset_state();
    g_opts.frame_nxdn96 = 1;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_96;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        g_voice_ends = 0;
        g_opts.mbe_out_f = stdout;
        g_state.last_vc_sync_time = dsd_decode_time();
        g_stub_facch_releases = k_cases[i].releases;
        (void)route_frame(k_cases[i].lich);
        rc |= expect_int(k_cases[i].tag, g_voice_ends, k_cases[i].ends);
        rc |= expect_int(k_cases[i].tag, g_opts.mbe_out_f == NULL, k_cases[i].ends);
    }
    g_stub_facch_releases = 0;
    reset_state();
    return rc;
}

static int
test_control_channel_routes_and_reliability(void) {
    int rc = 0;

    reset_state();
    rc |= expect_int("cac accepted", route_frame(0x01U), 1);
    rc |= expect_int("cac route", g_cac_calls, 1);
    rc |= expect_int("cac first bit", g_last_cac_bit, (g_dibit_stream[8] >> 1U) & 1U);
    rc |= expect_int("cac first reliability", g_last_cac_reliab, g_dibit_reliab_stream[8]);

    reset_state();
    rc |= expect_int("sacch/facch accepted", route_frame(0x32U), 1);
    rc |= expect_int("sacch route", g_sacch_calls, 1);
    rc |= expect_int("facch route", g_facch_calls, 1);
    rc |= expect_int("facch single part", g_facch_part_mask, 1 << 0);
    rc |= expect_int("voice route", g_voice_calls, 1);
    rc |= expect_int("voice mode", g_last_voice, 2);
    rc |= expect_int("sacch first bit", g_last_sacch_bit, (g_dibit_stream[8] >> 1U) & 1U);
    rc |= expect_int("sacch first reliability", g_last_sacch_reliab, g_dibit_reliab_stream[8]);
    rc |= expect_int("facch first bit", g_last_facch_bit, (g_dibit_stream[38] >> 1U) & 1U);
    rc |= expect_int("facch first reliability", g_last_facch_reliab, g_dibit_reliab_stream[38]);

    reset_state();
    rc |= expect_int("facch-both accepted", route_frame(0x20U), 1);
    rc |= expect_int("facch both routes", g_facch_calls, 2);
    rc |= expect_int("facch both parts", g_facch_part_mask, (1 << 1) | (1 << 2));
    rc |= expect_int("non-superframe sacch mode", g_state.nxdn_sacch_non_superframe, 1);

    reset_state();
    rc |= expect_int("scch accepted", route_frame(0x76U), 1);
    rc |= expect_int("scch route", g_scch_calls, 1);

    reset_state();
    rc |= expect_int("facch2 accepted", route_frame(0x28U), 1);
    rc |= expect_int("facch2 route", g_facch2_calls, 1);
    rc |= expect_int("udch accepted", route_frame(0x2EU), 1);
    rc |= expect_int("udch route", g_udch_calls, 1);

    reset_state();
    rc |= expect_int("facch3 accepted", route_frame(0x68U), 1);
    rc |= expect_int("facch3 route", g_facch3_calls, 1);
    reset_state();
    rc |= expect_int("udch2 accepted", route_frame(0x6EU), 1);
    rc |= expect_int("udch2 route", g_udch2_calls, 1);

    reset_state();
    rc |= expect_int("sacch2-pich accepted", route_frame(0x08U), 1);
    rc |= expect_int("sacch2 route", g_sacch2_calls, 1);
    rc |= expect_int("pich single route", g_pich_tch_calls, 1);
    reset_state();
    g_stub_lich48 = NXDN_LICH48_DCR;
    rc |= expect_int("sacch2-pich both accepted", route_frame(0x48U), 1);
    rc |= expect_int("sacch2 dcr route", g_sacch2_commits, 1);
    rc |= expect_int("pich both routes", g_pich_tch_commits, 2);
    rc |= expect_int("dcr 0x48 no facch2", g_facch2_calls + g_facch2_commits, 0);

    return rc;
}

/* Issue #1123: the frame reader hands the voice decoder both confidences of every dibit, each bit's own (the LICH's
   from their read, the body's from theirs), while the control channels keep the dibit's shared value. */
static int
test_voice_takes_each_bit_confidence(void) {
    int rc = 0;
    reset_state();
    DSD_MEMSET(g_voice_bit_reliab, 0, sizeof(g_voice_bit_reliab));
    g_voice_bit_reliab_given = 0;
    rc |= expect_int("per-bit voice frame accepted", route_frame(0x32U), 1);
    rc |= expect_int("per-bit voice route", g_voice_calls, 1);
    rc |= expect_int("per-bit voice given confidences", g_voice_bit_reliab_given, 1);
    for (size_t i = 0; i < 182U; i++) {
        char label[64];
        DSD_SNPRINTF(label, sizeof(label), "dibit %zu high-bit confidence", i);
        rc |= expect_int(label, g_voice_bit_reliab[i][0], g_dibit_llr_stream[i][0]);
        DSD_SNPRINTF(label, sizeof(label), "dibit %zu low-bit confidence", i);
        rc |= expect_int(label, g_voice_bit_reliab[i][1], g_dibit_llr_stream[i][1]);
    }
    rc |= expect_int("sacch keeps the shared value", g_last_sacch_reliab, g_dibit_reliab_stream[8]);
    rc |= expect_int("facch keeps the shared value", g_last_facch_reliab, g_dibit_reliab_stream[38]);
    return rc;
}

/* LICH 0x48: conventional FACCH2 (NXDN TS 1-A Table 5.2-2) or DCR, read once per frame by its checked content
   (nxdn_lich48_resolve()) before anything of it is committed: one reading's channels only, each committing the decode
   the reading kept, its banner after the reading, on NXDN48 and NXDN96 alike. 0x49 asks nothing; an inbound value
   under -T is rejected before. (DCR superframe continuity is the SACCH2 handler's, NXDN_DEPERM_PRIMITIVES and
   NXDN_LICH48_FRAMES.) */
static int
test_lich48_reads_by_its_checked_content(void) {
    int rc = 0;
    for (int variant = 0; variant < 2; variant++) {
        const dsd_nxdn_variant v = variant ? DSD_NXDN_VARIANT_96 : DSD_NXDN_VARIANT_48;
        const char* banner = variant ? "NXDN96 " : "NXDN48 ";

        reset_state();
        g_active_nxdn_variant = v;
        DSD_MEMSET(g_state.nxdn_sacch_frame_segcrc, 0, sizeof(g_state.nxdn_sacch_frame_segcrc)); /* segments gathered */
        g_stub_lich48 = NXDN_LICH48_FACCH2;
        rc |= expect_int("0x48 facch2 accepted", route_frame(0x48U), 1);
        rc |= expect_int("0x48 facch2 asked once", g_lich48_resolve_calls, 1);
        /* The FACCH2 the reading decoded is committed, not decoded again. */
        rc |= expect_int("0x48 facch2 commits the reading's decode", g_facch2_commits, 1);
        rc |= expect_int("0x48 facch2 commits what the reading kept", g_commits_from_other_decodes, 0);
        rc |= expect_int("0x48 facch2 decodes no field again", g_facch2_calls, 0);
        rc |= expect_int("0x48 facch2 no sacch2", g_sacch2_calls + g_sacch2_commits, 0);
        rc |= expect_int("0x48 facch2 no pich", g_pich_tch_calls + g_pich_tch_commits, 0);
        rc |= expect_string("0x48 facch2 banner", g_last_frame_type, banner);
        /* A standalone FACCH2 frame carries no SACCH segment: the superframe being assembled breaks. */
        rc |= expect_int("0x48 facch2 breaks the sacch superframe", g_state.nxdn_sacch_frame_segcrc[1], 1);

        reset_state();
        g_active_nxdn_variant = v;
        g_stub_lich48 = NXDN_LICH48_DCR;
        rc |= expect_int("0x48 dcr accepted", route_frame(0x48U), 1);
        /* The SACCH2 and TCH halves the reading decoded are committed, not decoded again. */
        rc |= expect_int("0x48 dcr route", g_sacch2_commits, 1);
        rc |= expect_int("0x48 dcr pich", g_pich_tch_commits, 2);
        rc |= expect_int("0x48 dcr commits what the reading kept", g_commits_from_other_decodes, 0);
        rc |= expect_int("0x48 dcr decodes no field again", g_sacch2_calls + g_pich_tch_calls, 0);
        rc |= expect_int("0x48 dcr no facch2", g_facch2_calls + g_facch2_commits, 0);
        if (v == DSD_NXDN_VARIANT_48) {
            rc |= expect_string("0x48 dcr banner", g_last_frame_type, "JPN DCR");
        }

        reset_state();
        g_active_nxdn_variant = v;
        rc |= expect_int("0x49 accepted", route_frame(0x49U), 1);
        rc |= expect_int("0x49 asks nothing", g_lich48_resolve_calls, 0);
        rc |= expect_int("0x49 facch2 route", g_facch2_calls, 1);
    }

    reset_state();
    g_opts.trunk_enable = 1;
    g_stub_lich48 = NXDN_LICH48_DCR;
    rc |= expect_int("0x48 inbound rejected under -T", route_frame(0x48U), 0);
    rc |= expect_int("0x48 inbound asks nothing", g_lich48_resolve_calls, 0);

    /* A frame the carrier boundary cut is dropped unread: its 0x48 is no DCR frame, so no DCR banner. */
    reset_state();
    g_active_nxdn_variant = DSD_NXDN_VARIANT_48;
    g_boundary_at = 20U;
    g_stub_lich48 = NXDN_LICH48_DCR;
    prepare_frame_stream(0x48U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("cut 0x48 asks nothing", g_lich48_resolve_calls, 0);
    rc |= expect_string("cut 0x48 banner", g_last_frame_type, "NXDN48 ");
    return rc;
}

static int
test_bad_frame_and_filter_gates(void) {
    int rc = 0;

    reset_state();
    g_state.carrier = 1;
    g_state.synctype = 99;
    g_state.lastsynctype = 99;
    rc |= expect_int("unsupported lich rejected", route_frame(0x7FU), 0);
    rc |= expect_int("unsupported lich marks sync none", g_state.lastsynctype, DSD_SYNC_NONE);
    rc |= expect_int("unsupported lich clears carrier after sync reject", g_state.carrier, 0);
    rc |= expect_int("unsupported lich sacch reset", g_state.nxdn_sacch_frame_segment[0][0], 1);
    rc |= expect_int("unsupported lich sacch crc reset", g_state.nxdn_sacch_frame_segcrc[0], 1);

    reset_state();
    g_opts.trunk_enable = 1;
    rc |= expect_int("inbound trunk lich rejected", route_frame(0x38U), 0);
    rc |= expect_int("inbound trunk marks sync none", g_state.lastsynctype, DSD_SYNC_NONE);

    return rc;
}

static int
test_public_frame_entry_lich_collection(void) {
    int rc = 0;

    reset_state();
    g_opts.frame_nxdn48 = 1;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    prepare_frame_stream(0x01U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("frame consumed dibits", (int)g_dibit_stream_pos, 182);
    rc |= expect_int("frame cac route", g_cac_calls, 1);
    rc |= expect_int("frame carrier active", g_state.carrier, 1);
    rc |= expect_int("frame cc mono timestamp", fabs(g_state.last_cc_sync_time_m - 1042.0) < 1e-9, 1);
    rc |= expect_int("frame cac reliability", g_last_cac_reliab, g_dibit_reliab_stream[8]);

    reset_state();
    g_opts.frame_nxdn48 = 1;
    g_opts.frame_nxdn96 = 1;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_96;
    prepare_frame_stream(0x01U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_string("full-auto NXDN96 banner", g_last_frame_type, "NXDN96 ");

    reset_state();
    g_opts.frame_nxdn48 = 1;
    g_opts.frame_nxdn96 = 1;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_48;
    prepare_frame_stream(0x01U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_string("full-auto NXDN48 banner", g_last_frame_type, "NXDN48 ");

    reset_state();
    g_opts.frame_nxdn48 = 1;
    prepare_frame_stream(0x08U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("frame special parity accepted", g_sacch2_calls, 1);
    rc |= expect_int("frame special pich", g_pich_tch_calls, 1);

    reset_state();
    g_state.carrier = 1;
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    prepare_frame_stream(0x01U, 1);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("frame parity consumed lich only", (int)g_dibit_stream_pos, 8);
    rc |= expect_int("frame parity rejects sync", g_state.lastsynctype, DSD_SYNC_NONE);
    rc |= expect_int("frame parity clears carrier", g_state.carrier, 0);

    /* A frame rejected at the LICH never opens a frame of its own, so the per-frame evidence
     * it would be graded on is still whatever the last frame to reach the body left behind.
     * It must not be able to answer 2 off that: the caller reads the 2 as proof of the profile,
     * and a run of these would go on proving one that nothing is decoding on (#445). */
    reset_state();
    g_state.carrier = 1;
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    g_state.nxdn_confirmed = 1;
    g_state.nxdn_confirm_frame_evidence = 2;
    prepare_frame_stream(0x01U, 1);
    rc |= expect_int("frame parity cannot prove the profile", nxdn_frame(&g_opts, &g_state), 1);
    rc |= expect_int("frame parity still consumed lich only", (int)g_dibit_stream_pos, 8);

    /* Nor may it leave an SCCH run standing: the next SCCH would then pass for the second of two frames running and
       name a Type-D site off two noise frames apart. */
    reset_state();
    g_state.nxdn_confirm_scch_streak = 1;
    prepare_frame_stream(0x01U, 1);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("frame parity ends the SCCH run", g_state.nxdn_confirm_scch_streak, 0);

    return rc;
}

static int
test_lfsr_and_scanner_state(void) {
    int rc = 0;

    reset_state();
    g_state.nxdn_cipher_type = 0x1;
    g_state.R = 0x1234U;
    rc |= expect_int("data frame accepted", route_frame(0x01U), 1);
    rc |= expect_u64("data frame seeds mi", g_state.nxdn_payload_mi, 0x1238ULL);
    rc |= expect_int("data frame lfsr calls", g_lfsr_calls, 4);

    reset_state();
    g_state.nxdn_cipher_type = 0x2;
    rc |= expect_int("data aes accepted", route_frame(0x01U), 1);
    rc |= expect_int("data frame steps the DES session", g_state.nxdn_session.position, 196);

    reset_state();
    g_state.M = 1;
    g_state.R = 0x2000U;
    rc |= expect_int("voice facch accepted", route_frame(0x32U), 1);
    rc |= expect_int("voice sets cipher type", g_state.nxdn_cipher_type, 1);
    rc |= expect_int("pre voice lfsr calls", g_lfsr_calls, 2);
    rc |= expect_u64("pre voice seeds mi", g_state.nxdn_payload_mi, 0x2002ULL);

    reset_state();
    g_state.nxdn_cipher_type = 0x2;
    rc |= expect_int("post voice facch2 accepted", route_frame(0x34U), 1);
    rc |= expect_int("post voice FACCH1 steps the DES session", g_state.nxdn_session.position, 98);

    reset_state();
    DSD_SNPRINTF(g_opts.mbe_out_dir, sizeof(g_opts.mbe_out_dir), "%s", "mbe");
    rc |= expect_int("voice route", route_frame(0x32U), 1);
    /* The vocoder creates the capture with the first frame it records (issue #661). */
    rc |= expect_int("voice frame opens no mbe file", g_opts.mbe_out_f == NULL, 1);
    g_opts.mbe_out_f = stdout;
    g_opts.frame_nxdn48 = 1;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_48;
    rc |= expect_int("nxdn48 data closes mbe file route", route_frame(0x01U), 1);
    rc |= expect_int("nxdn48 data closed mbe file", g_opts.mbe_out_f == NULL, 1);

    /* The CAC that resets the sync state after a run of failures still ends NXDN's capture. */
    reset_state();
    g_opts.mbe_out_f = stdout;
    g_opts.frame_nxdn48 = 1;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_48;
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_stub_cac_ok = 0;
    g_stub_cac_resets_sync = 1;
    rc |= expect_int("nxdn48 sync-resetting cac route", route_frame(0x01U), 1);
    rc |= expect_int("nxdn48 sync-resetting cac reset the synctype", g_state.synctype, DSD_SYNC_NONE);
    rc |= expect_int("nxdn48 sync-resetting cac closed mbe file", g_opts.mbe_out_f == NULL, 1);

    reset_state();
    g_opts.mbe_out_f = stdout;
    g_opts.frame_nxdn48 = 1;
    g_opts.frame_nxdn96 = 1;
    g_active_nxdn_variant = DSD_NXDN_VARIANT_96;
    g_state.last_vc_sync_time = dsd_decode_time();
    rc |= expect_int("full-auto NXDN96 recent data keeps mbe file route", route_frame(0x01U), 1);
    rc |= expect_int("full-auto NXDN96 recent data keeps mbe file", g_opts.mbe_out_f == stdout, 1);
    g_state.last_vc_sync_time = 0;
    rc |= expect_int("nxdn96 stale data closes mbe file route", route_frame(0x01U), 1);
    rc |= expect_int("nxdn96 stale data closed mbe file", g_opts.mbe_out_f == NULL, 1);

    reset_state();
    g_opts.scanner_mode = 1;
    rc |= expect_int("scanner accepted", route_frame(0x01U), 1);
    rc |= expect_int("scanner extends cc sync", g_state.last_cc_sync_time > 0, 1);
    rc |= expect_int("carrier active", g_state.carrier, 1);

    return rc;
}

/*
 * Issue #398: a sync word and a LICH are weak enough that receiver noise clears both, so a
 * frame whose body proves nothing must not stop a scan, synthesize voice, or open a
 * recording. What it may still do is set the carrier flag and print its diagnostic line.
 */
static int
test_unconfirmed_frame_is_inert(void) {
    int rc = 0;

    reset_state();
    g_opts.scanner_mode = 1;
    g_stub_sacch_ok = g_stub_scch_ok = g_stub_cac_ok = g_stub_facch_ok = 0;
    DSD_SNPRINTF(g_opts.mbe_out_dir, sizeof(g_opts.mbe_out_dir), "%s", "mbe");
    g_state.last_cc_sync_time = 1000;
    g_state.last_cc_sync_time_m = 7.0;

    rc |= expect_int("unconfirmed voice frame routed", route_frame(0x32U), 1);
    rc |= expect_int("unconfirmed synthesizes no voice", g_voice_calls, 0);
    rc |= expect_int("unconfirmed opens no mbe file", g_opts.mbe_out_f == NULL, 1);
    rc |= expect_int("unconfirmed leaves scanner hold", (int)g_state.last_cc_sync_time, 1000);
    rc |= expect_int("unconfirmed leaves mono hold", g_state.last_cc_sync_time_m == 7.0, 1);
    rc |= expect_int("unconfirmed leaves vc sync", (int)g_state.last_vc_sync_time, 0);

    /* One strong CRC is proof on its own, and the frame acts normally from then on. */
    g_stub_facch_ok = 1;
    rc |= expect_int("confirmed voice frame routed", route_frame(0x32U), 1);
    rc |= expect_int("confirmed synthesizes voice", g_voice_calls, 1);
    rc |= expect_int("confirmed leaves the mbe file to its first frame", g_opts.mbe_out_f == NULL, 1);
    rc |= expect_int("confirmed extends scanner hold", g_state.last_cc_sync_time > 1000, 1);

    return rc;
}

/* A short CRC has to repeat before it counts: one frame is pending, two running confirm. */
static int
test_short_crc_confirms_only_when_repeated(void) {
    int rc = 0;

    reset_state();
    g_stub_sacch_ok = g_stub_scch_ok = g_stub_cac_ok = g_stub_facch_ok = 0;
    g_stub_sacch_ok = 1;

    rc |= expect_int("first weak frame routed", route_frame(0x30U), 1);
    rc |= expect_int("first weak frame pending", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("first weak frame silent", g_voice_calls, 0);

    rc |= expect_int("second weak frame routed", route_frame(0x30U), 1);
    rc |= expect_int("second weak frame confirms", nxdn_confirm_is_confirmed(&g_state), 1);

    /* A frame that proves nothing breaks the streak, so weak evidence has to be consecutive. */
    reset_state();
    g_stub_sacch_ok = g_stub_scch_ok = g_stub_cac_ok = g_stub_facch_ok = 0;
    g_stub_sacch_ok = 1;
    rc |= expect_int("streak first weak routed", route_frame(0x30U), 1);
    g_stub_sacch_ok = 0;
    rc |= expect_int("streak empty frame routed", route_frame(0x30U), 1);
    g_stub_sacch_ok = 1;
    rc |= expect_int("streak third weak routed", route_frame(0x30U), 1);
    rc |= expect_int("broken streak stays pending", nxdn_confirm_is_confirmed(&g_state), 0);

    /* The carrier going away forgets the evidence with it. */
    reset_state();
    g_stub_facch_ok = 1;
    rc |= expect_int("confirming frame routed", route_frame(0x32U), 1);
    rc |= expect_int("confirmed before reset", nxdn_confirm_is_confirmed(&g_state), 1);
    nxdn_confirm_reset(&g_state);
    rc |= expect_int("reset clears confirmation", nxdn_confirm_is_confirmed(&g_state), 0);

    return rc;
}

/* An NXDN48 frame beginning at symbol @p at (dsd_state::symbolcnt; frames of a transmission begin 192 apart), its
   channels reporting what the stubs say. */
static int
route_nxdn48_frame_at(uint8_t lich, uint32_t at) {
    g_active_nxdn_variant = DSD_NXDN_VARIANT_48;
    g_state.symbolcnt = at;
    return route_frame(lich);
}

/*
 * NXDN48's accept takes two sync hits at any distance, so under Auto noise and other protocols' carriers hand it frames
 * by the thousand an hour; their checks prove a transmission only when its frames run, each read one frame (192
 * symbols) after the last. Two short CRCs frames apart, or one CRC-12 in a frame on its own, confirmed transmissions of
 * receiver noise and played them. A strong check in an isolated frame confirms once the next frame runs on from it.
 */
static int
test_nxdn48_checks_confirm_only_frames_that_run(void) {
    int rc = 0;

    reset_state();
    g_stub_facch_ok = 0;
    g_stub_sacch_ok = 1;
    rc |= expect_int("weak frame routed", route_nxdn48_frame_at(0x32U, 10000U), 1);
    rc |= expect_int("weak frame two frames on routed", route_nxdn48_frame_at(0x32U, 10384U), 1);
    rc |= expect_int("weak checks frames apart confirm nothing", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("weak checks frames apart play nothing", g_voice_calls, 0);
    rc |= expect_int("weak frame one frame on routed", route_nxdn48_frame_at(0x32U, 10576U), 1);
    rc |= expect_int("weak checks of frames that run confirm", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("and play", g_voice_calls, 1);

    reset_state();
    g_stub_facch_ok = 1;
    rc |= expect_int("isolated strong frame routed", route_nxdn48_frame_at(0x32U, 20000U), 1);
    rc |= expect_int("an isolated strong check waits", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("an isolated strong check plays nothing", g_voice_calls, 0);
    g_stub_facch_ok = 0;
    rc |= expect_int("next frame routed", route_nxdn48_frame_at(0x32U, 20193U), 1);
    rc |= expect_int("the next frame running on confirms it", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("and plays", g_voice_calls, 1);

    reset_state();
    g_stub_facch_ok = 1;
    rc |= expect_int("lone strong frame routed", route_nxdn48_frame_at(0x32U, 30000U), 1);
    g_stub_facch_ok = 0;
    rc |= expect_int("frame two frames on routed", route_nxdn48_frame_at(0x32U, 30384U), 1);
    rc |= expect_int("a lone strong check confirms nothing", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("a lone strong check plays nothing", g_voice_calls, 0);

    /* A strong check beside another of the same frame (a header frame's SACCH and its FACCH1 VCALL) holds at once. */
    reset_state();
    g_stub_facch_ok = 1;
    g_stub_sacch_ok = 1;
    rc |= expect_int("strong frame with a second check routed", route_nxdn48_frame_at(0x32U, 33000U), 1);
    rc |= expect_int("two checks of one frame confirm at once", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("and play", g_voice_calls, 1);

    /* An accept whose sync word followed another one frame before it (a call's first frame read): its strong check, the
       header VCALL the call opens on, holds at once. */
    reset_state();
    g_stub_facch_ok = 1;
    g_state.nxdn48_accept_corroborated = 1U;
    rc |= expect_int("corroborated strong frame routed", route_nxdn48_frame_at(0x32U, 35000U), 1);
    rc |= expect_int("a corroborated strong check confirms at once", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("and plays", g_voice_calls, 1);

    /* NXDN96's accept needs a hit one frame before: its strong checks confirm at once, as before. */
    reset_state();
    g_active_nxdn_variant = DSD_NXDN_VARIANT_96;
    g_state.symbolcnt = 40000U;
    rc |= expect_int("nxdn96 strong frame routed", route_frame(0x32U), 1);
    rc |= expect_int("an nxdn96 strong check confirms at once", nxdn_confirm_is_confirmed(&g_state), 1);
    return rc;
}

/* Issue #575: the carrier boundary moved the carrier count while the frame was read (a replay read adopting a recorded
   retune). Everything after the LICH decodes only once all 174 dibits are in, so a SACCH segment read whole before the
   move, possibly the one completing a superframe, would decode after the boundary ended that carrier's calls: the frame
   is dropped, with the SACCH segments gathered, as on a sync loss. */
static int
test_frame_split_by_a_carrier_boundary_is_dropped(void) {
    int rc = 0;

    reset_state();
    g_state.nxdn_sacch_frame_segment[0][0] = 0;
    g_state.nxdn_sacch_frame_segcrc[0] = 0;
    prepare_frame_stream(0x32U, 0);
    g_boundary_at = 150U; /* past the SACCH and the first FACCH1 */
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("split frame moved the carrier count", (int)g_state.carrier_seq, 1);
    rc |= expect_int("split frame read whole", (int)g_dibit_stream_pos, 182);
    rc |= expect_int("split frame decodes no SACCH", g_sacch_calls, 0);
    rc |= expect_int("split frame decodes no FACCH1", g_facch_calls, 0);
    rc |= expect_int("split frame plays no voice", g_voice_calls, 0);
    rc |= expect_int("split frame drops the SACCH segments", g_state.nxdn_sacch_frame_segment[0][0], 1);
    rc |= expect_int("split frame drops the SACCH segment CRCs", g_state.nxdn_sacch_frame_segcrc[0], 1);
    rc |= expect_int("split frame leaves no carrier", g_state.carrier, 0);

    /* The move inside the LICH read: the frame is dropped the same way. */
    reset_state();
    prepare_frame_stream(0x32U, 0);
    g_boundary_at = 4U;
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("LICH split frame decodes no SACCH", g_sacch_calls, 0);
    rc |= expect_int("LICH split frame plays no voice", g_voice_calls, 0);

    /* No move: the same frame decodes. */
    reset_state();
    prepare_frame_stream(0x32U, 0);
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("whole frame decodes its SACCH", g_sacch_calls, 1);
    rc |= expect_int("whole frame plays its voice", g_voice_calls, 1);
    return rc;
}

/* A Signal search that leaves the frame (its visit ended, or a command came), or a live read that gives up on a stalled
   input, cuts it: from the cut every symbol is an erasure getSymbol() stood in. The frame is dropped as one the carrier
   boundary splits is, SACCH segments and all: nothing decodes, nothing plays, nothing confirms. */
static int
test_frame_cut_by_an_input_interruption_is_dropped(void) {
    int rc = 0;

    reset_state();
    g_stub_facch_ok = 1;
    g_state.nxdn_sacch_frame_segment[0][0] = 0;
    g_state.nxdn_sacch_frame_segcrc[0] = 0;
    prepare_frame_stream(0x32U, 0);
    g_interrupt_at = 150U; /* past the SACCH and the first FACCH1 */
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("cut frame is interrupted", g_state.input_interrupted, 1);
    rc |= expect_int("cut frame moves no carrier count", (int)g_state.carrier_seq, 0);
    rc |= expect_int("cut frame read whole", (int)g_dibit_stream_pos, 182);
    rc |= expect_int("cut frame decodes no SACCH", g_sacch_calls, 0);
    rc |= expect_int("cut frame decodes no FACCH1", g_facch_calls, 0);
    rc |= expect_int("cut frame plays no voice", g_voice_calls, 0);
    rc |= expect_int("cut frame confirms nothing", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("cut frame drops the SACCH segments", g_state.nxdn_sacch_frame_segment[0][0], 1);
    rc |= expect_int("cut frame drops the SACCH segment CRCs", g_state.nxdn_sacch_frame_segcrc[0], 1);

    reset_state();
    prepare_frame_stream(0x32U, 0);
    g_interrupt_at = 4U; /* inside the LICH */
    nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("LICH cut frame decodes no SACCH", g_sacch_calls, 0);
    rc |= expect_int("LICH cut frame plays no voice", g_voice_calls, 0);
    return rc;
}

/* The element parsers read the channel a message came on from the frame's own LICH: a CAC is the control channel, a
 * Type-C or conventional SACCH/FACCH1 a traffic channel, an RTCH2 profile a Type-D one, and nothing outside a frame. */
static int
test_frame_channel_follows_the_lich(void) {
    int rc = 0;

    reset_state();
    g_state.nxdn_frame_channel = NXDN_FRAME_CHANNEL_TYPE_D;
    rc |= expect_int("cac frame accepted", route_frame(0x01U), 1);
    rc |= expect_int("cac frame channel", g_cac_frame_channel, NXDN_FRAME_CHANNEL_CONTROL);
    rc |= expect_int("cac frame channel cleared", g_state.nxdn_frame_channel, NXDN_FRAME_CHANNEL_NONE);

    reset_state();
    rc |= expect_int("rtch frame accepted", route_frame(0x32U), 1);
    rc |= expect_int("rtch sacch channel", g_sacch_frame_channel, NXDN_FRAME_CHANNEL_TRAFFIC);
    rc |= expect_int("rtch facch channel", g_facch_frame_channel, NXDN_FRAME_CHANNEL_TRAFFIC);
    rc |= expect_int("rtch frame channel cleared", g_state.nxdn_frame_channel, NXDN_FRAME_CHANNEL_NONE);

    reset_state();
    rc |= expect_int("rdch frame accepted", route_frame(0x50U), 1);
    rc |= expect_int("rdch facch channel", g_facch_frame_channel, NXDN_FRAME_CHANNEL_TRAFFIC);

    static const uint8_t type_d_liches[] = {0x60U, 0x62U, 0x70U, 0x72U, 0x75U};
    for (size_t i = 0U; i < sizeof(type_d_liches); i++) {
        reset_state();
        rc |= expect_int("rtch2 frame accepted", route_frame(type_d_liches[i]), 1);
        rc |= expect_int("rtch2 facch channel", g_facch_frame_channel, NXDN_FRAME_CHANNEL_TYPE_D);
        rc |= expect_int("rtch2 frame channel cleared", g_state.nxdn_frame_channel, NXDN_FRAME_CHANNEL_NONE);
    }

    /* A frame rejected at its LICH names no channel. */
    reset_state();
    g_state.nxdn_frame_channel = NXDN_FRAME_CHANNEL_CONTROL;
    rc |= expect_int("rejected frame", route_frame(0x7FU), 0);
    rc |= expect_int("rejected frame channel", g_state.nxdn_frame_channel, NXDN_FRAME_CHANNEL_NONE);
    return rc;
}

/* What one LICH routes to: the channel decoders it runs and the channel the FACCH1 or SACCH decoders saw. */
typedef struct {
    uint8_t lich;
    int sacch;
    int scch;
    int facch;
    int facch2;
    int udch;
    int facch3;
    int udch2;
    int voice;
} lich_route;

static int
expect_route(const char* tag, const lich_route* want, int channel) {
    char label[96];
    int rc = 0;
    reset_state();
    g_state.nxdn_site.type_c = (uint8_t)(channel == NXDN_FRAME_CHANNEL_COMPOSITE);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X accepted", tag, want->lich);
    rc |= expect_int(label, route_frame(want->lich), 1);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X sacch", tag, want->lich);
    rc |= expect_int(label, g_sacch_calls, want->sacch);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X scch", tag, want->lich);
    rc |= expect_int(label, g_scch_calls, want->scch);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X facch1", tag, want->lich);
    rc |= expect_int(label, g_facch_calls, want->facch);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X facch2/udch", tag, want->lich);
    rc |= expect_int(label, (g_facch2_calls * 10) + g_udch_calls, (want->facch2 * 10) + want->udch);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X facch3/udch2", tag, want->lich);
    rc |= expect_int(label, (g_facch3_calls * 10) + g_udch2_calls, (want->facch3 * 10) + want->udch2);
    DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X voice", tag, want->lich);
    rc |= expect_int(label, g_last_voice, want->voice);
    if (want->facch != 0) {
        DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X facch1 channel", tag, want->lich);
        rc |= expect_int(label, g_facch_frame_channel, channel);
    }
    if (want->sacch != 0) {
        DSD_SNPRINTF(label, sizeof(label), "%s 0x%02X sacch channel", tag, want->lich);
        rc |= expect_int(label, g_sacch_frame_channel, channel);
    }
    return rc;
}

/*
 * The outbound LICH values a Type-C composite control channel (RTCH_C, TS 1-A Table 5.2-2) shares with a Type-D RTCH2.
 * Until the session has decoded Type-C trunking they keep their Type-D reading (an SCCH, a FACCH3 or UDCH2); once it
 * has (a CAC decoded, here the record that says so), they read as RTCH_C: a SACCH, a FACCH2 or UDCH, as an RTCH's
 * are. RTCH_C's idle frame (0x79) has no Type-D reading. Values only Type-D has keep theirs either way.
 */
static int
test_composite_control_channel_lich(void) {
    /* Voice plays only once a check confirmed the frame: here a FACCH1's. */
    static const lich_route k_type_d[] = {
        {0x77U, 0, 1, 0, 0, 0, 0, 0, 0}, {0x75U, 0, 1, 1, 0, 0, 0, 0, 1}, {0x73U, 0, 1, 1, 0, 0, 0, 0, 2},
        {0x71U, 0, 1, 2, 0, 0, 0, 0, 0}, {0x61U, 0, 1, 2, 0, 0, 0, 0, 0}, {0x6FU, 0, 1, 0, 0, 0, 0, 1, 0},
        {0x69U, 0, 1, 0, 0, 0, 1, 0, 0},
    };
    static const lich_route k_composite[] = {
        {0x77U, 1, 0, 0, 0, 0, 0, 0, 0}, {0x75U, 1, 0, 1, 0, 0, 0, 0, 1}, {0x73U, 1, 0, 1, 0, 0, 0, 0, 2},
        {0x71U, 1, 0, 2, 0, 0, 0, 0, 0}, {0x61U, 1, 0, 2, 0, 0, 0, 0, 0}, {0x6FU, 0, 0, 0, 0, 1, 0, 0, 0},
        {0x69U, 0, 0, 0, 1, 0, 0, 0, 0}, {0x79U, 1, 0, 0, 0, 0, 0, 0, 0},
    };
    int rc = 0;
    for (size_t i = 0U; i < sizeof(k_type_d) / sizeof(k_type_d[0]); i++) {
        rc |= expect_route("type-d", &k_type_d[i], NXDN_FRAME_CHANNEL_TYPE_D);
    }
    for (size_t i = 0U; i < sizeof(k_composite) / sizeof(k_composite[0]); i++) {
        rc |= expect_route("rtch_c", &k_composite[i], NXDN_FRAME_CHANNEL_COMPOSITE);
    }

    /* RTCH_C's idle frame has no Type-D reading. */
    reset_state();
    rc |= expect_int("type-d 0x79 rejected", route_frame(0x79U), 0);

    /* A Type-D-only value keeps its reading once Type-C decoded: 0x63 has no RTCH_C meaning. */
    reset_state();
    g_state.nxdn_site.type_c = 1U;
    rc |= expect_int("type-c 0x63 accepted", route_frame(0x63U), 1);
    rc |= expect_int("type-c 0x63 facch1 channel", g_facch_frame_channel, NXDN_FRAME_CHANNEL_TYPE_D);
    rc |= expect_int("type-c 0x63 scch", g_scch_calls, 1);
    rc |= expect_int("type-c 0x63 sacch", g_sacch_calls, 0);
    return rc;
}

/* A Type-D V2+F1 frame (RTCH2, LICH 0x73: SCCH, then a FACCH1 and voice) whose SCCH retunes the receiver (a busy
   repeater message preempting the call there): the FACCH1 and voice after it were read on the carrier left, so neither
   decodes, as a frame the carrier boundary splits is dropped. An accepted tune (completed, or still pending) leaves the
   carrier; a failed one leaves the receiver where it was, and the frame decodes whole. */
static int
test_frame_retuned_by_its_scch_stops(void) {
    static const struct {
        int result;
        int decodes_rest;
        const char* label;
    } k_cases[] = {
        {-1, 1, "no tune"},
        {DSD_TRUNK_TUNE_RESULT_OK, 0, "accepted tune"},
        {DSD_TRUNK_TUNE_RESULT_PENDING, 0, "pending tune"},
        {DSD_TRUNK_TUNE_RESULT_FAILED, 1, "failed tune"},
    };

    int rc = 0;
    for (size_t i = 0U; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        reset_state();
        g_stub_scch_tune = k_cases[i].result;
        char label[96];
        (void)route_frame(0x73U);
        DSD_SNPRINTF(label, sizeof label, "%s: SCCH decoded", k_cases[i].label);
        rc |= expect_int(label, g_scch_calls, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: FACCH1 decoded", k_cases[i].label);
        rc |= expect_int(label, g_facch_calls, k_cases[i].decodes_rest);
        DSD_SNPRINTF(label, sizeof label, "%s: voice played", k_cases[i].label);
        rc |= expect_int(label, g_voice_calls, k_cases[i].decodes_rest);
        dsd_trunk_tuning_requests_reset();
    }
    return rc;
}

/* The Type-D layout an SCCH names is the frame's: its FACCH1 reads it whatever the frame proves, but it outlives the
   frame only on a confirmed transmission. One SCCH's 7-bit CRC passes noise one time in 128, and a category left by a
   false IDAS sync on another protocol's carrier would read the next Type-C VCALL with Type-D's 11-bit IDs. */
static int
test_type_d_category_outlives_only_a_confirmed_frame(void) {
    static const struct {
        int facch_ok;
        const char* kept;
        const char* label;
    } k_cases[] = {
        {0, " ", "unconfirmed frame"},
        {1, "Type-D", "confirmed frame"},
    };

    int rc = 0;
    for (size_t i = 0U; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        reset_state();
        DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", " ");
        g_stub_scch_ok = 1;
        g_stub_facch_ok = k_cases[i].facch_ok;
        char label[96];
        (void)route_frame(0x73U);
        DSD_SNPRINTF(label, sizeof label, "%s: FACCH1 read the Type-D layout", k_cases[i].label);
        rc |= expect_int(label, g_facch_type_d, 1);
        DSD_SNPRINTF(label, sizeof label, "%s: category after the frame", k_cases[i].label);
        rc |= expect_string(label, g_state.nxdn_location_category, k_cases[i].kept);
    }
    return rc;
}

/* An SCCH whose content TS 1-E does not define names the Type-D layout for its own frame's channels only: the
   category never outlives the frame, even when another check (the FACCH1) confirmed the transmission. */
static int
test_undefined_scch_layout_stays_with_its_frame(void) {
    reset_state();
    DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", " ");
    g_stub_scch_ok = 1;
    g_stub_scch_invalid = 1;
    g_stub_facch_ok = 1;
    (void)route_frame(0x73U);
    int rc = 0;
    rc |= expect_int("undefined scch: FACCH1 read the Type-D layout", g_facch_type_d, 1);
    rc |= expect_string("undefined scch: category after the frame", g_state.nxdn_location_category, " ");
    return rc;
}

/* A scrambled Type-D frame with FACCH1 in its first half and voice in its second (LICH 0x72): the FACCH1 takes the
   first two 49-bit VCH slots of the PN sequence (NXDN TS 1-F Fig 16.4-1). A verified SCCH places the register at the
   frame's start, so the two-slot step must come after it, not before: the voice then starts two slots in. */
static int
test_stolen_slots_step_after_the_scch_places_the_register(void) {
    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_payload_mi = 5ULL;
    g_stub_scch_ok = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x72U);
    int rc = expect_u64("stolen slots step after the scch", g_state.nxdn_payload_mi, 1002ULL);

    /* The Type-C twin (TS 1-D Fig 5.4-2): a scrambled RTCH frame with FACCH1 then voice (LICH 0x32), placed by its
       SACCH. */
    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_payload_mi = 5ULL;
    g_stub_sacch_ok = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x32U);
    rc |= expect_int("stolen slots step after the sacch: placed once, by the frame", g_placements, 1);
    rc |= expect_u64("stolen slots step after the sacch", g_state.nxdn_payload_mi, 1002ULL);
    return rc;
}

/* A superframe frame whose signalling retuned the receiver (here its SCCH followed a busy message): the rest of it was
   read on the carrier left, so its cipher slots are not stepped on the next carrier's key (a fully stolen frame's four,
   here). A standalone header (0x62, the non-superframe structure) steps before its signalling, as main does. */
static int
test_retuned_frame_steps_no_cipher(void) {
    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_payload_mi = 777ULL;
    g_stub_scch_tune = DSD_TRUNK_TUNE_RESULT_OK;
    (void)route_frame(0x70U); /* Type-D RTCH2 superframe: SCCH, FACCH1 in both halves */
    int rc = 0;
    rc |= expect_int("retuned frame: no cipher step", g_lfsr_calls, 0);
    rc |= expect_u64("retuned frame: register kept", g_state.nxdn_payload_mi, 777ULL);
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* A verified SCCH's position is applied with the cipher this frame chose: under a forced scrambler (-4) with its key,
   the frame selects Scramble before placing the register, then steps the leading FACCH1's two slots. With no key there
   is no register to place. */
static int
test_scch_position_uses_the_frames_cipher(void) {
    reset_state();
    g_state.M = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_stub_scch_ok = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x72U);
    int rc = 0;
    rc |= expect_int("forced scrambler: placed at the first frame", g_positioned_part, 0);
    rc |= expect_int("forced scrambler: placed as Scramble", (int)g_positioned_cipher, 1);
    rc |= expect_u64("forced scrambler: stolen slots after the placement", g_state.nxdn_payload_mi, 1002ULL);

    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.nxdn_payload_mi = 0x234567ULL;
    g_stub_scch_ok = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x72U);
    rc |= expect_int("no key: nothing placed", g_positioned_part, -1);
    rc |= expect_u64("no key: the working value kept", g_state.nxdn_payload_mi, 0x234567ULL);
    return rc;
}

/* A Type-D frame whose four VCH slots are all stolen (two FACCH1 halves, no voice) still takes its four PN slots (NXDN
   TS 1-F Fig 16.4-1): under a forced scrambler (-4) with its key, the frame its verified SCCH placed selects Scramble
   first, so the placement and the four-slot step are not lost. */
static int
test_forced_scramble_on_a_fully_stolen_frame(void) {
    reset_state();
    g_state.M = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_stub_scch_ok = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x70U); /* Type-D RTCH2: SCCH, FACCH1 in both halves */
    int rc = 0;
    rc |= expect_int("fully stolen: both FACCH1 halves decoded first", g_facch_part_mask & 0x6, 0x6);
    rc |= expect_int("fully stolen: placed at the first frame", g_positioned_part, 0);
    rc |= expect_int("fully stolen: placed as Scramble", (int)g_positioned_cipher, 1);
    rc |= expect_u64("fully stolen: four slots stepped", g_state.nxdn_payload_mi, 1004ULL);
    return rc;
}

/* Type-C late entry: the superframe SACCH that completes the VCALL selecting Scramble (its fourth segment) placed the
   register before that VCALL was decoded. The frame places it again at that fourth frame's start with the cipher it
   ended on, before its leading FACCH1 takes two slots, so the voice starts two slots in (TS 1-D Fig 5.4-2). */
static int
test_type_c_scramble_placed_after_its_vcall(void) {
    reset_state();
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_state.nxdn_payload_mi = 0ULL;
    g_stub_sacch_ok = 1;
    g_stub_sacch_selects_scramble = 1;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x32U);
    int rc = 0;
    rc |= expect_int("type-c late scramble: placed once, by the frame", g_placements, 1);
    rc |= expect_int("type-c late scramble: placed at the completing segment", g_positioned_part, 3);
    rc |= expect_int("type-c late scramble: placed with the vcall's cipher", (int)g_positioned_cipher, 1);
    rc |= expect_u64("type-c late scramble: stolen slots after the placement", g_state.nxdn_payload_mi, 1002ULL);
    return rc;
}

/* Voice withheld before the transmission is confirmed still takes its four PN slots (TS 1-F Fig 16.4-1): a first
   full-voice Type-D frame (LICH 0x76) whose verified SCCH placed the register is not yet confirmed, so nothing plays;
   the next frame (0x72), whose SCCH fails and whose FACCH1 confirms the transmission, starts its voice two slots past
   those four, six past the first frame's start. */
static int
test_withheld_voice_steps_the_scrambler(void) {
    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.R = 0x5A5AULL;
    g_stub_scch_ok = 1;
    g_stub_facch_ok = 0;
    g_stub_scch_places_register = 1000ULL;
    (void)route_frame(0x76U);
    int rc = 0;
    rc |= expect_int("withheld voice: not played", g_voice_calls, 0);
    rc |= expect_u64("withheld voice: four slots stepped", g_state.nxdn_payload_mi, 1004ULL);
    g_stub_scch_ok = 0;
    g_stub_facch_ok = 1;
    (void)route_frame(0x72U);
    rc |= expect_int("next frame: played", g_voice_calls, 1);
    rc |= expect_u64("next frame: voice six slots in", g_state.nxdn_payload_mi, 1006ULL);
    return rc;
}

/* A false IDAS sync during P25 Phase 2 reception: an unconfirmed full-voice Type-D frame (LICH 0x77) with one
   CRC-passing SCCH, under a forced scrambler (-4) with a key. The frame places and runs NXDN's own register only:
   P25's slot-2 MI (dsd_state::payload_miN, none yet), which P25 publishes, never takes the key, as it did when an
   empty register was loaded from the key. Data frames (0x70) and a leading FACCH1 (0x72) step NXDN's register alone
   too. */
static int
test_unconfirmed_frame_keeps_the_shared_register(void) {
    static const uint8_t k_liches[] = {0x77U, 0x70U, 0x72U};
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_liches); i++) {
        reset_state();
        g_state.M = 1;
        g_state.R = 0x5A5AULL;
        g_state.payload_miN = 0ULL;
        g_stub_scch_ok = 1;
        g_stub_facch_ok = 0;
        g_stub_scch_places_register = 1000ULL;
        (void)route_frame(k_liches[i]);
        rc |= expect_int("unconfirmed frame: nothing played", g_voice_calls, 0);
        rc |= expect_u64("unconfirmed frame: the shared register kept", g_state.payload_miN, 0ULL);
    }
    return rc;
}

/* A standalone Type-D header (LICH 0x61) arriving with a key loaded and the cipher clear, whose own FACCH1 VCALL selects
   Scramble: its slots are stepped before its signalling, as main steps them, with the cipher still clear, so it takes
   none of the PN sequence and the first voice frame starts at the key. */
static int
test_standalone_header_steps_with_its_entry_cipher(void) {
    reset_state();
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_state.nxdn_payload_mi = 0ULL;
    g_stub_scch_ok = 0;
    g_stub_facch_selects_scramble = 1;
    (void)route_frame(0x61U);
    int rc = 0;
    rc |= expect_int("header vcall: scramble selected", (int)g_state.nxdn_cipher_type, 1);
    rc |= expect_int("header vcall: no PN slot stepped", g_lfsr_calls, 0);
    rc |= expect_u64("header vcall: the register untouched", g_state.nxdn_payload_mi, 0ULL);
    return rc;
}

/* A standalone header (0x61) on a running Scramble call whose FACCH1 selects DES and delivers its VCALL_IV: the header's
   slots were stepped before its signalling, as main steps them, so the IV it delivered is the working IV after the
   frame, not a scrambler step over it. */
static int
test_standalone_header_keeps_its_iv(void) {
    reset_state();
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 1;
    g_state.nxdn_payload_mi = 777ULL;
    g_stub_scch_ok = 0;
    g_stub_facch_delivers_iv = 0x1122334455667788ULL;
    (void)route_frame(0x61U);
    int rc = 0;
    rc |= expect_int("header iv: the scrambler's slots stepped first", g_lfsr_calls, 4);
    rc |= expect_u64("header iv: the received IV kept", g_state.nxdn_payload_mi, 0x1122334455667788ULL);
    rc |= expect_int("header iv: still on air", g_state.nxdn_iv_on_air, 1);
    return rc;
}

/* A standalone header (0x61) opening a Scramble call (the register not yet loaded) whose FACCH1 VCALL loads another
   key: as main, its four slots run the register before its signalling, loaded from the key it had; the new key reloads
   it only where a position says. */
static int
test_standalone_header_rekey_as_main(void) {
    reset_state();
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 1;
    g_state.nxdn_payload_mi = 0ULL;
    g_stub_scch_ok = 0;
    g_stub_facch_loads_key = 0x1234ULL;
    (void)route_frame(0x61U);
    int rc = 0;
    rc |= expect_int("header rekey: four slots stepped", g_lfsr_calls, 4);
    rc |= expect_u64("header rekey: loaded from the key it had, then run on", g_state.nxdn_payload_mi, 0x5A5EULL);
    rc |= expect_u64("header rekey: the new key loaded", g_state.R, 0x1234ULL);
    return rc;
}

/* A Japanese DCR SB0/PICH header (LICH 0x08) has no SCCH or superframe SACCH: its slots are stepped before its SACCH2
   decodes, as they always were, so the SACCH2's first-block reset (the register reloads from the key) stands for the
   voice after it. */
static int
test_dcr_header_keeps_its_scrambler_reset(void) {
    reset_state();
    g_state.nxdn_cipher_type = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_payload_mi = 777ULL;
    g_stub_sacch2_resets_register = 1;
    (void)route_frame(0x08U);
    return expect_u64("dcr header: reset kept", g_state.nxdn_payload_mi, 0ULL);
}

/* On a confirmed carrier, a data frame whose only checked content is an SCCH TS 1-E does not define shows nothing about
   the carrier: it neither stamps it active nor extends the scanner's hold. A valid one does (the control). Read on a
   plain conventional receiver, whose stamp follows the transmission's confirmation: a conventional -Y scan's hold also
   needs each frame's own content proven (issue #834), which a lone SCCH is not. */
static int
test_diagnostic_only_frame_holds_no_scan(void) {
    int rc = 0;
    for (int valid = 0; valid < 2; valid++) {
        reset_state();
        g_state.nxdn_confirmed = 1;
        g_stub_facch_ok = 0;
        g_stub_scch_ok = 1;
        g_stub_scch_invalid = valid ? 0 : 1;
        g_state.last_cc_sync_time = 1000;
        (void)route_frame(0x70U); /* data only: SCCH and two FACCH1 halves */
        rc |= expect_int(valid ? "valid scch: carrier stamped active" : "diagnostic scch: carrier stamp kept",
                         g_state.last_cc_sync_time > 1000, valid);
    }
    return rc;
}

/* Under a forced scrambler (-4) with its key, a fully stolen Type-D frame whose SCCH failed (no position) still takes
   its four PN slots: the register runs on across them, only the absolute placement waiting for a checked position. */
static int
test_forced_scramble_steps_a_fully_stolen_frame_without_position(void) {
    reset_state();
    g_state.M = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_state.nxdn_payload_mi = 777ULL;
    g_stub_scch_ok = 0;
    (void)route_frame(0x70U);
    int rc = 0;
    rc |= expect_int("forced, no position: nothing placed", g_positioned_part, -1);
    rc |= expect_int("forced, no position: four slots stepped", g_lfsr_calls, 4);
    rc |= expect_u64("forced, no position: the register ran on", g_state.nxdn_payload_mi, 781ULL);
    return rc;
}

/* A Type-D frame of the non-superframe structure (LICH 0x61: FACCH1 in both halves, USC 00, TS 1-E Table 5.2-1) is no
   frame of the voice superframe. Under a forced scrambler with a key and a cipher still clear, one whose SCCH failed
   selects nothing and takes no PN slots: the first voice frame starts at the key. */
static int
test_forced_scramble_skips_a_standalone_header(void) {
    reset_state();
    g_state.M = 1;
    g_state.R = 0x5A5AULL;
    g_state.nxdn_cipher_type = 0;
    g_state.nxdn_payload_mi = 0ULL;
    g_stub_scch_ok = 0;
    (void)route_frame(0x61U);
    int rc = 0;
    rc |= expect_int("standalone header: no PN slot stepped", g_lfsr_calls, 0);
    rc |= expect_int("standalone header: no scrambler selected", (int)g_state.nxdn_cipher_type, 0);

    /* Its single SCCH, valid, reads as structure 00 (4/4 or single, TS 1-E Table 6.3-1): it places nothing, forced
       Scramble or not. With Scramble already running, the header's slots run the register on as they always did
       (origin/main's nxdn_apply_data_frame_lfsr() for every data frame). */
    for (int running = 0; running < 3; running++) {
        reset_state();
        g_state.M = running == 2 ? 0 : 1; /* the running case once more without a forced scrambler */
        g_state.R = 0x5A5AULL;
        g_state.nxdn_cipher_type = running != 0 ? 1U : 0U;
        g_state.nxdn_payload_mi = 777ULL;
        g_stub_scch_ok = 1;
        g_stub_scch_part = 4U;
        g_stub_scch_places_register = 1000ULL;
        (void)route_frame(0x61U);
        rc |= expect_int(running ? "running header: nothing placed" : "valid header: nothing placed", g_placements, 0);
        rc |= expect_u64(running ? "running header: four slots run on" : "valid header: the register kept",
                         g_state.nxdn_payload_mi, running ? 781ULL : 777ULL);
        rc |= expect_int(running ? "running header: scramble kept" : "valid header: no scrambler selected",
                         (int)g_state.nxdn_cipher_type, running ? 1 : 0);
    }
    return rc;
}

/* An NXDN48 transmission whose first frame's FACCH1 passed on its own (isolated: the check waits) is confirmed by the
   next frame's spacing. That second frame, data only with an SCCH TS 1-E does not define and a failed FACCH1, has no
   proven content of its own; its spacing counts once as proof of the first frame's content, so it is heard as PROVEN
   content (the -Y step's and the quiet check's note) and starts the carrier's activity stamp for the transmission it
   confirmed: on a plain conventional receiver, as test_diagnostic_only_frame_holds_no_scan(), and on a conventional -Y
   scan (issue #834), whose hold otherwise needs each frame's own content proven, the scanner's 2 s hold. A later
   diagnostic frame extends neither, and a later frame that checked nothing only runs on: a plain receiver stamps the
   confirmed transmission's carrier for it, and a -Y scan's hold is not refreshed. */
static int
spacing_confirmation_case(int y_scan) {
    reset_state();
    g_opts.scanner_mode = y_scan;
    g_state.last_cc_sync_time = 1000;
    g_stub_scch_ok = 0;
    g_stub_facch_ok = 1;
    (void)route_nxdn48_frame_at(0x62U, 30000U);
    int rc = expect_int("pending facch: not yet confirmed", nxdn_confirm_is_confirmed(&g_state), 0);
    rc |= expect_int("pending facch: no stamp yet", (int)g_state.last_cc_sync_time, 1000);
    rc |= expect_int("pending facch: no proven content yet", (int)g_state.scan_y_content_seq, 0);
    g_stub_scch_ok = 1;
    g_stub_scch_invalid = 1;
    g_stub_facch_ok = 0;
    (void)route_nxdn48_frame_at(0x62U, 30192U);
    rc |= expect_int("spacing confirmed the transmission", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("spacing confirmation: the first frame's content proven once", (int)g_state.scan_y_content_seq, 1);
    rc |= expect_int(y_scan ? "spacing confirmation: the -Y hold started" : "spacing confirmation: the carrier stamped",
                     (int)g_state.last_cc_sync_time, (int)dsd_decode_time() + (y_scan ? 2 : 0));
    g_state.last_cc_sync_time = 1000;
    (void)route_nxdn48_frame_at(0x62U, 30384U);
    rc |= expect_int("later diagnostic frame: the stamp not extended", (int)g_state.last_cc_sync_time, 1000);
    g_stub_scch_ok = 0;
    g_stub_scch_invalid = 0;
    (void)route_nxdn48_frame_at(0x62U, 30576U);
    rc |= expect_int(y_scan ? "later unchecked frame: the -Y hold not refreshed"
                            : "later unchecked frame: the confirmed carrier stamped",
                     (int)g_state.last_cc_sync_time, y_scan ? 1000 : (int)dsd_decode_time());
    rc |= expect_int("later frames: no further proven content", (int)g_state.scan_y_content_seq, 1);
    return rc;
}

static int
test_spacing_confirmation_starts_the_scan_hold(void) {
    return spacing_confirmation_case(0) | spacing_confirmation_case(1);
}

/* A frame whose SCCH is undefined content (its "Type-D" layout rolled back at the frame's end) and whose FACCH1 is a
   control channel's CCH_INFO, which verifies a Type-C site: the rollback undoes only the SCCH's layout, never the
   Type-C correction, so later VCALLs and IVs are not read with Type-D's 11-bit IDs. */
static int
test_rollback_keeps_a_verified_type_c(void) {
    reset_state();
    DSD_SNPRINTF(g_state.nxdn_location_category, sizeof(g_state.nxdn_location_category), "%s", "Type-D");
    g_state.nxdn_site.type_c = 0U;
    g_stub_scch_ok = 1;
    g_stub_scch_invalid = 1;
    g_stub_facch_ok = 1;
    g_stub_facch_notes_type_c = 1;
    (void)route_frame(0x73U);
    int rc = 0;
    rc |= expect_int("rollback: type-c verified", g_state.nxdn_site.type_c, 1);
    rc |= expect_string("rollback: no type-d layout after a type-c correction", g_state.nxdn_location_category, " ");
    return rc;
}

/* Issue #834: every frame names the FSW the hunt accepted it on (all of it, at the polarity it was accepted at), and a frame read whole arms the recording for the next frame's FSW where it ends, so the hunt reads
   that FSW on the grid this frame was read on; one a LICH refused, read 8 dibits in, arms nothing. */
static int
test_frame_places_the_grid_on_the_next_fsw(void) {
    int rc = 0;

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_POS;
    rc |= expect_int("frame accepted", route_frame(0x32U), 1);
    rc |= expect_int("fsw named", g_note_calls, 1);
    rc |= expect_string("fsw word", g_note_word, NXDN_FSW_DIBITS);
    rc |= expect_int("next fsw armed", g_hunt_arm_calls, 1);
    rc |= expect_int("armed where the frame ends", (int)g_hunt_arm_at, 182);

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_NEG;
    (void)route_frame(0x32U);
    rc |= expect_string("inverted fsw word", g_note_word, INV_NXDN_FSW_DIBITS);

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_POS;
    rc |= expect_int("unsupported lich rejected", route_frame(0x7FU), 0);
    rc |= expect_int("rejected frame named its fsw", g_note_calls, 1);
    rc |= expect_int("rejected frame arms nothing", g_hunt_arm_calls, 0);

    return rc;
}

/* Issue #1055: the move the FSW's raw measurement queued is settled once the LICH is read, and only there: given back
   when the LICH fails its parity or names no supported channel, and when it passes, the slicer is set from the LICH
   before the frame reads its ninth symbol, if the anchor says all eight were read on the moved grid (only to widen the
   rails: dsd_sync_widen_thresholds_outer_only(), SYNC_CALIBRATION). */
static int
test_frame_settles_the_fsw_move(void) {
    int rc = 0;

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_POS;
    rc |= expect_int("passing lich: frame accepted", route_frame(0x32U), 1);
    rc |= expect_int("passing lich: settled once", g_settle_calls, 1);
    rc |= expect_int("passing lich: settled as passed", g_settle_lich_ok, 1);
    rc |= expect_int("passing lich: settled after the lich", (int)g_settle_at, DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS);
    rc |= expect_int("no move read on: fsw warm start kept", g_lich_warm_calls, 0);

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_settle_answer = 1;
    rc |= expect_int("moved grid: frame accepted", route_frame(0x32U), 1);
    rc |= expect_int("moved grid: slicer set once", g_lich_warm_calls, 1);
    rc |= expect_int("moved grid: from the lich's symbols", g_lich_warm_len, DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS);
    rc |= expect_int("moved grid: before the ninth symbol", (int)g_lich_warm_at, DSD_SYMBOL_ANCHOR_NXDN_LICH_SYMBOLS);

    reset_state();
    g_state.carrier = 1;
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_state.lastsynctype = DSD_SYNC_NXDN_POS;
    g_settle_answer = 1;
    prepare_frame_stream(0x01U, 1);
    (void)nxdn_frame(&g_opts, &g_state);
    rc |= expect_int("parity failure: settled once", g_settle_calls, 1);
    rc |= expect_int("parity failure: move given back", g_settle_lich_ok, 0);
    rc |= expect_int("parity failure: no warm start", g_lich_warm_calls, 0);

    reset_state();
    g_state.synctype = DSD_SYNC_NXDN_POS;
    g_settle_answer = 1;
    rc |= expect_int("unsupported lich: rejected", route_frame(0x7FU), 0);
    rc |= expect_int("unsupported lich: settled once", g_settle_calls, 1);
    rc |= expect_int("unsupported lich: move given back", g_settle_lich_ok, 0);
    rc |= expect_int("unsupported lich: no warm start", g_lich_warm_calls, 0);

    return rc;
}

/* Issue #834: on a conventional -Y scan the hold needs the frame's own content proven (a strong CRC, or a weak streak the
   frame completes), not only the transmission's confirmation.
   Receiver noise after a call passes the sync word and the LICH parity, and the confirmation lets it through; it must
   not refresh the hold, so the row leaves once -t has run past the last checked frame's 2 s hold. A call whose frames
   keep passing checks keeps the hold past -t. Trunked receivers, a trunked -Y scan and a plain conventional receiver
   keep the transmission's hold. */
/* The frames are outbound (LICH 0x33, RTCH voice with FACCH), which a trunked receiver also takes. */
static void
y_hold_at(time_t t) {
    dsd_decode_clock_use_test((uint64_t)t * 1000000000ULL);
}

static int
y_hold_case(int scanner_mode, int trunk_enable, time_t want_after_noise) {
    reset_state();
    g_opts.scanner_mode = scanner_mode;
    g_opts.trunk_enable = trunk_enable;
    g_stub_sacch_ok = g_stub_scch_ok = g_stub_cac_ok = 0;
    g_stub_facch_ok = 1;
    y_hold_at(2000);
    int rc = expect_int("checked call frame routed", route_frame(0x33U), 1);
    g_stub_facch_ok = 0; /* noise: the LICH passes, no check does */
    y_hold_at(2001);
    rc |= expect_int("noise frame routed", route_frame(0x33U), 1);
    rc |= expect_int("noise frame inside the confirmed transmission", nxdn_confirm_is_confirmed(&g_state), 1);
    rc |= expect_int("hold after the noise frame", (int)g_state.last_cc_sync_time, (int)want_after_noise);
    return rc;
}

static int
test_y_scan_hold_needs_a_checked_frame(void) {
    int rc = 0;

    reset_state();
    g_opts.scanner_mode = 1;
    g_opts.trunk_hangtime = 1;
    g_stub_sacch_ok = g_stub_scch_ok = g_stub_cac_ok = 0;
    g_stub_facch_ok = 1;
    /* A 4 s call whose frames all pass their FACCH CRC: each holds the row 2 s past it, so -t never runs out. */
    for (time_t t = 1000; t <= 1004; t++) {
        y_hold_at(t);
        rc |= expect_int("checked call frame routed", route_frame(0x33U), 1);
        rc |= expect_int("a checked frame holds the row 2 s", (int)g_state.last_cc_sync_time, (int)t + 2);
        rc |=
            expect_int("held past -t", (int)(dsd_decode_time() - g_state.last_cc_sync_time) > g_opts.trunk_hangtime, 0);
    }
    const double checked_m = g_state.last_cc_sync_time_m;
    /* Then receiver noise, one frame a second: the hold stays on the last checked frame. */
    g_stub_facch_ok = 0;
    for (time_t t = 1005; t <= 1008; t++) {
        y_hold_at(t);
        rc |= expect_int("noise frame routed", route_frame(0x33U), 1);
        rc |= expect_int("noise leaves the hold", (int)g_state.last_cc_sync_time, 1006);
        rc |= expect_int(
            "noise leaves the mono stamp",
            (g_state.last_cc_sync_time_m - checked_m) < 1e-9 && (checked_m - g_state.last_cc_sync_time_m) < 1e-9, 1);
    }
    /* -t (1 s) past the 2 s hold: the hangtime rule is due, and the row leaves. */
    rc |= expect_int("-t past the hold: due",
                     (int)(dsd_decode_time() - g_state.last_cc_sync_time) > g_opts.trunk_hangtime, 1);

    /* A lone short CRC a noise frame passes by chance (a 6-bit SACCH, about 1 in 64) is no proven content: it keeps
       no row. Two in a row complete a weak streak, as a real call's do, and hold it again. */
    g_stub_sacch_ok = 1;
    y_hold_at(1009);
    rc |= expect_int("lone short crc routed", route_frame(0x33U), 1);
    rc |= expect_int("a lone short crc leaves the hold", (int)g_state.last_cc_sync_time, 1006);
    rc |= expect_int(
        "a lone short crc leaves the mono stamp",
        (g_state.last_cc_sync_time_m - checked_m) < 1e-9 && (checked_m - g_state.last_cc_sync_time_m) < 1e-9, 1);
    y_hold_at(1010);
    rc |= expect_int("second short crc routed", route_frame(0x33U), 1);
    rc |= expect_int("a completed weak streak holds the row 2 s", (int)g_state.last_cc_sync_time, 1012);
    g_stub_sacch_ok = 0;

    rc |= y_hold_case(1, 1, 2003); /* a trunked -Y scan: the transmission's hold, 2 s past the noise frame */
    rc |= y_hold_case(0, 1, 2001); /* a trunked receiver: the carrier stamp on the noise frame */
    rc |= y_hold_case(0, 0, 2001); /* a plain conventional receiver: the same */

    y_hold_at(1042);
    return rc;
}

/* A composite voice frame (RTCH_C, LICH 0x75, Type-C known) on the followed traffic channel F, which is not this
   site's control channel when @p foreign: another channel's frame. The -4 scrambler with a key is set, the cipher
   clear, and the scan hold unset. */
static void
limazulu_case(int foreign) {
    reset_state();
    g_state.nxdn_site.type_c = 1U;
    g_opts.trunk_enable = 1;
    g_opts.trunk_is_tuned = foreign ? 1 : 0;
    g_state.trunk_vc_freq[0] = 451000000;
    g_state.p25_cc_freq = 452000000;
    g_state.trunk_cc_freq = 452000000;
    g_state.M = 1;
    g_state.R = 0x1234ULL;
    g_state.nxdn_cipher_type = 0U;
    g_state.last_cc_sync_time = 0;
}

/* Another channel's voice frame takes nothing of the LimaZulu tweak (-DLZ=ON, NXDN_FRAME_ROUTING_LZ): it forces no
   scrambler on the followed call and holds no scan (issue #903). The followed channel's own frame still takes both. */
static int
test_foreign_voice_frame_skips_the_limazulu_tweak(void) {
    limazulu_case(1);
    int rc = expect_int("foreign voice frame routed", route_frame(0x75U), 1);
    rc |= expect_int("foreign voice frame: no forced scrambler", (int)g_state.nxdn_cipher_type, 0);
    rc |= expect_int("foreign voice frame: no scan hold", (int)g_state.last_cc_sync_time, 0);
#ifdef LIMAZULUTWEAKS
    limazulu_case(0);
    rc |= expect_int("own voice frame routed", route_frame(0x75U), 1);
    rc |= expect_int("own voice frame: forced scrambler", (int)g_state.nxdn_cipher_type, 1);
    rc |= expect_int("own voice frame: scan hold", g_state.last_cc_sync_time != 0, 1);
#endif
    return rc;
}

int
main(void) {
    int rc = 0;

    /* Decode time, in whole seconds past the stamps the cases seed (1000 s). */
    dsd_decode_clock_use_test(1042000000000ULL);
    rc |= test_control_channel_routes_and_reliability();
    rc |= test_release_ends_the_voice();
    rc |= test_voice_takes_each_bit_confidence();
    rc |= test_lich48_reads_by_its_checked_content();
    rc |= test_bad_frame_and_filter_gates();
    rc |= test_public_frame_entry_lich_collection();
    rc |= test_lfsr_and_scanner_state();
    rc |= test_unconfirmed_frame_is_inert();
    rc |= test_short_crc_confirms_only_when_repeated();
    rc |= test_nxdn48_checks_confirm_only_frames_that_run();
    rc |= test_frame_split_by_a_carrier_boundary_is_dropped();
    rc |= test_frame_cut_by_an_input_interruption_is_dropped();
    rc |= test_frame_channel_follows_the_lich();
    rc |= test_composite_control_channel_lich();
    rc |= test_frame_retuned_by_its_scch_stops();
    rc |= test_type_d_category_outlives_only_a_confirmed_frame();
    rc |= test_undefined_scch_layout_stays_with_its_frame();
    rc |= test_stolen_slots_step_after_the_scch_places_the_register();
    rc |= test_retuned_frame_steps_no_cipher();
    rc |= test_scch_position_uses_the_frames_cipher();
    rc |= test_forced_scramble_on_a_fully_stolen_frame();
    rc |= test_type_c_scramble_placed_after_its_vcall();
    rc |= test_rollback_keeps_a_verified_type_c();
    rc |= test_diagnostic_only_frame_holds_no_scan();
    rc |= test_forced_scramble_steps_a_fully_stolen_frame_without_position();
    rc |= test_forced_scramble_skips_a_standalone_header();
    rc |= test_standalone_header_steps_with_its_entry_cipher();
    rc |= test_standalone_header_keeps_its_iv();
    rc |= test_standalone_header_rekey_as_main();
    rc |= test_spacing_confirmation_starts_the_scan_hold();
    rc |= test_withheld_voice_steps_the_scrambler();
    rc |= test_dcr_header_keeps_its_scrambler_reset();
    rc |= test_unconfirmed_frame_keeps_the_shared_register();
    rc |= test_frame_places_the_grid_on_the_next_fsw();
    rc |= test_frame_settles_the_fsw_move();
    rc |= test_y_scan_hold_needs_a_checked_frame();
    rc |= test_foreign_voice_frame_skips_the_limazulu_tweak();
    dsd_decode_clock_use_system();

    if (rc == 0) {
        DSD_FPRINTF(stdout, "NXDN_FRAME_ROUTING: OK\n");
    }
    return rc;
}
