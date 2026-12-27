// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * P25 Phase 1 LCW site/control-channel broadcast tests, and the unit messages whose labels and fields follow
 * TIA-102.AABF-D §7.3 (Group Affiliation Query, Message Update and its Source ID Extension form, reserved LCO 43).
 *
 * Field layouts are aligned with sdrtrunk's LCSystemServiceBroadcast,
 * LCSecondaryControlChannelBroadcast, LCAdjacentSiteStatusBroadcast,
 * LCRFSSStatusBroadcast, and LCNetworkStatusBroadcast decoders. The state
 * expectations mirror the existing TSBK/MAC helper behavior in dsd-neo.
 */

#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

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

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
nmea_harris(const dsd_opts* opts, dsd_state* state, const uint8_t* body, const dsd_gps_report_ctx* ctx) {
    (void)opts;
    (void)state;
    (void)body;
    (void)ctx;
    return 0;
}

static int
expect_eq_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_eq_long(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: got %ld want %ld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_eq_u32(const char* tag, uint32_t got, uint32_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL %s: got 0x%X want 0x%X\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
put_bits(uint8_t* bits, int start, int width, unsigned long long value) {
    for (int i = 0; i < width; i++) {
        int shift = width - 1 - i;
        bits[start + i] = (uint8_t)((value >> shift) & 1ULL);
    }
}

static void
build_lcw(uint8_t* bits, uint8_t format) {
    DSD_MEMSET(bits, 0, 96);
    put_bits(bits, 0, 8, format);
}

static void
seed_fdma_iden(dsd_state* state, int iden, long base_hz, int spacing_125hz) {
    state->p25_iden_fdma[iden].base_freq = base_hz / 5L;
    state->p25_iden_fdma[iden].chan_type = 1;
    state->p25_iden_fdma[iden].chan_spac = spacing_125hz;
    state->p25_iden_fdma[iden].populated = 1;
    state->p25_chan_tdma_explicit[iden] |= 1U;
}

static const p25_nb_entry_t*
find_neighbor(const dsd_state* state, uint8_t rfss, uint8_t site) {
    for (int i = 0; i < state->p25_nb_count && i < P25_NB_MAX; i++) {
        if (state->p25_nb_entries[i].rfss == rfss && state->p25_nb_entries[i].site == site) {
            return &state->p25_nb_entries[i];
        }
    }
    return NULL;
}

static int
test_lcw_system_service_broadcast(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x60);
    put_bits(bits, 20, 4, 0x0A);
    put_bits(bits, 24, 24, 0x123456);
    put_bits(bits, 48, 24, 0xFEDCBA);

    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("ssb valid", state.p25_sys_services_valid, 1);
    rc |= expect_eq_u32("ssb available", state.p25_sys_services_available, 0x123456U);
    rc |= expect_eq_u32("ssb supported", state.p25_sys_services_supported, 0xFEDCBAU);
    rc |= expect_eq_int("ssb priority", state.p25_sys_services_request_priority, 0x0A);
    return rc;
}

static int
test_lcw_secondary_cc_implicit_resolves_and_filters(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);

    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x100A);
    put_bits(bits, 40, 8, 0x31);
    put_bits(bits, 48, 16, 0x1005);
    put_bits(bits, 64, 8, 0x32);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("sccb implicit notes rfss", (int)state.p2_rfssid, 2);
    rc |= expect_eq_int("sccb implicit notes site", (int)state.p2_siteid, 3);
    rc |= expect_eq_int("sccb implicit count", state.p25_secondary_cc_count, 2);
    rc |= expect_eq_long("sccb implicit ch a", state.p25_secondary_cc_entries[0].freq, 851125000L);
    rc |= expect_eq_long("sccb implicit ch b", state.p25_secondary_cc_entries[1].freq, 851062500L);
    rc |= expect_eq_int("sccb implicit ssc a", state.p25_secondary_cc_entries[0].ssc, 0x31);
    rc |= expect_eq_int("sccb implicit ssc b", state.p25_secondary_cc_entries[1].ssc, 0x32);

    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 9);
    put_bits(bits, 16, 8, 9);
    put_bits(bits, 24, 16, 0x1006);
    put_bits(bits, 40, 8, 0x44);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("sccb implicit foreign filtered", state.p25_secondary_cc_count, 2);

    /* A set with service class $00 is not valid (TIA-102.AABF-D 7.3.14); channel B repeating that A is B's own. */
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);
    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x1010);
    put_bits(bits, 40, 8, 0x00);
    put_bits(bits, 48, 16, 0x1010);
    put_bits(bits, 64, 8, 0x32);
    p25_lcw(&opts, &state, bits, 0);
    rc |= expect_eq_int("sccb implicit zero ssc a count", state.p25_secondary_cc_count, 1);
    rc |= expect_eq_int("sccb implicit b repeating an invalid a ssc", state.p25_secondary_cc_entries[0].ssc, 0x32);

    /* Neither set valid: the RFSS and site octets still name the site. */
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);
    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x1010);
    put_bits(bits, 48, 16, 0x1011);
    p25_lcw(&opts, &state, bits, 0);
    rc |= expect_eq_int("sccb implicit no valid set count", state.p25_secondary_cc_count, 0);
    rc |= expect_eq_int("sccb implicit no valid set fills the rfss", (int)state.p2_rfssid, 2);
    rc |= expect_eq_int("sccb implicit no valid set fills the site", (int)state.p2_siteid, 3);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_lcw_secondary_cc_explicit_resolves(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);

    build_lcw(bits, 0x66);
    put_bits(bits, 8, 8, 4);
    put_bits(bits, 16, 8, 5);
    put_bits(bits, 24, 16, 0x1002);
    put_bits(bits, 40, 16, 0x1003);
    put_bits(bits, 56, 8, 0x81);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("sccb explicit count", state.p25_secondary_cc_count, 1);
    rc |= expect_eq_long("sccb explicit downlink", state.p25_secondary_cc_entries[0].freq, 851025000L);
    rc |= expect_eq_int("sccb explicit rfss", state.p25_secondary_cc_entries[0].rfss, 4);
    rc |= expect_eq_int("sccb explicit site", state.p25_secondary_cc_entries[0].site, 5);
    rc |= expect_eq_int("sccb explicit ssc", state.p25_secondary_cc_entries[0].ssc, 0x81);
    /* CH-R is looked up too (without a line when it does not resolve) and learned. */
    rc |= expect_eq_long("sccb explicit learns ch-r", state.trunk_chan_map[0x1003], 851037500L);
    return rc;
}

/* A secondary control channel broadcast recovered only by a soft-erasure RS retry is no checked content: it prints, but
   names no secondary control channel and no hunt candidate (the CRC/FEC publication rule). */
static int
test_lcw_secondary_cc_soft_decode_not_stored(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    uint8_t bits[96];
    seed_fdma_iden(state, 1, 851000000L, 100);
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    state->p25_p1_lcw_soft = 1U;

    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x100A);
    put_bits(bits, 40, 8, 0x31);
    put_bits(bits, 48, 16, 0x1005);
    put_bits(bits, 64, 8, 0x32);
    p25_lcw(opts, state, bits, 0);

    build_lcw(bits, 0x66);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x1002);
    put_bits(bits, 40, 16, 0x1003);
    put_bits(bits, 56, 8, 0x81);
    p25_lcw(opts, state, bits, 0);

    rc |= expect_eq_int("sccb soft decode stores nothing", state->p25_secondary_cc_count, 0);
    rc |= expect_eq_long("sccbx soft decode learns no ch-r row", state->trunk_chan_map[0x1003], 0L);
    rc |= expect_eq_int("sccb soft decode leaves nothing pending", state->p25_pending_announcement_count, 0);
    const dsd_trunk_cc_candidates* cc = dsd_trunk_cc_candidates_peek(state);
    rc |= expect_eq_int("sccb soft decode adds no candidate", cc ? cc->count : 0, 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int
test_lcw_adjacent_site_implicit_and_explicit(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.p2_sysid = 0x123;
    seed_fdma_iden(&state, 1, 851000000L, 100);

    build_lcw(bits, 0x62);
    put_bits(bits, 8, 8, 0x44);
    put_bits(bits, 16, 4, 0x0B);
    put_bits(bits, 20, 12, 0x123);
    put_bits(bits, 32, 8, 6);
    put_bits(bits, 40, 8, 7);
    put_bits(bits, 48, 16, 0x100A);
    put_bits(bits, 64, 8, 0x22);
    p25_lcw(&opts, &state, bits, 0);

    const p25_nb_entry_t* implicit = find_neighbor(&state, 6, 7);
    rc |= expect_eq_int("adj implicit count", state.p25_nb_count, 1);
    rc |= expect_eq_int("adj implicit present", implicit != NULL, 1);
    if (implicit) {
        rc |= expect_eq_long("adj implicit freq", implicit->freq, 851125000L);
        rc |= expect_eq_int("adj implicit sysid", implicit->sysid, 0x123);
        rc |= expect_eq_int("adj implicit lra", implicit->lra, 0x44);
        rc |= expect_eq_int("adj implicit lra valid", implicit->lra_valid, 1);
        rc |= expect_eq_int("adj implicit cfva", implicit->cfva, 0x0B);
        rc |= expect_eq_int("adj implicit cfva valid", implicit->cfva_valid, 1);
    }

    build_lcw(bits, 0x67);
    put_bits(bits, 8, 8, 0x45);
    put_bits(bits, 16, 16, 0x1005);
    put_bits(bits, 32, 8, 6);
    put_bits(bits, 40, 8, 8);
    put_bits(bits, 48, 16, 0x1001);
    put_bits(bits, 64, 8, 0x90); // C/F/V/A = %1001 (TIA-102.AABF-D 7.3.25), reserved bits clear
    p25_lcw(&opts, &state, bits, 0);

    const p25_nb_entry_t* explicit_entry = find_neighbor(&state, 6, 8);
    rc |= expect_eq_int("adj explicit count", state.p25_nb_count, 2);
    rc |= expect_eq_int("adj explicit present", explicit_entry != NULL, 1);
    if (explicit_entry) {
        rc |= expect_eq_long("adj explicit freq", explicit_entry->freq, 851062500L);
        rc |= expect_eq_int("adj explicit lra", explicit_entry->lra, 0x45);
        rc |= expect_eq_int("adj explicit lra valid", explicit_entry->lra_valid, 1);
        rc |= expect_eq_int("adj explicit cfva", explicit_entry->cfva, 0x09);
        rc |= expect_eq_int("adj explicit cfva valid", explicit_entry->cfva_valid, 1);
    }
    /* CH-R is looked up too (without a line when it does not resolve) and learned. */
    rc |= expect_eq_long("adj explicit learns ch-r", state.trunk_chan_map[0x1001], 851012500L);

    /* A soft-erasure retry's flags print but never replace checked ones. */
    state.p25_p1_lcw_soft = 1U;
    put_bits(bits, 64, 8, 0x60);
    p25_lcw(&opts, &state, bits, 0);
    state.p25_p1_lcw_soft = 0U;
    explicit_entry = find_neighbor(&state, 6, 8);
    rc |= expect_eq_int("adj explicit soft decode present", explicit_entry != NULL, 1);
    if (explicit_entry) {
        rc |= expect_eq_int("adj explicit soft decode keeps checked cfva", explicit_entry->cfva, 0x09);
        rc |= expect_eq_int("adj explicit soft decode keeps cfva valid", explicit_entry->cfva_valid, 1);
    }
    return rc;
}

static int
test_lcw_rfss_status_implicit_and_explicit(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);
    /* A TSBK already found this site in failsoft. */
    state.p2_rfssid = 9;
    state.p2_siteid = 10;
    state.p25_site_network_active = 0;
    state.p25_site_network_active_valid = 1;

    build_lcw(bits, 0x63);
    put_bits(bits, 8, 8, 0x22);
    put_bits(bits, 16, 4, 0x01);
    put_bits(bits, 20, 12, 0x123);
    put_bits(bits, 32, 8, 9);
    put_bits(bits, 40, 8, 10);
    put_bits(bits, 48, 16, 0x100A);
    put_bits(bits, 64, 8, 0x77);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("rfss implicit lra valid", state.p25_site_lra_valid, 1);
    rc |= expect_eq_int("rfss implicit lra", state.p25_site_lra, 0x22);
    /* Octet 2 bits 7-4 of the LC form are Reserved (TIA-102.AABF-D 7.3.16); only the TSBK form has the A bit. The LC
       carries no flag, so it drops the one held rather than vouch for it. */
    rc |= expect_eq_int("rfss implicit drops the flag it does not carry", state.p25_site_network_active_valid, 0);
    rc |= expect_eq_int("rfss implicit reserved bit is no network active flag", state.p25_site_network_active, 0);
    rc |= expect_eq_int("rfss implicit rfss", (int)state.p2_rfssid, 9);
    rc |= expect_eq_int("rfss implicit site", (int)state.p2_siteid, 10);

    build_lcw(bits, 0x68);
    put_bits(bits, 8, 8, 0x33);
    put_bits(bits, 16, 16, 0x1003);
    put_bits(bits, 32, 8, 11);
    put_bits(bits, 40, 8, 12);
    put_bits(bits, 48, 16, 0x1006);
    put_bits(bits, 64, 8, 0x88);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("rfss explicit lra", state.p25_site_lra, 0x33);
    rc |= expect_eq_int("rfss explicit rfss", (int)state.p2_rfssid, 11);
    rc |= expect_eq_int("rfss explicit site", (int)state.p2_siteid, 12);
    state.p25_site_network_active_valid = 1;
    p25_lcw(&opts, &state, bits, 0);
    rc |= expect_eq_int("rfss explicit drops the flag it does not carry", state.p25_site_network_active_valid, 0);
    return rc;
}

static int
test_lcw_network_status_primary_cc_and_voice_guard(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    seed_fdma_iden(&state, 1, 851000000L, 100);

    build_lcw(bits, 0x64);
    put_bits(bits, 16, 20, 0xABCDE);
    put_bits(bits, 36, 12, 0x123);
    put_bits(bits, 48, 16, 0x100A);
    put_bits(bits, 64, 8, 0x55);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_long("nsb implicit cc", state.p25_cc_freq, 851125000L);
    rc |= expect_eq_long("nsb implicit trunk cc", state.trunk_cc_freq, 851125000L);
    rc |= expect_eq_long("nsb implicit lcn0", state.trunk_lcn_freq[0], 851125000L);
    rc |= expect_eq_long("nsb implicit wacn", (long)state.p2_wacn, 0xABCDE);
    rc |= expect_eq_int("nsb implicit sysid", (int)state.p2_sysid, 0x123);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.trunk_is_tuned = 1;
    state.p25_cc_freq = 851000000L;
    state.trunk_cc_freq = 851000000L;
    state.p2_wacn = 0x11111;
    state.p2_sysid = 0x222;
    seed_fdma_iden(&state, 1, 851000000L, 100);

    build_lcw(bits, 0x69);
    put_bits(bits, 8, 20, 0xABCDE);
    put_bits(bits, 28, 12, 0x123);
    put_bits(bits, 40, 16, 0x100A);
    put_bits(bits, 56, 16, 0x100B);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_long("nsb explicit voice guard cc", state.p25_cc_freq, 851000000L);
    rc |= expect_eq_long("nsb explicit voice guard trunk cc", state.trunk_cc_freq, 851000000L);
    rc |= expect_eq_long("nsb explicit voice guard wacn", (long)state.p2_wacn, 0x11111);
    rc |= expect_eq_int("nsb explicit voice guard sysid", (int)state.p2_sysid, 0x222);
    return rc;
}

static int
test_lcw_protection_parameter_still_updates_call_protection(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x65);
    put_bits(bits, 24, 8, 0x80);
    put_bits(bits, 32, 16, 0x1234);
    put_bits(bits, 48, 24, 0x010203);
    p25_lcw(&opts, &state, bits, 0);

    rc |= expect_eq_int("prot valid", state.p25_prot_valid, 1);
    rc |= expect_eq_int("prot algid", state.p25_prot_algid, 0x80);
    rc |= expect_eq_int("prot kid", state.p25_prot_kid, 0x1234);
    return rc;
}

static char g_lcw_out[4096];

/* Decode one LCW, keeping what it prints in g_lcw_out. */
static int
lcw_capturing(dsd_opts* opts, dsd_state* state, uint8_t* bits) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_lcw_unit_messages") != 0) {
        DSD_FPRINTF(stderr, "capture failed: %s\n", strerror(errno));
        return -1;
    }
    p25_lcw(opts, state, bits, 0);
    dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, g_lcw_out, sizeof g_lcw_out);
}

static int
expect_out(const char* tag, const char* needle, int present) {
    if ((strstr(g_lcw_out, needle) != NULL) != (present != 0)) {
        DSD_FPRINTF(stderr, "FAIL %s: '%s' %s in '%s'\n", tag, needle, present ? "missing" : "unexpected", g_lcw_out);
        return 1;
    }
    return 0;
}

/* LC 0x50 Group Affiliation Query (TIA-102.AABF-D §7.3.9): octets 1-2 reserved, Target Address 3-5, Source Address
   6-8. It asks a radio for its affiliation and carries no group, so it adds no affiliation. */
static int
test_lcw_0x50_query_no_ga_row(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x50);
    put_bits(bits, 24, 24, 0x123456);
    put_bits(bits, 48, 24, 0xFFFFFD);
    rc |= expect_eq_int("0x50 decoded", lcw_capturing(&opts, &state, bits), 0);
    rc |= expect_out("0x50 fields", "Group Affiliation Query - TGT 1193046 SRC 16777213", 1);
    rc |= expect_out("0x50 no group", "TG ", 0);
    rc |= expect_eq_int("0x50 adds no affiliation", state.p25_ga_count, 0);
    return rc;
}

/* LC 0x55 is Message Update (TIA-102.AABF-D §7.3.19: Message octets 1-2, Target 3-5, Source 6-8). */
static int
test_lcw_0x55_message_update(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x55);
    put_bits(bits, 8, 16, 0xBEEF);
    put_bits(bits, 24, 24, 100);
    put_bits(bits, 48, 24, 200);
    rc |= expect_eq_int("0x55 decoded", lcw_capturing(&opts, &state, bits), 0);
    rc |= expect_out("0x55 label and fields", "Message Update - MSG BEEF TGT 100 SRC 200", 1);
    rc |= expect_out("0x55 not a status update", "Status Update", 0);
    return rc;
}

/* LC 0x5B is Message Update - Source ID Extension Required (TIA-102.AABF-D §7.3.31, LCO 27), same fields. */
static int
test_lcw_0x5b_message_update_ext(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x5B);
    put_bits(bits, 8, 16, 0x0102);
    put_bits(bits, 24, 24, 300);
    put_bits(bits, 48, 24, 400);
    rc |= expect_eq_int("0x5B decoded", lcw_capturing(&opts, &state, bits), 0);
    rc |= expect_out("0x5B label", "Source ID Extension Required", 1);
    rc |= expect_out("0x5B fields", "MSG 0102 TGT 300 SRC 400", 1);
    rc |= expect_out("0x5B handled", "Unknown Format", 0);
    return rc;
}

/* LC 0x6B (LCO 43) is reserved (TIA-102.AABF-D Table 2: LCO 43-63 reserved): no message name. */
static int
test_lcw_0x6b_reserved(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    uint8_t bits[96];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    build_lcw(bits, 0x6B);
    rc |= expect_eq_int("0x6B decoded", lcw_capturing(&opts, &state, bits), 0);
    rc |= expect_out("0x6B not message update", "Message Update", 0);
    rc |= expect_out("0x6B unknown", "Unknown Format 6B", 1);
    return rc;
}

/* --- A link control that did not pass a hard RS decode stores nothing (issue #1136) ---
 *
 * Link control has no CRC, and the soft-erasure RS retry passes far more random input than a hard decode. Each site or
 * system broadcast below carries values that differ from the stored ones. Decoded hard, it changes the state (so the
 * vector means something); recovered by the soft retry, or handed over as uncorrectable, it still prints its fields,
 * says it was not applied, and leaves every byte of the state as it was. */

static void
fill_iden_update(uint8_t* bits) {
    build_lcw(bits, 0x58);
    put_bits(bits, 8, 4, 1);
    put_bits(bits, 30, 10, 50);
    put_bits(bits, 40, 32, 852000000UL / 5UL);
}

static void
fill_iden_update_vu(uint8_t* bits) {
    build_lcw(bits, 0x59);
    put_bits(bits, 8, 4, 4);
    put_bits(bits, 12, 4, 5);
    put_bits(bits, 30, 10, 100);
    put_bits(bits, 40, 32, 155000000UL / 5UL);
}

static void
fill_system_service(uint8_t* bits) {
    build_lcw(bits, 0x60);
    put_bits(bits, 20, 4, 0x0A);
    put_bits(bits, 24, 24, 0x123456);
    put_bits(bits, 48, 24, 0xFEDCBA);
}

static void
fill_secondary_cc(uint8_t* bits) {
    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x100A);
    put_bits(bits, 40, 8, 0x31);
}

static void
fill_adjacent(uint8_t* bits) {
    build_lcw(bits, 0x62);
    put_bits(bits, 8, 8, 0x44);
    put_bits(bits, 16, 4, 0x0B);
    put_bits(bits, 20, 12, 0x123);
    put_bits(bits, 32, 8, 7);
    put_bits(bits, 40, 8, 8);
    put_bits(bits, 48, 16, 0x1010);
    put_bits(bits, 64, 8, 0x70);
}

/* The kind of message the report shows: an adjacent site on an identifier the system never defines, which was parked. */
static void
fill_adjacent_unknown_iden(uint8_t* bits) {
    build_lcw(bits, 0x62);
    put_bits(bits, 20, 12, 0x123);
    put_bits(bits, 32, 8, 9);
    put_bits(bits, 40, 8, 40);
    put_bits(bits, 48, 16, 0x56B4);
    put_bits(bits, 64, 8, 0xF0);
}

static void
fill_rfss_status(uint8_t* bits) {
    build_lcw(bits, 0x63);
    put_bits(bits, 8, 8, 0x66);
    put_bits(bits, 20, 12, 0xABC);
    put_bits(bits, 32, 8, 21);
    put_bits(bits, 40, 8, 22);
    put_bits(bits, 48, 16, 0x1011);
    put_bits(bits, 64, 8, 0x70);
}

static void
fill_network_status(uint8_t* bits) {
    build_lcw(bits, 0x64);
    put_bits(bits, 16, 20, 0xABCDE);
    put_bits(bits, 36, 12, 0x456);
    put_bits(bits, 48, 16, 0x1012);
    put_bits(bits, 64, 8, 0x55);
}

static void
fill_protection(uint8_t* bits) {
    build_lcw(bits, 0x65);
    put_bits(bits, 24, 8, 0x84);
    put_bits(bits, 32, 16, 0x1234);
    put_bits(bits, 48, 24, 0x010203);
}

static void
fill_secondary_cc_explicit(uint8_t* bits) {
    build_lcw(bits, 0x66);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x1002);
    put_bits(bits, 40, 16, 0x1003);
    put_bits(bits, 56, 8, 0x81);
}

static void
fill_adjacent_explicit(uint8_t* bits) {
    build_lcw(bits, 0x67);
    put_bits(bits, 8, 8, 0x45);
    put_bits(bits, 16, 16, 0x1013);
    put_bits(bits, 32, 8, 9);
    put_bits(bits, 40, 8, 10);
    put_bits(bits, 48, 16, 0x1014);
    put_bits(bits, 64, 4, 0x09);
}

static void
fill_rfss_status_explicit(uint8_t* bits) {
    build_lcw(bits, 0x68);
    put_bits(bits, 8, 8, 0x33);
    put_bits(bits, 16, 16, 0x1015);
    put_bits(bits, 32, 8, 11);
    put_bits(bits, 40, 8, 12);
    put_bits(bits, 48, 16, 0x1016);
    put_bits(bits, 64, 8, 0x88);
}

static void
fill_network_status_explicit(uint8_t* bits) {
    build_lcw(bits, 0x69);
    put_bits(bits, 8, 20, 0xABCDE);
    put_bits(bits, 28, 12, 0x456);
    put_bits(bits, 40, 16, 0x1017);
    put_bits(bits, 56, 16, 0x1018);
}

/* The patch the baseline holds: supergroup 1111 with member 257. */
enum { BASELINE_SG = 1111, BASELINE_MEMBER = 257 };

/* Motorola Group Regroup Add (MFID 0x90, opcode 0x03): two more members for the baseline's supergroup. */
static void
fill_regroup_add(uint8_t* bits) {
    build_lcw(bits, 0x03);
    put_bits(bits, 8, 8, 0x90);
    put_bits(bits, 16, 16, BASELINE_SG);
    put_bits(bits, 32, 16, 258);
    put_bits(bits, 48, 16, 259);
}

/* Motorola Group Regroup Delete (MFID 0x90, opcode 0x04) naming the supergroup itself, which ends the whole patch,
   and its member. */
static void
fill_regroup_delete(uint8_t* bits) {
    build_lcw(bits, 0x04);
    put_bits(bits, 8, 8, 0x90);
    put_bits(bits, 16, 16, BASELINE_SG);
    put_bits(bits, 32, 16, BASELINE_SG);
    put_bits(bits, 48, 16, BASELINE_MEMBER);
}

typedef struct {
    const char* name; /* in failure messages */
    void (*fill)(uint8_t* bits);
    const char* label;       /* a fragment of the line its fields still print */
    int voice_tuned_hardset; /* the other baseline: voice-tuned on another control channel, with a hand-set seed */
} unchecked_case;

static const unchecked_case k_unchecked_cases[] = {
    {"0x58 identifier update", fill_iden_update, "Channel Identifier Update; Iden: 1", 0},
    {"0x59 identifier update VU", fill_iden_update_vu, "Channel Identifier Update VU; Iden: 4", 0},
    {"0x60 system service", fill_system_service, "SSA [123456]", 0},
    {"0x61 secondary CC", fill_secondary_cc, "CH A 100A", 0},
    {"0x62 adjacent site", fill_adjacent, "RFSS 7 Site 8 CH 1010", 0},
    {"0x62 adjacent site, unknown identifier", fill_adjacent_unknown_iden, "RFSS 9 Site 40 CH 56B4", 0},
    {"0x63 RFSS status", fill_rfss_status, "SYS ABC RFSS 21 Site 22", 0},
    {"0x64 network status", fill_network_status, "WACN ABCDE SYS 456", 0},
    {"0x64 network status, voice-tuned", fill_network_status, "WACN ABCDE SYS 456", 1},
    {"0x65 protection parameter", fill_protection, "KID [1234]", 0},
    {"0x66 secondary CC explicit", fill_secondary_cc_explicit, "CH-T 1002 CH-R 1003", 0},
    {"0x67 adjacent site explicit", fill_adjacent_explicit, "CH-T 1013 CH-R 1014", 0},
    {"0x68 RFSS status explicit", fill_rfss_status_explicit, "RFSS 11 Site 12", 0},
    {"0x69 network status explicit", fill_network_status_explicit, "WACN ABCDE SYS 456", 0},
    {"0x69 network status explicit, voice-tuned", fill_network_status_explicit, "WACN ABCDE SYS 456", 1},
    {"MFID90 regroup add", fill_regroup_add, "Group Regroup Add SG: 1111; GA1: 258; GA2: 259;", 0},
    {"MFID90 regroup delete", fill_regroup_delete, "Group Regroup Delete SG: 1111; GA1: 1111; GA2: 257;", 0},
};

/* A site the decoder knows: system BEE00.123, RFSS 2 site 3, its control channel, identifier 1, and a patch table that
   belongs to it, holding one patch. @p voice_tuned_hardset: following a call away from that control channel, with a hand-set seed (the
   state in which a network status changes neither the control channel nor the seed). */
static void
unchecked_baseline(dsd_opts* opts, dsd_state* state, int voice_tuned_hardset) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    seed_fdma_iden(state, 1, 851000000L, 100);
    state->p2_wacn = 0xBEE00;
    state->p2_sysid = 0x123;
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    state->p25_site_lra = 0x11;
    state->p25_site_lra_valid = 1;
    state->p25_site_network_active = 1;
    state->p25_site_network_active_valid = 1;
    state->p25_cc_freq = 851000000L;
    state->trunk_cc_freq = 851000000L;
    (void)dsd_p25_patch_note_system(state, 0xBEE00, 0x123);
    p25_patch_update(state, BASELINE_SG, 1, 1);
    p25_patch_add_wgid(state, BASELINE_SG, BASELINE_MEMBER);
    if (voice_tuned_hardset) {
        opts->trunk_is_tuned = 1;
        state->p2_hardset = 1;
    }
}

/* Whether two copies of the decoder state differ in any byte. The second is a byte copy of the first taken before the
   decode, so the padding is the same in both and every byte counts. */
static int
state_bytes_differ(const dsd_state* a, const dsd_state* b) {
    const unsigned char* pa = (const unsigned char*)a;
    const unsigned char* pb = (const unsigned char*)b;
    for (size_t i = 0; i < sizeof(*a); i++) {
        if (pa[i] != pb[i]) {
            return 1;
        }
    }
    return 0;
}

/* Decode the case's link control: @p kind 0 hard, 1 recovered by the soft-erasure retry, 2 uncorrectable. Returns
   whether any byte of the state changed, with the output in g_lcw_out. */
static int
unchecked_run(const unchecked_case* c, int kind, int* changed) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_state* before = (dsd_state*)calloc(1, sizeof(*before));
    if (!opts || !state || !before) {
        free(opts);
        free(state);
        free(before);
        return 1;
    }
    uint8_t bits[96];
    unchecked_baseline(opts, state, c->voice_tuned_hardset);
    c->fill(bits);
    state->p25_p1_lcw_soft = (uint8_t)(kind == 1);
    DSD_MEMCPY(before, state, sizeof(*state));

    int rc = 0;
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_lcw_unchecked") != 0) {
        DSD_FPRINTF(stderr, "capture failed: %s\n", strerror(errno));
        rc = 1;
    } else {
        p25_lcw(opts, state, bits, (uint8_t)(kind == 2));
        dsd_test_capture_stderr_end(&cap);
        rc = dsd_test_capture_stderr_read(&cap, g_lcw_out, sizeof g_lcw_out) != 0;
    }
    *changed = state_bytes_differ(before, state);
    dsd_state_ext_free_all(state);
    free(before);
    free(state);
    free(opts);
    return rc;
}

static int
test_lcw_unchecked_broadcasts_store_nothing(void) {
    int rc = 0;
    char tag[160];
    for (size_t i = 0; i < sizeof(k_unchecked_cases) / sizeof(k_unchecked_cases[0]); i++) {
        const unchecked_case* c = &k_unchecked_cases[i];
        int changed = 0;

        rc |= unchecked_run(c, 0, &changed);
        DSD_SNPRINTF(tag, sizeof tag, "%s: a hard decode is applied", c->name);
        rc |= expect_eq_int(tag, changed, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: a hard decode says nothing of it", c->name);
        rc |= expect_out(tag, "not applied", 0);

        rc |= unchecked_run(c, 1, &changed);
        DSD_SNPRINTF(tag, sizeof tag, "%s: a soft decode changes nothing", c->name);
        rc |= expect_eq_int(tag, changed, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: a soft decode still prints its fields", c->name);
        rc |= expect_out(tag, c->label, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: a soft decode says it was not applied", c->name);
        rc |= expect_out(tag, " (soft decode; not applied)", 1);

        rc |= unchecked_run(c, 2, &changed);
        DSD_SNPRINTF(tag, sizeof tag, "%s: an uncorrectable word changes nothing", c->name);
        rc |= expect_eq_int(tag, changed, 0);
        DSD_SNPRINTF(tag, sizeof tag, "%s: an uncorrectable word says it was not applied", c->name);
        rc |= expect_out(tag, " (FEC failed; not applied)", 1);
    }
    return rc;
}

/* The explicit forms name a receive channel beside the one they announce. On a hard decode whose CH-T resolves and
   whose CH-R is on an identifier the system has not defined, nothing is printed for CH-R: the broadcast repeats, and
   the old lookup printed "missing iden" on every reception (issue #1136). CH-T is still stored. */
static int
test_lcw_explicit_forms_say_nothing_of_an_unresolved_chr(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    uint8_t bits[96];
    seed_fdma_iden(state, 1, 851000000L, 100);
    state->p2_sysid = 0x123;

    build_lcw(bits, 0x66);
    put_bits(bits, 8, 8, 2);
    put_bits(bits, 16, 8, 3);
    put_bits(bits, 24, 16, 0x1002);
    put_bits(bits, 40, 16, 0x5003);
    put_bits(bits, 56, 8, 0x81);
    rc |= expect_eq_int("0x66 decoded", lcw_capturing(opts, state, bits), 0);
    rc |= expect_out("0x66 unresolved CH-R prints nothing", "missing iden", 0);
    rc |= expect_eq_int("0x66 CH-T stored", state->p25_secondary_cc_count, 1);

    build_lcw(bits, 0x67);
    put_bits(bits, 8, 8, 0x45);
    put_bits(bits, 16, 16, 0x1013);
    put_bits(bits, 32, 8, 9);
    put_bits(bits, 40, 8, 10);
    put_bits(bits, 48, 16, 0x5004);
    put_bits(bits, 64, 4, 0x09);
    rc |= expect_eq_int("0x67 decoded", lcw_capturing(opts, state, bits), 0);
    rc |= expect_out("0x67 unresolved CH-R prints nothing", "missing iden", 0);
    rc |= expect_eq_int("0x67 CH-T stored", find_neighbor(state, 9, 10) != NULL, 1);

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* A hard Secondary Control Channel Broadcast (0x61) of RFSS @p rfss site @p site naming channel @p channel. */
static void
send_secondary_cc(dsd_opts* opts, dsd_state* state, uint8_t rfss, uint8_t site, uint16_t channel) {
    uint8_t bits[96];
    build_lcw(bits, 0x61);
    put_bits(bits, 8, 8, rfss);
    put_bits(bits, 16, 8, site);
    put_bits(bits, 24, 16, channel);
    put_bits(bits, 40, 8, 0x31);
    p25_lcw(opts, state, bits, 0);
}

/* A hard Channel Identifier Update (0x58) for identifier @p iden: base @p base_hz, 12.5 kHz spacing. */
static void
send_iden_update(dsd_opts* opts, dsd_state* state, int iden, unsigned long base_hz) {
    uint8_t bits[96];
    build_lcw(bits, 0x58);
    put_bits(bits, 8, 4, (unsigned long long)iden);
    put_bits(bits, 30, 10, 100);
    put_bits(bits, 40, 32, base_hz / 5UL);
    p25_lcw(opts, state, bits, 0);
}

/* The secondary control channel rows of RFSS 2 site 3 that name @p freq, or (@p by_channel) channel @p channel. */
static int
secondary_rows(const dsd_state* state, long freq, uint16_t channel, int by_channel) {
    int n = 0;
    for (int i = 0; i < state->p25_secondary_cc_count && i < P25_SECONDARY_CC_MAX; i++) {
        const p25_secondary_cc_entry_t* e = &state->p25_secondary_cc_entries[i];
        if (e->freq != 0 && (by_channel ? e->channel == channel : e->freq == freq)) {
            n++;
        }
    }
    return n;
}

/* Secondary control channel rows after a remap (issue #1136). A site's rows are one per frequency: a row is the same as
   an announcement that names its channel or its frequency. Channel A (0x100A, identifier 1) is at 851125000 Hz and B
   (0x2014, identifier 2) at 851250000 Hz; then identifier 1 is corrected so that A is at 851250000 Hz, and A is
   announced again. Before, the first matching row took the update and the other stayed: announced A first, two rows
   named 851250000 Hz; announced B first, B's row became A and A's old row stayed at 851125000 Hz, naming A twice. Both
   orders now end with one row, A at 851250000 Hz. */
static int
test_lcw_secondary_cc_rows_merge_after_remap(void) {
    int rc = 0;
    for (int b_first = 0; b_first < 2; b_first++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        char tag[96];
        state->p2_rfssid = 2;
        state->p2_siteid = 3;
        send_iden_update(opts, state, 1, 851000000UL);
        send_iden_update(opts, state, 2, 851000000UL);
        send_secondary_cc(opts, state, 2, 3, b_first ? 0x2014 : 0x100A);
        send_secondary_cc(opts, state, 2, 3, b_first ? 0x100A : 0x2014);
        DSD_SNPRINTF(tag, sizeof tag, "%s: two rows before the remap", b_first ? "B first" : "A first");
        rc |= expect_eq_int(tag, state->p25_secondary_cc_count, 2);

        send_iden_update(opts, state, 1, 851125000UL);
        send_secondary_cc(opts, state, 2, 3, 0x100A);
        DSD_SNPRINTF(tag, sizeof tag, "%s: one row after the remap", b_first ? "B first" : "A first");
        rc |= expect_eq_int(tag, state->p25_secondary_cc_count, 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: one row on the frequency", b_first ? "B first" : "A first");
        rc |= expect_eq_int(tag, secondary_rows(state, 851250000L, 0, 0), 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: one row for the channel", b_first ? "B first" : "A first");
        rc |= expect_eq_int(tag, secondary_rows(state, 0, 0x100A, 1), 1);
        DSD_SNPRINTF(tag, sizeof tag, "%s: no row on the old frequency", b_first ? "B first" : "A first");
        rc |= expect_eq_int(tag, secondary_rows(state, 851125000L, 0, 0), 0);
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
    }
    return rc;
}

int
main(void) {
    int rc = 0;

    rc |= test_lcw_0x50_query_no_ga_row();
    rc |= test_lcw_0x55_message_update();
    rc |= test_lcw_0x5b_message_update_ext();
    rc |= test_lcw_0x6b_reserved();
    rc |= test_lcw_system_service_broadcast();
    rc |= test_lcw_secondary_cc_implicit_resolves_and_filters();
    rc |= test_lcw_secondary_cc_explicit_resolves();
    rc |= test_lcw_secondary_cc_soft_decode_not_stored();
    rc |= test_lcw_secondary_cc_rows_merge_after_remap();
    rc |= test_lcw_adjacent_site_implicit_and_explicit();
    rc |= test_lcw_rfss_status_implicit_and_explicit();
    rc |= test_lcw_network_status_primary_cc_and_voice_guard();
    rc |= test_lcw_protection_parameter_still_updates_call_protection();
    rc |= test_lcw_unchecked_broadcasts_store_nothing();
    rc |= test_lcw_explicit_forms_say_nothing_of_an_unresolved_chr();

    if (rc == 0) {
        DSD_FPRINTF(stderr, "\nAll test_p25_lcw_site_broadcasts tests PASSED\n");
    } else {
        DSD_FPRINTF(stderr, "\nSome test_p25_lcw_site_broadcasts tests FAILED\n");
    }
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
