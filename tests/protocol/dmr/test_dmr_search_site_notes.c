// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Signal search site notes from DMR: a C_ALOHA CSBK that passed its CRC and a C_SYS_PARMS / P_SYS_PARMS short LC that
 * passed Hamming(17,12,3) and its CRC-8 note the Tier III identity they carry; the same messages failing their checks
 * note nothing. Tier III numbers are shown one-based, split only by -D (the top SITE bits are the area), except on a
 * network a Motorola C_ALOHA recognised as Capacity Max, which shows them raw and whole; the received identity keeps
 * them raw, with the Connect Plus network in full and the Capacity Plus site from its checked messages. The checked
 * short LCs also feed the Tier III channel map's network baseline, as a checked C_ALOHA does (discussion #900). Without
 * a recognising C_ALOHA, two RAS signature bursts a base station sent recognise the network at the next checked
 * serving-site message, unless the received identity contradicts the pairing.
 */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/crc_provenance.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_utils_api.h>
#include <dsd-neo/runtime/signal_search.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dmr_bptc_test_encoder.h"
#include "dmr_confidence.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

static int g_search_running = 1;

static int
search_running(const dsd_state* state) {
    (void)state;
    return g_search_running;
}

static int g_notes;
static dsd_signal_search_site_note g_note;

/* The visit's DMR site record, joined from the notes as the search coordinator joins them. */
static dsd_signal_search_site g_record;

static void
capture_site(const dsd_state* state, const dsd_signal_search_site_note* note) {
    (void)state;
    ++g_notes;
    g_note = *note;
    (void)dsd_signal_search_site_apply(&g_record, note);
}

static int
expect_int(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %ld want %ld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_text(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
put_bits(uint8_t* bits, int at, uint32_t value, int width) {
    for (int i = 0; i < width; ++i) {
        bits[at + i] = (uint8_t)((value >> (width - 1 - i)) & 1U);
    }
}

/* Small model, network 12, site 3: 01 0001100 00011. */
enum { SYSCODE_SMALL_12_3 = (1 << 12) | (12 << 5) | 3 };

/* Small model, network 2, site 27 (11011b): 01 0000010 11011. */
enum { SYSCODE_SMALL_2_27 = (1 << 12) | (2 << 5) | 27 };

/* A C_ALOHA of feature set @p fid (0 standard, 0x10 Motorola: Capacity Max) carrying the 14-bit system code @p code: a
   single CSBK, its last-block bit set as on air. */
static void
aloha_code(dsd_opts* opts, dsd_state* state, int fid, int code, int crc_ok) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x80U | 25U; // last block, C_ALOHA
    bytes[1] = (uint8_t)fid;
    put_bits(bits, 0, 0x80U | 25U, 8);
    put_bits(bits, 8, (uint32_t)fid, 8);
    put_bits(bits, 40, (uint32_t)code, 14);
    dmr_cspdu(opts, state, bits, bytes, (uint32_t)crc_ok, 0);
}

static void
aloha(dsd_opts* opts, dsd_state* state, int crc_ok) {
    aloha_code(opts, state, 0, SYSCODE_SMALL_12_3, crc_ok);
}

/* The same C_ALOHA as a BPTC-encoded CSBK burst through the data burst handler: with its CRC, or with the CRC off by one
   bit and the RAS reserved-bit marker, which -F accepts as RAS. */
static void
aloha_burst(dsd_opts* opts, dsd_state* state, int ras) {
    uint8_t bits[96];
    DSD_MEMSET(bits, 0, sizeof(bits));
    put_bits(bits, 0, 0x80U | 25U, 8); // last block, C_ALOHA
    put_bits(bits, 40, SYSCODE_SMALL_12_3, 14);
    uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xA5A5U);
    if (ras) {
        crc ^= 0x0001U;
    }
    put_bits(bits, 80, crc, 16);
    static const uint8_t k_ras_reserved[3] = {0, 0, 1};
    static const uint8_t k_no_reserved[3] = {0, 0, 0};
    uint8_t info[196];
    dmr_test_encode_bptc_196x96(bits, ras ? k_ras_reserved : k_no_reserved, info);
    dmr_data_burst_handler(opts, state, info, 0x03, NULL);
}

static void
hamming17_parity(uint8_t* slc) {
    slc[12] = (uint8_t)(slc[0] ^ slc[1] ^ slc[2] ^ slc[3] ^ slc[6] ^ slc[7] ^ slc[9]);
    slc[13] = (uint8_t)(slc[0] ^ slc[1] ^ slc[2] ^ slc[3] ^ slc[4] ^ slc[7] ^ slc[8] ^ slc[10]);
    slc[14] = (uint8_t)(slc[1] ^ slc[2] ^ slc[3] ^ slc[4] ^ slc[5] ^ slc[8] ^ slc[9] ^ slc[11]);
    slc[15] = (uint8_t)(slc[0] ^ slc[1] ^ slc[4] ^ slc[5] ^ slc[7] ^ slc[10]);
    slc[16] = (uint8_t)(slc[0] ^ slc[1] ^ slc[2] ^ slc[5] ^ slc[6] ^ slc[8] ^ slc[11]);
}

/* The TACT for @p lcss on slot @p slot (0 TS1, 1 TS2): the Hamming(7,4) codeword the decoder takes as it is. */
static void
tact(uint8_t cach[25], int lcss, int slot) {
    for (int p = 0; p < 8; ++p) {
        uint8_t bits[7] = {0,
                           (uint8_t)(slot & 1),
                           (uint8_t)((lcss >> 1) & 1),
                           (uint8_t)(lcss & 1),
                           (uint8_t)((p >> 2) & 1),
                           (uint8_t)((p >> 1) & 1),
                           (uint8_t)(p & 1)};
        uint8_t check[7];
        DSD_MEMCPY(check, bits, sizeof(check));
        if (Hamming_7_4_decode(check) && memcmp(check, bits, sizeof(bits)) == 0) {
            DSD_MEMCPY(cach, bits, sizeof(bits));
            return;
        }
    }
    abort();
}

/* The four CACH fragments, in the order sent, of a short LC whose 28 data bits are @p payload; @p corrupt flips one data
   bit after the CRC-8 is computed, so the message fails it. The first rides slot 1, and with @p alternate each next one
   the other slot, as a repeater's alternating bursts carry them; else all name slot 1. */
static void
slco_fragments(const uint8_t payload[28], int corrupt, int alternate, uint8_t cach[4][25]) {
    uint8_t data[44];
    DSD_MEMSET(data, 0, sizeof(data));
    DSD_MEMCPY(data, payload, 28);
    // The CRC-8 whose residue over the 36 bits is zero, as crc8_ok() reads it with the bits after them cleared.
    int crc = 0;
    for (; crc < 256; ++crc) {
        put_bits(data, 28, (uint32_t)crc, 8);
        if (crc8_ok(data, 36)) {
            break;
        }
    }
    if (crc == 256) {
        abort();
    }
    if (corrupt) {
        data[20] ^= 1U;
    }
    uint8_t slco_bits[68];
    DSD_MEMSET(slco_bits, 0, sizeof(slco_bits));
    for (size_t block = 0; block < 3; ++block) {
        for (size_t i = 0; i < 12; ++i) {
            slco_bits[block * 17 + i] = data[block * 12 + i];
        }
        hamming17_parity(&slco_bits[block * 17]);
    }
    for (size_t col = 0; col < 17; ++col) { /* the fourth row: even column parity (TS 102 361-1 B.2.1) */
        slco_bits[51 + col] = (uint8_t)(slco_bits[col] ^ slco_bits[17 + col] ^ slco_bits[34 + col]);
    }
    uint8_t raw[68];
    for (int i = 0; i < 67; ++i) {
        raw[(i * 4) % 67] = slco_bits[i];
    }
    raw[67] = slco_bits[67];
    static const int lcss[4] = {1, 3, 3, 2};
    for (size_t f = 0; f < 4; ++f) {
        DSD_MEMSET(cach[f], 0, sizeof(cach[f]));
        tact(cach[f], lcss[f], alternate ? (int)(f & 1U) : 0);
        DSD_MEMCPY(&cach[f][7], &raw[f * 17], 17);
    }
}

/* The next CACH opportunity, one burst (144 symbols) after the last, carrying @p cach. */
static void
cach_next(dsd_opts* opts, dsd_state* state, uint8_t cach[25]) {
    state->symbol_clock += 144U;
    (void)dmr_cach(opts, state, cach);
}

/* Feed a four-fragment short LC whose 28 data bits are @p payload on consecutive CACH opportunities; @p corrupt as for
   slco_fragments(). */
static void
slco_send(dsd_opts* opts, dsd_state* state, const uint8_t payload[28], int corrupt) {
    uint8_t cach[4][25];
    slco_fragments(payload, corrupt, 0, cach);
    for (size_t f = 0; f < 4; ++f) {
        cach_next(opts, state, cach[f]);
    }
}

/* A short LC carrying @p slco with the system code @p code. */
static void
slco_sys_parms_code(dsd_opts* opts, dsd_state* state, int slco, int code, int corrupt) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, (uint32_t)slco, 4);
    put_bits(payload, 4, (uint32_t)code, 14);
    slco_send(opts, state, payload, corrupt);
}

/* A short LC carrying @p slco with SYSCODE_SMALL_12_3. */
static void
slco_sys_parms(dsd_opts* opts, dsd_state* state, int slco, int corrupt) {
    slco_sys_parms_code(opts, state, slco, SYSCODE_SMALL_12_3, corrupt);
}

/* A Connect Plus control (0xA) or traffic (0x9) channel short LC naming the 12-bit network @p net (bits 4..15) and
   @p site (bits 16..23). */
static void
slco_con_plus(dsd_opts* opts, dsd_state* state, int slco, int net, int site) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, (uint32_t)slco, 4);
    put_bits(payload, 4, (uint32_t)net, 12);
    put_bits(payload, 16, (uint32_t)site, 8);
    slco_send(opts, state, payload, 0);
}

/* A Capacity Plus short LC (0xF, Motorola's 0x10 in bits 4..11) naming the rest channel @p rest (bits 16..19) and site
   @p site (bits 22..24), with @p high in bits 20..21 (two more site bits in one reading of the field, reserved in
   another). */
static void
slco_cap_plus_high(dsd_opts* opts, dsd_state* state, int rest, int high, int site) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 0xF, 4);
    put_bits(payload, 4, 0x10, 8);
    put_bits(payload, 16, (uint32_t)rest, 4);
    put_bits(payload, 20, (uint32_t)high, 2);
    put_bits(payload, 22, (uint32_t)site, 3);
    slco_send(opts, state, payload, 0);
}

/* A Capacity Plus short LC (0xF, Motorola's 0x10 in bits 4..11) naming the rest channel @p rest and site @p site. */
static void
slco_cap_plus(dsd_opts* opts, dsd_state* state, int rest, int site, int corrupt) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 0xF, 4);
    put_bits(payload, 4, 0x10, 8);
    put_bits(payload, 16, (uint32_t)rest, 4);
    put_bits(payload, 22, (uint32_t)site, 3);
    slco_send(opts, state, payload, corrupt);
}

/* A Capacity Plus neighbour CSBK (opcode 0x3B, FID 0x10) whose own site (bits 25..28) is @p site, naming neighbour
   site 3 on rest LSN 2, its CRC passed. */
static void
cap_plus_neighbours(dsd_opts* opts, dsd_state* state, int site) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x3B;
    bytes[1] = 0x10;
    put_bits(bits, 0, 0x3B, 8);
    put_bits(bits, 8, 0x10, 8);
    put_bits(bits, 19, 1, 5); // own rest LSN
    put_bits(bits, 25, (uint32_t)site, 4);
    put_bits(bits, 29, 1, 3); // one neighbour
    put_bits(bits, 32, 3, 4);
    put_bits(bits, 36, 2, 4);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* The same neighbour CSBK with its protect flag set, its CRC passed. */
static void
cap_plus_neighbours_protected(dsd_opts* opts, dsd_state* state, int site) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x40 | 0x3B;
    bytes[1] = 0x10;
    put_bits(bits, 0, 0x40 | 0x3B, 8);
    put_bits(bits, 8, 0x10, 8);
    put_bits(bits, 25, (uint32_t)site, 4);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* A Capacity Plus channel status CSBK (opcode 0x3E, FID 0x10) in one block, naming rest LSN @p rest. */
static void
cap_plus_status(dsd_opts* opts, dsd_state* state, int rest) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x3E;
    bytes[1] = 0x10;
    put_bits(bits, 0, 0x3E, 8);
    put_bits(bits, 8, 0x10, 8);
    put_bits(bits, 16, 3, 2); // first and last block
    put_bits(bits, 19, (uint32_t)rest, 5);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* A Capacity Plus group voice LC (FLCO 0x04, FID 0x10) naming rest LSN @p rest, its check passed or not. */
static void
cap_plus_lc(dsd_opts* opts, dsd_state* state, int rest, uint32_t crc_correct) {
    uint8_t lc[96];
    DSD_MEMSET(lc, 0, sizeof(lc));
    put_bits(lc, 2, 0x04, 6);
    put_bits(lc, 8, 0x10, 8);
    put_bits(lc, 40, 7, 8);
    put_bits(lc, 51, (uint32_t)rest, 5);
    put_bits(lc, 56, 1234, 16);
    uint32_t irrecoverable = 0;
    dmr_flco(opts, state, lc, crc_correct, &irrecoverable, 1);
}

/* A conventional group voice LC (FLCO 0x00) under the vendor feature set @p fid, its check passed or not. */
static void
vendor_group_lc(dsd_opts* opts, dsd_state* state, int fid, uint32_t crc_correct) {
    uint8_t lc[96];
    DSD_MEMSET(lc, 0, sizeof(lc));
    put_bits(lc, 2, 0x00, 6);
    put_bits(lc, 8, (uint32_t)fid, 8);
    put_bits(lc, 24, 100, 24);
    put_bits(lc, 48, 1234, 24);
    uint32_t irrecoverable = 0;
    dmr_flco(opts, state, lc, crc_correct, &irrecoverable, 1);
}

/* A Hytera XPT site status CSBK (opcode 0x0A, FID 0x68) naming free LCN @p free_lcn. */
static void
xpt_site_status(dsd_opts* opts, dsd_state* state, int free_lcn) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x0A;
    bytes[1] = 0x68;
    put_bits(bits, 0, 0x0A, 8);
    put_bits(bits, 8, 0x68, 8);
    put_bits(bits, 16, (uint32_t)free_lcn, 4);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* A Hytera XPT call alert LC (FLCO 0x09, FID 0x68) naming free LCN @p free_lcn, its check passed or not. */
static void
xpt_call_alert(dsd_opts* opts, dsd_state* state, int free_lcn, uint32_t crc_correct) {
    uint8_t lc[96];
    DSD_MEMSET(lc, 0, sizeof(lc));
    put_bits(lc, 2, 0x09, 6);
    put_bits(lc, 8, 0x68, 8);
    put_bits(lc, 16, 2, 4);
    put_bits(lc, 24, (uint32_t)free_lcn, 4);
    put_bits(lc, 32, 100, 16);
    put_bits(lc, 56, 1234, 16);
    uint32_t irrecoverable = 0;
    dmr_flco(opts, state, lc, crc_correct, &irrecoverable, 1);
}

/* A Hytera XPT short LC (0x8) naming free LCN @p free_lcn. */
static void
slco_xpt(dsd_opts* opts, dsd_state* state, int free_lcn, int corrupt) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 0x8, 4);
    put_bits(payload, 4, 0x68, 8); // Hytera
    put_bits(payload, 12, (uint32_t)free_lcn, 4);
    put_bits(payload, 16, 1, 4);
    slco_send(opts, state, payload, corrupt);
}

/* A Hytera XPT adjacent site CSBK (opcode 0x0B, FID 0x68), its CRC passed. */
static void
xpt_adjacent(dsd_opts* opts, dsd_state* state) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = 0x0B;
    bytes[1] = 0x68;
    put_bits(bits, 0, 0x0B, 8);
    put_bits(bits, 8, 0x68, 8);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* A Connect Plus CSBK (FID 0x06) of opcode @p opcode with an empty payload, its CRC passed. */
static void
con_plus_csbk(dsd_opts* opts, dsd_state* state, int opcode) {
    uint8_t bits[196];
    uint8_t bytes[24];
    DSD_MEMSET(bits, 0, sizeof(bits));
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    bytes[0] = (uint8_t)opcode;
    bytes[1] = 0x06;
    put_bits(bits, 0, (uint32_t)opcode, 8);
    put_bits(bits, 8, 0x06, 8);
    dmr_cspdu(opts, state, bits, bytes, 1U, 0U);
}

/* What a checked Tier III site message notes: the system code, the raw network and site, and the text. */
#define T3_SITE_PARTS (DSD_RXID_DMR_T3_SYSCODE | DSD_RXID_DMR_NET | DSD_RXID_DMR_SITE | DSD_RXID_DMR_SITE_TEXT)

/* A fresh carrier: the record and the DMR RAS evidence the cases before left (a carrier boundary resets both). */
static void
clear_record(dsd_state* state) {
    dsd_rxid_reset(state);
    dmr_ras_reset(state);
}

/* The received identity record (dsd_state::rx_id) takes the identity of the same checked messages, whether or not a
   search runs; a message the decoder accepted only through RAS (-F), or one whose check failed, names nothing. */
static int
test_received_identity(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    g_search_running = 0;
    opts->dmr_dmrla_is_set = 1;
    opts->dmr_dmrla_n = 0;

    clear_record(state);
    aloha(opts, state, 1);
    rc |= expect_int("rx-id aloha parts", (long)id->valid, T3_SITE_PARTS);
    rc |= expect_int("rx-id aloha syscode", id->dmr_t3_syscode, SYSCODE_SMALL_12_3);
    rc |= expect_text("rx-id aloha site", id->dmr_site_text,
                      "TIII Small \xC2\xB7 Net 13 \xC2\xB7 Site 4 \xC2\xB7 SYS 1183");
    rc |= expect_int("rx-id aloha raw net", id->dmr_net, 12);
    rc |= expect_int("rx-id aloha raw site", id->dmr_site, 3);
    rc |= expect_int("rx-id aloha raw model", id->dmr_t3_model, 1);
    // The same message again, after the record went stale: an unchanged repeat proves it again.
    dsd_rxid_mark_stale(state);
    aloha(opts, state, 1);
    rc |= expect_int("rx-id aloha repeat is fresh", (long)id->fresh, T3_SITE_PARTS);

    static const uint8_t unverified[2] = {DSD_CRC_RAS_UNVERIFIED, DSD_CRC_FAILED};
    for (int i = 0; i < 2; ++i) {
        clear_record(state);
        state->currentslot = 1;
        state->event_crc_invalid[1] = unverified[i];
        aloha(opts, state, 1);
        cap_plus_status(opts, state, 5);
        state->event_crc_invalid[1] = 0;
        state->currentslot = 0;
        rc |= expect_int("rx-id unverified csbks note nothing", (long)id->valid, 0);
    }
    rc |= expect_int("rx-id unverified cap+ status still follows", state->dmr_rest_channel, 5);
    clear_record(state);
    opts->aggressive_framesync = 0;
    aloha_burst(opts, state, 1);
    rc |= expect_int("rx-id ras aloha burst notes nothing", (long)id->valid, 0);
    aloha_burst(opts, state, 0);
    rc |= expect_int("rx-id checked aloha burst notes", (long)id->valid, T3_SITE_PARTS);

    for (int slco = 2; slco <= 3; ++slco) {
        clear_record(state);
        slco_sys_parms(opts, state, slco, 1);
        rc |= expect_int("rx-id failed sys_parms notes nothing", (long)id->valid, 0);
        slco_sys_parms(opts, state, slco, 0);
        rc |= expect_int("rx-id sys_parms notes", (long)id->valid, T3_SITE_PARTS);
    }

    // Capacity Plus: the channel status CSBK names the rest LSN, with the brand; the voice LC only with its check.
    clear_record(state);
    state->dmr_rest_channel = 5;
    cap_plus_status(opts, state, 5);
    rc |= expect_int("rx-id cap+ status rest lsn (unchanged repeat)", id->dmr_rest_lsn, 5);
    rc |= expect_int("rx-id cap+ status parts", (long)id->valid,
                     DSD_RXID_DMR_REST_LSN | DSD_RXID_DMR_BRAND | DSD_RXID_DMR_VENDOR);
    rc |= expect_text("rx-id cap+ brand", id->dmr_brand, "Capacity Plus");
    clear_record(state);
    cap_plus_lc(opts, state, 9, 0U);
    rc |= expect_int("rx-id failed cap+ lc notes nothing", (long)id->valid, 0);
    state->currentslot = 0;
    state->event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED;
    cap_plus_lc(opts, state, 9, 1U);
    state->event_crc_invalid[0] = 0;
    rc |= expect_int("rx-id ras cap+ lc notes nothing", (long)id->valid, 0);
    cap_plus_lc(opts, state, 9, 1U);
    rc |= expect_int("rx-id checked cap+ lc rest lsn",
                     (long)(id->valid & DSD_RXID_DMR_REST_LSN) != 0 ? id->dmr_rest_lsn : -1, 9);
    clear_record(state);
    slco_cap_plus(opts, state, 4, 2, 1);
    rc |= expect_int("rx-id failed cap+ short lc notes nothing", (long)id->valid, 0);
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= expect_int("rx-id cap+ short lc parts", (long)id->valid,
                     DSD_RXID_DMR_REST_LSN | DSD_RXID_DMR_SITE | DSD_RXID_DMR_SITE_TEXT | DSD_RXID_DMR_BRAND);
    rc |= expect_int("rx-id cap+ short lc rest lsn", id->dmr_rest_lsn, 4);
    rc |= expect_text("rx-id cap+ short lc site", id->dmr_site_text, "Cap+ \xC2\xB7 Site 2");
    rc |= expect_int("rx-id cap+ short lc raw site", id->dmr_site, 2);
    // Another Capacity Plus site whose short LC names no rest channel: the rest channel the old site named goes.
    clear_record(state);
    slco_cap_plus(opts, state, 5, 1, 0);
    slco_cap_plus(opts, state, 0, 2, 0);
    rc |= expect_text("rx-id cap+ other site", id->dmr_site_text, "Cap+ \xC2\xB7 Site 2");
    rc |= expect_int("rx-id cap+ other site drops the old rest lsn", (long)(id->valid & DSD_RXID_DMR_REST_LSN), 0);

    // The vendor a checked LC or CSBK names (its feature set ID), apart from any trunking brand; one RAS accepted or one
    // that failed its check names none.
    clear_record(state);
    vendor_group_lc(opts, state, 0x68, 0U);
    state->currentslot = 0;
    state->event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED;
    vendor_group_lc(opts, state, 0x68, 1U);
    state->event_crc_invalid[0] = 0;
    rc |= expect_int("rx-id unchecked lc names no vendor", (long)(id->valid & DSD_RXID_DMR_VENDOR), 0);
    vendor_group_lc(opts, state, 0x68, 1U);
    rc |=
        expect_int("rx-id checked lc vendor", (long)(id->valid & DSD_RXID_DMR_VENDOR) != 0 ? id->dmr_vendor : -1, 0x68);
    rc |= expect_int("rx-id a vendor is no trunking brand", (long)(id->valid & DSD_RXID_DMR_BRAND), 0);
    clear_record(state);
    cap_plus_status(opts, state, 5);
    rc |= expect_int("rx-id checked csbk vendor", (long)(id->valid & DSD_RXID_DMR_VENDOR) != 0 ? id->dmr_vendor : -1,
                     0x10);

    // Hytera XPT: the site status CSBK, the call alert LC and the short LC each name the site's free channel, which the
    // record takes from a checked message only.
    for (int i = 0; i < 2; ++i) {
        clear_record(state);
        state->currentslot = 1;
        state->event_crc_invalid[1] = unverified[i];
        xpt_site_status(opts, state, 6);
        state->event_crc_invalid[1] = 0;
        state->currentslot = 0;
        rc |= expect_int("rx-id unverified xpt status notes no free lcn", (long)(id->valid & DSD_RXID_DMR_XPT_FREE_LCN),
                         0);
    }
    clear_record(state);
    xpt_site_status(opts, state, 6);
    rc |= expect_int("rx-id xpt status free lcn",
                     (long)(id->valid & DSD_RXID_DMR_XPT_FREE_LCN) != 0 ? id->dmr_xpt_free_lcn : -1, 6);
    rc |= expect_text("rx-id xpt status brand", id->dmr_brand, "Hytera XPT");
    clear_record(state);
    xpt_call_alert(opts, state, 7, 0U);
    rc |= expect_int("rx-id failed xpt alert notes no free lcn", (long)(id->valid & DSD_RXID_DMR_XPT_FREE_LCN), 0);
    state->currentslot = 0;
    state->event_crc_invalid[0] = DSD_CRC_RAS_UNVERIFIED;
    xpt_call_alert(opts, state, 7, 1U);
    state->event_crc_invalid[0] = 0;
    rc |= expect_int("rx-id ras xpt alert notes no free lcn", (long)(id->valid & DSD_RXID_DMR_XPT_FREE_LCN), 0);
    rc |= expect_text("rx-id ras xpt alert is still decoded", state->dmr_site_parms, "Free LCN - 7 ");
    xpt_call_alert(opts, state, 7, 1U);
    rc |= expect_int("rx-id checked xpt alert free lcn",
                     (long)(id->valid & DSD_RXID_DMR_XPT_FREE_LCN) != 0 ? id->dmr_xpt_free_lcn : -1, 7);
    clear_record(state);
    slco_xpt(opts, state, 8, 1);
    rc |= expect_int("rx-id failed xpt short lc notes nothing", (long)id->valid, 0);
    slco_xpt(opts, state, 8, 0);
    rc |= expect_int("rx-id xpt short lc parts", (long)id->valid, DSD_RXID_DMR_XPT_FREE_LCN | DSD_RXID_DMR_BRAND);
    rc |= expect_int("rx-id xpt short lc free lcn", id->dmr_xpt_free_lcn, 8);

    // Connect Plus: control channel A, then an operator move with trunking on to system B's traffic channel. B's traffic
    // channel short LC names B; A's control channel frequency is not B's, and B's traffic channel is no control channel.
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->rtlsdr_center_freq = 451000000U;
    clear_record(state);
    slco_con_plus(opts, state, 0xA, 3, 5);
    rc |= expect_text("rx-id con+ control site", id->dmr_site_text, "Con+ \xC2\xB7 Net 3 \xC2\xB7 Site 5");
    rc |= expect_int("rx-id con+ control channel frequency", (long)id->cc_freq_hz, 451000000L);
    rc |= expect_int("rx-id con+ control parts", (long)id->valid,
                     DSD_RXID_DMR_NET | DSD_RXID_DMR_SITE | DSD_RXID_DMR_SITE_TEXT | DSD_RXID_DMR_BRAND
                         | DSD_RXID_CC_FREQ);
    clear_record(state); // the carrier boundary of the operator's move
    opts->rtlsdr_center_freq = 452500000U;
    slco_con_plus(opts, state, 0x9, 4, 6);
    rc |= expect_text("rx-id con+ traffic site", id->dmr_site_text, "Con+ \xC2\xB7 Net 4 \xC2\xB7 Site 6");
    rc |= expect_int("rx-id con+ traffic has no control channel", (long)(id->valid & DSD_RXID_CC_FREQ), 0);
    // A Tier III control channel names its frequency with the system.
    clear_record(state);
    aloha(opts, state, 1);
    rc |= expect_int("rx-id aloha control channel frequency", (long)id->cc_freq_hz, 452500000L);
    opts->audio_in_type = 0;
    opts->trunk_enable = 0;
    opts->rtlsdr_center_freq = 0;
    g_search_running = 1;
    return rc;
}

#define DOT " \xC2\xB7 "

/* Sets -D as the command line does: @p is_set 0 is no -D. */
static void
set_dmrla(dsd_opts* opts, int is_set, int n) {
    opts->dmr_dmrla_is_set = (uint8_t)is_set;
    opts->dmr_dmrla_n = (uint8_t)n;
}

/* No -D (or -D 0): no area split; the network and site show one-based, the record keeps them raw (issue #799 D1, D2). */
static int
test_t3_default_no_split_plus_one(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    for (int set = 0; set <= 1; ++set) {
        set_dmrla(opts, set, 0);
        clear_record(state);
        aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
        rc |= expect_text("t3 no split text", id->dmr_site_text, "TIII Small" DOT "Net 3" DOT "Site 28" DOT "SYS 105B");
        rc |= expect_text("t3 no split site parameters", state->dmr_site_parms, "TIII Small:3-28;105B; ");
        rc |= expect_int("t3 no split raw net", id->dmr_net, 2);
        rc |= expect_int("t3 no split raw site", id->dmr_site, 27);
        rc |= expect_int("t3 no split raw model", id->dmr_t3_model, 1);
        rc |= expect_int("t3 no split trunk", id->dmr_trunk, DSD_RXID_DMR_TRUNK_TIER3);
        rc |= expect_int("t3 no split parts", (long)id->valid, T3_SITE_PARTS);
    }
    return rc;
}

/* -D 2 is the spec's DMRLA 2: the top two SITE bits of 11011b (11) are the area, the other three (011) the site in it. */
static int
test_t3_dmrla_top_bits(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    set_dmrla(opts, 1, 2);
    clear_record(state);
    aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
    rc |= expect_text("t3 dmrla text", id->dmr_site_text, "TIII Small" DOT "Net 3" DOT "Site 4.4" DOT "SYS 105B");
    rc |= expect_text("t3 dmrla site parameters", state->dmr_site_parms, "TIII Small:3-4.4;105B; ");
    rc |= expect_int("t3 dmrla raw site", id->dmr_site, 27);
    set_dmrla(opts, 1, 0);
    return rc;
}

/* -D of the SITE width or past it (clamped to it): the whole field is the area, with site 0 in it. */
static int
test_t3_dmrla_clamped(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    set_dmrla(opts, 1, 9);
    clear_record(state);
    aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
    rc |= expect_text("t3 clamped text", state->rx_id.dmr_site_text,
                      "TIII Small" DOT "Net 3" DOT "Site 28.1" DOT "SYS 105B");
    set_dmrla(opts, 1, 0);
    return rc;
}

/* A checked Capacity Max C_ALOHA (FID 0x10) recognises its network: it reads raw and whole whatever -D says, with the
   "Capacity Max" label and the Motorola branding, and it never changes the user's -D. */
static int
test_capmax_keeps_label_and_opts(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    static const int dmrla[3][2] = {{0, 0}, {1, 0}, {1, 2}};
    static const char capmax_text[] = "TIII Small" DOT "Capacity Max" DOT "Net 2" DOT "Site 27" DOT "SYS 105B";
    for (int i = 0; i < 3; ++i) {
        set_dmrla(opts, dmrla[i][0], dmrla[i][1]);
        clear_record(state);
        DSD_SNPRINTF(state->dmr_branding, sizeof(state->dmr_branding), "%s", "");
        dsd_test_capture_stderr cap;
        char log[4096];
        if (dsd_test_capture_stderr_begin(&cap, "dmr_capmax") != 0) {
            DSD_FPRINTF(stderr, "capmax: stderr capture failed\n");
            return 1;
        }
        aloha_code(opts, state, 0x10, SYSCODE_SMALL_2_27, 1);
        (void)dsd_test_capture_stderr_end(&cap);
        if (dsd_test_capture_stderr_read(&cap, log, sizeof(log)) != 0) {
            DSD_FPRINTF(stderr, "capmax: stderr read failed\n");
            return 1;
        }
        rc |= expect_text("capmax text", state->rx_id.dmr_site_text, capmax_text);
        rc |= expect_text("capmax site parameters", state->dmr_site_parms, "TIII Small:2-27;105B; ");
        rc |= expect_int("capmax label", strstr(log, " Capacity Max") != NULL, 1);
        rc |= expect_text("capmax branding", state->dmr_branding, "Motorola");
        rc |= expect_int("capmax keeps -D set", opts->dmr_dmrla_is_set, dmrla[i][0]);
        rc |= expect_int("capmax keeps -D n", opts->dmr_dmrla_n, dmrla[i][1]);
    }
    // A standard Tier III C_ALOHA on the next carrier keeps the user's -D too: no split or numbering it left behind.
    set_dmrla(opts, 0, 0);
    aloha_code(opts, state, 0x10, SYSCODE_SMALL_2_27, 1);
    clear_record(state);
    aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
    rc |= expect_int("tier iii after capmax keeps no -D", opts->dmr_dmrla_is_set, 0);
    rc |= expect_text("tier iii after capmax text", state->rx_id.dmr_site_text,
                      "TIII Small" DOT "Net 3" DOT "Site 28" DOT "SYS 105B");
    return rc;
}

/* One system through C_SYS_PARMS, P_SYS_PARMS and C_ALOHA reads as one text, with and without a split, and the
   messages alternating never move the record's epoch. Once a Capacity Max C_ALOHA recognises the network, every one of
   them reads the recognised text, raw and whole, still without moving the epoch. */
static int
test_slco_and_csbk_same_split(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    for (int n = 0; n <= 2; n += 2) {
        set_dmrla(opts, 1, n);
        clear_record(state);
        slco_sys_parms_code(opts, state, 2, SYSCODE_SMALL_2_27, 0);
        char first[sizeof(id->dmr_site_text)];
        DSD_SNPRINTF(first, sizeof(first), "%s", id->dmr_site_text);
        const uint32_t epoch = id->epoch;
        rc |= expect_text("slco text", first,
                          n == 0 ? "TIII Small" DOT "Net 3" DOT "Site 28" DOT "SYS 105B"
                                 : "TIII Small" DOT "Net 3" DOT "Site 4.4" DOT "SYS 105B");
        aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
        rc |= expect_text("aloha text equals slco", id->dmr_site_text, first);
        slco_sys_parms_code(opts, state, 3, SYSCODE_SMALL_2_27, 0);
        rc |= expect_text("p_sys_parms text equals slco", id->dmr_site_text, first);
        aloha_code(opts, state, 0x10, SYSCODE_SMALL_2_27, 1);
        static const char capmax_text[] = "TIII Small" DOT "Capacity Max" DOT "Net 2" DOT "Site 27" DOT "SYS 105B";
        rc |= expect_text("capmax aloha text", id->dmr_site_text, capmax_text);
        slco_sys_parms_code(opts, state, 2, SYSCODE_SMALL_2_27, 0);
        rc |= expect_text("slco text after capmax", id->dmr_site_text, capmax_text);
        slco_sys_parms_code(opts, state, 3, SYSCODE_SMALL_2_27, 0);
        rc |= expect_text("p_sys_parms text after capmax", id->dmr_site_text, capmax_text);
        aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
        rc |= expect_text("aloha text after capmax", id->dmr_site_text, capmax_text);
        rc |= expect_int("one system keeps the epoch", (long)id->epoch, (long)epoch);
    }
    set_dmrla(opts, 1, 0);
    return rc;
}

/* The Connect Plus network is the short LC's bits 4..15 (12 bits), not only their low byte. */
static int
test_conplus_net_12_bit(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    clear_record(state);
    slco_con_plus(opts, state, 0xA, 0x4D2, 7);
    rc |= expect_text("con+ 12-bit net text", id->dmr_site_text, "Con+" DOT "Net 1234" DOT "Site 7");
    rc |= expect_text("con+ 12-bit net site parameters", state->dmr_site_parms, "1234-7 ");
    rc |= expect_int("con+ 12-bit raw net", id->dmr_net, 1234);
    rc |= expect_int("con+ raw site", id->dmr_site, 7);
    rc |= expect_int("con+ trunk", id->dmr_trunk, DSD_RXID_DMR_TRUNK_CONNECT_PLUS);
    clear_record(state);
    slco_con_plus(opts, state, 0x9, 0xFFF, 255);
    rc |= expect_text("con+ traffic max net", id->dmr_site_text, "Con+" DOT "Net 4095" DOT "Site 255");
    rc |= expect_int("con+ traffic raw net", id->dmr_net, 4095);
    return rc;
}

/* The Capacity Plus neighbour CSBK 0x3B names its own site in bits 25..28: a checked one notes it, one -F accepted by
   RAS or whose CRC failed does not. */
static int
test_capplus_csbk_3b_site(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    clear_record(state);
    cap_plus_neighbours(opts, state, 9);
    rc |= expect_text("cap+ 3b site text", id->dmr_site_text, "Cap+" DOT "Site 9");
    rc |= expect_int("cap+ 3b raw site", (id->valid & DSD_RXID_DMR_SITE) != 0U ? id->dmr_site : -1, 9);
    rc |= expect_int("cap+ 3b no net", (long)(id->valid & DSD_RXID_DMR_NET), 0);
    rc |= expect_int("cap+ 3b trunk", id->dmr_trunk, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);
    rc |= expect_text("cap+ 3b brand", id->dmr_brand, "Capacity Plus");
    static const uint8_t unverified[2] = {DSD_CRC_RAS_UNVERIFIED, DSD_CRC_FAILED};
    for (int i = 0; i < 2; ++i) {
        clear_record(state);
        state->currentslot = 1;
        state->event_crc_invalid[1] = unverified[i];
        cap_plus_neighbours(opts, state, 9);
        state->event_crc_invalid[1] = 0;
        state->currentslot = 0;
        rc |= expect_int("cap+ unverified 3b notes no site", (long)(id->valid & DSD_RXID_DMR_SITE), 0);
    }
    return rc;
}

/* A Capacity Plus short LC whose bits 20..21 are set names no site (the field's width is disputed: one reading takes
   them as the site's high bits, another as reserved); its rest LSN still counts, and a site the CSBK named stays. */
static int
test_capplus_slco_reserved_bits_no_site(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    for (int high = 1; high <= 3; ++high) {
        clear_record(state);
        slco_cap_plus_high(opts, state, 4, high, 1);
        rc |= expect_int("cap+ high bits note no site",
                         (long)(id->valid & (DSD_RXID_DMR_SITE | DSD_RXID_DMR_SITE_TEXT)), 0);
        rc |=
            expect_int("cap+ high bits rest lsn", (id->valid & DSD_RXID_DMR_REST_LSN) != 0U ? id->dmr_rest_lsn : -1, 4);
        rc |= expect_text("cap+ high bits brand", id->dmr_brand, "Capacity Plus");
    }
    clear_record(state);
    cap_plus_neighbours(opts, state, 9);
    const uint32_t epoch = id->epoch;
    slco_cap_plus_high(opts, state, 4, 1, 1); // 01001b = 9 in the five-bit reading
    rc |= expect_int("cap+ high bits keep the csbk site", (id->valid & DSD_RXID_DMR_SITE) != 0U ? id->dmr_site : -1, 9);
    rc |= expect_text("cap+ high bits keep the csbk text", id->dmr_site_text, "Cap+" DOT "Site 9");
    rc |= expect_int("cap+ high bits keep the epoch", (long)id->epoch, (long)epoch);
    rc |= expect_int("cap+ high bits still note the rest lsn", id->dmr_rest_lsn, 4);
    return rc;
}

/* The short LC (bits 20..21 clear) and the CSBK 0x3B name one site alike, so alternating them is one site. */
static int
test_capplus_slco_and_3b_agree(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    clear_record(state);
    slco_cap_plus(opts, state, 4, 5, 0);
    const uint32_t epoch = id->epoch;
    cap_plus_neighbours(opts, state, 5);
    slco_cap_plus(opts, state, 4, 5, 0);
    cap_plus_neighbours(opts, state, 5);
    rc |= expect_text("cap+ alternating text", id->dmr_site_text, "Cap+" DOT "Site 5");
    rc |= expect_int("cap+ alternating keeps the epoch", (long)id->epoch, (long)epoch);
    rc |= expect_int("cap+ alternating keeps the rest lsn", (long)(id->valid & DSD_RXID_DMR_REST_LSN),
                     DSD_RXID_DMR_REST_LSN);
    cap_plus_neighbours(opts, state, 6);
    rc |= expect_int("cap+ another 3b site moves the epoch", (long)id->epoch, (long)epoch + 1);
    return rc;
}

/* Capacity Max payload channels send the short LC opcode 0xF too. On a carrier whose current checked messages name
   Tier III it is not read as Capacity Plus: the received identity keeps its system code, site, text, epoch and Capacity
   Max marker, gains no Capacity Plus brand or rest channel, and the next P_SYS_PARMS reads the same site. On a carrier
   no current checked message names (a fresh one, or one the no-carrier pass left stale), it is Capacity Plus. */
static int
test_capplus_slco_on_tier3_carrier(dsd_opts* opts, dsd_state* state) {
    static const char capmax_text[] = "TIII Small" DOT "Capacity Max" DOT "Net 2" DOT "Site 27" DOT "SYS 105B";
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    clear_record(state);
    aloha_code(opts, state, 0x10, SYSCODE_SMALL_2_27, 1); // recognises the network as Capacity Max
    slco_sys_parms_code(opts, state, 3, SYSCODE_SMALL_2_27, 0);
    rc |= expect_text("tier iii text before the short lc 0xf", id->dmr_site_text, capmax_text);
    const uint32_t valid = id->valid;
    const uint32_t epoch = id->epoch;
    slco_cap_plus(opts, state, 4, 1, 0);
    rc |= expect_int("short lc 0xf on tier iii keeps the trunk", id->dmr_trunk, DSD_RXID_DMR_TRUNK_TIER3);
    rc |= expect_int("short lc 0xf on tier iii adds or drops no part", (long)id->valid, (long)valid);
    rc |= expect_int("short lc 0xf on tier iii keeps the system code", id->dmr_t3_syscode, SYSCODE_SMALL_2_27);
    rc |= expect_text("short lc 0xf on tier iii keeps the text", id->dmr_site_text, capmax_text);
    rc |= expect_int("short lc 0xf on tier iii keeps the epoch", (long)id->epoch, (long)epoch);
    rc |= expect_int("short lc 0xf on tier iii keeps the marker", dsd_rxid_dmr_t3_is_capmax(state, 1U, 2U), 1);
    rc |= expect_int("short lc 0xf on tier iii names no cap+ brand", strcmp(id->dmr_brand, "Capacity Plus") != 0, 1);
    slco_sys_parms_code(opts, state, 3, SYSCODE_SMALL_2_27, 0);
    rc |= expect_text("the next p_sys_parms reads the same site", id->dmr_site_text, capmax_text);
    rc |= expect_int("the next p_sys_parms keeps the epoch", (long)id->epoch, (long)epoch);

    dsd_rxid_mark_stale(state);
    slco_cap_plus(opts, state, 4, 1, 0);
    rc |= expect_int("short lc 0xf after a stale tier iii record is cap+", id->dmr_trunk,
                     DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);

    clear_record(state);
    slco_cap_plus(opts, state, 4, 1, 0);
    rc |= expect_int("short lc 0xf on a fresh carrier is cap+", id->dmr_trunk, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);
    rc |= expect_text("short lc 0xf on a fresh carrier brand", id->dmr_brand, "Capacity Plus");
    rc |= expect_text("short lc 0xf on a fresh carrier text", id->dmr_site_text, "Cap+" DOT "Site 1");
    rc |= expect_int("short lc 0xf on a fresh carrier rest lsn",
                     (id->valid & DSD_RXID_DMR_REST_LSN) != 0U ? id->dmr_rest_lsn : -1, 4);
    clear_record(state);
    return rc;
}

/* A short LC 0xF whose bits 4..15 hold @p bits4_15 and bits 16..19 the rest field @p rest, the rest clear. */
static void
slco_opcode15(dsd_opts* opts, dsd_state* state, int bits4_15, int rest) {
    uint8_t payload[28];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 0xF, 4);
    put_bits(payload, 4, (uint32_t)bits4_15, 12);
    put_bits(payload, 16, (uint32_t)rest, 4);
    slco_send(opts, state, payload, 0);
}

/* Capacity Max sends the short LC 0xF too, with a channel number in bits 4..15: the one observed is 0x6C7, rest clear
   (RadioReference thread 413124). Without Motorola's 0x10 in bits 4..11 it is no Capacity Plus message on any carrier:
   a cold one, or one whose Tier III parts the no-carrier pass left stale, where the Tier III guard does not hold. It
   names no Capacity Plus brand, site or rest channel, and a Tier III record keeps its parts. */
static int
test_opcode15_needs_motorola_vendor_byte(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    clear_record(state);
    slco_opcode15(opts, state, 0x6C7, 0);
    rc |= expect_int("capmax 0xf on a cold carrier names no trunk", dsd_rxid_dmr_trunk_named(state),
                     DSD_RXID_DMR_TRUNK_NONE);
    rc |= expect_int("capmax 0xf on a cold carrier notes nothing", (long)(id->valid & ~DSD_RXID_ACCESS), 0);
    slco_opcode15(opts, state, 0x6C7, 4); // a rest field the Capacity Plus reading would take
    rc |= expect_int("non-motorola 0xf names no rest lsn", (long)(id->valid & DSD_RXID_DMR_REST_LSN), 0);

    slco_sys_parms_code(opts, state, 3, SYSCODE_SMALL_2_27, 0);
    const uint32_t valid = id->valid;
    dsd_rxid_mark_stale(state);
    slco_opcode15(opts, state, 0x6C7, 0);
    rc |=
        expect_int("capmax 0xf after a stale tier iii record keeps the trunk", id->dmr_trunk, DSD_RXID_DMR_TRUNK_TIER3);
    rc |= expect_int("capmax 0xf after a stale tier iii record keeps the parts", (long)id->valid, (long)valid);
    rc |= expect_int("capmax 0xf after a stale tier iii record names no cap+ brand",
                     strcmp(id->dmr_brand, "Capacity Plus") != 0, 1);

    // The same message with Motorola's byte is Capacity Plus on a stale record, as before.
    slco_opcode15(opts, state, 0x100, 4);
    rc |= expect_int("motorola 0xf after a stale record is cap+", id->dmr_trunk, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);
    clear_record(state);
    return rc;
}

/* The reporter's Motorola Capacity Max control channel (issue #40), each CSBK as received: RAS-masked, so they fail
   the standard CRC. FID 0x10 and FID 0x00 C_ALOHA name SYS 2101 (Large, raw network 1, site 1; partition A, then AB);
   the C_BCAST names adjacent SYS 2104 (raw site 4) on LPCN 38. Its C_SYS_PARMS short LC passes Hamming and CRC-8. */
static const uint8_t k_capmax_aloha[12] = {0x99, 0x10, 0x09, 0x00, 0xF6, 0x84, 0x05, 0x00, 0x00, 0x00, 0x16, 0xA3};
static const uint8_t k_capmax_aloha_fid0[12] = {0x99, 0x00, 0x09, 0x00, 0xF6, 0x84, 0x07, 0x00, 0x00, 0x00, 0x00, 0xC8};
static const uint8_t k_capmax_adjacent[12] = {0xA8, 0x00, 0x34, 0x20, 0x96, 0x84, 0x07, 0xC0, 0x00, 0x26, 0xC1, 0x17};
static const uint8_t k_capmax_sys_parms[5] = {0x28, 0x40, 0x60, 0x0F, 0x20};
/* The same CSBKs with one bit of their check field changed: neither the standard CRC nor the RAS keyed check under the
   default key matches, as on a RAS system with its own key, so only -F decodes them. */
static const uint8_t k_capmax_aloha_miss[12] = {0x99, 0x10, 0x09, 0x00, 0xF6, 0x84, 0x05, 0x00, 0x00, 0x00, 0x16, 0xA2};
static const uint8_t k_capmax_aloha_fid0_miss[12] = {0x99, 0x00, 0x09, 0x00, 0xF6, 0x84,
                                                     0x07, 0x00, 0x00, 0x00, 0x00, 0xC9};
static const uint8_t k_capmax_adjacent_miss[12] = {0xA8, 0x00, 0x34, 0x20, 0x96, 0x84,
                                                   0x07, 0xC0, 0x00, 0x26, 0xC1, 0x16};

static char g_log[8192];

static int
log_begin(dsd_test_capture_stderr* cap) {
    g_log[0] = '\0';
    return dsd_test_capture_stderr_begin(cap, "dmr_t3_capmax");
}

static int
log_end(dsd_test_capture_stderr* cap) {
    (void)dsd_test_capture_stderr_end(cap);
    return dsd_test_capture_stderr_read(cap, g_log, sizeof(g_log));
}

static int
expect_log(const char* tag, const char* want) {
    if (strstr(g_log, want) == NULL) {
        DSD_FPRINTF(stderr, "%s: '%s' not in log:\n%s\n", tag, want, g_log);
        return 1;
    }
    return 0;
}

/* @p bytes straight to dmr_cspdu() as one that passed the burst's gate, the current slot flagged @p crc_flags (0 is a
   CRC that matched), its printout in g_log. The bits are left in @p bits for the caller to check. */
static int
csbk_send_bits(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], uint8_t crc_flags, uint8_t bits[196]) {
    uint8_t pdu[24];
    DSD_MEMSET(pdu, 0, sizeof(pdu));
    DSD_MEMCPY(pdu, bytes, 12U);
    DSD_MEMSET(bits, 0, 196U);
    (void)dsd_unpack_bytes_to_bits(bytes, 12U, bits, 196U, 12U);
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    const int slot = state->currentslot & 1;
    state->event_crc_invalid[slot] = crc_flags;
    dmr_cspdu(opts, state, bits, pdu, 1U, 0U);
    state->event_crc_invalid[slot] = 0;
    return log_end(&cap);
}

static int
csbk_send(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], uint8_t crc_flags) {
    uint8_t bits[196];
    return csbk_send_bits(opts, state, bytes, crc_flags, bits);
}

/* @p bytes as a BPTC CSBK burst through the burst handler, sent by @p origin (its sync word's sender), with the RAS
   reserved-bit marker when @p ras: a CSBK that fails the standard CRC is then a RAS signature, which -F accepts. */
static int
csbk_burst_from(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], int ras, dmr_burst_origin origin) {
    static const uint8_t k_ras_reserved[3] = {0, 0, 1};
    static const uint8_t k_no_reserved[3] = {0, 0, 0};
    uint8_t bits[96];
    uint8_t info[196];
    (void)dsd_unpack_bytes_to_bits(bytes, 12U, bits, sizeof(bits), 12U);
    dmr_test_encode_bptc_196x96(bits, ras ? k_ras_reserved : k_no_reserved, info);
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    dmr_data_burst_handler_origin(opts, state, info, 0x03, NULL, origin);
    return log_end(&cap);
}

/* csbk_burst_from() with no sync naming the sender. */
static int
csbk_burst(dsd_opts* opts, dsd_state* state, const uint8_t bytes[12], int ras) {
    return csbk_burst_from(opts, state, bytes, ras, DMR_BURST_ORIGIN_UNKNOWN);
}

/* @p bytes with its CRC-16 recomputed against the CSBK mask, so it passes the standard check. */
static void
with_valid_crc(const uint8_t bytes[12], uint8_t out[12]) {
    uint8_t bits[96];
    DSD_MEMCPY(out, bytes, 12U);
    /* The CRC covers the first 80 bits, which out copies from bytes unchanged. */
    (void)dsd_unpack_bytes_to_bits(bytes, 12U, bits, sizeof(bits), 12U);
    const uint16_t crc = (uint16_t)(ComputeCrcCCITT(bits) ^ 0xA5A5U);
    out[10] = (uint8_t)(crc >> 8);
    out[11] = (uint8_t)(crc & 0xFFU);
}

/* The reporter's short LC: its 28 data bits, the harness adding the CRC-8. */
static int
slco_send_bytes(dsd_opts* opts, dsd_state* state, const uint8_t bytes[5], int slco) {
    uint8_t bits[40];
    uint8_t payload[28];
    (void)dsd_unpack_bytes_to_bits(bytes, 5U, bits, sizeof(bits), 5U);
    DSD_MEMCPY(payload, bits, sizeof(payload));
    put_bits(payload, 0, (uint32_t)slco, 4);
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    slco_send(opts, state, payload, 0);
    return log_end(&cap);
}

static int
capmax_recognised(const dsd_state* state) {
    return dsd_rxid_dmr_t3_is_capmax(state, 2U, 1U);
}

/* A fresh carrier, relaxed CRC as given, RAS evidence of @p signatures bursts, slot 2 current and slot 1 flagged failed
   (only the current slot's flags count). */
static void
gate_setup(dsd_opts* opts, dsd_state* state, int relaxed, uint8_t signatures) {
    clear_record(state);
    dsd_opts_set_relaxed_crc(opts, relaxed);
    state->dmr_ras_signatures = signatures;
    state->currentslot = 1;
    state->event_crc_invalid[0] = DSD_CRC_FAILED;
}

static void
gate_teardown(dsd_opts* opts, dsd_state* state) {
    dsd_opts_set_relaxed_crc(opts, 0);
    state->event_crc_invalid[0] = 0;
    state->currentslot = 0;
    state->input_interrupted = 0;
    state->frame_dispatch_active = 0;
    state->frame_dispatch_carrier_seq = 0;
}

typedef struct {
    const char* tag;
    int relaxed;
    uint8_t signatures;
    uint8_t crc_flags;
    int interrupted;
    int dispatch;    /* 0 none, 1 inside a frame dispatch, 2 one read across a carrier boundary */
    int first_block; /* an MBC header (last-block bit clear), not a single CSBK */
    int want;
} capmax_gate_case;

/* D3: only a single Motorola C_ALOHA (never an MBC header) that passed its CRC, or one -F accepted as RAS on a carrier
   whose RAS is confirmed and read whole from it, recognises Capacity Max; a RAS acceptance names no site. */
static int
test_capmax_recognition_gate(dsd_opts* opts, dsd_state* state) {
    static const capmax_gate_case cases[] = {
        {"ras accepted", 1, 2, DSD_CRC_RAS_UNVERIFIED, 0, 0, 0, 1},
        {"ras inside a dispatch", 1, 2, DSD_CRC_RAS_UNVERIFIED, 0, 1, 0, 1},
        {"ras without -F", 0, 2, DSD_CRC_RAS_UNVERIFIED, 0, 0, 0, 0},
        {"ras with one signature", 1, 1, DSD_CRC_RAS_UNVERIFIED, 0, 0, 0, 0},
        {"ras and failed", 1, 2, DSD_CRC_RAS_UNVERIFIED | DSD_CRC_FAILED, 0, 0, 0, 0},
        {"failed", 1, 2, DSD_CRC_FAILED, 0, 0, 0, 0},
        {"ras interrupted", 1, 2, DSD_CRC_RAS_UNVERIFIED, 1, 0, 0, 0},
        {"ras across a carrier boundary", 1, 2, DSD_CRC_RAS_UNVERIFIED, 0, 2, 0, 0},
        {"ras mbc header", 1, 2, DSD_CRC_RAS_UNVERIFIED, 0, 0, 1, 0},
        {"crc checked", 0, 0, 0, 0, 0, 0, 1},
        {"crc checked under -F", 1, 0, 0, 0, 0, 0, 1},
        {"crc checked mbc header", 0, 0, 0, 0, 0, 1, 0},
    };
    int rc = 0;
    set_dmrla(opts, 0, 0);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const capmax_gate_case* c = &cases[i];
        uint8_t bytes[12];
        DSD_MEMCPY(bytes, k_capmax_aloha, sizeof(bytes));
        if (c->first_block) {
            bytes[0] &= 0x7FU;
        }
        gate_setup(opts, state, c->relaxed, c->signatures);
        state->input_interrupted = c->interrupted;
        state->frame_dispatch_active = c->dispatch != 0;
        state->frame_dispatch_carrier_seq = state->carrier_seq + (c->dispatch == 2 ? 1U : 0U);
        rc |= csbk_send(opts, state, bytes, c->crc_flags);
        state->input_interrupted = 0;
        state->frame_dispatch_active = 0;
        rc |= expect_int(c->tag, capmax_recognised(state), c->want);
        if (c->want && c->crc_flags != 0U) {
            rc |= expect_int("ras recognition names no site", (long)(state->rx_id.valid & T3_SITE_PARTS), 0);
            rc |= expect_log("ras recognition line", "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: "
                                                     "2101; Capacity Max");
        }
        gate_teardown(opts, state);
    }

    // A standard C_ALOHA never recognises, even checked; a checked Capacity Max one notes the recognised site.
    gate_setup(opts, state, 0, 0);
    rc |= csbk_send(opts, state, k_capmax_aloha_fid0, 0U);
    rc |= expect_int("fid 0 aloha never recognises", capmax_recognised(state), 0);
    rc |= expect_log("fid 0 aloha standard", "C_ALOHA_SYS_PARMS: Large; Net ID: 2; Site ID: 2; Cat: AB; SYS: 2101;");
    uint8_t checked[12];
    with_valid_crc(k_capmax_aloha, checked);
    rc |= csbk_send(opts, state, checked, 0U);
    rc |= expect_int("checked aloha recognises", capmax_recognised(state), 1);
    rc |= expect_text("checked aloha text", state->rx_id.dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    gate_teardown(opts, state);

    // The same through the burst handler: a CSBK whose CRC passes recognises without -F.
    clear_record(state);
    rc |= csbk_burst(opts, state, checked, 0);
    rc |= expect_int("checked aloha burst recognises", capmax_recognised(state), 1);
    rc |= expect_log("checked aloha burst line",
                     "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: 2101; Capacity Max");
    clear_record(state);
    return rc;
}

/* The reporter's start-up through the burst handler, strict CRC: its CSBKs carry the RAS keyed check under the default
   key, so the first Motorola C_ALOHA is a checked one and recognises the network at once, noting the site as sent (raw
   network 1, site 1). Nothing is a RAS acceptance. */
static int
test_capmax_startup_keyed(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    set_dmrla(opts, 0, 0);
    clear_record(state);
    state->currentslot = 0;

    rc |= csbk_burst(opts, state, k_capmax_aloha, 1);
    rc |= expect_log("keyed first aloha",
                     "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: 2101; Capacity Max");
    rc |= expect_int("keyed first aloha recognised", capmax_recognised(state), 1);
    rc |= expect_int("keyed first aloha not ras", strstr(g_log, "-RAS") == NULL && strstr(g_log, "CRC ERR") == NULL, 1);
    rc |= expect_int("keyed first aloha names the site", (long)(state->rx_id.valid & T3_SITE_PARTS), T3_SITE_PARTS);
    rc |= expect_text("keyed first aloha text", state->rx_id.dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    rc |= expect_text("keyed site parameters", state->dmr_site_parms, "TIII Large:1-1;2101; ");
    clear_record(state);
    return rc;
}

/* The same start-up under -F on a RAS system whose keyed check does not match the default key: the first RAS C_ALOHA
   comes before RAS is confirmed and reads standard, without the Capacity Max label, as does the adjacent site after it
   (which confirms RAS); the next C_ALOHA recognises the network, and from then on its site and neighbours read raw, and
   its C_ALOHA lines, a FID 0 one included, name Capacity Max. RAS acceptances name no site. */
static int
test_capmax_startup_order(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    set_dmrla(opts, 0, 0);
    clear_record(state);
    dsd_opts_set_relaxed_crc(opts, 1);
    state->currentslot = 0;

    rc |= csbk_burst(opts, state, k_capmax_aloha_miss, 1);
    rc |= expect_log("startup first aloha", "C_ALOHA_SYS_PARMS: Large; Net ID: 2; Site ID: 2; Cat: A; SYS: 2101;");
    rc |= expect_int("startup first aloha has no capmax label", strstr(g_log, "Capacity Max") == NULL, 1);
    rc |= expect_text("startup first site parameters", state->dmr_site_parms, "TIII Large:2-2;2101; ");
    rc |= expect_int("startup first aloha not recognised", capmax_recognised(state), 0);
    rc |= csbk_burst(opts, state, k_capmax_adjacent_miss, 1);
    rc |= expect_log("startup adjacent before", "Large; Net ID: 2; Site ID: 5; SYS: 2104;");
    rc |= expect_int("startup ras confirmed", dmr_ras_confirmed(state), 1);
    rc |= csbk_burst(opts, state, k_capmax_aloha_miss, 1);
    rc |= expect_log("startup recognised aloha",
                     "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: 2101; Capacity Max");
    rc |= expect_text("startup recognised site parameters", state->dmr_site_parms, "TIII Large:1-1;2101; ");
    rc |= expect_int("startup recognised", capmax_recognised(state), 1);
    rc |= csbk_burst(opts, state, k_capmax_adjacent_miss, 1);
    rc |= expect_log("startup adjacent after", "Large; Net ID: 1; Site ID: 4; SYS: 2104;");
    rc |= csbk_burst(opts, state, k_capmax_aloha_fid0_miss, 1);
    rc |=
        expect_log("startup fid 0 aloha after", "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: AB; SYS: 2101;");
    rc |= expect_log("startup fid 0 aloha after label", "SYS: 2101; Capacity Max");
    rc |= expect_int("startup ras names no site", (long)(state->rx_id.valid & T3_SITE_PARTS), 0);

    dsd_opts_set_relaxed_crc(opts, 0);
    clear_record(state);
    return rc;
}

/* Recognises the reporter's network from a RAS acceptance, which notes the mark alone. */
static void
recognise_by_ras(dsd_opts* opts, dsd_state* state) {
    dsd_opts_set_relaxed_crc(opts, 1);
    state->dmr_ras_signatures = 2;
    (void)csbk_send(opts, state, k_capmax_aloha, DSD_CRC_RAS_UNVERIFIED);
    dsd_opts_set_relaxed_crc(opts, 0);
}

/* The checked short LC writes the text as the network numbers it: standard before recognition, raw after, the record's
   raw parts and epoch the same. C/P_SYS_PARMS and a FID 0 C_ALOHA after recognition read raw too. */
static int
test_capmax_short_lc(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    uint8_t crc_bits[44];
    DSD_MEMSET(crc_bits, 0, sizeof(crc_bits));
    (void)dsd_unpack_bytes_to_bits(k_capmax_sys_parms, 5U, crc_bits, sizeof(crc_bits), 5U);
    for (size_t i = 36; i < sizeof(crc_bits); ++i) {
        crc_bits[i] = 0;
    }
    rc |= expect_int("reporter short lc passes its crc-8", crc8_ok(crc_bits, 36) ? 1 : 0, 1);

    set_dmrla(opts, 0, 0);
    clear_record(state);
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_text("short lc before text", id->dmr_site_text, "TIII Large" DOT "Net 2" DOT "Site 2" DOT "SYS 2101");
    rc |= expect_log("short lc before line", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    const uint32_t epoch = id->epoch;

    recognise_by_ras(opts, state);
    rc |= expect_int("short lc recognised", capmax_recognised(state), 1);
    rc |= expect_text("recognition re-renders nothing", id->dmr_site_text,
                      "TIII Large" DOT "Net 2" DOT "Site 2" DOT "SYS 2101");
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_text("short lc after text", id->dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    rc |= expect_log("short lc after line", "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");
    rc |= expect_text("short lc after site parameters", state->dmr_site_parms, "TIII Large:1-1;2101; ");
    rc |= expect_int("short lc raw net", id->dmr_net, 1);
    rc |= expect_int("short lc raw site", id->dmr_site, 1);
    rc |= expect_int("short lc raw model", id->dmr_t3_model, 2);
    rc |= expect_int("short lc same site keeps the epoch", (long)id->epoch, (long)epoch);

    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 3);
    rc |= expect_log("p_sys_parms after line", "SLC_P_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");
    rc |= expect_text("p_sys_parms after text", id->dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    uint8_t fid0[12];
    with_valid_crc(k_capmax_aloha_fid0, fid0);
    rc |= csbk_send(opts, state, fid0, 0U);
    rc |= expect_log("fid 0 aloha after line",
                     "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: AB; SYS: 2101; Capacity Max");
    rc |= expect_text("fid 0 aloha after text", id->dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    clear_record(state);
    return rc;
}

/* @p bytes with BParms1 (bits 21..34) set to the system code @p code. */
static void
adjacent_with_code(uint8_t out[12], uint16_t code) {
    uint8_t bits[96];
    (void)dsd_unpack_bytes_to_bits(k_capmax_adjacent, 12U, bits, sizeof(bits), 12U);
    put_bits(bits, 21, code, 14);
    for (size_t i = 0; i < 12U; ++i) {
        out[i] = (uint8_t)convert_bits_into_output(&bits[i * 8U], 8U);
    }
}

/* C_BCAST adjacent site: its own code's fields, read without writing the caller's bits, numbered as that code's network
   is: raw for a neighbour of the recognised network, standard for any other. */
static int
test_capmax_adjacent(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    uint8_t bits[196];
    uint8_t before[196];
    set_dmrla(opts, 0, 0);
    clear_record(state);
    rc |= csbk_send(opts, state, k_capmax_adjacent, 0U);
    rc |= expect_log("adjacent standard", "Large; Net ID: 2; Site ID: 5; SYS: 2104;");

    recognise_by_ras(opts, state);
    rc |= csbk_send_bits(opts, state, k_capmax_adjacent, 0U, bits);
    rc |= expect_log("adjacent recognised", "Large; Net ID: 1; Site ID: 4; SYS: 2104;");
    DSD_MEMSET(before, 0, sizeof(before));
    (void)dsd_unpack_bytes_to_bits(k_capmax_adjacent, 12U, before, sizeof(before), 12U);
    rc |= expect_int("adjacent leaves the caller's bits", memcmp(bits, before, sizeof(bits)) == 0, 1);

    uint8_t other[12];
    adjacent_with_code(other, (uint16_t)SYSCODE_SMALL_2_27);
    rc |= csbk_send(opts, state, other, 0U);
    rc |= expect_log("adjacent other model", "Small; Net ID: 3; Site ID: 28; SYS: 105B;");
    adjacent_with_code(other, 0x2204U);
    rc |= csbk_send(opts, state, other, 0U);
    rc |= expect_log("adjacent other network", "Large; Net ID: 3; Site ID: 5; SYS: 2204;");
    clear_record(state);
    return rc;
}

/* D2 and D5: -D never splits a recognised Capacity Max site; on a standard network -D of the SITE width or more makes
   the whole SITE the area, with site 0 in it. */
static int
test_capmax_dmrla(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    const dsd_received_identity* id = &state->rx_id;
    uint8_t checked[12];
    with_valid_crc(k_capmax_aloha, checked);
    set_dmrla(opts, 1, 3);
    clear_record(state);
    rc |= csbk_send(opts, state, checked, 0U);
    rc |= expect_text("capmax -D 3 text", id->dmr_site_text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101");
    rc |= expect_text("capmax -D 3 site parameters", state->dmr_site_parms, "TIII Large:1-1;2101; ");

    clear_record(state);
    aloha_code(opts, state, 0, (5 << 3) | 1, 1); // Tiny, network 5, site 1
    rc |= expect_text("tiny -D 3 text", id->dmr_site_text, "TIII Tiny" DOT "Net 6" DOT "Site 2.1" DOT "SYS 0029");
    rc |= expect_text("tiny -D 3 site parameters", state->dmr_site_parms, "TIII Tiny:6-2.1;0029; ");
    set_dmrla(opts, 1, 5);
    clear_record(state);
    aloha_code(opts, state, 0, SYSCODE_SMALL_2_27, 1);
    rc |= expect_text("small -D 5 site parameters", state->dmr_site_parms, "TIII Small:3-28.1;105B; ");
    set_dmrla(opts, 1, 0);
    clear_record(state);
    return rc;
}

/* Made-up system codes: Large network 1 site 2, Large network 3 site 1, and Small network 1 site 1 (another model with
   the same raw network as SYS 2101). */
enum { SYSCODE_LARGE_1_2 = 0x2102, SYSCODE_LARGE_3_1 = 0x2301, SYSCODE_SMALL_1_1 = 0x1021 };

static const char k_capmax_2101[] = "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 1" DOT "SYS 2101";
static const char k_standard_2101[] = "TIII Large" DOT "Net 2" DOT "Site 2" DOT "SYS 2101";

/* A RAS signature burst on slot @p slot from @p origin: a made-up group preamble CSBK whose CRC is one bit off, with the
   RAS reserved-bit marker. Strict CRC decodes nothing of it. */
static int
ras_signature(dsd_opts* opts, dsd_state* state, int slot, dmr_burst_origin origin) {
    static const uint8_t k_preamble[12] = {0xBD, 0x00, 0x80, 0x00, 0x00, 0x00, 0x07, 0x00, 0x01, 0x2C, 0x00, 0x00};
    uint8_t bytes[12];
    with_valid_crc(k_preamble, bytes);
    bytes[11] ^= 0x01U;
    const int current = state->currentslot;
    state->currentslot = slot;
    const int rc = csbk_burst_from(opts, state, bytes, 1, origin);
    state->currentslot = current;
    return rc;
}

/* Two base-station signatures, one on each slot. */
static int
bs_signatures(dsd_opts* opts, dsd_state* state) {
    int rc = ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    return rc;
}

/* A checked short LC @p slco naming @p code, its printout in g_log. */
static int
slco_code_log(dsd_opts* opts, dsd_state* state, int slco, int code) {
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    slco_sys_parms_code(opts, state, slco, code, 0);
    return log_end(&cap);
}

/* The short LC 0xF without Motorola's byte says why it is not read: bits 4..11 (6C of the Capacity Max channel 0x6C7),
   not the channel number. */
static int
test_opcode15_diagnostic(dsd_opts* opts, dsd_state* state) {
    dsd_test_capture_stderr cap;
    clear_record(state);
    if (log_begin(&cap) != 0) {
        return 1;
    }
    slco_opcode15(opts, state, 0x6C7, 0);
    int rc = log_end(&cap);
    rc |= expect_log("opcode 15 without the signature says why", "SLCO 15 (bits 4..11 6C, no Capacity Plus signature");
    rc |=
        expect_int("opcode 15 diagnostic prints no capacity plus site", strstr(g_log, "Capacity Plus Site") == NULL, 1);
    clear_record(state);
    return rc;
}

/* A fresh strict carrier with no -D, the search running so its notes can be read. */
static void
numbering_setup(dsd_opts* opts, dsd_state* state) {
    clear_record(state);
    dsd_opts_set_relaxed_crc(opts, 0);
    set_dmrla(opts, 0, 0);
    state->currentslot = 0;
    g_search_running = 1;
    g_notes = 0;
    DSD_MEMSET(&g_note, 0, sizeof(g_note));
}

/* The four places a serving-site message writes agree on @p text (with @p parms the site parameters): the received
   identity's site text, the search note, the site parameters and, for Capacity Max, the marker. */
static int
expect_site_everywhere(const char* tag, const dsd_state* state, const char* text, const char* parms, int capmax) {
    int rc = 0;
    char t[96];
    DSD_SNPRINTF(t, sizeof(t), "%s text", tag);
    rc |= expect_text(t, state->rx_id.dmr_site_text, text);
    DSD_SNPRINTF(t, sizeof(t), "%s note", tag);
    rc |= expect_text(t, g_note.text, text);
    DSD_SNPRINTF(t, sizeof(t), "%s site parameters", tag);
    rc |= expect_text(t, state->dmr_site_parms, parms);
    DSD_SNPRINTF(t, sizeof(t), "%s marker", tag);
    rc |= expect_int(t, capmax_recognised(state), capmax);
    return rc;
}

/* Under strict CRC, two base-station RAS signatures and then a checked serving-site message (C_SYS_PARMS, P_SYS_PARMS
   or a FID 0x00 C_ALOHA from a BS burst) recognise SYS 2101 as Capacity Max: the line, the site parameters, the
   received identity and the search note all read it raw. */
static int
test_numbering_serving_site_messages(dsd_opts* opts, dsd_state* state) {
    static const char* const lines[3] = {
        "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;", "SLC_P_SYS_PARMS: Large; Net ID: 1; Site ID: 1;",
        "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: AB; SYS: 2101; Capacity Max"};
    int rc = 0;
    uint8_t fid0[12];
    with_valid_crc(k_capmax_aloha_fid0, fid0);
    for (int m = 0; m < 3; ++m) {
        numbering_setup(opts, state);
        rc |= bs_signatures(opts, state);
        rc |= expect_int("numbering: general ras confirmed", dmr_ras_confirmed(state), 1);
        rc |= expect_int("numbering: signatures note nothing", g_notes, 0);
        if (m < 2) {
            rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, m + 2);
        } else {
            rc |= csbk_burst_from(opts, state, fid0, 0, DMR_BURST_ORIGIN_BS);
        }
        rc |= expect_log("numbering: line", lines[m]);
        rc |= expect_int("numbering: notes once", g_notes, 1);
        rc |= expect_site_everywhere("numbering", state, k_capmax_2101, "TIII Large:1-1;2101; ", 1);
    }
    return rc;
}

/* One signature reads standard everywhere; the second alone notes and changes nothing; the next short LC recognises. */
static int
test_numbering_one_then_two(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 3);
    rc |= expect_log("one signature: line", "SLC_P_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_site_everywhere("one signature", state, k_standard_2101, "TIII Large:2-2;2101; ", 0);
    g_notes = 0;
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("second signature notes nothing", g_notes, 0);
    rc |= expect_site_everywhere("second signature alone", state, k_standard_2101, "TIII Large:2-2;2101; ", 0);
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 3);
    rc |= expect_log("then the short lc: line", "SLC_P_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");
    rc |= expect_site_everywhere("then the short lc", state, k_capmax_2101, "TIII Large:1-1;2101; ", 1);
    return rc;
}

typedef struct {
    const char* tag;
    dmr_burst_origin origin[2];
    int slot[2];
    int want;
} numbering_origin_case;

/* Only base-station signatures count, on either slot; every signature still counts for the general RAS state. */
static int
test_numbering_origins(dsd_opts* opts, dsd_state* state) {
    static const numbering_origin_case cases[] = {
        {"bs on alternating slots", {DMR_BURST_ORIGIN_BS, DMR_BURST_ORIGIN_BS}, {1, 0}, 1},
        {"bs on one slot", {DMR_BURST_ORIGIN_BS, DMR_BURST_ORIGIN_BS}, {1, 1}, 1},
        {"ms", {DMR_BURST_ORIGIN_MS, DMR_BURST_ORIGIN_MS}, {0, 1}, 0},
        {"direct", {DMR_BURST_ORIGIN_DIRECT_TS1, DMR_BURST_ORIGIN_DIRECT_TS2}, {0, 1}, 0},
        {"unknown", {DMR_BURST_ORIGIN_UNKNOWN, DMR_BURST_ORIGIN_UNKNOWN}, {0, 1}, 0},
        {"bs and ms", {DMR_BURST_ORIGIN_BS, DMR_BURST_ORIGIN_MS}, {0, 1}, 0},
        {"direct and bs", {DMR_BURST_ORIGIN_DIRECT_TS1, DMR_BURST_ORIGIN_BS}, {0, 1}, 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const numbering_origin_case* c = &cases[i];
        numbering_setup(opts, state);
        rc |= ras_signature(opts, state, c->slot[0], c->origin[0]);
        rc |= ras_signature(opts, state, c->slot[1], c->origin[1]);
        rc |= expect_int(c->tag, dmr_ras_confirmed(state), 1);
        rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
        rc |= expect_int(c->tag, capmax_recognised(state), c->want);
    }
    return rc;
}

/* A checked FID 0x00 C_ALOHA recognises only from a base station's burst: one an MS, a direct-mode or an unknown
   sender sent reads standard (it still names the site, as before). */
static int
test_numbering_aloha_origin(dsd_opts* opts, dsd_state* state) {
    static const dmr_burst_origin others[3] = {DMR_BURST_ORIGIN_MS, DMR_BURST_ORIGIN_DIRECT_TS1,
                                               DMR_BURST_ORIGIN_UNKNOWN};
    int rc = 0;
    uint8_t fid0[12];
    with_valid_crc(k_capmax_aloha_fid0, fid0);
    for (int i = 0; i < 3; ++i) {
        numbering_setup(opts, state);
        rc |= bs_signatures(opts, state);
        rc |= csbk_burst_from(opts, state, fid0, 0, others[i]);
        rc |= expect_log("non-bs aloha line", "C_ALOHA_SYS_PARMS: Large; Net ID: 2; Site ID: 2; Cat: AB; SYS: 2101;");
        rc |= expect_site_everywhere("non-bs aloha", state, k_standard_2101, "TIII Large:2-2;2101; ", 0);
    }
    return rc;
}

/* A record that contradicts the pairing clears the numbering evidence alone: the RAS indicator stays, the general count
   stays confirmed (no second announcement), and -F still accepts the next RAS CSBK. */
static int
test_numbering_conflict_keeps_general_ras(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= expect_log("conflict: the announcement", "DMR RAS (Restricted Access to System) detected");
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_int("conflict: no marker", capmax_recognised(state), 0);
    rc |= expect_int("conflict: numbering cleared", state->dmr_ras_numbering.signatures, 0);
    rc |= expect_int("conflict: general ras stays", dmr_ras_confirmed(state), 1);
    rc |= expect_int("conflict: indicator stays", (long)(state->rx_id.valid & DSD_RXID_DMR_RAS), DSD_RXID_DMR_RAS);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("conflict: no second announcement", strstr(g_log, "Restricted Access") == NULL, 1);
    dsd_opts_set_relaxed_crc(opts, 1);
    rc |= csbk_burst(opts, state, k_capmax_aloha_miss, 1);
    dsd_opts_set_relaxed_crc(opts, 0);
    rc |= expect_log("conflict: -F accepts it as RAS", "-RAS");
    rc |=
        expect_log("conflict: -F still accepts", "C_ALOHA_SYS_PARMS: Large; Net ID: 1; Site ID: 1; Cat: A; SYS: 2101;");
    rc |= expect_int("conflict: -F acceptance still recognises", capmax_recognised(state), 1);
    return rc;
}

/* Whether the record holds the Capacity Max marker for the network of system code @p code. */
static int
code_is_capmax(const dsd_state* state, int code) {
    static const int k_site_bits[4] = {3, 5, 8, 10};
    const int model = (code >> 12) & 3;
    const int net = (code & 0xFFF) >> k_site_bits[model];
    return dsd_rxid_dmr_t3_is_capmax(state, (uint8_t)model, (uint16_t)net);
}

/* After a conflict, @p code repeated reads standard (@p standard_line), and two new signatures then recognise it. */
static int
expect_repeat_then_recognise(dsd_opts* opts, dsd_state* state, const char* tag, int code, const char* standard_line,
                             const char* capmax_line) {
    int rc = slco_code_log(opts, state, 2, code);
    rc |= expect_log(tag, standard_line);
    rc |= expect_int(tag, code_is_capmax(state, code), 0);
    rc |= bs_signatures(opts, state);
    rc |= slco_code_log(opts, state, 2, code);
    rc |= expect_log(tag, capmax_line);
    rc |= expect_int(tag, code_is_capmax(state, code), 1);
    return rc;
}

/* An identity change between the signatures and the site message (another trunking system noted, another protocol in
   between) leaves no marker, also on the immediate repeat of the new code; two new signatures then recognise. */
static int
test_numbering_epoch_moves(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= bs_signatures(opts, state);
    dsd_rxid_note_sync(state, DSD_SYNC_NXDN_POS);
    dsd_rxid_note_sync(state, DSD_SYNC_DMR_BS_DATA_POS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("protocol change: standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("protocol change: no marker", capmax_recognised(state), 0);
    rc |= expect_repeat_then_recognise(opts, state, "protocol change: repeat", 0x2101,
                                       "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;",
                                       "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");

    // The same with signatures heard before the record named any network.
    numbering_setup(opts, state);
    rc |= bs_signatures(opts, state);
    dsd_rxid_note_sync(state, DSD_SYNC_NXDN_POS);
    dsd_rxid_note_sync(state, DSD_SYNC_DMR_BS_DATA_POS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("protocol change before a network: standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("protocol change before a network: no marker", capmax_recognised(state), 0);
    rc |= expect_repeat_then_recognise(opts, state, "protocol change before a network: repeat", 0x2101,
                                       "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;",
                                       "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");

    numbering_setup(opts, state);
    rc |= bs_signatures(opts, state);
    slco_con_plus(opts, state, 0xA, 3, 5);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("another system: standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("another system: no marker", capmax_recognised(state), 0);
    rc |= expect_repeat_then_recognise(opts, state, "another system: repeat", 0x2101,
                                       "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;",
                                       "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");
    return rc;
}

/* What the record holds that contradicts the pairing: Capacity Plus checked parts, a Tier III code of another network
   (another NET, or another model with the same raw NET) or a Capacity Max marker of another network, noted alone by a
   RAS-accepted C_ALOHA before or after the signatures. None recognises; each clears the numbering evidence; the
   conflicting code repeated stays standard. */
static int
test_numbering_contrary_records(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= bs_signatures(opts, state);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_int("cap+ record: no marker", capmax_recognised(state), 0);
    rc |= expect_int("cap+ record: cleared", state->dmr_ras_numbering.signatures, 0);
    rc |= expect_repeat_then_recognise(opts, state, "cap+ record: repeat", 0x2101,
                                       "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;",
                                       "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");

    static const int others[2] = {SYSCODE_LARGE_3_1, SYSCODE_SMALL_1_1};
    static const char* const other_lines[2][2] = {
        {"SLC_C_SYS_PARMS: Large; Net ID: 4; Site ID: 2;", "SLC_C_SYS_PARMS: Large; Net ID: 3; Site ID: 1;"},
        {"SLC_C_SYS_PARMS: Small; Net ID: 2; Site ID: 2;", "SLC_C_SYS_PARMS: Small; Net ID: 1; Site ID: 1;"},
    };
    for (int i = 0; i < 2; ++i) {
        numbering_setup(opts, state);
        rc |= slco_code_log(opts, state, 2, 0x2101);
        rc |= bs_signatures(opts, state);
        rc |= slco_code_log(opts, state, 2, others[i]);
        rc |= expect_log("other network code: standard", other_lines[i][0]);
        rc |= expect_int("other network code: cleared", state->dmr_ras_numbering.signatures, 0);
        rc |= expect_repeat_then_recognise(opts, state, "other network code: repeat", others[i], other_lines[i][0],
                                           other_lines[i][1]);
    }

    for (int order = 0; order < 2; ++order) {
        numbering_setup(opts, state);
        if (order == 0) {
            recognise_by_ras(opts, state);
            rc |= bs_signatures(opts, state);
        } else {
            rc |= bs_signatures(opts, state);
            recognise_by_ras(opts, state);
        }
        rc |= expect_int("marker of another network: held", capmax_recognised(state), 1);
        rc |= slco_code_log(opts, state, 2, SYSCODE_LARGE_3_1);
        rc |= expect_log("marker of another network: standard", "SLC_C_SYS_PARMS: Large; Net ID: 4; Site ID: 2;");
        rc |= expect_int("marker of another network: no marker", dsd_rxid_dmr_t3_is_capmax(state, 2U, 3U), 0);
        rc |= expect_int("marker of another network: cleared", state->dmr_ras_numbering.signatures, 0);
    }
    return rc;
}

/* Another site of the same network is no contradiction, whichever side of the site change the signatures fall. */
static int
test_numbering_same_network_site_change(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    rc |= slco_code_log(opts, state, 3, 0x2101);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 3, SYSCODE_LARGE_1_2);
    rc |= expect_log("site change: one signature reads standard", "SLC_P_SYS_PARMS: Large; Net ID: 2; Site ID: 3;");
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 3, SYSCODE_LARGE_1_2);
    rc |= expect_log("site change: recognised", "SLC_P_SYS_PARMS: Large; Net ID: 1; Site ID: 2;");
    rc |= expect_site_everywhere("site change", state,
                                 "TIII Large" DOT "Capacity Max" DOT "Net 1" DOT "Site 2" DOT "SYS 2102",
                                 "TIII Large:1-2;2102; ", 1);
    return rc;
}

/* Every checked Tier III code moves the numbering evidence's binding along or clears it (dmr_ras_numbering_note_site()).
   A signature heard before any network was named binds to the first network then named, and another site of it keeps
   the count (made-up codes: Large network 3, sites 7 and 8). Evidence bound to a network does not survive another
   trunking system coming between, though a checked code that does not run the recognition (a Hytera FID 0x68 C_ALOHA)
   names the network again before its next serving-site message. */
static int
test_numbering_binding_follows_checked_codes(dsd_opts* opts, dsd_state* state) {
    enum { SYSCODE_LARGE_3_7 = 0x2307, SYSCODE_LARGE_3_8 = 0x2308 };

    int rc = 0;
    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, SYSCODE_LARGE_3_7);
    rc |= expect_log("first network: one signature reads standard", "SLC_C_SYS_PARMS: Large; Net ID: 4; Site ID: 8;");
    rc |= slco_code_log(opts, state, 2, SYSCODE_LARGE_3_8);
    rc |= expect_log("first network: its other site reads standard", "SLC_C_SYS_PARMS: Large; Net ID: 4; Site ID: 9;");
    rc |= expect_int("first network: the count stays", state->dmr_ras_numbering.signatures, 1);
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("first network: the second signature counts", state->dmr_ras_numbering.signatures, 2);
    rc |= slco_code_log(opts, state, 3, SYSCODE_LARGE_3_8);
    rc |= expect_log("first network: recognised", "SLC_P_SYS_PARMS: Large; Net ID: 3; Site ID: 8;");
    rc |= expect_int("first network: marker", code_is_capmax(state, SYSCODE_LARGE_3_8), 1);
    rc |= expect_text("first network: note", g_note.text,
                      "TIII Large" DOT "Capacity Max" DOT "Net 3" DOT "Site 8" DOT "SYS 2308");
    rc |= expect_text("first network: site parameters", state->dmr_site_parms, "TIII Large:3-8;2308; ");

    numbering_setup(opts, state);
    rc |= slco_code_log(opts, state, 2, SYSCODE_LARGE_3_7);
    rc |= bs_signatures(opts, state);
    slco_con_plus(opts, state, 0xA, 3, 5);
    aloha_code(opts, state, 0x68, SYSCODE_LARGE_3_7, 1);
    rc |= expect_int("system between: the hytera aloha names the network", code_is_capmax(state, SYSCODE_LARGE_3_7), 0);
    rc |= expect_int("system between: the evidence is cleared", state->dmr_ras_numbering.signatures, 0);
    rc |= slco_code_log(opts, state, 3, SYSCODE_LARGE_3_7);
    rc |= expect_log("system between: standard", "SLC_P_SYS_PARMS: Large; Net ID: 4; Site ID: 8;");
    rc |= expect_int("system between: no marker", code_is_capmax(state, SYSCODE_LARGE_3_7), 0);
    return rc;
}

/* A looped replay's wrap: the stream timeline moves (symbol_clock_epoch), and the first CACH after it, which the short
   LC assembler drops (dmr_cach()), goes by. */
static void
stream_wrap(dsd_opts* opts, dsd_state* state) {
    uint8_t cach[25];
    DSD_MEMSET(cach, 0, sizeof(cach));
    state->symbol_clock_epoch++;
    cach_next(opts, state, cach);
}

/* The numbering evidence is bound to the stream timeline: a looped replay's next pass repeats the same recorded bursts,
   so one signature before a wrap and the same burst after it are not two. A signature after the wrap starts the count
   again at 1, two signatures before it recognise nothing after it, and a site note after it does not re-stamp a count
   gathered before it (a checked code that runs no recognition: a Hytera FID 0x68 C_ALOHA). */
static int
test_numbering_stream_timeline(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("first pass: one signature reads standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    stream_wrap(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("second pass: the same burst starts the count again", state->dmr_ras_numbering.signatures, 1);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("second pass: standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("second pass: no marker", code_is_capmax(state, 0x2101), 0);

    numbering_setup(opts, state);
    rc |= bs_signatures(opts, state);
    stream_wrap(opts, state);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("signatures before a wrap: standard", "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("signatures before a wrap: no marker", code_is_capmax(state, 0x2101), 0);

    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    stream_wrap(opts, state);
    aloha_code(opts, state, 0x68, 0x2101, 1);
    rc |= expect_int("a site after a wrap clears the count", state->dmr_ras_numbering.signatures, 0);

    // A wrap inside a signature burst: the timeline moved after the last CACH was handed over, so the burst may hold
    // dibits of two passes and counts for nothing; its CACH is then dropped, and whole bursts after it count again.
    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    state->symbol_clock_epoch++;
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("a burst straddling a wrap counts for nothing", state->dmr_ras_numbering.signatures, 0);
    uint8_t straddled_cach[25];
    DSD_MEMSET(straddled_cach, 0, sizeof(straddled_cach));
    cach_next(opts, state, straddled_cach);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("one whole signature after the straddle: standard",
                     "SLC_C_SYS_PARMS: Large; Net ID: 2; Site ID: 2;");
    rc |= expect_int("one whole signature after the straddle: no marker", code_is_capmax(state, 0x2101), 0);
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= slco_code_log(opts, state, 2, 0x2101);
    rc |= expect_log("two whole signatures after the straddle: raw", "SLC_C_SYS_PARMS: Large; Net ID: 1; Site ID: 1;");
    rc |= expect_int("two whole signatures after the straddle: marker", code_is_capmax(state, 0x2101), 1);
    return rc;
}

/* A C_BCAST adjacent site stays a lookup with -D 2: after the numbering evidence recognised the serving network, a
   neighbour of it reads raw and whole, one of another network standard and split. */
static int
test_numbering_adjacent(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    set_dmrla(opts, 1, 2);
    rc |= bs_signatures(opts, state);
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_int("adjacent: serving network recognised", capmax_recognised(state), 1);
    rc |= csbk_send(opts, state, k_capmax_adjacent, 0U);
    rc |= expect_log("adjacent: same network raw", "Large; Net ID: 1; Site ID: 4; SYS: 2104;");
    uint8_t other[12];
    adjacent_with_code(other, 0x2204U);
    rc |= csbk_send(opts, state, other, 0U);
    rc |= expect_log("adjacent: other network standard", "Large; Net ID: 3; Site ID: 1.5; SYS: 2204;");
    set_dmrla(opts, 0, 0);
    return rc;
}

/* The numbering evidence goes with the general RAS evidence (dmr_ras_reset(): a carrier change, a colour code change). */
static int
test_numbering_reset(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    numbering_setup(opts, state);
    rc |= bs_signatures(opts, state);
    dmr_ras_reset(state);
    rc |= expect_int("ras reset clears the numbering", state->dmr_ras_numbering.signatures, 0);
    state->dmr_color_code = 1U;
    rc |= bs_signatures(opts, state);
    dmr_ras_note_color_code(state, 2U);
    rc |= expect_int("colour change clears the numbering", state->dmr_ras_numbering.signatures, 0);
    state->dmr_color_code = 16U;
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_int("after the reset nothing recognises", capmax_recognised(state), 0);

    // Another reception (dsd_state::carrier_seq) between the signatures, or between them and the message, binds them
    // apart, whatever reset ran.
    numbering_setup(opts, state);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    state->carrier_seq++;
    rc |= ras_signature(opts, state, 1, DMR_BURST_ORIGIN_BS);
    rc |= expect_int("another reception restarts the count", state->dmr_ras_numbering.signatures, 1);
    rc |= ras_signature(opts, state, 0, DMR_BURST_ORIGIN_BS);
    state->carrier_seq++;
    rc |= slco_send_bytes(opts, state, k_capmax_sys_parms, 2);
    rc |= expect_int("signatures of another reception recognise nothing", capmax_recognised(state), 0);
    rc |= expect_int("and are cleared", state->dmr_ras_numbering.signatures, 0);
    return rc;
}

/* The serving-site numbering inference (dmr_ras_numbering_recognise()): base-station RAS signatures pair with the next
   checked serving-site message under the same identity. */
static int
test_capmax_numbering_evidence(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    rc |= test_numbering_serving_site_messages(opts, state);
    rc |= test_numbering_one_then_two(opts, state);
    rc |= test_numbering_origins(opts, state);
    rc |= test_numbering_aloha_origin(opts, state);
    rc |= test_numbering_conflict_keeps_general_ras(opts, state);
    rc |= test_numbering_epoch_moves(opts, state);
    rc |= test_numbering_contrary_records(opts, state);
    rc |= test_numbering_same_network_site_change(opts, state);
    rc |= test_numbering_binding_follows_checked_codes(opts, state);
    rc |= test_numbering_stream_timeline(opts, state);
    rc |= test_numbering_adjacent(opts, state);
    rc |= test_numbering_reset(opts, state);
    clear_record(state);
    dsd_opts_set_relaxed_crc(opts, 0);
    set_dmrla(opts, 1, 0);
    state->currentslot = 0;
    return rc;
}

/* The address layout (Cap+ 16-bit or standard 24-bit) of data headers and preamble CSBKs follows the carrier's current
   checked trunking system in the received identity record, never a display string. On a RAS Capacity Plus carrier
   under -F the 0x3E statuses never pass their CRC and select nothing; a checked Capacity Plus short LC, or a checked
   Motorola group voice LC (FID 0x10, FLCO 0x04) naming a rest channel, selects Cap+; a checked Connect Plus short LC
   after it selects the standard layout again. */
static int
test_capplus_slco_selects_layout(dsd_opts* opts, dsd_state* state) {
    // A group preamble CSBK (opcode 61) whose source bits 56..79 are 0x123456: 1193046 as 24 bits, 13398 (0x3456) as
    // the Cap+ 16-bit source.
    static const uint8_t k_preamble[12] = {0x3D, 0x00, 0x40, 0x00, 0x00, 0x00, 0x01, 0x12, 0x34, 0x56, 0x00, 0x00};
    // An individual preamble whose target bits 32..55 are 0x000123 and source bits 56..79 0x010123: the Cap+ layout
    // reads target 291 and source 291 (bits 64..79), the standard one source 65827, rest LSN 1 as its high byte.
    static const uint8_t k_private_preamble[12] = {0x3D, 0x00, 0x00, 0x00, 0x00, 0x01, 0x23, 0x01, 0x01, 0x23, 0, 0};
    static const uint8_t k_status[12] = {0x3E, 0x10, 0xC1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    int rc = 0;
    clear_record(state);
    rc |= csbk_send(opts, state, k_status, (uint8_t)DSD_CRC_RAS_UNVERIFIED);
    slco_cap_plus(opts, state, 4, 5, 1);
    rc |= csbk_send(opts, state, k_preamble, 0U);
    rc |= expect_log("a ras 0x3e and a failed short lc select no cap+ layout", "Source: 1193046");
    slco_cap_plus(opts, state, 4, 5, 0);
    rc |= csbk_send(opts, state, k_preamble, 0U);
    rc |= expect_log("a checked cap+ short lc selects the cap+ layout", "Source: 13398");
    slco_con_plus(opts, state, 0xA, 1234, 5);
    rc |= csbk_send(opts, state, k_preamble, 0U);
    rc |= expect_log("a checked con+ short lc after it selects the standard layout", "Source: 1193046");
    clear_record(state);

    // A checked embedded Capacity Plus group LC (TG 7 at bits 40..47, rest LSN 1 at 51..55, radio 0x0123 at 56..71).
    rc |= csbk_send(opts, state, k_status, (uint8_t)DSD_CRC_RAS_UNVERIFIED);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("a ras 0x3e alone selects no cap+ layout", "Source: 65827");
    uint8_t lc[80];
    DSD_MEMSET(lc, 0, sizeof(lc));
    put_bits(lc, 2, 0x04U, 6);
    put_bits(lc, 8, 0x10U, 8);
    put_bits(lc, 40, 7U, 8);
    put_bits(lc, 51, 1U, 5);
    put_bits(lc, 56, 0x0123U, 16);
    const int synctype = state->synctype;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->currentslot = 0;
    uint32_t irr = 0;
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    dmr_flco(opts, state, lc, 1U, &irr, 3U);
    rc |= log_end(&cap);
    state->synctype = synctype;
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("a checked cap+ group lc selects the cap+ layout", "Source: 291 - Target: 291");
    (void)dsd_call_state_end_ex(state, 0U, 0.0, DSD_CALL_END_TERMINATOR);
    clear_record(state);
    return rc;
}

/* The Cap+ address layout counts while the carrier's checked evidence is fresh: a checked 0x3E status names Capacity
   Plus even with rest LSN 0; the no-carrier pass (an external scanner may have moved to another channel) returns the
   standard layout until fresh evidence; a sync of another protocol ends it with the record it drops (an NXDN noise sync
   in multi-protocol mode included, a decided limit), and DMR bursts back on the same colour code do not restore it:
   only the next checked Cap+ message does. */
static int
test_capplus_layout_counts_while_fresh(dsd_opts* opts, dsd_state* state) {
    // Target bits 32..55 0x000123, source bits 56..79 0x020123: Cap+ reads target 291 and source 291, the standard
    // layout source 131363 (rest LSN 2 as its high byte).
    static const uint8_t k_private_preamble[12] = {0x3D, 0x00, 0x00, 0x00, 0x00, 0x01, 0x23, 0x02, 0x01, 0x23, 0, 0};
    static const uint8_t k_status_rest0[12] = {0x3E, 0x10, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t k_status_rest1[12] = {0x3E, 0x10, 0xC1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    int rc = 0;
    clear_record(state);
    rc |= csbk_send(opts, state, k_status_rest0, 0U);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("a checked 0x3e with rest lsn 0 selects the cap+ layout", "Source: 291 - Target: 291");

    dsd_rxid_mark_stale(state);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("a stale record after the no-carrier pass selects the standard layout", "Source: 131363");

    rc |= csbk_send(opts, state, k_status_rest1, 0U);
    dsd_rxid_note_sync(state, DSD_SYNC_NXDN_POS);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("a foreign sync ends the cap+ layout", "Source: 131363");
    dsd_rxid_note_sync(state, DSD_SYNC_DMR_BS_DATA_POS);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("dmr bursts on the same colour code do not restore it", "Source: 131363");
    rc |= csbk_send(opts, state, k_status_rest1, 0U);
    rc |= csbk_send(opts, state, k_private_preamble, 0U);
    rc |= expect_log("the next checked cap+ status restores it", "Source: 291 - Target: 291");
    clear_record(state);
    return rc;
}

static int
test_capmax_numbering(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    rc |= test_capmax_recognition_gate(opts, state);
    rc |= test_capmax_startup_keyed(opts, state);
    rc |= test_capmax_startup_order(opts, state);
    rc |= test_capmax_short_lc(opts, state);
    rc |= test_capmax_adjacent(opts, state);
    rc |= test_capmax_dmrla(opts, state);
    return rc;
}

static int
test_site_numbers(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    g_search_running = 0;
    rc |= test_t3_default_no_split_plus_one(opts, state);
    rc |= test_t3_dmrla_top_bits(opts, state);
    rc |= test_t3_dmrla_clamped(opts, state);
    rc |= test_capmax_keeps_label_and_opts(opts, state);
    rc |= test_slco_and_csbk_same_split(opts, state);
    rc |= test_conplus_net_12_bit(opts, state);
    rc |= test_capplus_csbk_3b_site(opts, state);
    rc |= test_capplus_slco_reserved_bits_no_site(opts, state);
    rc |= test_capplus_slco_and_3b_agree(opts, state);
    rc |= test_capplus_slco_on_tier3_carrier(opts, state);
    rc |= test_capplus_slco_selects_layout(opts, state);
    rc |= test_capplus_layout_counts_while_fresh(opts, state);
    rc |= test_capmax_numbering(opts, state);
    set_dmrla(opts, 1, 0);
    g_search_running = 1;
    return rc;
}

/* A C_SYS_Parms (control channel) or P_SYS_Parms (payload channel) short LC that passed its checks names the network
   the receiver is on, as a checked C_ALOHA does: a code of another MODEL or NET drops the channels the air taught and
   bumps the generation, another SITE of the same network keeps them, and a short LC failing its CRC-8 changes nothing
   (discussion #900 F2). */
static int
test_sys_parms_feed_network_baseline(dsd_opts* opts, dsd_state* state) {
    enum { LPCN = 40 };

    const long hz = 451012500L;
    int rc = 0;
    for (int slco = 2; slco <= 3; ++slco) {
        dmr_t3_chan_network_changed(opts, state); /* no baseline yet */
        const uint32_t gen = dmr_t3_chan_generation(state);
        rc |= expect_int("baseline learn", dmr_t3_chan_learn(NULL, state, LPCN, hz, DMR_CHAN_ORIGIN_SITE), 1);
        slco_sys_parms_code(opts, state, slco, SYSCODE_SMALL_12_3, 0);
        rc |= expect_int("first checked code sets the baseline", state->trunk_chan_map[LPCN], hz);
        slco_sys_parms_code(opts, state, slco, (1 << 12) | (12 << 5) | 7, 0);
        rc |= expect_int("another site of the network keeps the row", state->trunk_chan_map[LPCN], hz);
        rc |= expect_int("another site is no network change", (long)dmr_t3_chan_generation(state), (long)gen);
        slco_sys_parms_code(opts, state, slco, SYSCODE_SMALL_2_27, 1);
        rc |= expect_int("failed-crc short lc keeps the row", state->trunk_chan_map[LPCN], hz);
        slco_sys_parms_code(opts, state, slco, SYSCODE_SMALL_2_27, 0);
        rc |= expect_int("another network drops the row", state->trunk_chan_map[LPCN], 0);
        rc |= expect_int("another network bumps the generation", (long)dmr_t3_chan_generation(state), (long)gen + 1L);
        rc |= expect_int("dropped row has no origin", dmr_t3_chan_origin(state, LPCN), DMR_CHAN_ORIGIN_NONE);
    }
    dmr_t3_chan_network_changed(opts, state);
    return rc;
}

/* Small model, network 5, site 9: a made-up system code for the short LC assembly cases. */
enum { SYSCODE_SMALL_5_9 = (1 << 12) | (5 << 5) | 9 };

/* @p count observations of colour code @p cc, each a data burst's. */
static void
observe_colour_code(dsd_state* state, unsigned int cc, int count) {
    for (int i = 0; i < count; ++i) {
        (void)dmr_confidence_note_data_burst(NULL, state, cc);
    }
}

/* Feeds the fragments of @p cach named by @p order (indices into it; -1 is a CACH opportunity the decoder missed) on
   consecutive opportunities, and returns how many site notes they made. */
static int
short_lc_notes(dsd_opts* opts, dsd_state* state, uint8_t cach[4][25], const int* order, size_t count) {
    g_notes = 0;
    for (size_t i = 0; i < count; ++i) {
        if (order[i] < 0) {
            state->symbol_clock += 144U;
        } else {
            cach_next(opts, state, cach[order[i]]);
        }
    }
    return g_notes;
}

/* One burst as a burst reader hands it over: its CACH (12 symbols) and the rest of it (132) are read, then the CACH goes
   to dmr_cach(). The stream timeline moves (a looped replay's wrap) @p wrap_at symbols into the burst: 0..11 inside the
   CACH's dibits, 12..143 in the rest of the burst; -1 never. */
static void
cach_read_burst(dsd_opts* opts, dsd_state* state, uint8_t cach[25], int wrap_at) {
    if (wrap_at >= 0) {
        state->symbol_clock += (uint64_t)wrap_at;
        state->symbol_clock_epoch++;
        state->symbol_clock += 144U - (uint64_t)wrap_at;
    } else {
        state->symbol_clock += 144U;
    }
    (void)dmr_cach(opts, state, cach);
}

/* The four fragments of @p cach as four bursts a reader hands over, the stream timeline moving @p wrap_at symbols into
   burst @p wrap_in (-1: never); returns how many site notes they made. */
static int
short_lc_read_notes(dsd_opts* opts, dsd_state* state, uint8_t cach[4][25], int wrap_in, int wrap_at) {
    g_notes = 0;
    for (int f = 0; f < 4; ++f) {
        cach_read_burst(opts, state, cach[f], f == wrap_in ? wrap_at : -1);
    }
    return g_notes;
}

/* A burst reader hands a CACH over after the rest of its burst, so the side of a stream timeline move it was read on is
   unknown: the first CACH handed over after the move is dropped with the fragments held, and the ones after it
   assemble (dmr_cach()). A looped replay that wraps inside the first fragment's burst, or inside that CACH's own 12
   dibits, splices no message from two passes; one that wraps inside the last fragment's burst loses that message, the
   decided limit of one short LC per move, and the next whole message decodes. */
static int
test_short_lc_read_timeline(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    uint8_t payload[28];
    uint8_t cach[4][25];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 3, 4); /* P_SYS_PARMS */
    put_bits(payload, 4, SYSCODE_SMALL_5_9, 14);
    slco_fragments(payload, 0, 1, cach);
    state->dmr_cach_counter = 0;
    rc |= expect_int("read timeline: a whole message decodes", short_lc_read_notes(opts, state, cach, -1, -1), 1);
    rc |= expect_int("a wrap inside the first fragment's burst splices nothing",
                     short_lc_read_notes(opts, state, cach, 0, 50), 0);
    rc |= expect_int("after it a whole message decodes", short_lc_read_notes(opts, state, cach, -1, -1), 1);
    rc |= expect_int("a wrap inside the first fragment's cach splices nothing",
                     short_lc_read_notes(opts, state, cach, 0, 5), 0);
    rc |= expect_int("after it a whole message decodes again", short_lc_read_notes(opts, state, cach, -1, -1), 1);
    rc |= expect_int("a wrap inside the last fragment's burst loses that message",
                     short_lc_read_notes(opts, state, cach, 3, 50), 0);
    rc |= expect_int("the next whole message decodes", short_lc_read_notes(opts, state, cach, -1, -1), 1);
    return rc;
}

/* A short LC decodes only from a first fragment and two continuations followed by the last, each on the CACH
   opportunity after the one before (TS 102 361-1 §7.1.4): fragments in any other order, across a missed opportunity,
   a colour code change, a retune or another carrier, decode nothing; a completed message is not completed again by
   its last fragment alone, and a new first fragment starts a new message. */
static int
test_short_lc_assembly(dsd_opts* opts, dsd_state* state) {
    static const int whole[4] = {0, 1, 2, 3};
    static const int last_again[1] = {3};
    static const int gap[8] = {0, 1, -1, -1, -1, -1, 2, 3};
    static const int restart[6] = {0, 1, 0, 1, 2, 3};
    int rc = 0;
    uint8_t payload[28];
    uint8_t cach[4][25];
    DSD_MEMSET(payload, 0, sizeof(payload));
    put_bits(payload, 0, 2, 4); /* C_SYS_PARMS */
    put_bits(payload, 4, SYSCODE_SMALL_5_9, 14);
    slco_fragments(payload, 0, 1, cach);
    state->dmr_cach_counter = 0;

    rc |= expect_int("short lc on alternating slots", short_lc_notes(opts, state, cach, whole, 4), 1);
    rc |= expect_int("a completed short lc clears the assembler", state->dmr_cach_counter, 0);
    rc |= expect_int("its last fragment again decodes nothing", short_lc_notes(opts, state, cach, last_again, 1), 0);

    // Two fragments, four opportunities missed (a sync loss), then the last two of a repeat of the message.
    rc |= expect_int("fragments across missed opportunities decode nothing", short_lc_notes(opts, state, cach, gap, 8),
                     0);
    rc |= expect_int("a first fragment starts a new message", short_lc_notes(opts, state, cach, restart, 6), 1);

    // A colour code change between the second and third fragments: the locked gate relocking, and a lock after an
    // acquisition reset onto another code than the carrier's.
    dmr_confidence_reset(state);
    state->dmr_color_code = 16U;
    observe_colour_code(state, 1U, 2);
    rc |= expect_int("locked on colour code 1", (long)state->dmr_color_code, 1);
    rc |= expect_int("relock: first half", short_lc_notes(opts, state, cach, whole, 2), 0);
    observe_colour_code(state, 2U, 4);
    rc |= expect_int("relocked on colour code 2", (long)state->dmr_color_code, 2);
    rc |= expect_int("a relock between fragments decodes nothing", short_lc_notes(opts, state, cach, whole + 2, 2), 0);
    rc |= expect_int("relock: first half again", short_lc_notes(opts, state, cach, whole, 2), 0);
    dmr_confidence_reset(state);
    observe_colour_code(state, 3U, 2);
    rc |= expect_int("locked on colour code 3", (long)state->dmr_color_code, 3);
    rc |= expect_int("a lock on another code between fragments decodes nothing",
                     short_lc_notes(opts, state, cach, whole + 2, 2), 0);

    // A retune, another carrier or a stream flush between the second and third fragments.
    for (int move = 0; move < 3; ++move) {
        rc |= expect_int("move: first half", short_lc_notes(opts, state, cach, whole, 2), 0);
        if (move == 0) {
            state->rx_tune_seq++;
        } else if (move == 1) {
            state->carrier_seq++;
        } else {
            state->symbol_clock_epoch++;
        }
        rc |=
            expect_int("a move between fragments decodes nothing", short_lc_notes(opts, state, cach, whole + 2, 2), 0);
    }
    rc |= expect_int("after them a whole message decodes", short_lc_notes(opts, state, cach, whole, 4), 1);
    dmr_confidence_reset(state);
    return rc;
}

/* An opcode 25 PDU of feature set @p fid naming the system code @p code, CRC valid, through the burst handler as a base
   station sent it: a single CSBK with its last-block bit @p lb, or (@p mbc) an MBC header (LB clear) followed by its
   last continuation, the next burst of the slot. Its printout lands in g_log. */
static int
opcode25_send(dsd_opts* opts, dsd_state* state, int fid, int code, int lb, int mbc) {
    static const uint8_t k_no_reserved[3] = {0, 0, 0};
    uint8_t bits[96];
    uint8_t info[196];
    DSD_MEMSET(bits, 0, sizeof(bits));
    put_bits(bits, 0, (lb && !mbc ? 0x80U : 0U) | 25U, 8);
    put_bits(bits, 8, (uint32_t)fid, 8);
    put_bits(bits, 40, (uint32_t)code, 14);
    put_bits(bits, 80, (uint32_t)(ComputeCrcCCITT(bits) ^ (mbc ? 0xAAAAU : 0xA5A5U)), 16);
    dmr_test_encode_bptc_196x96(bits, k_no_reserved, info);
    dsd_test_capture_stderr cap;
    if (log_begin(&cap) != 0) {
        return 1;
    }
    state->symbol_clock += 288U;
    dmr_data_burst_handler_origin(opts, state, info, mbc ? 0x04 : 0x03, NULL, DMR_BURST_ORIGIN_BS);
    if (mbc) {
        DSD_MEMSET(bits, 0, sizeof(bits));
        bits[0] = 1U; // the last block
        put_bits(bits, 80, dsd_crc_ccitt16_bits(bits, 80U), 16);
        dmr_test_encode_bptc_196x96(bits, k_no_reserved, info);
        state->symbol_clock += 288U;
        dmr_data_burst_handler_origin(opts, state, info, 0x05, NULL, DMR_BURST_ORIGIN_BS);
    }
    return log_end(&cap);
}

/* Opcode 25 is a C_ALOHA only as a single CSBK with its last-block bit set. A checked one with LB clear, alone or as an
   assembled MBC header plus continuation, writes no system code, site parameters, received identity or search note,
   and keeps the channels the air taught; the control channel heartbeat still runs. A Hytera (FID 0x68) C_ALOHA with LB
   set keeps its effects. */
static int
test_aloha_needs_last_block(dsd_opts* opts, dsd_state* state) {
    enum { LPCN = 41 };

    static const char* const tags[2] = {"lb-clear csbk", "lb-clear mbc"};
    const long hz = 452012500L;
    int rc = 0;
    for (int mbc = 0; mbc <= 1; ++mbc) {
        numbering_setup(opts, state);
        set_dmrla(opts, 1, 0);
        dmr_t3_chan_network_changed(opts, state);
        rc |= opcode25_send(opts, state, 0x00, SYSCODE_SMALL_12_3, 1, 0);
        rc |= expect_int("lb set: checked aloha notes", g_notes, 1);
        rc |= expect_int("lb set: syscode", state->dmr_t3_syscode, SYSCODE_SMALL_12_3);
        rc |= expect_int("lb set: learn", dmr_t3_chan_learn(NULL, state, LPCN, hz, DMR_CHAN_ORIGIN_SITE), 1);
        char parms[sizeof(state->dmr_site_parms)];
        DSD_SNPRINTF(parms, sizeof(parms), "%s", state->dmr_site_parms);
        char t[96];
        g_notes = 0;
        state->last_cc_sync_time = 0;
        rc |= opcode25_send(opts, state, 0x00, SYSCODE_SMALL_2_27, 0, mbc);
        DSD_SNPRINTF(t, sizeof(t), "%s: diagnostic", tags[mbc]);
        rc |= expect_log(t, "without the last-block bit: no C_ALOHA");
        DSD_SNPRINTF(t, sizeof(t), "%s: no aloha line", tags[mbc]);
        rc |= expect_int(t, strstr(g_log, "C_ALOHA_SYS_PARMS") != NULL, 0);
        DSD_SNPRINTF(t, sizeof(t), "%s: heartbeat", tags[mbc]);
        rc |= expect_int(t, state->last_cc_sync_time != 0, 1);
        DSD_SNPRINTF(t, sizeof(t), "%s: no note", tags[mbc]);
        rc |= expect_int(t, g_notes, 0);
        DSD_SNPRINTF(t, sizeof(t), "%s: syscode kept", tags[mbc]);
        rc |= expect_int(t, state->dmr_t3_syscode, SYSCODE_SMALL_12_3);
        DSD_SNPRINTF(t, sizeof(t), "%s: record kept", tags[mbc]);
        rc |= expect_int(t, state->rx_id.dmr_t3_syscode, SYSCODE_SMALL_12_3);
        DSD_SNPRINTF(t, sizeof(t), "%s: site parameters kept", tags[mbc]);
        rc |= expect_text(t, state->dmr_site_parms, parms);
        DSD_SNPRINTF(t, sizeof(t), "%s: channel kept", tags[mbc]);
        rc |= expect_int(t, state->trunk_chan_map[LPCN], hz);
    }

    g_notes = 0;
    rc |= opcode25_send(opts, state, 0x68, SYSCODE_SMALL_2_27, 1, 0);
    rc |= expect_log("hytera lb set: aloha line", "C_ALOHA_SYS_PARMS");
    rc |= expect_int("hytera lb set: notes", g_notes, 1);
    rc |= expect_text("hytera lb set: note text", g_note.text,
                      "TIII Small \xC2\xB7 Net 3 \xC2\xB7 Site 28 \xC2\xB7 SYS 105B");
    rc |= expect_int("hytera lb set: syscode", state->dmr_t3_syscode, SYSCODE_SMALL_2_27);
    rc |= expect_int("hytera lb set: record", state->rx_id.dmr_t3_syscode, SYSCODE_SMALL_2_27);
    rc |= expect_text("hytera lb set: site parameters", state->dmr_site_parms, "TIII Small:3-28;105B; ");
    rc |= expect_int("hytera lb set: another network drops the channel", state->trunk_chan_map[LPCN], 0);
    dmr_t3_chan_network_changed(opts, state);
    clear_record(state);
    return rc;
}

#define DOT_950 " \xC2\xB7 "

/* The site the joined record shows. */
static int
expect_record(const char* tag, const char* want) {
    char text[96];
    (void)dsd_signal_search_site_format(&g_record, text, sizeof(text));
    return expect_text(tag, text, want);
}

/* A fresh carrier whose checked P_SYS_PARMS named a Tier III site, the record showing it. */
static int
tier3_carrier(dsd_opts* opts, dsd_state* state) {
    clear_record(state);
    dsd_signal_search_site_clear(&g_record);
    slco_sys_parms(opts, state, 3, 0);
    return expect_record("tier iii site first", "TIII Small" DOT_950 "Net 13" DOT_950 "Site 4" DOT_950 "SYS 1183");
}

typedef void (*vendor_message_fn)(dsd_opts*, dsd_state*);

static void
m_cap_neighbours(dsd_opts* o, dsd_state* s) {
    cap_plus_neighbours(o, s, 9);
}

static void
m_cap_status(dsd_opts* o, dsd_state* s) {
    cap_plus_status(o, s, 5);
}

static void
m_cap_lc(dsd_opts* o, dsd_state* s) {
    cap_plus_lc(o, s, 9, 1U);
}

static void
m_con_control(dsd_opts* o, dsd_state* s) {
    slco_con_plus(o, s, 0xA, 3, 5);
}

static void
m_con_traffic(dsd_opts* o, dsd_state* s) {
    slco_con_plus(o, s, 0x9, 3, 5);
}

static void
m_con_adjacent(dsd_opts* o, dsd_state* s) {
    con_plus_csbk(o, s, 0x01);
}

static void
m_con_voice_grant(dsd_opts* o, dsd_state* s) {
    con_plus_csbk(o, s, 0x03);
}

static void
m_con_data_grant(dsd_opts* o, dsd_state* s) {
    con_plus_csbk(o, s, 0x06);
}

static void
m_con_termination(dsd_opts* o, dsd_state* s) {
    con_plus_csbk(o, s, 0x0C);
}

static void
m_xpt_status(dsd_opts* o, dsd_state* s) {
    xpt_site_status(o, s, 6);
}

static void
m_xpt_adjacent(dsd_opts* o, dsd_state* s) {
    xpt_adjacent(o, s);
}

static void
m_xpt_alert(dsd_opts* o, dsd_state* s) {
    xpt_call_alert(o, s, 7, 1U);
}

static void
m_xpt_short_lc(dsd_opts* o, dsd_state* s) {
    slco_xpt(o, s, 8, 0);
}

/* Issue #950: every checked message that names a vendor trunking system makes one signal search site note of that
   system, with the site it names as the received identity shows it, or none. After a Tier III site, one naming a site
   shows that site and one naming none clears the Tier III site; a site-less one of the system already shown keeps its
   site. A message whose check failed, or that -F accepted as RAS, makes none. */
static int
test_vendor_system_notes(dsd_opts* opts, dsd_state* state) {
    static const struct {
        const char* tag;
        vendor_message_fn send;
        uint8_t trunk;
        const char* site;
    } k_messages[] = {
        {"cap+ 0x3b", m_cap_neighbours, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, "Cap+" DOT_950 "Site 9"},
        {"cap+ 0x3e", m_cap_status, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, ""},
        {"cap+ voice lc", m_cap_lc, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS, ""},
        {"con+ short lc 0xa", m_con_control, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, "Con+" DOT_950 "Net 3" DOT_950 "Site 5"},
        {"con+ short lc 0x9", m_con_traffic, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, "Con+" DOT_950 "Net 3" DOT_950 "Site 5"},
        {"con+ csbk 0x01", m_con_adjacent, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, ""},
        {"con+ csbk 0x03", m_con_voice_grant, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, ""},
        {"con+ csbk 0x06", m_con_data_grant, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, ""},
        {"con+ csbk 0x0c", m_con_termination, DSD_RXID_DMR_TRUNK_CONNECT_PLUS, ""},
        {"xpt csbk 0x0a", m_xpt_status, DSD_RXID_DMR_TRUNK_XPT, ""},
        {"xpt csbk 0x0b", m_xpt_adjacent, DSD_RXID_DMR_TRUNK_XPT, ""},
        {"xpt lc 0x09", m_xpt_alert, DSD_RXID_DMR_TRUNK_XPT, ""},
        {"xpt short lc", m_xpt_short_lc, DSD_RXID_DMR_TRUNK_XPT, ""},
    };

    int rc = 0;
    char t[96];
    g_search_running = 1;
    for (size_t i = 0; i < sizeof(k_messages) / sizeof(k_messages[0]); i++) {
        rc |= tier3_carrier(opts, state);
        g_notes = 0;
        k_messages[i].send(opts, state);
        DSD_SNPRINTF(t, sizeof(t), "%s: one note", k_messages[i].tag);
        rc |= expect_int(t, g_notes, 1);
        DSD_SNPRINTF(t, sizeof(t), "%s: its system", k_messages[i].tag);
        rc |= expect_int(t, g_note.dmr_trunk, k_messages[i].trunk);
        DSD_SNPRINTF(t, sizeof(t), "%s: its site", k_messages[i].tag);
        rc |= expect_text(t, g_note.text, k_messages[i].site);
        DSD_SNPRINTF(t, sizeof(t), "%s: the hit's site", k_messages[i].tag);
        rc |= expect_record(t, k_messages[i].site);
    }

    // The issue's sequence: a Tier III site, a Capacity Plus status, then its short LC naming site 2: one note each.
    rc |= tier3_carrier(opts, state);
    g_notes = 0;
    cap_plus_status(opts, state, 5);
    rc |= expect_record("issue 950: the status clears the tier iii site", "");
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= expect_int("issue 950: one note per message", g_notes, 2);
    rc |= expect_record("issue 950: the short lc names site 2", "Cap+" DOT_950 "Site 2");
    rc |= expect_text("issue 950: as the received identity shows it", state->rx_id.dmr_site_text,
                      "Cap+" DOT_950 "Site 2");
    // A site-less message of the same system keeps it; a Tier III site replaces it.
    cap_plus_status(opts, state, 5);
    rc |= expect_record("same system without a site keeps it", "Cap+" DOT_950 "Site 2");
    slco_sys_parms(opts, state, 3, 0);
    rc |= expect_record("tier iii again", "TIII Small" DOT_950 "Net 13" DOT_950 "Site 4" DOT_950 "SYS 1183");

    // Two Capacity Plus sites in turn, each naming its rest channel: the received identity keeps the rest channel the
    // new site named (the site is noted first, and a new site drops the old site's).
    clear_record(state);
    slco_cap_plus(opts, state, 3, 1, 0);
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= expect_int("new cap+ site keeps its own rest lsn",
                     (state->rx_id.valid & DSD_RXID_DMR_REST_LSN) != 0U ? state->rx_id.dmr_rest_lsn : -1, 4);

    // A Capacity Plus short LC whose site field is not read (bits 20..21 set) still names the system: after a Connect
    // Plus site it makes one site-less Capacity Plus note, which clears that site.
    clear_record(state);
    dsd_signal_search_site_clear(&g_record);
    slco_con_plus(opts, state, 0xA, 3, 5);
    g_notes = 0;
    slco_cap_plus_high(opts, state, 4, 1, 1);
    rc |= expect_int("cap+ short lc without a site: one note", g_notes, 1);
    rc |= expect_int("cap+ short lc without a site: its system", g_note.dmr_trunk, DSD_RXID_DMR_TRUNK_CAPACITY_PLUS);
    rc |= expect_text("cap+ short lc without a site: no site", g_note.text, "");
    rc |= expect_record("cap+ short lc without a site clears the con+ site", "");

    // A Capacity Plus neighbour CSBK whose protect flag is set names nothing, though its CRC passed.
    rc |= tier3_carrier(opts, state);
    g_notes = 0;
    cap_plus_neighbours_protected(opts, state, 9);
    rc |= expect_int("protected 0x3b notes nothing", g_notes, 0);
    rc |= expect_int("protected 0x3b names no cap+ site", state->rx_id.dmr_trunk, DSD_RXID_DMR_TRUNK_TIER3);

    // Right after a fresh Tier III site the short LC 0xF is not Capacity Plus (#957): no note, the site stays.
    rc |= tier3_carrier(opts, state);
    g_notes = 0;
    slco_cap_plus(opts, state, 4, 2, 0);
    rc |= expect_int("short lc 0xf on a fresh tier iii carrier notes nothing", g_notes, 0);

    // Failed checks and RAS acceptance name nothing.
    rc |= tier3_carrier(opts, state);
    g_notes = 0;
    cap_plus_lc(opts, state, 9, 0U);
    slco_cap_plus(opts, state, 4, 2, 1);
    state->currentslot = 1;
    state->event_crc_invalid[1] = DSD_CRC_RAS_UNVERIFIED;
    cap_plus_status(opts, state, 5);
    state->event_crc_invalid[1] = 0;
    state->currentslot = 0;
    rc |= expect_int("unchecked vendor messages note nothing", g_notes, 0);
    rc |= expect_record("unchecked vendor messages keep the site",
                        "TIII Small" DOT_950 "Net 13" DOT_950 "Site 4" DOT_950 "SYS 1183");

    // Without a search the received identity still takes the brand, and nothing is noted.
    clear_record(state);
    g_search_running = 0;
    g_notes = 0;
    cap_plus_status(opts, state, 5);
    rc |= expect_int("no search, no note", g_notes, 0);
    rc |= expect_text("no search, the brand still", state->rx_id.dmr_brand, "Capacity Plus");
    g_search_running = 1;
    clear_record(state);
    return rc;
}

int
main(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "alloc-failed: %s%s\n", !opts ? "dsd_opts" : "", !state ? " dsd_state" : "");
        free(state);
        free(opts);
        return 1;
    }
    dsd_signal_search_site_set(capture_site);
    dsd_signal_search_active_set(search_running);
    int rc = 0;
    // -D 0: no area split, the site shown whole.
    opts->dmr_dmrla_is_set = 1;
    opts->dmr_dmrla_n = 0;

    aloha(opts, state, 1);
    rc |= expect_int("crc-valid aloha notes once", g_notes, 1);
    rc |= expect_int("aloha note kind", g_note.kind, DSD_SEARCH_SITE_NOTE_DMR);
    rc |= expect_text("aloha note text", g_note.text, "TIII Small \xC2\xB7 Net 13 \xC2\xB7 Site 4 \xC2\xB7 SYS 1183");
    rc |= expect_text("aloha site parameters agree", state->dmr_site_parms, "TIII Small:13-4;1183; ");
    g_notes = 0;
    aloha(opts, state, 0);
    rc |= expect_int("failed-crc aloha notes nothing", g_notes, 0);

    // dmr_cspdu()'s gate also passes a burst -F accepted by RAS or an MBC whose header CRC failed; the dispatcher flags
    // those for the slot, and neither names a site.
    static const uint8_t unverified[2] = {DSD_CRC_RAS_UNVERIFIED, DSD_CRC_FAILED};
    for (int i = 0; i < 2; ++i) {
        g_notes = 0;
        state->currentslot = 1;
        state->event_crc_invalid[1] = unverified[i];
        aloha(opts, state, 1);
        state->event_crc_invalid[1] = 0;
        rc |= expect_int("unverified aloha notes nothing", g_notes, 0);
        rc |= expect_text("unverified aloha is still decoded", state->dmr_site_parms, "TIII Small:13-4;1183; ");
        state->currentslot = 0;
    }
    // Through the burst handler: a checked CSBK notes the site, a RAS-accepted one under -F does not.
    opts->aggressive_framesync = 0;
    g_notes = 0;
    aloha_burst(opts, state, 0);
    rc |= expect_int("checked aloha burst notes once", g_notes, 1);
    g_notes = 0;
    DSD_SNPRINTF(state->dmr_site_parms, sizeof(state->dmr_site_parms), "%s", "");
    aloha_burst(opts, state, 1);
    rc |= expect_text("ras aloha burst is decoded", state->dmr_site_parms, "TIII Small:13-4;1183; ");
    rc |= expect_int("ras aloha burst notes nothing", g_notes, 0);
    // With no search running there is nothing to note.
    g_search_running = 0;
    g_notes = 0;
    aloha(opts, state, 1);
    rc |= expect_int("aloha without a search notes nothing", g_notes, 0);
    g_search_running = 1;

    // A -D 2 split: site 3 (00011b) is area 0 (00), site 3 (011) in it, shown one-based as the site parameters are.
    opts->dmr_dmrla_n = 2;
    aloha(opts, state, 1);
    rc |= expect_text("split aloha note text", g_note.text,
                      "TIII Small \xC2\xB7 Net 13 \xC2\xB7 Site 1.4 \xC2\xB7 SYS 1183");
    rc |= expect_text("split aloha site parameters agree", state->dmr_site_parms, "TIII Small:13-1.4;1183; ");
    opts->dmr_dmrla_n = 0;

    for (int slco = 2; slco <= 3; ++slco) {
        g_notes = 0;
        DSD_MEMSET(g_note.text, 0, sizeof(g_note.text));
        slco_sys_parms(opts, state, slco, 0);
        rc |= expect_int("checked sys_parms short lc notes once", g_notes, 1);
        rc |= expect_text("sys_parms note text", g_note.text,
                          "TIII Small \xC2\xB7 Net 13 \xC2\xB7 Site 4 \xC2\xB7 SYS 1183");
        g_notes = 0;
        slco_sys_parms(opts, state, slco, 1);
        rc |= expect_int("failed-crc sys_parms short lc notes nothing", g_notes, 0);
    }

    rc |= test_received_identity(opts, state);
    rc |= test_opcode15_needs_motorola_vendor_byte(opts, state);
    rc |= test_vendor_system_notes(opts, state);
    rc |= test_opcode15_diagnostic(opts, state);
    rc |= test_site_numbers(opts, state);
    rc |= test_capmax_numbering_evidence(opts, state);
    rc |= test_sys_parms_feed_network_baseline(opts, state);
    rc |= test_short_lc_read_timeline(opts, state);
    rc |= test_short_lc_assembly(opts, state);
    rc |= test_aloha_needs_last_block(opts, state);

    dsd_signal_search_site_set(NULL);
    dsd_signal_search_active_set(NULL);
    dsd_state_ext_free_all(state); // the Capacity Plus status keeps recent activity in a state extension
    free(state);
    free(opts);
    return rc;
}
