// SPDX-License-Identifier: ISC
/*-------------------------------------------------------------------------------
 * dmr_flco.c
 * DMR Full Link Control, Short Link Control, TACT/CACH and related funtions
 *
 * Portions of link control/voice burst/vlc/tlc from LouisErigHerve
 * Source: https://github.com/LouisErigHerve/dsd/blob/master/src/dmr_sync.c
 *
 * LWVMOBILE
 * 2022-12 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/runtime/decode_clock.h>

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dsd_time.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/heard_talkgroup.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "dmr_address_layout.h"
#include "dmr_cach_assembly.h"
#include "dmr_call_channel.h"
#include "dmr_crc_provenance.h"
#include "dmr_hytera.h"
#include "dmr_mono_slot.h"
#include "dmr_slot_reset.h"
#include "dmr_t3_channels_internal.h"
#include "dmr_tiii_site.h"
#include "dmr_trunk_named.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"

static void dmr_slco(dsd_opts* opts, dsd_state* state, uint8_t slco_bits[], int voice_payload);
static inline int dmr_slot_is_known(const dsd_state* state);
static inline void dmr_print_slot_tag(const dsd_state* state);

static inline int
dmr_slot_is_known(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    return state->currentslot == 0 || state->currentslot == 1;
}

static inline void
dmr_print_slot_tag(const dsd_state* state) {
    if (dmr_slot_is_known(state)) {
        DSD_FPRINTF(stderr, " SLOT %d", ((state->currentslot & 1) + 1));
    } else {
        DSD_FPRINTF(stderr, " SLOT ?");
    }
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    uint8_t* lc_bits;
    uint32_t CRCCorrect;
    uint32_t* IrrecoverableErrors;
    uint8_t type;
    /* The caller's FEC verdict as handed in: 1 when the LC's FEC failed (the embedded form of a Hytera Enhanced LC
       always reads so). dmr_flco_detect_invalid_hytera_enhanced() later marks a clean Hytera Enhanced voice header
       irrecoverable too, only to route it to its own handler. */
    uint8_t fec_failed;

    uint8_t pf;
    uint8_t reserved;
    uint8_t flco;
    uint8_t fid;
    /* The FLCO and FID as received, before the Kenwood scrambler and Capacity Max talker alias/GPS forms are
       normalised onto FID 0 (dmr_flco_detect_kenwood_sc(), dmr_flco_store_flco_and_normalize()). */
    uint8_t raw_flco;
    uint8_t raw_fid;
    uint8_t so;
    /* This LC's own service options, before the classification hysteresis filters the privacy bit into `so`: what the
       call record keeps as the call's checked encryption indication (dsd_call_crypto_update::enc_observed). */
    uint8_t lc_so;
    /* This LC's service options as received, before a Kenwood scrambler LC's privacy bit is taken off under -9
       (dmr_flco_detect_kenwood_sc()): what the call record keeps of such an LC's privacy (dmr_flco_record_so()). */
    uint8_t received_so;
    uint32_t target;
    uint32_t source;

    int restchannel;
    int is_cap_plus;
    int is_alias;
    int is_gps;
    int is_xpt;

    uint8_t xpt_hand;
    uint8_t xpt_free;
    uint8_t xpt_int;
    uint8_t target_hash[24];
    uint8_t tg_hash;

    uint8_t slot;
    uint8_t burst_slot;
    uint8_t slot_collapsed;
    uint8_t slot_idx;
    /* The slot whose call's encryption this LC tells, and whether that slot is known: the slot it is decoded on, after
       any fold onto slot 0 (dmr_mono_folds_standalone_burst()). */
    uint8_t voice_slot;
    uint8_t voice_slot_known;
    uint8_t unk;
    /* A Kenwood scrambler LC (dmr_flco_is_kenwood_sc_lc()), fixed at init: read as a standard FID 0 LC. */
    uint8_t is_kenwood_sc;
    /* This LC is a voice channel user (dmr_flco_opens_voice_call()), fixed at init: only such an LC opens a call, holds
       the scan, arms or releases the encryption lockout, moves the slot's encryption classification, ends a voice hold
       and shows service options. */
    uint8_t voice_user;
    int protected_lc;
} dmr_flco_ctx;

/* Whether this LC's own check passed. CRCCorrect is also 1 for a full LC -F accepted by RAS, which the burst handler
   flags for the slot: such an LC keeps decoding and following, but names no identity in the received identity record. */
static int
dmr_flco_crc_checked(const dmr_flco_ctx* ctx) {
    return ctx->CRCCorrect == 1U && *ctx->IrrecoverableErrors == 0U
           && ctx->state->event_crc_invalid[ctx->slot_idx] == 0U;
}

static int
dmr_flco_show_keys(const dmr_flco_ctx* ctx) {
    return (ctx != NULL && ctx->opts != NULL) ? ctx->opts->show_keys : 0;
}

/* The Basic Privacy and Hytera key a call is decrypted with: K, K1, K2, K3, K4, H, then basic_key_present and
   hytera_key_segments. */
typedef struct {
    unsigned long long int words[6];
    uint8_t flags[2];
} dmr_flco_call_key;

/* The key the LC's call on its slot is keyed with. Where the talkgroup key autoload keys its voice (no forced key, no
   ALG ID), that is the key its own talkgroup leaves (keyring_dmr_tg_autoload_preview()), never the working key another
   talkgroup's call loaded; otherwise the working key. Only an LC whose check passed names its call's talkgroup: one
   whose checksum failed shows the working key the voice is keyed with. */
static void
dmr_flco_call_key_of(const dmr_flco_ctx* ctx, dmr_flco_call_key* key) {
    const dsd_state* state = ctx->state;
    const int live_algid = ctx->slot == 0U ? state->payload_algid : state->payload_algidR;
    if (ctx->CRCCorrect == 1U && state->M == 0 && live_algid == 0 && ctx->slot < DSD_CALL_STATE_SLOT_COUNT) {
        keyring_dmr_tg_autoload_preview(state, ctx->slot, ctx->target, key->words, key->flags);
        return;
    }
    key->words[0] = state->K;
    key->words[1] = state->K1;
    key->words[2] = state->K2;
    key->words[3] = state->K3;
    key->words[4] = state->K4;
    key->words[5] = state->H;
    key->flags[0] = state->basic_key_present;
    key->flags[1] = state->hytera_key_segments;
}

static unsigned int
dmr_flco_hytera_key_segment_count(const dmr_flco_call_key* key) {
    const int hytera_present = dsd_key_hytera_words_present(key->words[1], key->flags[1]);
    if (!hytera_present && key->words[2] == 0ULL && key->words[3] == 0ULL && key->words[4] == 0ULL) {
        return 0U;
    }
    if (key->flags[1] == 1U || key->flags[1] == 2U || key->flags[1] == 4U) {
        return key->flags[1];
    }
    if (key->words[3] != 0ULL || key->words[4] != 0ULL) {
        return 4U;
    }
    if (key->words[2] != 0ULL) {
        return 2U;
    }
    return 1U;
}

static const char*
dmr_flco_format_hytera_basic_key(char* key_text, size_t key_text_size, const dmr_flco_ctx* ctx,
                                 const dmr_flco_call_key* key, unsigned int segment_count) {
    if (segment_count == 2U || segment_count == 4U) {
        const unsigned long long segments[4] = {key->words[1], key->words[2], key->words[3], key->words[4]};
        return dsd_secret_format_u64_segments(key_text, key_text_size, dmr_flco_show_keys(ctx), segments,
                                              segment_count);
    }
    return dsd_secret_format_hex(key_text, key_text_size, dmr_flco_show_keys(ctx), key->words[1] & 0xFFFFFFFFFFULL, 10U,
                                 0);
}

static void
dmr_flco_print_type_color(uint8_t type, const char* type1_color, const char* type2_color, const char* type3_color) {
    if (type == 1) {
        DSD_FPRINTF(stderr, "%s \n", type1_color);
    }
    if (type == 2) {
        DSD_FPRINTF(stderr, "%s \n", type2_color);
    }
    if (type == 3) {
        DSD_FPRINTF(stderr, "%s", type3_color);
    }
}

void
dmr_note_burst_slot(const dsd_opts* opts, dsd_state* state, int slot) {
    if (!state) {
        return;
    }
    if (slot < 0) {
        dmr_note_burst_slot(opts, state, 0);
        dmr_note_burst_slot(opts, state, 1);
        return;
    }
    const uint8_t lane = (uint8_t)(slot & 1);
    const int folds = opts != NULL && dmr_mono_folds_standalone_burst(opts, state);
    dsd_position_dmr_note_lane_burst(state, folds ? 0U : lane, lane);
}

void
dmr_note_burst_lane(const dsd_opts* opts, dsd_state* state) {
    if (state) {
        dmr_note_burst_slot(opts, state, state->currentslot & 1);
    }
}

void
dmr_note_unread_burst(const dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    /* A repeater's burst whose CACH was not read names no lane: both. An MS-sourced or direct-mode burst has no CACH:
       its reader reads its voice and LCs on lane 0, and a direct-mode slot 2 burst's data on lane 1 as well. */
    if (DSD_SYNC_IS_DMR_BS(state->synctype)) {
        dmr_note_burst_slot(opts, state, -1);
        return;
    }
    dmr_note_burst_slot(opts, state, 0);
    if (state->dmr_dm_sync_slot == 2U) {
        dmr_note_burst_slot(opts, state, 1);
    }
}

/* A Kenwood scrambler LC: a checked FID 0x20 LC with PF and the SO privacy bit set, read as a standard FID 0 LC. */
static int
dmr_flco_is_kenwood_sc_lc(const dmr_flco_ctx* ctx) {
    const int crc_ok = (*ctx->IrrecoverableErrors == 0U && ctx->CRCCorrect == 1U);
    return crc_ok && ctx->pf == 1U && ctx->raw_fid == 0x20U && (ctx->so & 0x40U) == 0x40U;
}

static void
dmr_flco_ctx_init(dmr_flco_ctx* ctx, dsd_opts* opts, dsd_state* state, uint8_t lc_bits[], uint32_t CRCCorrect,
                  uint32_t* IrrecoverableErrors, uint8_t type) {
    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->opts = opts;
    ctx->state = state;
    ctx->lc_bits = lc_bits;
    ctx->CRCCorrect = CRCCorrect;
    ctx->IrrecoverableErrors = IrrecoverableErrors;
    ctx->fec_failed = (uint8_t)(*IrrecoverableErrors != 0U);
    ctx->type = type;
    ctx->restchannel = -1;

    const int collapse = dmr_mono_folds_standalone_burst(opts, state);
    ctx->burst_slot = (uint8_t)(state->currentslot & 1);
    ctx->slot_collapsed = (uint8_t)(collapse && ctx->burst_slot != 0);
    if (collapse) {
        state->currentslot = 0;
    }
    ctx->voice_slot = (uint8_t)(state->currentslot & 1);
    ctx->voice_slot_known = (uint8_t)(dmr_slot_is_known(state) != 0);

    ctx->slot = state->currentslot;
    ctx->slot_idx = (ctx->slot >= 2) ? 1 : ctx->slot;
    ctx->pf = lc_bits[0];
    ctx->reserved = lc_bits[1];
    ctx->flco = (uint8_t)convert_bits_into_output(&lc_bits[2], 6);
    ctx->fid = (uint8_t)convert_bits_into_output(&lc_bits[8], 8);
    ctx->raw_flco = ctx->flco;
    ctx->raw_fid = ctx->fid;
    ctx->so = (uint8_t)convert_bits_into_output(&lc_bits[16], 8);
    ctx->lc_so = ctx->so;
    ctx->received_so = ctx->so;
    ctx->target = (uint32_t)convert_bits_into_output(&lc_bits[24], 24);
    ctx->source = (uint32_t)convert_bits_into_output(&lc_bits[48], 24);
    ctx->is_kenwood_sc = (uint8_t)(dmr_flco_is_kenwood_sc_lc(ctx) != 0);
    // A terminator of FLCO 0x30 is a TD_LC (FID 0x00) or another vendor's LC of that number, never a voice channel user.
    ctx->voice_user = (uint8_t)(dmr_flco_opens_voice_call(ctx->raw_fid, ctx->raw_flco, ctx->is_kenwood_sc) != 0
                                && !(type == 2U && ctx->raw_flco == 0x30U));
}

static void
dmr_flco_detect_kenwood_sc(dmr_flco_ctx* ctx) {
    if (ctx->is_kenwood_sc) {
        ctx->pf = 0;
        ctx->fid = 0;
        if (ctx->state->ken_sc == 1) {
            ctx->so ^= 0x40;
        }
    }
}

/* Whether the call record takes this Kenwood scrambler LC's call as scrambled and decryptable. With the scrambler key
   loaded (-9) decoding reads such a call as clear: the privacy bit is off the service options the voice path, the
   audio gate, the encryption lockout and the scan hold act on (dmr_flco_detect_kenwood_sc()), and the scrambler key is
   applied to the voice. The record says what was received instead: encrypted, with the received privacy bit, and
   decryptable (dmr_flco_publish_crypto()). Only where the LC's own check passed (dmr_flco_crc_checked(): never a RAS
   acceptance under -F) and the cleared bit took effect through the slot's classification hysteresis: while an
   established encrypted classification keeps the live privacy bit, the call is published as the decoder acts on it,
   so the record's classification, the lockout's key check and the scan voice gate's reading of the record agree. Its
   received privacy bit is the call's checked encryption evidence either way (dmr_flco_kenwood_checked_under_key()). */
static int
dmr_flco_kenwood_checked_under_key(const dmr_flco_ctx* ctx) {
    return ctx->is_kenwood_sc != 0U && ctx->state->ken_sc == 1 && dmr_flco_crc_checked(ctx);
}

static int
dmr_flco_kenwood_descrambled(const dmr_flco_ctx* ctx) {
    return dmr_flco_kenwood_checked_under_key(ctx) && (ctx->so & 0x40U) == 0U;
}

/* This checked LC's own privacy bit as the call record keeps it (dsd_call_crypto_update::enc_observed): a Kenwood
   scrambler LC's under -9 whose own check passed is the received one, also while the hysteresis still keeps the live
   bit; any other LC's is its own before the hysteresis (lc_so). */
static int
dmr_flco_lc_privacy_observed(const dmr_flco_ctx* ctx) {
    const uint8_t so = dmr_flco_kenwood_checked_under_key(ctx) ? ctx->received_so : ctx->lc_so;
    return (so & 0x40U) != 0U;
}

/* The service options the call record takes for @p so (the live ones, or this LC's own): with the received privacy
   bit back where dmr_flco_kenwood_descrambled() says so; otherwise as they are. */
static uint8_t
dmr_flco_record_so(const dmr_flco_ctx* ctx, uint8_t so) {
    if (dmr_flco_kenwood_descrambled(ctx)) {
        return (uint8_t)(so | (ctx->received_so & 0x40U));
    }
    return so;
}

// A verified Kirisun LC sets its slot's late-entry mode for the call (issue #657: never the user's opts->dmr_le).
static void
dmr_flco_detect_kirisun_le(dmr_flco_ctx* ctx, int crc_ok) {
    if (crc_ok && ctx->fid == 0x0A) {
        dmr_le_vendor_set(ctx->state, ctx->slot_idx,
                          ((ctx->so & 0x40U) != 0U) ? DMR_LE_VENDOR_KIRISUN_ENC : DMR_LE_VENDOR_KIRISUN_CLEAR);
    }
}

// The trunking system a checked LC proves its carrier belongs to, for the site the trunk machine parks on (issue #960):
// from a repeater's header or terminator, whose Reed-Solomon parity was checked, never an embedded LC with its 5-bit
// checksum, nor a radio's own transmission.
static void
dmr_flco_note_site_system(const dmr_flco_ctx* ctx, uint8_t trunk) {
    if (ctx->type != 3U && !DSD_SYNC_IS_DMR_MS(ctx->state->synctype)) {
        dmr_sm_note_site_system(ctx->opts, ctx->state, trunk);
    }
}

// The XPT branding is display text: the address layout later LCs, preamble CSBKs and data headers are read with comes
// from the received identity's checked trunking system (dmr_address_layout_of()). Only an LC whose own check passed
// sets the branding and notes the XPT brand there: one accepted under relaxed RAS handling (-F) never does, or a later
// clean standard header could be read with 16-bit addresses and lose its target's high bits.
static void
dmr_flco_detect_hytera_xpt(dmr_flco_ctx* ctx) {
    if (ctx->flco == 0x09 && ctx->fid == 0x68 && dmr_flco_crc_checked(ctx)) {
        DSD_SNPRINTF(ctx->state->dmr_branding, sizeof(ctx->state->dmr_branding), "%s", "  Hytera");
        DSD_SNPRINTF(ctx->state->dmr_branding_sub, sizeof(ctx->state->dmr_branding_sub), "XPT ");
        dmr_note_vendor_system(ctx->state, (uint8_t)DSD_RXID_DMR_TRUNK_XPT, NULL);
        dmr_flco_note_site_system(ctx, (uint8_t)DSD_RXID_DMR_TRUNK_XPT); // a call alert: sent as a call is set up
    }
}

static void
dmr_flco_detect_invalid_hytera_enhanced(dmr_flco_ctx* ctx) {
    if (ctx->fid == 0x68 && ctx->flco == 0x02 && *ctx->IrrecoverableErrors == 0) {
        *ctx->IrrecoverableErrors = 1;
    }
}

static void
dmr_flco_detect_special_modes(dmr_flco_ctx* ctx) {
    const int crc_ok = (*ctx->IrrecoverableErrors == 0 && ctx->CRCCorrect == 1);
    dmr_flco_detect_kenwood_sc(ctx);
    dmr_flco_detect_kirisun_le(ctx, crc_ok);
    dmr_flco_detect_hytera_xpt(ctx);
    dmr_flco_detect_invalid_hytera_enhanced(ctx);
    // The carrier's checked trunking system selects the address layout (dmr_address_layout.h).
    if (dmr_address_layout_of(ctx->state) == DMR_ADDRESS_LAYOUT_XPT) {
        ctx->is_xpt = 1;
    }
}

static int
dmr_flco_is_protected(const dmr_flco_ctx* ctx) {
    int pf_overloaded_by_xpt = (ctx->fid == 0x68) && (ctx->flco == 0x09);
    return (ctx->pf == 1 && !pf_overloaded_by_xpt);
}

/* Whether the LC's check passed, a full LC accepted by RAS under -F included. The PF bit of an LC that failed it is
   unread, so the terminal shows no "Protected LC" and no PF-derived FLCO/FID for it. It reads the caller's FEC verdict
   as handed in: the Hytera Enhanced routing and its checksum handler change *IrrecoverableErrors along the way. */
static int
dmr_flco_check_passed(const dmr_flco_ctx* ctx) {
    return ctx->CRCCorrect == 1U && !ctx->fec_failed;
}

static void
dmr_flco_print_protected_lc(const dmr_flco_ctx* ctx) {
    if (!ctx->protected_lc || !dmr_flco_check_passed(ctx)) {
        return;
    }
    dmr_flco_print_type_color(ctx->type, KRED, KRED, KRED);
    dmr_print_slot_tag(ctx->state);
    DSD_FPRINTF(stderr, " Protected LC ");
}

static void
dmr_flco_store_flco_and_normalize(dmr_flco_ctx* ctx) {
    if (ctx->slot == 0) {
        ctx->state->dmr_flco = ctx->flco;
    } else {
        ctx->state->dmr_flcoR = ctx->flco;
    }

    if (ctx->fid == 0x10
        && (ctx->flco == 0x14 || ctx->flco == 0x15 || ctx->flco == 0x16 || ctx->flco == 0x17 || ctx->flco == 0x18)) {
        ctx->flco = (uint8_t)(ctx->flco - 0x10);
        ctx->fid = 0;
    }
}

// An embedded LC's only integrity check is its 5-bit checksum; clean FEC alone does not vouch for the payload. The
// alias and GPS handlers below still claim their FLCOs (is_alias/is_gps) when the checksum fails, so the bytes are
// never read as a voice LC, but they apply nothing: a failed fragment would otherwise put text or a position on a
// call whose identity was checked, and mark the whole call failed with it. Alias and GPS repeat every superframe
// cycle, so a checked copy follows. This holds under -F too, whose relaxation covers CSBK and data, not embedded LC.
static int
dmr_flco_embedded_checksum_ok(const dmr_flco_ctx* ctx, const char* what) {
    if (ctx->CRCCorrect == 1U) {
        return 1;
    }
    DSD_FPRINTF(stderr, " %s (checksum ERR; ignored)", what);
    return 0;
}

static void
dmr_flco_handle_alias_header(dmr_flco_ctx* ctx) {
    if (!ctx->protected_lc && (ctx->fid == 0 || ctx->fid == 0x68) && ctx->type == 3 && ctx->flco == 0x04) {
        ctx->is_alias = 1;
        if (dmr_flco_embedded_checksum_ok(ctx, "Talker Alias Header")) {
            dmr_talker_alias_lc_header(ctx->opts, ctx->state, ctx->slot, ctx->lc_bits);
        } else {
            // The header sets how every later block is read; a new one arrived and could not be trusted.
            dmr_talker_alias_lc_invalidate(ctx->state, ctx->slot);
        }
    }
}

static void
dmr_flco_handle_alias_blocks(dmr_flco_ctx* ctx) {
    if (!ctx->protected_lc && (ctx->fid == 0 || ctx->fid == 0x68) && ctx->type == 3 && ctx->flco > 0x04
        && ctx->flco < 0x08) {
        ctx->is_alias = 1;
        if (dmr_flco_embedded_checksum_ok(ctx, "Talker Alias Block")) {
            dmr_talker_alias_lc_blocks(ctx->opts, ctx->state, ctx->slot, ctx->flco - 5, ctx->lc_bits);
        } else {
            // A later block decodes everything before it, including this missing segment.
            dmr_talker_alias_lc_invalidate(ctx->state, ctx->slot);
        }
    }
}

static void
dmr_flco_handle_embedded_gps(dmr_flco_ctx* ctx) {
    if (!ctx->protected_lc && (ctx->fid == 0 || ctx->fid == 0x68) && ctx->type == 3 && ctx->flco == 0x08) {
        ctx->is_gps = 1;
        if (dmr_flco_embedded_checksum_ok(ctx, "Embedded GPS")) {
            dmr_embedded_gps(ctx->opts, ctx->state, ctx->lc_bits);
        }
    }
}

// A rest LSN names one of the 16 Cap+ logical slots; anything else (0 included) announces none, so the last known
// rest channel stands.
static int
dmr_flco_cap_plus_rest_lsn(uint32_t lsn) {
    return (lsn >= 1U && lsn <= 16U) ? (int)lsn : -1;
}

// The 8-bit talkgroup of a Capacity Plus group call LC (FID 0x10 FLCO 0x04), at bits 40..47.
static uint32_t
dmr_flco_cap_plus_group_of(const uint8_t* lc_bits) {
    return (uint32_t)convert_bits_into_output(&lc_bits[40], 8);
}

// The 16-bit source at bits 56..71 that the Capacity Plus group call and every Hytera XPT LC carry.
static uint32_t
dmr_flco_short_source_of(const uint8_t* lc_bits) {
    return (uint32_t)convert_bits_into_output(&lc_bits[56], 16);
}

// Motorola Capacity Plus voice channel users (FID 0x10). FLCO 0x04 is the group call: an 8-bit talkgroup at bits
// 40..47, a 5-bit rest LSN at 51..55 and a 16-bit radio ID at 56..71, with bits 24..39 not part of the talkgroup
// (the public Cap+ decoders read it this way, and the channel-status CSBK carries the same 8-bit group IDs). Cap+
// talkgroups run 1..255, so reading bits 24..47 as a standard 24-bit target named a talkgroup no group list holds
// whenever bits 24..39 were set. Every LC type carries this layout: Cap+ follows calls already in progress, so the
// embedded LC usually supplies the identity, and it must match the header's. FLCO 0x07, the private call header,
// has no published layout; its standard target, 16-bit source and 4-bit rest LSN are kept as they were. The LC's own
// layout wins over the one the carrier's last checked system set: the first Capacity Plus LC after an XPT message is
// read, labelled and proved as Capacity Plus, not with XPT's 16-bit target (dmr_flco_handle_no_error_paths()).
static void
dmr_flco_handle_cap_plus(dmr_flco_ctx* ctx) {
    if (ctx->fid != 0x10 || ctx->protected_lc) {
        return;
    }
    if (ctx->flco == 0x04) {
        ctx->is_cap_plus = 1;
        ctx->is_xpt = 0;
        ctx->target = dmr_flco_cap_plus_group_of(ctx->lc_bits);
        ctx->restchannel = dmr_flco_cap_plus_rest_lsn((uint32_t)convert_bits_into_output(&ctx->lc_bits[51], 5));
        ctx->source = dmr_flco_short_source_of(ctx->lc_bits);
    } else if (ctx->type == 1 && ctx->flco == 0x07) {
        ctx->is_cap_plus = 1;
        ctx->is_xpt = 0;
        ctx->restchannel = dmr_flco_cap_plus_rest_lsn((uint32_t)convert_bits_into_output(&ctx->lc_bits[52], 4));
        ctx->source = (uint32_t)convert_bits_into_output(&ctx->lc_bits[56], 16);
    }
}

static void
dmr_flco_handle_alias_gps_capplus(dmr_flco_ctx* ctx) {
    dmr_flco_handle_alias_header(ctx);
    dmr_flco_handle_alias_blocks(ctx);
    dmr_flco_handle_embedded_gps(ctx);
    dmr_flco_handle_cap_plus(ctx);
}

// True when the LC payload can vouch for its own contents: FEC came back clean and the payload
// is not protected. A protected LC's bits -- including its FLCO -- are ciphertext, and an
// FEC-failed LC may be anything, so every decision keyed on what the LC *says* (as opposed to
// the burst's separately FEC-protected type) must pass through this one predicate.
static int
dmr_flco_lc_readable(const dmr_flco_ctx* ctx) {
    return *ctx->IrrecoverableErrors == 0 && !ctx->protected_lc;
}

/* A readable Terminator Data Link Control (TD_LC): a terminator whose FLCO is 0x30 under the standard FID 0x00, as
   received (TS 102 361-3 Table 7.1), read clean. It ends the slot's data session, not its voice call. FLCO 0x30 under
   any other FID is that vendor's LC. */
static int
dmr_flco_is_td_lc(const dmr_flco_ctx* ctx) {
    return ctx->type == 2U && ctx->raw_fid == 0x00U && ctx->raw_flco == 0x30U && dmr_flco_lc_readable(ctx);
}

static int
dmr_flco_handle_td_lc_or_tait(dmr_flco_ctx* ctx) {
    // Readable LC required like the alias/GPS branches above: a protected LC hides its own
    // FLCO, so a ciphertext 0x30 must not wipe a live data session's reassembly state; nor may
    // another vendor's FLCO 0x30.
    if (dmr_flco_is_td_lc(ctx)) {
        DSD_FPRINTF(stderr, "%s \n", KRED);
        dmr_print_slot_tag(ctx->state);
        DSD_FPRINTF(stderr, " Data Terminator (TD_LC) ");
        DSD_FPRINTF(stderr, "%s", KNRM);

        ctx->state->data_header_format[ctx->slot_idx] = 7;
        ctx->state->data_header_sap[ctx->slot_idx] = 0;
        ctx->state->data_header_valid[ctx->slot_idx] = 0;
        ctx->state->data_conf_data[ctx->slot_idx] = 0;
        ctx->state->data_block_poc[ctx->slot_idx] = 0;
        ctx->state->data_byte_ctr[ctx->slot_idx] = 0;
        ctx->state->data_ks_start[ctx->slot_idx] = 0;
        return 1;
    }

    if (ctx->fid == 0x58) {
        dmr_flco_print_type_color(ctx->type, KCYN, KCYN, KCYN);
        dmr_print_slot_tag(ctx->state);
        DSD_FPRINTF(stderr, " Tait");
        ctx->unk = 1;
        return 1;
    }

    return 0;
}

// Hytera XPT reads every LC's target from bits 32..47 alone (dmr_flco_detect_special_modes() sets is_xpt).
static uint32_t
dmr_flco_xpt_target_of(const uint8_t* lc_bits) {
    return (uint32_t)convert_bits_into_output(&lc_bits[32], 16);
}

static void
dmr_flco_set_xpt_targets(dmr_flco_ctx* ctx) {
    ctx->target = dmr_flco_xpt_target_of(ctx->lc_bits);
    ctx->source = dmr_flco_short_source_of(ctx->lc_bits);
    for (int i = 0; i < 16; i++) {
        ctx->target_hash[i] = ctx->lc_bits[32 + i];
    }
    ctx->tg_hash = crc8(ctx->target_hash, 16);
}

static void
dmr_flco_print_hytera_xpt_alert_kind(const dmr_flco_ctx* ctx) {
    if (ctx->reserved == 1) {
        DSD_FPRINTF(stderr, "Group ");
        // Hytera XPT reserves groups 250-254 for emergency calls and 255 for All Call.
        if (ctx->target >= 250 && ctx->target <= 254) {
            DSD_FPRINTF(stderr, "Emergency ");
        }
        if (ctx->target == 255) {
            DSD_FPRINTF(stderr, "All ");
        }
    } else {
        DSD_FPRINTF(stderr, "Private ");
    }
    DSD_FPRINTF(stderr, "Call Alert ");
}

static void
dmr_flco_print_hytera_xpt_alert_payload(const dmr_flco_ctx* ctx) {
    if (ctx->reserved == 0) {
        DSD_FPRINTF(stderr, "TGT Hash=%d; ", ctx->tg_hash);
    }
    DSD_FPRINTF(stderr, "HSK=%X; ", ctx->xpt_hand);
    DSD_FPRINTF(stderr, "Handshake - ");
    if (ctx->xpt_hand == 0) {
        DSD_FPRINTF(stderr, "Ordinary; ");
    } else if (ctx->xpt_hand == 1) {
        DSD_FPRINTF(stderr, "Callback/Alarm Interrupt; ");
    } else if (ctx->xpt_hand == 2) {
        DSD_FPRINTF(stderr, "Release Channel Interrupt; ");
    } else {
        DSD_FPRINTF(stderr, "Reserved; ");
    }
    DSD_FPRINTF(stderr, "Call on LCN %d; ", ctx->xpt_int);
    DSD_FPRINTF(stderr, "Free LCN %d; ", ctx->xpt_free);
}

static int
dmr_flco_handle_hytera_xpt_alert(dmr_flco_ctx* ctx) {
    if (!(ctx->fid == 0x68 && ctx->flco == 0x09)) {
        return 0;
    }

    ctx->xpt_int = (uint8_t)convert_bits_into_output(&ctx->lc_bits[16], 4);
    ctx->xpt_free = (uint8_t)convert_bits_into_output(&ctx->lc_bits[24], 4);
    ctx->xpt_hand = (uint8_t)convert_bits_into_output(&ctx->lc_bits[28], 4);
    dmr_flco_set_xpt_targets(ctx);
    (void)convert_bits_into_output(&ctx->lc_bits[20], 4);
    (void)convert_bits_into_output(&ctx->lc_bits[48], 8);

    DSD_FPRINTF(stderr, "%s \n", KGRN);
    dmr_print_slot_tag(ctx->state);
    DSD_FPRINTF(stderr, " ");
    if (ctx->opts->payload == 1) {
        DSD_FPRINTF(stderr, "FLCO=0x%02X FID=0x%02X ", ctx->flco, ctx->fid);
    }
    DSD_FPRINTF(stderr, "TGT=%u SRC=%u ", ctx->target, ctx->source);
    DSD_FPRINTF(stderr, "Hytera XPT ");
    dmr_flco_print_hytera_xpt_alert_kind(ctx);

    if (ctx->opts->payload == 1) {
        DSD_FPRINTF(stderr, "\n  ");
        DSD_FPRINTF(stderr, "%s", KYEL);
    }

    if (ctx->opts->payload == 1) {
        dmr_flco_print_hytera_xpt_alert_payload(ctx);
    }
    DSD_FPRINTF(stderr, "%s ", KNRM);
    if (ctx->CRCCorrect == 1U) { // the site's free channel, from a checked LC only
        DSD_SNPRINTF(ctx->state->dmr_site_parms, sizeof(ctx->state->dmr_site_parms), "Free LCN - %d ", ctx->xpt_free);
    }
    if (dmr_flco_crc_checked(ctx)) {
        dsd_rxid_note_dmr_xpt_free_lcn(ctx->state, ctx->xpt_free);
    }
    return 1;
}

static int
dmr_flco_handle_hytera_unknown_or_fid(dmr_flco_ctx* ctx) {
    if (ctx->fid == 0x68 && (ctx->flco == 0x13 || ctx->flco == 0x31 || ctx->flco == 0x2E || ctx->flco == 0x2F)) {
        dmr_flco_print_type_color(ctx->type, KCYN, KCYN, KCYN);
        dmr_print_slot_tag(ctx->state);
        DSD_FPRINTF(stderr, " Hytera ");
        ctx->unk = 1;
        return 1;
    }

    if (ctx->fid != 0 && ctx->fid != 0x68 && ctx->fid != 0x10 && ctx->fid != 0x08 && ctx->is_kenwood_sc == 0) {
        dmr_flco_print_type_color(ctx->type, KYEL, KYEL, KYEL);
        dmr_print_slot_tag(ctx->state);
        DSD_FPRINTF(stderr, " Unknown LC ");
        ctx->unk = 1;
        return 1;
    }

    return 0;
}

/* A checked Hytera Enhanced LC re-keys the slot as a PI header does (issue #729): in the voice header its MI is
   superframe 0's; embedded, it is assembled at VC6 ahead of that burst's audio, and keys the next superframe. One
   naming no cipher the decoder knows (@p cipher_known 0) checks nothing to keep, as such a PI header does: whatever
   trust an earlier one gave the slot, and the chain it anchored, are gone. */
static void
dmr_flco_note_hytera_rekey(const dmr_flco_ctx* ctx, int cipher_known) {
    const uint8_t slot = ctx->slot != 0U ? 1U : 0U;
    if (!cipher_known) {
        ctx->state->dmr_crypto_pi_verified[slot] = 0U;
        dmr_vcrypt_lose(ctx->state, slot);
        return;
    }
    ctx->state->dmr_crypto_pi_verified[slot] = 1U;
    if (ctx->type == 1U) {
        dmr_vcrypt_note_first(ctx->state, slot);
    } else if (ctx->type == 3U) {
        dmr_vcrypt_note_next_superframe_mi(ctx->state, slot);
    }
}

/* A Hytera Enhanced LC (FID 0x68, FLCO 0x02) carries its own checksum in place of the LC check, so
   dmr_flco_detect_invalid_hytera_enhanced() routes a clean voice header here, and the embedded form, whose layout the
   embedded LC decoder always reports as an FEC failure, comes here with its checksum as its only check. A voice header
   whose BPTC itself failed is the decoder's best effort, and its checksum passing by chance must not rekey the slot: it
   is never handled here. */
static int
dmr_flco_hytera_enhanced_handled(const dmr_flco_ctx* ctx) {
    if (ctx->type == 1U && ctx->fec_failed) {
        return 0;
    }
    return *ctx->IrrecoverableErrors != 0 && ctx->fid == 0x68 && ctx->flco == 0x02;
}

static int
dmr_flco_handle_irrecoverable_hytera_enhanced(dmr_flco_ctx* ctx) {
    if (!dmr_flco_hytera_enhanced_handled(ctx)) {
        return 0;
    }

    uint8_t checksum_bytes[8];
    uint8_t alg = (uint8_t)convert_bits_into_output(&ctx->lc_bits[0], 8);
    uint8_t key = (uint8_t)convert_bits_into_output(&ctx->lc_bits[16], 8);
    unsigned long long int mi = (unsigned long long int)convert_bits_into_output(&ctx->lc_bits[24], 40);
    DSD_FPRINTF(stderr, "%s", KYEL);
    if (dmr_slot_is_known(ctx->state)) {
        DSD_FPRINTF(stderr, " Slot %d Alg: %02X; KEY ID: %02X; MI(40): %010llX;", ctx->slot + 1, alg, key, mi);
    } else {
        DSD_FPRINTF(stderr, " Slot ? Alg: %02X; KEY ID: %02X; MI(40): %010llX;", alg, key, mi);
    }
    DSD_FPRINTF(stderr, " Hytera Enhanced; ");

    if (ctx->slot == 0 && dsd_key_scalar_present(ctx->state, 0)) {
        char key_text[17];
        DSD_FPRINTF(stderr, "Key: %s; ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->R, 10U, 0));
    }
    if (ctx->slot == 1 && dsd_key_scalar_present(ctx->state, 1)) {
        char key_text[17];
        DSD_FPRINTF(stderr, "Key: %s; ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->RR, 10U, 0));
    }

    for (size_t i = 0; i < sizeof checksum_bytes; i++) {
        checksum_bytes[i] = (uint8_t)convert_bits_into_output(&ctx->lc_bits[i * 8U], 8);
    }

    if (dmr_hytera_checksum(checksum_bytes, sizeof checksum_bytes)
        == (uint8_t)convert_bits_into_output(&ctx->lc_bits[64], 8)) {
        if (ctx->slot == 0) {
            ctx->state->dmr_so |= 0x40;
            ctx->state->payload_algid = alg;
            ctx->state->payload_keyid = key;
            ctx->state->payload_mi = mi;
        } else {
            ctx->state->dmr_soR |= 0x40;
            ctx->state->payload_algidR = alg;
            ctx->state->payload_keyidR = key;
            ctx->state->payload_miR = mi;
        }
        dmr_enc_class_force(ctx->state, ctx->slot, 1);
        // Its own checksum passed and it names the call's cipher, as a PI header does (its FLCO 0x02 is the ALG ID's
        // low six bits, so the ALG ID is never 0): the slot's voice is held no more, for a cipher the decoder knows
        // (Hytera Enhanced RC4, 0x02), as for that PI header.
        const int cipher_known = dmr_vcrypt_vendor_cipher_known(0x68U, alg);
        if (cipher_known) {
            if (dsd_dmr_voice_hold_applies(ctx->opts, ctx->state)) {
                dmr_enc_class_release_hold(ctx->state, ctx->slot);
            } else if (ctx->slot == 0U) {
                ctx->state->dmr_lane_voice_held = 0U; /* the lane reads slot 1's fields */
            }
        }
        dmr_le_vendor_set(ctx->state, ctx->slot, DMR_LE_VENDOR_HYTERA_ENH);
        // Its own checksum named the call's key ID: the call's evidence, though not a CRC (issue #995). For the open
        // call, also the pair its voice is decrypted with now, which a heal of the call puts back (issue #1063).
        if (dmr_note_kid_evidence(ctx->state, ctx->slot, (uint8_t)DSD_CALL_KID_EVIDENCE_UNCHECKED, (uint8_t)alg,
                                  (uint16_t)key)) {
            dmr_note_published_live_crypto(ctx->state, (uint8_t)ctx->slot, alg, key);
        }
        *ctx->IrrecoverableErrors = 0;
        dmr_flco_note_hytera_rekey(ctx, cipher_known);
    } else {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " (Checksum Err);");
        DSD_FPRINTF(stderr, "\n");
    }

    DSD_FPRINTF(stderr, "%s ", KNRM);
    return 1;
}

/* An LC that is no voice channel user (dmr_flco_opens_voice_call(): an FID 0 FLCO other than 0x00 or 0x03, or a Motorola
   one not known to be a voice user): it names
   no call, so no party, call class or service option is read from it through the voice layout. Its FLCO and FID as
   received and its raw payload are shown instead. */
static void
dmr_flco_print_non_voice_lc(const dmr_flco_ctx* ctx) {
    dmr_flco_print_type_color(ctx->type, KYEL, KYEL, KYEL);
    dmr_print_slot_tag(ctx->state);
    DSD_FPRINTF(stderr, " Unknown LC FLCO=0x%02X FID=0x%02X LC:", ctx->raw_flco, ctx->raw_fid);
    for (size_t i = 0; i < 9U; i++) {
        DSD_FPRINTF(stderr, " %02X", (unsigned)convert_bits_into_output(&ctx->lc_bits[i * 8U], 8));
    }
    DSD_FPRINTF(stderr, "%s ", KNRM);
}

/* A readable Motorola LC (FID 0x10 still, so not a talker alias or GPS one, dmr_flco_store_flco_and_normalize()) that is
   no known voice channel user is printed raw and touches nothing else, the followed channel's hold times included. */
static int
dmr_flco_handle_motorola_non_voice(const dmr_flco_ctx* ctx) {
    if (ctx->fid != 0x10U || ctx->voice_user || ctx->protected_lc) {
        return 0;
    }
    dmr_flco_print_non_voice_lc(ctx);
    return 1;
}

static int
dmr_flco_handle_no_error_paths(dmr_flco_ctx* ctx) {
    dmr_flco_store_flco_and_normalize(ctx);
    dmr_flco_handle_alias_gps_capplus(ctx);
    if (dmr_flco_handle_td_lc_or_tait(ctx)) {
        return 1;
    }
    if (dmr_flco_handle_motorola_non_voice(ctx)) {
        return 1;
    }
    if (ctx->is_xpt == 1) {
        dmr_flco_set_xpt_targets(ctx);
    }
    if (dmr_flco_handle_hytera_xpt_alert(ctx)) {
        return 1;
    }
    if (dmr_flco_handle_hytera_unknown_or_fid(ctx)) {
        return 1;
    }
    return 0;
}

/* An LC that passed its check (CRCCorrect, a RAS acceptance under -F included) said how its slot's call is encrypted,
   as far as the decoder can read it: that slot's voice is held no more (dmr_enc_class_hold()). Released on the slot
   the voice is judged on and on the burst's own, which differ only where the LC is folded onto the single lane. A
   failed check, a protected LC or an FEC failure says nothing. */
/* Whether this LC's slot's voice is held (dmr_enc_class_hold()), or the lane both slots share on the single-slot decoder
   without trunking and for direct-mode traffic (dsd_dmr_voice_held()). */
static int
dmr_flco_voice_held(const dmr_flco_ctx* ctx) {
    return dsd_dmr_voice_held(ctx->opts, ctx->state, ctx->voice_slot);
}

static int
dmr_flco_ends_voice_hold(const dmr_flco_ctx* ctx) {
    return ctx->CRCCorrect == 1U && ctx->voice_slot_known && dmr_flco_lc_readable(ctx);
}

/* Where the hold does not apply (dsd_dmr_voice_hold_applies(): direct-mode traffic, -fr without trunking) an LC ends
   the shared lane's alone: a direct-mode LC is folded onto lane 0 whatever its slot, so it would end a repeater slot's hold that
   no word of that slot's spoke for. */
static void
dmr_flco_release_voice_hold(const dmr_flco_ctx* ctx) {
    if (!dmr_flco_ends_voice_hold(ctx)) {
        return;
    }
    if (!dsd_dmr_voice_hold_applies(ctx->opts, ctx->state)) {
        if (ctx->voice_slot == 0U) {
            ctx->state->dmr_lane_voice_held = 0U;
        }
        return;
    }
    dmr_enc_class_release_hold(ctx->state, ctx->voice_slot);
    dmr_enc_class_release_hold(ctx->state, ctx->burst_slot);
}

/* The --dmr-force-algid value the voice path installed as a fallback while the slot was held
   (dsd_dmr_apply_forced_algid(): that ALG ID with key ID 0xFF) came from a privacy bit no check passed: the checked LC
   that ends the hold drops it with the classification, and the voice path installs it again if that LC's own privacy
   bit asks. */
static void
dmr_flco_drop_forced_fallback(const dmr_flco_ctx* ctx) {
    const int forced = dsd_dmr_forced_algid(ctx->state);
    const dmr_slot_crypto live = dmr_slot_crypto_fields(ctx->state, ctx->voice_slot);
    if (forced != 0 && *live.algid == forced && *live.keyid == 0xFF) {
        *live.algid = 0;
        *live.keyid = 0;
    }
}

/* A checked LC that ends a hold and declares clear voice (no privacy bit) says the call is clear: the ALG ID, key ID and
   MI the slot took while held (a PI header naming no cipher the decoder has, which kept the hold, or a forced fallback)
   go with the held classification, so its voice plays as clear. A forced key plays as before. One that declares
   encryption drops a forced fallback only (dmr_flco_drop_forced_fallback()). The privacy bit read is the standard one,
   or a Kirisun LC's (FID 0x0A), which sits in the same place; no other unread shape's is read. */
static void
dmr_flco_drop_held_crypto(const dmr_flco_ctx* ctx) {
    if ((ctx->lc_so & 0x40U) != 0U) {
        dmr_flco_drop_forced_fallback(ctx);
        return;
    }
    const dmr_slot_crypto live = dmr_slot_crypto_fields(ctx->state, ctx->voice_slot);
    *live.algid = 0;
    *live.keyid = 0;
    *live.mi = 0ULL;
    // A PI held for the call goes with them, its received bits and key ID evidence both: the call says it is clear, so
    // the next encrypted LC within the hold must not bring that key ID back (issue #995).
    dmr_pi_precall_drop_hold(ctx->state, ctx->voice_slot);
    // A Kirisun PI header's encrypted late-entry mode went with that cipher (dmr_pi_handle_kirisun()): left, it would
    // key the clear call again from its next single burst. A Kirisun LC's own clear mode stays.
    if (ctx->state->dmr_le_vendor[ctx->voice_slot] == DMR_LE_VENDOR_KIRISUN_ENC) {
        dmr_le_vendor_reset(ctx->state, ctx->voice_slot);
    }
}

/* A checked Kirisun LC that ended its slot's hold and declared clear voice dropped the cipher the slot took while held
   (dmr_flco_drop_held_crypto()); no voice publication follows on that path, so the slot's active DMR call hears it
   here: clear, with no ALG ID, key ID or MI (the PI's received ones contradicted), and so does DMR's record of what it
   last published for the call, which a heal restores (dmr_flco_heal_restore()). */
static void
dmr_flco_publish_kirisun_clear(const dmr_flco_ctx* ctx) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(ctx->state, ctx->voice_slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_DMR(call.protocol)) {
        return;
    }
    const dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_CLEAR,
        .audio_permitted = 1U,
        .contradicted = (uint8_t)(DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID),
        .enc_observed = DSD_CALL_ENC_OBSERVED_CLEAR,
    };
    if (dsd_call_state_update_crypto(ctx->state, ctx->voice_slot, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) > 0) {
        dmr_note_published_live_crypto(ctx->state, ctx->voice_slot, 0, 0);
    }
}

/* A voice LC that passed its check in a shape the decoder reads no privacy from (Tait FID 0x58, an unknown FID, the
   Hytera FLCOs it does not parse: dmr_flco_handle_td_lc_or_tait(), dmr_flco_handle_hytera_unknown_or_fid()) says as much as such a call ever says: its voice is judged from then on as
   on a first landing, not held. On a held slot the classification and the live FID and service options came from no
   check of the call's (dmr_flco_sync_active_call_state()), so they go first, as on a first landing. A Kirisun LC (FID
   0x0A) takes that path too, but the decoder reads its privacy bit (dmr_flco_detect_kirisun_le()): the slot is
   classified by it before the hold ends, so an encrypted Kirisun call is not played as clear. */
static void
dmr_flco_release_unread_voice_hold(const dmr_flco_ctx* ctx) {
    if (ctx->unk != 1U || ctx->type == 2U) {
        return;
    }
    if (dmr_flco_ends_voice_hold(ctx) && dmr_flco_voice_held(ctx)) {
        dmr_enc_class_reset(ctx->state, ctx->voice_slot);
        if (ctx->fid == 0x0AU) {
            dmr_flco_drop_held_crypto(ctx); // a Kirisun LC's privacy bit is read
            if ((ctx->lc_so & 0x40U) == 0U) {
                dmr_flco_publish_kirisun_clear(ctx);
            }
        } else {
            dmr_flco_drop_forced_fallback(ctx); // no privacy bit is read: nothing says the call is clear
        }
        unsigned int fid = 0U;
        unsigned int so = 0U;
        if (ctx->fid == 0x0AU) {
            fid = ctx->fid;
            so = dmr_enc_class_observe(ctx->state, ctx->voice_slot, ctx->so, ctx->type == 1U);
        }
        if (ctx->voice_slot == 0U) {
            ctx->state->dmr_fid = fid;
            ctx->state->dmr_so = so;
        } else {
            ctx->state->dmr_fidR = fid;
            ctx->state->dmr_soR = so;
        }
    }
    dmr_flco_release_voice_hold(ctx);
}

static void
dmr_flco_sync_active_call_state(dmr_flco_ctx* ctx) {
    // The privacy bit is filtered through the per-slot classification hysteresis before it can
    // reach the live SO the audio gate and the enc lockout act on. Only the voice LC header's
    // 16-bit masked CRC is strong enough to trust alone: the embedded LC's 5-bit checksum
    // passes a miscorrected payload roughly one time in 32, and on RAS systems under the
    // aggressive default the masked CRC never verifies, so those observations must repeat
    // before they can flip an established classification.
    ctx->lc_so = ctx->so;
    // Only a voice channel user carries the call's service options: any other LC's byte there (an FID 0 FLCO other
    // than 0x00 or 0x03, an unknown Motorola one) says nothing of the call's encryption, so it neither moves the classification nor ends a hold.
    if (ctx->voice_slot_known && ctx->voice_user) {
        // A checked LC on a held slot ends the hold (dmr_flco_release_voice_hold()) on its own word: what the slot
        // classified while held is forgotten first, since every checked LC or PI header naming a cipher ends a hold as
        // it is decoded, so it came from data no check of the call's passed (an embedded LC whose checksum failed, a
        // heal restoring what one wrote) or from a PI header naming no cipher, and so did a forced ALG ID fallback.
        if (ctx->CRCCorrect == 1U && dmr_flco_voice_held(ctx)) {
            dmr_enc_class_reset(ctx->state, ctx->voice_slot);
            dmr_flco_drop_held_crypto(ctx);
        }
        const int strong = ctx->type == 1U && ctx->CRCCorrect == 1U;
        ctx->so = (uint8_t)dmr_enc_class_observe(ctx->state, ctx->voice_slot, ctx->so, strong);
        dmr_flco_release_voice_hold(ctx);
        if (ctx->voice_slot == 0U) {
            ctx->state->dmr_fid = ctx->fid;
            ctx->state->dmr_so = ctx->so;
        } else {
            ctx->state->dmr_fidR = ctx->fid;
            ctx->state->dmr_soR = ctx->so;
        }
    }
    if (ctx->opts->trunk_is_tuned == 1) {
        /* The LC keeps the carrier alive; it holds the voice channel only for a slot the receive policy admits
           (issue #637), as the voice bursts do. */
        if (dsd_receive_allows(ctx->opts, ctx->state, DSD_SYNC_DMR_BS_VOICE_POS, ctx->state->currentslot)) {
            dsd_mark_vc_sync(ctx->state);
        }
        dsd_mark_cc_sync(ctx->state);
    }
}

// Under FID 0x10, Motorola sets bit 0x20 or 0x10 on the standard FLCO of an embedded LC as its RAS marker: with bit
// 0x10, FLCO 0x10 is a group and 0x13 a unit-to-unit voice call user. It is seen on Capacity Plus RAS carriers as on
// Capacity Max ones, so it marks RAS, not Capacity Max. The talker alias and GPS forms 0x14..0x18 are mapped back by
// dmr_flco_store_flco_and_normalize().
static int
dmr_flco_is_capmax_private(const dmr_flco_ctx* ctx) {
    return ctx->fid == 0x10 && ctx->flco == 0x13;
}

// Motorola (FID 0x10): only the FLCOs known to be voice channel users. ETSI leaves a manufacturer FID's opcodes to the
// manufacturer (TS 102 361-1 clause 9.3.11 and annex H), so an unknown one says nothing of a party or a service option:
// Capacity Max sites send 0x09, 0x28 and 0x29 inside a call, and 0x21 carries encryption parameters. The known ones are
// the standard 0x00 and 0x03, Capacity Plus's 0x04 (group) and 0x07 (private), and 0x00 and 0x03 with a RAS marker bit
// (0x10 or 0x20).
static int
dmr_flco_motorola_opens_voice_call(uint8_t flco) {
    switch (flco) {
        case 0x00U:
        case 0x03U:
        case 0x04U:
        case 0x07U:
        case 0x10U:
        case 0x13U:
        case 0x20U:
        case 0x23U: return 1;
        default: return 0;
    }
}

// Hytera (FID 0x68): every FLCO dmr_flco() reads as a call, all but Hytera Enhanced privacy (0x02), the talker alias
// and GPS LCs it decodes under this FID as under FID 0 (0x04..0x08, in any LC type: their bits are no party), the XPT
// call alert (0x09) and the other Hytera LCs it names without reading (0x13, 0x2E, 0x2F, 0x31).
static int
dmr_flco_hytera_opens_voice_call(uint8_t flco) {
    const int metadata = flco >= 0x04U && flco <= 0x08U;
    return !metadata && flco != 0x02U && flco != 0x09U && flco != 0x13U && flco != 0x2EU && flco != 0x2FU
           && flco != 0x31U;
}

// TS 102 361-2 Table B.1: Grp_V_Ch_Usr and UU_V_Ch_Usr are the only FID 0 voice channel users.
static int
dmr_flco_standard_opens_voice_call(uint8_t flco) {
    return flco == 0x00U || flco == 0x03U;
}

int
dmr_flco_opens_voice_call(uint8_t raw_fid, uint8_t flco, int kenwood_sc) {
    switch (raw_fid) {
        case 0x00U: return dmr_flco_standard_opens_voice_call(flco);
        case 0x20U: // only a recognised Kenwood scrambler LC is read as a standard LC; any other is an unknown LC
            return kenwood_sc != 0 && dmr_flco_standard_opens_voice_call(flco);
        case 0x10U: return dmr_flco_motorola_opens_voice_call(flco);
        case 0x68U: return dmr_flco_hytera_opens_voice_call(flco);
        case 0x08U: return 1;
        default: return 0;
    }
}

static dsd_call_kind
dmr_flco_call_kind(const dmr_flco_ctx* ctx) {
    if (ctx->flco == 0x03 || ctx->flco == 0x05 || ctx->flco == 0x07 || ctx->flco == 0x23
        || dmr_flco_is_capmax_private(ctx)) {
        return DSD_CALL_KIND_PRIVATE_VOICE;
    }
    return DSD_CALL_KIND_GROUP_VOICE;
}

static int
dmr_flco_voice_protocol(const dsd_state* state) {
    if (DSD_SYNC_IS_DMR(state->synctype)) {
        return state->synctype;
    }
    if (DSD_SYNC_IS_DMR(state->lastsynctype)) {
        return state->lastsynctype;
    }
    return DSD_SYNC_DMR_BS_VOICE_POS;
}

// The key material that will actually decrypt this call, which is not what the slot is carrying:
// --dmr-tg-key-csv is applied on the voice path, and that has not run yet when the LC arrives, so
// R/aes_key_loaded/A1..A4 still describe the previous key. Only a real map hit takes the lookup,
// so the unmapped path reports byte-for-byte the slot state it always read.
//
// Shared by dmr_flco_publish_crypto() (the label the operator sees) and dmr_flco_slot_can_decrypt()
// (the gate that arms the lockout and drops the channel). Those two must never disagree -- a
// decoder that displays "decryptable" while retuning away from the call is the bug class this
// resolution exists to fix -- so they resolve from one place. Each caller keeps its own algid == 0
// handling, which is the only thing that actually differed between them.
//
// This resolves the key ID from ctx->target; keyring_dmr_slot_key_material() then owns the
// slot-vs-mapped material rule, which dmr_pi.c publishes from as well.
//
// `algid` is a parameter rather than re-read here because both callers already have it, and a
// second derivation is a second thing to keep in sync. It is the classification ALG ID from
// dsd_dmr_classify_algid() -- OTA when known, else the --dmr-force-algid fallback the voice path
// will install -- so a trunked call's first LC, which arrives with payload_algid freshly zeroed
// by the tune, resolves the same map row and key the voice frames will. It selects only what key
// material a map row must hold to be worth applying; the algid == 0 case resolves
// DSD_KEY_NEED_NONE and no row applies -- moot, since that branch reads
// dsd_dmr_missing_alg_key_can_decrypt() instead of this material.
static dsd_dmr_key_material
dmr_flco_resolve_key_material(const dmr_flco_ctx* ctx, int algid) {
    const int signaled = ctx->slot == 0U ? ctx->state->payload_keyid : ctx->state->payload_keyidR;
    const int is_group = (dmr_flco_call_kind(ctx) == DSD_CALL_KIND_GROUP_VOICE);
    int mapped = 0;
    const int eff_kid =
        keyring_dmr_effective_kid(ctx->state, ctx->target, is_group, dsd_dmr_alg_key_need(algid), signaled, &mapped);
    return dsd_dmr_slot_key_material(ctx->state, (int)ctx->slot, eff_kid, mapped);
}

// Whether @p algid with @p kid is what the voice path itself chooses for this LC's call when the air names no ALG ID:
// the --dmr-force-algid value for an encrypted call (dsd_dmr_apply_forced_algid()), or the ALG ID inferred from the
// slot's loaded key for an encrypted call with no forced ALG ID (dmr_maybe_infer_algid_from_key() in dmr_le.c), each
// with the 0xFF "no key id" placeholder. Left live by a replaced call, those values are the same choice made for this
// call, so they are this call's own, not inherited.
static int
dmr_flco_crypto_is_decoders_choice(const dmr_flco_ctx* ctx, uint8_t algid, uint16_t kid) {
    if (algid == 0U || kid != 0xFFU) {
        return 0;
    }
    const int forced = dsd_dmr_forced_algid(ctx->state);
    if (forced != 0 && (int)algid == forced && (ctx->so & 0x40U) != 0U) {
        return 1;
    }
    // The late-entry inference runs only with no --dmr-force-algid in force (state->M == 0), and a decoded LC whose
    // service options lack the privacy bit names a clear call, which is never given an inferred ALG ID.
    const int inferred = dmr_le_key_inferred_algid(ctx->state, ctx->slot);
    return ctx->state->M == 0 && inferred != 0 && (int)algid == inferred && (ctx->so & 0x40U) != 0U;
}

// The crypto fields a fresh pre-call PI header on the slot received that the live values still hold.
static uint8_t
dmr_flco_precall_received(const dmr_flco_ctx* ctx, uint8_t slot, uint8_t algid, uint16_t kid) {
    uint8_t received = 0U;
    const uint8_t precall =
        dmr_pi_precall_fresh(ctx->state, slot, dsd_decode_now_mono_s()) ? ctx->state->dmr_pi_precall_rx[slot] : 0U;
    if ((precall & DSD_CALL_CRYPTO_RX_ALG) != 0U && ctx->state->dmr_pi_precall_algid[slot] == algid) {
        received |= (uint8_t)DSD_CALL_CRYPTO_RX_ALG;
    }
    if ((precall & DSD_CALL_CRYPTO_RX_KID) != 0U && ctx->state->dmr_pi_precall_kid[slot] == kid) {
        received |= (uint8_t)DSD_CALL_CRYPTO_RX_KID;
    }
    return received;
}

// Whether the live @p algid / @p kid are still the ones a replaced call left behind; once they are not, the slot's
// inherited mark is cleared.
static int
dmr_flco_crypto_carried(const dmr_flco_ctx* ctx, uint8_t slot, uint8_t algid, uint16_t kid) {
    const int carried = ctx->state->dmr_crypto_inherited[slot] != 0U
                        && ctx->state->dmr_crypto_inherited_algid[slot] == (int)algid
                        && ctx->state->dmr_crypto_inherited_keyid[slot] == (int)kid
                        && !dmr_flco_crypto_is_decoders_choice(ctx, algid, kid);
    if (!carried) {
        ctx->state->dmr_crypto_inherited[slot] = 0U;
    }
    return carried;
}

/* Whether the call this LC names can be decrypted with no ALG ID (Basic Privacy, Hytera, a scalar key). Where the
   talkgroup key autoload will key its voice (no forced key, no ALG ID), that is the key the autoload leaves for this
   call's own talkgroup, not the working key another call's talkgroup loaded (keyring_dmr_tg_autoload_key_present()):
   its voice has not run yet. */
static int
dmr_flco_missing_alg_key_can_decrypt(const dmr_flco_ctx* ctx, uint8_t slot, uint8_t live_algid) {
    if (ctx->state->M != 0 || live_algid != 0U) {
        return dsd_dmr_missing_alg_key_can_decrypt(ctx->state, slot);
    }
    return dsd_key_scalar_present(ctx->state, slot)
           || keyring_dmr_tg_autoload_key_present(ctx->state, slot, ctx->target);
}

/* Whether the key material can decrypt the call this LC names on @p slot (live ALG ID @p algid), as the published
   classification says. A Kenwood scrambler LC's call under -9 is decrypted by the scrambler key. */
static int
dmr_flco_publish_has_key(const dmr_flco_ctx* ctx, uint8_t slot, uint8_t algid) {
    if (dmr_flco_kenwood_descrambled(ctx)) {
        return 1;
    }
    // Classify under the ALG the voice path will decrypt with; the published `.algid` stays OTA.
    const int class_algid = dsd_dmr_classify_algid(ctx->state, (int)slot, (int)ctx->so);
    const dsd_dmr_key_material key = dmr_flco_resolve_key_material(ctx, class_algid);
    return class_algid == 0 ? dmr_flco_missing_alg_key_can_decrypt(ctx, slot, algid)
                            : dsd_dmr_voice_kid_can_decrypt(ctx->state, slot, class_algid, &key);
}

/* Key ID evidence a held pre-call message named (dsd_state::dmr_pi_precall_ev). */
typedef struct {
    uint8_t kind;
    uint8_t alg;
    uint16_t kid;
} dmr_flco_held_evidence;

/* The key ID evidence a fresh held message named is this call's, whatever the live values hold by now (a forced fallback
   cleared, an inference rewritten): it transfers on its own (issue #995), in this LC's own update, so it beats the
   received bits the same hold credits and never retires the vendor verdict this LC sets. A call the -9 Kenwood scrambler
   key decrypts takes none: no keyring cipher of a PI describes it. The hold goes with it. */
static dmr_flco_held_evidence
dmr_flco_take_held_evidence(const dmr_flco_ctx* ctx, uint8_t slot) {
    dsd_state* state = ctx->state;
    dmr_flco_held_evidence held = {0U, 0U, 0U};
    if (!dmr_flco_kenwood_descrambled(ctx) && dmr_pi_precall_ev_fresh(state, slot, dsd_decode_now_mono_s())) {
        held.kind = state->dmr_pi_precall_ev[slot];
        held.alg = state->dmr_pi_precall_ev_alg[slot];
        held.kid = state->dmr_pi_precall_ev_kid[slot];
    }
    dmr_pi_precall_drop_hold(state, slot);
    return held;
}

/* The call record's verdict that the -9 Kenwood scrambler key, not the keyring, decrypts this LC's call (issue #995):
   exactly while the call is read as descrambled; any other LC retires it. Record only. */
static uint8_t
dmr_flco_lc_vendor_key(const dmr_flco_ctx* ctx) {
    return (uint8_t)(dmr_flco_kenwood_descrambled(ctx) ? DSD_CALL_VENDOR_KEY_KENWOOD_SCRAMBLER
                                                       : DSD_CALL_VENDOR_KEY_NONE);
}

/* The key ID evidence this LC's crypto update names: the held message's (dmr_flco_take_held_evidence()); for a call it
   reads as clear (@p encrypted 0) or the -9 scrambler key decrypts, none, withdrawn, whatever a PI held before it received (its received bits stay the
   decoder's history): no keyring key ID describes it. */
static uint8_t
dmr_flco_lc_kid_evidence(const dmr_flco_ctx* ctx, const dmr_flco_held_evidence* held, int encrypted) {
    // A call this LC reads as clear names no key either: what an earlier message of it named goes (issue #995).
    return (dmr_flco_kenwood_descrambled(ctx) || !encrypted) ? (uint8_t)DSD_CALL_KID_EVIDENCE_WITHDRAWN : held->kind;
}

/* @p replaced_other_protocol: this LC's call replaced another protocol's call on the slot
   (dmr_flco_publish_voice()). */
static void
dmr_flco_publish_crypto(const dmr_flco_ctx* ctx, uint8_t slot, int replaced_other_protocol) {
    if (slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return; /* dmr_flco_publish_voice(), the sole caller, never passes one */
    }
    const int encrypted = (dmr_flco_record_so(ctx, ctx->so) & 0x40U) != 0U;
    const uint8_t algid = (uint8_t)(slot == 0U ? ctx->state->payload_algid : ctx->state->payload_algidR);
    const uint16_t kid = (uint16_t)(slot == 0U ? ctx->state->payload_keyid : ctx->state->payload_keyidR);
    const uint64_t mi = slot == 0U ? ctx->state->payload_mi : ctx->state->payload_miR;

    // Slot bound: checked above, so the per-slot reads below are in range.
    const int has_key = dmr_flco_publish_has_key(ctx, slot, algid);
    // The LC carries no ALG ID or key id: they are received only when a checked PI header carried them. One that
    // arrived before any DMR call was active on the slot (its voice LC header lost; the slot empty, or holding another
    // protocol's call) transfers into the call this LC opens, for the fields the live values still hold -- a forced or
    // inferred value written since is not what the PI carried. Once in the call they stay with it; a later LC adds
    // nothing.
    const uint8_t received = dmr_flco_precall_received(ctx, slot, algid, kid);
    const dmr_flco_held_evidence held = dmr_flco_take_held_evidence(ctx, slot);
    // A PI held while another protocol's call was open is this call's own, as dmr_pi() says of a PI it publishes:
    // that call left no DMR values behind. Replacing a DMR call (an identity-less epoch the voice opened, its LCs
    // lost), the live values are still that transmission's, the PI's included, and stay carried.
    if (received != 0U && replaced_other_protocol) {
        ctx->state->dmr_crypto_inherited[slot] = 0U;
    }
    // Live values a replaced call left behind (its terminator missed) are still what the voice path decrypts with,
    // but they are not this call's: published as carried, the call keeps its own (none, until its PI or the voice
    // path's forced or inferred choice supplies them). Once the live values change they are this call's, and so are
    // values that are the decoder's own choice for this call (dmr_flco_crypto_is_decoders_choice()).
    const int carried = dmr_flco_crypto_carried(ctx, slot, algid, kid);
    const dsd_call_crypto_update crypto = {
        .classification = !encrypted ? DSD_CALL_CRYPTO_CLEAR
                          : has_key  ? DSD_CALL_CRYPTO_DECRYPTABLE
                                     : DSD_CALL_CRYPTO_ENCRYPTED_PENDING,
        .algid = algid,
        .kid = kid, /* OTA truth, never the override */
        .mi = mi,
        .audio_permitted = (uint8_t)(!encrypted || has_key),
        .received = carried ? 0U : received,
        .carried = (uint8_t)carried,
        /* This checked LC's own privacy bit, not the hysteresis-filtered one decryption acts on: an encrypted call's
           established classification must not make the next call, whose LC says clear, encrypted. A Kenwood
           scrambler LC's under -9 is the received one (dmr_flco_lc_privacy_observed()). */
        .enc_observed =
            dmr_flco_lc_privacy_observed(ctx) ? DSD_CALL_ENC_OBSERVED_ENCRYPTED : DSD_CALL_ENC_OBSERVED_CLEAR,
        .vendor_key = dmr_flco_lc_vendor_key(ctx),
        .kid_evidence = dmr_flco_lc_kid_evidence(ctx, &held, encrypted),
        .evidence_alg = held.alg,
        .evidence_kid = held.kid,
    };
    if (dsd_call_state_update_crypto(ctx->state, slot, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) > 0) {
        dmr_note_published_live_crypto(ctx->state, slot, algid, kid);
    }
    // A carried update names no evidence; the held message's is still this call's.
    if (carried && held.kind != (uint8_t)DSD_CALL_KID_EVIDENCE_NONE) {
        (void)dmr_note_kid_evidence(ctx->state, slot, held.kind, held.alg, held.kid);
    }
}

// Longest stretch of repeated voice LC headers still read as one
// transmission's preamble. Headers repeat only until the first voice
// superframe (360 ms), so a couple of seconds covers every real preamble
// while bounding how long an epoch whose voice bursts all failed to decode
// can keep absorbing same-identity headers as continuations.
#define DMR_FLCO_HEADER_REPEAT_WINDOW_S 2.0

// The voice LC header repeats through the start of a transmission so late
// entrants can join, and an explicit BEGIN on each repeat mints another epoch,
// which commits the previous epoch's freshly built row as a duplicate event.
// Header repeats can only precede the transmission's first voice superframe,
// so a header arriving within the repeat window on a slot that has not yet
// carried voice media observes a continuation. Once voice has run on the
// epoch, or the window has passed without a single decodable voice frame, the
// header is the next transmission -- a same-identity re-key whose terminator
// was missed -- and opens its own epoch. A header naming a different call
// still forks: the CONTINUE is advisory, and the canonical comparator inside
// dsd_call_state_observe() begins a new epoch on any identity contradiction.
static dsd_call_boundary
dmr_flco_voice_boundary(const dmr_flco_ctx* ctx) {
    if (ctx->type != 1U) {
        return DSD_CALL_BOUNDARY_CONTINUE;
    }
    dsd_call_snapshot current;
    if (dsd_call_state_get(ctx->state, ctx->slot, &current) <= 0 || current.phase != DSD_CALL_PHASE_ACTIVE
        || current.media_active != 0U) {
        return DSD_CALL_BOUNDARY_BEGIN;
    }
    if (dsd_decode_now_mono_s() - current.started_m > DMR_FLCO_HEADER_REPEAT_WINDOW_S) {
        return DSD_CALL_BOUNDARY_BEGIN;
    }
    return DSD_CALL_BOUNDARY_CONTINUE;
}

// A voice header opening a transmission ends the slot's superframe chain, its pending late entry and the previous
// call's checked identifiers (issue #729), and so does an LC naming another call that replaced the active one
// unannounced (its terminator and headers missed), unless a PI header of the call now starting prepared superframe 0
// and its voice sync is still due (a PI decoded ahead of a late header repeat is the call's the header opens). A PI'd
// call whose embedded LC forks the epoch only once its voice runs is re-keyed by late entry (decided limit).
static void
dmr_flco_forget_replaced_crypto_continuity(dsd_state* state, uint8_t slot) {
    if (!dmr_vcrypt_pi_is_fresh(state, slot)) {
        dmr_vcrypt_forget(state, slot);
    }
}

/* A full LC whose own check passed (not a RAS acceptance) named the slot's ACTIVE DMR call's source: the embedded GPS
   LC that follows in this transmission is that radio's (spec 2.2), sent to the target the same LC named while the call
   still has it. The evidence is bound to the transmission (a fade the call layer heals keeps it) and to the reception
   (dsd_position_attribution_learn()); any other LC leaves it alone. */
static void
dmr_flco_note_checked_source(const dmr_flco_ctx* ctx, uint8_t slot) {
    dsd_position_attribution_call call;
    if (!dmr_flco_crc_checked(ctx) || !dsd_position_attribution_call_from_slot(ctx->state, slot, &call)
        || !DSD_SYNC_IS_DMR(call.protocol)) {
        return;
    }
    (void)dsd_position_attribution_learn(
        ctx->state, &call, ctx->source, ctx->target, dmr_flco_call_kind(ctx) == DSD_CALL_KIND_GROUP_VOICE,
        DSD_POSITION_ATTRIBUTION_BIND_TRANSMISSION, &ctx->state->dmr_lc_attribution[slot]);
}

/* A voice LC header begins a transmission, whichever radio sends it: the record of the one before no longer names the
   source of an embedded GPS LC that follows (spec 2.2), even while the call stays ACTIVE (its terminator missed). Only
   this header itself can name the new one, through dmr_flco_note_checked_source() when its own check passed; a header
   whose check failed, a RAS acceptance, a protected or an unknown LC leaves the transmission's reports unattributed. */
static void
dmr_flco_forget_checked_source(const dmr_flco_ctx* ctx) {
    if (ctx->type != 1U || ctx->slot >= 2U) {
        return;
    }
    dsd_position_attribution_clear(&ctx->state->dmr_lc_attribution[ctx->slot]);
}

/* Whether the received identity holds a vendor trunking system (Capacity Plus, Connect Plus, Hytera XPT) that no
   current checked message of the carrier vouches for: the last one heard, which the no-carrier pass keeps for display
   (dsd_rxid_mark_stale()) while the next transmitter on the frequency may be another system's. */
static int
dmr_flco_stale_vendor_trunk(const dsd_state* state) {
    /* The trunking parts dsd_received_identity::dmr_trunk names while one is valid. */
    const uint32_t trunk_parts = DSD_RXID_DMR_REST_LSN | DSD_RXID_DMR_SITE_TEXT | DSD_RXID_DMR_NET | DSD_RXID_DMR_SITE
                                 | DSD_RXID_DMR_BRAND | DSD_RXID_DMR_T3_SYSCODE | DSD_RXID_DMR_XPT_FREE_LCN;
    const dsd_received_identity* const id = &state->rx_id;
    if (id->family != (uint8_t)DSD_RXID_FAMILY_DMR || (id->valid & trunk_parts) == 0U
        || dsd_rxid_dmr_layout_trunk(state) != (uint8_t)DSD_RXID_DMR_TRUNK_NONE) {
        return 0;
    }
    return id->dmr_trunk == (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS
           || id->dmr_trunk == (uint8_t)DSD_RXID_DMR_TRUNK_CONNECT_PLUS
           || id->dmr_trunk == (uint8_t)DSD_RXID_DMR_TRUNK_XPT;
}

/* A standard layout group voice channel user (FLCO 0x00) as its raw FID carries it: FID 0, a Kenwood scrambler LC read
   as FID 0, or Hytera's FID 0x68. */
static int
dmr_flco_is_standard_group_lc(const dmr_flco_ctx* ctx) {
    return ctx->raw_flco == 0x00U
           && (ctx->raw_fid == 0x00U || ctx->raw_fid == 0x68U || (ctx->raw_fid == 0x20U && ctx->is_kenwood_sc != 0U));
}

/* Whether the display branding names a trunking system whose LCs carry 16-bit addresses (Capacity Plus, Hytera XPT).
   The branding is set only from checked messages but outlives their evidence: a trunk-scan revisit restores it while
   the received identity starts over, and the decoder then reads the standard layout until fresh evidence arrives. It
   counts only while no current checked message names the carrier's system: fresh evidence of one decides instead. */
static int
dmr_flco_branded_short_layout(const dsd_state* state) {
    return strncmp(state->dmr_branding_sub, "XPT", 3U) == 0 || strncmp(state->dmr_branding_sub, "Cap+", 4U) == 0;
}

/* The variant a standard group LC proves on a carrier of checked trunking system @p trunk. Hytera XPT reads its target
   with the 16-bit layout: only where the layout the LC was read with (is_xpt, dmr_address_layout_of()) and the
   carrier's checked evidence agree, never one without the other. A Capacity Plus carrier's standard LC is not read,
   and neither is one read with the standard layout on a carrier no current checked message names while the branding
   still names Capacity Plus or XPT: its 24 bits may be a 16-bit address with another field above it. */
static dsd_heard_tg_variant
dmr_flco_standard_group_variant(const dmr_flco_ctx* ctx, uint8_t trunk) {
    const int xpt_carrier = trunk == (uint8_t)DSD_RXID_DMR_TRUNK_XPT;
    if (xpt_carrier || ctx->is_xpt) {
        return (xpt_carrier && ctx->is_xpt) ? DSD_HEARD_TG_XPT : DSD_HEARD_TG_NONE;
    }
    if (trunk == (uint8_t)DSD_RXID_DMR_TRUNK_NONE && dmr_flco_branded_short_layout(ctx->state)) {
        return DSD_HEARD_TG_NONE;
    }
    switch (trunk) {
        case DSD_RXID_DMR_TRUNK_NONE:
        case DSD_RXID_DMR_TRUNK_TIER3: return DSD_HEARD_TG_DMR;
        case DSD_RXID_DMR_TRUNK_CONNECT_PLUS: return DSD_HEARD_TG_CONPLUS;
        default: return DSD_HEARD_TG_NONE;
    }
}

/* The variant whose group this LC names in a layout the decoder reads positively for its raw FID and FLCO, checked
   against the carrier's trunking system where that layout depends on it; NONE for any other LC. Besides the standard
   group LC: the Capacity Plus group call (FID 0x10 FLCO 0x04, an 8-bit group) on a Capacity Plus carrier, and the
   FID 0x10 FLCO 0x10 group voice user (a standard 24-bit group) on a Tier III one. That FLCO is the embedded-LC RAS
   marker form (see dmr_flco_is_capmax_private()), seen on Capacity Plus too; only a header or terminator is eligible
   here (dmr_flco_may_prove_group()), and no capture shows one in this form. The carrier's system is the one its
   current checked messages name (dsd_rxid_dmr_layout_trunk(), the address layout's source), never one the record only
   still holds: while that is a vendor system's, which system the carrier is on is unknown and nothing is proved, until
   a checked message names it again or a carrier boundary resets the record. The Capacity Max marker alone is no
   evidence: -F may take it from a RAS C_ALOHA whose CRC no one can check. */
static dsd_heard_tg_variant
dmr_flco_heard_group_variant(const dmr_flco_ctx* ctx) {
    /* A Capacity Plus group call that names its own rest channel names Capacity Plus itself, as the brand it notes once
       read says (dmr_flco_prepare_regular_state()). A header has noted it by now; a terminator proves its group before
       it is read, so its own field decides here, whatever system the carrier named before (issue #950). */
    if (ctx->raw_fid == 0x10U && ctx->raw_flco == 0x04U && !ctx->protected_lc
        && dmr_flco_cap_plus_rest_lsn((uint32_t)convert_bits_into_output(&ctx->lc_bits[51], 5)) > 0) {
        return DSD_HEARD_TG_CAPPLUS;
    }
    if (dmr_flco_stale_vendor_trunk(ctx->state)) {
        return DSD_HEARD_TG_NONE;
    }
    const uint8_t trunk = dsd_rxid_dmr_layout_trunk(ctx->state);
    if (dmr_flco_is_standard_group_lc(ctx)) {
        return dmr_flco_standard_group_variant(ctx, trunk);
    }
    if (ctx->raw_fid != 0x10U || ctx->is_xpt) {
        return DSD_HEARD_TG_NONE;
    }
    if (ctx->raw_flco == 0x04U && trunk == (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS) {
        return DSD_HEARD_TG_CAPPLUS;
    }
    if (ctx->raw_flco == 0x10U && trunk == (uint8_t)DSD_RXID_DMR_TRUNK_TIER3) {
        return DSD_HEARD_TG_DMR;
    }
    return DSD_HEARD_TG_NONE;
}

/* Whether this LC may prove a group at all: a voice LC header or terminator (never an embedded LC) that is a voice
   channel user, on slot 0 or 1 (an unknown slot is out of range), whose own check passed (never a RAS acceptance) and
   whose payload is readable. */
static int
dmr_flco_may_prove_group(const dmr_flco_ctx* ctx) {
    return (ctx->type == 1U || ctx->type == 2U) && ctx->voice_user && ctx->slot < DSD_CALL_STATE_SLOT_COUNT
           && dmr_flco_crc_checked(ctx) && dmr_flco_lc_readable(ctx);
}

/* The target and source the LC's bits carry in the layout @p variant reads (a terminator's are not parsed yet when it
   ends the slot): the Capacity Plus group call's 8-bit group, the Hytera XPT 16-bit target, the standard 24 bits
   otherwise; the 16-bit source of the first two. */
static void
dmr_flco_heard_group_ids(const dmr_flco_ctx* ctx, dsd_heard_tg_variant variant, uint32_t* target, uint32_t* source) {
    if (variant == DSD_HEARD_TG_CAPPLUS || variant == DSD_HEARD_TG_XPT) {
        *target = variant == DSD_HEARD_TG_CAPPLUS ? dmr_flco_cap_plus_group_of(ctx->lc_bits)
                                                  : dmr_flco_xpt_target_of(ctx->lc_bits);
        *source = dmr_flco_short_source_of(ctx->lc_bits);
        return;
    }
    *target = (uint32_t)convert_bits_into_output(&ctx->lc_bits[24], 24);
    *source = (uint32_t)convert_bits_into_output(&ctx->lc_bits[48], 24);
}

/* Whether @p call is the open DMR group transmission naming @p target and @p source, not yet noted. */
static int
dmr_flco_call_is_group_of(const dsd_call_snapshot* call, uint32_t target, uint32_t source) {
    return call->phase == DSD_CALL_PHASE_ACTIVE && call->heard_noted == 0U && DSD_SYNC_IS_DMR(call->protocol)
           && call->kind == DSD_CALL_KIND_GROUP_VOICE && call->ota_target_id == target && call->ota_source_id == source;
}

/* A checked voice LC header or terminator (dmr_flco_may_prove_group()) proves the group it names for its slot's open
   transmission (issue #903): a group voice channel user of dmr_flco_heard_group_variant(), whose slot's ACTIVE DMR
   group call carries the same target and source. Another transmission, an embedded LC, a grant and a voice sync prove
   nothing. dsd_call_state_note_verified_target() classifies once per transmission. */
static void
dmr_flco_note_heard_group(const dmr_flco_ctx* ctx) {
    if (!dmr_flco_may_prove_group(ctx)) {
        return;
    }
    const dsd_heard_tg_variant variant = dmr_flco_heard_group_variant(ctx);
    if (variant == DSD_HEARD_TG_NONE) {
        return;
    }
    uint32_t target = 0U;
    uint32_t source = 0U;
    dmr_flco_heard_group_ids(ctx, variant, &target, &source);
    dsd_call_snapshot call;
    if (dsd_call_state_get(ctx->state, ctx->slot, &call) <= 0 || !dmr_flco_call_is_group_of(&call, target, source)) {
        return;
    }
    dsd_heard_tg_input in;
    DSD_MEMSET(&in, 0, sizeof in);
    in.variant = variant;
    in.id = target;
    dsd_call_state_note_verified_target(ctx->opts, ctx->state, ctx->slot, dsd_call_snapshot_transmission(&call), &in);
}

static void
dmr_flco_publish_voice(dmr_flco_ctx* ctx) {
    if (ctx->slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return;
    }
    // Every per-slot access below indexes this bounded copy. Re-reading ctx->slot after the calls in between loses the
    // bound (an LTO build of GCC 14 then reports the two-slot array writes as out of range under -Werror).
    const uint8_t slot = ctx->slot;
    const dsd_call_observation observation = {
        .protocol = dmr_flco_voice_protocol(ctx->state),
        .slot = slot,
        .kind = dmr_flco_call_kind(ctx),
        .ota_target_id = ctx->target,
        .policy_target_id = ctx->target,
        .ota_source_id = ctx->source,
        /*
         * No channel: the embedded LC carries none. The DMR trunk SM owns this
         * field and publishes the tuned LPCN from the grant that sent us here
         * (handle_voice_sync() in dmr_trunk_sm.c), and dsd_call_state_observe()
         * leaves a previously observed channel alone when an observation omits
         * one, so saying nothing here is what preserves the SM's value.
         *
         * The LC carries no frequency either. The voice channel's stands in only
         * while the receiver followed a grant to it: with trunking off every
         * decoded grant writes trunk_vc_freq[] for display (dmr_csbk.c) while the
         * receiver stays put, so there it names another channel, not the carrier
         * this call is decoded on (issue #575).
         */
        .frequency_hz = dsd_opts_trunk_vc_followed(ctx->opts) ? ctx->state->trunk_vc_freq[slot] : 0,
        .service_options = dmr_flco_record_so(ctx, ctx->so),
        .emergency = (uint8_t)((ctx->so & 0x80U) != 0U),
        .priority = (uint8_t)(ctx->so & 0x03U),
        .has_service_metadata = 1U,
    };
    dsd_call_snapshot before;
    const int was_active = dsd_call_state_get(ctx->state, slot, &before) > 0 && before.phase == DSD_CALL_PHASE_ACTIVE;
    const dsd_call_boundary boundary = dmr_flco_voice_boundary(ctx);
    (void)dsd_call_state_observe(ctx->state, &observation, boundary);
    // The checked LC names the slot's call for the trunk state machine: what a preemption candidate is compared with.
    dmr_sm_note_lc_identity(ctx->opts, ctx->state, (int)slot, observation.kind, ctx->target, ctx->source);
    dmr_flco_note_checked_source(ctx, slot);
    dsd_call_snapshot after;
    const int have_after = dsd_call_state_get(ctx->state, slot, &after) > 0;
    const int epoch_forked = was_active && have_after && after.epoch != before.epoch;
    if (boundary == DSD_CALL_BOUNDARY_BEGIN || epoch_forked) {
        dmr_flco_forget_replaced_crypto_continuity(ctx->state, slot);
    }
    // A new transmission replaced the slot's active call, whose terminator was missed, so the vendor late-entry mode
    // was that call's (issue #657): a voice LC header after the call carried voice (or after the header repeat window),
    // which dmr_flco_voice_boundary() reads as the next transmission even where it specializes an identity-less epoch
    // (a Kirisun or Hytera Enhanced call whose own LCs publish no identity) instead of opening its own, or an LC naming
    // another call, which forks the epoch. Header repeats and embedded LCs of the same call keep the mode, and so does
    // evidence decoded before any call was active (a PI after a lost voice LC header).
    if (was_active && (boundary == DSD_CALL_BOUNDARY_BEGIN || epoch_forked)) {
        dmr_le_vendor_reset(ctx->state, slot);
        // A PI held for the replaced DMR transmission (its LC header lost, its voice since carried) is that one's, not
        // this call's (issue #995). One held while another protocol's call was open stays for this call.
        if (DSD_SYNC_IS_DMR(before.protocol)) {
            dmr_pi_precall_drop_hold(ctx->state, slot);
        }
        // Where the canonical layer kept the epoch (it names an identity-less one after this call), the record still
        // holds what the replaced transmission published into it: none of that is this call's.
        if (have_after && after.epoch == before.epoch) {
            (void)dsd_call_state_forget_crypto_values(ctx->state, slot, DSD_SYNC_DMR_BS_VOICE_POS);
        }
        // The slot's live ALG ID, key id and MI are still the replaced call's. Decryption keeps them, exactly as it
        // always has; publication marks them as that call's, so the new call never shows them as its own.
        const dmr_slot_crypto live = dmr_slot_crypto_fields(ctx->state, slot);
        ctx->state->dmr_crypto_inherited[slot] = 1U;
        ctx->state->dmr_crypto_inherited_algid[slot] = *live.algid;
        ctx->state->dmr_crypto_inherited_keyid[slot] = *live.keyid;
    }
    dmr_flco_publish_crypto(ctx, slot, was_active && !DSD_SYNC_IS_DMR(before.protocol));
    // A voice LC header proves the group of the call it just published (an embedded LC proves none).
    dmr_flco_note_heard_group(ctx);
    dsd_event_sync_slot(ctx->opts, ctx->state, slot);
    dsd_signal_search_note_call(ctx->state, slot);
}

// The heal side of the unverified-terminator end. The terminator reset below clears the live
// dmr_fid/dmr_so/payload_algid/payload_keyid/payload_mi the vocoder decrypts and gates with;
// when the "terminator" was really a mis-typed voice burst, the identity-less media mark that
// reopens the epoch a burst later needs them back, and nothing on that path re-signals them (a
// PI header or late-entry rebuild may never come mid-transmission). So the handler stashes the
// live fields -- not the canonical snapshot's copies: the snapshot's MI can lag the superframe
// machinery's advances, and it never carried the FID the Basic Privacy gates require -- and the
// canonical layer's reacquire hook restores them when, and only when, the ended epoch itself is
// healed. The epoch tie plus the all-cleared gate mean a stale stash can never overwrite
// fresher signaling or leak into a later call.
static int
dmr_flco_slot_crypto_is_clear(const dsd_state* state, uint8_t idx, const dmr_slot_crypto* live) {
    return *live->fid == 0U && *live->so == 0U && *live->algid == 0 && *live->keyid == 0 && *live->mi == 0ULL
           && state->dmr_le_vendor[idx] == DMR_LE_VENDOR_NONE;
}

// The stash holds only what the canonical snapshot cannot supply: the FID and service options
// the Basic Privacy gates require, which the snapshot never carried, and the MI as the
// superframe machinery last advanced it, which the snapshot's copy can lag, and the slot's vendor
// late-entry mode (issue #657), which is call state the snapshot never carried. The ALGID and key id
// are not duplicated here: the heal reads back what DMR last published into the ending epoch
// (dmr_live_pub_*, which the call record no longer holds when the values were carried from a call
// whose terminator was missed), else the `previous` snapshot the canonical layer hands it.
static void
dmr_flco_stash_slot_crypto(dsd_state* state, uint8_t slot, uint64_t epoch) {
    const uint8_t idx = slot != 0U ? 1U : 0U;
    const dmr_slot_crypto live = dmr_slot_crypto_fields(state, idx);
    state->dmr_heal_valid[idx] = 0U;
    if (dmr_flco_slot_crypto_is_clear(state, idx, &live)) {
        return;
    }
    state->dmr_heal_fid[idx] = *live.fid;
    state->dmr_heal_so[idx] = *live.so;
    state->dmr_heal_mi[idx] = *live.mi;
    state->dmr_heal_le_vendor[idx] = state->dmr_le_vendor[idx];
    // The reset clears the mark that the live ALG ID and key id are a replaced call's (dmr_crypto_inherited); the heal
    // puts the values back, so it must put the mark back with them, or the healed call would publish them as its own.
    state->dmr_heal_inherited[idx] = state->dmr_crypto_inherited[idx];
    state->dmr_heal_inherited_algid[idx] = state->dmr_crypto_inherited_algid[idx];
    state->dmr_heal_inherited_keyid[idx] = state->dmr_crypto_inherited_keyid[idx];
    state->dmr_heal_vc_ref_state[idx] = state->dmr_vc_ref_state[idx];
    state->dmr_heal_vc_ref_clock[idx] = state->dmr_vc_ref_clock[idx];
    state->dmr_heal_vc_ref_epoch[idx] = state->dmr_vc_ref_epoch[idx];
    state->dmr_heal_vc_ref_carrier[idx] = state->dmr_vc_ref_carrier[idx];
    state->dmr_heal_vc_untrusted[idx] = state->dmr_vc_untrusted[idx];
    state->dmr_heal_pi_verified[idx] = state->dmr_crypto_pi_verified[idx];
    state->dmr_heal_epoch[idx] = epoch;
    state->dmr_heal_valid[idx] = 1U;
}

static void
dmr_flco_heal_restore(dsd_state* state, uint8_t slot, const dsd_call_snapshot* previous) {
    if (state == NULL || previous == NULL || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return;
    }
    const uint8_t idx = slot != 0U ? 1U : 0U;
    if (!DSD_SYNC_IS_DMR(previous->protocol) || state->dmr_heal_valid[idx] == 0U
        || state->dmr_heal_epoch[idx] != previous->epoch) {
        return;
    }
    // Only into a slot whose live fields are entirely cleared -- the post-reset shape -- so
    // fresher signaling (a header that decoded between the reset and the heal) never loses.
    const dmr_slot_crypto live = dmr_slot_crypto_fields(state, idx);
    if (!dmr_flco_slot_crypto_is_clear(state, idx, &live)) {
        return;
    }
    *live.fid = state->dmr_heal_fid[idx];
    *live.so = state->dmr_heal_so[idx];
    // The ALG ID and key id this epoch last carried live: DMR's own record of what it published, since the call
    // record keeps only the call's own (a carried value from a call whose terminator was missed is not in it).
    const int published = state->dmr_live_pub_epoch[idx] == previous->epoch;
    *live.algid = published ? state->dmr_live_pub_algid[idx] : (int)previous->algid;
    *live.keyid = published ? state->dmr_live_pub_keyid[idx] : (int)previous->kid;
    *live.mi = state->dmr_heal_mi[idx];
    state->dmr_le_vendor[idx] = state->dmr_heal_le_vendor[idx];
    state->dmr_crypto_inherited[idx] = state->dmr_heal_inherited[idx];
    state->dmr_crypto_inherited_algid[idx] = state->dmr_heal_inherited_algid[idx];
    state->dmr_crypto_inherited_keyid[idx] = state->dmr_heal_inherited_keyid[idx];
    // The superframe chain the MI belongs to comes back with it (issue #729): the clock went on running across the
    // gap, so the next voice sync catches up over the superframes it spanned.
    state->dmr_vc_ref_state[idx] = state->dmr_heal_vc_ref_state[idx];
    state->dmr_vc_ref_clock[idx] = state->dmr_heal_vc_ref_clock[idx];
    state->dmr_vc_ref_epoch[idx] = state->dmr_heal_vc_ref_epoch[idx];
    state->dmr_vc_ref_carrier[idx] = state->dmr_heal_vc_ref_carrier[idx];
    state->dmr_vc_untrusted[idx] = state->dmr_heal_vc_untrusted[idx];
    state->dmr_crypto_pi_verified[idx] = state->dmr_heal_pi_verified[idx];
    // Restoring the stash re-establishes the classification, so the resumed transmission is not re-proved from
    // scratch. It ends no hold on the slot's voice: the stash copies the live fields, which an embedded LC whose
    // checksum failed also writes (dmr_flco_sync_active_call_state()), so it is no check of the call's. A slot a
    // checked LC or PI of its call released when it was decoded is not held, and a heal leaves it so.
    dmr_enc_class_force(state, idx, (*live.so & 0x40U) != 0U);
    state->dmr_heal_valid[idx] = 0U;
    // The healed epoch is a new one, seeded with the record's (the call's own) crypto, which leaves out carried live
    // values. Bind the restored live values to it, so a later heal of this epoch restores them too rather than falling
    // back to the record.
    dmr_note_published_live_crypto(state, idx, *live.algid, *live.keyid);
}

// Install the heal hook exactly once, per the contract in call_state.h ("Install once from the
// decode path before the first heal can occur"). The hook slot is a single process-global; a
// re-install per terminator would be a repeated unsynchronized function-pointer write, and any
// second protocol adopting the heal pattern would silently steal the slot -- the guard makes
// that a one-time, first-DMR-decode event instead of a per-burst race surface.
static void
dmr_flco_ensure_heal_hook(void) {
    static int installed = 0;
    if (!installed) {
        dsd_call_state_set_reacquire_hook(dmr_flco_heal_restore);
        installed = 1;
    }
}

// The end reason tracks how much of the terminator could be read. A terminator whose LC came
// through FEC-clean, unprotected, and CRC-verified is trustworthy end evidence and ends the
// call with the final TERMINATOR reason. Anything less ends it with the recoverable
// unverified-terminator reason: on a RAS system whose key is not the default access key, under the
// aggressive default, every LC fails the masked CRC (gating the end on the CRC would leave RAS
// calls active forever); a garbled LC can pass the 16-bit CRC by chance while its FEC reports
// irrecoverable errors; and a protected LC hides its own FLCO, so it cannot rule out being a
// TD_LC that terminates a data session rather than the slot's voice call. In every unverified shape a voice burst mis-typed as a terminator
// mid-call is healed by the next identity-less media mark reacquiring the epoch instead of
// splitting the transmission in two, while a same-identity header inside the gap still opens
// the next transmission's own epoch. The canonical layer owns what a repeat means on an epoch
// already ended: a second unverified terminator corroborates an unverified end into TERMINATOR
// -- which also releases the held VOICE_END alert, so on repeater systems the hangtime repeat
// alerts within a burst of where a verified terminator would -- but never tightens a sync-loss
// end, whose fade the same fallible evidence cannot explain away. The slot's payload crypto
// resets either way -- keeping it would let the next call on the slot inherit a stale
// algid/key/MI, and before an unverified end's reset it is stashed so the heal can restore it
// (dmr_flco_stash_slot_crypto above). The alias/GPS/superframe metadata has no stash, so it is
// cleared only when the LC itself was readable: an FEC-failed or protected "terminator" may be a
// mis-typed mid-call voice burst, and wiping the half-assembled alias there would lose it for
// the rest of the transmission even after the epoch heals.
static void
dmr_flco_handle_terminator(dmr_flco_ctx* ctx) {
    const int lc_readable = dmr_flco_lc_readable(ctx);
    const int verified = ctx->CRCCorrect == 1U && lc_readable;
    const uint8_t idx = ctx->slot != 0U ? 1U : 0U;
    if (!verified) {
        // The stash must cover every epoch the reset below can strand: one still active, and
        // equally one a recoverable end already closed but that may still reacquire. The fade
        // case is the one that bites -- sync loss ends the epoch, then the terminator that
        // explains the fade arrives with an unreadable LC. It cannot tighten a sync-loss end,
        // but its reset still clears the slot, so without a stash a resumption inside the
        // window comes back with the canonical snapshot claiming encryption and the live
        // decoder holding no ALGID, key or MI.
        dsd_call_snapshot ending;
        if (dsd_call_state_get(ctx->state, ctx->slot, &ending) > 0 && ending.epoch != 0U
            && (ending.phase == DSD_CALL_PHASE_ACTIVE || dsd_call_state_end_reason_is_recoverable(ending.end_reason))) {
            dmr_flco_stash_slot_crypto(ctx->state, ctx->slot, ending.epoch);
        }
    }
    const int ended = dsd_call_state_end_ex(ctx->state, ctx->slot, 0.0,
                                            verified ? DSD_CALL_END_TERMINATOR : DSD_CALL_END_UNVERIFIED_TERMINATOR);
    // Whatever call a Capacity Plus channel status named for this slot has ended with it.
    dmr_sm_capplus_seed_clear(dmr_sm_get_ctx(), (int)ctx->slot);
    if (ended > 0) {
        dsd_event_sync_slot(ctx->opts, ctx->state, ctx->slot);
    }
    // A final end -- a verified terminator, or an unverified one corroborated by a repeat -- can
    // never be followed by a heal, so no stash may linger to be matched against a future epoch.
    // The epoch counter only grows, but dsd_call_context_restore_snapshot() swaps in another
    // trunk-scan target's epochs wholesale, so a stale stash can meet an equal epoch number.
    dsd_call_snapshot settled;
    if (dsd_call_state_get(ctx->state, ctx->slot, &settled) > 0 && settled.phase == DSD_CALL_PHASE_ENDED
        && !dsd_call_state_end_reason_is_recoverable(settled.end_reason)) {
        ctx->state->dmr_heal_valid[idx] = 0U;
    }
    /* The reset is split by what the heal can give back. The crypto half is stashed before an unverified end and
       restored when the epoch heals, so it is safe to clear on every terminator. The metadata half (the partially
       assembled talker alias, the dmr_pdu_sf superframe scratch, the embedded and LRRP GPS) has no stash: clearing it on
       a burst that was really mid-call voice mis-typed as a terminator would lose the transmission's alias for good, so
       it is cleared only when the terminator's LC could be read. */
    dmr_slot_reset_crypto(ctx->state, idx);
    // The call ended: the slot's next call keys from no talkgroup of this one's (keyring_dmr_tg_autoload_apply()).
    keyring_dmr_tg_autoload_forget_slot(ctx->state, idx);
    if (lc_readable) {
        dmr_slot_reset_metadata(ctx->state, idx);
    }
}

static int
dmr_flco_prepare_regular_state(dmr_flco_ctx* ctx) {
    if (*ctx->IrrecoverableErrors != 0 || ctx->is_alias != 0 || ctx->is_gps != 0) {
        return 0;
    }

    // The vendor (shown as the branding) and the identity's vendor only from an LC whose own check passed: one -F
    // accepted as RAS would replace a checked trunk brand's vendor with whatever its FID bits say.
    if (ctx->fid != 0 && dmr_flco_crc_checked(ctx)) {
        ctx->state->dmr_mfid = ctx->fid;
        dsd_rxid_note_dmr_vendor(ctx->state, ctx->fid);
    }

    if (ctx->protected_lc) {
        return -1;
    }

    if (ctx->type != 2) {
        dmr_flco_sync_active_call_state(ctx);
    }

    // The received identity takes the rest LSN only from an LC whose own check passed, never a RAS-accepted one, and
    // before the change test below, so an unchanged repeat proves it again.
    if (ctx->restchannel != -1 && dmr_flco_crc_checked(ctx)) {
        dsd_rxid_note_dmr_rest_lsn(ctx->state, (uint16_t)ctx->restchannel);
        dmr_note_vendor_system(ctx->state, (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, NULL);
        dmr_flco_note_site_system(ctx, (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);
    }
    // The rest LSN steers Cap+ following (the release destination, the no-carrier return), so it is taken only from an
    // LC whose own check passed; clean FEC does not vouch for the payload. Under -F a RAS-accepted LC counts as checked,
    // as a RAS-accepted channel-status CSBK does in dmr_cspdu().
    if (ctx->CRCCorrect == 1U && ctx->restchannel != ctx->state->dmr_rest_channel && ctx->restchannel != -1
        && dmr_sm_control_message_steers(ctx->opts, ctx->state)) {
        ctx->state->dmr_rest_channel = ctx->restchannel;
    }

    return 1;
}

static void
dmr_flco_print_regular_header(dmr_flco_ctx* ctx) {
    dmr_flco_print_type_color(ctx->type, KGRN, KRED, KGRN);
    dmr_print_slot_tag(ctx->state);
    DSD_FPRINTF(stderr, " ");
    DSD_FPRINTF(stderr, "TGT=%u SRC=%u ", ctx->target, ctx->source);
    if (ctx->opts->payload == 1 && ctx->is_xpt == 1 && ctx->flco == 0x3) {
        DSD_FPRINTF(stderr, "HASH=%d ", ctx->tg_hash);
    }
    if (ctx->opts->payload == 1) {
        DSD_FPRINTF(stderr, "FLCO=0x%02X FID=0x%02X SVC=0x%02X ", ctx->flco, ctx->fid, ctx->so);
    }
}

static void
dmr_flco_print_call_class(const dmr_flco_ctx* ctx) {
    if (ctx->fid == 0x68) {
        return;
    }
    if (ctx->flco == 0x4 || ctx->flco == 0x5 || ctx->flco == 0x7 || ctx->flco == 0x23) {
        DSD_FPRINTF(stderr, "Cap+ ");
        if (ctx->flco == 0x4) {
            DSD_FPRINTF(stderr, "Group ");
        } else {
            DSD_FPRINTF(stderr, "Private ");
        }
    } else if (ctx->flco == 0x3 || dmr_flco_is_capmax_private(ctx)) {
        DSD_FPRINTF(stderr, "Private ");
    } else {
        DSD_FPRINTF(stderr, "Group ");
    }
}

// Only a voice channel user's LC reaches the service-option readers below (dmr_flco_handle_voice_user()): any other
// LC carries no service options, and dmr_flco_print_non_voice_lc() shows its raw payload instead.
static void
dmr_flco_print_emergency_flag(const dmr_flco_ctx* ctx) {
    if (ctx->so & 0x80) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, "Emergency ");
    }
}

// The canonical call state -- not the slot's burst hint, which only records the
// last burst decoded -- decides whether the companion slot is mid-call. A slot
// carrying voice can sit on a VLC/PI/TLC or stale hint between voice bursts,
// and this action retries on every corroborated LC, so a single misread would
// synthesize a P_CLEAR that tears the clear companion call down. The voice
// hint stays as corroboration for late entry, where voice bursts decode before
// any LC has opened a canonical epoch.
static int
dmr_flco_slot_call_active(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

static void
dmr_flco_emit_enc_lockout_action(dmr_flco_ctx* ctx) {
    int eslot = ctx->voice_slot;
    int other = eslot ^ 1;
    int other_voice = (other == 0) ? (ctx->state->dmrburstL == 16) : (ctx->state->dmrburstR == 16);
    if (!other_voice) {
        other_voice = dmr_flco_slot_call_active(ctx->state, other);
    }
    if (!other_voice) {
        // Synthesize a P_CLEAR so the trunking layer releases the channel.
        dmr_cspdu_release_channel(ctx->opts, ctx->state);
    } else if (ctx->opts->verbose > 0) {
        DSD_FPRINTF(stderr, " ENC lockout: other slot active with clear voice; stay on VC, mute enc slot. ");
    }
}

/* Key-aware: non-zero when the loaded key material can decrypt this slot's call, so it is
 * followed rather than locked out. Resolves --dmr-tg-key-csv first -- locking out a talkgroup
 * the map can decrypt forces a P_CLEAR and drops the channel, which cannot self-heal. */
static int
dmr_flco_slot_can_decrypt(const dmr_flco_ctx* ctx) {
    // Unlike dmr_flco_publish_crypto(), this runs from the lockout path, which has no slot bound
    // upstream. dsd_dmr_voice_slot_can_decrypt() used to reject an out-of-range slot before
    // reading aes_key_loaded[]; that read now happens in the resolver, so check the bound here.
    if (ctx->slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return 0;
    }
    // Same classification ALG as dmr_flco_publish_crypto(): the two must not disagree.
    const int algid = dsd_dmr_classify_algid(ctx->state, (int)ctx->slot, (int)ctx->so);
    if (algid == 0) {
        const int live_algid = ctx->slot == 0U ? ctx->state->payload_algid : ctx->state->payload_algidR;
        return dmr_flco_missing_alg_key_can_decrypt(ctx, ctx->slot, (uint8_t)live_algid);
    }

    const dsd_dmr_key_material key = dmr_flco_resolve_key_material(ctx, algid);
    return dsd_dmr_voice_kid_can_decrypt(ctx->state, ctx->slot, algid, &key);
}

static void
dmr_flco_emit_enc_lockout_event(dmr_flco_ctx* ctx) {
    char note[128];
    DSD_SNPRINTF(note, sizeof note, "Target: %d; has been locked out; Encryption Lock Out Enabled.", ctx->target);
    dsd_event_note_current_call(ctx->opts, ctx->state, ctx->slot, note);
}

// Arm the ledger for a corroborated, undecryptable encrypted transmission and force the
// channel release. The caller has already established that encryption lockout is the active
// policy and that this LC is not a terminator.
static void
dmr_flco_arm_enc_lockout(dmr_flco_ctx* ctx, uint8_t eslot, int is_group) {
    // Locking the talkgroup out is permanent for the session and the forced P_CLEAR release
    // drops the channel, so only an established (corroborated) encrypted classification may
    // act -- a lone corrupt LC observing the privacy bit stays quarantined by the hysteresis.
    if (!dmr_enc_class_established_enc(ctx->state, eslot) || ctx->target == 0) {
        return;
    }
    if (dmr_flco_slot_can_decrypt(ctx)) {
        // Decryptable also releases any retained entry (e.g. a stale-epoch
        // probe after the matching key was loaded).
        (void)dsd_enc_lockout_release(ctx->state, ctx->target, is_group);
        return;
    }

    const uint8_t algid = (uint8_t)(ctx->slot == 0U ? ctx->state->payload_algid : ctx->state->payload_algidR);
    const uint16_t kid = (uint16_t)(ctx->slot == 0U ? ctx->state->payload_keyid : ctx->state->payload_keyidR);
    // payload_algid 0 means the privacy type never resolved (e.g. Motorola
    // Basic Privacy signaled only by the service option): record the unknown
    // sentinel rather than a literal ALGID 0, which reads as clear.
    const int note_algid = (algid == 0U) ? DSD_ENC_LOCKOUT_ALGID_UNKNOWN : (int)algid;
    if (dsd_enc_lockout_note(ctx->state, ctx->target, is_group, note_algid, (int)kid)) {
        dmr_flco_emit_enc_lockout_event(ctx);
    }
    // Deliberately unconditional (the event above fires once per lock, the
    // release action fires per corroborated LC): retrying the synthesized
    // P_CLEAR until the trunking layer actually drops the channel is what
    // lets an already-locked target still force a release -- the old
    // policy-row path skipped this whenever the target had a label.
    dmr_flco_emit_enc_lockout_action(ctx);
}

static void
dmr_flco_apply_enc_lockout(dmr_flco_ctx* ctx) {
    // The classification the call's LC set, on the slot its voice is judged on.
    const uint8_t eslot = ctx->voice_slot;
    const int is_group = dmr_flco_call_kind(ctx) == DSD_CALL_KIND_GROUP_VOICE;
    // The ledger is suspended -- not erased -- whenever encryption lockout is not
    // the active policy, so neither arming nor releasing may run while following
    // encrypted calls (or with trunking off). Matches the P25 handle_enc release
    // guard and the NXDN VCALL early return; without it a clear DMR LC in follow
    // mode would drop entries that then owe a fresh probe once lockout returns.
    // Only an LC whose check passed (a RAS acceptance under -F included) names the talkgroup it acts on: one whose
    // checksum failed may name another call's, which it must neither lock out nor release.
    const int lockout_active =
        (ctx->opts->trunk_enable == 1 && ctx->opts->trunk_tune_enc_calls == 0) && ctx->CRCCorrect == 1U;
    if (!(ctx->so & 0x40)) {
        // Corroborated clear voice on this target releases any retained
        // lockout entry so a talkgroup that stopped encrypting recovers.
        if (lockout_active && ctx->target != 0 && ctx->type != 2U
            && dmr_enc_class_established_clear(ctx->state, eslot)) {
            (void)dsd_enc_lockout_release(ctx->state, ctx->target, is_group);
        }
        return;
    }
    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, "Encrypted ");
    if (!lockout_active) {
        return;
    }
    // A terminator's privacy bit describes the transmission that just ended; blocking the
    // talkgroup and forcing a release for a call that is already over would only tear down
    // whatever follows on the channel.
    if (ctx->type == 2U) {
        return;
    }
    dmr_flco_arm_enc_lockout(ctx, eslot, is_group);
}

static void
dmr_flco_print_service_options(const dmr_flco_ctx* ctx) {
    if ((ctx->fid == 0x10) && (ctx->so & 0x20)) {
        DSD_FPRINTF(stderr, "TXI ");
    }
    if ((ctx->fid == 0x10) && (ctx->so & 0x10)) {
        DSD_FPRINTF(stderr, "RPT ");
    }
    if (ctx->so & 0x08) {
        DSD_FPRINTF(stderr, "Broadcast ");
    }
    if (ctx->so & 0x04) {
        DSD_FPRINTF(stderr, "OVCM ");
    }
    if (ctx->so & 0x03) {
        if ((ctx->so & 0x03) == 0x01) {
            DSD_FPRINTF(stderr, "Priority 1 ");
        } else if ((ctx->so & 0x03) == 0x02) {
            DSD_FPRINTF(stderr, "Priority 2 ");
        } else if ((ctx->so & 0x03) == 0x03) {
            DSD_FPRINTF(stderr, "Priority 3 ");
        } else {
            DSD_FPRINTF(stderr, "No Priority ");
        }
    }
}

static void
dmr_flco_print_branding(dmr_flco_ctx* ctx) {
    if (ctx->fid == 0x68) {
        DSD_FPRINTF(stderr, "Hytera ");
    }
    if (ctx->is_xpt) {
        DSD_FPRINTF(stderr, "XPT ");
    }
    if (ctx->fid == 0x68 && ctx->flco == 0x00) {
        DSD_FPRINTF(stderr, "Group ");
    }
    if (ctx->fid == 0x68 && ctx->flco == 0x03) {
        DSD_FPRINTF(stderr, "Private ");
    }
    if (ctx->is_kenwood_sc) {
        DSD_FPRINTF(stderr, "Kenwood Scrambler ");
    }
    DSD_FPRINTF(stderr, "Call ");
    if (ctx->is_cap_plus == 1 && ctx->restchannel != -1) {
        DSD_FPRINTF(stderr, "%s ", KYEL);
        DSD_FPRINTF(stderr, "Rest LSN: %d", ctx->restchannel);
    }
    DSD_FPRINTF(stderr, "%s ", KNRM);
}

/* The label of the LC's target as the call history names it. Target 0 is unknown, never an ID, so it has none. */
static void
dmr_flco_print_tg_label(const dmr_flco_ctx* ctx) {
    char name[DSD_SOURCE_ALIAS_NAME_MAX];
    if (ctx->target != 0U
        && dsd_call_target_label_lookup(ctx->state, dmr_flco_call_kind(ctx), ctx->target, NULL, 0, name,
                                        sizeof(name))) {
        DSD_FPRINTF(stderr, "%s", KCYN);
        DSD_FPRINTF(stderr, "[%s] ", name);
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

/* The Basic Privacy or Hytera key of the LC's call, the one it is decrypted with (dmr_flco_call_key_of()), printed
   only for an LC dmr_flco_prints_call_key() admits. */
static void
dmr_flco_print_dmr_basic_keys(const dmr_flco_ctx* ctx, const dmr_flco_call_key* key) {
    if ((key->flags[0] != 0U || key->words[0] != 0ULL) && ctx->fid == 0x10) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[16];
        DSD_FPRINTF(stderr, "Key %s ",
                    dsd_secret_format_decimal(key_text, sizeof key_text, dmr_flco_show_keys(ctx), key->words[0], 0U));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void
dmr_flco_print_hytera_basic_key(const dmr_flco_ctx* ctx, const dmr_flco_call_key* key) {
    if (dsd_key_hytera_words_present(key->words[1], key->flags[1]) && ctx->fid == 0x68) {
        const unsigned int segment_count = dmr_flco_hytera_key_segment_count(key);
        if (segment_count >= 2U) {
            DSD_FPRINTF(stderr, "\n ");
        }
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[68];
        DSD_FPRINTF(stderr, "Key %s ",
                    dmr_flco_format_hytera_basic_key(key_text, sizeof key_text, ctx, key, segment_count));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void
dmr_flco_print_alg21_keys(const dmr_flco_ctx* ctx) {
    if (ctx->slot == 0 && ctx->state->payload_algid == 0x21 && dsd_key_scalar_present(ctx->state, 0)) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[17];
        DSD_FPRINTF(stderr, "Key %s ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->R, 10U, 0));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
    if (ctx->slot == 1 && ctx->state->payload_algidR == 0x21 && dsd_key_scalar_present(ctx->state, 1)) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[17];
        DSD_FPRINTF(stderr, "Key %s ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->RR, 10U, 0));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

/* Whether either Basic Privacy or Hytera key printer can print the LC's call key: an encrypted call (privacy bit) of a
   known slot with no ALG ID, under the Motorola (0x10) or Hytera (0x68) FID, and no key ID unless the key is forced
   (-4), as the vocoder applies it. Any other LC reads no key at all. */
static int
dmr_flco_prints_call_key(const dmr_flco_ctx* ctx) {
    if (ctx->slot > 1U || (ctx->so & 0x40U) == 0U || (ctx->fid != 0x10U && ctx->fid != 0x68U)) {
        return 0;
    }
    const int algid = ctx->slot == 0U ? ctx->state->payload_algid : ctx->state->payload_algidR;
    const int keyid = ctx->slot == 0U ? ctx->state->payload_keyid : ctx->state->payload_keyidR;
    return algid == 0 && (keyid == 0 || ctx->state->M == 1);
}

static void
dmr_flco_print_loaded_keys(const dmr_flco_ctx* ctx) {
    if (dmr_flco_prints_call_key(ctx)) {
        dmr_flco_call_key key;
        dmr_flco_call_key_of(ctx, &key);
        dmr_flco_print_dmr_basic_keys(ctx, &key);
        dmr_flco_print_hytera_basic_key(ctx, &key);
        DSD_SECURE_ZERO(&key, sizeof(key));
    }
    dmr_flco_print_alg21_keys(ctx);
}

static void
dmr_flco_print_alg02_keys(const dmr_flco_ctx* ctx) {
    if (ctx->slot == 0 && ctx->state->payload_algid == 0x02 && dsd_key_scalar_present(ctx->state, 0)) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[17];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->R, 10U, 0));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
    if (ctx->slot == 1 && ctx->state->payload_algidR == 0x02 && dsd_key_scalar_present(ctx->state, 1)) {
        DSD_FPRINTF(stderr, "%s", KYEL);
        char key_text[17];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_hex(key_text, sizeof key_text, dmr_flco_show_keys(ctx), ctx->state->RR, 10U, 0));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void
dmr_flco_print_aes_24_25_keys(const dmr_flco_ctx* ctx) {
    if (ctx->slot == 0 && (ctx->state->payload_algid == 0x25 || ctx->state->payload_algid == 0x24)
        && ctx->state->aes_key_loaded[0] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        DSD_FPRINTF(stderr, "%s", KYEL);
        const unsigned long long segments[4] = {ctx->state->A1[0], ctx->state->A2[0], ctx->state->A3[0],
                                                ctx->state->A4[0]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, dmr_flco_show_keys(ctx), segments,
                                                   (ctx->state->payload_algid == 0x25) ? 4U : 2U));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
    if (ctx->slot == 1 && (ctx->state->payload_algidR == 0x25 || ctx->state->payload_algidR == 0x24)
        && ctx->state->aes_key_loaded[1] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        DSD_FPRINTF(stderr, "%s", KYEL);
        const unsigned long long segments[4] = {ctx->state->A1[1], ctx->state->A2[1], ctx->state->A3[1],
                                                ctx->state->A4[1]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s ",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, dmr_flco_show_keys(ctx), segments,
                                                   (ctx->state->payload_algidR == 0x25) ? 4U : 2U));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void
dmr_flco_print_aes_36_37_keys(const dmr_flco_ctx* ctx) {
    if (ctx->slot == 0 && (ctx->state->payload_algid == 0x36 || ctx->state->payload_algid == 0x37)
        && ctx->state->aes_key_loaded[0] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        DSD_FPRINTF(stderr, "%s", KYEL);
        const unsigned long long segments[4] = {ctx->state->A1[0], ctx->state->A2[0], ctx->state->A3[0],
                                                ctx->state->A4[0]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, dmr_flco_show_keys(ctx), segments, 4U));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
    if (ctx->slot == 1 && (ctx->state->payload_algidR == 0x36 || ctx->state->payload_algidR == 0x37)
        && ctx->state->aes_key_loaded[1] == 1) {
        DSD_FPRINTF(stderr, "\n ");
        DSD_FPRINTF(stderr, "%s", KYEL);
        const unsigned long long segments[4] = {ctx->state->A1[1], ctx->state->A2[1], ctx->state->A3[1],
                                                ctx->state->A4[1]};
        char key_text[68];
        DSD_FPRINTF(stderr, "Key: %s",
                    dsd_secret_format_u64_segments(key_text, sizeof key_text, dmr_flco_show_keys(ctx), segments, 4U));
        DSD_FPRINTF(stderr, "%s ", KNRM);
    }
}

static void
dmr_flco_print_extended_keys(const dmr_flco_ctx* ctx) {
    dmr_flco_print_alg02_keys(ctx);
    dmr_flco_print_aes_24_25_keys(ctx);
    dmr_flco_print_aes_36_37_keys(ctx);
}

static void
dmr_flco_finalize(dmr_flco_ctx* ctx) {
    if (ctx->unk == 1 || (ctx->pf == 1 && dmr_flco_check_passed(ctx))) {
        DSD_FPRINTF(stderr, " FLCO=0x%02X FID=0x%02X ", ctx->flco, ctx->fid);
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
    if (*ctx->IrrecoverableErrors != 0) {
        if (ctx->type != 3) {
            DSD_FPRINTF(stderr, "\n");
        }
        DSD_FPRINTF(stderr, "%s", KRED);
        dmr_print_slot_tag(ctx->state);
        DSD_FPRINTF(stderr, " FLCO FEC ERR ");
        DSD_FPRINTF(stderr, "%s", KNRM);
    }
}

/* A voice channel user's LC: its call, scan hold, encryption lockout and the terminal line of its parties and service
   options. */
static void
dmr_flco_handle_voice_user(dmr_flco_ctx* ctx) {
    dmr_flco_print_regular_header(ctx);
    dmr_flco_print_call_class(ctx);
    const int is_private = dmr_flco_call_kind(ctx) == DSD_CALL_KIND_PRIVATE_VOICE;
    // The scan hold takes only identity that cleared its check. CRCCorrect is also 1 for a RAS-accepted LC under -F;
    // that exception is deliberate (trunk_scan_hooks.h), so a scanned RAS repeater still holds.
    if (ctx->CRCCorrect == 1U) {
        dsd_trunk_scan_hook_dmr_conventional_activity(ctx->opts, ctx->state, ctx->target, ctx->source, is_private,
                                                      (ctx->so & 0x40U) != 0U, 0);
    }
    dmr_flco_print_emergency_flag(ctx);
    if (ctx->type != 2U && ctx->CRCCorrect == 1U) {
        dmr_flco_publish_voice(ctx);
    }
    dmr_flco_apply_enc_lockout(ctx);
    dmr_flco_print_service_options(ctx);
    dmr_flco_print_branding(ctx);
    dmr_flco_print_tg_label(ctx);
    dmr_flco_print_loaded_keys(ctx);
    dmr_flco_print_extended_keys(ctx);
}

static void
dmr_flco_run(dmr_flco_ctx* ctx) {
    dmr_flco_ensure_heal_hook();
    dmr_flco_forget_checked_source(ctx);
    dmr_flco_detect_special_modes(ctx);
    ctx->protected_lc = dmr_flco_is_protected(ctx);
    dmr_flco_print_protected_lc(ctx);

    // A terminator burst ends the slot's call before any LC-payload gate. The
    // burst type is FEC-protected separately from the LC, so a protected LC,
    // an unknown/vendor FID, or an irrecoverable LC still marks the end of the
    // transmission it follows; leaving those calls to fade into a sync-loss
    // end would let the next same-identity transmission merge into their row.
    // Only a cleanly read FLCO 0x30 is exempt -- a TD_LC terminates a data
    // session, not the slot's voice call -- and it must be cleanly read: a
    // protected or FEC-failed LC cannot vouch for its own FLCO. Those unreadable
    // shapes might still be a TD_LC arriving mid-voice-call, which is why the
    // handler ends them only recoverably: if voice bursts keep coming, the next
    // media mark heals the epoch and restores the stashed slot crypto, so the
    // cost of the ambiguity is one burst, not a split call or lost decryption.
    // The exemption keeps another FID's FLCO 0x30 too: it is no TD_LC (it resets
    // no data session, dmr_flco_is_td_lc()), but the end-of-call reset would
    // clear a lane's packet buffer under an armed assembly (issue #1077), so it
    // ends no call either.
    if (ctx->type == 2U && !(dmr_flco_lc_readable(ctx) && ctx->raw_flco == 0x30U)) {
        // A checked terminator proves the group of the transmission it ends, which it must find still open.
        dmr_flco_note_heard_group(ctx);
        dmr_flco_handle_terminator(ctx);
    }

    if (*ctx->IrrecoverableErrors == 0) {
        if (dmr_flco_handle_no_error_paths(ctx)) {
            dmr_flco_release_unread_voice_hold(ctx);
            dmr_flco_finalize(ctx);
            return;
        }
    } else if (ctx->type != 2U && dmr_flco_handle_irrecoverable_hytera_enhanced(ctx)) {
        // Gated off terminator bursts: the handler above just ended the call and reset the
        // slot's crypto for the heal, and letting a Hytera-Enhanced-shaped FEC-failed LC
        // re-populate payload_algid/keyid/mi here would leave dmr_fid=0 beside a non-zero
        // ALGID and make dmr_flco_slot_crypto_is_clear() refuse the restore forever.
        dmr_flco_finalize(ctx);
        return;
    }

    int regular_state = dmr_flco_prepare_regular_state(ctx);
    if (regular_state > 0) {
        if (ctx->voice_user) {
            dmr_flco_handle_voice_user(ctx);
        } else {
            dmr_flco_print_non_voice_lc(ctx);
        }
    }

    dmr_flco_finalize(ctx);
}

//combined flco handler (vlc, tlc, emb), minus the superfluous structs and strings
void
dmr_flco(dsd_opts* opts, dsd_state* state, uint8_t lc_bits[], uint32_t CRCCorrect, uint32_t* IrrecoverableErrors,
         uint8_t type) {
    dmr_flco_ctx ctx;
    dmr_flco_ctx_init(&ctx, opts, state, lc_bits, CRCCorrect, IrrecoverableErrors, type);
    // The burst handler indexed its CRC scope by the TACT slot. Mono mode re-homes this
    // LC onto slot 0, so its CRC verdict must follow it (issue #552 item 3). OR and
    // restore preserve an outer slot-0 verdict, including across the early-return paths.
    const uint8_t saved = state->event_crc_invalid[0];
    if (ctx.slot_collapsed) {
        state->event_crc_invalid[0] |= state->event_crc_invalid[ctx.burst_slot];
    }
    dmr_flco_run(&ctx);
    state->event_crc_invalid[0] = saved;
}

static const char*
dmr_activity_type_label(uint8_t activity, char* fallback, size_t fallback_sz) {
    switch (activity) {
        case 0x0: return "Idle";
        case 0x2: return "Group CSBK";
        case 0x3: return "Ind CSBK";
        case 0x8: return "Group Voice";
        case 0x9: return "Ind Voice";
        case 0xA: return "Ind Data";
        case 0xB: return "Group Data";
        case 0xC: return "Group Emergency";
        case 0xD: return "Ind Emergency";
        default: DSD_SNPRINTF(fallback, fallback_sz, "Res %X", activity); return fallback;
    }
}

static const char*
dmr_model_label(uint8_t model) {
    switch (model) {
        case 0: return "Tiny";
        case 1: return "Small";
        case 2: return "Large";
        case 3: return "Huge";
        default: return "Unknown";
    }
}

/* A short LC's console line. A voice burst's CACH (dmr_cach_voice()) under -Z comes after the burst's AMBE frames,
   each of which ends its own line (@p voice_payload): the short LC's line starts where they left off and ends itself.
   Otherwise it follows the burst's own line, which its caller ends: it opens a line of its own and leaves it open. */
static void
dmr_short_lc_line_open(int voice_payload) {
    if (!voice_payload) {
        DSD_FPRINTF(stderr, "\n");
    }
}

static void
dmr_short_lc_line_close(int voice_payload) {
    if (voice_payload) {
        DSD_FPRINTF(stderr, "\n");
    }
}

static void
dmr_cach_print_single_fragment(const dsd_state* state, uint8_t slco_bits[68], int voice_payload) {
    uint8_t slco = (uint8_t)convert_bits_into_output(&slco_bits[0], 4);

    dmr_short_lc_line_open(voice_payload);
    DSD_FPRINTF(stderr, "%s", KYEL);
    dmr_print_slot_tag(state);
    if (slco == 0x0) {
        DSD_FPRINTF(stderr, " SLCO NULL (single) ");
    } else if (slco == 0x1) {
        uint8_t ts1_act = (uint8_t)convert_bits_into_output(&slco_bits[4], 4);
        uint8_t ts2_act = (uint8_t)convert_bits_into_output(&slco_bits[8], 4);
        char ts1_buf[16];
        char ts2_buf[16];
        const char* ts1_str = dmr_activity_type_label(ts1_act, ts1_buf, sizeof(ts1_buf));
        const char* ts2_str = dmr_activity_type_label(ts2_act, ts2_buf, sizeof(ts2_buf));
        DSD_FPRINTF(stderr, " SLC Activity (single) TS1: %s; TS2: %s;", ts1_str, ts2_str);
    } else if (slco == 0x2 || slco == 0x3) {
        uint8_t model = (uint8_t)convert_bits_into_output(&slco_bits[4], 2);
        if (slco == 0x2) {
            DSD_FPRINTF(stderr, " SLC C_SYS_PARMS (single) Model=%s", dmr_model_label(model));
        } else {
            DSD_FPRINTF(stderr, " SLC P_SYS_PARMS (single) Model=%s", dmr_model_label(model));
        }
    } else if (slco == 0x8) {
        DSD_FPRINTF(stderr, " SLCO Hytera XPT (single)");
    } else if (slco == 0x9) {
        DSD_FPRINTF(stderr, " SLCO Connect Plus Traffic (single)");
    } else if (slco == 0xA) {
        DSD_FPRINTF(stderr, " SLCO Connect Plus Control (single)");
    } else {
        DSD_FPRINTF(stderr, " SLC (single) OPC=0x%X ", slco);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
    dmr_short_lc_line_close(voice_payload);
}

static uint8_t
dmr_cach_handle_single_fragment(dsd_state* state, uint8_t cach_bits[25], uint8_t slco_bits[68], uint8_t err,
                                int voice_payload) {
    for (int i = 0; i < 17; i++) {
        slco_bits[i] = cach_bits[i + 7];
    }

    if (!Hamming17123(slco_bits + 0)) {
        return 1;
    }

    int slot = state->currentslot;
    time_t now = dsd_decode_time();
    if (state->slco_sfrag_last[slot] != 0 && (now - state->slco_sfrag_last[slot]) < 1) {
        return err;
    }
    state->slco_sfrag_last[slot] = now;

    dmr_cach_print_single_fragment(state, slco_bits, voice_payload);
    return err;
}

/* A short LC's four fragments ride four consecutive CACH opportunities, one per burst whichever slot it is
   (TS 102 361-1 §7.1.4): one burst on is 144 symbols, a few either way for the grid's slips; a burst the decoder never
   saw moves the clock a burst further. */
#define DMR_CACH_NEXT_BURST_SYMBOLS 144U
#define DMR_CACH_POSITION_TOLERANCE 12U

/* 1 when a fragment is held and this CACH is the next opportunity after the last one held, on the same carrier and
   reception. The stream timeline is the same too: dmr_cach() clears the assembler when it moves. */
static int
dmr_cach_is_next_opportunity(const dsd_state* state) {
    if (state->dmr_cach_counter <= 0 || state->dmr_cach_carrier != state->carrier_seq
        || state->dmr_cach_tune != state->rx_tune_seq) {
        return 0;
    }
    const uint64_t since = state->symbol_clock - state->dmr_cach_clock;
    return since >= (uint64_t)(DMR_CACH_NEXT_BURST_SYMBOLS - DMR_CACH_POSITION_TOLERANCE)
           && since <= (uint64_t)(DMR_CACH_NEXT_BURST_SYMBOLS + DMR_CACH_POSITION_TOLERANCE);
}

/* Holds the fragment as the next one of the short LC, and where it was taken. */
static void
dmr_cach_store_fragment(dsd_state* state, const uint8_t cach_bits[25]) {
    for (int i = 0; i < 17; i++) {
        state->dmr_cach_fragment[state->dmr_cach_counter][i] = (char)cach_bits[i + 7];
    }
    state->dmr_cach_counter++;
    state->dmr_cach_clock = state->symbol_clock;
    state->dmr_cach_carrier = state->carrier_seq;
    state->dmr_cach_tune = state->rx_tune_seq;
}

static void
dmr_cach_log_crc_error(int voice_payload) {
    dmr_short_lc_line_open(voice_payload);
    DSD_FPRINTF(stderr, "%s", KRED);
    DSD_FPRINTF(stderr, " SLCO CRC ERR");
    DSD_FPRINTF(stderr, "%s", KNRM);
    dmr_short_lc_line_close(voice_payload);
}

static void
dmr_cach_process_final_fragment(dsd_opts* opts, dsd_state* state, int voice_payload) {
    uint8_t slco_raw_bits[68];
    uint8_t slco_bits[68];

    for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 17; i++) {
            slco_raw_bits[i + (17 * j)] = state->dmr_cach_fragment[j][i];
        }
    }

    int i = 0;
    for (; i < 67; i++) {
        int src = (i * 4) % 67;
        slco_bits[i] = slco_raw_bits[src];
    }
    slco_bits[i] = slco_raw_bits[i];

    bool h1 = Hamming17123(slco_bits + 0);
    bool h2 = Hamming17123(slco_bits + 17);
    bool h3 = Hamming17123(slco_bits + 34);

    for (int k = 17; k < 29; k++) {
        slco_bits[k - 5] = slco_bits[k];
    }
    for (int k = 34; k < 46; k++) {
        slco_bits[k - 10] = slco_bits[k];
    }
    for (int k = 36; k < 68; k++) {
        slco_bits[k] = 0;
    }

    if (h1 && h2 && h3 && crc8_ok(slco_bits, 36)) {
        dmr_slco(opts, state, slco_bits, voice_payload);
    } else {
        dmr_cach_log_crc_error(voice_payload);
    }
}

/* The short LC in the CACH (TS 102 361-1 §7.1.4, Table 9.20): a first fragment (LCSS 1), two continuations (LCSS 3)
   and a last fragment (LCSS 2), on consecutive CACH opportunities of either slot. A last fragment decodes only the four
   received in that order (dmr_cach_is_next_opportunity()); any other order, a missed opportunity, an undecodable TACT
   and a completed message clear the assembler, and a first fragment always starts a new message. The standard defines
   no single-fragment short LC (LCSS 0): one is printed as a diagnostic and clears the assembler too.

   A burst reader hands a CACH over after the rest of its burst, so a stream timeline move (symbol_clock_epoch: a
   flush, a looped replay's wrap, a scan step) since the last CACH handed over may lie inside this one's 12 dibits or
   anywhere in its burst: which side of the move the CACH was read on is unknown. The first CACH handed over on a new
   timeline is dropped with the fragments held, fail-closed, and the ones after it assemble as before; at most one short
   LC is lost per move (dmr_cach_epoch remembers the timeline).

   Returns 1 for a dropped CACH, an undecodable TACT or a fragment that joins nothing, else 0. @p voice: the CACH came
   with a voice burst, whose console lines it follows (dmr_short_lc_line_open()). */
static uint8_t
dmr_cach_dispatch(dsd_opts* opts, dsd_state* state, uint8_t cach_bits[25], int voice) {
    const int voice_payload = voice && opts->payload == 1;
    uint8_t tact_bits[7];

    if (state->dmr_cach_epoch != state->symbol_clock_epoch) {
        state->dmr_cach_epoch = state->symbol_clock_epoch;
        dmr_cach_assembler_reset(state);
        return 1;
    }

    for (int i = 0; i < 7; i++) {
        tact_bits[i] = cach_bits[i];
    }

    if (!Hamming_7_4_decode(tact_bits)) {
        dmr_cach_assembler_reset(state);
        return 1;
    }
    const uint8_t lcss = (uint8_t)((tact_bits[2] << 1) | tact_bits[3]);

    if (lcss == 0U) {
        uint8_t slco_bits[68];
        dmr_cach_assembler_reset(state);
        return dmr_cach_handle_single_fragment(state, cach_bits, slco_bits, 0, voice_payload);
    }
    if (lcss == 1U) {
        dmr_cach_assembler_reset(state);
        dmr_cach_store_fragment(state, cach_bits);
        return 0;
    }

    /* A continuation joins a first and at most one continuation; the last fragment joins a first and two. */
    const int held = state->dmr_cach_counter;
    const int joins = lcss == 3U ? (held == 1 || held == 2) : held == 3;
    if (!joins || !dmr_cach_is_next_opportunity(state)) {
        dmr_cach_assembler_reset(state);
        return 1;
    }
    dmr_cach_store_fragment(state, cach_bits);
    if (lcss == 2U) {
        dmr_cach_process_final_fragment(opts, state, voice_payload);
        dmr_cach_assembler_reset(state);
    }
    return 0;
}

uint8_t
dmr_cach(dsd_opts* opts, dsd_state* state, uint8_t cach_bits[25]) {
    return dmr_cach_dispatch(opts, state, cach_bits, 0);
}

uint8_t
dmr_cach_voice(dsd_opts* opts, dsd_state* state, uint8_t cach_bits[25]) {
    return dmr_cach_dispatch(opts, state, cach_bits, 1);
}

typedef struct {
    uint8_t slco;
    uint8_t reg;
    uint16_t csc;
    uint16_t net;
    uint16_t site;
    uint16_t site_bits;
    uint16_t dmrla; /* the user's -D (dmr_tiii_site.h) */
    uint8_t model;
    char model_str[8];
    char ts1_str[25];
    char ts2_str[25];
    uint8_t ts1_hash;
    uint8_t ts2_hash;
    uint16_t con_netid; /* 12 bits */
    uint8_t con_siteid;
    uint8_t capsite;
    uint8_t restchannel;
    uint8_t cap_reserved;
    uint8_t vendor; /* bits 4..11: Motorola's 0x10 on Capacity Plus's 0xF, Hytera's 0x68 on XPT's 0x8 */
    uint8_t xpt_free;
    uint8_t xpt_pri;
    uint8_t xpt_hash;
} dmr_slco_data;

/* The Hold hop to channel @p freq (a Capacity Plus rest channel, an XPT free repeater), which becomes the machine's return
   only once the tuner takes it. */
static void
dmr_slco_tune_and_reset(dsd_opts* opts, dsd_state* state, long freq) {
    if (freq <= 0) {
        return;
    }
    uint64_t request_id = 0U;
    const long previous_cc = state->trunk_cc_freq;
    state->trunk_cc_freq = freq;
    const long receiver = dmr_sm_receiver_frequency(opts);
    dsd_trunk_tune_result tune_result = dmr_sm_tune_to_cc(opts, state, state->trunk_cc_freq, &request_id);
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        state->trunk_cc_freq = previous_cc;
        return;
    }
    state->trunk_cc_freq = freq;
    if (state->p25_cc_freq != freq) {
        state->p25_cc_freq = 0; // the alias every shared return prefers: the channel left
    }
    /* The rest channel may carry voice (a Capacity Plus rest channel is a repeater): the left calls' ALG, key ID and MI
       decrypt none of its frames. A hop still pending is judged once it lands, and one that fails leaves nothing
       (dmr_sm_note_tracked_carrier_tune()); the acquisition below keeps that judgement with its request. */
    dmr_sm_note_tracked_carrier_tune(dmr_sm_get_ctx(), state, tune_result, request_id, receiver, state->trunk_cc_freq);
    opts->trunk_is_tuned = 0;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    dmr_reset_blocks(opts, state);
    /* XPT has no dedicated control channel: its SLCO noted the site (dmr_slco()), which the acquisition keeps,
     * so the free channel becomes where the machine parks, and a failed or unanswered hop is retried there, never by
     * walking the map. */
    dmr_sm_begin_cc_acquisition(dmr_sm_get_ctx(), opts, state, state->trunk_cc_freq, request_id);
}

static void
dmr_slco_fill_sys_fields(const dsd_opts* opts, uint8_t slco_bits[], dmr_slco_data* data) {
    const dmr_tiii_code code = dmr_tiii_decode_syscode((uint16_t)convert_bits_into_output(&slco_bits[4], 14));
    data->net = code.net;
    data->site = code.site;
    data->site_bits = code.site_bits;
    data->model = code.model;
    DSD_SNPRINTF(data->model_str, sizeof(data->model_str), "%s", code.model_name);
    data->dmrla = dmr_tiii_dmrla(opts->dmr_dmrla_is_set, opts->dmr_dmrla_n);
}

static void
dmr_slco_fill_activity_strings(uint8_t slco_bits[], dmr_slco_data* data) {
    uint8_t ts1_act = (uint8_t)convert_bits_into_output(&slco_bits[4], 4);
    uint8_t ts2_act = (uint8_t)convert_bits_into_output(&slco_bits[8], 4);
    char ts1_fb[16];
    const char* ts1 = dmr_activity_type_label(ts1_act, ts1_fb, sizeof(ts1_fb));
    DSD_SNPRINTF(data->ts1_str, sizeof(data->ts1_str), "%s", ts1);

    char ts2_fb[16];
    const char* ts2 = dmr_activity_type_label(ts2_act, ts2_fb, sizeof(ts2_fb));
    DSD_SNPRINTF(data->ts2_str, sizeof(data->ts2_str), "%s", ts2);

    data->ts1_hash = (uint8_t)convert_bits_into_output(&slco_bits[12], 8);
    data->ts2_hash = (uint8_t)convert_bits_into_output(&slco_bits[20], 8);
}

static void
dmr_slco_decode(uint8_t slco_bits[], const dsd_opts* opts, dmr_slco_data* data) {
    DSD_MEMSET(data, 0, sizeof(*data));
    data->slco = (uint8_t)convert_bits_into_output(&slco_bits[0], 4);
    data->reg = slco_bits[18];
    data->csc = (uint16_t)convert_bits_into_output(&slco_bits[19], 9);
    /* The Connect Plus network is bits 4..15, as SDRTrunk and OP25 read it (issue #799 F1). */
    data->con_netid = (uint16_t)convert_bits_into_output(&slco_bits[4], 12);
    data->con_siteid = (uint8_t)convert_bits_into_output(&slco_bits[16], 8);
    data->capsite = (uint8_t)convert_bits_into_output(&slco_bits[22], 3);
    data->restchannel = (uint8_t)convert_bits_into_output(&slco_bits[16], 4);
    data->cap_reserved = (uint8_t)convert_bits_into_output(&slco_bits[20], 2);
    data->vendor = (uint8_t)convert_bits_into_output(&slco_bits[4], 8);
    data->xpt_free = (uint8_t)convert_bits_into_output(&slco_bits[12], 4);
    data->xpt_pri = (uint8_t)convert_bits_into_output(&slco_bits[16], 4);
    data->xpt_hash = (uint8_t)convert_bits_into_output(&slco_bits[20], 8);
    dmr_slco_fill_activity_strings(slco_bits, data);
    if (data->slco == 0x2 || data->slco == 0x3) {
        dmr_slco_fill_sys_fields(opts, slco_bits, data);
    }
}

/* The network and site as dsd-neo shows them (dmr_tiii_site.h: raw on a recognised Capacity Max network, else + 1), and
   the site parameters the terminal shows. Returns the network shown. */
static uint16_t
dmr_slco_print_tiii_site_parms(dsd_state* state, const dmr_slco_data* data, uint16_t syscode, char* site_label,
                               size_t site_label_size) {
    const int capmax = dsd_rxid_dmr_t3_is_capmax(state, data->model, data->net);
    const uint16_t net = dmr_tiii_display_net(data->net, capmax);
    dmr_tiii_site_label(site_label, site_label_size, data->site, data->site_bits, data->dmrla, capmax);
    DSD_SNPRINTF(state->dmr_site_parms, sizeof(state->dmr_site_parms), "TIII %s:%u-%s;%04X; ", data->model_str,
                 (unsigned)net, site_label, syscode);
    return net;
}

static void
dmr_slco_handle_c_sys_parms(const dsd_opts* opts, dsd_state* state, uint8_t slco_bits[], const dmr_slco_data* data) {
    uint16_t syscode = (uint16_t)convert_bits_into_output(&slco_bits[4], 14);
    /* Recognition first (dmr_ras_numbering_recognise()), so the line, the site parameters, the record and the search
       note below agree. */
    (void)dmr_ras_numbering_recognise(state, syscode);
    char site_label[16];
    const uint16_t net = dmr_slco_print_tiii_site_parms(state, data, syscode, site_label, sizeof(site_label));
    DSD_FPRINTF(stderr, " SLC_C_SYS_PARMS: %s; Net ID: %u; Site ID: %s; Reg Req: %d; CSC: %d;", data->model_str,
                (unsigned)net, site_label, data->reg, data->csc);
    DSD_FPRINTF(stderr, " SYS: %04X;", syscode);

    /* Reached only from dmr_slco(), whose short LC passed Hamming(17,12,3) and its CRC-8. C_SYS_PARMS is a control
       channel's: this carrier, where the receiver is tuned before the state machine hears of it. A checked code of
       another network than the last drops what the air taught, as a C_ALOHA's does. */
    dmr_t3_chan_note_checked_syscode(state, syscode);
    dmr_tiii_note_search_site(state, syscode, data->dmrla);
    if (dmr_sm_control_message_steers(opts, state)) { // a parked XPT site's scrambled short LC may read as this one
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_DMR, dsd_opts_tuned_freq_hz(opts));
        dmr_t3_cc_note_evidence(opts, state);
    }
    dmr_sm_note_cc_activity(opts, state, 0);
}

static void
dmr_slco_handle_p_sys_parms(dsd_state* state, uint8_t slco_bits[], const dmr_slco_data* data) {
    uint16_t syscode = (uint16_t)convert_bits_into_output(&slco_bits[4], 14);
    /* Recognition first, as for C_SYS_PARMS. */
    (void)dmr_ras_numbering_recognise(state, syscode);
    char site_label[16];
    const uint16_t net = dmr_slco_print_tiii_site_parms(state, data, syscode, site_label, sizeof(site_label));
    DSD_FPRINTF(stderr, " SLC_P_SYS_PARMS: %s; Net ID: %u; Site ID: %s; Comp CC: %d;", data->model_str, (unsigned)net,
                site_label, data->reg);
    DSD_FPRINTF(stderr, " SYS: %04X;", syscode);
    /* Checked as C_SYS_PARMS is (dmr_slco()): a payload channel of the network whose code it names. */
    dmr_t3_chan_note_checked_syscode(state, syscode);
    dmr_tiii_note_search_site(state, syscode, data->dmrla);
    /* Checked as C_SYS_PARMS is: a Tier III payload channel's. Unless it is a composite control channel (Comp_CC), the
       carrier is no TSCC, whatever an earlier C_ALOHA or C_SYS_PARMS here said: the site may have moved its TSCC away
       while the receiver stayed. */
    dmr_t3_note_tier3(state, 1);
    dmr_t3_cc_note_payload_channel(state, data->reg);
}

static int
dmr_slco_cap_plus_busy(const dsd_state* state) {
    return (state->dmrburstL == 16 || state->dmrburstL == 0 || state->dmrburstL == 1 || state->dmrburstL == 2)
           && (state->dmrburstR == 16 || state->dmrburstR == 0 || state->dmrburstR == 1 || state->dmrburstR == 2);
}

/* Whether no slot's active call is the hold's, judged as the talkgroup policy judges it: a private call by either
   party, a group call by its talkgroup. */
static int
dmr_slco_tg_hold_not_on_slot(const dsd_state* state) {
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
            continue;
        }
        const uint64_t target = call.policy_target_id != 0U ? call.policy_target_id : call.ota_target_id;
        if (dsd_tg_policy_hold_matches(state->tg_hold, call.kind == DSD_CALL_KIND_PRIVATE_VOICE, call.ota_source_id,
                                       target)) {
            return 0;
        }
    }
    return 1;
}

/* Every short LC reaches its handler only once Hamming(17,12,3) and its CRC-8 passed (dmr_slco()): what it names of the
   site is the carrier's received identity. The site field's width is disputed (bits 22..24 here, with 20..21 reserved;
   20..24 in SDRTrunk), so the site is noted only while bits 20..21 are clear, where both readings agree; the CSBK 0x3B
   names it otherwise (issue #799 F10, L1). */
static void
dmr_slco_note_cap_plus_site(dsd_state* state, const dmr_slco_data* data) {
    char text[32] = "";
    if (data->cap_reserved == 0U) {
        dmr_cap_plus_note_site(state, data->capsite, text,
                               sizeof(text)); // before the rest LSN: a new site drops the old
    }
    if (dmr_flco_cap_plus_rest_lsn(data->restchannel) > 0) {
        dsd_rxid_note_dmr_rest_lsn(state, data->restchannel);
    }
    dmr_note_vendor_system(state, (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, text);
}

static void
dmr_slco_note_con_plus_site(dsd_state* state, const dmr_slco_data* data) {
    char text[48];
    DSD_SNPRINTF(text, sizeof(text), "Con+ \xC2\xB7 Net %u \xC2\xB7 Site %u", (unsigned)data->con_netid,
                 (unsigned)data->con_siteid);
    dsd_rxid_note_dmr_site(state, (uint8_t)DSD_RXID_DMR_TRUNK_CONNECT_PLUS, 1, data->con_netid, data->con_siteid, 0U,
                           text);
    dmr_note_vendor_system(state, (uint8_t)DSD_RXID_DMR_TRUNK_CONNECT_PLUS, text);
}

/* The short LC opcode 0xF is "Manufacturer Selectable" (TS 102 361-4 Table B.2), and Capacity Max sends it too, on
   control and payload channels, with a 12-bit channel number in bits 4..15. Capacity Plus sends Motorola's 0x10 in
   bits 4..11 (the vendor byte SDRTrunk reads it by; every Capacity Plus capture shows it), so any other value there is
   printed and read as nothing. On a carrier whose current checked messages name Tier III (dsd_rxid_dmr_layout_trunk())
   it is printed and read as nothing else either, whatever bits 4..11 hold: a Capacity Max one may carry 0x10 there
   (channels 0x100..0x10F). Read as nothing, it names no Capacity Plus site, brand or rest channel, makes no
   control-channel activity and no hop. */
static void
dmr_slco_handle_cap_plus(dsd_opts* opts, dsd_state* state, const dmr_slco_data* data) {
    if (data->vendor != 0x10U) {
        DSD_FPRINTF(stderr, " SLCO 15 (bits 4..11 %02X, no Capacity Plus signature: not read)", data->vendor);
        return;
    }
    DSD_FPRINTF(stderr, " SLCO Capacity Plus Site: %d - Rest LSN: %d - RS: %02X", data->capsite, data->restchannel,
                data->cap_reserved);
    if (dsd_rxid_dmr_layout_trunk(state) == (uint8_t)DSD_RXID_DMR_TRUNK_TIER3) {
        DSD_FPRINTF(stderr, " (Tier III carrier: not read as Capacity Plus)");
        return;
    }
    dmr_slco_note_cap_plus_site(state, data);

    /* The rest field (bits 16..19) names a rest channel only within 1..16, as the voice LC and the 0x3E status read
       theirs: a field of 0 names none, and channel-map row 0 is no Capacity Plus channel. */
    const int rest_lsn = dmr_flco_cap_plus_rest_lsn(data->restchannel);
    if (rest_lsn < 0) {
        return;
    }
    const long rest = state->trunk_chan_map[rest_lsn];
    if (rest > 0) {
        dmr_sm_note_cc_activity(opts, state, rest);
    }

    /* Look for the held talkgroup on the announced rest channel: only one the map names (an unmapped one is no
       destination, and the old alias is no rest channel), and not again where the receiver already listens. */
    if (state->tg_hold != 0 && opts->trunk_enable == 1 && rest > 0 && dmr_sm_control_message_steers(opts, state)
        && dmr_slco_cap_plus_busy(state) && dmr_slco_tg_hold_not_on_slot(state)
        && (opts->trunk_is_tuned == 1 || !dmr_sm_receiver_on(opts, rest))) {
        dmr_slco_tune_and_reset(opts, state, rest);
    }
}

static void
dmr_slco_handle_xpt(dsd_opts* opts, dsd_state* state, const dmr_slco_data* data) {
    if (dmr_trunk_named_by_short_lc(data->slco, data->vendor) != (uint8_t)DSD_RXID_DMR_TRUNK_XPT) {
        DSD_FPRINTF(stderr, " SLCO 8 (bits 4..11 %02X, no Hytera XPT signature: not read)", data->vendor);
        return;
    }
    DSD_FPRINTF(stderr, " SLCO Hytera XPT - Free LCN %d - PRI LCN %d - PRI HASH: %02X", data->xpt_free, data->xpt_pri,
                data->xpt_hash);
    DSD_SNPRINTF(state->dmr_branding_sub, sizeof(state->dmr_branding_sub), "XPT ");
    dsd_rxid_note_dmr_xpt_free_lcn(state, data->xpt_free);
    dmr_note_vendor_system(state, (uint8_t)DSD_RXID_DMR_TRUNK_XPT, NULL);
    DSD_SNPRINTF(state->dmr_site_parms, sizeof(state->dmr_site_parms), "Free LCN - %d ", data->xpt_free);

    if (state->tg_hold != 0 && dmr_sm_xpt_message_steers(opts, state) && state->dmrburstL == 16
        && state->dmrburstR == 16 && dmr_slco_tg_hold_not_on_slot(state)) {
        // Only a free channel the map names is a destination, and not the one the receiver is on.
        const uint8_t xpt_lsn = dmr_xpt_lcn_to_lsn(data->xpt_free);
        const long freq = xpt_lsn != 0 ? state->trunk_chan_map[xpt_lsn] : 0;
        const long here =
            opts->trunk_is_tuned == 1 ? dmr_sm_receiver_frequency(opts) : dmr_sm_listening_frequency(opts);
        if (freq > 0 && freq != here) {
            dmr_slco_tune_and_reset(opts, state, freq);
        }
    }
}

static void
dmr_slco_handle_con_plus_control(dsd_opts* opts, dsd_state* state, const dmr_slco_data* data) {
    DSD_FPRINTF(stderr, " SLCO Connect Plus Control Channel - Net ID: %d Site ID: %d", data->con_netid,
                data->con_siteid);
    DSD_SNPRINTF(state->dmr_site_parms, sizeof(state->dmr_site_parms), "%d-%d ", data->con_netid, data->con_siteid);
    /* A Connect Plus control channel's own short LC: this carrier is the control channel of the site it names. */
    dmr_slco_note_con_plus_site(state, data);
    if (dmr_sm_control_message_steers(opts, state)) { // as C_SYS_PARMS
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_DMR, dsd_opts_tuned_freq_hz(opts));
    }

    dmr_sm_note_cc_activity(opts, state, 0);
    if ((dsd_decode_time() - state->last_vc_sync_time) > 2) {
        rotate_symbol_out_file(opts, state);
    }
}

/* Under -Z, a short LC's bytes on a line of their own, which the short LC's line end ends: a data burst's reader ends
   it, as it does the burst's line, and after a voice burst dmr_short_lc_line_close() does. */
static void
dmr_slco_print_completed_block(const dsd_opts* opts, uint8_t slco, const uint8_t slco_bytes[6]) {
    if (opts->payload == 1 && slco != 0) {
        DSD_FPRINTF(stderr, "\n SLCO Completed Block ");
        for (int i = 0; i < 5; i++) {
            DSD_FPRINTF(stderr, "[%02X]", slco_bytes[i]);
        }
    }
}

static void
dmr_slco(dsd_opts* opts, dsd_state* state, uint8_t slco_bits[], int voice_payload) {
    uint8_t slco_bytes[6];
    dmr_slco_data data;

    for (int i = 0; i < 5; i++) {
        slco_bytes[i] = (uint8_t)convert_bits_into_output(&slco_bits[((size_t)i * 8)], 8);
    }
    slco_bytes[5] = (uint8_t)convert_bits_into_output(&slco_bits[32], 4);

    dmr_slco_decode(slco_bits, opts, &data);

    /* The system it proves first, as a CSBK's (dmr_cspdu_dispatch()). A Tier III carrier's 0xF is none of Capacity Plus's
       (dmr_slco_handle_cap_plus()). */
    const uint8_t named = dmr_trunk_named_by_short_lc(data.slco, data.vendor);
    if (named != (uint8_t)DSD_RXID_DMR_TRUNK_CAPACITY_PLUS
        || dsd_rxid_dmr_layout_trunk(state) != (uint8_t)DSD_RXID_DMR_TRUNK_TIER3) {
        dmr_sm_note_site_system(opts, state, named);
    }

    dmr_short_lc_line_open(voice_payload);
    DSD_FPRINTF(stderr, "%s", KYEL);

    if (data.slco == 0x2) {
        dmr_slco_handle_c_sys_parms(opts, state, slco_bits, &data);
    } else if (data.slco == 0x3) {
        dmr_slco_handle_p_sys_parms(state, slco_bits, &data);
    } else if (data.slco == 0x0) {
        DSD_FPRINTF(stderr, " SLCO NULL ");
    } else if (data.slco == 0x1) {
        DSD_FPRINTF(stderr, " Activity Update");
        DSD_FPRINTF(stderr, " TS1: %s; Hash: %d;", data.ts1_str, data.ts1_hash);
        DSD_FPRINTF(stderr, " TS2: %s; Hash: %d;", data.ts2_str, data.ts2_hash);
    } else if (data.slco == 0x9) {
        DSD_FPRINTF(stderr, " SLCO Connect Plus Traffic Channel - Net ID: %d Site ID: %d", data.con_netid,
                    data.con_siteid);
        DSD_SNPRINTF(state->dmr_site_parms, sizeof(state->dmr_site_parms), "%d-%d ", data.con_netid, data.con_siteid);
        dmr_slco_note_con_plus_site(state, &data);
    } else if (data.slco == 0xA) {
        dmr_slco_handle_con_plus_control(opts, state, &data);
    } else if (data.slco == 0xF) {
        dmr_slco_handle_cap_plus(opts, state, &data);
    } else if (data.slco == 0x08) {
        dmr_slco_handle_xpt(opts, state, &data);
    } else {
        DSD_FPRINTF(stderr, " SLCO Unknown - %d ", data.slco);
    }

    dmr_slco_print_completed_block(opts, data.slco, slco_bytes);
    DSD_FPRINTF(stderr, "%s", KNRM);
    dmr_short_lc_line_close(voice_payload);
}
