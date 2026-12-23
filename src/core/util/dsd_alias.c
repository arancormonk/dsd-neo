// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*-------------------------------------------------------------------------------
 * dsd_alias.c
 * Talker Alias Handling for Various Protocols and Vendors
 *
 * LWVMOBILE
 * 2025-02 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/bit_packing.h>

#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/unicode.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

/**
 * Learn an over-the-air alias as the source's policy row of the reception's scope, and give a new scoped row its
 * group file line (<dsd-neo/core/alias_learn.h>).
 *
 * An imported row for the source wins, a repeat of the learned name changes nothing, and a renamed radio's alias
 * replaces the learned one of its scope (dsd_tg_policy_learn_exact()). Only a first-learned row is appended to the
 * group file: the file is append-only and its first row for an ID and scope is the one a reload keeps, so a rename
 * stays session-only. A row learned with no scope is appended as a plain row, as every learned row was before scopes.
 */
int
dsd_alias_learn_radio(const dsd_opts* opts, dsd_state* state, const dsd_alias_scope* scope, uint32_t rid,
                      const char* utf8_name, const char* metadata) {
    dsd_tg_policy_entry entry;
    char name[sizeof(entry.name)];
    if (!state || rid == 0 || !utf8_name) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    const size_t len = dsd_utf8_whole_prefix_len(utf8_name, strlen(utf8_name), sizeof name - 1U);
    DSD_MEMCPY(name, utf8_name, len);
    name[len] = '\0';
    if (dsd_tg_policy_make_exact_entry(rid, "D", name, DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS, &entry) != 0) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    if (scope && scope->valid && scope->kind > DSD_ALIAS_SCOPE_NONE && scope->kind <= DSD_ALIAS_SCOPE_LAST) {
        entry.scope = *scope;
    } else {
        (void)dsd_alias_scope_current(state, &entry.scope);
    }
    const dsd_tg_policy_learn_result learned = dsd_tg_policy_learn_exact(state, &entry);
    // The append refuses an incomplete list's file (dsd_tg_policy_incomplete()) and keeps the list's baseline in step.
    if (learned == DSD_TG_POLICY_LEARN_ADDED) {
        (void)dsd_tg_policy_append_group_file_row(opts, state, &entry, metadata);
    }
    return (int)learned;
}

static void
alias_append(char* dst, size_t dst_sz, const char* src) {
    if (!dst || !src || dst_sz == 0) {
        return;
    }
    size_t len = strlen(dst);
    if (len >= dst_sz) {
        return;
    }
    DSD_SNPRINTF(dst + len, dst_sz - len, "%s", src);
}

static uint8_t
alias_slot_index(uint8_t slot) {
    return (slot >= 2U) ? 1U : slot;
}

/* Whether @p call's talker is the radio a Motorola alias names by its fully qualified SUID. A call whose extended voice
 * user named the talker's home SUID matches only that whole SUID (a bare unit number from another home is another
 * radio); any other call matches by its working address. */
static int
alias_call_names_suid(const dsd_call_snapshot* call, uint32_t wacn, uint32_t sysid, uint32_t src) {
    if (call->source_home.valid != 0U) {
        return call->source_home.unit == src && call->source_home.wacn == wacn && call->source_home.sysid == sysid;
    }
    return call->ota_source_id == src;
}

static int
alias_current_call_snapshot(const dsd_state* state, uint8_t slot, uint32_t wacn, uint32_t sysid, uint32_t src,
                            uint32_t tg, dsd_call_snapshot* out) {
    if (!state || !out || src == 0) {
        return 0;
    }

    uint8_t slot_idx = alias_slot_index(slot);
    // A P25 alias names a P25 call's talker: another protocol's call the slot still holds is not one.
    if (dsd_call_state_get(state, slot_idx, out) <= 0 || !alias_call_names_suid(out, wacn, sysid, src)
        || !DSD_SYNC_IS_P25(out->protocol)) {
        return 0;
    }
    // Motorola P25 systems transmit the talker alias during hangtime, after the
    // transmission's end (the hangtime closes it; the site's MAC_END_PTT, where it
    // sends one, comes after the hangtime) has already ended the epoch. The retained
    // ended epoch still names that talker, and the exact source-id match above keeps
    // a late alias from landing on a different call.
    if (out->phase != DSD_CALL_PHASE_ACTIVE && out->phase != DSD_CALL_PHASE_ENDED) {
        return 0;
    }
    if (tg != 0 && out->ota_target_id != 0U && out->ota_target_id != tg && out->policy_target_id != tg) {
        return 0;
    }
    return 1;
}

static p25_apx_alias_rx_state_t*
apx_alias_state_for(dsd_state* state, uint8_t slot) {
    if (!state) {
        return NULL;
    }
    return &state->p25_apx_alias_rx[alias_slot_index(slot)];
}

static void
apx_alias_state_reset(dsd_state* state, uint8_t slot) {
    p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);
    if (!rx) {
        return;
    }
    DSD_MEMSET(rx, 0, sizeof(*rx));
}

// Store geometry of the two phases. Phase 1 keeps the 72-bit LCW header and 44 bits per block after it; Phase 2
// repacks its MAC header into 136 bits, the last 64 of them the record's first bits, and keeps 100 bits per block.
// Either way the record (FQ-SUID, alias octets, CRC) starts at bit 72 of the store.
enum {
    APX_ALIAS_RECORD_START = 72,
    APX_ALIAS_P1_HEADER_BITS = 72,
    APX_ALIAS_P1_BLOCK_BITS = 44,
    APX_ALIAS_P2_HEADER_BITS = 136,
    APX_ALIAS_P2_BLOCK_BITS = 100,
};

static size_t
apx_alias_header_bits(uint8_t phase) {
    return phase == 2U ? (size_t)APX_ALIAS_P2_HEADER_BITS : (size_t)APX_ALIAS_P1_HEADER_BITS;
}

static size_t
apx_alias_block_bits(uint8_t phase) {
    return phase == 2U ? (size_t)APX_ALIAS_P2_BLOCK_BITS : (size_t)APX_ALIAS_P1_BLOCK_BITS;
}

// The call epoch an alias message on this slot belongs to: the slot's current call, or the ended one it retains
// (Motorola sends the alias in hangtime, after the call's end). 0 when the slot has neither.
static uint64_t
apx_alias_slot_epoch(const dsd_state* state, uint8_t slot) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, alias_slot_index(slot), &call) <= 0) {
        return 0U;
    }
    return (call.phase == DSD_CALL_PHASE_ACTIVE || call.phase == DSD_CALL_PHASE_ENDED) ? call.epoch : 0U;
}

static int
apx_alias_bound_here(const p25_apx_alias_rx_state_t* rx, uint64_t epoch, uint64_t generation) {
    return rx->epoch == epoch && rx->tune_generation == generation;
}

/**
 * @brief Take an alias header into the slot's assembly.
 *
 * A header identical in every received bit to the one in progress, in the same call epoch and on the same carrier,
 * is a repeat (Motorola sends the header again during the record) and keeps the blocks stored so far. Any other
 * header -- different content, another epoch, another tuning generation -- restarts the assembly.
 */
static void
apx_alias_header_received(dsd_state* state, uint8_t slot, uint8_t phase, const uint8_t* header, size_t header_len,
                          const uint8_t* store_header, uint8_t sequence, uint8_t block_count) {
    p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);
    if (!rx || header_len > sizeof(rx->header)) {
        return;
    }
    const uint64_t epoch = apx_alias_slot_epoch(state, slot);
    const uint64_t generation = dsd_trunk_tuning_generation();
    if (rx->valid && rx->phase == phase && rx->header_len == header_len && apx_alias_bound_here(rx, epoch, generation)
        && memcmp(rx->header, header, header_len) == 0) {
        DSD_FPRINTF(stderr, " Repeat;");
        return;
    }
    DSD_MEMSET(rx, 0, sizeof(*rx));
    rx->valid = block_count != 0U;
    rx->phase = phase;
    rx->sequence = sequence;
    rx->block_count = block_count;
    rx->header_len = (uint16_t)header_len;
    rx->epoch = epoch;
    rx->tune_generation = generation;
    DSD_MEMCPY(rx->header, header, header_len);
    DSD_MEMCPY(rx->bits, store_header, apx_alias_header_bits(phase));
}

typedef enum {
    APX_ALIAS_BLOCK_REJECTED = -1,
    APX_ALIAS_BLOCK_STORED = 0,
    APX_ALIAS_BLOCK_COMPLETE = 1,
} apx_alias_block_verdict;

/**
 * @brief Store one alias block by its number, bounded.
 *
 * The block number is checked against the header's block count, but that count is itself an unvalidated 8-bit field
 * taken off the air: a header claiming more blocks than the store holds would walk the copy past its end, so such a
 * block abandons the assembly instead. A block whose sequence differs from the header's, whose number the header does
 * not cover, or that arrives in another call epoch or on another carrier than the header abandons it too.
 */
static apx_alias_block_verdict
apx_alias_block_received(dsd_state* state, uint8_t slot, uint8_t sequence, uint8_t block_num, const uint8_t* data) {
    p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);
    if (!rx) {
        return APX_ALIAS_BLOCK_REJECTED;
    }
    if (!apx_alias_bound_here(rx, apx_alias_slot_epoch(state, slot), dsd_trunk_tuning_generation())) {
        DSD_FPRINTF(stderr, " Alias Header From Another Call;");
        apx_alias_state_reset(state, slot);
        return APX_ALIAS_BLOCK_REJECTED;
    }
    if (sequence != rx->sequence || block_num == 0U || block_num > rx->block_count) {
        DSD_FPRINTF(stderr, " Alias Sequence/Block Mismatch");
        apx_alias_state_reset(state, slot);
        return APX_ALIAS_BLOCK_REJECTED;
    }
    const size_t len = apx_alias_block_bits(rx->phase);
    const size_t offset = apx_alias_header_bits(rx->phase) + ((size_t)(block_num - 1U) * len);
    if (offset > sizeof(rx->bits) || len > sizeof(rx->bits) - offset) {
        DSD_FPRINTF(stderr, " Alias Block Overflow");
        apx_alias_state_reset(state, slot);
        return APX_ALIAS_BLOCK_REJECTED;
    }
    DSD_MEMCPY(rx->bits + offset, data, len);
    rx->blocks_seen[block_num / 8U] = (uint8_t)(rx->blocks_seen[block_num / 8U] | (1U << (block_num % 8U)));
    for (unsigned int bn = 1U; bn <= rx->block_count; bn++) {
        if ((rx->blocks_seen[bn / 8U] & (1U << (bn % 8U))) == 0U) {
            return APX_ALIAS_BLOCK_STORED;
        }
    }
    return APX_ALIAS_BLOCK_COMPLETE;
}

static int16_t apx_alias_record_bits(const uint8_t* store, size_t extent_end);

// Blocks 1..N are all stored: decode the record and start over. Motorola repeats the whole alias, so the next header
// opens a fresh assembly.
static void
apx_alias_complete(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);
    if (!rx) {
        return;
    }
    size_t extent_end = apx_alias_header_bits(rx->phase) + ((size_t)rx->block_count * apx_alias_block_bits(rx->phase));
    if (extent_end > sizeof(rx->bits)) {
        extent_end = sizeof(rx->bits);
    }
    apx_embedded_alias_decode(opts, state, slot, apx_alias_record_bits(rx->bits, extent_end), rx->bits);
    apx_alias_state_reset(state, slot);
}

static void
apx_alias_print_missing_header(uint8_t bn, uint8_t sn, const uint8_t* lc_bits, uint8_t first_nibble,
                               uint8_t end_nibble) {
    DSD_FPRINTF(stderr, " Missing Header");
    DSD_FPRINTF(stderr, " BN: %d/??;", bn);
    DSD_FPRINTF(stderr, " SN: %X;", sn);
    DSD_FPRINTF(stderr, " Partial: ");
    for (uint8_t i = first_nibble; i < end_nibble; i++) {
        DSD_FPRINTF(stderr, "%0X", (uint8_t)convert_bits_into_output(&lc_bits[0 + (i * 4)], 4));
    }
}

//Motorola P25 OTA Alias Decoding ripped/demystified from Ilya Smirnov's SDRTrunk Voodoo Code
static uint8_t moto_alias_lut[256] = {
    0xD2, 0xF6, 0xD4, 0x2B, 0x63, 0x49, 0x94, 0x5E, 0xA7, 0x5C, 0x70, 0x69, 0xF7, 0x08, 0xB1, 0x7D, 0x38, 0xCF, 0xCC,
    0xD8, 0x51, 0x8F, 0xD5, 0x93, 0x6A, 0xF3, 0xEF, 0x7E, 0xFB, 0x64, 0xF4, 0x35, 0x27, 0x07, 0x31, 0x14, 0x87, 0x98,
    0x76, 0x34, 0xCA, 0x92, 0x33, 0x1B, 0x4F, 0x8C, 0x09, 0x40, 0x32, 0x36, 0x77, 0x12, 0xD3, 0xC3, 0x01, 0xAB, 0x72,
    0x81, 0x95, 0xC9, 0xC0, 0xE9, 0x65, 0x52, 0x24, 0x30, 0x1C, 0xDB, 0x88, 0xE8, 0x97, 0x9D, 0x58, 0x26, 0x04, 0x39,
    0xAC, 0x2A, 0x9E, 0xAA, 0x25, 0xD7, 0xCE, 0xEB, 0x96, 0xF5, 0x0E, 0x8D, 0xDC, 0xA9, 0x2F, 0xDD, 0x1F, 0xEA, 0x91,
    0xB7, 0xD6, 0x89, 0x8B, 0xD1, 0xB0, 0x99, 0x13, 0x7A, 0xE7, 0x9A, 0xB5, 0x86, 0xFF, 0x46, 0x85, 0xB2, 0x73, 0xDA,
    0xBF, 0xD0, 0x71, 0xCB, 0x4D, 0x80, 0x15, 0x67, 0x16, 0x1A, 0x20, 0x8E, 0x45, 0x3E, 0xF2, 0x2E, 0x66, 0x90, 0x74,
    0x8A, 0x6F, 0x78, 0xBB, 0x53, 0x03, 0x11, 0x68, 0xCD, 0x44, 0x17, 0x28, 0x5F, 0x1E, 0x84, 0x75, 0x79, 0x6E, 0x9B,
    0x2C, 0xBE, 0x62, 0x2D, 0xF1, 0x7C, 0xB8, 0x83, 0xD9, 0x4E, 0x6D, 0x02, 0x61, 0x3D, 0xA8, 0x06, 0xB9, 0xF8, 0x9C,
    0x37, 0x3A, 0x23, 0xC1, 0x50, 0xED, 0x9F, 0xAF, 0x3B, 0xBD, 0x82, 0xBA, 0xA0, 0xDF, 0xC2, 0x47, 0x22, 0xF0, 0xEE,
    0xA1, 0xFE, 0xA2, 0x10, 0x5B, 0x48, 0x57, 0xA3, 0x05, 0x60, 0x7B, 0x0D, 0xF9, 0x6C, 0xB3, 0x56, 0x4C, 0xBC, 0x29,
    0xA4, 0x0F, 0xEC, 0xB6, 0xA5, 0xA6, 0x3C, 0x7F, 0x6B, 0xB4, 0x21, 0xAD, 0xAE, 0xC4, 0xC8, 0xC5, 0x5D, 0xDE, 0xE0,
    0x1D, 0x19, 0x4B, 0xC6, 0x0C, 0x3F, 0x5A, 0xC7, 0xE1, 0x59, 0x55, 0x54, 0x4A, 0x43, 0x42, 0xE2, 0xE3, 0xFA, 0x00,
    0xE4, 0xE5, 0x18, 0x41, 0x0B, 0x0A, 0xE6, 0xFC, 0xFD};

void
apx_embedded_alias_header_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {

    UNUSED(opts);
    uint8_t ta_len = (uint8_t)convert_bits_into_output(&lc_bits[32], 8); //len in blocks of associated talker alias
    uint8_t sn = (uint8_t)convert_bits_into_output(&lc_bits[56], 4);
    DSD_FPRINTF(stderr, " SN: %X;", sn);
    DSD_FPRINTF(stderr, " BN: 0/%d;", ta_len);

    //the whole header is the stored header: it carries no record bits
    apx_alias_header_received(state, slot, 1U, lc_bits, APX_ALIAS_P1_HEADER_BITS, lc_bits, sn, ta_len);
}

void
apx_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {

    uint8_t bn = (uint8_t)convert_bits_into_output(&lc_bits[16], 8); //current block number
    uint8_t sn = (uint8_t)convert_bits_into_output(&lc_bits[24], 4); //is a static value on all block sequences
    const p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);

    if (!rx || !rx->valid || rx->phase != 1U) {
        apx_alias_print_missing_header(bn, sn, lc_bits, 7, 18);
        apx_alias_state_reset(state, slot);
        return;
    }

    const uint8_t ta_len = rx->block_count;
    const apx_alias_block_verdict verdict = apx_alias_block_received(state, slot, sn, bn, lc_bits + 28);
    if (verdict == APX_ALIAS_BLOCK_REJECTED) {
        return;
    }
    DSD_FPRINTF(stderr, " SN: %X;", sn);
    DSD_FPRINTF(stderr, " BN: %d/%d;", bn, ta_len);
    if (verdict == APX_ALIAS_BLOCK_COMPLETE) {
        apx_alias_complete(opts, state, slot);
    }
}

void
apx_embedded_alias_header_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {

    UNUSED(opts);
    uint8_t ta_len = (uint8_t)convert_bits_into_output(&lc_bits[40], 8);
    uint8_t sn = (uint8_t)convert_bits_into_output(&lc_bits[64], 4);
    uint8_t bn = (uint8_t)convert_bits_into_output(&lc_bits[56], 8);
    DSD_FPRINTF(stderr, " SN: %X;",
                sn); //NOTE: vPDU header is also a partial block, and has a block num and SN value in it
    DSD_FPRINTF(stderr, " BN: %d/%d;", bn, ta_len);

    //bit array to rearrange input lc_bits from phase 2 input to match the phase 1 header and block handling
    uint8_t bits[APX_ALIAS_P2_HEADER_BITS];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMCPY(bits, lc_bits, ((size_t)2) * 8 * sizeof(uint8_t));            //header 0x9190
    DSD_MEMCPY(bits + 16, lc_bits + 24, ((size_t)4) * 8 * sizeof(uint8_t));  //BN, SN, etc
    DSD_MEMCPY(bits + 56, lc_bits + 56, ((size_t)10) * 8 * sizeof(uint8_t)); //adding 8 bits of extra padding here

    //this header block has 128 bits of relevant data (through the fqsuid); the received bits are the repeat key
    apx_alias_header_received(state, slot, 2U, lc_bits, APX_ALIAS_P2_HEADER_BITS, bits, sn, ta_len);
}

void
apx_embedded_alias_blocks_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {

    uint8_t bn = (uint8_t)convert_bits_into_output(&lc_bits[24], 8); //current block number
    uint8_t sn = (uint8_t)convert_bits_into_output(&lc_bits[32], 4); //is a static value on all block sequences
    const p25_apx_alias_rx_state_t* rx = apx_alias_state_for(state, slot);

    if (!rx || !rx->valid || rx->phase != 2U) {
        apx_alias_print_missing_header(bn, sn, lc_bits, 9, 32); //double check and adjust
        apx_alias_state_reset(state, slot);
        return;
    }

    const uint8_t ta_len = rx->block_count;
    //relevant bits of this block start at bit 36
    const apx_alias_block_verdict verdict = apx_alias_block_received(state, slot, sn, bn, lc_bits + 36);
    if (verdict == APX_ALIAS_BLOCK_REJECTED) {
        return;
    }
    DSD_FPRINTF(stderr, " SN: %X;", sn);
    DSD_FPRINTF(stderr, " BN: %d/%d;", bn, ta_len);
    if (verdict == APX_ALIAS_BLOCK_COMPLETE) {
        apx_alias_complete(opts, state, slot);
    }
}

/** @brief Scratch capacity for one Motorola APX embedded alias record, in octets. */
#define APX_ALIAS_MAX_OCTETS 200

/**
 * @brief The record's length in bits, FQ-SUID through CRC, measured over the received extent.
 *
 * The record is whole 16-bit words after the 56-bit FQ-SUID, the last of them its CRC, padded with zero words to the
 * end of the last block. Scrambled alias octets can be zero, and so can the CRC, so neither the first zero word nor the
 * last non-zero one is the end: the candidates run from the last non-zero word to the received extent, and the first
 * length whose CRC checks wins. With none, the length through the last non-zero word is returned and the decoder
 * reports its CRC error there.
 */
static int16_t
apx_alias_record_bits(const uint8_t* store, size_t extent_end) {
    const size_t first_word = APX_ALIAS_RECORD_START + 56U;
    if (extent_end < first_word + 16U) {
        return 56; //no room for the CRC: the decoder reports the length
    }
    const size_t max_words = (extent_end - first_word) / 16U;
    size_t min_words = 1U;
    for (size_t w = 0; w < max_words; w++) {
        if ((uint16_t)convert_bits_into_output(&store[first_word + (w * 16U)], 16) != 0U) {
            min_words = w + 1U;
        }
    }
    // Two octets per word, less the CRC word: the decoder takes no more alias octets than its scratch holds.
    for (size_t words = min_words; words <= max_words && (2U * words) - 2U <= APX_ALIAS_MAX_OCTETS; words++) {
        const size_t num_bits = 56U + (16U * words);
        const uint16_t crc_ext =
            (uint16_t)convert_bits_into_output(&store[APX_ALIAS_RECORD_START + num_bits - 16U], 16);
        if (crc_ext == dsd_crc_ccitt16_bits(&store[APX_ALIAS_RECORD_START], num_bits - 16U)) {
            return (int16_t)num_bits;
        }
    }
    return (int16_t)(56U + (16U * min_words));
}

void
apx_embedded_alias_unscramble(const uint8_t* encoded, size_t encoded_size, uint16_t num_bytes, uint8_t* decoded,
                              size_t decoded_size) {
    if (encoded == NULL || decoded == NULL) {
        return;
    }

    uint16_t accumulator = num_bytes;

    // The count is uint16_t and both spans are size_t. Fold them into one size_t bound rather than
    // comparing a narrow counter against a wider limit in the loop condition, which is only safe
    // here by way of the num_bytes term (CodeQL cpp/comparison-with-wider-type).
    size_t limit = num_bytes;
    if (limit > encoded_size) {
        limit = encoded_size;
    }
    if (limit > decoded_size) {
        limit = decoded_size;
    }

    //Ilya's Voodoo Code
    for (size_t i = 0; i < limit; i++) {
        // Multiplication step 1
        uint16_t accum_mult = accumulator * 293 + 0x72E9;

        // Lookup table step
        uint8_t lut = moto_alias_lut[encoded[i]];
        uint8_t mult1 = lut - (accum_mult >> 8);

        // Incrementing step
        uint8_t mult2 = 1;
        uint8_t shortstop = accum_mult | 0x1;
        uint8_t increment = shortstop << 1;

        //clang warning -- warning: result of comparison of constant -1 with expression of type 'uint8_t' (aka 'unsigned char') is always true [-Wtautological-constant-out-of-range-compare]
        while (shortstop != 1) //this one tests out okay, so may use it instead
        {
            shortstop += increment;
            mult2 += 2;
        }

        // Multiplication step 2
        decoded[i] = mult1 * mult2;

        // Update the accumulator
        accumulator += encoded[i] + 1;
    }
}

// The alias octets descramble to whatever the air carried, so controls are shown as a space the
// way the DMR alias and UDT printers do: an unfiltered C0 byte would put an ESC sequence from
// off-air data straight onto the operator's terminal.
static void
apx_embedded_alias_print_scalar(uint32_t scalar) {
    if (!dsd_unicode_scalar_is_control(scalar)) {
        dsd_unicode_fput_scalar(scalar, stderr);
    } else {
        DSD_FPRINTF(stderr, " ");
    }
}

// The alias octets are UTF-16BE. Pairs are combined and unpaired halves shown as U+FFFD before
// anything reaches stderr, so the C runtime never sees a code unit it cannot encode (issue #358).
static void
apx_embedded_alias_print_utf16(const uint8_t* decoded, uint16_t num_bytes) {
    dsd_utf16_decoder decoder;
    uint32_t scalars[DSD_UTF16_MAX_SCALARS_PER_UNIT];
    dsd_utf16_decoder_reset(&decoder);
    for (int i = 0; i < num_bytes / 2; i++) {
        uint16_t unit = (uint16_t)(((decoded[(i * 2) + 0]) << 8) | ((decoded[(i * 2) + 1]) << 0));
        size_t n = dsd_utf16_decoder_push(&decoder, unit, scalars, DSD_UTF16_MAX_SCALARS_PER_UNIT);
        for (size_t k = 0; k < n; k++) {
            apx_embedded_alias_print_scalar(scalars[k]);
        }
    }
    if (dsd_utf16_decoder_finish(&decoder, scalars, 1U) > 0U) {
        apx_embedded_alias_print_scalar(scalars[0]);
    }
}

void
apx_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t num_bits, uint8_t* input) {

    UNUSED(opts);
    UNUSED(state);
    UNUSED(slot);

    // num_bits is measured off the air, and every span below is derived from it, so validate it
    // before deriving any of them. The record is a 56-bit fully qualified SUID, the alias octets,
    // then a 16-bit CRC: below 72 bits the CRC would read before input[72] and its (size_t) length
    // would underflow.
    //subtract 2 CRC and 7 FQSUID
    const int alias_octets = (num_bits / 8) - 9;
    if (input == NULL || num_bits < 72 || alias_octets < 0) {
        DSD_FPRINTF(stderr, " Alias Length Error;");
        return;
    }

    // A record longer than the scratch buffers used to run past them. Clamping is not a safe
    // truncation here: the octet count seeds the descrambler, so a clamped count decodes every
    // octet wrong rather than yielding a correct prefix. Report the length instead of printing text
    // that is known to be garbage. Rejecting here also caps the CRC span below at 72 + 1679 bits.
    if (alias_octets > APX_ALIAS_MAX_OCTETS) {
        DSD_FPRINTF(stderr, " Alias Length Error (%d octets);", alias_octets);
        return;
    }
    const uint16_t num_bytes = (uint16_t)alias_octets;

    //debug, dump completed data set

    //extract CRC
    uint16_t crc_ext = (uint16_t)convert_bits_into_output(&input[(72 + num_bits - 16)], 16);

    //compute CRC
    uint16_t crc_cmp = dsd_crc_ccitt16_bits(&input[72], (size_t)(num_bits - 16));

    //print comparison
    if (crc_ext != crc_cmp) {
        DSD_FPRINTF(stderr, " Alias CRC Error;");
    }

    //start decoding the alias
    if (crc_ext == crc_cmp) {

        //extract fully qualified SUID
        uint32_t wacn = (uint32_t)convert_bits_into_output(&input[72], 20);
        uint32_t sys = (uint32_t)convert_bits_into_output(&input[92], 12);
        uint32_t rid = (uint32_t)convert_bits_into_output(&input[104], 24);

        //print fully qualified SUID
        DSD_FPRINTF(stderr, "\n FQ-SUID: %05X.%03X.%06X (%d);", wacn, sys, rid, rid);

        //WIP: Working, needs more samples to verify various num_bits values
        uint16_t ptr = 128; //starting point of encoded alias
        uint8_t encoded[APX_ALIAS_MAX_OCTETS];
        DSD_MEMSET(encoded, 0, sizeof(encoded));
        uint8_t decoded[APX_ALIAS_MAX_OCTETS];
        DSD_MEMSET(decoded, 0, sizeof(decoded));

        for (uint16_t i = 0; i < num_bytes; i++) {
            encoded[i] = (uint8_t)convert_bits_into_output(&input[ptr], 8);
            ptr += 8;
        }

        apx_embedded_alias_unscramble(encoded, sizeof(encoded), num_bytes, decoded, sizeof(decoded));

        DSD_FPRINTF(stderr, " Alias: ");
        apx_embedded_alias_print_utf16(decoded, num_bytes);

        // Fewer than two octets is no UTF-16 unit at all; dumping it would persist an empty alias
        // into the talkgroup policy table and the user's group file.
        if (num_bytes >= 2) {
            apx_embedded_alias_dump(opts, state, slot, num_bytes, input, decoded);
        }
    }
}

// One decoded scalar into the stored name, whole or not at all, so the name stays valid UTF-8 when it fills. A
// control (C0, C1, NUL) becomes a space so off-air bytes put no escape sequence on a terminal or in a log, and a comma
// a dot so the group file's CSV columns hold.
static void
apx_alias_name_append_scalar(char* name, size_t name_size, size_t* len, uint32_t scalar) {
    if (scalar == 0x2CU) {
        scalar = 0x2EU;
    } else if (dsd_unicode_scalar_is_control(scalar)) {
        scalar = 0x20U;
    }
    char utf8[DSD_UTF8_MAX_BYTES + 1];
    const size_t n = dsd_utf8_encode_scalar(scalar, utf8, sizeof utf8);
    if (n == 0U || *len + n >= name_size) {
        *len = name_size; //full: later, shorter scalars must not land after a dropped one
        return;
    }
    DSD_MEMCPY(name + *len, utf8, n);
    *len += n;
    name[*len] = '\0';
}

// The alias text the event row, the learned policy row and the group file store: the decoded UTF-16BE units as UTF-8,
// surrogate pairs combined and unpaired halves as U+FFFD (the same decode the operator's terminal line gets).
static void
apx_alias_name_from_utf16(const uint8_t* decoded, uint16_t num_bytes, char* name, size_t name_size) {
    dsd_utf16_decoder decoder;
    uint32_t scalars[DSD_UTF16_MAX_SCALARS_PER_UNIT];
    size_t len = 0;
    name[0] = '\0';
    dsd_utf16_decoder_reset(&decoder);
    for (int i = 0; i < num_bytes / 2; i++) {
        uint16_t unit = (uint16_t)(((decoded[(i * 2) + 0]) << 8) | ((decoded[(i * 2) + 1]) << 0));
        size_t n = dsd_utf16_decoder_push(&decoder, unit, scalars, DSD_UTF16_MAX_SCALARS_PER_UNIT);
        for (size_t k = 0; k < n && len < name_size; k++) {
            apx_alias_name_append_scalar(name, name_size, &len, scalars[k]);
        }
    }
    if (dsd_utf16_decoder_finish(&decoder, scalars, 1U) > 0U && len < name_size) {
        apx_alias_name_append_scalar(name, name_size, &len, scalars[0]);
    }
}

void
apx_embedded_alias_dump(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint16_t num_bytes, const uint8_t* input,
                        const uint8_t* decoded) {

    // Sized to the policy row's name (dsd_tg_policy_entry::name), which the alias is learned into.
    char str[50];
    DSD_MEMSET(str, 0, sizeof(str));
    char fqs[50];
    DSD_MEMSET(fqs, 0, sizeof(fqs));

    apx_alias_name_from_utf16(decoded, num_bytes, str, sizeof str);

    //fully qualified SUID
    uint32_t wacn = (uint32_t)convert_bits_into_output(&input[72], 20);
    uint32_t sys = (uint32_t)convert_bits_into_output(&input[92], 12);
    uint32_t rid = (uint32_t)convert_bits_into_output(&input[104], 24);

    DSD_SNPRINTF(fqs, sizeof fqs, " FQ-SUID: %05X:%03X.%06X (%d);", wacn, sys, rid, rid);
    uint8_t slot_idx = alias_slot_index(slot);
    dsd_call_snapshot call;
    int current_call_match = alias_current_call_snapshot(state, slot, wacn, sys, rid, 0, &call);
    if (current_call_match) {
        /* Learned only for a talker whose checked local working address is the alias's unit ID
           (dsd_call_state_source_learnable()). A roaming radio matched by its home SUID, or a source that is no checked
           local radio, is shown on its call only. */
        if (call.ota_source_id == rid && dsd_call_state_source_learnable(state, &call)) {
            char metadata[128];
            DSD_SNPRINTF(metadata, sizeof(metadata), "FQS:%05X.%03X.%06X(%d),Moto", wacn, sys, rid, rid);
            (void)dsd_alias_learn_radio(opts, state, NULL, rid, str, metadata);
        }
        char alias[500];
        DSD_SNPRINTF(alias, sizeof(alias), "%s; %s", str, fqs);
        (void)dsd_event_enrich_alias_ex(opts, state, slot_idx, DSD_SYNC_P25P1_POS, call.epoch, alias);
    } else if (rid != 0) {
        DSD_FPRINTF(stderr, " Alias Deferred: current call source mismatch;");
    }
}

//end Motorola P25 OTA Alias Decoding

static uint8_t l3h_alias_sanitize_char(uint8_t value);
static int l3h_embedded_alias_decode_internal(const dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len,
                                              const uint8_t* input, int save_policy, uint64_t required_epoch);
static int l3h_alias_resolve_call(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out);
static int l3h_alias_attach_target(const dsd_state* state, uint8_t slot, uint64_t required_epoch,
                                   dsd_call_snapshot* out);

static p25_l3h_alias_phase1_state_t*
l3h_alias_phase1_state_for(dsd_state* state, uint8_t slot) {
    if (!state) {
        return NULL;
    }
    return &state->p25_l3h_alias_phase1[alias_slot_index(slot)];
}

static void
l3h_alias_phase1_reset(dsd_state* state, uint8_t slot) {
    p25_l3h_alias_phase1_state_t* rx = l3h_alias_phase1_state_for(state, slot);
    if (!rx) {
        return;
    }
    DSD_MEMSET(rx, 0, sizeof(*rx));
}

static void
l3h_alias_phase1_clear_fragments(dsd_state* state, uint8_t slot) {
    p25_l3h_alias_phase1_state_t* rx = l3h_alias_phase1_state_for(state, slot);
    if (!rx) {
        return;
    }
    rx->mask = 0;
    rx->src = 0;
    rx->tg = 0;
    rx->epoch = 0;
    DSD_MEMSET(rx->fragment, 0, sizeof(rx->fragment));
}

static void
l3h_alias_phase1_set_key(p25_l3h_alias_phase1_state_t* rx, uint32_t src, uint32_t tg, uint64_t epoch) {
    if (!rx) {
        return;
    }
    rx->src = src;
    rx->tg = tg;
    rx->epoch = epoch;
}

static int
l3h_alias_phase1_key_matches(const p25_l3h_alias_phase1_state_t* rx, uint32_t src, uint32_t tg) {
    if (!rx || rx->src == 0 || src == 0 || rx->src != src) {
        return 0;
    }
    if (rx->tg != 0 && tg != 0 && rx->tg != tg) {
        return 0;
    }
    return 1;
}

static void
l3h_alias_phase1_refresh_key(p25_l3h_alias_phase1_state_t* rx, uint32_t tg) {
    if (!rx) {
        return;
    }
    if (rx->tg == 0 && tg != 0) {
        rx->tg = tg;
    }
}

static void
l3h_alias_fragment_to_string(const uint8_t* fragment, char* out, size_t out_sz) {
    if (!fragment || !out || out_sz == 0) {
        return;
    }

    size_t pos = 0;
    for (size_t i = 0; i < 7U && pos + 1U < out_sz; i++) {
        uint8_t c = l3h_alias_sanitize_char(fragment[i]);
        if (c == 0U) {
            break;
        }
        out[pos++] = (char)c;
    }
    while (pos > 0U && out[pos - 1U] == ' ') {
        pos--;
    }
    out[pos] = '\0';
}

static void
l3h_alias_append_fragment(char* alias, size_t alias_sz, const char* fragment) {
    if (!alias || alias_sz == 0 || !fragment || fragment[0] == '\0') {
        return;
    }
    alias_append(alias, alias_sz, fragment);
}

static int
l3h_alias_is_repeated_pair_fragment(const char* fragment, const char* previous_pair_fragment) {
    if (!fragment || !previous_pair_fragment || fragment[0] == '\0') {
        return 0;
    }
    return strcmp(fragment, previous_pair_fragment) == 0;
}

static int
l3h_alias_phase1_build_alias(const p25_l3h_alias_phase1_state_t* rx, char* alias, size_t alias_sz) {
    if (!rx || !alias || alias_sz == 0) {
        return 0;
    }

    char fragments[4][16];
    DSD_MEMSET(fragments, 0, sizeof(fragments));
    for (uint8_t block = 0; block < 4U; block++) {
        if ((rx->mask & (uint8_t)(1U << block)) == 0U) {
            continue;
        }
        l3h_alias_fragment_to_string(rx->fragment[block], fragments[block], sizeof(fragments[block]));
    }

    for (uint8_t block = 0; block < 4U; block++) {
        int repeated_pair_fragment =
            block >= 2U && l3h_alias_is_repeated_pair_fragment(fragments[block], fragments[block - 2U]);
        if ((rx->mask & (uint8_t)(1U << block)) == 0U || repeated_pair_fragment) {
            continue;
        }
        l3h_alias_append_fragment(alias, alias_sz, fragments[block]);
    }

    return alias[0] != '\0';
}

static size_t
l3h_alias_phase1_make_input(const char* alias, uint8_t* input, size_t input_sz) {
    if (!input || input_sz == 0) {
        return 0;
    }
    DSD_MEMSET(input, 0, input_sz);
    if (!alias || input_sz <= 4U) {
        return 0;
    }

    size_t alias_len = strlen(alias);
    if (alias_len > (input_sz - 4U)) {
        alias_len = input_sz - 4U;
    }
    DSD_MEMCPY(input + 4, alias, alias_len);
    return alias_len;
}

static int
l3h_alias_phase1_should_emit(const p25_l3h_alias_phase1_state_t* rx, const char* alias, int is_complete,
                             int* alias_changed) {
    int changed = rx && alias && strcmp(alias, rx->last_alias) != 0;
    int already_saved = rx && alias && strcmp(alias, rx->last_saved_alias) == 0;
    if (alias_changed) {
        *alias_changed = changed;
    }
    return changed || (is_complete && !already_saved);
}

static void
l3h_alias_phase1_maybe_decode(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    p25_l3h_alias_phase1_state_t* rx = l3h_alias_phase1_state_for(state, slot);
    if (!rx) {
        return;
    }
    if ((rx->mask & 0x03U) != 0x03U) {
        return;
    }

    char alias[40];
    DSD_MEMSET(alias, 0, sizeof(alias));
    if (!l3h_alias_phase1_build_alias(rx, alias, sizeof(alias))) {
        return;
    }
    int is_complete = ((rx->mask & 0x0FU) == 0x0FU);

    uint8_t input[44];
    size_t alias_len = l3h_alias_phase1_make_input(alias, input, sizeof(input));

    dsd_call_snapshot call;
    if (!l3h_alias_attach_target(state, slot, rx->epoch, &call)) {
        (void)l3h_embedded_alias_decode_internal(opts, state, slot, (int16_t)(4U + alias_len - 1U), input,
                                                 /*save_policy*/ is_complete, rx->epoch);
        l3h_alias_phase1_clear_fragments(state, slot);
        return;
    }

    int alias_changed = 0;
    if (!l3h_alias_phase1_should_emit(rx, alias, is_complete, &alias_changed)) {
        return;
    }
    if (alias_changed) {
        DSD_SNPRINTF(rx->last_alias, sizeof(rx->last_alias), "%s", alias);
    }
    int saved = l3h_embedded_alias_decode_internal(opts, state, slot, (int16_t)(4U + alias_len - 1U), input,
                                                   /*save_policy*/ is_complete, rx->epoch);
    if (saved) {
        DSD_SNPRINTF(rx->last_saved_alias, sizeof(rx->last_saved_alias), "%s", alias);
    }
}

void
l3h_embedded_alias_blocks_phase1(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {

    uint8_t op = (uint8_t)convert_bits_into_output(&lc_bits[0], 8);
    if (op < 0x32U || op > 0x35U) {
        return;
    }
    uint8_t ptr = op - 0x32;
    uint8_t bytes[7];
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    for (uint8_t i = 0; i < 7; i++) {
        bytes[i] = (uint8_t)convert_bits_into_output(&lc_bits[16 + (i * 8)], 8);
    }

    uint8_t slot_idx = alias_slot_index(slot);
    p25_l3h_alias_phase1_state_t* rx = l3h_alias_phase1_state_for(state, slot);
    if (!rx) {
        return;
    }
    dsd_call_snapshot key_call;
    uint32_t tsrc = 0;
    uint32_t ttg = 0;
    int have_call = l3h_alias_resolve_call(state, slot, &key_call);
    if (have_call) {
        tsrc = (uint32_t)key_call.ota_source_id;
        uint64_t target = key_call.policy_target_id != 0U ? key_call.policy_target_id : key_call.ota_target_id;
        if (target <= UINT32_MAX) {
            ttg = (uint32_t)target;
        }
    }
    if (ptr == 0U) {
        l3h_alias_phase1_reset(state, slot);
        rx = l3h_alias_phase1_state_for(state, slot);
        // The epoch is only recorded while the keyed call is ACTIVE: it is the proof that
        // this fragment set started inside that transmission, which is what later allows
        // the assembled alias to attach after the same epoch has ended (hangtime straddle).
        // A fragment set keyed against an already-ended epoch carries no such proof -- it
        // may belong to a talker whose grant has not been observed yet -- so it can only
        // attach once a matching ACTIVE call exists.
        uint64_t key_epoch = have_call && key_call.phase == DSD_CALL_PHASE_ACTIVE ? key_call.epoch : 0U;
        l3h_alias_phase1_set_key(rx, tsrc, ttg, key_epoch);
    } else if ((rx->mask & 0x01U) == 0U) {
        return;
    } else if (!l3h_alias_phase1_key_matches(rx, tsrc, ttg)) {
        l3h_alias_phase1_clear_fragments(state, slot);
        DSD_MEMSET(state->dmr_pdu_sf[slot_idx], 0, sizeof(state->dmr_pdu_sf[slot_idx]));
        return;
    } else {
        l3h_alias_phase1_refresh_key(rx, ttg);
    }
    //use +4 offset to match the MAC vPDU since that was already worked out long ago
    DSD_MEMCPY(state->dmr_pdu_sf[slot_idx] + 4 + ((size_t)ptr * 7), bytes, sizeof(bytes));
    DSD_MEMCPY(rx->fragment[ptr], bytes, sizeof(bytes));
    rx->mask = (uint8_t)(rx->mask | (uint8_t)(1U << ptr));

    l3h_alias_phase1_maybe_decode(opts, state, slot);
    if (ptr == 3U) {
        l3h_alias_phase1_clear_fragments(state, slot);
    }
}

// The slot's current or retained ended call, when it has a usable source id. This is
// identity resolution only -- whether an alias may actually attach to the returned call
// is decided by l3h_alias_attach_target().
static int
l3h_alias_resolve_call(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    uint8_t slot_idx = alias_slot_index(slot);
    if (dsd_call_state_get(state, slot_idx, out) <= 0) {
        return 0;
    }
    if ((out->phase != DSD_CALL_PHASE_ACTIVE && out->phase != DSD_CALL_PHASE_ENDED)
        || !DSD_SYNC_IS_P25(out->protocol)) {
        return 0;
    }
    /* A talker: a working address, or a roaming radio's home identity (shown, never learned). */
    return (out->ota_source_id != 0U && out->ota_source_id <= UINT32_MAX) || out->source_home.valid != 0U;
}

// The Harris alias payload names no source, so the talker has to be inferred from the
// slot's call state -- and that inference is only safe against a call that provably
// overlaps the alias. An ACTIVE call qualifies on its own. The retained ended epoch
// qualifies only when the caller proves the alias belongs to it (required_epoch, the
// epoch that was ACTIVE when phase-1 fragment assembly started). A self-contained alias
// that arrives when no call is active must defer instead: it may describe a talker whose
// grant has not been observed yet, and attaching it to the previous call overwrites that
// call's history row with the next talker's alias.
static int
l3h_alias_attach_target(const dsd_state* state, uint8_t slot, uint64_t required_epoch, dsd_call_snapshot* out) {
    if (!l3h_alias_resolve_call(state, slot, out)) {
        return 0;
    }
    if (out->phase == DSD_CALL_PHASE_ACTIVE) {
        return 1;
    }
    return required_epoch != 0U && out->epoch == required_epoch;
}

static void
l3h_alias_print_char(uint8_t value) {
    if ((value > 0x19) && (value < 0x7F)) {
        DSD_FPRINTF(stderr, "%c", (char)value);
    } else {
        DSD_FPRINTF(stderr, " ");
    }
}

static uint8_t
l3h_alias_sanitize_char(uint8_t value) {
    if (value == 0x2C) {
        return 0x2E;
    }
    if ((value > 0x19) && (value < 0x7F)) {
        return value;
    }
    return value == 0 ? 0 : 0x20;
}

static void
l3h_alias_append_policy_row(const dsd_opts* opts, dsd_state* state, uint32_t tsrc, uint32_t ttg, const char* alias) {
    char metadata[160];
    DSD_SNPRINTF(metadata, sizeof(metadata), "TG:%d,SYS:%03llX,RFSS:%lld,SITE:%lld,Harris", ttg, state->p2_sysid,
                 state->p2_rfssid, state->p2_siteid);
    (void)dsd_alias_learn_radio(opts, state, NULL, tsrc, alias, metadata);
}

static int
l3h_embedded_alias_decode_internal(const dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len,
                                   const uint8_t* input, int save_policy, uint64_t required_epoch) {

    //storage info for storing to groupName, if not available
    char str[40];
    DSD_MEMSET(str, 0, sizeof(str));
    char ttemp[40];
    DSD_MEMSET(ttemp, 0, sizeof(ttemp));
    dsd_call_snapshot call;
    int attach = l3h_alias_attach_target(state, slot, required_epoch, &call);
    uint32_t tsrc = 0;
    uint32_t ttg = 0;
    if (attach) {
        tsrc = (uint32_t)call.ota_source_id;
        uint64_t target = call.policy_target_id != 0U ? call.policy_target_id : call.ota_target_id;
        if (target <= UINT32_MAX) {
            ttg = (uint32_t)target;
        }
    }

    int8_t ptr = 0;
    char home_src[24];
    if (attach && tsrc == 0U && dsd_call_state_format_home_source(&call, home_src, sizeof home_src)) {
        DSD_FPRINTF(stderr, " TG: %d; SRC: %s; Talker Alias: ", ttg, home_src);
    } else if (attach) {
        DSD_FPRINTF(stderr, " TG: %d; SRC: %d; Talker Alias: ", ttg, tsrc);
    } else {
        DSD_FPRINTF(stderr, " TG: UNK; SRC: UNK; Talker Alias: ");
    }
    for (int16_t i = 4; i <= len && ptr < (int8_t)(sizeof(ttemp) - 1U); i++) {
        l3h_alias_print_char(input[i]);
        ttemp[ptr] = (char)l3h_alias_sanitize_char(input[i]);
        ptr++;
    }

    //assign completed talker to a more useful string instead
    DSD_SNPRINTF(str, ptr + 1, "%s", ttemp);

    uint8_t slot_idx = alias_slot_index(slot);
    if (attach) {
        /* Learned only for a checked local working address (dsd_call_state_source_learnable()): a roaming radio named
           by its home identity, or a source that is no checked local radio, is shown, never learned. */
        if (save_policy && dsd_call_state_source_learnable(state, &call)) {
            // The Duke Energy system may relay two src values, may be a good idea to pick one and stick with it
            l3h_alias_append_policy_row(opts, state, tsrc, ttg, str);
        }
        (void)dsd_event_enrich_alias_ex(opts, state, slot_idx, DSD_SYNC_P25P1_POS, call.epoch, str);
    } else {
        DSD_FPRINTF(stderr, " Alias Deferred: no attributable call for this slot;");
    }

    DSD_MEMSET(state->dmr_pdu_sf[slot_idx], 0, sizeof(state->dmr_pdu_sf[slot_idx]));
    return attach && save_policy;
}

void
l3h_embedded_alias_decode(const dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, const uint8_t* input) {
    // A phase-2 Harris alias is a single self-contained MAC message with no fragment
    // key to anchor it to an epoch, so it may only attach to an ACTIVE call
    // (required_epoch 0). Harris repeats the alias throughout the transmission, so
    // dropping the copies sent during hangtime loses nothing.
    (void)l3h_embedded_alias_decode_internal(opts, state, slot, len, input, /*save_policy*/ 1, /*required_epoch*/ 0U);
}

void
tait_iso7_embedded_alias_decode(const dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len,
                                const uint8_t* input) {

    uint8_t alias[24];
    DSD_MEMSET(alias, 0, sizeof(alias));
    for (int16_t i = 0; i < len; i++) {
        alias[i] = (uint8_t)convert_bits_into_output(&input[16 + (i * 7)], 7);
        DSD_FPRINTF(stderr, "%c", alias[i]);
        if (alias[i] == 0x2C) { //change a comma to a dot
            alias[i] = 0x2E;
        } else if (alias[i] < 0x20) { //change any garble / control chars to a space
            alias[i] = 0x20;
        }
    }

    dsd_call_snapshot call;
    uint8_t slot_idx = alias_slot_index(slot);
    // The Tait alias names no radio: its talker is the open P25 call's, never another protocol's call.
    uint32_t rid = dsd_call_state_get(state, slot_idx, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
                           && DSD_SYNC_IS_P25(call.protocol) && call.ota_source_id <= UINT32_MAX
                       ? (uint32_t)call.ota_source_id
                       : 0U;
    uint16_t nac = state->nac;

    if (rid != 0U) {
        char metadata[64];
        DSD_SNPRINTF(metadata, sizeof(metadata), "%03X,Tait", nac);
        /* Learned only for a checked local working address (dsd_call_state_source_learnable()); shown either way. */
        if (dsd_call_state_source_learnable(state, &call)) {
            (void)dsd_alias_learn_radio(opts, state, NULL, rid, (const char*)alias, metadata);
        }
        (void)dsd_event_enrich_alias_ex(opts, state, slot_idx, DSD_SYNC_P25P1_POS, call.epoch, (const char*)alias);
    }
}

// Talker Alias Data Format names (ETSI TS 102 361-2 clause 7.2.18, Table 7.25).
static const char*
dmr_talker_alias_format_name(uint8_t format) {
    static const char* const k_names[4] = {"ISO 7-bit", "ISO 8-bit", "UTF-8", "UTF-16BE"};
    return k_names[format & 3U];
}

// ---- DMR talker alias learning (dmr_talker_alias_assembly) ----

// The slot's ACTIVE DMR call and the tuning generation: the binding a piece of the alias arriving now belongs to. A
// slot keeps another protocol's call whose end never decoded; a DMR alias is never its talker's.
static dmr_talker_alias_assembly
dmr_talker_alias_binding_now(const dsd_state* state, uint8_t slot) {
    dmr_talker_alias_assembly now;
    DSD_MEMSET(&now, 0, sizeof now);
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
        && DSD_SYNC_IS_DMR(call.protocol) && call.ota_source_id <= UINT32_MAX) {
        now.source = (uint32_t)call.ota_source_id;
        now.epoch = call.epoch;
    }
    now.tune_generation = dsd_trunk_tuning_generation();
    return now;
}

static int
dmr_talker_alias_same_binding(const dmr_talker_alias_assembly* a, const dmr_talker_alias_assembly* b) {
    return a->source == b->source && a->epoch == b->epoch && a->tune_generation == b->tune_generation;
}

// Pack @p count (at most 56) bit entries of @p bits into @p out (7 bytes, MSB first, the rest zero).
static void
dmr_talker_alias_pack(const uint8_t* bits, size_t count, uint8_t out[7]) {
    DSD_MEMSET(out, 0, 7U);
    for (size_t i = 0; i < count && i < 56U; i++) {
        out[i / 8U] = (uint8_t)(out[i / 8U] | ((bits[i] & 1U) << (7U - (i % 8U))));
    }
}

// Where piece @p piece (0 the header, 1-3 the blocks) of a @p char_size-bit alias lives in dmr_pdu_sf, and its bits.
static size_t
dmr_talker_alias_piece_at(uint8_t char_size, uint8_t piece, size_t* bits) {
    const size_t header = char_size == 7U ? 49U : 48U;
    *bits = piece == 0U ? header : 56U;
    return piece == 0U ? 0U : header + ((size_t)(piece - 1U) * 56U);
}

// 1 when every piece in @p pieces still holds, in dmr_pdu_sf, the bits it was stored with.
static int
dmr_talker_alias_pieces_intact(const dsd_state* state, uint8_t slot, uint8_t pieces) {
    const dmr_talker_alias_assembly* const a = &state->dmr_alias_assembly[slot];
    const uint8_t char_size = state->dmr_alias_char_size[slot];
    for (uint8_t piece = 0; piece < 4U; piece++) {
        if ((pieces & (1U << piece)) == 0U) {
            continue;
        }
        size_t count = 0;
        const size_t at = dmr_talker_alias_piece_at(char_size, piece, &count);
        uint8_t now[7];
        dmr_talker_alias_pack(state->dmr_pdu_sf[slot] + at, count, now);
        if (memcmp(now, a->piece[piece], sizeof now) != 0) {
            return 0;
        }
    }
    return 1;
}

// A checked header about to be stored: the same header again keeps what arrived with it, anything else starts over.
// The header's text bits are compared before they are overwritten.
static void
dmr_talker_alias_note_header(dsd_state* state, uint8_t slot, uint8_t format, uint8_t block_len, const uint8_t* text,
                             size_t text_bits) {
    dmr_talker_alias_assembly* const a = &state->dmr_alias_assembly[slot];
    const dmr_talker_alias_assembly now = dmr_talker_alias_binding_now(state, slot);
    const int same = (a->mask & 1U) != 0U && state->dmr_alias_char_size[slot] != 0U
                     && state->dmr_alias_format[slot] == format && state->dmr_alias_block_len[slot] == block_len
                     && dmr_talker_alias_same_binding(a, &now) && memcmp(state->dmr_pdu_sf[slot], text, text_bits) == 0;
    if (!same) {
        *a = now;
    }
    a->mask = (uint8_t)(a->mask | 1U);
    dmr_talker_alias_pack(text, text_bits, a->piece[0]);
}

// A checked block @p block (1-3) about to be stored at bit @p ptr: it joins the assembly only under the header's
// binding and only when it does not contradict the block already held.
static void
dmr_talker_alias_note_block(dsd_state* state, uint8_t slot, uint8_t block, uint16_t ptr, const uint8_t* bits) {
    dmr_talker_alias_assembly* const a = &state->dmr_alias_assembly[slot];
    if ((a->mask & 1U) == 0U) {
        return;
    }
    const dmr_talker_alias_assembly now = dmr_talker_alias_binding_now(state, slot);
    const uint8_t bit = (uint8_t)(1U << block);
    if (!dmr_talker_alias_same_binding(a, &now)
        || ((a->mask & bit) != 0U && memcmp(state->dmr_pdu_sf[slot] + ptr, bits, 56U) != 0)) {
        DSD_MEMSET(a, 0, sizeof *a);
        return;
    }
    a->mask = (uint8_t)(a->mask | bit);
    dmr_talker_alias_pack(bits, 56U, a->piece[block]);
}

// The most code units an alias of @p char_size bits can have: the header and three blocks hold 31 7-bit characters,
// 27 octets or 13 UTF-16 units (TS 102 361-2 clause 5.4.3 and the Table 7.26 note).
static uint8_t
dmr_talker_alias_max_units(uint8_t char_size) {
    if (char_size == 7U) {
        return 31U;
    }
    return char_size == 8U ? 27U : 13U;
}

// 1 when a padding unit (all zeros or all ones, never a space, which names contain) follows the text inside the
// @p max_chars units received: the text ended there.
static int
dmr_talker_alias_padding_seen(const uint8_t* bits, uint8_t char_size, uint16_t end, uint16_t max_chars) {
    const uint32_t all_ones = (1U << char_size) - 1U;
    for (uint16_t i = end; i < max_chars; i++) {
        const uint32_t unit = (uint32_t)convert_bits_into_output((uint8_t*)&bits[(size_t)i * char_size], char_size);
        if (unit == 0U || unit == all_ones) {
            return 1;
        }
    }
    return 0;
}

// Whether the text, its last character before unit @p end of the @p max_chars units the pieces up to @p block_num
// hold, visibly ended there: all three blocks arrived, the text exactly fills them and the Data Length @p block_len
// agrees, or padding follows it.
static int
dmr_talker_alias_text_ended(const uint8_t* bits, uint8_t char_size, uint8_t block_len, uint8_t block_num, uint16_t end,
                            uint16_t max_chars) {
    if (block_num == 3U || (end == max_chars && end == block_len)) {
        return 1;
    }
    return dmr_talker_alias_padding_seen(bits, char_size, end, max_chars);
}

// Learn the alias @p alias_string, decoded over the @p max_chars units the header and blocks up to @p block_num hold,
// once per assembly. The text must have visibly ended inside what arrived: padding follows its last character, the
// header and all three blocks are there (nothing more can come), or the text exactly fills what arrived and the
// header's Data Length says exactly that many units (a spec-compliant alias that fills its last PDU, such as a
// six-character callsign in the header alone). The Data Length alone is not trusted to say where the text ends
// (radios understate it: a learned name would be cut and the group file would keep it); a space never counts as an
// end, since names contain spaces. Every piece from the header to @p block_num must have arrived under the assembly's
// binding (dmr_talker_alias_note_header() / _note_block()) and still hold, in dmr_pdu_sf, the bits it arrived with (a
// buffer another decoder cleared or reused ends the assembly). An empty alias and one with a U+FFFD are not learned.
static void
dmr_talker_alias_maybe_learn(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t block_num, uint16_t end,
                             uint16_t max_chars, const char* alias_string) {
    dmr_talker_alias_assembly* const a = &state->dmr_alias_assembly[slot];
    const uint8_t char_size = state->dmr_alias_char_size[slot];
    const uint8_t block_len = state->dmr_alias_block_len[slot];
    const uint8_t pieces = (uint8_t)((1U << (block_num + 1U)) - 1U);
    if (a->learned || a->source == 0U || char_size == 0U || block_num > 3U || (a->mask & pieces) != pieces
        || block_len == 0U || block_len > dmr_talker_alias_max_units(char_size)) {
        return;
    }
    // Another decoder cleared or reused the buffer since a piece arrived: what it holds now is not what was sent.
    if (!dmr_talker_alias_pieces_intact(state, slot, pieces)) {
        DSD_MEMSET(a, 0, sizeof *a);
        return;
    }
    if (!dmr_talker_alias_text_ended(state->dmr_pdu_sf[slot], char_size, block_len, block_num, end, max_chars)
        || strstr(alias_string, "\xEF\xBF\xBD") != NULL) {
        return;
    }
    // Room for the longest alias decoded whole (27 ISO 8-bit octets of 2 UTF-8 bytes each); the learn cuts it to a row
    // at a character boundary.
    char name[128];
    DSD_SNPRINTF(name, sizeof name, "%s", alias_string);
    size_t len = strlen(name);
    while (len > 0U && name[len - 1U] == ' ') {
        name[--len] = '\0';
    }
    if (len == 0U) {
        return;
    }
    a->learned = 1U;
    (void)dsd_alias_learn_radio(opts, state, NULL, a->source, name, "DMR TA");
}

void
dmr_talker_alias_lc_header(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    uint8_t format = (uint8_t)convert_bits_into_output(&lc_bits[16], 2);
    uint8_t block_len = (uint8_t)convert_bits_into_output(&lc_bits[18], 5);
    uint8_t char_size = 0;

    // The code unit of each format (Table 7.25): a 7-bit character, an octet (ISO 8 bit and UTF-8 alike) or a
    // UTF-16 unit. Format 2 (UTF-8) differs from format 1 only in how the octets are decoded.
    if (format == 0) {
        char_size = 7;
    } else if (format == 1 || format == 2) {
        char_size = 8;
    } else {
        char_size = 16;
    }

    if (char_size == 7) {
        dmr_talker_alias_note_header(state, slot, format, block_len, lc_bits + 23, 49U);
    } else {
        dmr_talker_alias_note_header(state, slot, format, block_len, lc_bits + 24, 48U);
    }
    state->dmr_alias_format[slot] = format;
    // Talker Alias Data Length (Table 7.26): the length of the whole alias in code units of the format, so a UTF-8
    // alias counts octets, not characters.
    state->dmr_alias_block_len[slot] = block_len;
    state->dmr_alias_char_size[slot] = char_size;

    //load into dmr_pdu_sf as bit wise values for this since iso7 has 49 bits in this header, otherwise, load with 48?
    if (char_size == 7) {
        DSD_MEMCPY(state->dmr_pdu_sf[slot], lc_bits + 23, 49 * sizeof(uint8_t));
    } else if (char_size == 8 || char_size == 16) {
        DSD_MEMCPY(state->dmr_pdu_sf[slot], lc_bits + 24, 48 * sizeof(uint8_t));
    }

    // Radios are known to send a Data Length that disagrees with the text, so the decode does not cut the alias at it;
    // it only tells a character cut short by the blocks still to come from one that is malformed.
    DSD_FPRINTF(stderr, " Slot %d - Talker Alias Header; Format: %s; Length: %d code units;", slot + 1,
                dmr_talker_alias_format_name(format), block_len);

    //Decode the header's alias portion
    DSD_FPRINTF(stderr, "\n");
    uint16_t max_chars = 0;
    if (char_size == 7) {
        max_chars = 49 / 7;
    } else if (char_size == 8) {
        max_chars = 48 / 8;
    } else if (char_size == 16) {
        max_chars = 48 / 16;
    }
    dmr_talker_alias_lc_decode(opts, state, slot, 0, char_size, max_chars);
}

// The talker alias's span of dmr_pdu_sf, in bit entries: a 7-bit header carries 49 bits and each of the three
// blocks 56 (the 8- and 16-bit layouts start a bit earlier and end inside it). The rest of the buffer belongs to
// the data assembler.
enum { DMR_TALKER_ALIAS_SF_BITS = 49 + (3 * 56) };

void
dmr_talker_alias_lc_invalidate(dsd_state* state, uint8_t slot) {
    if (state == NULL || slot > 1U) {
        return;
    }
    state->dmr_alias_format[slot] = 0;
    state->dmr_alias_block_len[slot] = 0;
    state->dmr_alias_char_size[slot] = 0;
    DSD_MEMSET(&state->dmr_alias_assembly[slot], 0, sizeof(state->dmr_alias_assembly[slot]));
    DSD_MEMSET(state->dmr_pdu_sf[slot], 0, DMR_TALKER_ALIAS_SF_BITS);
}

void
dmr_talker_alias_lc_blocks(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t block_num,
                           const uint8_t* lc_bits) {
    uint8_t char_size = state->dmr_alias_char_size[slot];
    uint16_t ptr = 0;

    //Note: The Joann sample only carries block 5, and no header on block 4
    //another radio on that ham setup also has a broken alias similar, but
    //the other talkers have the 04 and the sample has a good decode otherwise
    /*
    22:54:51 Sync: +DMR   slot1  [SLOT2] | Color Code=01 | VC6 
    Slot 1 - Talker Alias Block Num: 1; Valid Block; Talker Alias:       Joann  
    DMR PDU Payload [05][00][4A][6F][61][6E][6E][00][FF]
  */

    //set the pointer to the current index of the dmr_pdu_sf
    if (char_size == 7) {
        ptr = 49 + (block_num * 56);
    } else if (char_size == 8 || char_size == 16) {
        ptr = 48 + (block_num * 56);
    }

    if (char_size == 0) { //unset, no header received
        DSD_FPRINTF(stderr, " Slot %d - Talker Alias Block %d; Invalid Header;", slot + 1, block_num + 1);
    }

    else if (block_num > 3) { //invalid block (data error)
        DSD_FPRINTF(stderr, " Slot %d - Talker Alias Block %d; Invalid Block;", slot + 1, block_num + 1);
    }

    else //valid header present, continue
    {
        uint16_t max_chars = 0;
        dmr_talker_alias_note_block(state, slot, (uint8_t)(block_num + 1U), ptr, lc_bits + 16);
        if (char_size == 7) {
            DSD_MEMCPY(state->dmr_pdu_sf[slot] + ptr, lc_bits + 16, 56 * sizeof(uint8_t));
            ptr += 56;
            max_chars = ptr / 7;
        } else if (char_size == 8) {
            DSD_MEMCPY(state->dmr_pdu_sf[slot] + ptr, lc_bits + 16, 56 * sizeof(uint8_t));
            ptr += 56;
            max_chars = ptr / 8;
        } else if (char_size == 16) {
            DSD_MEMCPY(state->dmr_pdu_sf[slot] + ptr, lc_bits + 16, 56 * sizeof(uint8_t));
            ptr += 56;
            max_chars = ptr / 16;
        }

        // Shown, written into the history row and learned only as one alias: the header and every block up to this
        // one arrived in this assembly and still hold what arrived. Else the buffer mixes pieces of different times
        // (a cleared or reused dmr_pdu_sf, a missed block); nothing new is shown and the last whole alias stays.
        const uint8_t pieces = (uint8_t)((1U << (block_num + 2U)) - 1U);
        if ((state->dmr_alias_assembly[slot].mask & pieces) != pieces
            || !dmr_talker_alias_pieces_intact(state, slot, pieces)) {
            DSD_FPRINTF(stderr, " Slot %d - Talker Alias Block %d; Talker Alias: (incomplete);", slot + 1,
                        block_num + 1);
            return;
        }
        dmr_talker_alias_lc_decode(opts, state, slot, block_num + 1, char_size, max_chars);
    }
}

static uint16_t
dmr_talker_alias_effective_len(const uint8_t* bits, uint8_t char_size, uint16_t max_chars) {
    uint16_t last = 0;
    for (uint16_t i = 0; i < max_chars; i++) {
        if (char_size == 7) {
            uint8_t character = (uint8_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 7)], 7);
            if (character >= 0x21 && character <= 0x7E) {
                last = i + 1;
            }
        } else if (char_size == 8) {
            uint8_t character = (uint8_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 8)], 8);
            if (character >= 0x21 && character != 0x7F && character != 0xFF) {
                last = i + 1;
            }
        } else if (char_size == 16) {
            uint16_t character = (uint16_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 16)], 16);
            if (character >= 0x21 && character != 0x7F && character != 0xFFFF) {
                last = i + 1;
            }
        }
    }
    return last;
}

static void
dmr_talker_alias_append_text(char* alias_string, size_t alias_size, const char* text) {
    if (alias_string == NULL || text == NULL || alias_size == 0) {
        return;
    }

    size_t alias_len = strnlen(alias_string, alias_size);
    if (alias_len >= alias_size) {
        return;
    }

    // Whole pieces only, so the stored UTF-8 is never cut inside a character. The callers' buffer holds the longest
    // alias (31 code units, none longer than 4 bytes once encoded) many times over.
    size_t rem = alias_size - alias_len - 1U;
    size_t text_len = strlen(text);
    if (text_len > 0U && text_len <= rem) {
        dsd_strncat_s(alias_string, alias_size, text, text_len);
    }
}

static void
dmr_talker_alias_append_char(char* alias_string, size_t alias_size, char character) {
    char ch[2];
    ch[0] = character;
    ch[1] = 0;
    dmr_talker_alias_append_text(alias_string, alias_size, ch);
}

static void
dmr_talker_alias_print_scalar(uint32_t scalar) {
    if (!dsd_unicode_scalar_is_control(scalar) && scalar != 0xFFFFU) {
        dsd_unicode_fput_scalar(scalar, stderr);
    } else {
        DSD_FPRINTF(stderr, " ");
    }
}

static void
dmr_talker_alias_collect_scalar(uint32_t scalar, char* alias_string, size_t alias_size) {
    if (scalar == 0U) {
        dmr_talker_alias_append_text(alias_string, alias_size, " ");
    } else if (!dsd_unicode_scalar_is_control(scalar) && scalar != 0xFFFFU) {
        // Every character is kept, encoded as UTF-8 (a raw 0x80..0xFE byte would be invalid UTF-8), since the ncurses
        // UI and the event log both render the stored alias as UTF-8.
        char utf8[DSD_UTF8_MAX_BYTES + 1];
        if (dsd_utf8_encode_scalar(scalar, utf8, sizeof utf8) > 0U) {
            dmr_talker_alias_append_text(alias_string, alias_size, utf8);
        }
    } else {
        dmr_talker_alias_append_text(alias_string, alias_size, "*");
    }
}

static void
dmr_talker_alias_decode_iso7(const uint8_t* bits, uint16_t end, char* alias_string, size_t alias_size) {
    for (uint16_t i = 0; i < end; i++) {
        uint8_t character = (uint8_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 7)], 7);
        if (character >= 0x20 && character <= 0x7E) {
            DSD_FPRINTF(stderr, "%c", character);
            dmr_talker_alias_append_char(alias_string, alias_size, (char)character);
        } else {
            DSD_FPRINTF(stderr, " ");
            dmr_talker_alias_append_text(alias_string, alias_size, " ");
        }
    }
}

// ISO-8859-1 octets are Unicode scalar values already, so they go out through the same UTF-8
// encoder the UTF-16 format uses: 0x80..0xFE written as a raw byte is invalid UTF-8 both on stderr
// and in the stored alias, which the ncurses UI and the event log both render as UTF-8.
static void
dmr_talker_alias_decode_iso8(const uint8_t* bits, uint16_t end, char* alias_string, size_t alias_size) {
    for (uint16_t i = 0; i < end; i++) {
        uint8_t character = (uint8_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 8)], 8);
        if (character >= 0x20 && character != 0x7F && character != 0xFF) {
            dmr_talker_alias_print_scalar(character);
            dmr_talker_alias_collect_scalar(character, alias_string, alias_size);
        } else {
            DSD_FPRINTF(stderr, " ");
            dmr_talker_alias_append_text(alias_string, alias_size, " ");
        }
    }
}

static void
dmr_talker_alias_emit_scalar(uint32_t scalar, char* alias_string, size_t alias_size) {
    if (scalar < 0x20U || scalar == 0x7FU) {
        DSD_FPRINTF(stderr, " ");
        dmr_talker_alias_append_text(alias_string, alias_size, " ");
        return;
    }
    dmr_talker_alias_print_scalar(scalar);
    dmr_talker_alias_collect_scalar(scalar, alias_string, alias_size);
}

// The most octets an 8-bit talker alias spans: the header's 6 and three blocks of 7 (TS 102 361-2 clause 5.4.3).
enum { DMR_TALKER_ALIAS_MAX_OCTETS = 6 + (3 * 7) };

typedef enum {
    DMR_TALKER_ALIAS_UTF8_SCALAR = 0, // a whole character
    DMR_TALKER_ALIAS_UTF8_MALFORMED,  // an ill-formed piece: one U+FFFD
    DMR_TALKER_ALIAS_UTF8_CUT,        // a well-formed start that runs into the end of the text
} dmr_talker_alias_utf8_result;

// Reads the character at octets[i] (RFC 3629 via dsd_utf8_lead(): shortest form, no surrogates, nothing above
// U+10FFFF). *used counts the octets taken: the whole character, or the maximal ill-formed subpart a U+FFFD stands
// for (Unicode chapter 3, "U+FFFD substitution of maximal subparts"), so the octet that broke a sequence is read
// again as the start of the next.
static dmr_talker_alias_utf8_result
dmr_talker_alias_utf8_next(const uint8_t* octets, size_t i, size_t end, uint32_t* scalar, size_t* used) {
    unsigned char lo;
    unsigned char hi;
    const size_t length = dsd_utf8_lead(octets[i], &lo, &hi);
    *used = 1U;
    *scalar = DSD_UNICODE_REPLACEMENT;
    if (length == 0U) {
        return DMR_TALKER_ALIAS_UTF8_MALFORMED;
    }
    uint32_t value = (length == 1U) ? octets[i] : (uint32_t)(octets[i] & (0x7FU >> length));
    for (size_t k = 1U; k < length; k++) {
        if (i + k >= end) {
            return DMR_TALKER_ALIAS_UTF8_CUT;
        }
        const uint8_t c = octets[i + k];
        if (c < (k == 1U ? lo : 0x80U) || c > (k == 1U ? hi : 0xBFU)) {
            return DMR_TALKER_ALIAS_UTF8_MALFORMED;
        }
        value = (value << 6) | (uint32_t)(c & 0x3FU);
        *used = k + 1U;
    }
    *scalar = value;
    return DMR_TALKER_ALIAS_UTF8_SCALAR;
}

// Format 2 (Table 7.25): the octets are UTF-8. A malformed piece shows as U+FFFD. A character cut short by the end
// of the text is malformed too, unless @p cut_pending says the cut is only where the blocks received so far stop:
// then it is left out until the next block completes it.
static void
dmr_talker_alias_decode_utf8(const uint8_t* bits, uint16_t end, int cut_pending, char* alias_string,
                             size_t alias_size) {
    uint8_t octets[DMR_TALKER_ALIAS_MAX_OCTETS];
    const size_t count = (size_t)end < sizeof octets ? (size_t)end : sizeof octets;
    for (size_t i = 0; i < count; i++) {
        octets[i] = (uint8_t)convert_bits_into_output((uint8_t*)&bits[i * 8U], 8);
    }
    size_t i = 0;
    while (i < count) {
        uint32_t scalar;
        size_t used;
        const dmr_talker_alias_utf8_result result = dmr_talker_alias_utf8_next(octets, i, count, &scalar, &used);
        if (result == DMR_TALKER_ALIAS_UTF8_CUT && cut_pending) {
            return;
        }
        dmr_talker_alias_emit_scalar(scalar, alias_string, alias_size);
        i += (result == DMR_TALKER_ALIAS_UTF8_CUT) ? count - i : used;
    }
}

// The units are UTF-16. Pairs are combined and unpaired halves shown as U+FFFD before anything
// reaches stderr, so the C runtime never sees a code unit it cannot encode (issue #358). The
// output locale is dsd_unicode_init_locale()'s business; this path no longer resets it. A high
// surrogate in the last unit received waits for its low half while @p cut_pending says more
// units follow.
static void
dmr_talker_alias_decode_utf16(const uint8_t* bits, uint16_t end, int cut_pending, char* alias_string,
                              size_t alias_size) {
    dsd_utf16_decoder decoder;
    uint32_t scalars[DSD_UTF16_MAX_SCALARS_PER_UNIT];
    dsd_utf16_decoder_reset(&decoder);
    for (uint16_t i = 0; i < end; i++) {
        uint16_t unit = (uint16_t)convert_bits_into_output((uint8_t*)&bits[((size_t)i * 16)], 16);
        size_t n = dsd_utf16_decoder_push(&decoder, unit, scalars, DSD_UTF16_MAX_SCALARS_PER_UNIT);
        for (size_t k = 0; k < n; k++) {
            dmr_talker_alias_print_scalar(scalars[k]);
            dmr_talker_alias_collect_scalar(scalars[k], alias_string, alias_size);
        }
    }
    if (cut_pending) {
        return;
    }
    if (dsd_utf16_decoder_finish(&decoder, scalars, 1U) > 0U) {
        dmr_talker_alias_print_scalar(scalars[0]);
        dmr_talker_alias_collect_scalar(scalars[0], alias_string, alias_size);
    }
}

//Decode partial or completed alias
void
dmr_talker_alias_lc_decode(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t block_num, uint8_t char_size,
                           uint16_t max_chars) {
    // block_num 0 is the header, whose own line already named it; blocks 1-3 follow it.
    if (block_num != 0U) {
        DSD_FPRINTF(stderr, " Slot %d - Talker Alias Block %d;", slot + 1, block_num);
    }
    DSD_FPRINTF(stderr, " Talker Alias: ");

    char alias_string[500];
    DSD_MEMSET(alias_string, 0, sizeof(alias_string));
    DSD_SNPRINTF(alias_string, sizeof(alias_string), "%s", "");

    const uint16_t end = dmr_talker_alias_effective_len(state->dmr_pdu_sf[slot], char_size, max_chars);
    // The text runs into the end of what has arrived while the header's length (code units) says more is coming.
    const int cut_pending = end == max_chars && state->dmr_alias_block_len[slot] > max_chars;

    if (char_size == 7) {
        dmr_talker_alias_decode_iso7(state->dmr_pdu_sf[slot], end, alias_string, sizeof(alias_string));
    } else if (char_size == 8 && state->dmr_alias_format[slot] == 2U) {
        dmr_talker_alias_decode_utf8(state->dmr_pdu_sf[slot], end, cut_pending, alias_string, sizeof(alias_string));
    } else if (char_size == 8) {
        dmr_talker_alias_decode_iso8(state->dmr_pdu_sf[slot], end, alias_string, sizeof(alias_string));
    } else if (char_size == 16) {
        dmr_talker_alias_decode_utf16(state->dmr_pdu_sf[slot], end, cut_pending, alias_string, sizeof(alias_string));
    }

    //assign to string for event history and ncurses display
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
        char alias[500];
        DSD_SNPRINTF(alias, sizeof(alias), "%s; ", alias_string);
        (void)dsd_event_enrich_alias(state, slot, DSD_SYNC_DMR_BS_VOICE_POS, call.epoch, alias);
    }
    dmr_talker_alias_maybe_learn(opts, state, slot, block_num, end, max_chars, alias_string);
}
