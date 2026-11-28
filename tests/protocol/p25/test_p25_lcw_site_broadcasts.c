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
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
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
    rc |= test_lcw_adjacent_site_implicit_and_explicit();
    rc |= test_lcw_rfss_status_implicit_and_explicit();
    rc |= test_lcw_network_status_primary_cc_and_voice_guard();
    rc |= test_lcw_protection_parameter_still_updates_call_protection();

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
