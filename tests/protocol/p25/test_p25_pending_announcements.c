// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* P25 announcements parked for want of a channel identifier (issue #1136): how long one stays and what it prints. Every case runs on the test decode clock with stderr captured at the default verbosity. */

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
#define DROPPED       "P25 FREQ: dropped"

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
    check(strcmp(g_out, "  P25 FREQ: dropped neighbor CH 56B4 (iden 5 not defined; SYS 123 RFSS 9 Site 40; idle 5m)\n")
              == 0,
          "unresolved: one line says it was dropped");
    check(g_state->p25_nb_count == 0, "unresolved: no neighbor was recorded");
    capturing(step_retry_once);
    check(g_out[0] == '\0', "unresolved: a drop is printed once");
}

/* An identifier defined for TDMA alone is defined. */
static void
test_drop_line_counts_a_tdma_identifier_as_defined(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(301);
    g_state->p25_iden_tdma[5].base_freq = 852000000L / 5L;
    g_state->p25_iden_tdma[5].chan_type = 3;
    g_state->p25_iden_tdma[5].chan_spac = 100;
    g_state->p25_iden_tdma[5].populated = 1;
    g_state->p25_chan_tdma_explicit[5] |= 2U;
    capturing(step_retry_once);
    check(count_of(DROPPED) == 1 && count_of("CH 56B4 (iden 5; ") == 1, "tdma identifier: not called undefined");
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
    check(count_of(DROPPED) == 1 && count_of("; idle 5m)\n") == 1, "refresh: idle since the last announcement");
}

/* With no pass for a while the line says how long the entry really was idle. */
static void
test_late_drop_says_how_long_it_was_idle(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(720);
    capturing(step_retry_once);
    check(parked() == 0 && count_of(DROPPED) == 1 && count_of("; idle 12m)\n") == 1, "late drop: idle twelve minutes");
}

/* A neighbor stored with no System ID names none. */
static void
test_drop_line_without_a_system_id(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(301);
    capturing(step_retry_once);
    check(strcmp(g_out, "  P25 FREQ: dropped neighbor CH 56B4 (iden 5 not defined; RFSS 9 Site 40; idle 5m)\n") == 0,
          "no system id: the line leaves it out");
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
    check(count_of(DROPPED) == 0 && count_of("ch=0x5001 -> 852.012500 MHz") == 1,
          "resolve: the log says it resolved, not that it was dropped");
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
    const char* dropped = strstr(g_out, DROPPED);
    const char* missing = strstr(g_out, MISSING_IDEN);
    check(count_of(DROPPED) == 1 && dropped != NULL && missing != NULL && dropped < missing,
          "late repeat: the old entry's drop is printed before the new one's line");
    capturing(step_retry_once);
    check(parked() == 1 && g_out[0] == '\0', "late repeat: the next pass has nothing to report");
}

/* An announcement that comes again after its five minutes and resolves is recorded; the old copy goes, with its line,
   in the next pass. */
static void
test_late_repeat_that_resolves_leaves_the_drop_to_the_next_pass(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    dsd_state_set_trunk_chan_freq(g_state, 0x5001, 853000000L);
    clock_at(301);
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && g_state->p25_nb_count == 1, "late resolved repeat: recorded");
    check(count_of(DROPPED) == 0 && parked() == 1, "late resolved repeat: the old copy is left for the next pass");
    capturing(step_retry_once);
    check(parked() == 0 && count_of(DROPPED) == 1, "late resolved repeat: dropped with its line");
}

static void
step_drop_inside_an_open_line(void) {
    DSD_FPRINTF(stderr, "open");
    p25_resolve_pending_announcements(g_opts, g_state);
    DSD_FPRINTF(stderr, "next");
}

/* A drop has a line of its own, whatever was being printed: a tick or a band plan import runs between messages. */
static void
test_drop_line_stands_alone(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(301);
    capturing(step_drop_inside_an_open_line);
    check(strncmp(g_out, "open\n  P25 FREQ: dropped", strlen("open\n  P25 FREQ: dropped")) == 0,
          "own line: it does not follow an open line's text");
    check(strstr(g_out, "idle 5m)\nnext") != NULL, "own line: what follows starts a new one");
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
    check(count_of("dropped neighbor CH 2001 (iden 2; SYS 123 ") == 1, "out of range: its identifier is defined");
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
    check(strcmp(g_out, "  P25 FREQ: dropped secondary CC CH 500A (iden 5 not defined; RFSS 1 Site 2; idle 5m)\n") == 0,
          "secondary: its line names no system");
}

static void
step_tick(void) {
    p25_pending_tick(g_state);
}

/* The periodic tick drops what is past its time, with a line for each, and leaves the rest without retrying it. */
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
    check(parked() == 2 && g_out[0] == '\0', "tick: both within their time, nothing printed");
    clock_at(301);
    seed_fdma_iden(5, 852000000L, 100); /* resolvable now: the tick still only ages */
    capturing(step_tick);
    check(parked() == 1 && g_state->p25_pending_announcements[0].site == 41, "tick: the older one is dropped");
    check(g_state->p25_nb_count == 0, "tick: it does not retry");
    check(strcmp(g_out, "  P25 FREQ: dropped neighbor CH 56B4 (iden 5; SYS 123 RFSS 9 Site 40; idle 5m)\n") == 0,
          "tick: one line, for the older one, whose identifier is defined by now");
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

/* A tick that only handles a forced release ages the list as well. */
static void
test_forced_release_tick_ages_the_list(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    clock_at(301);
    g_state->p25_sm_force_release = 1;
    capturing(step_trunking_tick);
    check(parked() == 0, "forced release: the tick that handles it still drops the expired entry");
}

/* Two parked neighbors that differ only in WACN, the first past its time and the second not: an announcement without
   a WACN is the live one's repeat. It does not take the expired one's slot as a new entry beside it. */
static void
test_repeat_prefers_a_live_entry_to_an_expired_one(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){
        .channel = 0x5001, .wacn = 0xAAAAA, .sysid = 0x123, .rfss = 4, .site = 5, .wacn_valid = 1U};
    capturing(step_announce_neighbor);
    clock_at(150);
    g_neighbor.wacn = 0xBBBBB;
    capturing(step_announce_neighbor);

    clock_at(301); /* the first is past its time, the second is not; no retry pass or tick has run */
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    check(count_of(MISSING_IDEN) == 0, "live first: the repeat is the live entry's, and silent");
    check(g_state->p25_pending_announcements[0].wacn == 0xAAAAA && g_state->p25_pending_announcements[0].wacn_valid,
          "live first: the expired entry's slot is not taken as a new one");
    capturing(step_retry_once);
    check(parked() == 1 && g_state->p25_pending_announcements[0].wacn == 0xBBBBB,
          "live first: one entry is left, the live network's");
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
    check(count_of(DROPPED) == P25_PENDING_ANNOUNCEMENT_MAX / 4 && count_of("dropped secondary") == 0,
          "full list: a drop line for each expired entry and no other");
    for (int i = 0; i < P25_PENDING_ANNOUNCEMENT_MAX; i += 4) {
        char line[64];
        DSD_SNPRINTF(line, sizeof line, "dropped neighbor CH %04X (iden 5; SYS 123 RFSS 3 Site %d; ", 0x5000 + i,
                     10 + i);
        check(count_of(line) == 1, "full list: each expired entry is named once");
    }
}

/* A parked announcement stays parked when it resolves another way (here a channel map row) and is heard again: the
   new announcement is recorded, and the parked copy is retried without a word until it resolves or its time is up. */
static void
test_parked_copy_of_a_resolved_announcement_stays_quiet(void) {
    reset();
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5001, .sysid = 0x123, .rfss = 4, .site = 5};
    capturing(step_announce_neighbor);
    dsd_state_set_trunk_chan_freq(g_state, 0x5001, 853000000L);
    capturing(step_announce_neighbor);
    check(g_announce_result == 1 && g_state->p25_nb_count == 1, "resolved repeat: recorded");
    check(count_of(MISSING_IDEN) == 0, "resolved repeat: nothing printed about a missing identifier");
    check(parked() == 1, "resolved repeat: the parked copy is left for the retry pass");
    capturing(step_retry_once);
    check(parked() == 0 && g_state->p25_nb_count == 1, "resolved repeat: the retry resolves it into the same record");
}

/* Every slot used, by neighbors on identifier 5 announced one second apart. */
static void
fill_the_list(void) {
    for (int i = 0; i < P25_PENDING_ANNOUNCEMENT_MAX; i++) {
        clock_at((uint64_t)i);
        const p25_neighbor_channel_announcement_t nb = {
            .channel = (uint16_t)(0x5000 + i), .sysid = 0x123, .rfss = 3, .site = (uint8_t)(10 + i)};
        (void)p25_announce_neighbor_channel(g_opts, g_state, &nb);
    }
}

/* A full list gives up the entry announced longest ago, and says so. */
static void
test_full_list_evicts_the_least_recently_announced(void) {
    reset();
    fill_the_list();
    /* The first one parked is announced again, so the second is now the oldest. */
    clock_at(100);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5000, .sysid = 0x123, .rfss = 3, .site = 10};
    capturing(step_announce_neighbor);
    clock_at(121);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5F00, .sysid = 0x123, .rfss = 3, .site = 99};
    capturing(step_announce_neighbor);
    check(parked() == P25_PENDING_ANNOUNCEMENT_MAX, "evict: still full");
    check(count_of(DROPPED) == 1
              && count_of("dropped neighbor CH 5001 (list full; iden 5 not defined; SYS 123 RFSS 3 Site 11; idle 2m)\n")
                     == 1,
          "evict: one line names the entry that made room, and why");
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
}

/* An entry past its time that gives up its slot went because of its age, not because the list was full. */
static void
test_evicted_entry_past_its_time_is_not_blamed_on_the_list(void) {
    reset();
    fill_the_list();
    clock_at(301);
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x5F00, .sysid = 0x123, .rfss = 3, .site = 99};
    capturing(step_announce_neighbor);
    check(count_of(DROPPED) == 1 && count_of("dropped neighbor CH 5000 (iden 5 not defined; ") == 1,
          "evict expired: one line, without a full list");
}

static void
step_change_system(void) {
    (void)p25_update_system_identity(g_state, 0xABCDEULL, 0x456ULL);
}

/* Another system's identity clears the whole list: those entries were the old system's, and none is reported. */
static void
test_system_change_clears_the_list_silently(void) {
    reset();
    g_state->p2_wacn = 0xABCDEULL;
    g_state->p2_sysid = 0x123ULL;
    g_neighbor = (p25_neighbor_channel_announcement_t){.channel = 0x56B4, .sysid = 0x123, .rfss = 9, .site = 40};
    capturing(step_announce_neighbor);
    capturing(step_change_system);
    check(parked() == 0 && count_of(DROPPED) == 0, "system change: cleared without a drop line");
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
    test_drop_line_counts_a_tdma_identifier_as_defined();
    test_reannouncement_refreshes_silently();
    test_late_drop_says_how_long_it_was_idle();
    test_drop_line_without_a_system_id();
    test_resolution_before_expiry_records_the_neighbor();
    test_reannouncement_after_expiry_is_new();
    test_late_repeat_that_resolves_leaves_the_drop_to_the_next_pass();
    test_drop_line_stands_alone();
    test_clock_set_back_keeps_the_entry();
    test_phase2_fallback_note_is_not_repeated();
    test_out_of_range_channel_is_reported_once();
    test_secondary_cc_expires_the_same_way();
    test_tick_drops_only_the_expired();
    test_trunking_tick_ages_the_list();
    test_forced_release_tick_ages_the_list();
    test_repeat_prefers_a_live_entry_to_an_expired_one();
    test_retry_pass_sorts_a_full_list();
    test_parked_copy_of_a_resolved_announcement_stays_quiet();
    test_full_list_evicts_the_least_recently_announced();
    test_evicted_entry_past_its_time_is_not_blamed_on_the_list();
    test_system_change_clears_the_list_silently();
    test_broadcast_lookup_is_silent_on_failure();
    dsd_state_ext_free_all(g_state);
    free(g_state);
    free(g_opts);
    dsd_decode_clock_use_system();
    return g_rc;
}
