// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The site's teardown of a Phase 2 call after its hangtime. Some sites hold a slot with MAC_HANGTIME once its talker
 * stops (1.2-1.6 s on the air), repeat the call's own grant update meanwhile, and only then tear the call down with
 * two or three FACCH MAC_END_PTT naming the network address and the call's talkgroup. The trunk state machine keeps a
 * record of the followed transmission MAC_HANGTIME closed, counts the teardown's ENDs against it, and on the second
 * within 1 s releases the voice channel, or gives up only the slot while the companion slot still has a call
 * (p25_trunk_sm.c, handle_facch_voice_end()).
 *
 * The same cases pin what the release decisions read on the voice channel: another system's MAC_END_PTT and MAC
 * Release by their color code, the LCCH's MAC_SIGNAL-only dispatch, MAC_SIGNAL voice users, a MAC Release inside a
 * MAC_ACTIVE, an END's repeat tail, a companion whose crypto classification runs, the call of a slot the machine gives
 * up, and the slot the channel_release line names.
 *
 * The cases run on the test decode clock, which each one moves forward before its events; two slots' events are
 * interleaved in time order. Every case asserts the record and each slot's assignment between its steps, so a pair
 * that was refused cannot pass for one that gave up a slot.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25_xcch.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../../src/protocol/p25/p25_trunk_sm_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/receive_types.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#define NET_ADDRESS       0xFFFFFF
#define CH_SLOT0          0x1234
#define CH_SLOT1          0x1235
#define VC_FREQ_HZ        851500000L

/* A decode instant far from any platform clock reading; a case moves it in whole milliseconds. */
#define TEST_DECODE_T0_NS 1000000000000000000ULL

static dsd_opts* g_opts;
static dsd_state* g_state;
static int g_return_requests;
static int g_return_defer; /* returns to the control channel still to defer */
static int g_return_fail;  /* returns to the control channel still to fail (after the deferred ones) */

static dsd_trunk_tune_result
test_tune_request(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)ted_sps;
    (void)request_id;
    return freq > 0 ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED;
}

/* As the engine's return does (src/engine/trunk_tuning.c), the decoder's active-slot hint goes with the carrier. */
static dsd_trunk_tune_result
test_return_request(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)request_id;
    if (g_return_defer > 0) {
        g_return_defer--;
        return DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    if (g_return_fail > 0) {
        g_return_fail--;
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    g_return_requests++;
    if (state) {
        state->p25_p2_active_slot = -1;
    }
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static p25_sm_ctx_t*
sm(void) {
    return p25_sm_get_ctx();
}

static void
at_ms(uint64_t ms) {
    dsd_decode_clock_test_set_ns(TEST_DECODE_T0_NS + (ms * 1000000ULL));
}

/* A fresh machine on the control channel, with a hangtime (-t) of @p hang_s seconds, a grant timeout of @p grant_s
   seconds (0: the default) and one TDMA voice frequency whose channel 0x1234 is slot 0 and 0x1235 slot 1. */
static void
begin_with_timers(float hang_s, double grant_s) {
    dsd_state_ext_free_all(g_state);
    DSD_MEMSET(g_opts, 0, sizeof(*g_opts));
    DSD_MEMSET(g_state, 0, sizeof(*g_state));
    g_return_requests = 0;
    g_return_defer = 0;
    g_return_fail = 0;
    g_opts->trunk_enable = 1;
    g_opts->trunk_hangtime = hang_s;
    g_opts->p25_grant_voice_to_s = grant_s;
    g_opts->trunk_tune_group_calls = 1;
    g_state->p25_cc_freq = 851000000;
    // The SM defers TDMA grants until the descrambler seed (WACN/SYSID/NAC) is known.
    g_state->p2_wacn = 0x12345;
    g_state->p2_sysid = 0x2A3;
    g_state->p2_cc = 0x2B4;
    g_state->trunk_chan_map[CH_SLOT0] = VC_FREQ_HZ;
    g_state->trunk_chan_map[CH_SLOT1] = VC_FREQ_HZ;
    g_state->p25_chan_tdma_explicit[1] = 2;
    g_state->synctype = g_state->lastsynctype = DSD_SYNC_P25P2_POS;
    at_ms(0U);
    p25_sm_init_ctx(sm(), g_opts, g_state);
}

static void
begin_with_hangtime(float hang_s) {
    begin_with_timers(hang_s, 0.0);
}

static void
begin(void) {
    begin_with_hangtime(2.0f);
}

static void
deliver(const p25_sm_event_t* ev) {
    p25_sm_event(sm(), g_opts, g_state, ev);
}

/* One sender for each event the cases build in place, with its constructor's arguments. */
static void
send_group_grant(int channel, long freq_hz, int tg, int src, int svc_bits) {
    const p25_sm_event_t ev = p25_sm_ev_group_grant(channel, freq_hz, tg, src, svc_bits);
    deliver(&ev);
}

static void
send_group_grant_update(int channel, long freq_hz, int tg, int src, int svc_bits) {
    const p25_sm_event_t ev = p25_sm_ev_group_grant_update(channel, freq_hz, tg, src, svc_bits);
    deliver(&ev);
}

static void
send_indiv_grant(int channel, long freq_hz, int dst, int src, int svc_bits) {
    const p25_sm_event_t ev = p25_sm_ev_indiv_grant(channel, freq_hz, dst, src, svc_bits);
    deliver(&ev);
}

static void
send_ptt_call(int slot, int tg, int dst, int src, int is_group, int svc_bits) {
    const p25_sm_event_t ev = p25_sm_ev_ptt_call(slot, tg, dst, src, is_group, svc_bits);
    deliver(&ev);
}

static void
send_active_call(int slot, int tg, int dst, int src, int is_group, int svc_bits) {
    const p25_sm_event_t ev = p25_sm_ev_active_call(slot, tg, dst, src, is_group, svc_bits);
    deliver(&ev);
}

static void
send_facch_end_call_at(int slot, int tg, int src, double observed_m) {
    const p25_sm_event_t ev = p25_sm_ev_facch_end_call_at(slot, tg, src, observed_m);
    deliver(&ev);
}

static void
send_hangtime(int slot) {
    const p25_sm_event_t ev = p25_sm_ev_hangtime(slot);
    deliver(&ev);
}

static void
send_idle(int slot) {
    const p25_sm_event_t ev = p25_sm_ev_idle(slot);
    deliver(&ev);
}

/* A followed group call on @p slot: its grant and its MAC_PTT. */
static void
follow_call(int slot, int tg, int src) {
    send_group_grant(slot ? CH_SLOT1 : CH_SLOT0, VC_FREQ_HZ, tg, src, 0);
    send_ptt_call(slot, tg, 0, src, 1, 0);
}

/* The source-less update a site repeats for the slot's own call in its hangtime signalling. */
static void
update_svc(int slot, int tg, int svc) {
    send_group_grant_update(slot ? CH_SLOT1 : CH_SLOT0, VC_FREQ_HZ, tg, 0, svc);
}

static void
update(int slot, int tg) {
    update_svc(slot, tg, P25_SM_SVC_UNKNOWN);
}

enum { UPDATES_NONE = 0, UPDATES_SLOT0 = 1, UPDATES_SLOT1 = 2, UPDATES_BOTH = 3 };

/* Three MAC_HANGTIME rounds 30 ms apart from @p ms: slot 0's (its call's talkgroup @p tg0; 0 for none) at each round,
   slot 1's (@p tg1) 10 ms after it, each followed by the call's own update when its bit is set in @p updates. */
static void
hangtime(int tg0, int tg1, uint64_t ms, int updates) {
    for (uint64_t i = 0; i < 3U; i++) {
        if (tg0 > 0) {
            at_ms(ms + (30U * i));
            send_hangtime(0);
            if ((updates & UPDATES_SLOT0) != 0) {
                update(0, tg0);
            }
        }
        if (tg1 > 0) {
            at_ms(ms + (30U * i) + 10U);
            send_hangtime(1);
            if ((updates & UPDATES_SLOT1) != 0) {
                update(1, tg1);
            }
        }
    }
}

/* A FACCH MAC_END_PTT observed now. */
static void
facch_end(int slot, int tg, int src) {
    send_facch_end_call_at(slot, tg, src, dsd_decode_now_mono_s());
}

/* A live call for (@p tg, @p src) of @p kind opened on @p slot in the call store alone: the machine sees no voice
   start, as when a decoder path names a talker the machine is not told of. */
static void
store_call(int slot, dsd_call_kind kind, int tg, int src) {
    const dsd_call_observation live = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = (uint8_t)slot,
        .kind = kind,
        .ota_target_id = (uint64_t)tg,
        .policy_target_id = (uint64_t)tg,
        .ota_source_id = (uint64_t)src,
        .observed_m = dsd_decode_now_mono_s(),
    };
    (void)dsd_call_state_observe(g_state, &live, DSD_CALL_BOUNDARY_BEGIN);
}

static void
tick(void) {
    p25_sm_tick_ctx(sm(), g_opts, g_state);
}

static int
tuned(void) {
    return sm()->state == P25_SM_TUNED && g_return_requests == 0;
}

static int
released(void) {
    return sm()->state == P25_SM_ON_CC && g_return_requests == 1;
}

static int
assigned(int slot) {
    return sm()->slots[slot].grant_active != 0;
}

/* The slot's record of a transmission its hangtime closed: -1 when none stands, else the ENDs counted against it. */
static int
record(int slot) {
    const p25_sm_closed_tx_t* closed = &sm()->slots[slot].closed_tx;
    return closed->valid ? (int)closed->ends : -1;
}

/* Whether two decode-clock readings are the same reading. */
static int
same_reading(double a, double b) {
    return fabs(a - b) <= 1e-9;
}

static int
expect(const char* what, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s (state=%d returns=%d assigned=%d/%d record=%d/%d)\n", what, (int)sm()->state,
                    g_return_requests, assigned(0), assigned(1), record(0), record(1));
        return 1;
    }
    return 0;
}

/* The trunk state machine's diagnostic log, in a private temp file for the case that reads it. */
static char g_sm_log_path[DSD_TEST_PATH_MAX];

static int
open_sm_log(void) {
    const int fd = dsd_test_mkstemp(g_sm_log_path, sizeof g_sm_log_path, "p25_teardown_sm_log");
    if (fd < 0) {
        return 0;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(g_opts->p25_sm_log_file, sizeof g_opts->p25_sm_log_file, "%s", g_sm_log_path);
    return 1;
}

static void
close_sm_log(void) {
    dsd_p25_sm_log_close(g_opts);
    g_opts->p25_sm_log_file[0] = '\0';
    if (g_sm_log_path[0] != '\0') {
        (void)remove(g_sm_log_path);
        g_sm_log_path[0] = '\0';
    }
}

/* Whether the log holds one channel_release line, and it names " slot=@p slot tg=@p tg src=@p src " (any source when
   @p src is negative). */
static int
logged_release_names(int slot, int tg, int src) {
    if (g_opts->p25_sm_log_f != NULL) {
        (void)fflush(g_opts->p25_sm_log_f);
    }
    FILE* fp = dsd_fopen_private(g_sm_log_path, "r");
    if (fp == NULL) {
        return 0;
    }
    char want[96];
    if (src >= 0) {
        DSD_SNPRINTF(want, sizeof want, " slot=%d tg=%d src=%d ", slot, tg, src);
    } else {
        DSD_SNPRINTF(want, sizeof want, " slot=%d tg=%d ", slot, tg);
    }
    int releases = 0;
    int named = 0;
    char line[4096];
    while (fgets(line, sizeof line, fp) != NULL) {
        if (strstr(line, "event=channel_release") != NULL) {
            releases++;
            named = strstr(line, want) != NULL;
        }
    }
    (void)fclose(fp);
    return releases == 1 && named;
}

/* Slot 0's call, followed and closed by its hangtime, with or without the hangtime's own updates. */
static void
slot0_call_in_hangtime(int updates) {
    begin();
    follow_call(0, 1000, 123);
    hangtime(1000, 0, 100U, updates ? UPDATES_SLOT0 : UPDATES_NONE);
}

/* Both slots' calls followed, slot 0's closed by its hangtime and slot 1 still talking. */
static void
slot0_in_hangtime_slot1_live(void) {
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
}

/* Two FACCH ENDs from the network address for @p tg on @p slot, at @p first_ms and 60 ms later. */
static void
end_pair(int slot, int tg, uint64_t first_ms) {
    at_ms(first_ms);
    facch_end(slot, tg, NET_ADDRESS);
    at_ms(first_ms + 60U);
    facch_end(slot, tg, NET_ADDRESS);
}

/* The first END only counts; the second releases the carrier once. */
static int
case_release_after_hangtime(int updates) {
    int fail = 0;
    slot0_call_in_hangtime(updates);
    fail |= expect("the hangtime closed the followed transmission and left its record",
                   record(0) == 0 && sm()->slots[0].closed_tx.tg == 1000 && sm()->slots[0].closed_tx.src == 123
                       && !sm()->slots[0].voice_active);
    const double hang_started = p25_sm_hangtime_started_m(sm());
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the first END only counts", tuned() && assigned(0) && record(0) == 1);
    fail |= expect("the first END moves no hang countdown and arms no guard",
                   same_reading(p25_sm_hangtime_started_m(sm()), hang_started) && !sm()->recent_call_ends[0].valid
                       && sm()->slots[0].last_end_m <= 0.0);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the second END releases the carrier once", released());
    return fail;
}

/* Both ENDs at one clock reading: the receiver decodes bursts in batches. */
static int
case_release_at_one_reading(void) {
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    facch_end(0, 1000, NET_ADDRESS);
    return expect("two ENDs at one clock reading release", released());
}

/* An END naming the transmission's own talker counts with one naming the network, in either order. */
static int
case_release_talker_and_network(int talker_first) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, talker_first ? 123 : NET_ADDRESS);
    fail |= expect("an END naming the network or the talker counts", tuned() && record(0) == 1);
    at_ms(1560U);
    facch_end(0, 1000, talker_first ? NET_ADDRESS : 123);
    fail |= expect("the talker's END and the network's END make a pair", released());
    return fail;
}

/* An update between the ENDs: the second END is a first END again, the third releases. */
static int
case_count_restarts_after_update(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1530U);
    update(0, 1000);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("an END after an update between the ENDs is a first END again",
                   tuned() && assigned(0) && record(0) == 1
                       && sm()->slots[0].closed_tx.end_seq == sm()->slots[0].grant_seq);
    at_ms(1620U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the next END releases", released());
    return fail;
}

/* An update at the first END's own clock reading, after it, stands between the ENDs too. */
static int
case_count_restarts_after_update_at_its_reading(void) {
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    update(0, 1000);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    return expect("an update at the first END's own reading voids the count", tuned() && assigned(0) && record(0) == 1);
}

/* ENDs more than 1 s apart: the late one is a first END again. */
static int
case_count_restarts_after_a_second(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(2600U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("ENDs more than 1 s apart keep the carrier", tuned() && assigned(0) && record(0) == 1);
    at_ms(2660U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("an END within 1 s of the late one releases", released());
    return fail;
}

/* An END observed before a grant but handed over after it speaks for nothing the grant left; the next two ENDs,
   observed after the grant, release. */
static int
case_end_observed_before_a_grant(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(600U);
    const double before_grant_m = dsd_decode_now_mono_s();
    at_ms(640U);
    update(0, 1000);
    send_facch_end_call_at(0, 1000, NET_ADDRESS, before_grant_m);
    fail |= expect("an END observed before the slot's last grant is not counted", tuned() && record(0) == 0);
    at_ms(660U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the next END is the first", tuned() && record(0) == 1);
    at_ms(720U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("and the one after it releases", released());
    return fail;
}

/* An END handed over after the first counted one but observed before it is ignored: it neither completes the pair nor
   restarts the count; the next END observed after the first does. */
static int
case_end_observed_before_the_counted_one(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1450U);
    const double earlier_m = dsd_decode_now_mono_s();
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    send_facch_end_call_at(0, 1000, NET_ADDRESS, earlier_m);
    fail |= expect("an END observed before the counted one is ignored",
                   tuned() && record(0) == 1 && same_reading(sm()->slots[0].closed_tx.end_m, dsd_decode_now_mono_s()));
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the next END observed after the first releases", released());
    return fail;
}

/* Both slots followed and both in hangtime: slot 0's teardown gives up only slot 0; slot 1's then releases. */
static int
case_both_slots_in_hangtime(int updates) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 2000, 100U, updates ? UPDATES_BOTH : UPDATES_NONE);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("slot 0's first END changes nothing", tuned() && assigned(0) && record(0) == 1);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("slot 0's pair gives up slot 0, not the carrier",
                   tuned() && !assigned(0) && record(0) == -1 && assigned(1) && record(1) == 0);
    at_ms(1700U);
    facch_end(1, 2000, NET_ADDRESS);
    fail |= expect("slot 1's first END keeps the carrier", tuned() && record(1) == 1);
    at_ms(1760U);
    facch_end(1, 2000, NET_ADDRESS);
    fail |= expect("slot 1's own pair then releases", released());
    return fail;
}

/* An update after a slot-only teardown assigns the slot again; that assignment keeps the carrier through the companion's
   teardown, and a late repeat of the old teardown speaks for nothing on it. */
static int
case_reassigned_after_slot_only(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 2000, 100U, UPDATES_BOTH);
    end_pair(0, 1000, 1500U);
    fail |= expect("the teardown left slot 0 unassigned", tuned() && !assigned(0));
    const uint32_t seq_before = sm()->slots[0].grant_seq;
    at_ms(1600U);
    update(0, 1000);
    fail |= expect("an update after the teardown assigns slot 0 again",
                   tuned() && assigned(0) && sm()->slots[0].grant_seq != seq_before && record(0) == -1);
    at_ms(1620U);
    facch_end(0, 1000, NET_ADDRESS);
    end_pair(1, 2000, 1700U);
    fail |= expect("the new assignment keeps the carrier through slot 1's teardown",
                   tuned() && assigned(0) && !assigned(1));
    return fail;
}

/* Slot 0, granted again in its hangtime, is torn down while slot 1's transmission ended less than a hangtime ago: only
   slot 0 is given up, and the hang countdown from the last followed traffic releases the carrier, whichever slot
   stopped last. Nothing of the vacated slot holds it longer. */
static int
case_slot_only_then_the_countdown(int slot0_last) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    g_opts->trunk_tune_enc_calls = 1;
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    // The later of the two stops is the countdown's origin: slot 1 at 110 ms, or slot 0 at 600 ms.
    hangtime(slot0_last ? 0 : 1000, 2000, 100U, UPDATES_NONE);
    if (slot0_last) {
        hangtime(1000, 0, 600U, UPDATES_NONE);
    }
    at_ms(800U);
    update(0, 1000);
    end_pair(0, 1000, 1500U);
    fail |= expect("the pair gives up slot 0 while slot 1's gap is open", tuned() && !assigned(0) && assigned(1));
    fail |= expect("the decoder's active slot moves to slot 1", g_state->p25_p2_active_slot == 1);
    const uint64_t deadline_ms = slot0_last ? 2600U : 2110U;
    at_ms(deadline_ms - 100U);
    tick();
    fail |= expect("the carrier is kept until the hangtime after the last followed traffic", tuned());
    at_ms(deadline_ms + 100U);
    tick();
    fail |= expect("the hang countdown then releases", released());
    fail |= expect("the countdown's release names slot 1, its talkgroup and its talker",
                   logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

/* A companion whose transmission MAC_IDLE closed less than a hangtime ago bridges the teardown the same way. */
static int
case_companion_idle_gap_open(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_idle(1);
    hangtime(1000, 0, 110U, UPDATES_SLOT0);
    end_pair(0, 1000, 1500U);
    fail |= expect("a companion's open gap keeps the carrier", tuned() && !assigned(0) && assigned(1));
    at_ms(2300U);
    tick();
    fail |= expect("the hang countdown then releases", released());
    return fail;
}

/* The companion's transmission ended (MAC_IDLE) more than a hangtime ago: slot 0's pair releases the carrier. When the
   call store alone shows a live call on the companion, only slot 0 is given up. */
static int
case_companion_gap_closed(int live_in_call_store) {
    begin_with_hangtime(1.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_idle(1);
    at_ms(900U);
    send_hangtime(0);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    if (live_in_call_store) {
        at_ms(1530U);
        store_call(1, DSD_CALL_KIND_GROUP_VOICE, 2000, 789);
    }
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    if (live_in_call_store) {
        return expect("a companion live in the call store keeps the carrier", tuned() && !assigned(0));
    }
    return expect("a companion whose gap has closed does not hold the teardown", released());
}

/* The second END is handed over after the companion stopped, though observed before: the companion is judged as of the
   decision. */
static int
case_second_end_after_the_companion_stopped(void) {
    slot0_in_hangtime_slot1_live();
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1560U);
    const double second_end_m = dsd_decode_now_mono_s();
    at_ms(1570U);
    send_idle(1);
    at_ms(1580U);
    send_facch_end_call_at(0, 1000, NET_ADDRESS, second_end_m);
    return expect("a second END handed over after the companion stopped keeps the carrier", tuned() && !assigned(0));
}

/* Giving up the slot also drops the service options the hangtime's own voice-user message left. */
static int
case_slot_given_up_keeps_no_service_options(void) {
    slot0_in_hangtime_slot1_live();
    g_state->dmr_so = 0x40;
    end_pair(0, 1000, 1500U);
    return expect("a slot given up keeps no service options", tuned() && !assigned(0) && g_state->dmr_so == 0U);
}

/* A new call granted on the companion between the two ENDs: only slot 0 is given up. */
static int
case_companion_granted_between_the_ends(void) {
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1530U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    return expect("a companion granted between the ENDs keeps the carrier", tuned() && assigned(1) && !assigned(0));
}

/* An active companion: only slot 0 is given up. */
static int
case_companion_active(void) {
    slot0_in_hangtime_slot1_live();
    end_pair(0, 1000, 1500U);
    return expect("an active companion keeps the carrier", tuned() && sm()->slots[1].voice_active && !assigned(0));
}

/* The companion closed and granted again at one clock reading between the ENDs, with a hangtime too short to bridge its
   gap: it awaits its call's voice, at the teardown and at the hang countdown after it. */
static int
case_companion_granted_at_its_stop_reading(void) {
    int fail = 0;
    begin_with_hangtime(0.02f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    at_ms(400U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(430U);
    send_idle(1);
    update(1, 2000);
    at_ms(460U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("a companion granted at its stop's own reading keeps the carrier",
                   tuned() && assigned(1) && !assigned(0));
    at_ms(500U);
    tick();
    return fail | expect("the hang countdown waits for that companion's voice too", tuned() && assigned(1));
}

/* Main's END-first release is unchanged: alone, and with a companion in hangtime. */
static int
case_end_first_unchanged(int companion_in_hangtime) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    if (companion_in_hangtime) {
        follow_call(1, 2000, 456);
        hangtime(0, 2000, 100U, UPDATES_NONE);
    }
    at_ms(300U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("END-first: the first END keeps the carrier", tuned() && record(0) == -1);
    at_ms(360U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("END-first: the second END releases, as before", released());
    return fail;
}

/* A call that moves to the companion slot leaves the slot it left as the teardown does (p25_slot_vacate()): unassigned,
   and without the service options a voice user wrote for it. */
static int
case_moved_call_leaves_no_service_options(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    g_state->dmr_so = 0x40;
    at_ms(100U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 1000, 123, 0);
    fail |= expect("the call moved to slot 1", tuned() && assigned(1) && !assigned(0));
    fail |= expect("the slot it left keeps no service options", g_state->dmr_so == 0U);
    return fail;
}

/* A reply in the hangtime after a lone END is the slot's next transmission, named or identity-less, and the END that
   follows it at once is that transmission's. */
static int
case_reply_after_a_lone_end(int named) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1800U);
    const p25_sm_event_t reply = named ? p25_sm_ev_active_call(0, 1000, 0, 789, 1, 0) : p25_sm_ev_active(0);
    deliver(&reply);
    fail |=
        expect("a reply after a lone END reopens the slot", tuned() && sm()->slots[0].voice_active && record(0) == -1);
    at_ms(1860U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("an END after the reply completes no pair with the old one", tuned() && assigned(0));
    return fail;
}

/* A MAC_IDLE boundary is not a hangtime: its ENDs stay ignored. */
static int
case_idle_boundary(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    at_ms(100U);
    send_idle(0);
    fail |= expect("MAC_IDLE leaves no record", record(0) == -1);
    end_pair(0, 1000, 200U);
    fail |= expect("an END pair after a MAC_IDLE boundary keeps the carrier", tuned() && assigned(0));
    return fail;
}

/* ENDs naming another talkgroup, another talker, or no talkgroup are not counted. */
static int
case_ends_for_another_call(void) {
    int fail = 0;
    static const int other_end[3][2] = {{2000, NET_ADDRESS}, {1000, 456}, {0, NET_ADDRESS}};
    slot0_call_in_hangtime(1);
    for (uint64_t i = 0; i < 3U; i++) {
        at_ms(1500U + (120U * i));
        facch_end(0, other_end[i][0], other_end[i][1]);
        at_ms(1560U + (120U * i));
        facch_end(0, other_end[i][0], other_end[i][1]);
        fail |= expect("ENDs naming another talkgroup, talker or none are not counted",
                       tuned() && assigned(0) && record(0) == 0);
    }
    return fail;
}

/* An assignment never followed on this visit (joined in its hangtime). */
static int
case_never_followed(void) {
    int fail = 0;
    begin();
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, 0);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    fail |= expect("a hangtime with no followed transmission leaves no record", record(0) == -1);
    end_pair(0, 1000, 1500U);
    fail |= expect("ENDs before any followed transmission keep the carrier", tuned() && assigned(0));
    return fail;
}

/* The slot's conversation lapsed while the companion kept the carrier; an update then names the talkgroup again (a new
   call), and ENDs arrive before its voice. */
static int
case_lapsed_follow_granted_again(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 0, 100U, UPDATES_NONE);
    for (uint64_t ms = 300U; ms <= 2700U; ms += 300U) {
        at_ms(ms);
        send_active_call(1, 2000, 0, 456, 1, 0);
    }
    at_ms(2800U);
    update(0, 1000);
    fail |= expect("an update after a lapsed follow clears the record", record(0) == -1 && assigned(0));
    at_ms(2900U);
    send_idle(1);
    end_pair(0, 1000, 5000U);
    fail |= expect("ENDs after a lapsed follow was granted again keep the carrier", tuned() && assigned(0));
    return fail;
}

/* An assignment-form grant for the talkgroup after the hangtime is the slot's next call: on the replace path, and on
   the repeat path (a new assignment on the companion reset the carrier's activity mark first), where only its form,
   not a source, says so. */
static int
case_assignment_after_hangtime(int via_repeat) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    if (via_repeat) {
        at_ms(1300U);
        send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0);
    }
    at_ms(1400U);
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, via_repeat ? 0 : 789, 0);
    fail |= expect("an assignment after the hangtime clears the record", record(0) == -1 && assigned(0));
    end_pair(0, 1000, 1500U);
    fail |= expect("ENDs after a new assignment of the talkgroup keep the carrier", tuned() && assigned(0));
    return fail;
}

/* An update naming a talker after the hangtime is the slot's next call. */
static int
case_update_naming_a_talker(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1400U);
    send_group_grant_update(CH_SLOT0, VC_FREQ_HZ, 1000, 789, P25_SM_SVC_UNKNOWN);
    fail |= expect("an update naming a talker clears the record", record(0) == -1 && assigned(0));
    end_pair(0, 1000, 1500U);
    fail |= expect("ENDs after an update naming a talker keep the carrier", tuned() && assigned(0));
    return fail;
}

/* A MAC Release after the hangtime. */
static int
case_mac_release(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1400U);
    p25_sm_emit_mac_release(g_opts, g_state, 0, dsd_decode_now_mono_s());
    fail |= expect("a MAC Release clears the record", record(0) == -1);
    end_pair(0, 1000, 1500U);
    fail |= expect("ENDs after a MAC Release keep the carrier", tuned() && assigned(0));
    return fail;
}

enum { CALL_UNIT_TO_UNIT = 0, CALL_UNIT_TO_UNIT_GROUP_FIELD = 1, CALL_TELEPHONE = 2 };

/* An individual call is left to the timers, whatever group field its ENDs carry; so is a telephone call. */
static int
case_individual_call(int kind) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_private_calls = 1;
    send_indiv_grant(CH_SLOT0, VC_FREQ_HZ, 700, kind == CALL_TELEPHONE ? 0 : 123, 0);
    const p25_sm_event_t voice = kind == CALL_TELEPHONE ? p25_sm_ev_active_call_source_absent(0, 0, 700, 0, 0)
                                                        : p25_sm_ev_ptt_call(0, 0, 700, 123, 0, 0);
    deliver(&voice);
    fail |= expect("the individual call is followed", tuned() && sm()->slots[0].voice_active);
    for (uint64_t i = 0; i < 3U; i++) {
        at_ms(100U + (30U * i));
        send_hangtime(0);
    }
    fail |= expect("an individual call's hangtime leaves no record", record(0) == -1);
    end_pair(0, kind == CALL_UNIT_TO_UNIT_GROUP_FIELD ? 1000 : 0, 1500U);
    fail |= expect("an individual call's ENDs after hangtime keep the carrier", tuned() && assigned(0));
    return fail;
}

/* A live call in the call store on the slot, opened by a path that told the machine of no voice start. */
static int
case_live_call_in_the_call_store(void) {
    slot0_call_in_hangtime(1);
    at_ms(1400U);
    store_call(0, DSD_CALL_KIND_GROUP_VOICE, 1000, 789);
    end_pair(0, 1000, 1500U);
    return expect("ENDs while the call store holds a live call are not counted",
                  tuned() && assigned(0) && record(0) == 0);
}

/* Another call opened and ended in the call store on the slot between the two ENDs. */
static int
case_call_came_and_went(void) {
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1520U);
    store_call(0, DSD_CALL_KIND_GROUP_VOICE, 1000, 789);
    at_ms(1540U);
    (void)dsd_call_state_end_ex(g_state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_SYNC_LOSS);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    return expect("an END after another call came and went on the slot keeps the carrier", tuned() && assigned(0));
}

/* The call store's call on the slot was another talkgroup's, or a private call to a radio numbered like the talkgroup,
   when the hangtime closed it: nothing the assignment's talkgroup could be torn down by. */
static int
case_hangtime_closed_another_call(int private_call) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    at_ms(50U);
    store_call(0, private_call ? DSD_CALL_KIND_PRIVATE_VOICE : DSD_CALL_KIND_GROUP_VOICE, private_call ? 1000 : 2000,
               456);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    fail |= expect("a hangtime that closed another call leaves no record", record(0) == -1);
    at_ms(1500U);
    facch_end(0, 1000, 456);
    at_ms(1560U);
    facch_end(0, 1000, 456);
    fail |= expect("ENDs after a hangtime that closed another call keep the carrier", tuned() && assigned(0));
    return fail;
}

/* A start the receive policy is still checking is the slot's next transmission: it clears the record. */
static int
case_checking_start_clears_the_record(void) {
    int fail = 0;
    begin();
    g_opts->receive.filters[DSD_RECEIVE_NAC].enabled = 1;
    if (dsd_receive_set_parse(DSD_RECEIVE_NAC, "2B4", &g_opts->receive.filters[DSD_RECEIVE_NAC].allow, NULL, 0) != 0) {
        return expect("NAC filter set", 0);
    }
    g_state->p2_cc_verified = 1U;
    g_state->p2_proven_nac = 0x2B4;
    g_state->receive_codes_fresh_freq = VC_FREQ_HZ;
    follow_call(0, 1000, 123);
    fail |= expect("the admitted call is followed", tuned() && sm()->slots[0].voice_active);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    fail |= expect("its hangtime left the record", record(0) == 0);
    // The carrier's NAC is no longer proven: the policy is checking again.
    g_state->p2_cc_verified = 0U;
    g_state->p2_proven_nac = -1;
    at_ms(1200U);
    send_ptt_call(0, 1000, 0, 789, 1, 0);
    fail |= expect("a start the policy is still checking clears the record",
                   record(0) == -1 && !sm()->slots[0].voice_active);
    return fail;
}

/* A CRC-valid FACCH MAC PDU (@p mac, 18 octets before the CRC-12) as the FACCH decoder hands it over. */
static void
facch_payload(int payload[180], const uint8_t mac[18]) {
    DSD_MEMSET(payload, 0, sizeof(int) * 180U);
    for (int i = 0; i < 144; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[144 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 144) == 0) {
            return;
        }
    }
}

/* A MAC_HANGTIME whose message is talkgroup @p tg's implicit grant update on channel CH_SLOT0. */
static void
hangtime_pdu(int payload[180], int tg) {
    uint8_t mac[18] = {0};
    mac[0] = 0xC0; // MAC_HANGTIME
    mac[1] = 0x42; // Group Voice Channel Grant Update - Implicit: channel, group, channel, group
    mac[2] = mac[6] = (uint8_t)(CH_SLOT0 >> 8);
    mac[3] = mac[7] = (uint8_t)(CH_SLOT0 & 0xFF);
    mac[4] = mac[8] = (uint8_t)(tg >> 8);
    mac[5] = mac[9] = (uint8_t)(tg & 0xFF);
    facch_payload(payload, mac);
}

/* A MAC_END_PTT from the network address for talkgroup @p tg. */
static void
end_pdu(int payload[180], int tg) {
    uint8_t mac[18] = {0};
    mac[0] = 0x40; // MAC_END_PTT
    mac[13] = mac[14] = mac[15] = 0xFF;
    mac[16] = (uint8_t)(tg >> 8);
    mac[17] = (uint8_t)(tg & 0xFF);
    facch_payload(payload, mac);
}

/* A MAC_ACTIVE whose message is a Group Voice Channel User for talkgroup @p tg and talker @p src, with service options
   @p svc. */
static void
active_voice_user_pdu(int payload[180], int tg, int src, int svc) {
    uint8_t mac[18] = {0};
    mac[0] = 0x80; // MAC_ACTIVE
    mac[1] = 0x01; // Group Voice Channel User: service options, group, source
    mac[2] = (uint8_t)svc;
    mac[3] = (uint8_t)(tg >> 8);
    mac[4] = (uint8_t)(tg & 0xFF);
    mac[5] = (uint8_t)(src >> 16);
    mac[6] = (uint8_t)(src >> 8);
    mac[7] = (uint8_t)(src & 0xFF);
    facch_payload(payload, mac);
}

/* A MAC_ACTIVE whose message is an own-system MAC Release (forced, call preemption, the site's color code 0x2B4). */
static void
mac_release_pdu(int payload[180]) {
    uint8_t mac[18] = {0};
    mac[0] = 0x80; // MAC_ACTIVE
    const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, 0x02, 0xB4};
    for (size_t i = 0; i < sizeof release; i++) {
        mac[i + 1U] = release[i];
    }
    facch_payload(payload, mac);
}

/* A CRC-valid SACCH MAC PDU (@p mac, 21 octets before the CRC-12) for voice slot @p slot through the real handler; a
   SACCH burst carries the other slot's signalling. */
static void
sacch_pdu(const uint8_t mac[21], int slot) {
    int payload[180] = {0};
    for (int i = 0; i < 168; i++) {
        payload[i] = (mac[i / 8] >> (7 - (i % 8))) & 1;
    }
    for (int crc = 0; crc < 4096; crc++) {
        for (int i = 0; i < 12; i++) {
            payload[168 + i] = (crc >> (11 - i)) & 1;
        }
        if (crc12_xb_bridge(payload, 168) == 0) {
            break;
        }
    }
    const int saved = g_state->currentslot;
    g_state->currentslot = slot ^ 1;
    process_SACCH_MAC_PDU(g_opts, g_state, payload);
    g_state->currentslot = saved;
}

/* The MAC octets of a MAC_ACTIVE whose first message is an own-system MAC Release (forced, the site's color code) and,
   with @p then_voice_user, whose second is a Group Voice Channel User for talkgroup @p tg and talker @p src. */
static void
active_release_mac(uint8_t mac[21], int then_voice_user, int tg, int src) {
    DSD_MEMSET(mac, 0, 21U);
    mac[0] = 0x80; // MAC_ACTIVE
    const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, 0x02, 0xB4};
    for (size_t i = 0; i < sizeof release; i++) {
        mac[i + 1U] = release[i];
    }
    if (then_voice_user) {
        mac[8] = 0x01; // Group Voice Channel User: service options, group, source
        mac[10] = (uint8_t)(tg >> 8);
        mac[11] = (uint8_t)(tg & 0xFF);
        mac[12] = (uint8_t)(src >> 16);
        mac[13] = (uint8_t)(src >> 8);
        mac[14] = (uint8_t)(src & 0xFF);
    }
}

/* The FACCH PDU @p payload through the real handler, what it printed into @p out. 1 when it was read. */
static int
facch_pdu_prints(int payload[180], char* out, size_t capacity) {
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "p25_hangtime_teardown") != 0) {
        return 0;
    }
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    (void)dsd_test_capture_stderr_end(&cap);
    return dsd_test_capture_stderr_read(&cap, out, capacity) == 0;
}

/* Whether the call store holds the call of @p epoch on slot 0, ended for @p end_reason. */
static int
ended_call_is(uint64_t epoch, uint8_t end_reason) {
    dsd_call_snapshot call;
    return dsd_call_state_get(g_state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED && call.epoch == epoch
           && call.end_reason == end_reason;
}

/* A MAC_IDLE whose message is talkgroup @p tg's implicit grant update on @p channel. */
static void
idle_pdu(int payload[180], int channel, int tg) {
    uint8_t mac[18] = {0};
    mac[0] = 0x60; // MAC_IDLE
    mac[1] = 0x42; // Group Voice Channel Grant Update - Implicit: channel, group, channel, group
    mac[2] = mac[6] = (uint8_t)(channel >> 8);
    mac[3] = mac[7] = (uint8_t)(channel & 0xFF);
    mac[4] = mac[8] = (uint8_t)(tg >> 8);
    mac[5] = mac[9] = (uint8_t)(tg & 0xFF);
    facch_payload(payload, mac);
}

/* The companion's MAC_IDLE carries the implicit grant update for its own call. The IDLE keeps that grant but ends the
   wait for its voice, as the state machine already rules (issue #747, P25_SM_UNIFIED_CORE
   test_tdma_idle_ends_voice_with_newer_grant): once the companion's hangtime is over it holds nothing, so slot 0's
   teardown releases the carrier; inside that hangtime only slot 0 is given up. */
static int
case_companion_idle_keeps_its_grant(int inside_its_hangtime) {
    int fail = 0;
    begin_with_hangtime(1.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    int payload[180];
    const uint32_t seq_before = sm()->slots[1].grant_seq;
    at_ms(100U);
    g_state->currentslot = 1;
    idle_pdu(payload, CH_SLOT1, 2000);
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    g_state->currentslot = 0;
    fail |= expect("the companion's IDLE ended its transmission and kept its grant",
                   assigned(1) && !sm()->slots[1].voice_active && sm()->slots[1].grant_seq != seq_before
                       && sm()->slots[1].acquire_ended == 1);
    at_ms(inside_its_hangtime ? 300U : 900U);
    send_hangtime(0);
    end_pair(0, 1000, inside_its_hangtime ? 600U : 1500U);
    if (inside_its_hangtime) {
        return fail
               | expect("inside the companion's hangtime only slot 0 is given up",
                        tuned() && !assigned(0) && assigned(1));
    }
    return fail | expect("after the companion's hangtime the teardown releases", released());
}

/* The companion's call is in a crypto classification inside its budget (encryption lockout on, its gap long over):
   only slot 0 is given up. */
static int
case_companion_classifying(void) {
    int fail = 0;
    begin_with_hangtime(1.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_idle(1);
    at_ms(900U);
    send_hangtime(0);
    at_ms(1400U);
    p25_sm_emit_crypto_pending(g_opts, g_state, 1);
    fail |=
        expect("the companion's call is classifying", g_state->p25_crypto_state[1] == DSD_P25_CRYPTO_ENCRYPTED_PENDING
                                                          && sm()->slots[1].crypto_attempt_m > 0.0);
    end_pair(0, 1000, 1500U);
    fail |= expect("a classifying companion keeps the carrier", tuned() && !assigned(0) && assigned(1));
    return fail;
}

/* A MAC Release on a slot that holds no followed assignment stamps its stop, but that is no conversation gap: slot 0's
   teardown releases the carrier. */
static int
case_mac_release_on_an_unassigned_companion(void) {
    begin();
    follow_call(0, 1000, 123);
    at_ms(100U);
    p25_sm_emit_mac_release(g_opts, g_state, 1, dsd_decode_now_mono_s());
    hangtime(1000, 0, 200U, UPDATES_SLOT0);
    end_pair(0, 1000, 1500U);
    return expect("a MAC Release on an unassigned companion does not hold the teardown", released());
}

/* A source-less update long after the slot's conversation and the wait its hangtime update began ran out (the
   companion kept the carrier) is the slot's next call: the old transmission's record goes, and ENDs then leave the
   new assignment in place. */
static int
case_update_after_the_conversation(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    for (uint64_t ms = 300U; ms <= 9900U; ms += 300U) {
        at_ms(ms);
        send_active_call(1, 2000, 0, 456, 1, 0);
    }
    fail |= expect("the record outlived the hangtime while its wait stood", record(0) == 0);
    at_ms(10000U);
    update(0, 1000);
    fail |= expect("an update after the conversation and its wait clears the record", record(0) == -1 && assigned(0));
    end_pair(0, 1000, 10100U);
    fail |= expect("ENDs after it leave slot 0's assignment in place", tuned() && assigned(0));
    return fail;
}

/* A grant on the companion that a MAC Release ended before any voice came: no call is waited on there, so slot 0's
   teardown releases the carrier. */
static int
case_mac_released_grant_on_the_companion(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    at_ms(50U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0);
    at_ms(100U);
    p25_sm_emit_mac_release(g_opts, g_state, 1, dsd_decode_now_mono_s());
    fail |= expect("the companion's grant stands, its wait ended", assigned(1) && sm()->slots[1].acquire_ended == 1);
    hangtime(1000, 0, 200U, UPDATES_SLOT0);
    end_pair(0, 1000, 1500U);
    return fail | expect("a companion grant a MAC Release ended does not hold the teardown", released());
}

/* With a short hangtime and grant timeout (-t 1, a 1 s grant timeout), the site repeats the call's update every 120 ms
   through a 1.5 s hangtime: a repeat without a lapse keeps the record past both timers, and the teardown releases. */
static int
case_continuous_updates_past_both_timers(void) {
    int fail = 0;
    begin_with_timers(1.0f, 1.0);
    follow_call(0, 1000, 123);
    at_ms(100U);
    send_hangtime(0);
    for (uint64_t ms = 100U; ms <= 1600U; ms += 120U) {
        at_ms(ms);
        send_hangtime(0);
        update(0, 1000);
    }
    fail |= expect("the record outlives both timers through continuous updates", record(0) == 0);
    end_pair(0, 1000, 1700U);
    return fail | expect("the teardown after them releases", released());
}

/* Voice between the two ENDs whose start is withheld while its crypto classifies (encryption lockout on): it is the
   slot's next transmission, so the second END completes no pair with the first. */
static int
case_classifying_voice_between_the_ends(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1520U);
    p25_sm_emit_crypto_pending(g_opts, g_state, 0);
    fail |= expect("classifying voice clears the record", record(0) == -1);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    return fail | expect("the second END keeps the carrier and the assignment", tuned() && assigned(0));
}

/* Voice activity on @p slot every 100 ms from @p from_ms to @p to_ms, the machine ticking after each. */
static void
voice_activity(int slot, uint64_t from_ms, uint64_t to_ms) {
    for (uint64_t ms = from_ms; ms <= to_ms; ms += 100U) {
        at_ms(ms);
        (void)p25_sm_emit_active(g_opts, g_state, slot);
        tick();
    }
}

/* A transmission whose voice lasts five seconds with no grant repeated meanwhile, closed by a MAC_HANGTIME that
   carries the call's own update: the time its voice took is no lapse in the slot's grants, so the record stands and
   the teardown releases. */
static int
case_long_transmission_then_the_teardown(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    voice_activity(0, 100U, 5000U);
    hangtime(1000, 0, 5100U, UPDATES_SLOT0);
    fail |= expect("the closing update keeps the record of the long transmission", record(0) == 0);
    end_pair(0, 1000, 6500U);
    return fail | expect("the teardown releases", released());
}

/* Slot 1's transmission stopped long ago and its hangtime update began a wait nothing ended, while slot 0 talked on. A
   fresh assignment for slot 1's talkgroup naming another talker keeps that old wait's start, yet it is a call the
   receiver waits on: slot 0's teardown gives up slot 0 alone. */
static int
case_fresh_companion_assignment_keeps_an_old_wait(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_hangtime(1);
    update(1, 2000);
    const double wait_m = sm()->slots[1].acquire_since_m;
    voice_activity(0, 200U, 5000U);
    hangtime(1000, 0, 5100U, UPDATES_SLOT0);
    at_ms(6400U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 789, 0);
    fail |= expect("the fresh assignment keeps the old wait's start",
                   assigned(1) && sm()->slots[1].acquire_ended == 0
                       && same_reading(sm()->slots[1].acquire_since_m, wait_m));
    end_pair(0, 1000, 6450U);
    return fail | expect("slot 0's teardown gives up slot 0 alone", tuned() && !assigned(0) && assigned(1));
}

/* An update in the hangtime whose service options turn the clear call encrypted, before the ENDs or between them (@p
   between_the_ends), with encrypted calls refused or followed (@p follow_encrypted): it names the slot's next call, so
   the record goes and the END pair keeps the carrier and the assignment. */
static int
case_encrypted_update_in_the_hangtime(int between_the_ends, int follow_encrypted) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    g_opts->trunk_tune_enc_calls = follow_encrypted;
    if (!between_the_ends) {
        at_ms(800U);
        update_svc(0, 1000, 0x40);
    }
    at_ms(1500U);
    facch_end(0, 1000, NET_ADDRESS);
    if (between_the_ends) {
        at_ms(1520U);
        update_svc(0, 1000, 0x40);
    }
    fail |= expect("the encrypted options clear the record", record(0) == -1);
    at_ms(1560U);
    facch_end(0, 1000, NET_ADDRESS);
    return fail | expect("the END pair keeps the carrier and the assignment", tuned() && assigned(0));
}

/* With a hangtime of 0 (-t 0), the hang timer waits on the update a closing MAC_HANGTIME carries for the grant timeout,
   at its stop's own clock reading (@p later_reading 0: a replayed capture's clock stands still) as at a later one (1:
   live decoding reads the clock apart). */
static int
case_zero_hangtime_waits_on_the_closing_update(int later_reading) {
    int fail = 0;
    begin_with_hangtime(0.0f);
    follow_call(0, 1000, 123);
    at_ms(100U);
    send_hangtime(0);
    at_ms(later_reading ? 101U : 100U);
    update(0, 1000);
    tick();
    fail |= expect("the hang timer waits on the closing update", tuned());
    at_ms(3200U);
    tick();
    return fail | expect("the grant timeout then releases", released());
}

/* A call whose grant and MAC_PTT carried no service options and whose voice resolved clear (ALG 0x80), so that its
   start waited for that verdict, closed by its hangtime: a repeat whose service options name encryption names the slot's next call, though no crypto classification
   restarts for it. */
static int
case_clear_call_then_encrypted_options(void) {
    int fail = 0;
    begin();
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, P25_SM_SVC_UNKNOWN);
    send_ptt_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    // The MAC_PTT's ESS resolves the call clear after its start was held for the classification; the next voice burst
    // starts it.
    fail |=
        expect("the voice resolves clear",
               p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x80, 0, 0, 1000) == DSD_P25_CRYPTO_CLEAR);
    (void)p25_sm_emit_active(g_opts, g_state, 0);
    fail |= expect("the clear call is followed", sm()->slots[0].voice_active);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    fail |= expect("the record holds the call store's clear verdict",
                   record(0) == 0 && sm()->slots[0].closed_tx.crypto == (uint8_t)DSD_CALL_CRYPTO_CLEAR);
    at_ms(800U);
    update_svc(0, 1000, 0x40);
    fail |= expect("the encrypted options clear the record", record(0) == -1);
    end_pair(0, 1000, 1500U);
    return fail | expect("the END pair keeps the carrier and the assignment", tuned() && assigned(0));
}

/* A call followed with encrypted calls followed, whose grant and MAC_PTT carried no service options and whose voice was
   never classified, closed by its hangtime: a repeat naming service options cannot be told from the slot's next call,
   so it ends the record and the END pair keeps the carrier. */
static int
case_unclassified_call_then_named_options(void) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_enc_calls = 1;
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, P25_SM_SVC_UNKNOWN);
    send_ptt_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    hangtime(1000, 0, 100U, UPDATES_SLOT0);
    const uint8_t crypto = sm()->slots[0].closed_tx.crypto;
    fail |= expect(
        "the record holds no resolved classification",
        record(0) == 0
            && (crypto == (uint8_t)DSD_CALL_CRYPTO_UNKNOWN || crypto == (uint8_t)DSD_CALL_CRYPTO_ENCRYPTED_PENDING));
    at_ms(800U);
    update_svc(0, 1000, 0x40);
    fail |= expect("the named options clear the record", record(0) == -1);
    end_pair(0, 1000, 1500U);
    return fail | expect("the END pair keeps the carrier and the assignment", tuned() && assigned(0));
}

/* An encrypted call followed (encrypted calls followed), closed by its hangtime: its hangtime updates naming encryption
   repeat it, and the teardown releases. */
static int
case_encrypted_call_keeps_its_record(void) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_enc_calls = 1;
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, 0x40);
    send_ptt_call(0, 1000, 0, 123, 1, 0x40);
    (void)p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x1234, 0x1122334455667788ULL, 1000);
    for (uint64_t i = 0; i < 3U; i++) {
        at_ms(100U + (30U * i));
        send_hangtime(0);
        update_svc(0, 1000, 0x40);
    }
    fail |= expect("the record of the encrypted transmission stands",
                   record(0) == 0 && sm()->slots[0].closed_tx.crypto != (uint8_t)DSD_CALL_CRYPTO_CLEAR);
    end_pair(0, 1000, 1500U);
    return fail | expect("the teardown releases", released());
}

/* A regroup call followed under its clear-key override (encryption lockout on), closed by its hangtime: the hangtime's
   own update restarts the classification only to restore the override's clear verdict, which names no next call, so
   the teardown releases. */
static int
case_clear_override_call_keeps_its_record(void) {
    int fail = 0;
    begin();
    p25_patch_update(g_state, 1900, 1, 1);
    p25_patch_add_wgid(g_state, 1900, 1901);
    p25_patch_set_kas(g_state, 1900, 0, 0x84, 1);
    p25_sm_event_t grant = p25_sm_ev_group_grant(CH_SLOT0, VC_FREQ_HZ, 1900, 123, 0x40);
    grant.identity_checked = P25_SM_IDENTITY_CHECKED_ALL;
    deliver(&grant);
    send_ptt_call(0, 1900, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    fail |= expect("the regroup call is followed under its override",
                   sm()->slots[0].voice_active && sm()->slots[0].enc_override_clear == 1);
    hangtime(1900, 0, 100U, UPDATES_SLOT0);
    fail |= expect("the hangtime's own updates keep the record", record(0) == 0);
    end_pair(0, 1900, 1500U);
    return fail | expect("the teardown releases", released());
}

/* Through the real FACCH handlers: a MAC_HANGTIME whose message is the call's own implicit grant update, then the
   site's two MAC_END_PTT. The first prints as an END that ends nothing and leaves the ended call as it was; the second
   releases the channel. */
static int
case_through_the_facch_handlers(void) {
    int fail = 0;
    begin();
    g_state->currentslot = 0;
    follow_call(0, 1000, 123);
    dsd_call_snapshot call;
    const uint64_t epoch = dsd_call_state_get(g_state, 0U, &call) > 0 ? call.epoch : 0U;
    fail |= expect("the followed call opened", epoch != 0U && call.phase == DSD_CALL_PHASE_ACTIVE);
    int payload[180];
    const uint32_t seq_before = sm()->slots[0].grant_seq;
    at_ms(100U);
    hangtime_pdu(payload, 1000);
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    const uint8_t end_reason = dsd_call_state_get(g_state, 0U, &call) > 0 ? call.end_reason : 0U;
    fail |= expect("the hangtime closed the call and its update was accepted",
                   !sm()->slots[0].voice_active && sm()->slots[0].grant_seq != seq_before && record(0) == 0
                       && ended_call_is(epoch, end_reason));

    char out[8192];
    end_pdu(payload, 1000);
    at_ms(1500U);
    fail |= expect("the first END prints as ending nothing",
                   facch_pdu_prints(payload, out, sizeof(out)) && strstr(out, "(stale/repeated)") != NULL);
    fail |= expect("the first END leaves the ended call as it was",
                   tuned() && record(0) == 1 && ended_call_is(epoch, end_reason));
    at_ms(1560U);
    fail |=
        expect("the second END releases the channel",
               facch_pdu_prints(payload, out, sizeof(out)) && strstr(out, "(channel release)") != NULL && released());
    return fail;
}

/* The channel_release line names the slot whose FACCH END pair released the carrier, its talkgroup and its talker,
   though the decoder's active-slot hint names the other slot and the return clears it (as the engine's does): after
   main's END-first pair, and after the teardown that followed a hangtime. */
static int
case_release_log_names_the_slot_that_left(int after_hangtime) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    follow_call(1, 2000, 456);
    if (after_hangtime) {
        hangtime(0, 2000, 100U, UPDATES_SLOT1);
    }
    g_state->p25_p2_active_slot = 0;
    if (after_hangtime) {
        // As a patch re-resolution does on a repeat in the hangtime: the policy target moves to another member.
        sm()->slots[1].target_id = 2001;
    }
    end_pair(1, 2000, after_hangtime ? 1500U : 300U);
    fail |= expect("slot 1's pair released the carrier", released());
    fail |= expect("the release names slot 1, its talkgroup and its talker", logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

/* ---- A slot the machine gives up while the carrier stays ---- */

/* The phase of the slot's call in the call store, or -1 when the slot holds none; the call in @p out when given. */
static int
call_phase(int slot, dsd_call_snapshot* out) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(g_state, (uint8_t)slot, &call) <= 0) {
        return -1;
    }
    if (out != NULL) {
        *out = call;
    }
    return (int)call.phase;
}

/* A live DMR call on @p slot in the call store: another protocol's call, which no P25 cleanup may end. */
static void
store_dmr_call(int slot, int tg, int src) {
    const dsd_call_observation live = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = (uint8_t)slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = (uint64_t)tg,
        .policy_target_id = (uint64_t)tg,
        .ota_source_id = (uint64_t)src,
        .observed_m = dsd_decode_now_mono_s(),
    };
    (void)dsd_call_state_observe(g_state, &live, DSD_CALL_BOUNDARY_BEGIN);
}

/* Whether slot 1 holds the live DMR call store_dmr_call() put there. */
static int
slot1_keeps_the_dmr_call(void) {
    dsd_call_snapshot call;
    return call_phase(1, &call) == (int)DSD_CALL_PHASE_ACTIVE && call.protocol == DSD_SYNC_DMR_BS_VOICE_POS;
}

/* Slot 0 follows TG 1000. Slot 1 is granted TG 2000 at 50 ms and starts with encrypted service options, and its crypto
   classification begins at 100 ms; slot 0 talks on past that classification's budget (the grant timeout), so the
   machine gives up slot 1 and keeps the carrier. With @p dmr_on_slot1, a DMR call takes slot 1 in the call store at
   150 ms. Returns the decode clock's reading at 0 ms. */
static double
slot1_classification_lapses(int dmr_on_slot1) {
    begin();
    const double t0 = dsd_decode_now_mono_s();
    follow_call(0, 1000, 123);
    at_ms(50U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0);
    send_active_call(1, 2000, 0, 456, 1, 0x40);
    at_ms(100U);
    g_state->dmr_soR = 0x40;
    p25_sm_emit_crypto_pending(g_opts, g_state, 1);
    if (dmr_on_slot1) {
        at_ms(150U);
        store_dmr_call(1, 3000, 789);
    }
    voice_activity(0, 200U, 3400U);
    return t0;
}

static int
case_lapsed_classification_ends_its_call(void) {
    int fail = 0;
    const double t0 = slot1_classification_lapses(0);
    dsd_call_snapshot call;
    const int phase = call_phase(1, &call);
    fail |= expect("the lapsed classification gives up slot 1 and keeps the carrier",
                   tuned() && assigned(0) && !assigned(1));
    // Ended when the machine gave the slot up (the classification's budget ran out at about 3.1 s), not at the carrier's
    // release: the call view and the history row show the slot's call over from then on.
    fail |= expect("slot 1's call ends when its assignment is given up",
                   phase == (int)DSD_CALL_PHASE_ENDED && call.ended_m >= t0 + 3.0 && call.ended_m <= t0 + 3.3);
    return fail;
}

static int
case_lapsed_classification_then_the_teardown(void) {
    int fail = 0;
    (void)slot1_classification_lapses(0);
    hangtime(1000, 0, 3500U, UPDATES_SLOT0);
    end_pair(0, 1000, 4500U);
    fail |= expect("slot 0's teardown releases once slot 1 was given up", released());
    return fail;
}

static int
case_receive_rejection_ends_its_call(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    fail |= expect("both slots followed", call_phase(1, NULL) == (int)DSD_CALL_PHASE_ACTIVE && assigned(1));
    // The receive filter now refuses TDMA slot 2 (slot 1): the next tick gives that slot up, and slot 0 keeps the carrier.
    g_opts->receive.filters[DSD_RECEIVE_SLOT].enabled = 1;
    g_opts->receive.filters[DSD_RECEIVE_SLOT].block.bits[0] = UINT64_C(1) << 2;
    at_ms(100U);
    tick();
    fail |= expect("the refused slot is given up and the carrier stays", tuned() && assigned(0) && !assigned(1));
    fail |= expect("the refused slot's call ends", call_phase(1, NULL) == (int)DSD_CALL_PHASE_ENDED);
    g_opts->receive.filters[DSD_RECEIVE_SLOT].enabled = 0;
    return fail;
}

/* With a short hangtime (-t 0.3): an END at 200 ms; a whole later transmission inside that END's second (its MAC_PTT at
   300 ms, closed by MAC_HANGTIME at 600 ms); then the next transmission's voice from 800 ms, identity-less (its MAC_PTT
   lost). The old END's tail must not swallow that voice, or the hang countdown releases the carrier while it is on the
   air. With @p follow_encrypted the voice is followed at once; under encryption lockout (the fixture's default) its
   start waits for the crypto classification, which holds the carrier meanwhile. */
static int
case_voice_after_a_whole_transmission_in_the_tail(int follow_encrypted) {
    int fail = 0;
    begin_with_hangtime(0.3f);
    g_opts->trunk_tune_enc_calls = follow_encrypted;
    follow_call(0, 1000, 123);
    at_ms(200U);
    facch_end(0, 1000, 123);
    at_ms(300U);
    send_ptt_call(0, 1000, 0, 123, 1, 0);
    fail |= expect("the later transmission inside the tail starts", sm()->slots[0].voice_active != 0);
    at_ms(600U);
    send_hangtime(0);
    for (uint64_t ms = 800U; ms <= 1400U; ms += 60U) {
        at_ms(ms);
        const p25_sm_event_t voice = p25_sm_ev_active(0);
        deliver(&voice);
        tick();
    }
    fail |= expect("the carrier stays while the next transmission's voice is on the air",
                   tuned() && (!follow_encrypted || sm()->slots[0].voice_active != 0));
    return fail;
}

/* Through the real FACCH handlers: after a whole later transmission inside an END's second (as above, with the default
   hangtime), a MAC_ACTIVE carrying a voice user naming the same talker opens the next transmission's call: the VPDU's own
   repeat check follows the END's tail as the state machine's does. */
static int
case_voice_user_after_a_whole_transmission_in_the_tail(void) {
    int fail = 0;
    begin();
    g_state->currentslot = 0;
    follow_call(0, 1000, 123);
    at_ms(200U);
    facch_end(0, 1000, 123);
    at_ms(300U);
    send_ptt_call(0, 1000, 0, 123, 1, 0);
    at_ms(600U);
    send_hangtime(0);
    dsd_call_snapshot call;
    const uint64_t closed_epoch = call_phase(0, &call) == (int)DSD_CALL_PHASE_ENDED ? call.epoch : 0U;
    fail |= expect("the later transmission closed", closed_epoch != 0U);
    int payload[180];
    active_voice_user_pdu(payload, 1000, 123, 0);
    at_ms(800U);
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    fail |= expect("the voice user opens the next transmission's call",
                   call_phase(0, &call) == (int)DSD_CALL_PHASE_ACTIVE && call.epoch != closed_epoch);
    return fail;
}

/* ---- A slot whose crypto classification is in flight holds the carrier ---- */

/* Slot @p slot's crypto classification begins now from a voice burst with encrypted service options, without a voice
   start the machine sees (under encryption lockout the burst's ACTIVE waits for the classification, as when its
   MAC_PTT was lost). */
static void
classification_begins(int slot) {
    if (slot) {
        g_state->dmr_soR = 0x40;
    } else {
        g_state->dmr_so = 0x40;
    }
    p25_sm_emit_crypto_pending(g_opts, g_state, slot);
}

/* Whether slot @p slot is being classified: assigned, encrypted pending, an attempt stamped. */
static int
classifying(int slot) {
    return assigned(slot) && g_state->p25_crypto_state[slot] == DSD_P25_CRYPTO_ENCRYPTED_PENDING
           && sm()->slots[slot].crypto_attempt_m > 0.0;
}

/* An own-system MAC Release (forced, call preemption, the site's color code) for @p slot in a checked FACCH MAC_ACTIVE,
   straight through the VPDU. */
static void
mac_release_through_the_vpdu(int slot) {
    unsigned long long int mac[24] = {0};
    const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, 0x02, 0xB4};
    for (size_t i = 0; i < sizeof release; i++) {
        mac[i + 1U] = release[i];
    }
    const int saved = g_state->currentslot;
    g_state->currentslot = slot;
    process_MAC_VPDU_crc(g_opts, g_state, 0, P25_MAC_PDU_ACTIVE, mac, 1);
    g_state->currentslot = saved;
}

/* Main's END-first pair of slot 0 waits while slot 1's next transmission is classified (encryption lockout, slot 1's
   MAC_PTT lost after its hangtime). Once the classification resolves blocked, slot 1 is locked out; slot 0's hangtime
   keeps the carrier as main's lockout rule does, and its hang countdown then releases it: the hold ends with the
   classification. */
static int
case_end_first_waits_for_a_classifying_companion(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_hangtime(1);
    at_ms(900U);
    classification_begins(1);
    fail |= expect("slot 1 is classifying", classifying(1));
    end_pair(0, 1000, 1000U);
    fail |= expect("slot 0's END-first pair waits for the classification", tuned() && assigned(1));
    at_ms(1100U);
    (void)p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 1, 0x84, 0x026C, UINT64_C(0x1122334455667788),
                             2000);
    fail |= expect("slot 1 is locked out and slot 0's hangtime keeps the carrier", tuned() && !assigned(1));
    for (uint64_t ms = 1200U; ms <= 3200U; ms += 100U) {
        at_ms(ms);
        tick();
    }
    fail |= expect("slot 0's hang countdown releases the carrier", released());
    return fail;
}

/* The END's own slot: after slot 0's first END a new transmission on slot 0 is classified (its MAC_PTT lost under
   lockout); the old call's next END inside the pair's second must not release that transmission's carrier. */
static int
case_end_first_waits_for_its_own_slots_classification(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    at_ms(1000U);
    facch_end(0, 1000, NET_ADDRESS);
    at_ms(1020U);
    classification_begins(0);
    fail |= expect("slot 0's next transmission is classifying", classifying(0));
    at_ms(1060U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the old call's second END keeps the classifying transmission's carrier", tuned() && assigned(0));
    return fail;
}

/* Follow mode: slot 1's classification began with its voice start, and a MAC_IDLE carrying slot 1's own grant update
   closed that transmission (the grant kept). The classification of a transmission closed since holds nothing, so slot
   0's END-first pair releases as on main. */
static int
case_end_first_after_a_closed_classification(void) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_enc_calls = 1;
    follow_call(0, 1000, 123);
    at_ms(50U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0x40);
    send_ptt_call(1, 2000, 0, 456, 1, 0x40);
    fail |= expect("slot 1's encrypted call is being classified", classifying(1));
    at_ms(300U);
    const uint32_t seq = p25_sm_slot_grant_seq(1);
    update_svc(1, 2000, 0x40);
    p25_sm_emit_idle_at(g_opts, g_state, 1, dsd_decode_now_mono_s(), seq);
    fail |= expect("the IDLE closed slot 1 and kept its grant", assigned(1) && !sm()->slots[1].voice_active);
    end_pair(0, 1000, 1000U);
    fail |= expect("slot 0's END-first pair releases", released());
    return fail;
}

/* The teardown's companion check reads the same rule: slot 1's classification began with its voice start and a MAC_IDLE
   carrying its own update closed that transmission (follow mode). Past slot 1's hangtime gap but inside the old
   classification's budget, slot 0's teardown releases the carrier instead of giving up only its slot. */
static int
case_teardown_after_a_closed_classification(void) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_enc_calls = 1;
    follow_call(0, 1000, 123);
    at_ms(50U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0x40);
    send_ptt_call(1, 2000, 0, 456, 1, 0x40);
    at_ms(300U);
    const uint32_t seq = p25_sm_slot_grant_seq(1);
    update_svc(1, 2000, 0x40);
    p25_sm_emit_idle_at(g_opts, g_state, 1, dsd_decode_now_mono_s(), seq);
    voice_activity(0, 400U, 2400U);
    hangtime(1000, 0, 2450U, UPDATES_SLOT0);
    fail |= expect("slot 1's old classification is still in its budget", classifying(1));
    end_pair(0, 1000, 2600U);
    fail |= expect("slot 0's teardown releases the carrier", released());
    return fail;
}

/* Under lockout: after slot 0's first END, a voice user repeating the ended call with encrypted service options (through
   the real FACCH handler) starts no classification, so the second END releases. */
static int
case_end_first_after_a_repeat_naming_encryption(void) {
    int fail = 0;
    begin();
    g_state->currentslot = 0;
    follow_call(0, 1000, 123);
    at_ms(1000U);
    facch_end(0, 1000, NET_ADDRESS);
    int payload[180];
    active_voice_user_pdu(payload, 1000, 123, 0x40);
    at_ms(1030U);
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    at_ms(1060U);
    facch_end(0, 1000, NET_ADDRESS);
    fail |= expect("the repeat of the ended call holds nothing: the pair releases", released());
    return fail;
}

/* An own-system MAC Release on slot 0, past its grace, while slot 1 is classified under lockout with its MAC and voice
   history aged out: slot 1 still holds the carrier. */
static int
case_mac_release_keeps_a_classifying_companion(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_hangtime(1);
    at_ms(900U);
    classification_begins(1);
    at_ms(2000U);
    mac_release_through_the_vpdu(0);
    fail |= expect("the MAC Release leaves the classifying companion's carrier", tuned() && assigned(1));
    return fail;
}

/* Slot 0's classification runs out while slot 1's, begun after its hangtime, is still in budget (its ACTIVE held under
   lockout): the expiry gives up slot 0 and keeps the carrier for slot 1. */
static int
case_expiry_keeps_a_classifying_companion(void) {
    int fail = 0;
    begin();
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_hangtime(1);
    at_ms(200U);
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, 0);
    send_active_call(0, 1000, 0, 123, 1, 0x40);
    classification_begins(0);
    fail |= expect("slot 0 is classifying", classifying(0));
    for (uint64_t ms = 300U; ms <= 3400U; ms += 100U) {
        at_ms(ms);
        if (ms == 2500U) {
            classification_begins(1);
        }
        tick();
    }
    fail |= expect("slot 0's classification ran out", !assigned(0));
    fail |= expect("the carrier stays for slot 1's classification", tuned() && classifying(1));
    return fail;
}

/* A stop and the classification after it can share one clock reading (I/Q replay decodes bursts in batches). Slot 1's
   MAC_HANGTIME closes its transmission and the next one's classification begins at the same reading
   (@p classification_after 1): the classification holds the carrier, so slot 0's END-first pair leaves it. In the
   other order (0) the classification belonged to the transmission the stop closed, and holds nothing: the pair
   releases. */
static int
case_classification_and_stop_at_one_reading(int classification_after) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    if (classification_after) {
        send_hangtime(1);
        classification_begins(1);
    } else {
        classification_begins(1);
        send_hangtime(1);
    }
    fail |=
        expect(classification_after ? "slot 1 classifying, its transmission closed" : "slot 1's transmission closed",
               !sm()->slots[1].voice_active && (!classification_after || classifying(1)));
    end_pair(0, 1000, 200U);
    fail |= expect(classification_after ? "a classification begun at its stop's reading keeps the carrier"
                                        : "a classification begun before its stop at one reading holds nothing",
                   classification_after ? tuned() && assigned(1) : released());
    return fail;
}

/* A grant that never carried voice, whose wait its own MAC Release ended, holds nothing: slot 1 is granted with no
   voice and released while slot 0 talks; slot 0's MAC Release past the voice channel's grace then releases the
   carrier, as on the stacked base. */
static int
case_mac_release_after_the_companions_released_grant(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0);
    at_ms(1000U);
    mac_release_through_the_vpdu(1);
    fail |= expect("slot 1's MAC Release ended its wait; slot 0 keeps the carrier",
                   tuned() && assigned(1) && sm()->slots[1].acquire_ended == 1);
    at_ms(2000U);
    mac_release_through_the_vpdu(0);
    fail |= expect("slot 0's MAC Release then releases the carrier", released());
    return fail;
}

enum { NEXT_BY_GRANT = 0, NEXT_BY_ACTIVE = 1 };

/* A stop and a classification its slot's grant path begins can share one clock reading too: under encryption lockout,
   slot 1's MAC_HANGTIME closes its transmission, and at the same reading the next transmission's classification
   begins, by the grant of another call there naming unknown service options (@p how NEXT_BY_GRANT) or by an
   identity-less MAC_ACTIVE naming them (NEXT_BY_ACTIVE, its voice start held for the classification). The classification holds the
   carrier: the trunk machine says so for the slot (as the frame's DUID fallback and a MAC Release ask), and slot 0's
   END-first pair leaves it. */
static int
case_grant_classification_after_a_stop(int how) {
    int fail = 0;
    const char* by = how == NEXT_BY_GRANT ? "grant" : "ACTIVE";
    char tag[128];
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_hangtime(1);
    if (how == NEXT_BY_GRANT) {
        send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2001, 789, P25_SM_SVC_UNKNOWN);
    } else {
        send_active_call(1, 2000, 0, 0, 1, P25_SM_SVC_UNKNOWN);
    }
    DSD_SNPRINTF(tag, sizeof tag, "%s: slot 1's classification begins at its stop's reading, no voice started", by);
    fail |= expect(tag, classifying(1) && !sm()->slots[1].voice_active);
    DSD_SNPRINTF(tag, sizeof tag, "%s: the trunk machine says that classification holds the carrier", by);
    fail |= expect(tag, p25_sm_slot_classification_holds_carrier(g_state, 1) == 1);
    end_pair(0, 1000, 200U);
    DSD_SNPRINTF(tag, sizeof tag, "%s: that classification keeps the carrier", by);
    fail |= expect(tag, tuned() && assigned(1));
    return fail;
}

/* Follow mode: slot 1's classification began with its voice start, and a MAC_IDLE carrying its own grant update closed
   that transmission (the grant kept, its crypto still pending). The next transmission's encrypted voice, with no MAC_PTT
   heard, begins a classification of its own: it holds the carrier, so slot 0's END-first pair leaves it. */
static int
case_classification_after_a_closed_one(void) {
    int fail = 0;
    begin();
    g_opts->trunk_tune_enc_calls = 1;
    follow_call(0, 1000, 123);
    at_ms(50U);
    send_group_grant(CH_SLOT1, VC_FREQ_HZ, 2000, 456, 0x40);
    send_ptt_call(1, 2000, 0, 456, 1, 0x40);
    fail |= expect("slot 1 is being classified", classifying(1));
    const double first_attempt_m = sm()->slots[1].crypto_attempt_m;
    at_ms(300U);
    const uint32_t seq = p25_sm_slot_grant_seq(1);
    update_svc(1, 2000, 0x40);
    p25_sm_emit_idle_at(g_opts, g_state, 1, dsd_decode_now_mono_s(), seq);
    fail |= expect("the IDLE closed slot 1 and kept its grant, its crypto pending",
                   assigned(1) && !sm()->slots[1].voice_active && classifying(1));
    at_ms(900U);
    classification_begins(1);
    fail |= expect("the next transmission's classification begins anew",
                   classifying(1) && sm()->slots[1].crypto_attempt_m > first_attempt_m);
    end_pair(0, 1000, 1000U);
    fail |= expect("that classification keeps the carrier", tuned() && assigned(1));
    return fail;
}

/* A lockout resolving on slot 0 (its call granted with unknown service options, so classified meanwhile) while slot 1,
   after its hangtime, is being classified: slot 1 holds the carrier. */
static int
case_resolved_lockout_keeps_a_classifying_companion(void) {
    int fail = 0;
    begin();
    follow_call(1, 2000, 456);
    at_ms(50U);
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, P25_SM_SVC_UNKNOWN);
    send_ptt_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    at_ms(100U);
    send_hangtime(1);
    for (uint64_t ms = 200U; ms <= 2400U; ms += 100U) {
        at_ms(ms);
        tick();
    }
    fail |= expect("slot 0 is being classified and slot 1 kept", classifying(0) && assigned(1));
    at_ms(2450U);
    classification_begins(1);
    at_ms(2500U);
    (void)p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 0, 0x84, 0x026C, UINT64_C(0x1122334455667788),
                             1000);
    fail |= expect("slot 0 is locked out", !assigned(0));
    fail |= expect("the carrier stays for slot 1's classification", tuned() && classifying(1));
    return fail;
}

/* ---- A MAC Release inside a MAC_ACTIVE leaves its slot closed ---- */

enum { BY_FACCH = 0, BY_SACCH = 1 };

/* A MAC_ACTIVE carrying a MAC Release for slot 0's call, its return to the control channel failing (so nothing moved
   the receiver): the PDU's own ACTIVE must not reopen the slot the Release closed. */
static int
case_mac_release_in_an_active_starts_nothing(int transport) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    g_return_fail = 1;
    uint8_t mac[21];
    active_release_mac(mac, 0, 0, 0);
    at_ms(1000U);
    if (transport == BY_SACCH) {
        sacch_pdu(mac, 0);
    } else {
        int payload[180];
        facch_payload(payload, mac);
        g_state->currentslot = 0;
        process_FACCH_MAC_PDU(g_opts, g_state, payload);
    }
    fail |= expect("the failed return keeps the carrier for the retry", tuned() && g_state->p25_sm_force_release != 0);
    fail |= expect("the MAC_ACTIVE carrying the Release does not reopen slot 0",
                   !sm()->slots[0].voice_active && call_phase(0, NULL) == (int)DSD_CALL_PHASE_ENDED);
    if (transport == BY_SACCH) {
        // The checked MAC_ACTIVE was on the air: its slot's MAC stamps, which the frame's watchdogs read, stay as before.
        fail |= expect("the SACCH MAC_ACTIVE carrying the Release still stamps slot 0's MAC activity",
                       g_state->p25_p2_last_mac_active_m[0] > 0.0 && g_state->p25_p2_last_mac_active[0] != 0);
    }
    return fail;
}

/* Under encryption lockout the receiver tuned for slot 0's call, granted with unknown service options, whose voice start
   waits for its crypto classification. A MAC_ACTIVE carrying a MAC Release ends that call inside the tune grace, so the
   Release cannot release the carrier yet, and its crypto reset ends the classification: the hangtime countdown starts
   from the Release, and the carrier is released when it runs out. */
static int
case_mac_release_in_the_tune_grace_keeps_a_deadline(void) {
    int fail = 0;
    begin();
    send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, P25_SM_SVC_UNKNOWN);
    g_state->p25_last_vc_tune_time_m = dsd_decode_now_mono_s();
    send_active_call(0, 1000, 0, 123, 1, P25_SM_SVC_UNKNOWN);
    fail |= expect("slot 0's start waits for its classification",
                   tuned() && classifying(0) && !sm()->slots[0].voice_active);
    at_ms(200U);
    mac_release_through_the_vpdu(0);
    fail |= expect("the Release inside the tune grace keeps the carrier for now", tuned());
    for (uint64_t ms = 300U; ms <= 2000U; ms += 100U) {
        at_ms(ms);
        tick();
    }
    fail |= expect("the carrier stays inside the hangtime", tuned());
    for (uint64_t ms = 2100U; ms <= 10000U; ms += 100U) {
        at_ms(ms);
        tick();
    }
    fail |= expect("the carrier is released once the hangtime runs out", released());
    return fail;
}

/* The same Release followed, in the same SACCH MAC_ACTIVE, by a voice user naming the call it ended. */
static int
case_mac_release_then_a_voice_user_in_one_active(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    g_return_fail = 1;
    uint8_t mac[21];
    active_release_mac(mac, 1, 1000, 123);
    at_ms(1000U);
    sacch_pdu(mac, 0);
    fail |= expect("the voice user after the Release does not reopen the call",
                   !sm()->slots[0].voice_active && call_phase(0, NULL) == (int)DSD_CALL_PHASE_ENDED);
    return fail;
}

/* The mark belongs to the PDU that carried the Release: a later SACCH MAC_ACTIVE naming a new talker on slot 0 opens its
   call as usual. */
static int
case_later_pdu_after_a_mac_release(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    g_return_fail = 5;
    uint8_t mac[21];
    active_release_mac(mac, 0, 0, 0);
    at_ms(1000U);
    sacch_pdu(mac, 0);
    fail |= expect("the Release closed slot 0", call_phase(0, NULL) == (int)DSD_CALL_PHASE_ENDED);
    uint8_t next[21] = {0};
    next[0] = 0x80; // MAC_ACTIVE
    next[1] = 0x01; // Group Voice Channel User
    next[3] = (uint8_t)(1000 >> 8);
    next[4] = (uint8_t)(1000 & 0xFF);
    next[5] = 0x00; // source 789 (0x000315)
    next[6] = 0x03;
    next[7] = 0x15;
    at_ms(1500U);
    sacch_pdu(next, 0);
    dsd_call_snapshot call;
    fail |= expect("a later PDU's voice user opens the new talker's call",
                   call_phase(0, &call) == (int)DSD_CALL_PHASE_ACTIVE && call.ota_source_id == 789U);
    return fail;
}

/* A MAC Release for slot 0 while slot 1's audio holds the carrier, so no return is attempted: slot 0 stays closed. */
static int
case_mac_release_with_companion_audio(void) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    g_state->p25_p2_audio_allowed[1] = 1;
    uint8_t mac[21];
    active_release_mac(mac, 0, 0, 0);
    int payload[180];
    facch_payload(payload, mac);
    at_ms(1000U);
    g_state->currentslot = 0;
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    fail |= expect("the carrier stays for slot 1", tuned() && assigned(1));
    fail |=
        expect("slot 0 stays closed", !sm()->slots[0].voice_active && call_phase(0, NULL) == (int)DSD_CALL_PHASE_ENDED);
    return fail;
}

/* ---- A MAC_SIGNAL voice user opens no call ---- */

/* The voice users a MAC_SIGNAL can carry, one per reader: Group Voice Channel User, Unit to Unit Voice Channel User,
   and the Motorola (MFID $90) group regroup voice user in its abbreviated (0x80) and extended (0xA0) forms. */
enum { SIGNAL_GROUP = 0, SIGNAL_UNIT_TO_UNIT = 1, SIGNAL_REGROUP = 2, SIGNAL_REGROUP_EXT = 3, SIGNAL_FORMS = 4 };

static void
put_be(uint8_t* at, int octets, int value) {
    for (int i = 0; i < octets; i++) {
        at[i] = (uint8_t)((unsigned)value >> (8 * (octets - 1 - i)));
    }
}

/* A checked SACCH MAC_SIGNAL for voice slot @p slot whose message is a voice user of @p form for @p target (a
   talkgroup; a radio in the unit-to-unit form; a supergroup in the regroup forms) from @p src, with service options
   @p svc. */
static void
signal_voice_user(int slot, int form, int target, int src, int svc) {
    uint8_t mac[21] = {0};
    mac[0] = 0x00; // MAC_SIGNAL
    switch (form) {
        case SIGNAL_UNIT_TO_UNIT:
            mac[1] = 0x02;
            mac[2] = (uint8_t)svc;
            put_be(&mac[3], 3, target);
            put_be(&mac[6], 3, src);
            break;
        case SIGNAL_REGROUP:
            mac[1] = 0x80;
            mac[2] = 0x90;
            mac[3] = (uint8_t)svc;
            put_be(&mac[4], 2, target);
            put_be(&mac[6], 3, src);
            break;
        case SIGNAL_REGROUP_EXT:
            mac[1] = 0xA0;
            mac[2] = 0x90;
            mac[3] = 16; // the length, its Source SUID (octets 10-16, left zero) included
            mac[4] = (uint8_t)svc;
            put_be(&mac[5], 2, target);
            put_be(&mac[7], 3, src);
            break;
        default:
            mac[1] = 0x01;
            mac[2] = (uint8_t)svc;
            put_be(&mac[3], 2, target);
            put_be(&mac[5], 3, src);
            break;
    }
    sacch_pdu(mac, slot);
}

/* Slot 1's call closed by MAC_IDLE (its assignment kept), then a SACCH MAC_SIGNAL voice user for slot 1's talkgroup,
   naming the closed call's own talker (@p same_talker) or another: the call store opens no call the machine never saw
   start, so slot 0's release decisions read the same slot 1 the machine does. With @p teardown, slot 0 is in its
   hangtime and the site tears it down; otherwise slot 0 is live and its END pair comes first (main's END-first release,
   which reads the machine alone). */
static int
case_signal_voice_user_after_the_companion_closed(int teardown, int same_talker) {
    int fail = 0;
    begin_with_hangtime(1.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    send_idle(1);
    if (teardown) {
        hangtime(1000, 0, 1200U, UPDATES_SLOT0);
    }
    at_ms(1530U);
    signal_voice_user(1, SIGNAL_GROUP, 2000, same_talker ? 456 : 789, 0);
    fail |= expect("slot 1 has no live call in the call store", call_phase(1, NULL) != (int)DSD_CALL_PHASE_ACTIVE);
    end_pair(0, 1000, 1600U);
    fail |= expect(teardown ? "slot 0's teardown releases the carrier" : "slot 0's END-first pair releases the carrier",
                   released());
    return fail;
}

/* Under encryption lockout, with no call open on slot 0 (its call closed by MAC_IDLE): a MAC_SIGNAL voice user of
   @p form with encrypted service options starts no crypto classification, in each reader. */
static int
case_signal_voice_user_starts_no_classification(int form) {
    static const char* const names[SIGNAL_FORMS] = {
        "a MAC_SIGNAL group voice user starts no classification",
        "a MAC_SIGNAL unit-to-unit voice user starts no classification",
        "a MAC_SIGNAL regroup voice user starts no classification",
        "a MAC_SIGNAL extended regroup voice user starts no classification",
    };
    if (form < 0 || form >= SIGNAL_FORMS) {
        return expect("a voice user form the case knows", 0);
    }
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    at_ms(100U);
    send_idle(0);
    fail |= expect("slot 0's call closed", call_phase(0, NULL) == (int)DSD_CALL_PHASE_ENDED && assigned(0));
    at_ms(200U);
    signal_voice_user(0, form, form == SIGNAL_UNIT_TO_UNIT ? 700 : 1000, 456, 0x40);
    fail |= expect(names[form], !classifying(0) && sm()->slots[0].crypto_attempt_m <= 0.0);
    return fail;
}

/* ---- Another system's END and MAC Release (TIA-102.BBAD-A 4.10) ---- */

/* The site's color code is the seed's NAC (begin_with_timers()); another system on the channel names its own. */
#define OWN_CC   0x2B4
#define OTHER_CC 0x456

/* The carrier's color code proven, as a burst descrambled with the seed proves it. */
static void
verify_seed(void) {
    g_state->p2_cc_verified = 1U;
}

/* The octets of a MAC_END_PTT for talkgroup @p tg from @p src naming color code @p cc (BBAD-A Figure 14: octet 1's low
   nibble and octet 2). */
static void
end_mac(uint8_t mac[21], int tg, int src, int cc) {
    DSD_MEMSET(mac, 0, 21U);
    mac[0] = 0x40; // MAC_END_PTT
    mac[1] = (uint8_t)((cc >> 8) & 0x0F);
    mac[2] = (uint8_t)(cc & 0xFF);
    put_be(&mac[13], 3, src);
    put_be(&mac[16], 2, tg);
}

/* The octets of a clear MAC_PTT for talkgroup @p tg from @p src. */
static void
ptt_mac(uint8_t mac[21], int tg, int src) {
    DSD_MEMSET(mac, 0, 21U);
    mac[0] = 0x20;  // MAC_PTT
    mac[10] = 0x80; // ALGID: clear
    put_be(&mac[13], 3, src);
    put_be(&mac[16], 2, tg);
}

enum { VIA_FACCH = 0, VIA_SACCH = 1 };

/* A MAC PDU's octets @p mac (a FACCH carries the first 18) for voice slot @p slot through the real handler of @p via,
   its burst scrambled or not (@p scrambled), as the frame marks the PDU it dispatches. */
static void
mac_pdu_via(int via, const uint8_t mac[21], int slot, int scrambled) {
    g_state->p2_mac_scrambled = (uint8_t)(scrambled != 0);
    if (via == VIA_SACCH) {
        sacch_pdu(mac, slot);
    } else {
        int payload[180];
        facch_payload(payload, mac);
        const int saved = g_state->currentslot;
        g_state->currentslot = slot;
        process_FACCH_MAC_PDU(g_opts, g_state, payload);
        g_state->currentslot = saved;
    }
    g_state->p2_mac_scrambled = 0U;
}

static void
end_via(int via, int slot, int tg, int src, int cc, int scrambled) {
    uint8_t mac[21];
    end_mac(mac, tg, src, cc);
    mac_pdu_via(via, mac, slot, scrambled);
}

/* Whether slot @p slot's followed call is live: its voice in the machine and its call in the call store. */
static int
call_live(int slot) {
    return sm()->slots[slot].voice_active && call_phase(slot, NULL) == (int)DSD_CALL_PHASE_ACTIVE;
}

/* Another system's teardown pair (unscrambled FACCH ENDs naming its own color code) after slot 0's hangtime, with the
   carrier's color code proven: neither END is counted, and the carrier stays. */
static int
case_other_system_pair_after_hangtime(void) {
    int fail = 0;
    slot0_call_in_hangtime(1);
    verify_seed();
    at_ms(1500U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect("another system's END is not counted", tuned() && record(0) == 0);
    at_ms(1560U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect("another system's pair keeps the carrier", tuned() && assigned(0) && record(0) == 0);
    return fail;
}

/* Another system's ENDs for slot 0's live call through FACCH or SACCH (@p via), with the carrier's color code proven:
   the call stays live, and the second END releases nothing (main's END-first pair on FACCH). */
static int
case_other_system_ends_on_a_live_call(int via) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    verify_seed();
    at_ms(100U);
    end_via(via, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect(via == VIA_SACCH ? "another system's SACCH END leaves the call live"
                                    : "another system's FACCH END leaves the call live",
                   tuned() && call_live(0));
    at_ms(160U);
    end_via(via, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect(via == VIA_SACCH ? "another system's second SACCH END keeps the call and the carrier"
                                    : "another system's second FACCH END keeps the call and the carrier",
                   tuned() && call_live(0));
    return fail;
}

/* The octets of a SACCH MAC_ACTIVE carrying a MAC Release (forced, call preemption) naming color code @p cc, alone or
   (@p after_voice_user) after a Group Voice Channel User for talkgroup @p tg and talker @p src. */
static void
active_release_cc_mac(uint8_t mac[21], int cc, int after_voice_user, int tg, int src) {
    DSD_MEMSET(mac, 0, 21U);
    mac[0] = 0x80; // MAC_ACTIVE
    size_t at = 1U;
    if (after_voice_user) {
        mac[1] = 0x01; // Group Voice Channel User: service options, group, source
        put_be(&mac[3], 2, tg);
        put_be(&mac[5], 3, src);
        at = 8U;
    }
    const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, (uint8_t)((cc >> 8) & 0x0F), (uint8_t)(cc & 0xFF)};
    for (size_t i = 0; i < sizeof release; i++) {
        mac[at + i] = release[i];
    }
}

enum {
    RELEASE_OTHER_ALONE = 0,
    RELEASE_OTHER_AFTER_VOICE_USER = 1,
    RELEASE_OWN = 2,
    RELEASE_OTHER_SCRAMBLED = 3,
    RELEASE_OTHER_SEED_UNVERIFIED = 4,
    RELEASE_FORMS = 5
};

/* A SACCH MAC_ACTIVE carrying a MAC Release for slot 0's live call, past the voice channel's grace. Another system's
   (unscrambled, the carrier's color code proven), alone or after another message: the call stays live and so does the
   carrier. The controls release the carrier: the site's own color code, a scrambled burst, no proven reference. */
static int
case_mac_release_color_code(int form) {
    static const char* const names[RELEASE_FORMS] = {
        "another system's MAC Release keeps the call and the carrier",
        "another system's MAC Release after a voice user keeps the call and the carrier",
        "the site's own MAC Release releases the carrier",
        "a scrambled MAC Release releases the carrier",
        "with no proven reference a MAC Release releases the carrier",
    };
    if (form < 0 || form >= RELEASE_FORMS) {
        return expect("a MAC Release form the case knows", 0);
    }
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    if (form != RELEASE_OTHER_SEED_UNVERIFIED) {
        verify_seed();
    }
    uint8_t mac[21];
    active_release_cc_mac(mac, form == RELEASE_OWN ? OWN_CC : OTHER_CC, form == RELEASE_OTHER_AFTER_VOICE_USER, 1000,
                          123);
    at_ms(1000U);
    mac_pdu_via(VIA_SACCH, mac, 0, form == RELEASE_OTHER_SCRAMBLED);
    fail |= expect(names[form], form <= RELEASE_OTHER_AFTER_VOICE_USER ? tuned() && call_live(0) : released());
    return fail;
}

enum {
    CC_OWN = 0,
    CC_ZERO = 1,
    CC_SEED_UNVERIFIED = 2,
    CC_SEED_UNUSABLE = 3,
    CC_SCRAMBLED = 4,
    CC_PROVEN_NAC_SEED_VERIFIED = 5,
    CC_PROVEN_NAC_SEED_UNVERIFIED = 6,
    CC_CONDITIONS = 7
};

/* The teardown pair after slot 0's hangtime under each condition the color code check reads. It releases with the
   carrier's own color code, with color code 0 (none), with no proven reference (the seed unverified, or verified but
   unusable: 0x000) and in a scrambled burst. p2_proven_nac is no reference: naming the other system's code, it lets
   that system's pair through no more while the seed is verified, and refuses it no more while the seed is not. */
static int
case_color_code_check_controls(int condition) {
    static const char* const names[CC_CONDITIONS] = {
        "the site's own color code: the pair releases",
        "color code 0: the pair releases",
        "the seed unverified: the pair releases",
        "the seed verified but unusable: the pair releases",
        "scrambled ENDs: the pair releases",
        "p2_proven_nac naming the other system, the seed verified: the pair is refused",
        "p2_proven_nac naming the other system, the seed unverified: the pair releases",
    };
    if (condition < 0 || condition >= CC_CONDITIONS) {
        return expect("a condition the case knows", 0);
    }
    int fail = 0;
    slot0_call_in_hangtime(1);
    int cc = OTHER_CC;
    int scrambled = 0;
    if (condition != CC_SEED_UNVERIFIED && condition != CC_PROVEN_NAC_SEED_UNVERIFIED) {
        verify_seed();
    }
    if (condition == CC_OWN) {
        cc = OWN_CC;
    } else if (condition == CC_ZERO) {
        cc = 0;
    } else if (condition == CC_SEED_UNUSABLE) {
        g_state->p2_cc = 0x000;
    } else if (condition == CC_SCRAMBLED) {
        scrambled = 1;
    } else if (condition == CC_PROVEN_NAC_SEED_VERIFIED || condition == CC_PROVEN_NAC_SEED_UNVERIFIED) {
        g_state->p2_proven_nac = OTHER_CC;
    }
    at_ms(1500U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, cc, scrambled);
    at_ms(1560U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, cc, scrambled);
    fail |= expect(names[condition], condition == CC_PROVEN_NAC_SEED_VERIFIED ? tuned() && record(0) == 0 : released());
    return fail;
}

/* The END sequences a pair binds by: each END's color code (-1: no third END), the second END's talkgroup (0: the
   call's), when the second and third ENDs come after the first, and whether the carrier is released after the second
   and after the third END, on main's END-first pair and on the teardown pair. A late B END outside the first's second
   is refused by the END-first pair, which only an applied END starts, and counted as a first END by the teardown. */
static const struct {
    const char* name;
    int cc[3];
    int second_tg;
    uint64_t at_ms[2];
    int released_after_second[2];
    int released_after_third[2];
} k_bindings[] = {
    {"A-B-B releases on the B pair", {OWN_CC, OTHER_CC, OTHER_CC}, 0, {60U, 120U}, {0, 0}, {1, 1}},
    {"A-B-A holds", {OWN_CC, OTHER_CC, OWN_CC}, 0, {60U, 120U}, {0, 0}, {0, 0}},
    {"a late B pair releases from B's own time", {OWN_CC, OTHER_CC, OTHER_CC}, 0, {500U, 1200U}, {0, 0}, {1, 1}},
    {"an END naming no color code completes the pair", {OWN_CC, 0, -1}, 0, {60U, 0U}, {1, 1}, {1, 1}},
    {"an END naming a color code after one naming none starts the pair anew",
     {0, OWN_CC, OWN_CC},
     0,
     {60U, 120U},
     {0, 0},
     {1, 1}},
    {"another talkgroup's END starts no pair anew", {OWN_CC, OTHER_CC, OWN_CC}, 2000, {60U, 120U}, {0, 0}, {1, 1}},
    {"a B END after the first's second starts no END-first pair",
     {OWN_CC, OTHER_CC, OTHER_CC},
     0,
     {1500U, 1560U},
     {0, 0},
     {0, 1}},
};

/* With no proven reference nothing is refused, but a pair binds to one color code: main's END-first pair on slot 0's
   live call (@p teardown 0), or the teardown pair after its hangtime (1). An END naming another usable color code than
   the recorded END starts the pair anew from its own time instead of completing it (k_bindings[@p sequence]). */
static int
case_pair_binds_to_one_color_code(int teardown, size_t sequence) {
    if (teardown < 0 || teardown > 1 || sequence >= sizeof k_bindings / sizeof k_bindings[0]) {
        return expect("a binding sequence the case knows", 0);
    }
    int fail = 0;
    begin_with_hangtime(4.0f);
    follow_call(0, 1000, 123);
    uint64_t first = 100U;
    if (teardown) {
        hangtime(1000, 0, 100U, UPDATES_SLOT0);
        first = 1500U;
    }
    const int second_tg = k_bindings[sequence].second_tg > 0 ? k_bindings[sequence].second_tg : 1000;
    char what[192];
    at_ms(first);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, k_bindings[sequence].cc[0], 0);
    at_ms(first + k_bindings[sequence].at_ms[0]);
    end_via(VIA_FACCH, 0, second_tg, NET_ADDRESS, k_bindings[sequence].cc[1], 0);
    DSD_SNPRINTF(what, sizeof what, "%s (%s): after the second END", k_bindings[sequence].name,
                 teardown ? "teardown pair" : "END-first pair");
    fail |= expect(what, k_bindings[sequence].released_after_second[teardown] ? released() : tuned());
    if (k_bindings[sequence].cc[2] >= 0) {
        at_ms(first + k_bindings[sequence].at_ms[1]);
        end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, k_bindings[sequence].cc[2], 0);
        DSD_SNPRINTF(what, sizeof what, "%s (%s): after the third END", k_bindings[sequence].name,
                     teardown ? "teardown pair" : "END-first pair");
        fail |= expect(what, k_bindings[sequence].released_after_third[teardown] ? released() : tuned());
    }
    return fail;
}

/* A grant since the recorded END voids main's END-first pair whatever END comes next, so another color code's END
   starts no pair anew after it. Both slots talk; slot 0's first END; slot 1's own grant update, then its MAC_IDLE, so
   both slots are inactive with a grant newer than slot 0's END: a B pair for slot 0 keeps the carrier, as main does. */
static int
case_no_restart_after_a_grant(void) {
    int fail = 0;
    begin_with_hangtime(4.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OWN_CC, 0);
    at_ms(120U);
    update(1, 2000);
    at_ms(140U);
    send_idle(1);
    fail |= expect("both slots inactive, slot 1's grant newer than slot 0's END",
                   !sm()->slots[0].voice_active && !sm()->slots[1].voice_active
                       && sm()->slots[1].last_grant_m > sm()->slots[0].facch_end_m);
    at_ms(160U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    at_ms(220U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect("a B pair after a grant since the recorded END keeps the carrier", tuned());
    return fail;
}

/* A grant accepted at the first END's own clock reading voids main's END-first pair as a later one does: the
   receiver decodes bursts in batches, so the grant's stamp cannot tell it from one before the END. Slot 0's END (A),
   at the same reading slot 1's own grant update, then (@p restart 1) while slot 1 talks an END naming another color
   code (B), slot 1's MAC_IDLE and a second B END within B's second but past A's; or (0) slot 1's MAC_IDLE at the same
   reading and a second A END within A's second. The carrier stays either way. */
static int
case_end_first_pair_after_a_same_reading_grant(int restart) {
    int fail = 0;
    begin_with_hangtime(4.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(100U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OWN_CC, 0);
    update(1, 2000);
    if (restart) {
        at_ms(700U);
        end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
        at_ms(800U);
        send_idle(1);
        at_ms(1300U);
        end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    } else {
        send_idle(1);
        at_ms(160U);
        end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OWN_CC, 0);
    }
    fail |= expect(restart ? "a B pair after a grant at the first END's reading keeps the carrier"
                           : "an END pair across a grant at the first END's reading keeps the carrier",
                   tuned());
    return fail;
}

/* Any grant since the first END voids the END-first pair, whatever became of its assignment: under encryption lockout,
   slot 0's END (A) while slot 1 is in its hangtime; slot 1's own grant update after it, naming unknown service options,
   whose classification resolves encrypted, so lockout abandons the assignment; slot 0's END naming another color code
   (B), slot 1's END ending its suppression, and a second B END within B's second but past A's. The carrier stays. */
static int
case_end_first_pair_after_an_abandoned_grant(void) {
    int fail = 0;
    begin_with_hangtime(4.0f);
    follow_call(0, 1000, 123);
    follow_call(1, 2000, 456);
    at_ms(50U);
    send_hangtime(1);
    at_ms(100U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OWN_CC, 0);
    at_ms(150U);
    update(1, 2000);
    at_ms(300U);
    (void)p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 1, 0x84, 0x026C, UINT64_C(0x1122334455667788),
                             2000);
    fail |= expect("slot 1 is locked out, its assignment abandoned", tuned() && !assigned(1));
    at_ms(700U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    at_ms(800U);
    end_via(VIA_FACCH, 1, 2000, NET_ADDRESS, OWN_CC, 0);
    at_ms(1300U);
    end_via(VIA_FACCH, 0, 1000, NET_ADDRESS, OTHER_CC, 0);
    fail |= expect("a B pair after a grant a lockout abandoned keeps the carrier", tuned());
    return fail;
}

/* A CRC-16-checked LCCH MAC PDU (@p mac: its 164 bits before the CRC) on logical channel @p lch through the real
   handler, as the frame dispatches it (p2_is_lcch set for the PDU and cleared after it). */
static void
lcch_pdu(const uint8_t mac[21], int lch) {
    int payload[180] = {0};
    uint8_t bits[164];
    for (int i = 0; i < 164; i++) {
        bits[i] = (uint8_t)((mac[i / 8] >> (7 - (i % 8))) & 1);
        payload[i] = bits[i];
    }
    const uint16_t crc = ComputeCrcCCITT16b(bits, 164U);
    for (int i = 0; i < 16; i++) {
        payload[164 + i] = (crc >> (15 - i)) & 1;
    }
    const int saved = g_state->currentslot;
    g_state->currentslot = lch;
    g_state->p2_is_lcch = 1;
    process_SACCH_MAC_PDU(g_opts, g_state, payload);
    g_state->p2_is_lcch = 0;
    g_state->currentslot = saved;
}

/* A checked LCCH carries MAC_SIGNAL only (BBAD-A: the LCCH's only PDU); another opcode is printed and ignored. On
   logical channel 1, which maps to voice slot 0: a MAC_END_PTT (@p opcode 2) for slot 0's live call ends nothing, and
   a MAC_PTT (1) for slot 0's granted talkgroup starts no voice. */
static int
case_lcch_carries_no_voice_state(int opcode) {
    int fail = 0;
    begin();
    uint8_t mac[21];
    if (opcode == 2) {
        follow_call(0, 1000, 123);
        end_mac(mac, 1000, NET_ADDRESS, OWN_CC);
    } else {
        send_group_grant(CH_SLOT0, VC_FREQ_HZ, 1000, 123, 0);
        ptt_mac(mac, 1000, 123);
    }
    at_ms(100U);
    lcch_pdu(mac, 1);
    fail |= expect(opcode == 2 ? "an LCCH MAC_END_PTT ends nothing" : "an LCCH MAC_PTT starts no voice",
                   opcode == 2 ? tuned() && call_live(0) : !sm()->slots[0].voice_active && assigned(0));
    return fail;
}

/* A MAC Release belongs to a voice channel's MAC_IDLE, MAC_ACTIVE and MAC_HANGTIME: in a MAC_SIGNAL, on an LCCH
   (@p lcch) or a SACCH, it does nothing. The site's own, past the voice channel's grace: slot 0's live call and the
   carrier stay. */
static int
case_mac_release_in_a_signal(int lcch) {
    int fail = 0;
    begin();
    follow_call(0, 1000, 123);
    uint8_t mac[21] = {0};
    mac[0] = 0x00; // MAC_SIGNAL
    const uint8_t release[] = {0x31, 0x80, 0x00, 0x00, 0x7B, 0x02, 0xB4};
    for (size_t i = 0; i < sizeof release; i++) {
        mac[i + 1U] = release[i];
    }
    at_ms(1000U);
    if (lcch) {
        lcch_pdu(mac, 1);
    } else {
        sacch_pdu(mac, 0);
    }
    fail |=
        expect(lcch ? "an LCCH MAC Release releases nothing" : "a MAC Release in a SACCH MAC_SIGNAL releases nothing",
               tuned() && call_live(0));
    return fail;
}

/* ---- The channel_release line names the slot a release started on ---- */

/* A MAC Release on slot 1's FACCH, through the real handlers, while the decoder's active-slot hint names slot 0. */
static int
case_release_log_names_a_mac_releases_slot(void) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    int payload[180];
    mac_release_pdu(payload);
    at_ms(1000U);
    g_state->currentslot = 1;
    process_FACCH_MAC_PDU(g_opts, g_state, payload);
    g_state->currentslot = 0;
    fail |= expect("the MAC Release released the carrier", released());
    fail |= expect("its line names slot 1, its talkgroup and its talker", logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

/* Slot 1's END-first release is deferred by the tuner; the next tick's retry names slot 1, not the hint. */
static int
case_release_log_names_a_retried_releases_slot(void) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    g_return_defer = 1;
    end_pair(1, 2000, 300U);
    fail |= expect("the release was deferred", tuned() && g_state->p25_sm_force_release != 0);
    at_ms(400U);
    tick();
    fail |= expect("the retry released the carrier", released());
    fail |= expect("the retry names slot 1, its talkgroup and its talker", logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

/* An encryption lockout of slot 1 (slot 0 idle and past its gap) while the hint names slot 0. */
static int
case_release_log_names_a_locked_out_slot(void) {
    int fail = 0;
    begin_with_hangtime(1.0f);
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    follow_call(0, 1000, 123);
    at_ms(100U);
    send_idle(0);
    at_ms(1500U);
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    at_ms(1600U);
    g_state->p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;
    const p25_sm_event_t enc = p25_sm_ev_enc(1, 0x84, 0x1234, 2000);
    deliver(&enc);
    fail |= expect("the lockout released the carrier", released());
    fail |= expect("its line names slot 1, its talkgroup and its talker", logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

/* A policy reject of slot 1 (a hold on TG 1000 refuses a new talker on TG 2000) while the hint names slot 0. The reject
   clears the slot's talker before the release, so the line names the slot and its talkgroup. */
static int
case_release_log_names_a_policy_rejected_slot(void) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    at_ms(100U);
    g_state->tg_hold = 1000;
    send_ptt_call(1, 2000, 0, 789, 1, 0);
    fail |= expect("the policy reject released the carrier", released());
    fail |= expect("its line names slot 1 and its talkgroup", logged_release_names(1, 2000, -1));
    close_sm_log();
    return fail;
}

/* After a deferred release of slot 1 and its successful retry, no slot is left recorded: a latch another path sets later
   (the frame-sync path's, with no voice sync) is carrier-wide and names the active slot, not slot 1's old release. */
static int
case_release_log_after_a_retried_release(void) {
    int fail = 0;
    begin();
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    g_return_defer = 1;
    end_pair(1, 2000, 300U);
    fail |= expect("the deferred release recorded its slot", sm()->forced_release_slot == 1);
    at_ms(400U);
    tick();
    fail |= expect("the retry released the carrier", released());
    fail |= expect("the retry left no slot recorded", sm()->forced_release_slot == -1);
    return fail;
}

/* An imported talkgroup row: @p priority, and whether it preempts. */
static int
policy_row(uint32_t tg, int priority, int preempt) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(tg, "A", "row", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return 1;
    }
    row.priority = priority;
    row.preempt = preempt ? 1U : 0U;
    return dsd_tg_policy_upsert_exact(g_state, &row, DSD_TG_POLICY_UPSERT_REPLACE_FIRST);
}

/* Slot 1's END-first release is deferred; before the retry, a preempting talkgroup announced on another carrier asks
   for a return that is deferred too, so the preemption is refused and the latch goes back to the first release's. Its
   retry still names slot 1. */
static int
case_release_log_after_a_refused_preemption(void) {
    int fail = 0;
    begin();
    if (!open_sm_log()) {
        return expect("SM log opened", 0);
    }
    fail |= expect("policy rows", policy_row(2000, 10, 0) == 0 && policy_row(3000, 100, 1) == 0);
    g_state->trunk_chan_map[0x1240] = 852000000L;
    follow_call(1, 2000, 456);
    g_state->p25_p2_active_slot = 0;
    g_return_defer = 2;
    end_pair(1, 2000, 1000U);
    fail |= expect("the release was deferred", tuned() && g_state->p25_sm_force_release != 0);
    at_ms(1080U);
    p25_sm_event_t offer = p25_sm_ev_group_grant_update(0x1240, 0, 3000, 0, P25_SM_SVC_UNKNOWN);
    offer.preempt_only = 1;
    deliver(&offer);
    fail |= expect("the preemption was refused and the latch kept",
                   tuned() && g_return_defer == 0 && g_state->p25_sm_force_release != 0);
    at_ms(1100U);
    tick();
    fail |= expect("the retry released the carrier", released());
    fail |= expect("the retry names slot 1, its talkgroup and its talker", logged_release_names(1, 2000, 456));
    close_sm_log();
    return fail;
}

enum { GIVE_UP_BY_EXPIRY = 0, GIVE_UP_BY_LOCKOUT = 1, GIVE_UP_BY_POLICY = 2 };

/* Another protocol's call on the slot the machine gives up stays open: the classification's expiry, an encryption
   lockout (the fixture's opts leave encrypted calls unfollowed) and a policy reject (a hold on TG 1000) of slot 1. */
static int
case_given_up_slot_keeps_another_protocols_call(int path) {
    int fail = 0;
    if (path == GIVE_UP_BY_EXPIRY) {
        (void)slot1_classification_lapses(1);
    } else {
        begin();
        follow_call(0, 1000, 123);
        follow_call(1, 2000, 456);
        at_ms(100U);
        store_dmr_call(1, 3000, 789);
        at_ms(200U);
        if (path == GIVE_UP_BY_LOCKOUT) {
            (void)p25_crypto_resolve(g_opts, g_state, DSD_P25_CRYPTO_PHASE2, 1, 0x84, 0x026C,
                                     UINT64_C(0xE83FF2906EA8F0D1), 2000);
        } else {
            g_state->tg_hold = 1000;
            send_ptt_call(1, 2000, 0, 789, 1, 0);
        }
    }
    fail |= expect("slot 1 is given up and slot 0 keeps the carrier", tuned() && assigned(0) && !assigned(1));
    fail |= expect("the DMR call on slot 1 stays open", slot1_keeps_the_dmr_call());
    return fail;
}

int
main(void) {
    g_opts = calloc(1, sizeof(*g_opts));
    g_state = calloc(1, sizeof(*g_state));
    if (g_opts == NULL || g_state == NULL) {
        free(g_opts);
        free(g_state);
        DSD_FPRINTF(stderr, "FAIL: fixture allocation\n");
        return 1;
    }
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_freq_request = test_tune_request,
        .tune_to_cc_request = test_tune_request,
        .return_to_cc_request = test_return_request,
    });
    dsd_decode_clock_use_test(TEST_DECODE_T0_NS);
    int fail = 0;
    for (int flag = 0; flag <= 1; flag++) {
        fail |= case_release_after_hangtime(flag);
        fail |= case_release_talker_and_network(flag);
        fail |= case_both_slots_in_hangtime(flag);
        fail |= case_companion_gap_closed(flag);
        fail |= case_end_first_unchanged(flag);
        fail |= case_reply_after_a_lone_end(flag);
        fail |= case_assignment_after_hangtime(flag);
        fail |= case_hangtime_closed_another_call(flag);
        fail |= case_slot_only_then_the_countdown(flag);
        fail |= case_encrypted_update_in_the_hangtime(flag, 0);
        fail |= case_encrypted_update_in_the_hangtime(flag, 1);
        fail |= case_release_log_names_the_slot_that_left(flag);
        fail |= case_companion_idle_keeps_its_grant(flag);
    }
    fail |= case_companion_classifying();
    fail |= case_mac_release_on_an_unassigned_companion();
    fail |= case_update_after_the_conversation();
    fail |= case_mac_released_grant_on_the_companion();
    fail |= case_continuous_updates_past_both_timers();
    fail |= case_classifying_voice_between_the_ends();
    fail |= case_long_transmission_then_the_teardown();
    fail |= case_fresh_companion_assignment_keeps_an_old_wait();
    fail |= case_zero_hangtime_waits_on_the_closing_update(0);
    fail |= case_zero_hangtime_waits_on_the_closing_update(1);
    fail |= case_clear_call_then_encrypted_options();
    fail |= case_unclassified_call_then_named_options();
    fail |= case_encrypted_call_keeps_its_record();
    fail |= case_clear_override_call_keeps_its_record();
    fail |= case_release_at_one_reading();
    fail |= case_count_restarts_after_update();
    fail |= case_count_restarts_after_update_at_its_reading();
    fail |= case_count_restarts_after_a_second();
    fail |= case_end_observed_before_a_grant();
    fail |= case_end_observed_before_the_counted_one();
    fail |= case_reassigned_after_slot_only();
    fail |= case_companion_idle_gap_open();
    fail |= case_second_end_after_the_companion_stopped();
    fail |= case_slot_given_up_keeps_no_service_options();
    fail |= case_companion_granted_between_the_ends();
    fail |= case_companion_active();
    fail |= case_companion_granted_at_its_stop_reading();
    fail |= case_moved_call_leaves_no_service_options();
    fail |= case_idle_boundary();
    fail |= case_ends_for_another_call();
    fail |= case_never_followed();
    fail |= case_lapsed_follow_granted_again();
    fail |= case_update_naming_a_talker();
    fail |= case_mac_release();
    fail |= case_individual_call(CALL_UNIT_TO_UNIT);
    fail |= case_individual_call(CALL_UNIT_TO_UNIT_GROUP_FIELD);
    fail |= case_individual_call(CALL_TELEPHONE);
    fail |= case_live_call_in_the_call_store();
    fail |= case_call_came_and_went();
    fail |= case_checking_start_clears_the_record();
    fail |= case_through_the_facch_handlers();
    fail |= case_lapsed_classification_ends_its_call();
    fail |= case_lapsed_classification_then_the_teardown();
    fail |= case_receive_rejection_ends_its_call();
    fail |= case_given_up_slot_keeps_another_protocols_call(GIVE_UP_BY_EXPIRY);
    fail |= case_given_up_slot_keeps_another_protocols_call(GIVE_UP_BY_LOCKOUT);
    fail |= case_given_up_slot_keeps_another_protocols_call(GIVE_UP_BY_POLICY);
    fail |= case_voice_after_a_whole_transmission_in_the_tail(0);
    fail |= case_voice_after_a_whole_transmission_in_the_tail(1);
    fail |= case_voice_user_after_a_whole_transmission_in_the_tail();
    fail |= case_end_first_waits_for_a_classifying_companion();
    fail |= case_end_first_waits_for_its_own_slots_classification();
    fail |= case_end_first_after_a_closed_classification();
    fail |= case_end_first_after_a_repeat_naming_encryption();
    fail |= case_teardown_after_a_closed_classification();
    fail |= case_mac_release_keeps_a_classifying_companion();
    fail |= case_expiry_keeps_a_classifying_companion();
    fail |= case_classification_and_stop_at_one_reading(1);
    fail |= case_classification_and_stop_at_one_reading(0);
    fail |= case_mac_release_after_the_companions_released_grant();
    fail |= case_grant_classification_after_a_stop(NEXT_BY_GRANT);
    fail |= case_grant_classification_after_a_stop(NEXT_BY_ACTIVE);
    fail |= case_classification_after_a_closed_one();
    fail |= case_resolved_lockout_keeps_a_classifying_companion();
    fail |= case_mac_release_in_an_active_starts_nothing(BY_FACCH);
    fail |= case_mac_release_in_an_active_starts_nothing(BY_SACCH);
    fail |= case_mac_release_then_a_voice_user_in_one_active();
    fail |= case_mac_release_with_companion_audio();
    fail |= case_later_pdu_after_a_mac_release();
    fail |= case_mac_release_in_the_tune_grace_keeps_a_deadline();
    for (int same_talker = 0; same_talker < 2; same_talker++) {
        fail |= case_signal_voice_user_after_the_companion_closed(0, same_talker);
        fail |= case_signal_voice_user_after_the_companion_closed(1, same_talker);
    }
    for (int form = 0; form < SIGNAL_FORMS; form++) {
        fail |= case_signal_voice_user_starts_no_classification(form);
    }
    fail |= case_other_system_pair_after_hangtime();
    fail |= case_other_system_ends_on_a_live_call(VIA_FACCH);
    fail |= case_other_system_ends_on_a_live_call(VIA_SACCH);
    for (int form = 0; form < RELEASE_FORMS; form++) {
        fail |= case_mac_release_color_code(form);
    }
    for (int condition = 0; condition < CC_CONDITIONS; condition++) {
        fail |= case_color_code_check_controls(condition);
    }
    for (int teardown = 0; teardown < 2; teardown++) {
        for (size_t sequence = 0; sequence < sizeof k_bindings / sizeof k_bindings[0]; sequence++) {
            fail |= case_pair_binds_to_one_color_code(teardown, sequence);
        }
    }
    fail |= case_no_restart_after_a_grant();
    fail |= case_end_first_pair_after_a_same_reading_grant(1);
    fail |= case_end_first_pair_after_a_same_reading_grant(0);
    fail |= case_end_first_pair_after_an_abandoned_grant();
    fail |= case_lcch_carries_no_voice_state(2);
    fail |= case_lcch_carries_no_voice_state(1);
    fail |= case_mac_release_in_a_signal(1);
    fail |= case_mac_release_in_a_signal(0);
    fail |= case_release_log_names_a_mac_releases_slot();
    fail |= case_release_log_names_a_retried_releases_slot();
    fail |= case_release_log_names_a_locked_out_slot();
    fail |= case_release_log_names_a_policy_rejected_slot();
    fail |= case_release_log_after_a_refused_preemption();
    fail |= case_release_log_after_a_retried_release();
    dsd_decode_clock_use_system();
    dsd_state_ext_free_all(g_state);
    free(g_opts);
    free(g_state);
    if (fail) {
        DSD_FPRINTF(stderr, "FAILED\n");
        return 1;
    }
    printf("P25 Phase 2 teardown after hangtime: OK\n");
    return 0;
}
