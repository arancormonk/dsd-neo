// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * What a checked control block may learn about the control channel's type, and how it resolves a channel.
 *
 * - An identifier with both IDEN tables (FDMA and TDMA entries) resolves by the phase the checked block naming it was
 *   decoded in (p25_block_phase(): a TSBK or outbound MBT is FDMA, an LCCH burst is
 *   TDMA), whatever the stored control-channel type says; a deferred announcement resolves later with the stored type.
 * - An LCCH Network Status Broadcast marks the control channel TDMA only when the receiver follows no voice channel and
 *   the broadcast names the carrier it is heard on; every learned write of the type is logged, and so is a suppressed
 *   one.
 * - The control channel seeded from the trunk alias takes no type from a followed voice channel's burst.
 *
 * The dual-IDEN fixture: identifier 0 at 850 MHz with 6.25 kHz spacing, FDMA type 1 and TDMA type 3, so channel 0x000C
 * is 850.075000 MHz in FDMA and 850.037500 MHz in TDMA. Frequencies and identities are made up.
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_block_phase.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25p1_pdu_trunking.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "test_support.h"

#define DUAL_CHANNEL 0x000C
#define DUAL_FDMA_HZ 850075000L
#define DUAL_TDMA_HZ 850037500L
#define CC_A_HZ      851125000L /* channel 0x100A on the single-table identifier 1 */
#define CC_B_HZ      851250000L
#define VC_HZ        851375000L

static dsd_opts* g_o;
static dsd_state* g_s;
static int g_fail;
static long g_rigctl_hz;

static void
check(int ok, const char* label) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_fail = 1;
    }
}

static int g_rigctl_queries;
static double g_rigctl_query_block_s;    /* how long a query blocks, as a peer's receive timeout does */
static double g_rigctl_query_returned_s; /* dsd_realtime_mono_s() when the last query returned */

static long int
stub_rigctl_freq(const dsd_opts* opts) {
    (void)opts;
    g_rigctl_queries++;
    const double start_s = dsd_realtime_mono_s();
    while (dsd_realtime_mono_s() - start_s < g_rigctl_query_block_s) {}
    g_rigctl_query_returned_s = dsd_realtime_mono_s();
    return g_rigctl_hz;
}

static int g_rigctl_unconfirmed; /* the client no longer confirms the frequency last sent */

static int
stub_rigctl_unconfirmed(const dsd_opts* opts) {
    (void)opts;
    return g_rigctl_unconfirmed;
}

static void
reset(void) {
    g_rigctl_unconfirmed = 0;
    dsd_state_trunk_lcn_free(g_s);
    dsd_state_ext_free_all(g_s);
    DSD_MEMSET(g_o, 0, sizeof(*g_o));
    DSD_MEMSET(g_s, 0, sizeof(*g_s));
    g_o->trunk_enable = 1;
    g_o->frame_p25p1 = 1;
    g_o->frame_p25p2 = 1;
    g_s->p25_cc_cache_loaded = 1;
    g_s->p25_p2_active_slot = -1;
    g_rigctl_hz = 0;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE); /* no dispatch in progress: a case may have left one named */
    dsd_trunk_tuning_requests_reset();
    p25_sm_init_ctx(p25_sm_get_ctx(), g_o, g_s);
}

static void
seed_dual_iden(void) {
    g_s->p25_iden_fdma[0].base_freq = 850000000L / 5;
    g_s->p25_iden_fdma[0].chan_spac = 50;
    g_s->p25_iden_fdma[0].trans_off = 2200;
    g_s->p25_iden_fdma[0].chan_type = 1;
    g_s->p25_iden_fdma[0].populated = 1;
    g_s->p25_iden_tdma[0].base_freq = 850000000L / 5;
    g_s->p25_iden_tdma[0].chan_spac = 50;
    g_s->p25_iden_tdma[0].trans_off = 7200;
    g_s->p25_iden_tdma[0].chan_type = 3;
    g_s->p25_iden_tdma[0].populated = 1;
    g_s->p25_chan_tdma_explicit[0] = 0x03;
}

/* Identifier 1, FDMA only: 851 MHz with 12.5 kHz spacing (channel 0x100A is 851.125 MHz). */
static void
seed_single_iden(void) {
    g_s->p25_iden_fdma[1].base_freq = 851000000L / 5;
    g_s->p25_iden_fdma[1].chan_spac = 100;
    g_s->p25_iden_fdma[1].chan_type = 1;
    g_s->p25_iden_fdma[1].populated = 1;
}

static void
put_bits(uint8_t* bits, int start, int width, unsigned long long value) {
    for (int i = 0; i < width; i++) {
        bits[start + i] = (uint8_t)((value >> (width - 1 - i)) & 1ULL);
    }
}

/* ------------------------------------------------------------------------------------------------------------------
 * D5: the block phase
 * ------------------------------------------------------------------------------------------------------------------ */

static void
test_lookup_reads_the_block_phase_first(void) {
    reset();
    seed_dual_iden();
    g_s->p25_cc_is_tdma = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    check(process_channel_to_freq(g_o, g_s, DUAL_CHANNEL) == DUAL_FDMA_HZ, "lookup: FDMA block over a stored TDMA");
    g_s->p25_cc_is_tdma = 0;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    check(process_channel_to_freq(g_o, g_s, DUAL_CHANNEL) == DUAL_TDMA_HZ, "lookup: TDMA block over a stored FDMA");
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
    check(process_channel_to_freq(g_o, g_s, DUAL_CHANNEL) == DUAL_FDMA_HZ, "lookup: no block, the stored type");
    g_s->p25_cc_is_tdma = 1;
    check(process_channel_to_freq(g_o, g_s, DUAL_CHANNEL) == DUAL_TDMA_HZ, "lookup: no block, the stored TDMA");
}

/* An outbound MBT network status on an unassigned visit, the stored type TDMA: the FDMA frequency is installed, and the
   phase is put back after the dispatch. */
static void
test_mbt_net_status_installs_the_fdma_frequency(void) {
    reset();
    seed_dual_iden();
    g_s->p25_cc_is_tdma = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA); /* an outer dispatch's phase survives the MBT's */
    uint8_t mbt[48];
    DSD_MEMSET(mbt, 0, sizeof(mbt));
    mbt[0] = 0x37; // OSP ALT format
    mbt[3] = 0x01; // LRA
    mbt[4] = 0x01;
    mbt[5] = 0x23; // SYSID 0x123
    mbt[6] = 0x02;
    mbt[7] = 0x3B; // network status broadcast
    mbt[12] = 0xBE;
    mbt[13] = 0xE0;
    mbt[14] = 0x00;
    mbt[15] = 0x00; // CHAN-T 0x000C
    mbt[16] = 0x0C;
    (void)p25_decode_pdu_trunking(g_o, g_s, mbt, sizeof(mbt));
    check(g_s->p25_cc_freq == DUAL_FDMA_HZ, "mbt: the FDMA frequency of the dual identifier");
    check(g_s->p25_cc_is_tdma == 0, "mbt: the FDMA writer still writes");
    check(p25_block_phase() == DSD_P25_CC_PHASE_TDMA, "mbt: the outer phase is restored");
}

/* A deferred secondary announcement resolved by an MBT IDEN update that completes the dual tables, with the stored
   type @p cc_is_tdma: the frequency promoted. */
static long
bridge_resolves(int cc_is_tdma) {
    reset();
    g_s->p25_cc_is_tdma = cc_is_tdma;
    g_s->p25_iden_tdma[0].base_freq = 850000000L / 5;
    g_s->p25_iden_tdma[0].chan_spac = 50;
    g_s->p25_iden_tdma[0].chan_type = 3;
    g_s->p25_iden_tdma[0].populated = 1;
    g_s->p25_chan_tdma_explicit[0] = 0x02;
    p25_pending_announcement_t* pending = &g_s->p25_pending_announcements[0];
    pending->populated = 1;
    pending->kind = P25_PENDING_ANNOUNCEMENT_SECONDARY_CC;
    pending->channel = DUAL_CHANNEL;
    pending->last_seen_ms = dsd_decode_now_mono_ms(); /* announced just now: within its time */
    g_s->p25_pending_announcement_count = 1;

    uint8_t mbt[48];
    DSD_MEMSET(mbt, 0, sizeof(mbt));
    mbt[0] = 0x37;  // outbound ALT format
    mbt[6] = 0x02;  // blks=2
    mbt[7] = 0x74;  // Identifier Update VHF/UHF
    mbt[8] = 0x00;  // IDEN=0, BW=0
    mbt[11] = 0x32; // spacing 50 (6.25 kHz)
    mbt[12] = 0x0A; // base 850000000 / 5 = 0x0A21FE80
    mbt[13] = 0x21;
    mbt[14] = 0xFE;
    mbt[15] = 0x80;
    (void)p25_decode_pdu_trunking(g_o, g_s, mbt, sizeof(mbt));
    check(g_s->p25_iden_fdma[0].populated, "bridge: the FDMA entry is stored");
    check(p25_block_phase() == DSD_P25_CC_PHASE_NONE, "bridge: no phase after the dispatch");
    return g_s->p25_secondary_cc_count == 1 ? g_s->p25_secondary_cc_entries[0].freq : 0;
}

/* The MBT's IDEN-to-MAC bridge resolves a deferred announcement with the stored type, as before, not in the MBT's own
   FDMA phase: an announcement resolved after its IDEN arrives later resolves with the stored type. */
static void
test_mbt_bridge_resolves_deferred_with_the_stored_type(void) {
    check(bridge_resolves(1) == DUAL_TDMA_HZ, "bridge: the stored TDMA type, not the MBT's phase");
    check(bridge_resolves(0) == DUAL_FDMA_HZ, "bridge: the stored FDMA type");
}

/* A parked secondary announced again inside a checked FDMA block, once both IDEN tables are there: it resolves in that
   block's phase like any live announcement, not with the stored type as a deferred retry would. */
static void
test_parked_announcement_heard_again_resolves_in_the_block_phase(void) {
    reset();
    g_s->p25_cc_is_tdma = 1;
    check(p25_announce_secondary_cc_channel(g_o, g_s, DUAL_CHANNEL, 1, 2, 0x31) == 0, "live: parked without an IDEN");
    check(g_s->p25_pending_announcement_count == 1, "live: one parked");

    seed_dual_iden();
    const int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    check(p25_announce_secondary_cc_channel(g_o, g_s, DUAL_CHANNEL, 1, 2, 0x31) == 1,
          "live: resolved when heard again");
    p25_block_phase_leave(outer);
    check(g_s->p25_secondary_cc_count == 1 && g_s->p25_secondary_cc_entries[0].freq == DUAL_FDMA_HZ,
          "live: in the FDMA block's phase, over the stored TDMA type");
}

/* A Phase 1 LCW proves the phase of the voice carrier it is heard on, not of the control channel it advertises: an LCW
   network status heard on an unassigned FDMA voice carrier, with both IDEN entries and the stored type TDMA, resolves
   to the TDMA entry as before (the stored type decides), and names no block phase. One that did not pass a hard RS
   decode (uncorrectable, or recovered by the soft-erasure retry) resolves and stores nothing (issue #1136). */
static void
test_lcw_net_status_resolves_with_the_stored_type(void) {
    uint8_t lcw[96];
    DSD_MEMSET(lcw, 0, sizeof(lcw));
    put_bits(lcw, 0, 8, 0x64);
    put_bits(lcw, 16, 20, 0xBEE00);
    put_bits(lcw, 36, 12, 0x123);
    put_bits(lcw, 48, 16, DUAL_CHANNEL);
    for (int kind = 0; kind < 3; kind++) { /* 0 hard, 1 uncorrectable, 2 soft-recovered */
        reset();
        seed_dual_iden();
        g_s->p25_cc_is_tdma = 1;
        g_s->synctype = g_s->lastsynctype = DSD_SYNC_P25P1_POS; /* the FDMA voice carrier the LCW rides on */
        g_o->trunk_is_tuned = 0;
        g_s->p25_p1_lcw_soft = (uint8_t)(kind == 2);
        char out[1024] = "";
        dsd_test_capture_stderr cap;
        const int captured = dsd_test_capture_stderr_begin(&cap, "p25_cc_block_phase_lcw") == 0;
        p25_lcw(g_o, g_s, lcw, (uint8_t)(kind == 1));
        if (captured) {
            dsd_test_capture_stderr_end(&cap);
            (void)dsd_test_capture_stderr_read(&cap, out, sizeof out);
        }
        check(captured, "lcw: output captured");
        g_s->p25_p1_lcw_soft = 0U;
        if (kind == 0) {
            check(g_s->p25_cc_freq == DUAL_TDMA_HZ, "lcw: a checked LCW resolves to the stored type's TDMA entry");
            check(strstr(out, "P25 FREQ") != NULL, "lcw: and its lookup prints");
            check(g_s->p25_cc_is_tdma == 0, "lcw: the LCW writer then writes FDMA on the unassigned visit, as before");
        } else {
            check(g_s->p25_cc_freq == 0, kind == 1 ? "lcw: an uncorrectable LCW names no control channel"
                                                   : "lcw: a soft-recovered LCW names no control channel");
            check(g_s->p25_cc_is_tdma == 1, "lcw: an unchecked LCW leaves the stored type");
            /* A channel on an identifier with both tables is never cached, so the lookup shows only in what it
               prints: an unchecked word looks nothing up. */
            check(strstr(out, "P25 FREQ") == NULL, "lcw: an unchecked LCW looks no channel up");
        }
        check(p25_block_phase() == DSD_P25_CC_PHASE_NONE, "lcw: no phase after the dispatch");
    }
}

/* An LCCH burst resolves to the TDMA entry, with the stored type FDMA. */
static void
test_lcch_resolves_tdma(void) {
    reset();
    seed_dual_iden();
    g_s->p25_cc_is_tdma = 0;
    g_s->p2_is_lcch = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    unsigned long long int mac[24] = {0};
    mac[1] = 0x7B;
    mac[2] = 0x01;
    mac[3] = 0xBE;
    mac[4] = 0xE0;
    mac[5] = 0x01;
    mac[6] = 0x23;
    mac[7] = 0x00;
    mac[8] = 0x0C; // CHAN-T 0x000C
    mac[11] = 0x55;
    process_MAC_VPDU(g_o, g_s, 1, P25_MAC_PDU_SIGNAL, mac);
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
    check(g_s->p25_cc_freq == DUAL_TDMA_HZ, "lcch: the TDMA frequency of the dual identifier");
}

/* ------------------------------------------------------------------------------------------------------------------
 * D4/D6: the LCCH TDMA write, its guard and its log
 * ------------------------------------------------------------------------------------------------------------------ */

/* An LCCH NSB naming @p cc_channel (abbreviated or extended). */
static void
lcch_nsb(int extended, int cc_channel) {
    unsigned long long int mac[24] = {0};
    mac[1] = extended ? 0xFB : 0x7B;
    mac[2] = 0x01;
    mac[3] = 0xBE;
    mac[4] = 0xE0;
    mac[5] = 0x01;
    mac[6] = 0x23;
    mac[7] = (unsigned long long)((cc_channel >> 8) & 0xFF);
    mac[8] = (unsigned long long)(cc_channel & 0xFF);
    if (extended) {
        mac[9] = mac[7];
        mac[10] = mac[8];
        mac[13] = 0x55;
    } else {
        mac[11] = 0x55;
    }
    g_s->p2_is_lcch = 1;
    const int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    process_MAC_VPDU(g_o, g_s, 1, P25_MAC_PDU_SIGNAL, mac);
    p25_block_phase_leave(outer);
}

static void
read_log(const char* path, char* out, size_t out_size) {
    out[0] = '\0';
    FILE* f = dsd_fopen_private(path, "rb");
    if (!f) {
        return;
    }
    const size_t n = fread(out, 1, out_size - 1, f);
    out[n] = '\0';
    (void)fclose(f);
}

static int
count_substr(const char* text, const char* needle) {
    int n = 0;
    const size_t len = strlen(needle);
    for (const char* p = strstr(text, needle); p; p = strstr(p + len, needle)) {
        n++;
    }
    return n;
}

static void
test_lcch_nsb_guard(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd);

    for (int extended = 0; extended < 2; extended++) {
        /* Following a voice channel: an LCCH naming the return control channel writes nothing. */
        reset();
        DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
        seed_single_iden();
        g_o->audio_in_type = AUDIO_IN_RTL;
        g_o->rtlsdr_center_freq = (uint32_t)VC_HZ;
        g_o->trunk_is_tuned = 1;
        g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
        g_s->p25_cc_is_tdma = 0;
        lcch_nsb(extended, 0x100A);
        check(g_s->p25_cc_is_tdma == 0, "guard: a followed voice channel's LCCH keeps the FDMA type");
        check(g_s->p25_sys_is_tdma == 1, "guard: the system is still noted as TDMA");

        /* An unassigned traffic visit naming another carrier writes nothing. */
        g_o->trunk_is_tuned = 0;
        lcch_nsb(extended, 0x100A);
        check(g_s->p25_cc_is_tdma == 0, "guard: a traffic visit naming another carrier keeps the type");
        /* The broadcast repeats: an unchanged suppression is logged once. */
        lcch_nsb(extended, 0x100A);
        lcch_nsb(extended, 0x100A);
        check(g_s->p25_cc_is_tdma == 0, "guard: repeated broadcasts on the visit keep the type");

        /* The same broadcast heard on the carrier it names marks it TDMA. */
        g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
        lcch_nsb(extended, 0x100A);
        check(g_s->p25_cc_is_tdma == 1, "guard: an LCCH naming its own carrier marks it TDMA");
        dsd_p25_sm_log_close(g_o);
    }

    char text[32768];
    read_log(path, text, sizeof text);
    check(strstr(text, "event=cc_modulation_suppressed") != NULL
              && strstr(text, "rx_hz=851375000 advertised_hz=851125000 voice_tuned=1") != NULL,
          "log: the followed voice channel's write is suppressed and logged with the voice channel's frequency");
    check(strstr(text, "voice_tuned=0") != NULL && strstr(text, "rx_hz=851375000 advertised_hz=851125000") != NULL,
          "log: the traffic visit's write names both carriers");
    check(count_substr(text, "rx_hz=851375000 advertised_hz=851125000 voice_tuned=0") == 2,
          "log: three broadcasts on one visit log one suppression (per NSB form)");
    check(strstr(text, "event=cc_modulation state=") != NULL
              && strstr(text, "old=0 new=1 reason=lcch-nsb rx_hz=851125000 advertised_hz=851125000") != NULL
              && strstr(text, "old=0 new=1 reason=lcch-nsb-ext rx_hz=851125000") != NULL,
          "log: the written change names both forms");
    if (g_fail) {
        DSD_FPRINTF(stderr, "--- log ---\n%s\n", text);
    }
    (void)remove(path);
}

/* A rigctl receiver attributes a block only to the state machine's landing bound to a confirmed tune: the frequency
   last sent is no measurement (the rig may have been moved with its own controls). An LCCH naming primary A, with A
   last sent but no landing, writes nothing; a landing bound to secondary B suppresses it as naming another carrier; a
   landing bound to A marks A TDMA. The peer is never queried for it (a blocking round trip per broadcast). A file input
   writes as before. */
static void
test_lcch_secondary_naming_its_primary(void) {
    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->use_rigctl = 1;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    g_rigctl_queries = 0;
    g_rigctl_hz = CC_A_HZ; /* the peer would say A: it must not be asked */
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "rigctl: A last sent but no landing, nothing is attributed");
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_B_HZ;
    p25_sm_bind_cc_tune_rate(p25_sm_get_ctx(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_B_HZ, DSD_P25_CC_PHASE_TDMA);
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "secondary: an LCCH on the landing B naming A keeps A's type");
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    p25_sm_bind_cc_tune_rate(p25_sm_get_ctx(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_A_HZ, DSD_P25_CC_PHASE_TDMA);
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 1, "secondary: heard on the landing A itself, A is TDMA");
    check(g_rigctl_queries == 0, "secondary: the carrier check never queries the rigctl peer");
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});

    reset();
    seed_single_iden();
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A); /* a file: no tuner, the type drives no tune */
    check(g_s->p25_cc_is_tdma == 1, "file: the LCCH writes as before");
}

/* The first checked block on a rigctl receiver with no control channel known: the peer is read back once (not at every
   block) and the control channel seeded there with the sync's type, as before. Attribution stays with a confirmed
   landing: with the rig moved by its own controls (A last sent, the peer on B) B is seeded, but a block heard then is
   put on no carrier (no TDMA written for A, no failure cleared at A) until the state machine's tune to A lands. */
static void
test_rigctl_lcch_seed_classifies_only_an_attributable_carrier(void) {
    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = 0U;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_s->p25_cc_is_tdma = 2;
    g_s->p2_is_lcch = 1;
    g_rigctl_queries = 0;
    g_rigctl_hz = CC_A_HZ;
    int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(g_s->p25_cc_freq == CC_A_HZ && g_s->p25_cc_is_tdma == 1,
          "rigctl seed: the peer's answer seeds the control channel with the sync's type");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(g_rigctl_queries == 1, "rigctl seed: the peer is not asked at every block");

    /* A query the peer does not answer seeds nothing and is held off, not repeated at the next block; once the hold
       has run out and the peer answers, the seed happens. */
    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->use_rigctl = 1;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_s->p2_is_lcch = 1;
    g_rigctl_queries = 0;
    g_rigctl_hz = 0; /* RPRT error: no frequency */
    for (int i = 0; i < 2; i++) {
        outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
        p25_sm_note_validated_cc(g_o, g_s);
        p25_block_phase_leave(outer);
    }
    check(g_s->p25_cc_freq == 0 && g_rigctl_queries == 1, "rigctl seed: a failed query is held off, not repeated");
    check(p25_sm_get_ctx()->cc_seed_query_after_s > 0.0
              && p25_sm_get_ctx()->cc_seed_query_after_s <= dsd_realtime_mono_s() + 32.0,
          "rigctl seed: the hold after a failure runs out (at most 32 s)");
    /* A query that blocks (a peer's receive timeout) starts its hold when it returns, not when it was sent. */
    g_rigctl_query_block_s = 0.05;
    p25_sm_get_ctx()->cc_seed_query_after_s = 0.0;
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    g_rigctl_query_block_s = 0.0;
    check(p25_sm_get_ctx()->cc_seed_query_after_s >= g_rigctl_query_returned_s + p25_sm_get_ctx()->cc_seed_query_hold_s,
          "rigctl seed: the hold runs from the query's return");
    g_rigctl_queries = 1; /* counted as before the timed query */
    g_rigctl_hz = CC_A_HZ;
    p25_sm_get_ctx()->cc_seed_query_after_s = 0.0; /* the hold has run out */
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(g_s->p25_cc_freq == CC_A_HZ && g_rigctl_queries == 2, "rigctl seed: the retry seeds once the peer answers");

    /* The rig moved with its own controls: A last sent, the peer on B. B is seeded with the sync's type, and with no
       landing nothing is attributed to any carrier. */
    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_s->p25_cc_is_tdma = 0;
    g_s->p2_is_lcch = 1;
    g_rigctl_queries = 0;
    g_rigctl_hz = CC_B_HZ;
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(g_s->p25_cc_freq == CC_B_HZ && g_s->p25_cc_is_tdma == 1 && g_rigctl_queries == 1,
          "rigctl seed: the rig's readback, typed by the sync");
    check(p25_sm_receiving_carrier_hz(g_o) == 0, "rigctl: with no landing, no carrier is attributed");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "rigctl: an LCCH naming A writes nothing for A without a landing");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "rigctl: a block with no landing clears nothing at A");
    check(g_rigctl_queries == 1, "rigctl: attribution never queries the peer");
    p25_sm_bind_cc_tune_rate(p25_sm_get_ctx(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(p25_sm_receiving_carrier_hz(g_o) == CC_A_HZ,
          "rigctl: the state machine's confirmed tune to A is the carrier");
    /* A readback since contradicted A: the client no longer confirms it, so the landing on A attributes nothing. */
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq,
                                                        .sent_freq_unconfirmed = stub_rigctl_unconfirmed});
    g_rigctl_unconfirmed = 1;
    check(p25_sm_receiving_carrier_hz(g_o) == 0, "rigctl: a landing the client no longer confirms attributes nothing");
    g_rigctl_unconfirmed = DSD_RIGCTL_CONFIRMATION_BUSY;
    check(p25_sm_receiving_carrier_hz(g_o) == 0, "rigctl: a client that cannot say just now attributes nothing");
    g_rigctl_unconfirmed = 0;
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
}

/* A rigctl seed with no landing attributes nothing: its type change logs rx_hz=0 and names the seeded frequency apart
   (seed_hz=), not as a carrier or an advertised channel. */
static void
test_rigctl_seed_log_names_the_seed_apart(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_seed");
    if (fd < 0) {
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd);
    reset();
    seed_single_iden();
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_B_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_s->p25_cc_is_tdma = 2;
    g_s->p2_is_lcch = 1;
    g_rigctl_hz = CC_A_HZ;
    const int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    dsd_p25_sm_log_close(g_o);
    g_o->p25_sm_log_file[0] = '\0';
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    char text[8192];
    read_log(path, text, sizeof text);
    check(strstr(text, "old=2 new=1 reason=seed-lcch rx_hz=0 advertised_hz=0 seed_hz=851125000") != NULL,
          "seed log: no carrier attributed, the seeded frequency named apart");
    (void)remove(path);
}

/* An I/Q stream (iqtcp:/iqudp:) has fixed tuning, as a replay has: its carrier is the receiver frequency its spec
   declares (B), not a rigctl peer beside it (last sent A). A checked block clears B's failure, not A's; the seed is B
   with its type and no peer query; an LCCH heard there naming A writes nothing for A. With no frequency declared the
   carrier is unknown: nothing is attributed. */
static void
test_iq_stream_carrier_is_the_declared_frequency(void) {
    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_o->audio_in_dev, sizeof g_o->audio_in_dev, "%s", "iqtcp:127.0.0.1:1234:2400000:cu8");
    g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    check(dsd_opts_input_is_iq_stream(g_o) == 1, "iq stream: the input is an I/Q stream");
    check(p25_sm_receiving_carrier_hz(g_o) == CC_B_HZ, "iq stream: the declared carrier");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    p25_cc_rate_note_failure(g_o, g_s, CC_B_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_s->p2_is_lcch = 0;
    g_rigctl_queries = 0;
    int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01 && p25_cc_rate_failed_phases(g_s, CC_B_HZ) == 0,
          "iq stream: the block clears B's failure, not A's");
    check(g_s->p25_cc_freq == CC_B_HZ && g_rigctl_queries == 0, "iq stream: B is seeded, the peer never asked");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "iq stream: an LCCH on B naming A writes nothing for A");

    reset();
    seed_single_iden();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_o->audio_in_dev, sizeof g_o->audio_in_dev, "%s", "iqudp:0.0.0.0:1234:2400000:cu8");
    g_o->rtlsdr_center_freq = 0U; /* no frequency declared */
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_rigctl_queries = 0;
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01 && g_s->p25_cc_freq == 0 && g_rigctl_queries == 0,
          "iq stream: no declared frequency, nothing attributed and no peer query");
    g_o->audio_in_dev[0] = '\0';
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
}

static uint32_t g_applied_hz;

static int
stub_applied_center_freq(uint32_t* out_freq_hz) {
    *out_freq_hz = g_applied_hz;
    return 0;
}

/* The landed control-channel tune names the carrier only while the receiver is observed there. An RTL receiver a UDP
   control retune moved to B (the controller applied B; no correlated tune, no carrier boundary) is no longer on the
   landing: an LCCH heard there naming A writes nothing for A, and no failure or success is attributed to A. A rigctl
   receiver whose last request got a reply that could not be read (the frequency last sent cleared) may have moved:
   the same. Observed on the landing, the binding stands. */
static void
test_landed_tune_is_the_receiving_carrier(void) {
    reset();
    seed_single_iden();
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.applied_center_freq = stub_applied_center_freq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
    g_applied_hz = (uint32_t)CC_A_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    p25_sm_bind_cc_tune_rate(p25_sm_get_ctx(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), g_o) == CC_A_HZ, "carrier: on the landing, bound");
    g_applied_hz = (uint32_t)CC_B_HZ; /* a UDP control retune the controller applied */
    check(p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), g_o) == 0, "carrier: a UDP control retune leaves the landing");
    check(p25_sm_receiving_carrier_hz(g_o) == CC_B_HZ, "carrier: the receiver is on B");
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "carrier: B's LCCH naming A writes nothing for A");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "carrier: a block heard on B clears nothing at A");
    dsd_rtl_stream_metrics_hooks_set(NULL);

    reset();
    seed_single_iden();
    g_o->use_rigctl = 1;
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    p25_sm_bind_cc_tune_rate(p25_sm_get_ctx(), DSD_TRUNK_TUNE_RESULT_OK, 0U, CC_A_HZ, DSD_P25_CC_PHASE_FDMA);
    check(p25_sm_receiving_carrier_hz(g_o) == CC_A_HZ, "rigctl: the landed tune");
    g_o->rigctl_sent_freq_hz = 0U; /* a grant tune's reply could not be read: the peer may be on the voice channel */
    check(p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), g_o) == 0, "rigctl: an ambiguous reply retires the landing");
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "rigctl: an LCCH heard then names no carrier and writes nothing");
    g_o->rigctl_sent_freq_hz = (uint32_t)CC_A_HZ;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 1, "rigctl: back on the landing, an LCCH naming it marks it TDMA");
}

/* During an I/Q replay the carrier is the decoded batch's capture centre, not the centre the controller has already
   applied for the capture's next recorded retune. */
static void
test_replay_carrier_is_the_decoded_batch(void) {
    reset();
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.applied_center_freq = stub_applied_center_freq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
    g_o->iq_replay_center_freq = (uint32_t)CC_B_HZ;
    g_applied_hz = (uint32_t)VC_HZ; /* the next recorded centre, applied ahead of the cached symbols */
    check(p25_sm_receiving_carrier_hz(g_o) == CC_B_HZ, "replay: the decoded batch's centre");
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(g_s->p25_cc_freq == CC_B_HZ, "replay: the seed is the decoded batch's carrier");
    g_o->iq_replay_center_freq = 0U;
    dsd_rtl_stream_metrics_hooks_set(NULL);

    /* A real I/Q replay input, whose tuning is fixed: an LCCH heard on the captured carrier B naming primary A writes
       nothing for A; heard on A itself, it marks A TDMA. */
    reset();
    seed_single_iden();
    g_o->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_o->audio_in_dev, sizeof g_o->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
    g_o->iq_replay_center_freq = (uint32_t)CC_B_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    check(dsd_opts_input_is_iq_replay(g_o) == 1, "replay: the input is an I/Q replay");
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "replay: B's LCCH naming A writes nothing for A");
    g_o->iq_replay_center_freq = (uint32_t)CC_A_HZ;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 1, "replay: heard on A, A is TDMA");
    g_o->iq_replay_center_freq = 0U;
    g_o->audio_in_dev[0] = '\0';

    /* A replay with a rigctl peer connected beside it (-U): the peer does not feed the samples. With the batch on A and
       the peer on B (or nothing sent to it), the first LCCH seeds A as TDMA, its network status naming A is heard on
       A, and the peer is never asked. */
    for (int sent = 0; sent < 2; sent++) {
        reset();
        seed_single_iden();
        dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
        g_o->audio_in_type = AUDIO_IN_RTL;
        DSD_SNPRINTF(g_o->audio_in_dev, sizeof g_o->audio_in_dev, "%s", "iqreplay:capture.iq.json");
        g_o->use_rigctl = 1;
        g_o->rigctl_sent_freq_hz = sent ? (uint32_t)CC_B_HZ : 0U;
        g_o->iq_replay_center_freq = (uint32_t)CC_A_HZ;
        g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
        g_s->p25_cc_is_tdma = 2;
        g_s->p2_is_lcch = 1;
        g_rigctl_queries = 0;
        g_rigctl_hz = CC_B_HZ;
        int saved_phase = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
        p25_sm_note_validated_cc(g_o, g_s);
        p25_block_phase_leave(saved_phase);
        check(g_s->p25_cc_freq == CC_A_HZ && g_s->p25_cc_is_tdma == 1, "replay+rigctl: the batch's A is seeded TDMA");
        lcch_nsb(0, 0x100A);
        check(g_s->p25_cc_is_tdma == 1 && p25_sm_receiving_carrier_hz(g_o) == CC_A_HZ,
              "replay+rigctl: the network status is heard on A");
        check(g_rigctl_queries == 0, "replay+rigctl: the peer is never asked");
        g_o->iq_replay_center_freq = 0U;
        g_o->audio_in_dev[0] = '\0';
        dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    }

    /* Before the first batch names a centre, the seed waits: it does not ask the peer beside the replay. */
    reset();
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){.get_current_freq_hz = stub_rigctl_freq});
    g_o->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(g_o->audio_in_dev, sizeof g_o->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    g_o->use_rigctl = 1;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    g_rigctl_queries = 0;
    g_rigctl_hz = CC_B_HZ;
    int outer2 = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer2);
    check(g_s->p25_cc_freq != CC_B_HZ && g_rigctl_queries == 0, "replay+rigctl: no peer query for the seed");
    g_o->audio_in_dev[0] = '\0';
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
}

/* A checked block heard on a carrier the receiver is known to be on without a rate binding (a manual return or a scan
   park, which tune the stored type) clears the failure of the phase it was decoded in there, once; the other phase's
   failure stays. Charging needs a binding; clearing does not. */
static void
test_checked_block_on_a_known_carrier_clears_its_failure(void) {
    reset();
    seed_single_iden();
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.applied_center_freq = stub_applied_center_freq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
    g_applied_hz = (uint32_t)CC_A_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_TDMA, "test");
    check(p25_sm_cc_rate_landed_hz(p25_sm_get_ctx(), g_o) == 0, "known: no rate binding");
    int outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "known: the FDMA block clears the FDMA failure at A only");
    /* Another context sharing the rows (a trunk-scan target's own machine) sets the FDMA bit at A again: the next FDMA
       block on A clears it, the cache of phases cleared notwithstanding. */
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "other-context");
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x02, "known: a failure set again since is cleared again");
    /* With following off the rows stay: a TDMA block heard on A clears the TDMA failure there all the same, and seeds
       nothing. */
    g_o->trunk_enable = 0;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = 0;
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x00 && g_s->p25_cc_freq == 0,
          "known: following off, the TDMA block clears the TDMA failure at A and seeds nothing");
    g_o->trunk_enable = 1;
    /* Off any tunable input (a file), the carrier is not known: nothing is cleared. */
    reset();
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    p25_cc_rate_note_failure(g_o, g_s, CC_A_HZ, DSD_P25_CC_PHASE_FDMA, "test");
    outer = p25_block_phase_enter(DSD_P25_CC_PHASE_FDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    p25_block_phase_leave(outer);
    check(p25_cc_rate_failed_phases(g_s, CC_A_HZ) == 0x01, "known: no carrier known, nothing cleared");
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/* An RTL receiver is on the centre its controller applied, not on one a retune asked for: a manual return to A that
   timed out with the receiver still on secondary B leaves A in rtlsdr_center_freq, and B's LCCH naming A writes
   nothing then. Once the controller has applied A, the same broadcast marks A TDMA. */
static void
test_rtl_carrier_is_the_applied_centre(void) {
    reset();
    seed_single_iden();
    dsd_rtl_stream_metrics_hooks hooks = {0};
    hooks.applied_center_freq = stub_applied_center_freq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ; /* asked for, not applied */
    g_applied_hz = (uint32_t)CC_B_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    check(p25_sm_receiving_carrier_hz(g_o) == CC_B_HZ, "applied: the carrier is the applied centre");
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "applied: B's LCCH naming A keeps A's type");
    g_applied_hz = 0U; /* nothing applied yet: no carrier */
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "applied: nothing applied, nothing attributed");
    g_applied_hz = (uint32_t)CC_A_HZ;
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 1, "applied: heard on A once applied, A is TDMA");

    /* With no control channel known, the first checked block seeds the carrier the controller applied (B), not the
       centre asked for (A). */
    reset();
    seed_single_iden();
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
    g_applied_hz = (uint32_t)CC_B_HZ;
    g_s->p25_cc_freq = 0;
    g_s->trunk_cc_freq = 0;
    g_s->p25_cc_is_tdma = 2;
    g_s->p2_is_lcch = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
    check(g_s->p25_cc_freq == CC_B_HZ && g_s->p25_cc_is_tdma == 1, "applied: the seed is the applied carrier, TDMA");
    dsd_rtl_stream_metrics_hooks_set(NULL);
}

/* A suppressed LCCH that moves the primary to another frequency leaves no known type behind on it, FDMA as well as
   TDMA: a manual control-channel action tells an unknown type (profile-neutral) from a known FDMA one (4800). With the
   primary unchanged the type stays. */
static void
test_moved_primary_forgets_either_type(void) {
    for (int learned = 0; learned < 2; learned++) {
        reset();
        seed_single_iden();
        g_o->audio_in_type = AUDIO_IN_RTL;
        g_o->rtlsdr_center_freq = (uint32_t)VC_HZ; /* a traffic visit: neither A nor B */
        g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_B_HZ;
        g_s->p25_cc_is_tdma = learned;
        lcch_nsb(0, 0x100A);
        check(g_s->p25_cc_freq == CC_A_HZ, "moved: the broadcast names A");
        check(g_s->p25_cc_is_tdma == 2,
              learned ? "moved: B's TDMA type is not A's" : "moved: B's FDMA type is not A's");
        g_s->p25_cc_is_tdma = learned;
        lcch_nsb(0, 0x100A);
        check(g_s->p25_cc_is_tdma == learned, "moved: an unchanged primary keeps its type");
    }

    /* The first broadcast, which moves the primary, logs the rejected TDMA write as well as the forgotten type. */
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_moved");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd);
    reset();
    seed_single_iden();
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)VC_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_B_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A);
    dsd_p25_sm_log_close(g_o);
    g_o->p25_sm_log_file[0] = '\0';
    char text[16384];
    read_log(path, text, sizeof text);
    check(strstr(text, "event=cc_modulation_suppressed") != NULL
              && strstr(text, "rx_hz=851375000 advertised_hz=851125000 voice_tuned=0") != NULL,
          "moved: the rejected write is logged");
    check(strstr(text, "new=2 reason=lcch-nsb-moved") != NULL, "moved: the forgotten type is logged");
    (void)remove(path);

    /* A stale TDMA type: the LCCH heard on a followed voice channel naming the unchanged control channel is logged as
       rejected too, once for its repeats. */
    const int fd2 = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_stale");
    if (fd2 < 0) {
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd2);
    reset();
    seed_single_iden();
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)VC_HZ;
    g_o->trunk_is_tuned = 1;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 1;
    lcch_nsb(0, 0x100A);
    lcch_nsb(0, 0x100A);
    dsd_p25_sm_log_close(g_o);
    g_o->p25_sm_log_file[0] = '\0';
    read_log(path, text, sizeof text);
    check(count_substr(text, "event=cc_modulation_suppressed") == 1
              && strstr(text, "old=1 new=1 reason=lcch-nsb rx_hz=851375000 advertised_hz=851125000 voice_tuned=1")
                     != NULL,
          "stale: the rejected write under a TDMA type is logged once");
    (void)remove(path);
}

/* A suppression is remembered only once it was logged: a log the operator opens while the same broadcast repeats
   still records it. */
static void
test_unlogged_suppression_is_logged_once_the_log_opens(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_late");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd);
    reset();
    seed_single_iden();
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)VC_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A); /* no log open */
    /* A log that cannot be opened (its folder missing) writes nothing: the suppression is not remembered. */
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s.missing-dir/p25.log", path);
    lcch_nsb(0, 0x100A);
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    lcch_nsb(0, 0x100A);
    lcch_nsb(0, 0x100A);
    dsd_p25_sm_log_close(g_o);
    g_o->p25_sm_log_file[0] = '\0';
    char text[16384];
    read_log(path, text, sizeof text);
    check(count_substr(text, "event=cc_modulation_suppressed") == 1,
          "late log: the repeat after the log opened is logged, once");
    (void)remove(path);

    /* A secondary B naming A is rejected and logged; A's own broadcast is then accepted on A; back on B, the same
       rejection is a new one and is logged again. */
    const int fd2 = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_again");
    if (fd2 < 0) {
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd2);
    for (int learned = 0; learned < 2; learned++) {
        reset();
        seed_single_iden();
        DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
        g_o->audio_in_type = AUDIO_IN_RTL;
        g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
        g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
        g_s->p25_cc_is_tdma = learned;
        lcch_nsb(0, 0x100A);
        g_o->rtlsdr_center_freq = (uint32_t)CC_A_HZ;
        lcch_nsb(0, 0x100A); /* accepted on A (a TDMA type already stored included) */
        g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
        lcch_nsb(0, 0x100A);
        dsd_p25_sm_log_close(g_o);
        g_o->p25_sm_log_file[0] = '\0';
    }
    read_log(path, text, sizeof text);
    check(count_substr(text, "event=cc_modulation_suppressed") == 4,
          "again: a rejection after an accepted broadcast is logged anew");
    (void)remove(path);

    /* The log moves to another file, which another event opens first (its stream may take the old one's address): the
       same rejection repeated is logged to the new file too. */
    char path2[DSD_TEST_PATH_MAX];
    const int fd3 = dsd_test_mkstemp(path, sizeof path, "dsdneo_p25_cc_block_phase_log_a");
    const int fd4 = dsd_test_mkstemp(path2, sizeof path2, "dsdneo_p25_cc_block_phase_log_b");
    if (fd3 < 0 || fd4 < 0) {
        g_fail = 1;
        return;
    }
    (void)dsd_close(fd3);
    (void)dsd_close(fd4);
    reset();
    seed_single_iden();
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path);
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)VC_HZ;
    g_s->p25_cc_freq = g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A);
    dsd_p25_sm_log_close(g_o);
    DSD_SNPRINTF(g_o->p25_sm_log_file, sizeof g_o->p25_sm_log_file, "%s", path2);
    p25_sm_set_cc_modulation(g_o, g_s, 1, "test", 0); /* another event opens the new log */
    g_s->p25_cc_is_tdma = 0;
    lcch_nsb(0, 0x100A);
    dsd_p25_sm_log_close(g_o);
    g_o->p25_sm_log_file[0] = '\0';
    read_log(path2, text, sizeof text);
    check(count_substr(text, "event=cc_modulation_suppressed") == 1, "moved log: the repeat is logged to the new file");
    (void)remove(path);
    (void)remove(path2);
}

/* The alias seed while a voice channel is followed copies the frequency, not the burst's type. */
static void
test_alias_seed_while_following_voice_keeps_the_type(void) {
    reset();
    g_s->p25_cc_freq = 0;
    g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    g_s->p2_is_lcch = 1;
    g_o->trunk_is_tuned = 1;
    p25_sm_seed_cc_from_current_tuner_if_unknown(g_o, g_s);
    check(g_s->p25_cc_freq == CC_A_HZ, "alias seed: the frequency is copied");
    check(g_s->p25_cc_is_tdma == 0, "alias seed: a followed voice channel's burst names no type");

    reset();
    g_s->p25_cc_freq = 0;
    g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    g_s->p2_is_lcch = 1;
    p25_sm_seed_cc_from_current_tuner_if_unknown(g_o, g_s);
    check(g_s->p25_cc_is_tdma == 1, "alias seed: on the control channel an LCCH seeds TDMA as before");
}

/* A secondary B's LCCH decoded with no control channel known yet: the validated-control note seeds B (its own carrier)
   as TDMA, and the network status in the same burst names primary A. A's type is not B's: it becomes unknown, so the
   first tune to A carries no rate learned on B. */
static void
test_secondary_seed_type_stays_on_its_carrier(void) {
    for (int extended = 0; extended < 2; extended++) {
        reset();
        seed_single_iden();
        g_o->audio_in_type = AUDIO_IN_RTL;
        g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
        g_s->p25_cc_freq = 0;
        g_s->trunk_cc_freq = 0;
        g_s->p25_cc_is_tdma = 0;
        g_s->p2_is_lcch = 1;
        (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
        p25_sm_note_validated_cc(g_o, g_s);
        (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
        check(g_s->p25_cc_freq == CC_B_HZ && g_s->p25_cc_is_tdma == 1, "seed: B's own LCCH seeds B as TDMA");
        lcch_nsb(extended, 0x100A);
        check(g_s->p25_cc_freq == CC_A_HZ, "seed: the network status moves the control channel to A");
        check(g_s->p25_cc_is_tdma != 1, "seed: B's TDMA type is not carried to A");
    }

    /* The alias names A while the receiver visits B: the alias is copied, the burst on B classifies nothing. */
    reset();
    seed_single_iden();
    g_o->audio_in_type = AUDIO_IN_RTL;
    g_o->rtlsdr_center_freq = (uint32_t)CC_B_HZ;
    g_s->p25_cc_freq = 0;
    g_s->trunk_cc_freq = CC_A_HZ;
    g_s->p25_cc_is_tdma = 0;
    g_s->p2_is_lcch = 1;
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_TDMA);
    p25_sm_note_validated_cc(g_o, g_s);
    (void)p25_block_phase_enter(DSD_P25_CC_PHASE_NONE);
    check(g_s->p25_cc_freq == CC_A_HZ, "alias: A is copied");
    check(g_s->p25_cc_is_tdma == 0, "alias: a burst on B names no type for A");
    lcch_nsb(0, 0x100A);
    check(g_s->p25_cc_is_tdma == 0, "alias: the network status heard on B leaves A's type");
}

int
main(void) {
    g_o = calloc(1, sizeof(*g_o));
    g_s = calloc(1, sizeof(*g_s));
    if (!g_o || !g_s) {
        free(g_o);
        free(g_s);
        return 1;
    }

    test_lookup_reads_the_block_phase_first();
    test_mbt_net_status_installs_the_fdma_frequency();
    test_mbt_bridge_resolves_deferred_with_the_stored_type();
    test_parked_announcement_heard_again_resolves_in_the_block_phase();
    test_lcw_net_status_resolves_with_the_stored_type();
    test_lcch_resolves_tdma();
    test_lcch_nsb_guard();
    test_lcch_secondary_naming_its_primary();
    test_landed_tune_is_the_receiving_carrier();
    test_replay_carrier_is_the_decoded_batch();
    test_iq_stream_carrier_is_the_declared_frequency();
    test_checked_block_on_a_known_carrier_clears_its_failure();
    test_rigctl_lcch_seed_classifies_only_an_attributable_carrier();
    test_rigctl_seed_log_names_the_seed_apart();
    test_rtl_carrier_is_the_applied_centre();
    test_moved_primary_forgets_either_type();
    test_unlogged_suppression_is_logged_once_the_log_opens();
    test_alias_seed_while_following_voice_keeps_the_type();
    test_secondary_seed_type_stays_on_its_carrier();

    p25_sm_init_ctx(p25_sm_get_ctx(), NULL, NULL);
    dsd_state_trunk_lcn_free(g_s);
    dsd_state_ext_free_all(g_s);
    free(g_o);
    free(g_s);
    if (g_fail) {
        return 1;
    }
    DSD_FPRINTF(stderr, "P25_CC_BLOCK_PHASE: OK\n");
    return 0;
}
