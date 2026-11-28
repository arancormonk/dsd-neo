// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Signal search site notes from P25: every broadcast that passed its CRC (a TSBK RFSS status through the vPDU bridge,
 * an MBT network or RFSS status, a Phase 2 network or RFSS status MAC) notes the identity it carries, and nothing else
 * does: a Phase 2 MAC_SIGNAL that failed its CRC (-F, which the decoder does not apply either), a voice LCW, a
 * secondary control channel fill-in or an adjacent site. Decoder state is left to the decoders. The same checked
 * network statuses give the session's list of P25 Phase 2 scrambling codes (issue #804): a Phase 2 one its own three
 * parts, a Phase 1 one its WACN and SYSID with the NAC of the NID of the frame that carried it.
 */

#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25p1_pdu_trunking.h>
#include <dsd-neo/runtime/signal_search.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_search_site.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase2(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)body;
    (void)ctx;
    return 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_header_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
l3h_embedded_alias_blocks_phase1(dsd_opts* opts, dsd_state* state, uint8_t slot, uint8_t* lc_bits) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)lc_bits;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
tait_iso7_embedded_alias_decode(dsd_opts* opts, dsd_state* state, uint8_t slot, int16_t len, uint8_t* input) {
    (void)opts;
    (void)state;
    (void)slot;
    (void)len;
    (void)input;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
apx_embedded_gps(const dsd_opts* opts, dsd_state* state, const uint8_t lc_bits[], const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)lc_bits;
    (void)ctx;
    return 0;
}

static int g_notes;
static dsd_signal_search_site_note g_note;
/* Access notes (issue #802), and the Phase 2 NAC a call read when the latest one came. */
static int g_access_notes;
static int g_access_read;
/* The record the notes build, as a search visit would. */
static dsd_signal_search_site g_record;

static void
capture_site(const dsd_state* state, const dsd_signal_search_site_note* note) {
    (void)state;
    ++g_notes;
    g_note = *note;
    (void)dsd_signal_search_site_apply(&g_record, note);
}

static void
capture_access(const dsd_state* state, const dsd_signal_search_access_note* note) {
    /* A P25 proof carries no code: the decoder holds it. */
    (void)note;
    ++g_access_notes;
    uint16_t value = 0U;
    g_access_read = dsd_access_code_current(state, DSD_SYNC_P25P2_POS, 0U, 0U, NULL, &value) ? (int)value : -1;
}

/* The NAC a Phase 2 call on this carrier reads now, -1 for none. */
static long
p2_nac_read(const dsd_state* state) {
    uint16_t value = 0U;
    return dsd_access_code_current(state, DSD_SYNC_P25P2_POS, 0U, 0U, NULL, &value) ? (long)value : -1L;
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
expect_site(const char* tag, const char* want) {
    char text[96];
    (void)dsd_signal_search_site_format(&g_record, text, sizeof(text));
    if (strcmp(text, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, text, want);
        return 1;
    }
    return 0;
}

#define CODE_OF(wacn, sysid, nac) ((((uint64_t)(wacn)) << 24) | (((uint64_t)(sysid)) << 12) | (uint64_t)(nac))

/* Scrambling code notes, and the last one. */
static int g_code_notes;
static uint64_t g_code;
static int g_code_source;

static void
capture_code(const dsd_state* state, uint64_t code, int source) {
    (void)state;
    ++g_code_notes;
    g_code = code;
    g_code_source = source;
}

static int
expect_code(const char* tag, int notes, uint64_t code, int source) {
    if (g_code_notes != notes || (notes > 0 && (g_code != code || g_code_source != source))) {
        DSD_FPRINTF(stderr, "%s: got %d notes, last %011llX source %d; want %d, %011llX source %d\n", tag, g_code_notes,
                    (unsigned long long)g_code, g_code_source, notes, (unsigned long long)code, source);
        return 1;
    }
    return 0;
}

static dsd_opts g_opts;
static dsd_state g_state;

static void
reset(void) {
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
    g_notes = 0;
    DSD_MEMSET(&g_note, 0, sizeof(g_note));
    g_access_notes = 0;
    g_access_read = -1;
    dsd_state_forget_p2_proof(&g_state);
    dsd_signal_search_site_clear(&g_record);
    g_code_notes = 0;
    g_code = 0;
    g_code_source = 0;
}

/* An RFSS status in MAC form: header @p header (0x07 for a TSBK the vPDU bridge carries), opcode 0x7A (abbreviated)
   or 0xFA (explicit). */
static void
rfss_mac(unsigned long long mac[24], unsigned long long header, unsigned long long opcode, uint16_t sysid, uint8_t rfss,
         uint8_t site) {
    DSD_MEMSET(mac, 0, 24 * sizeof(mac[0]));
    mac[0] = header;
    mac[1] = opcode;
    mac[2] = 0x01; // LRA
    mac[3] = (sysid >> 8) & 0xF;
    mac[4] = sysid & 0xFF;
    mac[5] = rfss;
    mac[6] = site;
    mac[7] = 0x10; // CHAN-T
    mac[8] = 0x01;
}

/* A network status in MAC form: opcode 0x7B (abbreviated) or 0xFB (extended), carrying NAC @p nac. */
static void
network_mac_nac(unsigned long long mac[24], unsigned long long opcode, uint32_t wacn, uint16_t sysid, uint16_t nac) {
    DSD_MEMSET(mac, 0, 24 * sizeof(mac[0]));
    mac[0] = 0x00;
    mac[1] = opcode;
    mac[2] = 0x01; // LRA
    mac[3] = (wacn >> 12) & 0xFF;
    mac[4] = (wacn >> 4) & 0xFF;
    mac[5] = ((wacn & 0xF) << 4) | ((sysid >> 8) & 0xF);
    mac[6] = sysid & 0xFF;
    mac[7] = 0x10; // CHAN-T
    mac[8] = 0x01;
    const int nac_at = opcode == 0xFB ? 12 : 10;
    mac[nac_at] = (nac >> 8) & 0xF;
    mac[nac_at + 1] = nac & 0xFF;
}

/* A network status in MAC form with NAC 0x293. */
static void
network_mac(unsigned long long mac[24], unsigned long long opcode, uint32_t wacn, uint16_t sysid) {
    network_mac_nac(mac, opcode, wacn, sysid, 0x293);
}

static int
test_vpdu_rfss(void) {
    int rc = 0;
    unsigned long long mac[24];

    // A TSBK RFSS status (CRC-16 passed before processTSBK() hands it to the vPDU bridge).
    reset();
    rfss_mac(mac, 0x07, 0x7A, 0x1A3, 1, 2);
    process_MAC_VPDU_bridged_p1(&g_opts, &g_state, mac);
    rc |= expect_int("tsbk rfss notes once", g_notes, 1);
    rc |= expect_int("tsbk rfss kind", g_note.kind, DSD_SEARCH_SITE_NOTE_P25_SITE);
    rc |= expect_site("tsbk rfss site", "SYS 1A3 \xC2\xB7 RFSS 1 \xC2\xB7 Site 2");

    // A Phase 2 RFSS status, abbreviated and explicit, whose CRC passed.
    reset();
    rfss_mac(mac, 0x00, 0x7A, 0x2B4, 3, 4);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("p2 rfss notes", g_notes, 1);
    rc |= expect_site("p2 rfss site", "SYS 2B4 \xC2\xB7 RFSS 3 \xC2\xB7 Site 4");
    reset();
    rfss_mac(mac, 0x00, 0xFA, 0x2B4, 5, 6);
    process_MAC_VPDU_crc(&g_opts, &g_state, 0, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("p2 explicit rfss notes", g_notes, 1);
    rc |= expect_site("p2 explicit rfss site", "SYS 2B4 \xC2\xB7 RFSS 5 \xC2\xB7 Site 6");

    // The same broadcasts let through with a failed CRC (-F): neither the decoder nor the search takes the site.
    reset();
    rfss_mac(mac, 0x00, 0x7A, 0x2B4, 3, 4);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
    rc |= expect_int("failed-crc rfss is not applied", (long)g_state.p2_rfssid, 0);
    rc |= expect_int("failed-crc rfss notes nothing", g_notes, 0);
    reset();
    rfss_mac(mac, 0x00, 0xFA, 0x2B4, 5, 6);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
    rc |= expect_int("failed-crc explicit rfss is not applied", (long)g_state.p2_siteid, 0);
    rc |= expect_int("failed-crc explicit rfss notes nothing", g_notes, 0);

    // SYSID 0 names no system.
    reset();
    rfss_mac(mac, 0x07, 0x7A, 0x000, 1, 2);
    process_MAC_VPDU_bridged_p1(&g_opts, &g_state, mac);
    rc |= expect_int("sysid 0 rfss is decoded", (long)g_state.p2_siteid, 2);
    rc |= expect_int("sysid 0 rfss notes nothing", g_notes, 0);

    // An adjacent site is another site.
    reset();
    rfss_mac(mac, 0x00, 0x7C, 0x1A3, 7, 8);
    process_MAC_VPDU(&g_opts, &g_state, 0, P25_MAC_PDU_SIGNAL, mac);
    rc |= expect_int("adjacent status notes nothing", g_notes, 0);
    return rc;
}

static int
test_vpdu_network(void) {
    int rc = 0;
    unsigned long long mac[24];
    static const unsigned long long opcodes[2] = {0x7B, 0xFB};
    for (int i = 0; i < 2; ++i) {
        reset();
        network_mac(mac, opcodes[i], 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("p2 network notes once", g_notes, 1);
        rc |= expect_int("p2 network kind", g_note.kind, DSD_SEARCH_SITE_NOTE_P25_NETWORK);
        rc |= expect_site("p2 network site", "WACN BEE00 \xC2\xB7 SYS 1A3");

        // -F: a network status that failed its CRC names the system to neither the decoder nor the search.
        reset();
        network_mac(mac, opcodes[i], 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
        rc |= expect_int("failed-crc network is not applied", (long)g_state.p2_wacn, 0);
        rc |= expect_int("failed-crc network notes nothing", g_notes, 0);

        // A WACN under SYSID 0 names no system either.
        reset();
        network_mac(mac, opcodes[i], 0xBEE00, 0x000);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("sysid 0 network notes nothing", g_notes, 0);
    }
    return rc;
}

/* An outbound standard MBT (the MDPU layer passes p25_decode_pdu_trunking() only one whose header CRC-16 and CRC-32
   both passed). */
static void
mbt_header(uint8_t mbt[48], uint8_t opcode, uint16_t sysid) {
    DSD_MEMSET(mbt, 0, 48);
    mbt[0] = 0x37; // OSP ALT format
    mbt[2] = 0x00; // standard MFID
    mbt[3] = 0x01; // LRA
    mbt[4] = (uint8_t)((sysid >> 8) & 0xF);
    mbt[5] = (uint8_t)(sysid & 0xFF);
    mbt[6] = 0x02; // blocks
    mbt[7] = opcode;
}

static void
mbt_rfss(uint8_t mbt[48], uint16_t sysid, uint8_t rfss, uint8_t site) {
    mbt_header(mbt, 0x3A, sysid);
    mbt[12] = rfss;
    mbt[13] = site;
    mbt[14] = 0x10; // CHAN-T
    mbt[15] = 0x01;
}

static void
mbt_network(uint8_t mbt[48], uint32_t wacn, uint16_t sysid) {
    mbt_header(mbt, 0x3B, sysid);
    mbt[12] = (uint8_t)((wacn >> 12) & 0xFF);
    mbt[13] = (uint8_t)((wacn >> 4) & 0xFF);
    mbt[14] = (uint8_t)((wacn & 0xF) << 4);
    mbt[15] = 0x10; // CHAN-T
    mbt[16] = 0x01;
}

static int
test_mbt(void) {
    int rc = 0;
    uint8_t mbt[48];

    // An RFSS status before any network status, then the network status: the record binds them by SYSID.
    reset();
    mbt_rfss(mbt, 0x1A3, 2, 3);
    mbt[4] |= 0x10; // A: active network connection (TIA-102.AABC-D Fig. 6.2.15-2)
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("mbt rfss notes", g_notes, 1);
    /* No SYSID learned yet: the flag waits for the system to be known. */
    rc |= expect_int("mbt rfss network active not before the system", g_state.p25_site_network_active_valid, 0);
    rc |= expect_int("mbt rfss lra valid", g_state.p25_site_lra_valid, 1);
    rc |= expect_int("mbt rfss lra", g_state.p25_site_lra, 0x01);
    rc |= expect_site("mbt rfss site", "SYS 1A3 \xC2\xB7 RFSS 2 \xC2\xB7 Site 3");
    mbt_network(mbt, 0xBEE00, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("mbt network notes", g_notes, 2);
    rc |= expect_site("mbt rfss then network", "WACN BEE00 \xC2\xB7 SYS 1A3 \xC2\xB7 RFSS 2 \xC2\xB7 Site 3");
    rc |= expect_int("decoder keeps its own system", (long)g_state.p2_sysid, 0x1A3);
    mbt_rfss(mbt, 0x1A3, 2, 3);
    mbt[4] |= 0x10;
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("mbt rfss network active valid", g_state.p25_site_network_active_valid, 1);
    rc |= expect_int("mbt rfss network active", g_state.p25_site_network_active, 1);
    // Another system's RFSS status leaves the decoder's site alone but drops the flag it would otherwise vouch for.
    mbt_rfss(mbt, 0x3C5, 6, 7);
    mbt[4] |= 0x10;
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("foreign-system mbt drops the flag", g_state.p25_site_network_active_valid, 0);
    rc |= expect_int("foreign-system mbt keeps the site", (long)g_state.p2_rfssid, 2);

    // A network status of another system replaces the record whole.
    mbt_network(mbt, 0xBEE00, 0x2B4);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_site("network change replaces", "WACN BEE00 \xC2\xB7 SYS 2B4");

    // An RFSS status advertising a SYSID the decoder does not hold: the decoder ignores it, and the note still carries
    // the broadcast's own SYSID, which the record does not join to a different system.
    mbt_rfss(mbt, 0x1A3, 4, 5);
    mbt[3] = 0x77;  // LRA
    mbt[4] |= 0x10; // A
    const int before = g_notes;
    const int active_valid_before = g_state.p25_site_network_active_valid;
    const int lra_before = g_state.p25_site_lra;
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("foreign-sysid rfss notes", g_notes, before + 1);
    rc |= expect_int("foreign-sysid rfss note sysid", g_note.sysid, 0x1A3);
    rc |= expect_int("decoder ignores the foreign site", (long)g_state.p2_rfssid, 2);
    rc |= expect_int("decoder takes no network active flag from the foreign site",
                     g_state.p25_site_network_active_valid, active_valid_before);
    rc |= expect_int("decoder takes no lra from the foreign site", g_state.p25_site_lra, lra_before);
    rc |= expect_site("record ignores the foreign site", "WACN BEE00 \xC2\xB7 SYS 2B4");

    // An adjacent status names another site.
    reset();
    mbt_header(mbt, 0x3C, 0x1A3);
    mbt[8] = 4;
    mbt[9] = 5;
    mbt[12] = 0x10;
    mbt[13] = 0x0A;
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("mbt adjacent notes nothing", g_notes, 0);
    return rc;
}

static void
put_bits(uint8_t* bits, int at, uint32_t value, int width) {
    for (int i = 0; i < width; ++i) {
        bits[at + i] = (uint8_t)((value >> (width - 1 - i)) & 1U);
    }
}

/* The voice LCW's Reed-Solomon word accepts a large share of random input: it updates decoder state, never a search. */
static int
test_lcw_and_fill_in(void) {
    int rc = 0;
    uint8_t lcw[72];
    reset();
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 0x63, 8);    // RFSS Status Broadcast
    put_bits(lcw, 20, 0x1A3, 12); // SYSID
    put_bits(lcw, 32, 6, 8);      // RFSS
    put_bits(lcw, 40, 7, 8);      // Site
    p25_lcw(&g_opts, &g_state, lcw, 0);
    rc |= expect_int("lcw rfss is decoded", (long)g_state.p2_rfssid, 6);
    rc |= expect_int("lcw rfss notes nothing", g_notes, 0);

    reset();
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 0x64, 8);      // Network Status Broadcast
    put_bits(lcw, 16, 0xBEE00, 20); // WACN
    put_bits(lcw, 36, 0x1A3, 12);   // SYSID
    p25_lcw(&g_opts, &g_state, lcw, 0);
    rc |= expect_int("lcw network is decoded", (long)g_state.p2_wacn, 0xBEE00);
    rc |= expect_int("lcw network notes nothing", g_notes, 0);

    // A secondary control channel broadcast fills in a site the decoder lacks: mixed provenance, no note.
    reset();
    (void)p25_announce_secondary_cc_channel(&g_opts, &g_state, 0x1001, 2, 3, 0);
    rc |= expect_int("sccb fill-in is decoded", (long)g_state.p2_siteid, 3);
    rc |= expect_int("sccb fill-in notes nothing", g_notes, 0);
    return rc;
}

/* The received identity record (dsd_state::rx_id) is noted at the same points, with the same messages' own values, and
   also takes the location registration area those messages carry and the NAC a Phase 2 network status carries. */
static int
test_received_identity(void) {
    int rc = 0;
    unsigned long long mac[24];
    const dsd_received_identity* id = &g_state.rx_id;

    // A TSBK RFSS status through the vPDU bridge: the site and LRA, under the SYSID it advertises.
    reset();
    rfss_mac(mac, 0x07, 0x7A, 0x1A3, 1, 2);
    process_MAC_VPDU_bridged_p1(&g_opts, &g_state, mac);
    rc |=
        expect_int("rx-id tsbk rfss parts", (long)id->valid, DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE | DSD_RXID_P25_LRA);
    rc |= expect_int("rx-id tsbk rfss sysid", id->p25_sysid, 0x1A3);
    rc |= expect_int("rx-id tsbk rfss site", id->p25_rfss * 1000L + id->p25_site, 1002);
    rc |= expect_int("rx-id tsbk rfss lra", id->p25_lra, 0x01);

    // A Phase 2 network status of the same system completes it, with its NAC; the explicit RFSS status too.
    network_mac(mac, 0x7B, 0xBEE00, 0x1A3);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("rx-id network completes the site", (long)id->valid,
                     DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE | DSD_RXID_P25_LRA | DSD_RXID_ACCESS);
    rc |= expect_int("rx-id network wacn", (long)id->p25_wacn, 0xBEE00);
    rc |= expect_int("rx-id network nac", id->access, 0x293);
    rc |= expect_int("rx-id network nac kind", id->access_kind, DSD_ACCESS_CODE_NAC);
    rfss_mac(mac, 0x00, 0xFA, 0x1A3, 5, 6);
    process_MAC_VPDU_crc(&g_opts, &g_state, 0, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("rx-id explicit rfss site", id->p25_rfss * 1000L + id->p25_site, 5006);

    // A hand-set seed of system A, then a checked network status of system B with the same NAC: B is received.
    reset();
    g_state.p2_hardset = 1;
    g_state.p2_wacn = 0xAAAAA;
    g_state.p2_sysid = 0x111;
    g_state.p2_cc = 0x293;
    network_mac(mac, 0xFB, 0xBEE00, 0x1A3);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("rx-id seed: the seed stays", (long)g_state.p2_wacn, 0xAAAAA);
    rc |= expect_int("rx-id seed: B's wacn", (long)id->p25_wacn, 0xBEE00);
    rc |= expect_int("rx-id seed: B's sysid", id->p25_sysid, 0x1A3);
    rc |= expect_int("rx-id seed: the nac carried", id->access, 0x293);

    // Another system on the same carrier (co-channel, another NAC): its network status carries the NAC that drops the
    // old system, and its own WACN and SYSID stay.
    reset();
    dsd_rxid_note_access(&g_state, DSD_RXID_FAMILY_P25, DSD_ACCESS_CODE_NAC, 0x111U);
    dsd_rxid_note_p25_network(&g_state, 0xAAAAAU, 0x222U);
    for (int i = 0; i < 2; ++i) {
        network_mac(mac, i == 0 ? 0x7B : 0xFB, 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("rx-id co-channel system parts", (long)id->valid,
                         DSD_RXID_ACCESS | DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_LRA);
        rc |= expect_int("rx-id co-channel wacn", (long)id->p25_wacn, 0xBEE00);
        rc |= expect_int("rx-id co-channel nac", id->access, 0x293);
        dsd_rxid_note_access(&g_state, DSD_RXID_FAMILY_P25, DSD_ACCESS_CODE_NAC, 0x111U);
    }

    // -F: broadcasts that failed their CRC note nothing.
    reset();
    network_mac(mac, 0x7B, 0xBEE00, 0x1A3);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
    rfss_mac(mac, 0x00, 0x7A, 0x1A3, 3, 4);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
    rc |= expect_int("rx-id failed crc notes nothing", (long)id->valid, 0);

    // An MBT RFSS status, then an MBT network status, bind by SYSID.
    reset();
    uint8_t mbt[48];
    mbt_rfss(mbt, 0x1A3, 2, 3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    mbt_network(mbt, 0xBEE00, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("rx-id mbt parts", (long)id->valid,
                     DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE | DSD_RXID_P25_LRA);

    // On a radio input, a checked outbound MBT names this carrier as the control channel of the system the record
    // holds. After a carrier boundary, a conventional carrier of another system names no control channel.
    reset();
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 851012500U;
    mbt_rfss(mbt, 0x1A3, 2, 3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    mbt_network(mbt, 0xBEE00, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("rx-id mbt control channel", (long)((id->valid & DSD_RXID_CC_FREQ) != 0U ? id->cc_freq_hz : 0U),
                     851012500L);
    dsd_rxid_reset(&g_state);
    g_opts.rtlsdr_center_freq = 852512500U;
    network_mac(mac, 0x7B, 0xBEE01, 0x2B4);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_int("rx-id conventional carrier has no control channel", (long)(id->valid & DSD_RXID_CC_FREQ), 0);
    rc |= expect_int("rx-id conventional carrier's system", id->p25_sysid, 0x2B4);

    // A voice LCW and a secondary control channel fill-in note nothing.
    reset();
    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 0x64, 8);
    put_bits(lcw, 16, 0xBEE00, 20);
    put_bits(lcw, 36, 0x1A3, 12);
    p25_lcw(&g_opts, &g_state, lcw, 0);
    (void)p25_announce_secondary_cc_channel(&g_opts, &g_state, 0x1001, 2, 3, 0);
    rc |= expect_int("rx-id lcw and fill-in note nothing", (long)id->valid, 0);
    return rc;
}

/* Issue #802 B7: a network status that passed its CRC proves the NAC it carries on this carrier, and each new proven
   NAC tells the search at once, from none included, even when the broadcast's WACN and SYSID (its site note) are
   unchanged: a final broadcast that changes the NAC under the same system is not lost. A repeat, or a broadcast that
   failed its CRC, tells it nothing. */
static int
test_network_status_proves_the_nac(void) {
    int rc = 0;
    unsigned long long mac[24];
    static const unsigned long long opcodes[2] = {0x7B, 0xFB};
    for (int i = 0; i < 2; ++i) {
        reset();
        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x293);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("nsb: the first proof notes", g_access_notes, 1);
        rc |= expect_int("nsb: the note reads the proven NAC", g_access_read, 0x293);
        rc |= expect_int("nsb: a call reads it", p2_nac_read(&g_state), 0x293);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("nsb: a repeat notes nothing", g_access_notes, 1);

        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x2A1);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("nsb: another NAC under the same system notes", g_access_notes, 2);
        rc |= expect_int("nsb: the note reads the new NAC", g_access_read, 0x2A1);
        rc |= expect_int("nsb: a call reads the new NAC", p2_nac_read(&g_state), 0x2A1);

        // -F: a broadcast that failed its CRC proves nothing.
        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x3B5);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
        rc |= expect_int("nsb: a failed CRC notes nothing", g_access_notes, 2);
        rc |= expect_int("nsb: a failed CRC keeps the proven NAC", p2_nac_read(&g_state), 0x2A1);
    }
    return rc;
}

/* Issue #802 B8: a hand-set seed (-X) stays the descrambler's, and a checked network status naming another NAC proves
   that NAC on this carrier: a call reads the broadcast's NAC, never nothing, also on a followed voice channel whose
   control channel update the broadcast cannot take. The latest proof wins. */
static int
test_network_status_proves_the_nac_over_a_hand_set_seed(void) {
    int rc = 0;
    unsigned long long mac[24];
    static const unsigned long long opcodes[2] = {0x7B, 0xFB};
    for (int i = 0; i < 2; ++i) {
        reset();
        g_state.p2_hardset = 1;
        g_state.p2_wacn = 0xBEE00;
        g_state.p2_sysid = 0x1A3;
        g_state.p2_cc = 0x123;
        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x293);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("hand-set 123, broadcast 293: the seed stays", (long)g_state.p2_cc, 0x123);
        rc |= expect_int("hand-set 123, broadcast 293: the seed is unproven", g_state.p2_cc_verified, 0);
        rc |= expect_int("hand-set 123, broadcast 293: a call reads 293", p2_nac_read(&g_state), 0x293);
        rc |= expect_int("hand-set 123, broadcast 293: one note", g_access_notes, 1);

        // A hand-set seed the broadcast confirms, then a co-channel broadcast naming another NAC under the same system.
        reset();
        g_state.p2_hardset = 1;
        g_state.p2_wacn = 0xBEE00;
        g_state.p2_sysid = 0x1A3;
        g_state.p2_cc = 0x293;
        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x293);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("hand-set A proven: the seed is proven", g_state.p2_cc_verified, 1);
        rc |= expect_int("hand-set A proven: a call reads A", p2_nac_read(&g_state), 0x293);
        rc |= expect_int("hand-set A proven: one note", g_access_notes, 1);
        network_mac_nac(mac, opcodes[i], 0xBEE00, 0x1A3, 0x2A1);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("then B: the seed stays A", (long)g_state.p2_cc, 0x293);
        rc |= expect_int("then B: a call reads B", p2_nac_read(&g_state), 0x2A1);
        rc |= expect_int("then B: one more note", g_access_notes, 2);

        // The carrier goes: nothing is proven until the next carrier proves its own.
        dsd_state_forget_p2_proof(&g_state);
        rc |= expect_int("after the carrier: a call reads nothing", p2_nac_read(&g_state), -1);

        // A followed voice channel (trunk_is_tuned) whose control channel update the broadcast cannot take: the seed
        // and the system stay as they were, and the NAC the checked broadcast carries is still this carrier's.
        reset();
        g_opts.trunk_is_tuned = 1;
        g_state.p2_hardset = 1;
        g_state.p2_wacn = 0xBEE00;
        g_state.p2_sysid = 0x1A3;
        g_state.p2_cc = 0x123;
        network_mac_nac(mac, opcodes[i], 0xABCDE, 0x2B4, 0x293);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("followed vc, update not taken: the system stays", (long)g_state.p2_wacn, 0xBEE00);
        rc |= expect_int("followed vc, update not taken: the seed stays", (long)g_state.p2_cc, 0x123);
        rc |= expect_int("followed vc, update not taken: the seed is unproven", g_state.p2_cc_verified, 0);
        rc |= expect_int("followed vc, update not taken: a call reads 293", p2_nac_read(&g_state), 0x293);
        rc |= expect_int("followed vc, update not taken: one note", g_access_notes, 1);
    }
    return rc;
}

/* A Phase 2 network status that passed its CRC gives the session one complete scrambling code, all three parts the
   broadcast's own, under a hand-set seed of another system too. One that failed its CRC (-F), or whose WACN, SYSID or
   NAC is zero or all ones (no site's code), gives none. */
static int
test_p2_nsb_notes_code(void) {
    int rc = 0;
    unsigned long long mac[24];
    static const unsigned long long opcodes[2] = {0x7B, 0xFB};
    static const uint32_t bad_wacn[4] = {0xFFFFF, 0xBEE00, 0xBEE00, 0xBEE00};
    static const uint16_t bad_sysid[4] = {0x1A3, 0xFFF, 0x1A3, 0x1A3};
    static const uint16_t bad_nac[4] = {0x293, 0x293, 0x000, 0xFFF};
    for (int i = 0; i < 2; ++i) {
        reset();
        network_mac(mac, opcodes[i], 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_code("p2 network notes its code", 1, CODE_OF(0xBEE00, 0x1A3, 0x293), DSD_P25P2_CODE_P2_NETWORK);

        reset();
        network_mac(mac, opcodes[i], 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 0);
        rc |= expect_code("failed-crc network notes no code", 0, 0, 0);

        reset();
        g_state.p2_hardset = 1;
        g_state.p2_wacn = 0xAAAAA;
        g_state.p2_sysid = 0x111;
        g_state.p2_cc = 0x222;
        network_mac(mac, opcodes[i], 0xBEE00, 0x1A3);
        process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
        rc |= expect_int("hand-set seed stays", (long)g_state.p2_wacn, 0xAAAAA);
        rc |= expect_code("hand-set seed: the broadcast's code", 1, CODE_OF(0xBEE00, 0x1A3, 0x293),
                          DSD_P25P2_CODE_P2_NETWORK);

        for (int b = 0; b < 4; ++b) {
            reset();
            network_mac_nac(mac, opcodes[i], bad_wacn[b], bad_sysid[b], bad_nac[b]);
            process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
            rc |= expect_code("a part that names no code notes no code", 0, 0, 0);
        }
    }
    return rc;
}

/* A Phase 1 network status that passed its CRC gives the session its WACN and SYSID with the NAC of the NID of the
   frame that carried it, never the received NAC state->nac keeps, the seed's NAC or the seed's WACN and SYSID. A frame
   whose NID gave no valid NAC pairs nothing (the site note stands). */
static int
test_p1_net_sts_pairs_frame_nac(void) {
    int rc = 0;
    uint8_t mbt[48];
    reset();
    g_state.p25_frame_nac = 0x2C1;
    g_state.p25_frame_nac_valid = 1;
    g_state.nac = 0x111;
    g_state.p2_wacn = 0xAAAAA;
    g_state.p2_sysid = 0x222;
    g_state.p2_cc = 0x333;
    mbt_network(mbt, 0xBEE00, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_code("mbt network pairs the frame nac", 1, CODE_OF(0xBEE00, 0x1A3, 0x2C1), DSD_P25P2_CODE_P1_NETWORK);

    reset();
    g_state.p25_frame_nac = 0x2C1;
    g_state.p25_frame_nac_valid = 0;
    g_state.nac = 0x2C1;
    g_state.p2_cc = 0x2C1;
    mbt_network(mbt, 0xBEE00, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_int("no frame nac: the site is still noted", g_notes, 1);
    rc |= expect_code("no frame nac: no code", 0, 0, 0);

    reset();
    g_state.p25_frame_nac = 0x2C1;
    g_state.p25_frame_nac_valid = 1;
    mbt_network(mbt, 0xFFFFF, 0x1A3);
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_code("an all-ones wacn names no code", 0, 0, 0);
    return rc;
}

/* A Phase 1 carrier visited right after a Phase 2 one (Signal search): the Phase 2 carrier's checked network status
   gives its code and leaves the decoder's seed on that system. The carrier boundary drops the frame NAC and the
   received NAC (dsd_engine_forget_carrier_code_values(), ENGINE_NO_CARRIER_RESET). On the Phase 1 carrier a frame whose
   NID gave no NAC pairs nothing, though the seed still holds the Phase 2 system's WACN and SYSID and an earlier NID
   left its NAC in state->nac and p2_cc; a voice LCW pairs nothing; a frame whose NID decoded pairs its own network
   status's WACN and SYSID with that NAC, never the previous carrier's. */
static int
test_frame_nac_cleared_at_boundary(void) {
    int rc = 0;
    unsigned long long mac[24];
    uint8_t mbt[48];
    reset();
    network_mac(mac, 0x7B, 0xBEE00, 0x1A3);
    process_MAC_VPDU_crc(&g_opts, &g_state, 1, P25_MAC_PDU_SIGNAL, mac, 1);
    rc |= expect_code("phase 2 carrier: its code", 1, CODE_OF(0xBEE00, 0x1A3, 0x293), DSD_P25P2_CODE_P2_NETWORK);
    rc |= expect_int("phase 2 carrier: the seed's wacn", (long)g_state.p2_wacn, 0xBEE00);

    /* The boundary, then an earlier NID of the Phase 1 carrier (NAC 0x2C1), then this frame's NID, which failed. */
    g_state.p25_frame_nac_valid = 0;
    g_state.nac = 0x2C1;
    g_state.p2_cc = 0x2C1;
    mbt_network(mbt, 0xCAFE1, 0x2B4);
    g_state.p2_hardset = 1; // keep the Phase 2 system's WACN/SYSID in the seed for the rest of this test
    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_code("phase 1 frame without a nid: no code", 1, CODE_OF(0xBEE00, 0x1A3, 0x293),
                      DSD_P25P2_CODE_P2_NETWORK);

    uint8_t lcw[72];
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 0x64, 8);
    put_bits(lcw, 16, 0xBEE00, 20);
    put_bits(lcw, 36, 0x1A3, 12);
    g_state.p25_frame_nac = 0x2C1;
    g_state.p25_frame_nac_valid = 1;
    p25_lcw(&g_opts, &g_state, lcw, 0);
    rc |= expect_code("phase 1 voice lcw: no code", 1, CODE_OF(0xBEE00, 0x1A3, 0x293), DSD_P25P2_CODE_P2_NETWORK);

    (void)p25_decode_pdu_trunking(&g_opts, &g_state, mbt, sizeof(mbt));
    rc |= expect_code("phase 1 frame with its nid: its own system's code", 2, CODE_OF(0xCAFE1, 0x2B4, 0x2C1),
                      DSD_P25P2_CODE_P1_NETWORK);
    return rc;
}

/* A voice LCW network status passes only a Reed-Solomon check that takes a large share of random input: it gives no
   code, with a valid frame NAC too. */
static int
test_lcw_never_notes_code(void) {
    uint8_t lcw[72];
    reset();
    g_state.p25_frame_nac = 0x2C1;
    g_state.p25_frame_nac_valid = 1;
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 0x64, 8);
    put_bits(lcw, 16, 0xBEE00, 20);
    put_bits(lcw, 36, 0x1A3, 12);
    p25_lcw(&g_opts, &g_state, lcw, 0);
    int rc = expect_int("lcw network is decoded", (long)g_state.p2_wacn, 0xBEE00);
    rc |= expect_code("lcw network notes no code", 0, 0, 0);
    return rc;
}

/* A recovered code's network note (D7) names only a usable system: a zero or all-ones WACN or SYSID gives none. */
static int
test_recovered_network_validity(void) {
    static const uint32_t wacn[5] = {0xBEE00, 0x00000, 0xFFFFF, 0xBEE00, 0xBEE00};
    static const uint16_t sysid[5] = {0x164, 0x164, 0x164, 0x000, 0xFFF};
    int rc = 0;
    for (int i = 0; i < 5; ++i) {
        reset();
        p25_search_note_recovered_network(&g_state, wacn[i], sysid[i]);
        rc |= expect_int("recovered network notes only a usable system", g_notes, i == 0 ? 1 : 0);
    }
    reset();
    p25_search_note_recovered_network(&g_state, 0xBEE00, 0x164);
    rc |= expect_int("recovered network kind", g_note.kind, DSD_SEARCH_SITE_NOTE_P25_NETWORK);
    rc |= expect_site("recovered network names the system", "WACN BEE00 \xC2\xB7 SYS 164");
    rc |= expect_int("recovered network leaves the received identity", (long)g_state.rx_id.valid, 0);
    return rc;
}

int
main(void) {
    dsd_signal_search_site_set(capture_site);
    dsd_signal_search_access_set(capture_access);
    dsd_signal_search_p25p2_code_set(capture_code);
    int rc = 0;
    rc |= test_vpdu_rfss();
    rc |= test_vpdu_network();
    rc |= test_mbt();
    rc |= test_lcw_and_fill_in();
    rc |= test_received_identity();
    rc |= test_network_status_proves_the_nac();
    rc |= test_network_status_proves_the_nac_over_a_hand_set_seed();
    rc |= test_p2_nsb_notes_code();
    rc |= test_p1_net_sts_pairs_frame_nac();
    rc |= test_frame_nac_cleared_at_boundary();
    rc |= test_lcw_never_notes_code();
    rc |= test_recovered_network_validity();
    dsd_signal_search_access_set(NULL);
    dsd_signal_search_site_set(NULL);
    dsd_signal_search_p25p2_code_set(NULL);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
