// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* P25 announcements parked for want of a channel identifier (issue #1136): how long one stays, what it prints, and
 * what withdraws it. Every case runs on the test decode clock with stderr captured at the default verbosity. */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#define T0_S          1000ULL
#define NS_PER_S      1000000000ULL
#define MISSING_IDEN  "missing iden"
#define OUT_OF_RANGE  "refusing tune"
#define TDMA_FALLBACK "fallback denom"

static dsd_opts* g_opts;
static dsd_state* g_state;
static char g_out[16384];
static int g_rc;

static void
check(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_rc = 1;
    }
}

static void
clock_at(uint64_t seconds_after_t0) {
    dsd_decode_clock_test_set_ns((T0_S + seconds_after_t0) * NS_PER_S);
}

/* A fresh system at T0: identifier 1 defined (851 MHz, 12.5 kHz), every other one not. */
static void
reset(void) {
    dsd_state_ext_free_all(g_state);
    DSD_MEMSET(g_opts, 0, sizeof(*g_opts));
    DSD_MEMSET(g_state, 0, sizeof(*g_state));
    g_opts->verbose = 2; /* the decoder's default */
    g_state->p25_iden_fdma[1].base_freq = 851000000L / 5L;
    g_state->p25_iden_fdma[1].chan_type = 1;
    g_state->p25_iden_fdma[1].chan_spac = 100;
    g_state->p25_iden_fdma[1].populated = 1;
    g_state->p25_chan_tdma_explicit[1] |= 1U;
    dsd_decode_clock_use_test(T0_S * NS_PER_S);
}

static void
seed_fdma_iden(int iden, long base_hz, int spacing_125hz) {
    g_state->p25_iden_fdma[iden].base_freq = base_hz / 5L;
    g_state->p25_iden_fdma[iden].chan_type = 1;
    g_state->p25_iden_fdma[iden].chan_spac = spacing_125hz;
    g_state->p25_iden_fdma[iden].populated = 1;
    g_state->p25_chan_tdma_explicit[iden] |= 1U;
}

static int
count_of(const char* needle) {
    int n = 0;
    const size_t len = strlen(needle);
    for (const char* p = strstr(g_out, needle); p != NULL; p = strstr(p + len, needle)) {
        n++;
    }
    return n;
}

typedef void (*step_fn)(void);

/* Run @p step with stderr kept in g_out. */
static void
capturing(step_fn step) {
    dsd_test_capture_stderr cap;
    g_out[0] = '\0';
    if (dsd_test_capture_stderr_begin(&cap, "p25_pending") != 0) {
        DSD_FPRINTF(stderr, "capture failed: %s\n", strerror(errno));
        g_rc = 1;
        step();
        return;
    }
    step();
    dsd_test_capture_stderr_end(&cap);
    if (dsd_test_capture_stderr_read(&cap, g_out, sizeof g_out) != 0) {
        DSD_FPRINTF(stderr, "capture read failed: %s\n", strerror(errno));
        g_rc = 1;
    }
}

static p25_neighbor_channel_announcement_t g_neighbor;
static int g_announce_result;

static void
step_announce_neighbor(void) {
    g_announce_result = p25_announce_neighbor_channel(g_opts, g_state, &g_neighbor);
}

static void
step_retry_100(void) {
    for (int i = 0; i < 100; i++) {
        p25_resolve_pending_announcements(g_opts, g_state);
    }
}

static void
step_retry_once(void) {
    p25_resolve_pending_announcements(g_opts, g_state);
}

static int
parked(void) {
    return g_state->p25_pending_announcement_count;
}

static const p25_nb_entry_t*
neighbor_of(uint8_t rfss, uint8_t site) {
    for (int i = 0; i < g_state->p25_nb_count && i < P25_NB_MAX; i++) {
        if (g_state->p25_nb_entries[i].rfss == rfss && g_state->p25_nb_entries[i].site == site) {
            return &g_state->p25_nb_entries[i];
        }
    }
    return NULL;
}

/* The report's own case: an adjacent site on identifier 5, which the system never defines. One line when it is
   parked, none in a hundred retries, still parked five minutes after it was heard, gone after that. */
static void
test_unresolved_neighbor_is_reported_once_and_expires(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40, .lra_valid = 1U, .cfva_valid = 1U};

    capturing(step_announce_neighbor);
    check(g_announce_result == 0, "unresolved: the announcement is not resolved");
    check(parked() == 1, "unresolved: it is parked");
    check(count_of(MISSING_IDEN) == 1, "unresolved: one line when it is parked");

    capturing(step_retry_100);
    check(count_of(MISSING_IDEN) == 0, "unresolved: a retry prints nothing");
    check(count_of(OUT_OF_RANGE) == 0, "unresolved: a retry refuses nothing aloud");
    check(parked() == 1, "unresolved: retries leave it parked");

    clock_at(300);
    capturing(step_retry_once);
    check(parked() == 1, "unresolved: parked five minutes after it was heard");

    clock_at(301);
    capturing(step_retry_once);
    check(parked() == 0, "unresolved: gone after five minutes");
    check(g_out[0] == '\0', "unresolved: dropped without a line");
    check(g_state->p25_nb_count == 0, "unresolved: no neighbor was recorded");
}

/* The same announcement coming again refreshes the entry and prints nothing; five minutes run from the last one. */
static void
test_reannouncement_refreshes_silently(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);

    clock_at(240);
    capturing(step_announce_neighbor);
    check(parked() == 1, "refresh: still one entry");
    check(count_of(MISSING_IDEN) == 0, "refresh: a parked announcement heard again prints nothing");

    clock_at(301);
    capturing(step_retry_once);
    check(parked() == 1, "refresh: five minutes run from the last announcement");

    clock_at(240 + 301);
    capturing(step_retry_once);
    check(parked() == 0, "refresh: gone five minutes after the last announcement");
}

/* An identifier that arrives in time still resolves the parked neighbor, with what the announcement carried. */
static void
test_resolution_before_expiry_records_the_neighbor(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .sysid = 0x123, .rfss = 9, .site = 40, .lra = 0x44, .lra_valid = 1U};
    capturing(step_announce_neighbor);

    clock_at(299);
    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    check(parked() == 0, "resolve: the entry left the list");
    const p25_nb_entry_t* nb = neighbor_of(9, 40);
    check(nb != NULL && nb->freq == 852012500L, "resolve: the neighbor has its frequency");
    check(nb != NULL && nb->sysid == 0x123 && nb->lra_valid == 1 && nb->lra == 0x44,
          "resolve: with the announcement's own fields");
}

/* An announcement that comes again after its five minutes is a new one: parked afresh, and reported. */
static void
test_reannouncement_after_expiry_is_new(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x56B4, .wacn = 0xABCDE, .sysid = 0x123, .rfss = 9, .site = 40, .wacn_valid = 1U};
    capturing(step_announce_neighbor);

    clock_at(301); /* no retry and no tick in between */
    g_neighbor.wacn_valid = 0U;
    capturing(step_announce_neighbor);
    check(parked() == 1, "late repeat: one entry");
    check(count_of(MISSING_IDEN) == 1, "late repeat: reported as a new announcement");
    check(g_state->p25_pending_announcements[0].wacn_valid == 0, "late repeat: the expired entry's WACN is gone");
}

/* A stamp ahead of the clock (a clock set back) is not old. */
static void
test_clock_set_back_keeps_the_entry(void) {
    reset();
    clock_at(1000);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(0);
    capturing(step_retry_once);
    check(parked() == 1, "clock back: kept");
    capturing(step_announce_neighbor);
    check(parked() == 1 && count_of(MISSING_IDEN) == 0, "clock back: still the same parked announcement");
}

/* On a Phase 2 system the unknown-TDMA fallback note is part of a failed lookup: once when parked, never on a retry. */
static void
test_phase2_fallback_note_is_not_repeated(void) {
    reset();
    g_state->p25_sys_is_tdma = 1;
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    check(count_of(TDMA_FALLBACK) == 1 && count_of(MISSING_IDEN) == 1,
          "phase 2: one failed lookup's lines when parked");
    capturing(step_retry_100);
    check(g_out[0] == '\0', "phase 2: a retry prints nothing at all");
    capturing(step_announce_neighbor);
    check(g_out[0] == '\0', "phase 2: a repeat prints nothing at all");
}

/* A channel on a defined identifier that computes past the tuner's range is parked and retried the same way. */
static void
test_out_of_range_channel_is_reported_once(void) {
    reset();
    g_state->p25_iden_fdma[2].populated = 1;
    g_state->p25_iden_fdma[2].chan_type = 1;
    g_state->p25_iden_fdma[2].base_freq = 429496729L; /* * 5 = 2147483645 Hz: channel 1 crosses the ceiling */
    g_state->p25_iden_fdma[2].chan_spac = 100;
    g_state->p25_chan_tdma_explicit[2] |= 1U;
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x2001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    check(parked() == 1 && count_of(OUT_OF_RANGE) == 1, "out of range: parked with one line");
    capturing(step_retry_100);
    check(g_out[0] == '\0', "out of range: a retry prints nothing");
    clock_at(301);
    capturing(step_retry_once);
    check(parked() == 0, "out of range: gone after five minutes");
}

static uint16_t g_scc_channel;
static uint8_t g_scc_ssc;

static void
step_announce_secondary(void) {
    g_announce_result = p25_announce_secondary_cc_channel(g_opts, g_state, g_scc_channel, 1, 2, g_scc_ssc);
}

/* A secondary control channel announcement waits, repeats and expires as a neighbor does. */
static void
test_secondary_cc_expires_the_same_way(void) {
    reset();
    g_state->p2_rfssid = 1;
    g_state->p2_siteid = 2;
    g_scc_channel = 0x500A;
    g_scc_ssc = 0x31;
    capturing(step_announce_secondary);
    check(g_announce_result == 0 && parked() == 1, "secondary: parked");
    check(count_of(MISSING_IDEN) == 1, "secondary: one line when parked");
    capturing(step_announce_secondary);
    check(g_out[0] == '\0', "secondary: a repeat prints nothing");
    capturing(step_retry_100);
    check(g_out[0] == '\0', "secondary: a retry prints nothing");
    clock_at(301);
    capturing(step_retry_once);
    check(parked() == 0 && g_state->p25_secondary_cc_count == 0, "secondary: gone after five minutes, never promoted");
}

static void
step_tick(void) {
    p25_pending_tick(g_state);
}

/* The periodic tick drops what is past its time and leaves the rest, without retrying or printing. */
static void
test_tick_drops_only_the_expired(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(200);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 9, .site = 41};
    capturing(step_announce_neighbor);
    check(parked() == 2, "tick: two parked");

    clock_at(300);
    capturing(step_tick);
    check(parked() == 2, "tick: both within their time");
    clock_at(301);
    seed_fdma_iden(5, 852000000L, 100); /* resolvable now: the tick still only ages */
    capturing(step_tick);
    check(parked() == 1 && g_state->p25_pending_announcements[0].site == 41, "tick: the older one is dropped");
    check(g_state->p25_nb_count == 0 && g_out[0] == '\0', "tick: it neither retries nor prints");
    check(g_state->p25_pending_announcements[1].populated == 0, "tick: the freed slot is cleared");
}

static void
step_trunking_tick(void) {
    p25_sm_tick_ctx(p25_sm_get_ctx(), g_opts, g_state);
}

/* The trunking tick ages the list beside the neighbor table, so an entry goes without an Identifier Update. */
static void
test_trunking_tick_ages_the_list(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(300);
    capturing(step_trunking_tick);
    check(parked() == 1, "trunking tick: within its time");
    clock_at(301);
    capturing(step_trunking_tick);
    check(parked() == 0, "trunking tick: dropped by the tick alone");
}

/* A full list with expired, resolvable, unresolved and wrong-site entries mixed: one pass sorts them out. */
static void
test_retry_pass_sorts_a_full_list(void) {
    reset();
    g_state->p2_rfssid = 1;
    g_state->p2_siteid = 2;
    for (int i = 0; i < P25_PENDING_ANNOUNCEMENT_MAX; i++) {
        clock_at((uint64_t)(i % 4 == 0 ? 0 : 100));
        if (i % 4 == 3) { /* a secondary of the current site, on identifier 6 */
            (void)p25_announce_secondary_cc_channel(g_opts, g_state, (uint16_t)(0x6000 + i), 1, 2, 0x40);
        } else { /* neighbors: i % 4 == 0 old, 1 on identifier 5 (arrives below), 2 on identifier 7 (never) */
            const p25_neighbor_channel_announcement_t nb = {.channel = (uint16_t)((i % 4 == 2 ? 0x7000 : 0x5000) + i),
                                                            .sysid = 0x123,
                                                            .rfss = 3,
                                                            .site = (uint8_t)(10 + i)};
            (void)p25_announce_neighbor_channel(g_opts, g_state, &nb);
        }
    }
    check(parked() == P25_PENDING_ANNOUNCEMENT_MAX, "full list: every slot used");

    clock_at(350);          /* the i % 4 == 0 entries are past their time */
    g_state->p2_siteid = 9; /* the secondaries are another site's now */
    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    check(parked() == P25_PENDING_ANNOUNCEMENT_MAX / 4, "full list: only the unresolved neighbors stay");
    check(g_state->p25_nb_count == P25_PENDING_ANNOUNCEMENT_MAX / 4,
          "full list: the resolvable neighbors are recorded");
    check(g_state->p25_secondary_cc_count == 0, "full list: no secondary of another site is promoted");
    for (int i = 0; i < P25_PENDING_ANNOUNCEMENT_MAX; i++) {
        const p25_pending_announcement_t* e = &g_state->p25_pending_announcements[i];
        if (i < parked()) {
            check(e->populated == 1 && (e->channel & 0xF000U) == 0x7000U, "full list: the survivors are compacted");
        } else {
            check(e->populated == 0 && e->channel == 0, "full list: the freed slots are cleared");
        }
    }
    check(count_of(MISSING_IDEN) == 0, "full list: the pass prints no failure");
}

/* A secondary made resolvable another way (a channel map row) and announced again with a new service class: the parked
   copy goes with it, so a later retry cannot bring the older service class back. */
static void
test_resolved_secondary_withdraws_its_parked_copy(void) {
    reset();
    g_state->p2_rfssid = 1;
    g_state->p2_siteid = 2;
    g_scc_channel = 0x500A;
    g_scc_ssc = 0x31;
    capturing(step_announce_secondary);
    check(parked() == 1, "secondary withdraw: parked");

    dsd_state_set_trunk_chan_freq(g_state, 0x500A, 853000000L);
    g_scc_ssc = 0x32;
    capturing(step_announce_secondary);
    check(g_announce_result == 1 && parked() == 0, "secondary withdraw: resolved, and the parked copy is gone");
    check(g_state->p25_secondary_cc_count == 1 && g_state->p25_secondary_cc_entries[0].ssc == 0x32,
          "secondary withdraw: the newer service class is stored");

    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    check(g_state->p25_secondary_cc_count == 1 && g_state->p25_secondary_cc_entries[0].ssc == 0x32,
          "secondary withdraw: a later retry brings nothing older back");
}

/* Site 9/40 parks a channel that does not resolve and then announces one that does: the parked channel is withdrawn,
   so its identifier arriving later cannot replace the newer frequency. */
static void
test_resolved_neighbor_withdraws_the_sites_parked_channel(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    g_neighbor.channel = 0x100A;
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 0, "site withdraw: the newer announcement withdrew the parked one");

    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    const p25_nb_entry_t* nb = neighbor_of(9, 40);
    check(nb != NULL && nb->freq == 851125000L, "site withdraw: the newer frequency stands");
    check(g_state->p25_nb_count == 1, "site withdraw: one record for the site");
}

/* The parked entry was heard before the System ID was known; the announcement that resolves names it. */
static void
test_withdrawal_matches_an_unknown_system_id(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100A, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    check(parked() == 0, "unknown sysid: the parked entry of the same RFSS and site is withdrawn");

    /* A different known System ID is another site. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x456, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100B, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    check(parked() == 1 && g_state->p25_pending_announcements[0].sysid == 0x456,
          "unknown sysid: another system's parked site stays");
}

/* Two parked neighbors that differ only in WACN: an announcement naming one WACN withdraws that one alone. */
static void
test_withdrawal_respects_the_wacn(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .wacn = 0xAAAAA, .sysid = 0x123, .rfss = 4, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x6001, .wacn = 0xBBBBB, .sysid = 0x123, .rfss = 4, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    check(parked() == 2, "wacn: two networks' sites parked apart");

    /* An announcement without a WACN does not say which network's site it means: both stay. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100B, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 2, "wacn: an announcement without one withdraws neither");

    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x100A, .wacn = 0xAAAAA, .sysid = 0x123, .rfss = 4, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    check(parked() == 1 && g_state->p25_pending_announcements[0].wacn == 0xBBBBB, "wacn: only the same network's goes");
}

/* An announcement that names no RFSS or site names no site: it withdraws its own parked copy and nothing else. */
static void
test_withdrawal_without_a_site_is_exact(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x6001};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100A};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 2, "no site: other channels stay parked");

    dsd_state_set_trunk_chan_freq(g_state, 0x5001, 853000000L);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 1 && g_state->p25_pending_announcements[0].channel == 0x6001,
          "no site: its own parked copy goes when it resolves");
}

/* The list keeps the order of the last announcements, so a retry that resolves two parked announcements of one site
   applies the newer last. Withdrawing another entry in between must not reorder them. */
static void
test_retry_applies_the_newer_announcement_last(void) {
    reset();
    /* An unrelated neighbor first, then site 4/5 twice: the older without a System ID and "site failure", the newer
       with one and "current, network active". */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x7001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .sysid = 0, .rfss = 4, .site = 5, .cfva = 0x4, .cfva_valid = 1U};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5, .cfva = 0x3, .cfva_valid = 1U};
    capturing(step_announce_neighbor);
    check(parked() == 3, "order: three parked");

    /* The unrelated one resolves and leaves the list. */
    dsd_state_set_trunk_chan_freq(g_state, 0x7001, 857000000L);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x7001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    check(parked() == 2, "order: the unrelated neighbor left");

    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    const p25_nb_entry_t* nb = neighbor_of(4, 5);
    check(parked() == 0 && nb != NULL && nb->cfva == 0x3, "order: the newer announcement's flags stand");
}

/* The same with two channels of one site, and with the older one announced again: the last announced wins. */
static void
test_retry_follows_the_last_announcement(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x7001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_neighbor.channel = 0x5002;
    capturing(step_announce_neighbor);
    dsd_state_set_trunk_chan_freq(g_state, 0x7001, 857000000L);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x7001, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);

    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    const p25_nb_entry_t* nb = neighbor_of(4, 5);
    check(nb != NULL && nb->freq == 852025000L, "last announced: the later channel stands");

    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_neighbor.channel = 0x5002;
    capturing(step_announce_neighbor);
    g_neighbor.channel = 0x5001; /* the site names the first channel again */
    capturing(step_announce_neighbor);
    check(parked() == 2 && g_state->p25_pending_announcements[1].channel == 0x5001,
          "last announced: a repeat moves its entry to the end");
    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    nb = neighbor_of(4, 5);
    check(nb != NULL && nb->freq == 852012500L, "last announced: the channel announced last stands");
}

/* A full list gives up the entry announced longest ago, not the one parked first. */
static void
test_full_list_evicts_the_least_recently_announced(void) {
    reset();
    for (int i = 0; i < P25_PENDING_ANNOUNCEMENT_MAX; i++) {
        const p25_neighbor_channel_announcement_t nb = {
            .channel = (uint16_t)(0x5000 + i), .sysid = 0x123, .rfss = 3, .site = (uint8_t)(10 + i)};
        (void)p25_announce_neighbor_channel(g_opts, g_state, &nb);
    }
    /* The first one parked is announced again, so the second is now the oldest. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5000, .sysid = 0x123, .rfss = 3, .site = 10};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5F00, .sysid = 0x123, .rfss = 3, .site = 99};
    capturing(step_announce_neighbor);
    check(parked() == P25_PENDING_ANNOUNCEMENT_MAX, "evict: still full");
    int has_first = 0;
    int has_second = 0;
    int has_new = 0;
    for (int i = 0; i < parked(); i++) {
        const uint16_t ch = g_state->p25_pending_announcements[i].channel;
        has_first |= ch == 0x5000;
        has_second |= ch == 0x5001;
        has_new |= ch == 0x5F00;
    }
    check(has_first && !has_second && has_new, "evict: the least recently announced entry made room");
    check(g_state->p25_pending_announcements[0].channel == 0x5002, "evict: the next oldest is first now");
    check(g_state->p25_pending_announcements[P25_PENDING_ANNOUNCEMENT_MAX - 1].channel == 0x5F00,
          "evict: the new entry is last");

    /* A second new one takes the place of the next oldest, not of the one just parked. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5F01, .sysid = 0x123, .rfss = 3, .site = 98};
    capturing(step_announce_neighbor);
    int has_third = 0;
    has_new = 0;
    for (int i = 0; i < parked(); i++) {
        const uint16_t ch = g_state->p25_pending_announcements[i].channel;
        has_third |= ch == 0x5002;
        has_new |= ch == 0x5F00;
    }
    check(!has_third && has_new, "evict: the second eviction takes the next oldest");
}

/* An announcement that names less than a parked one withdraws nothing of it: a broadcast without a System ID that
   resolves does not take another system's parked neighbor of the same RFSS and site with it. */
static void
test_sparse_announcement_keeps_a_known_systems_parked_neighbor(void) {
    reset();
    /* System 123's site 4/5 is a recorded neighbor; system 456's site 4/5 is parked. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100A, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x456, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    /* A broadcast without a System ID refreshes the recorded one. */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x100B, .sysid = 0, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 1, "sparse: the parked neighbor of system 456 stays");

    seed_fdma_iden(5, 852000000L, 100);
    capturing(step_retry_once);
    check(parked() == 0 && g_state->p25_nb_count == 2, "sparse: and is recorded when its identifier arrives");
}

/* Two parked neighbors on one channel that differ only in WACN, and an announcement without one: it does not say
   which network it means. Repeated, it refreshes neither (no stamp, no flags), so both still go five minutes after
   their own last announcement; resolved, it withdraws neither. */
static void
test_announcement_between_two_networks_touches_neither(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .wacn = 0xAAAAA, .sysid = 0x123, .rfss = 4, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    g_neighbor.wacn = 0xBBBBB;
    capturing(step_announce_neighbor);
    check(parked() == 2, "two networks: both parked");

    for (uint64_t t = 100; t <= 300; t += 100) {
        clock_at(t);
        g_neighbor = (p25_neighbor_channel_announcement_t){
            .channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5, .cfva = 0x3, .cfva_valid = 1U};
        capturing(step_announce_neighbor);
        check(g_out[0] == '\0', "two networks: the repeat prints nothing");
    }
    check(parked() == 2, "two networks: no third entry");
    check(g_state->p25_pending_announcements[0].wacn == 0xAAAAA
              && g_state->p25_pending_announcements[1].wacn == 0xBBBBB,
          "two networks: neither moved");
    check(g_state->p25_pending_announcements[0].cfva_valid == 0
              && g_state->p25_pending_announcements[1].cfva_valid == 0,
          "two networks: neither took the repeat's flags");
    clock_at(301);
    capturing(step_retry_once);
    check(parked() == 0, "two networks: both gone five minutes after their own announcements");
}

/* The same when the announcement resolves, here with no RFSS: it withdraws neither network's parked copy. */
static void
test_withdrawal_without_a_site_takes_one_copy(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .wacn = 0xAAAAA, .sysid = 0x123, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    g_neighbor.wacn = 0xBBBBB;
    capturing(step_announce_neighbor);
    check(parked() == 2, "one copy: two networks parked");

    dsd_state_set_trunk_chan_freq(g_state, 0x5001, 853000000L);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .site = 5};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 2, "one copy: neither network's parked copy goes");

    /* One network alone: the announcement without a WACN is that entry's own repeat, and withdraws it. */
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .wacn = 0xAAAAA, .sysid = 0x123, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    dsd_state_set_trunk_chan_freq(g_state, 0x5001, 853000000L);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .site = 5};
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && parked() == 0, "one copy: its own parked copy goes");
}

/* A list restored with a count past its end and holes inside it (a damaged snapshot): parking closes the holes first,
   so the one live entry is not taken for the oldest of a full list. */
static void
test_parking_into_a_damaged_list_keeps_its_entries(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    g_state->p25_pending_announcement_count = P25_PENDING_ANNOUNCEMENT_MAX + 1;

    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5002, .sysid = 0x123, .rfss = 4, .site = 6};
    capturing(step_announce_neighbor);
    check(parked() == 2, "damaged list: both entries are there");
    check(g_state->p25_pending_announcements[0].channel == 0x5001
              && g_state->p25_pending_announcements[1].channel == 0x5002,
          "damaged list: in order, with no hole");
}

static long g_lookup;

static void
step_quiet_lookup_learning(void) {
    g_lookup = p25_broadcast_channel_freq(g_opts, g_state, g_scc_channel, 1);
}

static void
step_quiet_lookup_unlearned(void) {
    g_lookup = p25_broadcast_channel_freq(g_opts, g_state, g_scc_channel, 0);
}

/* The broadcast lookup: silent about a channel that does not resolve, the usual line for one that does, and a
   channel map row only when asked to learn. */
static void
test_broadcast_lookup_is_silent_on_failure(void) {
    reset();
    g_state->p25_sys_is_tdma = 1;
    g_scc_channel = 0x56B4;
    capturing(step_quiet_lookup_learning);
    check(g_lookup == 0 && g_out[0] == '\0', "lookup: a missing identifier prints nothing");

    g_state->p25_sys_is_tdma = 0;
    g_scc_channel = 0x100A;
    capturing(step_quiet_lookup_unlearned);
    check(g_lookup == 851125000L && g_state->trunk_chan_map[0x100A] == 0, "lookup: unlearned writes no row");
    check(strstr(g_out, "851.125000") != NULL, "lookup: a resolved channel prints as ever");
    capturing(step_quiet_lookup_learning);
    check(g_lookup == 851125000L && g_state->trunk_chan_map[0x100A] == 851125000L, "lookup: learning writes the row");
}

int
main(void) {
    g_opts = calloc(1, sizeof(*g_opts));
    g_state = calloc(1, sizeof(*g_state));
    if (!g_opts || !g_state) {
        DSD_FPRINTF(stderr, "out of memory\n");
        free(g_opts);
        free(g_state);
        return 1;
    }
    test_unresolved_neighbor_is_reported_once_and_expires();
    test_reannouncement_refreshes_silently();
    test_resolution_before_expiry_records_the_neighbor();
    test_reannouncement_after_expiry_is_new();
    test_clock_set_back_keeps_the_entry();
    test_phase2_fallback_note_is_not_repeated();
    test_out_of_range_channel_is_reported_once();
    test_secondary_cc_expires_the_same_way();
    test_tick_drops_only_the_expired();
    test_trunking_tick_ages_the_list();
    test_retry_pass_sorts_a_full_list();
    test_resolved_secondary_withdraws_its_parked_copy();
    test_resolved_neighbor_withdraws_the_sites_parked_channel();
    test_withdrawal_matches_an_unknown_system_id();
    test_withdrawal_respects_the_wacn();
    test_withdrawal_without_a_site_is_exact();
    test_retry_applies_the_newer_announcement_last();
    test_retry_follows_the_last_announcement();
    test_full_list_evicts_the_least_recently_announced();
    test_sparse_announcement_keeps_a_known_systems_parked_neighbor();
    test_announcement_between_two_networks_touches_neither();
    test_withdrawal_without_a_site_takes_one_copy();
    test_parking_into_a_damaged_list_keeps_its_entries();
    test_broadcast_lookup_is_silent_on_failure();
    dsd_state_ext_free_all(g_state);
    free(g_state);
    free(g_opts);
    dsd_decode_clock_use_system();
    return g_rc;
}
