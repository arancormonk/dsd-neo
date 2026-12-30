// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <ctype.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#ifdef USE_RADIO
#include <dsd-neo/io/rtl_stream_c.h>
#endif
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_trunk_diag.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "p25_site_snapshot.h"
#include "scan_analog_internal.h"
#include "scan_entry_internal.h"
#include "scan_landing.h"
#include "scan_owner.h"
#include "scan_quiet.h"
#include "scan_step_untyped.h"
#include "scan_tetra_internal.h"
#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
#include "trunk_scan_internal.h"
#include "trunk_scan_test_support.h"
#endif

#if LONG_MAX < 4294967295LL
#define DSD_TRUNK_SCAN_MAX_FREQUENCY_HZ ((uint32_t)LONG_MAX)
#else
#define DSD_TRUNK_SCAN_MAX_FREQUENCY_HZ UINT32_MAX
#endif

/* How long a failed retune cools down before the coordinator tries the same target again.
 * Published as the RETUNE_RETRY window, so the policy and the countdown a frontend draws
 * can never disagree about the length of the wait. */
#define TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S 2.0

typedef struct {
    /* The target's P25 site identity: its Phase 2 code, RFSS and site, control channel, IDEN tables, its own user band
       plan (its p25_bandplan_csv, re-seeded by p25_update_system_identity() once the target's WACN/SYS resolves), its
       channel map, and its site broadcasts (pending announcements, secondary control channels, protection, services,
       LRA, network active). */
    dsd_p25_site_snapshot site;
    time_t p25_sys_time;
    long p25_cc_eval_freq;
    double p25_cc_eval_start_m;
    time_t last_cc_sync_time;
    time_t p25_last_cc_msg_time;
    time_t last_vc_sync_time;
    time_t p25_last_vc_tune_time;
    time_t last_t3_tune_time;
    double last_cc_sync_time_m;
    double p25_last_cc_msg_time_m;
    double last_vc_sync_time_m;
    double p25_last_vc_tune_time_m;
    double last_t3_tune_time_m;
    long int p25_vc_freq[2];
    /* With trunking off, the grant frequency each slot keeps with the target it named (issue #575): it names the
       target's own carrier, so it travels with the target, and a fresh target starts without one. */
    long int p25_conventional_grant_freq[2];
    uint32_t p25_conventional_grant_target[2];
    long int trunk_vc_freq[2];
    /* The target's patch table, with its listening clock, stamps, recency and owner. */
    dsd_p25_patch_snapshot p25_patches;
    long int trunk_lcn_freq[DSD_TRUNK_LCN_EMBEDDED];
    long int* trunk_lcn_freq_ext;
    size_t trunk_lcn_freq_ext_count;
    size_t trunk_lcn_freq_ext_capacity;
    long int lcn_on_air_freq;
    long int lcn_back_retry_freq;
    dsd_trunk_cc_candidates cc_candidates;
    p25_nb_entry_t p25_nb_entries[P25_NB_MAX];
    dsd_enc_lockout_entry enc_lockout_entries[DSD_ENC_LOCKOUT_MAX];
    time_t p25_aff_last_seen[P25_AFF_MAX];
    time_t p25_ga_last_seen[512];
    int trunk_recovery_protocol;
    unsigned int dmr_color_code;
    int p25_vc_cqpsk_pref;
    int p25_vc_cqpsk_override;
    int p25_p1_validated_rf_mod;
    int p25_p1_mod_verdict_valid;
    int p25_p1_mod_verdict_rf_mod;
    int p25_sm_mode;
    int nac;
    /* The target's symbol timing with the symbol rate it stands for (dsd_state::symbol_timing_symbol_rate_hz). An
       empty snapshot holds no timing: all three are 0, and an analog landing leaves them so. */
    int samples_per_symbol;
    int symbol_center;
    int symbol_rate_hz;
    int rf_mod;
    int p25_aff_count;
    int p25_ga_count;
    int p25_nb_count;
    uint32_t p25_src_nid;
    int dmr_mfid;
    int dmr_rest_channel;
    int lcn_freq_count;
    int lcn_freq_roll;
    /* The target's scan-list position records (issue #666), kept with its cursor; their frequencies sit with the list's
       tail above. */
    int lcn_on_air_row;
    int lcn_back_retry_row;
    int is_con_plus;
    int has_cc_candidates;
    unsigned int dmr_fid;
    unsigned int dmr_so;
    unsigned int dmr_fidR;
    unsigned int dmr_soR;
    uint8_t dmr_le_vendor[2];
    unsigned int dmr_t3_syscode;
    char dmr_site_parms[200];
    char dmr_branding[20];
    char dmr_branding_sub[80];
    uint32_t p25_aff_rid[P25_AFF_MAX];
    /* Who each registered address was assigned to, and on which serving system: the target's own. */
    p25_aff_assoc_t p25_aff_assoc[P25_AFF_MAX];
    uint32_t p25_ga_rid[512];
    uint16_t p25_prot_kid;
    int16_t p25_sys_time_offset;
    uint16_t p25_ga_tg[512];
    int p2_proven_nac;      /* the NAC the latest Phase 2 proof there named (issue #802) */
    uint8_t p2_cc_verified; /* p2_cc proven on the target's carrier (issue #575) */
    uint8_t p25_prot_valid;
    uint8_t p25_prot_algid;
    uint8_t p25_sys_time_valid;
    uint8_t p25_sys_time_offset_valid;
    uint8_t p25_cc_cache_loaded;
    uint8_t dmr_confidence_locked;
    dsd_call_context_snapshot call_context;
    Event_History event_current[DSD_CALL_STATE_SLOT_COUNT];
    uint8_t dmr_confidence_color_code;
    uint8_t dmr_confidence_candidate_cc;
    uint8_t dmr_confidence_candidate_count;
    uint8_t dmr_confidence_voice_sync_seen[2];
    uint8_t dmr_confidence_voice_open[2];
    uint8_t dmr_confidence_voice_count[2];
    uint8_t dmr_confidence_mismatch_count;
    double dmr_confidence_voice_m[2];
    uint8_t dmr_xpt_parked;
    /* Where each of the target's Tier III channel rows came from, with their trust and the control channels its
       network named (discussion #900). */
    dmr_t3_chan_target_snapshot dmr_chan;
    long int nxdn_grant_freq;
    dsd_nxdn_follow_route nxdn_follow;
    dsd_nxdn_call_identity nxdn_call;
    dsd_nxdn_tx_source nxdn_tx_source;
    unsigned int nxdn_last_ran;
    uint32_t nxdn_idas_system_id;
    uint8_t nxdn_last_ran_stand_in;
    uint8_t nxdn_idas_site_code;
    uint16_t nxdn_grant_chan; /* nxdn_grant_freq's channel: here it fills the gap before the next 32-bit field */
    uint32_t nxdn_location_sys_code;
    uint16_t nxdn_location_site_code;
    char nxdn_location_category[14];
    uint8_t nxdn_rcn;
    uint8_t nxdn_base_freq;
    uint8_t nxdn_step;
    uint8_t nxdn_bw;
    dsd_nxdn_ca_source nxdn_ca;
    dsd_nxdn_dfa_learned nxdn_dfa_learned;
    dsd_nxdn_site_record nxdn_site;
    nxdn_trunk_diag_ledger nxdn_diag;
} dsd_trunk_scan_snapshot;

/* Why a target's idle dwell is disarmed (issue #834 B4), which decides where the tick that arms it again starts it. */
typedef enum {
    /* A stay whose end the coordinator does not know (a trunked call or control-channel acquisition, a retune in
       flight, a tone rejection, a pause): a fresh full dwell from the tick that arms it. */
    TRUNK_SCAN_DWELL_DISARM_OTHER = 0,
    /* A conventional activity hold: the dwell runs from the hold's end, last_allowed_activity_m plus the effective
       hold, the deadline trunk_scan_activity_hold_running() measures. */
    TRUNK_SCAN_DWELL_DISARM_ACTIVITY_HOLD,
    /* The operator's hold (`Y`, an entry or start hold): its release is a fresh full dwell. */
    TRUNK_SCAN_DWELL_DISARM_OPERATOR,
    /* A P25 recovery tune that completed: a fresh full dwell. */
    TRUNK_SCAN_DWELL_DISARM_RECOVERY,
} trunk_scan_dwell_disarm;

typedef struct {
    dsd_trunk_scan_target target;
    dsd_trunk_scan_snapshot snapshot;
    /* Static per-target key configuration, loaded at init. Not part of the
     * snapshot: the switch applies it through the scan key swap instead. */
    dsd_key_set keys;
    dsd_scan_row_profile* profile;
    /* The receive profile its last landing resolved (trunk_scan_apply_target_demod(), issue #890): what its retune and
       the tuning layer's chain land. */
    dsd_trunk_scan_landing landing;
    p25_sm_ctx_t p25_ctx;
    dmr_sm_ctx_t dmr_ctx;
    /* The monotonic instant the receiver actually parked on this target: the one anchor the
     * per-visit cap measures from (#507). `< 0` is disarmed -- never parked, the park failed, or
     * a retune is in flight. Only a park success or a suspension slide writes it; activity,
     * grants, SM-driven retunes and idle-timer resets must not, or a busy system would push the
     * cap out forever and the limit would never end a visit. */
    double visit_since_m;
    int visit_rearm_pending;
    double idle_since_m;
    /* Why idle_since_m is disarmed; read only while it is (trunk_scan_disarm_dwell()). */
    trunk_scan_dwell_disarm dwell_disarm;
    /* The idle dwell start the input's return from the park's retune mute gave the dwell armed at
       listening_armed_m (trunk_scan_latch_listening()), once a tick saw it: a later retune on the target (a control
       channel probe) arms another mute, which must not move this dwell again. */
    int listening_latched;
    double listening_armed_m;
    double listening_start_m;
    /* The due dwell start, and the stay reason, a tick under the coordinator's guard last decided (advance, re-arm or
       stay): dsd_engine_trunk_scan_dwell_due() hands back again only once either differs (issue #834 B3). */
    double dwell_serviced_start_m;
    dsd_scan_stay_reason dwell_serviced_stay;
    /* The tick kept it in place for a receive leave with nowhere to go (trunk_scan_receive_keeps_in_place()). */
    int dwell_serviced_receive_keep;
    double retry_until_m;
    double last_allowed_activity_m;
    uint64_t tune_request_id;
    int tune_pending;
    /* The frequency the park in flight asked the tuner for (trunk_scan_retune_freq() at its retune), 0 when unknown (a
       P25 recovery tune adopted): where a stream reopened after a stop lands it (issue #644). */
    uint32_t tune_hz;
    /* The analog demodulator and width an analog target's last retune queued with its profile (issue #526). */
    int tune_analog_kind;
    int tune_analog_width_hz;
    /* While a failed retune's cooldown has run out but another target can take the receiver, the retry in place waits
       for the rotation; this is when it next looks again, so the wait walks the targets once a cooldown, not each
       tick. */
    double retry_recheck_m;
    int retry_released_park; /* failed forced eviction: recover the park before idle dwell */
    int avoided;             /* operator avoid for the session: skipped by the rotation (#380) */
    /* The lists that hold it (issue #697): its owner, the first list whose file holds its id (0-based,
       dsd_trunk_scan_coord::lists), where its row loaded it, and every list whose file holds it, bit l for list l. A
       target in two lists is one target: one avoid, one session edit, one key set, one snapshot. */
    uint8_t list;
    uint8_t lists;
    /* Identity the peer IDEN share last ran against (#402): the tick re-runs it only when the
     * live WACN/SYS differs, so a target that resolves its identity while parked gets its
     * peers' plan without waiting for the next rotation. */
    unsigned long long iden_share_wacn;
    unsigned long long iden_share_sysid;
    /* The operator's session edit of the target's squelch, width, tone policy and gain ("this channel", issue #518),
     * laid over its list values wherever the target's options are read (trunk_scan_target_values(),
     * trunk_scan_target_gain()). Lasts as long as the coordinator; never written to the list. */
    dsd_scan_row_edit edit;
    /* Whether this TETRA DMO target was named in the log and on the status line for a cause its chain cannot run with
     * (issue #890): once per target for the scan session (the coordinator's life), whatever the cause, however often
     * the rotation returns to it. */
    int tetra_warned;
} dsd_trunk_scan_target_runtime;

/* How the log names target @p rt (issue #1037): its id when that may be printed (dsd_cli_value_is_printable(): an id
   starting with '-' can be the very text a --trunk-scan-hold took), else its row in its list. @p buf holds the latter. */
static const char*
trunk_scan_target_shown(const dsd_trunk_scan_target_runtime* rt, char* buf, size_t buf_size) {
    if (dsd_cli_value_is_printable(rt->target.id)) {
        return rt->target.id;
    }
    DSD_SNPRINTF(buf, buf_size, "list %u row %u", (unsigned)rt->list + 1U, rt->target.csv_row);
    return buf;
}

/* trunk_scan_target_shown() with a buffer that lasts for the enclosing block. */
#define TRUNK_SCAN_SHOWN(rt) trunk_scan_target_shown((rt), (char[32]){0}, 32U)

/* A parsed target row, named in a diagnostic before its runtime target exists: its id when printable, else its row in
   its list's file ("row 3"). */
static const char*
trunk_scan_row_shown(const dsd_trunk_scan_target* target, char* buf, size_t buf_size) {
    if (dsd_cli_value_is_printable(target->id)) {
        return target->id;
    }
    DSD_SNPRINTF(buf, buf_size, "row %u", target->csv_row);
    return buf;
}

#define TRUNK_SCAN_TARGET_SHOWN(t) trunk_scan_row_shown((t), (char[24]){0}, 24U)

/*
 * Enforced while parsing, not only where the array is allocated: an unbounded row count would ask
 * for one calloc large enough that Linux overcommit grants it and the process is OOM-killed while
 * faulting the pages in, instead of failing with a message. It also bounds the parser's per-row
 * duplicate scans, which are linear in the rows accepted so far.
 */
size_t
dsd_trunk_scan_max_targets(void) {
    const size_t max = (size_t)DSD_TRUNK_SCAN_TARGET_MEMORY_BUDGET_BYTES / sizeof(dsd_trunk_scan_target_runtime);
    return max > 0 ? max : 1U;
}

/* One loaded target list (issue #697). A list switched off keeps its targets, snapshots, avoids and edits; only the
   rotation passes them over.
   - first, count: the run of targets the list owns, coord->targets[first .. first + count - 1], the rows of its file
     no earlier list holds, in row order. Empty for a list whose every row an earlier list holds.
   - members, member_count: every row of its file as its target's index in coord->targets, in row order, the targets
     it shares with an earlier list included: what the list holds, which is what it counts.
   members points into dsd_trunk_scan_coord::list_index, which owns it. */
typedef struct {
    char name[DSD_TRUNK_SCAN_LIST_NAME_SIZE];
    int enabled;
    size_t first;
    size_t count;
    const size_t* members;
    size_t member_count;
} dsd_trunk_scan_list_entry;

typedef struct {
    dsd_trunk_scan_target_runtime* targets;
    dsd_trunk_scan_snapshot scratch_snapshot;
    /* The received identity (dsd_state::rx_id) as an advance found it, kept beside the scratch snapshot: a rollback
     * puts the receiver back on a carrier it never left, so it puts back what that carrier sent. No target's snapshot
     * holds one: a target revisited is last known, not received on this visit. */
    dsd_received_identity rollback_rx_id;
    size_t count;
    size_t active;
    int hold_active; /* operator hold: the idle dwell never expires while set (#380) */
    /* The hold is an entry hold (issue #644): a frequency typed by hand picked the target it held first. Set with
       hold_active on that target's confirmed park only; `L`, `J`, an avoid and a departure carry it to the target they
       park, as they carry the hold; `Y`, a release and a pause take it with the hold. */
    int entry_hold;
    /* One-shot: the switch this coordinator is about to perform is a forced eviction, so the
     * outgoing carrier is released before its snapshot is saved (#507). Consumed in the switch. */
    int forced_visit_release;
    int saved_trunk_enable;
    int saved_trunk_is_tuned;
    int saved_mod_c4fm;
    int saved_mod_qpsk;
    int saved_mod_gfsk;
    int saved_mod_p25p2_c4fm;
    int saved_mod_p25p2_profile_lock;
    int saved_mod_cli_lock;
    /* The tuner gain and autogain a target without its own rtl_gain runs, restored at every switch and at shutdown:
     * the session's at scan start, then whatever the operator sets live (dsd_engine_trunk_scan_set_configured_gain()),
     * which used to be put back to the scan-start value at the next switch. */
    int configured_rtl_gain_value;
    int configured_tuner_autogain_on;
    int configured_tuner_autogain_is_set;
    uint64_t last_trunk_chan_map_seq;
    /* The DSP rate the analog targets were last checked at, or TRUNK_SCAN_ANALOG_CHECK_DEFERRED, and the configured NFM
     * and AM widths a target without its own runs (issue #526). */
    int analog_checked_rate_hz;
    int analog_checked_nfm_hz;
    int analog_checked_am_hz;
    /* This scan's session number, which a session edit names (dsd_engine_trunk_scan_edit_target()), and whether the
     * input runs a tuner gain the scan sets per target, so a target's gain can be edited (RTL-family input, not an
     * Airspy, whose gain the retune profiles do not set). */
    uint32_t session;
    int gain_editable;
    /* The operator paused the scan (issue #671): no target is on air, and nothing the coordinator owns ticks, tunes,
       yields, holds or answers for the receiver until a resume re-parks coord->active, the target it left
       (dsd_engine_trunk_scan_pause_locked()). Mirrored in dsd_state::trunk_scan_paused for the running predicate. */
    int paused;
    /* The empty decoder state a pause puts over the live one, so the manual session starts from no target's tables:
       storage of its own, never scratch_snapshot, which holds a resume's rollback (F1). */
    dsd_trunk_scan_snapshot empty_snapshot;
    /* The published avoid list (dsd_state::trunk_scan_avoids, issue #672) could not allocate at its last rebuild: the
       tick rebuilds it again, paused or not, until one allocates (trunk_scan_publish_avoids()). */
    int avoids_publish_retry;
    /* The lists loaded at start, in CLI/INI order (issue #697), and the dsd_state::trunk_scan_lists_seq of their
       states as last published. */
    dsd_trunk_scan_list_entry lists[DSD_TRUNK_SCAN_MAX_LISTS];
    int list_count;
    uint32_t lists_seq;
    /* The distinct targets the lists switched on hold, avoided ones included (the "n of m" readout's m), counted at
       the attach and at each switch; and the target on air's place among them, counted again only when the target on
       air or the lists on (lists_on below) moved since it was last counted (ordinal_active, ordinal_lists_on). Neither
       is counted per frame. */
    size_t rotation_count;
    size_t ordinal;
    size_t ordinal_active;
    /* The storage every lists[l].members points into, and how many distinct targets each set of
       lists holds together (index: the membership mask - 1, dsd_state::trunk_scan_membership_counts), counted once
       at the start: the lists' files never change while the scan runs. */
    size_t* list_index;
    uint16_t membership_counts[DSD_TRUNK_SCAN_MEMBERSHIP_MASKS];
    /* The lists switched on as one mask, bit l for list l (each lists[l].enabled), which the rotation's predicate
       reads against a target's lists, and the mask the ordinal was last counted for. */
    uint8_t lists_on;
    uint8_t ordinal_lists_on;
    /* The departure owed while the target on air is out of the rotation (every list holding it off, or it avoided: the
       fallback after every alternate failed), trunk_scan_service_departure(): not tried before depart_due_m, and the
       frame loop yields for it at that instant only while depart_yield is set (dsd_engine_trunk_scan_departure_due()),
       so a continuous carrier is not unwound for a departure with nowhere to go. */
    double depart_due_m;
    int depart_yield;
    /* The frequency a resume's or a go-to's last park of its target asked the tuner for (trunk_scan_retune_freq(): a
       trunked target's learned control channel ahead of its CSV seed), 0 when its preparation failed before any tune,
       and whether the tuner deferred it: a resume or a go-to that fails names it (issue #644 B-6, D3). */
    long int park_tried_hz;
    int park_tried_deferred;
    /* The park a stream stop found still able to land (dsd_engine_trunk_scan_stream_stopping(), issue #644): its
       request, target, the frequency it asked for and the stopped stream's source, for the reopen that follows. */
    uint64_t stop_request;
    size_t stop_target;
    uint32_t stop_hz;
    uint64_t stop_source_key;
    /* A conventional target landed on its frequency, with no park in flight, when the stream stopped (issue #890):
       the stream start forgets every landing, and a reopen on the same source and frequency lands it again
       (dsd_engine_trunk_scan_stream_reopened()), so traffic after the restart is the visit's. */
    int stop_landed;
    /* What the published entry reasons (dsd_state::trunk_scan_entry_reasons, issue #644) were last decided from: the
       DSP rate, the lists, the avoids and the session edits (edit_seq moves at every edit installed), and when they
       are next decided again whatever moved (a configured width, which nothing here counts, reaches them then). */
    uint32_t edit_seq;
    int entry_decided;
    int entry_rate_hz;
    uint32_t entry_lists_seq;
    uint64_t entry_avoid_rev;
    uint32_t entry_edit_seq;
    double entry_recheck_s;
    /* Whether any target is a TETRA DMO row (issue #890), counted once the targets are built, and what their shared
       eligibility was when the entry reasons were last decided (dsd_engine_scan_tetra_row_check()), which a TED
       timing or --tetra-uplink moves without a rate change. */
    int has_tetra;
    int entry_tetra;
    /* The target on air (dsd_state::trunk_scan_entry_on_air) when the entry reasons were last decided: a session with
       a TETRA DMO target judges the one on air by its landed verdict and every other prospectively
       (trunk_scan_target_tetra_skip()), so its reasons are decided again whenever that target changes. */
    int32_t entry_on_air;
    /* Why the TETRA DMO target on air cannot run its chain now (issue #890), DSD_ENGINE_TETRA_ROW_OK otherwise: judged
       at its landing against what the stream applied and again at each tick, so a reopen, a rate change or a TED
       timing that makes it ineligible on air owes a departure as a list switched off does
       (trunk_scan_active_out_of_rotation()). A rate the reopening radio has not published yet sends nothing away. */
    int active_tetra_skip;
    /* Set by a walk and a resume around each attempt (trunk_scan_walk_to(), trunk_scan_resume_attempt()): the switch
       judges the park for the DMR calls' privacy and voice hold once its retune is accepted, not at the restore, so a
       failed attempt the walk or resume goes on from, or rolls back from, judges nothing (trunk_scan_judge_park()). The
       start and a retry, which do not roll back, keep the restore's judge. */
    int judge_on_accept;
    /* The outer loop's pass owes the scan quiet check its engine service (issue #834,
       dsd_engine_trunk_scan_quiet_service_pass()): the next tick under the guard publishes the visit on air, so the
       per-frame ticks of a carrier never walk for it. */
    int quiet_pass_owed;
} dsd_trunk_scan_coord;

static dsd_trunk_scan_coord* g_trunk_scan_coord;
#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
static int g_trunk_scan_now_override;
static double g_trunk_scan_now_m;
static size_t g_trunk_scan_alternate_walk_off_list_steps;
#endif
static const char k_trunk_scan_csv_header[] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes";

enum {
    DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS = 7,
    DSD_TRUNK_SCAN_MAX_CSV_FIELDS = 32,
};

static double
trunk_scan_now_m(void) {
#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
    return g_trunk_scan_now_override ? g_trunk_scan_now_m : dsd_decode_now_mono_s();
#else
    return dsd_decode_now_mono_s();
#endif
}

#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
void
trunk_scan_test_set_now(double now_m) {
    g_trunk_scan_now_override = 1;
    g_trunk_scan_now_m = now_m;
}

void
trunk_scan_test_clear_now(void) {
    g_trunk_scan_now_override = 0;
    g_trunk_scan_now_m = 0.0;
}

size_t
trunk_scan_test_alternate_walk_off_list_steps(void) {
    return g_trunk_scan_alternate_walk_off_list_steps;
}
#endif

static void scan_set_error(char* err, size_t err_sz, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 3, 4);

static void
scan_set_error(char* err, size_t err_sz, const char* fmt, ...) {
    if (!err || err_sz == 0) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(err, err_sz, fmt, ap);
    va_end(ap);
    err[err_sz - 1] = '\0';
}

static char*
scan_trim(char* s) {
    if (!s) {
        return s;
    }
    while (*s && dsd_ascii_isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && dsd_ascii_isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static char*
scan_unquote(char* s) {
    s = scan_trim(s);
    size_t n = s ? strlen(s) : 0;
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        s[n - 1] = '\0';
        s++;
    }
    return s;
}

static int
scan_parse_u32_decimal(const char* s, uint32_t min_value, uint32_t max_value, uint32_t* out) {
    if (!s || !out || s[0] == '\0') {
        return -1;
    }
    for (const char* p = s; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
    }
    errno = 0;
    char* end = NULL;
    unsigned long value = strtoul(s, &end, 10);
    if (errno != 0 || end == s || (end && *end != '\0') || value < (unsigned long)min_value
        || value > (unsigned long)max_value) {
        return -1;
    }
    *out = (uint32_t)value;
    return 0;
}

static int
scan_default_ms(int configured, int fallback) {
    if (configured < DSD_TRUNK_SCAN_DWELL_MIN_MS || configured > DSD_TRUNK_SCAN_DWELL_MAX_MS) {
        return fallback;
    }
    return configured;
}

static int
scan_parse_ms_field(const char* s, int default_ms, int* out) {
    uint32_t parsed = 0;
    if (!s || s[0] == '\0') {
        *out = default_ms;
        return 0;
    }
    if (scan_parse_u32_decimal(s, DSD_TRUNK_SCAN_DWELL_MIN_MS, DSD_TRUNK_SCAN_DWELL_MAX_MS, &parsed) != 0) {
        return -1;
    }
    *out = (int)parsed;
    return 0;
}

/* Which conventional family a target belongs to, i.e. which protocol's activity reports may claim its park. The NXDN
 * protocol hooks cannot tell NXDN48 from NXDN96 -- the sync word and every element are identical, only the symbol rate
 * differs -- so both NXDN conventional types answer to the same entry point. The simplex digital families (issue
 * #890) are one per type. */
typedef enum {
    /* Trunked, or analog (its carrier holds it, trunk_scan_refresh_activity()). 0, so a row missing from the axes table
       below, which reads as zeros, claims no family. */
    TRUNK_SCAN_CONVENTIONAL_FAMILY_NONE = 0,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_DMR,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_NXDN,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_P25,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_YSF,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_DSTAR,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_DPMR,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_M17,
    TRUNK_SCAN_CONVENTIONAL_FAMILY_TETRA_DMO,
} trunk_scan_conventional_family;

/* Whose carrier a forced advance hands back before the receiver moves (trunk_scan_release_active_carrier()): a trunked
 * state machine's, or only the shared call state (NXDN trunking keeps no coordinator-visible machine, and a
 * conventional row is never tuned away from its own frequency). */
typedef enum {
    TRUNK_SCAN_CARRIER_SHARED = 0,
    TRUNK_SCAN_CARRIER_P25_SM = 1,
    TRUNK_SCAN_CARRIER_DMR_SM = 2,
} trunk_scan_carrier_owner;

/* What a target type is on every axis the coordinator dispatches on. */
typedef struct {
    dsd_scan_mode mode;     /* the decoder class it runs (trunk_scan_target_mode()) */
    uint8_t conventional;   /* one fixed frequency, no trunking */
    uint8_t p25_class;      /* the P25 demodulation class (c4fm/cqpsk modulation), not a P25 SM */
    uint8_t nxdn_trunk;     /* follows Type-C RCCH grants or Type-D SCCH busy-repeater signalling, owns a diag ledger */
    uint8_t anchors_p25_cc; /* its control channel lives in state->p25_cc_freq (see below) */
    uint8_t takes_gfsk;     /* its modulation column takes gfsk */
    uint8_t simplex;        /* a simplex digital type (issue #890): modulation empty or auto only */
    uint8_t family;         /* trunk_scan_conventional_family */
    uint8_t carrier;        /* trunk_scan_carrier_owner */
} trunk_scan_type_axes;

/* Single home for the type axes, so a new target type is classified in one place instead of in every `type == A ||
 * type == B` chain: one row per type, at its enum value, every axis a row leaves out 0 (no, no family, the shared
 * carrier). Types are appended, never renumbered, so a type appended without its row (DSD_TRUNK_SCAN_TARGET_LAST moved
 * past the table) fails the build at the assert below rather than silently inherit whichever answer a chain happened
 * to fall through to. A row deleted from the middle reads as zeros: no class (mode INHERIT, which ENGINE_TRUNK_SCAN
 * checks every type against) and no family.
 *
 * NXDN trunking reads and writes p25_cc_freq the same way P25 does (anchors_p25_cc); DMR trunking keeps it at 0 and
 * uses trunk_cc_freq alone, which is what stops a stray NXDN element from moving a DMR target's control channel. */
static const trunk_scan_type_axes k_trunk_scan_type_axes[] = {
    [DSD_TRUNK_SCAN_TARGET_P25_TRUNK] = {.mode = DSD_SCAN_MODE_P25,
                                         .p25_class = 1,
                                         .anchors_p25_cc = 1,
                                         .carrier = TRUNK_SCAN_CARRIER_P25_SM},
    [DSD_TRUNK_SCAN_TARGET_DMR_TRUNK] = {.mode = DSD_SCAN_MODE_DMR,
                                         .takes_gfsk = 1,
                                         .carrier = TRUNK_SCAN_CARRIER_DMR_SM},
    [DSD_TRUNK_SCAN_TARGET_DMR_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_DMR,
                                                .conventional = 1,
                                                .takes_gfsk = 1,
                                                .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_DMR},
    [DSD_TRUNK_SCAN_TARGET_NXDN_TRUNK] = {.mode = DSD_SCAN_MODE_NXDN96,
                                          .nxdn_trunk = 1,
                                          .anchors_p25_cc = 1,
                                          .takes_gfsk = 1},
    [DSD_TRUNK_SCAN_TARGET_NXDN_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_NXDN96,
                                                 .conventional = 1,
                                                 .takes_gfsk = 1,
                                                 .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_NXDN},
    [DSD_TRUNK_SCAN_TARGET_NXDN48_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_NXDN48,
                                                   .conventional = 1,
                                                   .takes_gfsk = 1,
                                                   .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_NXDN},
    [DSD_TRUNK_SCAN_TARGET_NXDN48_TRUNK] = {.mode = DSD_SCAN_MODE_NXDN48,
                                            .nxdn_trunk = 1,
                                            .anchors_p25_cc = 1,
                                            .takes_gfsk = 1},
    [DSD_TRUNK_SCAN_TARGET_P25_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_P25,
                                                .conventional = 1,
                                                .p25_class = 1,
                                                .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_P25},
    [DSD_TRUNK_SCAN_TARGET_NFM_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_NFM, .conventional = 1},
    [DSD_TRUNK_SCAN_TARGET_AM_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_AM, .conventional = 1},
    [DSD_TRUNK_SCAN_TARGET_YSF_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_YSF,
                                                .conventional = 1,
                                                .simplex = 1,
                                                .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_YSF},
    [DSD_TRUNK_SCAN_TARGET_DSTAR_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_DSTAR,
                                                  .conventional = 1,
                                                  .simplex = 1,
                                                  .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_DSTAR},
    [DSD_TRUNK_SCAN_TARGET_DPMR_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_DPMR,
                                                 .conventional = 1,
                                                 .simplex = 1,
                                                 .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_DPMR},
    [DSD_TRUNK_SCAN_TARGET_M17_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_M17,
                                                .conventional = 1,
                                                .simplex = 1,
                                                .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_M17},
    [DSD_TRUNK_SCAN_TARGET_TETRA_DMO_CONVENTIONAL] = {.mode = DSD_SCAN_MODE_TETRA_DMO,
                                                      .conventional = 1,
                                                      .simplex = 1,
                                                      .family = TRUNK_SCAN_CONVENTIONAL_FAMILY_TETRA_DMO},
};

_Static_assert(sizeof(k_trunk_scan_type_axes) / sizeof(k_trunk_scan_type_axes[0])
                   == (size_t)DSD_TRUNK_SCAN_TARGET_LAST + 1U,
               "every trunk scan target type needs its row of axes");

/* The axes of @p type; a value no row can have is in no class, conventional or trunked. */
static const trunk_scan_type_axes*
trunk_scan_type_axes_of(dsd_trunk_scan_target_type type) {
    static const trunk_scan_type_axes none = {.mode = DSD_SCAN_MODE_INHERIT};
    return (unsigned)type <= (unsigned)DSD_TRUNK_SCAN_TARGET_LAST ? &k_trunk_scan_type_axes[type] : &none;
}

static int
trunk_scan_type_is_conventional(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->conventional;
}

static int
trunk_scan_target_is_trunked(dsd_trunk_scan_target_type type) {
    return !trunk_scan_type_is_conventional(type);
}

static int
trunk_scan_type_is_p25_class(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->p25_class;
}

static int
trunk_scan_type_is_nxdn_trunk(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->nxdn_trunk;
}

static int
trunk_scan_type_anchors_p25_cc_freq(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->anchors_p25_cc;
}

/* The types whose modulation column takes gfsk: the four-level GFSK family, DMR and NXDN at either rate. The P25 class
 * takes c4fm and cqpsk instead; an analog type takes none, and the simplex digital types only auto. */
static int
trunk_scan_type_takes_gfsk(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->takes_gfsk;
}

/* The simplex digital types (issue #890), whose modulation column takes only empty or auto: each has one modulation,
 * its class's own (dsd_scan_mode_auto_rf_mod()). */
static int
trunk_scan_type_is_simplex_digital(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->simplex;
}

static dsd_scan_mode
trunk_scan_target_mode(dsd_trunk_scan_target_type type) {
    return trunk_scan_type_axes_of(type)->mode;
}

typedef struct {
    const char* resolved_path;
    int default_dwell_ms;
    int default_hold_ms;
    int modulation_idx;
    int rtl_gain_idx;
    int keys_hex_idx;
    int keys_dec_idx;
    int single_key_hex_idx;
    int single_key_dec_idx;
    int p25_bandplan_idx;
    int options_idx;
    int label_idx;
    size_t header_fields; /* columns the header names */
    unsigned int row;
    char* err;
    size_t err_sz;
} dsd_trunk_scan_row_parse;

/* An analog target (issue #526): no frames, keys, talkgroups or symbol clock; its carrier is its activity. */
static int
trunk_scan_type_is_analog(dsd_trunk_scan_target_type type) {
    return dsd_scan_mode_is_analog(trunk_scan_target_mode(type));
}

static int
trunk_scan_type_is_tetra(dsd_trunk_scan_target_type type) {
    return type == DSD_TRUNK_SCAN_TARGET_TETRA_DMO_CONVENTIONAL;
}

/* Why the scan cannot visit TETRA DMO target @p type at DSP rate @p rate_hz, judged prospectively (issue #890,
 * dsd_engine_scan_tetra_row_check(): the input, --tetra-uplink, the channel filter and the rate); OK for any other type.
 * The same for every TETRA DMO target of the session. */
static dsd_engine_tetra_row
trunk_scan_type_tetra_skip(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_target_type type, int rate_hz) {
    return trunk_scan_type_is_tetra(type) ? dsd_engine_scan_tetra_row_check(opts, state, rate_hz, 0)
                                          : DSD_ENGINE_TETRA_ROW_OK;
}

/* The type column's spellings, exact case, in the order a diagnostic lists them. */
static const struct {
    const char* name;
    dsd_trunk_scan_target_type type;
} k_trunk_scan_types[] = {
    {"p25-trunk", DSD_TRUNK_SCAN_TARGET_P25_TRUNK},
    {"p25-conventional", DSD_TRUNK_SCAN_TARGET_P25_CONVENTIONAL},
    {"dmr-trunk", DSD_TRUNK_SCAN_TARGET_DMR_TRUNK},
    {"dmr-conventional", DSD_TRUNK_SCAN_TARGET_DMR_CONVENTIONAL},
    {"nxdn-trunk", DSD_TRUNK_SCAN_TARGET_NXDN_TRUNK},
    {"nxdn-conventional", DSD_TRUNK_SCAN_TARGET_NXDN_CONVENTIONAL},
    {"nxdn48-conventional", DSD_TRUNK_SCAN_TARGET_NXDN48_CONVENTIONAL},
    {"nxdn48-trunk", DSD_TRUNK_SCAN_TARGET_NXDN48_TRUNK},
    {"nfm-conventional", DSD_TRUNK_SCAN_TARGET_NFM_CONVENTIONAL},
    {"am-conventional", DSD_TRUNK_SCAN_TARGET_AM_CONVENTIONAL},
    {"ysf-conventional", DSD_TRUNK_SCAN_TARGET_YSF_CONVENTIONAL},
    {"dstar-conventional", DSD_TRUNK_SCAN_TARGET_DSTAR_CONVENTIONAL},
    {"dpmr-conventional", DSD_TRUNK_SCAN_TARGET_DPMR_CONVENTIONAL},
    {"m17-conventional", DSD_TRUNK_SCAN_TARGET_M17_CONVENTIONAL},
    {"tetra-dmo-conventional", DSD_TRUNK_SCAN_TARGET_TETRA_DMO_CONVENTIONAL},
};

const char*
dsd_trunk_scan_target_type_name(dsd_trunk_scan_target_type type) {
    for (size_t i = 0; i < sizeof(k_trunk_scan_types) / sizeof(k_trunk_scan_types[0]); i++) {
        if (k_trunk_scan_types[i].type == type) {
            return k_trunk_scan_types[i].name;
        }
    }
    return "";
}

static int
scan_parse_type(const char* s, dsd_trunk_scan_target_type* out) {
    if (!s || !out) {
        return -1;
    }
    for (size_t i = 0; i < sizeof(k_trunk_scan_types) / sizeof(k_trunk_scan_types[0]); i++) {
        if (strcmp(s, k_trunk_scan_types[i].name) == 0) {
            *out = k_trunk_scan_types[i].type;
            return 0;
        }
    }
    return -1;
}

/* The one target type that carries the analog class @p s names ("nfm" or "am", or one of the analog FM aliases, which
 * are never accepted and point at nfm): "nfm-conventional" or "am-conventional". NULL for anything else. */
static const char*
scan_type_analog_hint(const char* s) {
    dsd_scan_mode mode = DSD_SCAN_MODE_INHERIT;
    const char* alias = dsd_scan_mode_alias_hint(s);
    if ((alias ? dsd_scan_mode_parse(alias, &mode) : dsd_scan_mode_parse(s, &mode)) != 0
        || !dsd_scan_mode_is_analog(mode)) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(k_trunk_scan_types) / sizeof(k_trunk_scan_types[0]); i++) {
        if (trunk_scan_target_mode(k_trunk_scan_types[i].type) == mode) {
            return k_trunk_scan_types[i].name;
        }
    }
    return NULL;
}

/* The most of an unknown type cell a diagnostic repeats. */
#define TRUNK_SCAN_TYPE_ECHO_MAX 48U

/* A type spelled `<family>-trunk` for a family that has only a conventional type: an analog class (told why it does
 * not exist) or a simplex digital family (issue #890), each pointed at its conventional type. Returns 1 when it said
 * so. */
static int
scan_report_trunked_type(const dsd_trunk_scan_row_parse* parse, const char* type_s) {
    const char* dash = strrchr(type_s, '-');
    char head[32] = "";
    if (!dash || strcmp(dash, "-trunk") != 0 || (size_t)(dash - type_s) >= sizeof head || dash == type_s) {
        return 0;
    }
    DSD_MEMCPY(head, type_s, (size_t)(dash - type_s));
    head[dash - type_s] = '\0';
    const char* analog = scan_type_analog_hint(head);
    if (analog) {
        scan_set_error(parse->err, parse->err_sz, "row %u: analog targets are conventional only (use %s)", parse->row,
                       analog);
        return 1;
    }
    char conventional[48];
    DSD_SNPRINTF(conventional, sizeof conventional, "%s-conventional", head);
    dsd_trunk_scan_target_type named = DSD_TRUNK_SCAN_TARGET_P25_TRUNK;
    if (scan_parse_type(conventional, &named) != 0 || !trunk_scan_type_is_simplex_digital(named)) {
        return 0;
    }
    scan_set_error(parse->err, parse->err_sz, "row %u: %s targets are conventional only (use %s)", parse->row, head,
                   conventional);
    return 1;
}

/* Every type column spelling, in the order a diagnostic lists them ("p25-trunk, ..., m17-conventional or
 * tetra-dmo-conventional"), into @p names. */
static void
scan_type_names_list(char* names, size_t size) {
    size_t used = 0;
    names[0] = '\0';
    const size_t count = sizeof(k_trunk_scan_types) / sizeof(k_trunk_scan_types[0]);
    for (size_t i = 0; i < count && used < size; i++) {
        const char* separator = i == 0 ? "" : (i + 1 == count ? " or " : ", ");
        const int n = DSD_SNPRINTF(names + used, size - used, "%s%s", separator, k_trunk_scan_types[i].name);
        if (n < 0) {
            break;
        }
        used += (size_t)n;
    }
}

/* An unknown type column. A spelling that names an analog class is pointed at the one type that carries
 * it, and a trunked spelling of a conventional-only family is told why it does not exist; anything else gets the
 * accepted list. */
static void
scan_report_invalid_type(const dsd_trunk_scan_row_parse* parse, const char* type_s) {
    if (scan_report_trunked_type(parse, type_s)) {
        return;
    }
    const char* hint = scan_type_analog_hint(type_s);
    if (hint) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid target type '%s' (use %s)", parse->row, type_s,
                       hint);
        return;
    }
    /* The whole list, every type named (issue #890: fifteen spellings, 258 bytes). */
    char names[384];
    scan_type_names_list(names, sizeof names);
    /* The cell is echoed up to TRUNK_SCAN_TYPE_ECHO_MAX bytes, so a long one cannot push the list it is told to choose
       from out of the message (DSD_TRUNK_SCAN_ROW_ERROR_MAX holds the longest). */
    const size_t len = strlen(type_s);
    const int shown = (int)(len > TRUNK_SCAN_TYPE_ECHO_MAX ? TRUNK_SCAN_TYPE_ECHO_MAX : len);
    scan_set_error(parse->err, parse->err_sz, "row %u has invalid target type '%.*s%s'; expected %s", parse->row, shown,
                   type_s, len > TRUNK_SCAN_TYPE_ECHO_MAX ? "..." : "", names);
}

void
dsd_trunk_scan_csv_line_end(char* line) {
    if (line != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
    }
}

int
dsd_trunk_scan_split_csv_fields(char* line, char** fields, size_t max_fields, size_t* out_count) {
    if (!line || !fields || max_fields == 0 || !out_count) {
        return -1;
    }
    char* p = line;
    size_t count = 0;
    for (;;) {
        if (count >= max_fields) {
            return -1;
        }
        fields[count++] = p;
        char* comma = NULL;
        int in_quote = 0;
        for (char* q = p; *q; q++) {
            if (*q == '"') {
                in_quote = !in_quote;
            } else if (*q == ',' && !in_quote) {
                comma = q;
                break;
            }
        }
        if (!comma) {
            break;
        }
        *comma = '\0';
        p = comma + 1;
    }
    *out_count = count;
    return 0;
}

static int
scan_has_duplicate_id(const dsd_trunk_scan_target_list* list, const char* id) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->targets[i].id, id) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
scan_has_duplicate_type_freq(const dsd_trunk_scan_target_list* list, dsd_trunk_scan_target_type type,
                             uint32_t frequency_hz) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->targets[i].type == type && list->targets[i].frequency_hz == frequency_hz) {
            return 1;
        }
    }
    return 0;
}

static const char*
scan_optional_field(char** fields, size_t field_count, int idx) {
    if (idx < 0 || (size_t)idx >= field_count) {
        return "";
    }
    return scan_unquote(fields[idx]);
}

static int
scan_parse_modulation(const char* s, dsd_trunk_scan_target_type type, dsd_trunk_scan_modulation* out) {
    if (!s || !out) {
        return -1;
    }
    *out = DSD_TRUNK_SCAN_MODULATION_UNSET;
    if (s[0] == '\0') {
        return 0;
    }
    if (strcmp(s, "auto") == 0) {
        *out = DSD_TRUNK_SCAN_MODULATION_AUTO;
        return 0;
    }
    if (strcmp(s, "c4fm") == 0 && trunk_scan_type_is_p25_class(type)) {
        *out = DSD_TRUNK_SCAN_MODULATION_C4FM;
        return 0;
    }
    if (strcmp(s, "cqpsk") == 0 && trunk_scan_type_is_p25_class(type)) {
        *out = DSD_TRUNK_SCAN_MODULATION_CQPSK;
        return 0;
    }
    if (strcmp(s, "gfsk") == 0 && trunk_scan_type_takes_gfsk(type)) {
        *out = DSD_TRUNK_SCAN_MODULATION_GFSK;
        return 0;
    }
    return -1;
}

static int
scan_parse_rtl_gain_field(const char* s, dsd_trunk_scan_target* target) {
    if (!target) {
        return -1;
    }
    target->rtl_gain_is_set = 0;
    target->rtl_gain_db = 0;
    if (!s || s[0] == '\0') {
        return 0;
    }
    if (strcmp(s, "auto") == 0) {
        target->rtl_gain_is_set = 1;
        return 0;
    }
    uint32_t parsed = 0;
    if (scan_parse_u32_decimal(s, 0U, 49U, &parsed) != 0) {
        return -1;
    }
    target->rtl_gain_is_set = 1;
    target->rtl_gain_db = (int)parsed;
    return 0;
}

static int
scan_parse_target_base_fields(char** fields, const dsd_trunk_scan_target_list* parsed,
                              const dsd_trunk_scan_row_parse* parse, dsd_trunk_scan_target* target,
                              const char** out_chan_csv, const char** out_dwell_s, const char** out_hold_s) {
    const char* id = scan_unquote(fields[0]);
    if (id[0] == '\0' || strlen(id) >= sizeof(parsed->targets[0].id)) {
        scan_set_error(parse->err, parse->err_sz, "row %u has an empty or too-long id", parse->row);
        return -1;
    }
    /* The id names the target to the frontends: Qt and JSON carry it as text and hand it back for put back, and only
       valid UTF-8 survives that byte for byte. */
    if (!dsd_utf8_is_valid(id)) {
        scan_set_error(parse->err, parse->err_sz, "row %u has an id that is not valid UTF-8", parse->row);
        return -1;
    }
    if (scan_has_duplicate_id(parsed, id)) {
        if (dsd_cli_value_is_printable(id)) {
            scan_set_error(parse->err, parse->err_sz, "row %u duplicates trunk scan target id '%s'", parse->row, id);
        } else {
            scan_set_error(parse->err, parse->err_sz, "row %u duplicates the id of an earlier trunk scan target",
                           parse->row);
        }
        return -1;
    }

    DSD_SNPRINTF(target->id, sizeof target->id, "%s", id);
    const char* type_s = scan_unquote(fields[1]);
    if (scan_parse_type(type_s, &target->type) != 0) {
        scan_report_invalid_type(parse, type_s);
        return -1;
    }

    const char* freq_s = scan_unquote(fields[2]);
    if (scan_parse_u32_decimal(freq_s, 1U, DSD_TRUNK_SCAN_MAX_FREQUENCY_HZ, &target->frequency_hz) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid frequency_hz '%s'", parse->row, freq_s);
        return -1;
    }

    *out_chan_csv = scan_unquote(fields[3]);
    *out_dwell_s = scan_unquote(fields[4]);
    *out_hold_s = scan_unquote(fields[5]);
    return 0;
}

static int
scan_parse_target_overrides(dsd_trunk_scan_target* target, const dsd_trunk_scan_row_parse* parse,
                            const char* modulation_s, const char* rtl_gain_s) {
    if (trunk_scan_type_is_analog(target->type) && modulation_s[0] != '\0') {
        scan_set_error(parse->err, parse->err_sz, "row %u: an analog target takes no modulation", parse->row);
        return -1;
    }
    /* One modulation per simplex class (issue #890): auto names it; anything else is a setting the class lacks. The
       cell is echoed as an unknown type's is (TRUNK_SCAN_TYPE_ECHO_MAX). */
    if (trunk_scan_type_is_simplex_digital(target->type) && modulation_s[0] != '\0'
        && strcmp(modulation_s, "auto") != 0) {
        const size_t len = strlen(modulation_s);
        const int shown = (int)(len > TRUNK_SCAN_TYPE_ECHO_MAX ? TRUNK_SCAN_TYPE_ECHO_MAX : len);
        scan_set_error(parse->err, parse->err_sz,
                       "row %u has modulation '%.*s%s'; %s targets take only auto or an empty cell", parse->row, shown,
                       modulation_s, len > TRUNK_SCAN_TYPE_ECHO_MAX ? "..." : "",
                       dsd_trunk_scan_target_type_name(target->type));
        return -1;
    }
    if (scan_parse_modulation(modulation_s, target->type, &target->modulation) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid modulation '%s'", parse->row, modulation_s);
        return -1;
    }
    if (scan_parse_rtl_gain_field(rtl_gain_s, target) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid rtl_gain '%s'", parse->row, rtl_gain_s);
        return -1;
    }
    return 0;
}

static int
scan_target_list_reserve(dsd_trunk_scan_target_list* list, size_t needed) {
    if (needed <= list->capacity) {
        return 0;
    }
    size_t capacity = list->capacity > 0 ? list->capacity : 32;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(dsd_trunk_scan_target)) {
        return -1;
    }
    dsd_trunk_scan_target* targets = (dsd_trunk_scan_target*)calloc(capacity, sizeof *targets);
    if (!targets) {
        return -1;
    }
    /* Targets contain only fixed-size inline data. Move the populated structs,
     * wipe the now-duplicate key metadata, and publish the new allocation last. */
    dsd_trunk_scan_target* const old_targets = list->targets;
    const size_t old_capacity = list->capacity;
    if (old_targets != NULL && list->count > 0U) {
        DSD_MEMCPY(targets, old_targets, list->count * sizeof(*targets));
    }
    if (old_targets != NULL) {
        const size_t wipe_count = list->count < old_capacity ? list->count : old_capacity;
        for (size_t i = 0U; i < wipe_count; i++) {
            DSD_SECURE_ZERO(&old_targets[i].single_key_scalars, sizeof(old_targets[i].single_key_scalars));
        }
        free(old_targets);
    }
    list->targets = targets;
    list->capacity = capacity;
    return 0;
}

/*
 * Resolve the row's file references -- the trunking channel map and the per-row key CSVs -- against
 * the directory holding the target CSV itself, so a target list stays relocatable as a unit.
 */
static int
scan_parse_target_paths(dsd_trunk_scan_target* target, const dsd_trunk_scan_row_parse* parse, const char* chan_csv,
                        const char* keys_hex_s, const char* keys_dec_s, const char* p25_bandplan_s) {
    if (p25_bandplan_s[0] != '\0') {
        if (trunk_scan_type_is_conventional(target->type)) {
            scan_set_error(parse->err, parse->err_sz, "row %u sets p25_bandplan_csv for a conventional target",
                           parse->row);
            return -1;
        }
        if (dsd_path_resolve_relative_to_file(parse->resolved_path, p25_bandplan_s, target->p25_bandplan_csv,
                                              sizeof target->p25_bandplan_csv)
            != 0) {
            scan_set_error(parse->err, parse->err_sz, "row %u p25_bandplan_csv path is too long or invalid",
                           parse->row);
            return -1;
        }
    }
    if (chan_csv[0] != '\0') {
        if (trunk_scan_type_is_conventional(target->type)) {
            scan_set_error(parse->err, parse->err_sz, "row %u sets chan_csv for a conventional target", parse->row);
            return -1;
        }
        if (dsd_path_resolve_relative_to_file(parse->resolved_path, chan_csv, target->chan_csv, sizeof target->chan_csv)
            != 0) {
            scan_set_error(parse->err, parse->err_sz, "row %u chan_csv path is too long or invalid", parse->row);
            return -1;
        }
    }
    if (keys_hex_s[0] != '\0'
        && dsd_path_resolve_relative_to_file(parse->resolved_path, keys_hex_s, target->keys_hex_csv,
                                             sizeof target->keys_hex_csv)
               != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u keys_hex_csv path is too long or invalid", parse->row);
        return -1;
    }
    if (keys_dec_s[0] != '\0'
        && dsd_path_resolve_relative_to_file(parse->resolved_path, keys_dec_s, target->keys_dec_csv,
                                             sizeof target->keys_dec_csv)
               != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u keys_dec_csv path is too long or invalid", parse->row);
        return -1;
    }
    return 0;
}

static int
scan_validate_target_key_sources(const dsd_trunk_scan_row_parse* parse, const char* keys_hex_s, const char* keys_dec_s,
                                 const char* single_hex_s, const char* single_dec_s) {
    const int have_files = keys_hex_s[0] != '\0' || keys_dec_s[0] != '\0';
    const int have_direct = single_hex_s[0] != '\0' || single_dec_s[0] != '\0';
    if (have_files && have_direct) {
        scan_set_error(parse->err, parse->err_sz, "row %u combines direct keys with keys_hex_csv/keys_dec_csv",
                       parse->row);
        return -1;
    }
    return 0;
}

static int
scan_parse_target_direct_keys(dsd_trunk_scan_target* target, const dsd_trunk_scan_row_parse* parse,
                              const char* single_hex_s, const char* single_dec_s) {
    if (single_hex_s[0] == '\0' && single_dec_s[0] == '\0') {
        return 0;
    }

    dsd_key_set direct;
    DSD_MEMSET(&direct, 0, sizeof(direct));
    const dsd_key_direct_result rc = dsd_key_set_load_direct(&direct, single_hex_s[0] != '\0' ? single_hex_s : NULL,
                                                             single_dec_s[0] != '\0' ? single_dec_s : NULL);
    if (rc != DSD_KEY_DIRECT_OK) {
        const char* field = "single_key_dec/single_key_hex";
        if (rc == DSD_KEY_DIRECT_INVALID_DEC) {
            field = "single_key_dec";
        } else if (rc == DSD_KEY_DIRECT_INVALID_HEX) {
            field = "single_key_hex";
        }
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid %s value", parse->row, field);
        return -1;
    }
    target->single_key_scalars = direct.scalars;
    target->single_keys_present = 1U;
    dsd_key_set_free(&direct);
    return 0;
}

static int
scan_copy_target_key_path(char* dest, size_t capacity, const char* resolved) {
    if (strlen(resolved) >= capacity) {
        return -1;
    }
    DSD_SNPRINTF(dest, capacity, "%s", resolved);
    return 0;
}

/*
 * A row with an `options` cell hands every key cell to the scoped-options merge, which
 * validates, resolves and materializes them once; the legacy key-cell parsers are skipped
 * for that row so nothing is derived twice or overwritten.
 */
static int
scan_parse_target_options(dsd_trunk_scan_target* target, const char* text, int wrapped, char** fields, size_t count,
                          const dsd_trunk_scan_row_parse* parse) {
    dsd_scan_options options = {0};
    char error[192] = "invalid row options";
    /* A cell that was wrapped in double quotes may be a spreadsheet's quoting (dsd_scan_options_parse_cell()). */
    int rc = dsd_scan_options_parse_cell(text, wrapped ? text : NULL, strlen(text),
                                         (unsigned int)trunk_scan_target_mode(target->type),
                                         trunk_scan_type_is_conventional(target->type), &options, error, sizeof(error));
    if (!rc) {
        rc = dsd_scan_options_merge_keys(&options, scan_optional_field(fields, count, parse->keys_hex_idx),
                                         scan_optional_field(fields, count, parse->keys_dec_idx),
                                         scan_optional_field(fields, count, parse->single_key_hex_idx),
                                         scan_optional_field(fields, count, parse->single_key_dec_idx), error,
                                         sizeof(error));
    }
    if (!rc) {
        rc = dsd_scan_options_resolve(&options, parse->resolved_path, error, sizeof(error));
    }
    if (!rc
        && (scan_copy_target_key_path(target->keys_hex_csv, sizeof(target->keys_hex_csv), options.hex_file)
            || scan_copy_target_key_path(target->keys_dec_csv, sizeof(target->keys_dec_csv), options.dec_file))) {
        rc = -1;
        DSD_SNPRINTF(error, sizeof(error), "%s", "keys_hex_csv/keys_dec_csv: path too long");
    }
    if (!rc) {
        dsd_key_set keys = {0};
        (void)dsd_scan_options_keys(&options, &keys);
        target->single_key_scalars = keys.scalars;
        target->single_keys_present = keys.present;
        dsd_key_set_free(&keys);
        target->row_options = options.values;
    }
    DSD_SECURE_ZERO(&options, sizeof(options));
    if (rc) {
        scan_set_error(parse->err, parse->err_sz, "row %u: %s", parse->row, error);
    }
    return rc;
}

/* A target whose class takes no key columns refuses one that would load material for it; the cell itself never reaches
 * the diagnostic. An analog target decrypts nothing, and so (issue #890 key matrix, dsd_scan_mode_key_capability()) do
 * D-STAR, YSF and TETRA DMO; an M17 target takes the session's keys; a dPMR target takes its scrambler key in its
 * options cell (-R) alone: no key file, and no single key column, which loads no scrambler key. */
static int
scan_reject_unkeyed_key_columns(const dsd_trunk_scan_target* target, char** fields, size_t count,
                                const dsd_trunk_scan_row_parse* parse) {
    const dsd_scan_mode mode = trunk_scan_target_mode(target->type);
    const char* why = dsd_scan_mode_key_refusal(mode);
    if (why == NULL) {
        return 0;
    }
    const int columns[] = {parse->keys_hex_idx, parse->keys_dec_idx, parse->single_key_hex_idx,
                           parse->single_key_dec_idx};
    for (size_t i = 0; i < sizeof(columns) / sizeof(columns[0]); i++) {
        if (scan_optional_field(fields, count, columns[i])[0] == '\0') {
            continue;
        }
        if (trunk_scan_type_is_analog(target->type)) {
            scan_set_error(parse->err, parse->err_sz, "row %u: key columns are not supported for an analog target",
                           parse->row);
        } else {
            scan_set_error(parse->err, parse->err_sz, "row %u: key columns are not supported for a %s target: %s",
                           parse->row, dsd_trunk_scan_target_type_name(target->type), why);
        }
        return -1;
    }
    return 0;
}

/*
 * Non-secret path work for one row. A row with an `options` cell hands its key cells to
 * the scoped-options merge later (scan_parse_target_secrets), so only the legacy row
 * validates and resolves them here.
 */
static int
scan_parse_target_key_paths(dsd_trunk_scan_target* target, char** fields, size_t count,
                            const dsd_trunk_scan_row_parse* parse, const char* chan_csv, int have_options) {
    if (scan_reject_unkeyed_key_columns(target, fields, count, parse) != 0) {
        return -1;
    }
    const char* keys_hex_s = have_options ? "" : scan_optional_field(fields, count, parse->keys_hex_idx);
    const char* keys_dec_s = have_options ? "" : scan_optional_field(fields, count, parse->keys_dec_idx);
    const char* single_hex_s = scan_optional_field(fields, count, parse->single_key_hex_idx);
    const char* single_dec_s = scan_optional_field(fields, count, parse->single_key_dec_idx);
    const char* p25_bandplan_s = scan_optional_field(fields, count, parse->p25_bandplan_idx);
    if (!have_options
        && scan_validate_target_key_sources(parse, keys_hex_s, keys_dec_s, single_hex_s, single_dec_s) != 0) {
        return -1;
    }
    return scan_parse_target_paths(target, parse, chan_csv, keys_hex_s, keys_dec_s, p25_bandplan_s);
}

/* Secrets are parsed after every fallible non-secret row check. Once accepted, the
 * list owns the only surviving copy. */
static int
scan_parse_target_secrets(dsd_trunk_scan_target* target, char** fields, size_t count,
                          const dsd_trunk_scan_row_parse* parse, const char* options_s, int options_wrapped) {
    if (options_s[0] != '\0') {
        return scan_parse_target_options(target, options_s, options_wrapped, fields, count, parse);
    }
    return scan_parse_target_direct_keys(target, parse, scan_optional_field(fields, count, parse->single_key_hex_idx),
                                         scan_optional_field(fields, count, parse->single_key_dec_idx));
}

/* A tone list written with commas (issue #527): an unquoted options cell ends at the first one, so the entries after
 * it would be read as the next column's value, or dropped past the header. The row is refused with the hint instead,
 * before that column's own check can blame something else; neither the cell nor the field is echoed. The field is read
 * raw: unquoting it here would unquote it twice for the column that reads it later. */
static int
scan_check_options_split(const dsd_trunk_scan_row_parse* parse, char** fields, size_t count, const char* options_s) {
    if (options_s[0] == '\0' || parse->options_idx < 0) {
        return 0;
    }
    const size_t next = (size_t)parse->options_idx + 1U;
    char error[96] = "";
    if (next >= count
        || !dsd_scan_options_tone_list_split(options_s, fields[next], next >= parse->header_fields, error,
                                             sizeof(error))) {
        return 0;
    }
    scan_set_error(parse->err, parse->err_sz, "row %u: %s", parse->row, error);
    return -1;
}

/* Whether field @p idx is wrapped in double quotes, which scan_optional_field() strips: the options cell may then be a
   spreadsheet's quoting (dsd_scan_options_parse_cell()). */
static int
scan_field_wrapped(char** fields, size_t count, int idx) {
    if (idx < 0 || (size_t)idx >= count) {
        return 0;
    }
    const char* cell = scan_trim(fields[idx]);
    const size_t length = strlen(cell);
    return length >= 2 && cell[0] == '"' && cell[length - 1] == '"';
}

/* A spreadsheet saves a cell that holds a double quote wrapped in double quotes, each quote inside doubled (RFC 4180):
   `"Tower ""A"""`. Read in place as the spreadsheet meant it, each doubled quote as one, when the cell was wrapped and
   every quote inside it is doubled -- the rule the options cell reads such quoting by
   (dsd_scan_options_cell_csv_quoted()); any other cell is left as it is. */
static void
scan_csv_unescape_doubled_quotes(char* text) {
    const char* p = text;
    while (*p) {
        if (*p != '"') {
            p++;
        } else if (p[1] == '"') {
            p += 2;
        } else {
            return;
        }
    }
    char* w = text;
    const char* r = text;
    while (*r) {
        *w++ = *r;
        /* A doubled quote is written once. */
        r += *r == '"' ? 2 : 1;
    }
    *w = '\0';
}

/* The optional `label` column (issue #782): free text that names the channel while parked here, never an error. */
static void
scan_parse_target_label(dsd_trunk_scan_target* target, char** fields, size_t count, int idx) {
    if (idx < 0 || (size_t)idx >= count) {
        target->label[0] = '\0';
        return;
    }
    const int wrapped = scan_field_wrapped(fields, count, idx);
    char* cell = scan_unquote(fields[idx]);
    if (wrapped) {
        scan_csv_unescape_doubled_quotes(cell);
    }
    dsd_channel_label_sanitize(cell, target->label, sizeof target->label);
}

static int
scan_parse_target_row(char* line, dsd_trunk_scan_target_list* parsed, const dsd_trunk_scan_row_parse* parse) {
    char* fields[DSD_TRUNK_SCAN_MAX_CSV_FIELDS] = {0};
    size_t field_count = 0;
    if (dsd_trunk_scan_split_csv_fields(line, fields, DSD_TRUNK_SCAN_MAX_CSV_FIELDS, &field_count) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has too many CSV fields", parse->row);
        return -1;
    }
    if (field_count < DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS) {
        scan_set_error(parse->err, parse->err_sz, "row %u must contain at least 7 CSV fields", parse->row);
        return -1;
    }

    const char* modulation_s = scan_optional_field(fields, field_count, parse->modulation_idx);
    const char* rtl_gain_s = scan_optional_field(fields, field_count, parse->rtl_gain_idx);
    const int options_wrapped = scan_field_wrapped(fields, field_count, parse->options_idx);
    const char* options_s = scan_optional_field(fields, field_count, parse->options_idx);

    dsd_trunk_scan_target target;
    DSD_MEMSET(&target, 0, sizeof(target));
    const char* chan_csv = "";
    const char* dwell_s = "";
    const char* hold_s = "";
    if (scan_parse_target_base_fields(fields, parsed, parse, &target, &chan_csv, &dwell_s, &hold_s) != 0
        || scan_check_options_split(parse, fields, field_count, options_s) != 0
        || scan_parse_target_overrides(&target, parse, modulation_s, rtl_gain_s) != 0) {
        return -1;
    }
    if (scan_has_duplicate_type_freq(parsed, target.type, target.frequency_hz)) {
        scan_set_error(parse->err, parse->err_sz, "row %u duplicates target type/frequency", parse->row);
        return -1;
    }
    if (scan_parse_target_key_paths(&target, fields, field_count, parse, chan_csv, options_s[0] != '\0') != 0) {
        return -1;
    }
    target.csv_row = parse->row;
    scan_parse_target_label(&target, fields, field_count, parse->label_idx);
    target.dwell_is_set = dwell_s[0] != '\0';
    target.activity_hold_is_set = hold_s[0] != '\0';
    if (scan_parse_ms_field(dwell_s, parse->default_dwell_ms, &target.dwell_ms) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid dwell_ms '%s'", parse->row, dwell_s);
        return -1;
    }
    if (scan_parse_ms_field(hold_s, parse->default_hold_ms, &target.activity_hold_ms) != 0) {
        scan_set_error(parse->err, parse->err_sz, "row %u has invalid activity_hold_ms '%s'", parse->row, hold_s);
        return -1;
    }

    if (parsed->count >= dsd_trunk_scan_max_targets()) {
        scan_set_error(parse->err, parse->err_sz,
                       "row %u exceeds the trunk scan target budget: each target reserves %zu KB of "
                       "decoder state, so %zu targets is the most that fits in %d MB",
                       parse->row, sizeof(dsd_trunk_scan_target_runtime) / 1024U, dsd_trunk_scan_max_targets(),
                       DSD_TRUNK_SCAN_TARGET_MEMORY_BUDGET_BYTES / (1024 * 1024));
        return -1;
    }
    if (scan_target_list_reserve(parsed, parsed->count + 1) != 0) {
        scan_set_error(parse->err, parse->err_sz, "out of memory loading trunk scan targets");
        return -1;
    }
    if (scan_parse_target_secrets(&target, fields, field_count, parse, options_s, options_wrapped) != 0) {
        DSD_SECURE_ZERO(&target.single_key_scalars, sizeof(target.single_key_scalars));
        return -1;
    }
    parsed->targets[parsed->count++] = target;
    DSD_SECURE_ZERO(&target.single_key_scalars, sizeof(target.single_key_scalars));
    return 0;
}

/* Optional columns are matched by header name, ASCII case-insensitively as the channel-map
 * importer does; naming one twice (including through an alias) rejects the file. */
static int
scan_match_optional_header(dsd_trunk_scan_row_parse* parse, const char* name, size_t index) {
    const struct {
        const char* name;
        int* idx;
    } cols[] = {
        {"modulation", &parse->modulation_idx},         {"rtl_gain", &parse->rtl_gain_idx},
        {"keys_hex_csv", &parse->keys_hex_idx},         {"keys_dec_csv", &parse->keys_dec_idx},
        {"single_key_hex", &parse->single_key_hex_idx}, {"single_key_dec", &parse->single_key_dec_idx},
        {"p25_bandplan_csv", &parse->p25_bandplan_idx}, {"options", &parse->options_idx},
        {"relevant_CLI_switches", &parse->options_idx}, {"label", &parse->label_idx},
    };

    for (size_t k = 0; k < sizeof cols / sizeof cols[0]; k++) {
        if (dsd_strcasecmp(name, cols[k].name) != 0) {
            continue;
        }
        if (*cols[k].idx >= 0) {
            scan_set_error(parse->err, parse->err_sz, "trunk scan target CSV header duplicates '%s'", cols[k].name);
            return -1;
        }
        *cols[k].idx = (int)index;
        return 0;
    }
    return 0;
}

/* @p line past a leading UTF-8 byte order mark, which a spreadsheet's "CSV UTF-8" export starts the file with. */
static char*
scan_skip_utf8_bom(char* line) {
    static const char bom[] = "\xEF\xBB\xBF";
    return strncmp(line, bom, sizeof bom - 1U) == 0 ? line + (sizeof bom - 1U) : line;
}

static int
scan_read_target_csv_header(FILE* fp, char* line, size_t line_sz, dsd_trunk_scan_row_parse* parse) {
    if (!fgets(line, line_sz, fp)) {
        scan_set_error(parse->err, parse->err_sz, "trunk scan target CSV is empty");
        return -1;
    }
    /* Refused as a data row that long is: read as the part that fits, the rest of the line would be read as row 2. */
    if (strchr(line, '\n') == NULL && !feof(fp)) {
        scan_set_error(parse->err, parse->err_sz, "row 1 is too long");
        return -1;
    }
    dsd_trunk_scan_csv_line_end(line);
    char* header = scan_skip_utf8_bom(line);

    char* fields[DSD_TRUNK_SCAN_MAX_CSV_FIELDS] = {0};
    size_t field_count = 0;
    if (dsd_trunk_scan_split_csv_fields(header, fields, DSD_TRUNK_SCAN_MAX_CSV_FIELDS, &field_count) != 0
        || field_count < DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS) {
        scan_set_error(parse->err, parse->err_sz, "trunk scan target CSV header must start with '%s'",
                       k_trunk_scan_csv_header);
        return -1;
    }

    static const char* const required[DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS] = {
        "id", "type", "frequency_hz", "chan_csv", "dwell_ms", "activity_hold_ms", "notes",
    };
    for (size_t i = 0; i < DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS; i++) {
        const char* name = scan_unquote(fields[i]);
        if (strcmp(name, required[i]) != 0) {
            scan_set_error(parse->err, parse->err_sz, "trunk scan target CSV header must start with '%s'",
                           k_trunk_scan_csv_header);
            return -1;
        }
    }

    parse->modulation_idx = -1;
    parse->rtl_gain_idx = -1;
    parse->keys_hex_idx = -1;
    parse->keys_dec_idx = -1;
    parse->single_key_hex_idx = -1;
    parse->single_key_dec_idx = -1;
    parse->p25_bandplan_idx = -1;
    parse->options_idx = -1;
    parse->label_idx = -1;
    parse->header_fields = field_count;
    for (size_t i = DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS; i < field_count; i++) {
        if (scan_match_optional_header(parse, scan_unquote(fields[i]), i) != 0) {
            return -1;
        }
    }
    return 0;
}

static int
scan_target_list_has_rtl_gain_override(const dsd_trunk_scan_target_list* list) {
    if (!list) {
        return 0;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->targets[i].rtl_gain_is_set) {
            return 1;
        }
    }
    return 0;
}

static int
scan_load_target_csv_rows(FILE* fp, char* line, size_t line_sz, dsd_trunk_scan_target_list* parsed,
                          dsd_trunk_scan_row_parse* parse) {
    unsigned int row = 1;
    while (fgets(line, line_sz, fp)) {
        row++;
        if (strchr(line, '\n') == NULL && !feof(fp)) {
            scan_set_error(parse->err, parse->err_sz, "row %u is too long", row);
            return -1;
        }
        dsd_trunk_scan_csv_line_end(line);
        char* trimmed_line = scan_trim(line);
        if (trimmed_line[0] == '\0') {
            continue;
        }

        parse->row = row;
        if (scan_parse_target_row(trimmed_line, parsed, parse) != 0) {
            return -1;
        }
    }
    return 0;
}

int
dsd_trunk_scan_load_targets_csv(const char* path, const dsd_opts* opts, dsd_trunk_scan_target_list* out, char* err,
                                size_t err_sz) {
    dsd_trunk_scan_target_list parsed;
    DSD_MEMSET(&parsed, 0, sizeof(parsed));
    if (!path || path[0] == '\0' || !out) {
        scan_set_error(err, err_sz, "trunk scan target CSV path is required");
        return -1;
    }

    char resolved_path[2048];
    if (dsd_managed_use(path) < 0) {
        scan_set_error(err, err_sz, "trunk scan target CSV '%s' is %s", path, dsd_managed_refusal());
        return -1;
    }
    FILE* fp = dsd_path_fopen_user_read_file(path, resolved_path, sizeof resolved_path);
    if (!fp) {
        scan_set_error(err, err_sz, "failed to open trunk scan target CSV '%s'", path);
        return -1;
    }

    char line[4096];
    dsd_trunk_scan_row_parse parse;
    parse.resolved_path = resolved_path;
    parse.default_dwell_ms =
        scan_default_ms(opts ? opts->trunk_scan_idle_dwell_ms : 0, DSD_TRUNK_SCAN_IDLE_DWELL_DEFAULT_MS);
    parse.default_hold_ms =
        scan_default_ms(opts ? opts->trunk_scan_activity_hold_ms : 0, DSD_TRUNK_SCAN_ACTIVITY_HOLD_DEFAULT_MS);
    parse.err = err;
    parse.err_sz = err_sz;

    if (scan_read_target_csv_header(fp, line, sizeof line, &parse) != 0) {
        DSD_SECURE_ZERO(line, sizeof(line));
        fclose(fp);
        return -1;
    }

    int rows_rc = scan_load_target_csv_rows(fp, line, sizeof line, &parsed, &parse);
    DSD_SECURE_ZERO(line, sizeof(line));
    fclose(fp);
    if (rows_rc != 0) {
        dsd_trunk_scan_target_list_reset(&parsed);
        return -1;
    }
    if (parsed.count == 0) {
        scan_set_error(err, err_sz, "trunk scan target CSV has no targets");
        dsd_trunk_scan_target_list_reset(&parsed);
        return -1;
    }
    *out = parsed;
    parsed.targets = NULL;
    parsed.count = 0U;
    parsed.capacity = 0U;
    return 0;
}

/* --- One target in several lists (issue #697 D1, D2): a row of a later list whose id an earlier list holds is that
   earlier target when every parsed setting is the same, and any difference refuses the lists naming the first column
   that differs. --- */

/* What a refusal names for the direct keys: never their material, only that they differ. */
static const char k_scan_key_columns[] = "the key columns";
/* What it names for a row option no switch of the table names: one no CSV switch sets, or one the table does not know
   yet. */
static const char k_scan_options_column[] = "options column";

/* Whether two resolved companion paths name one file: the same text, or one file by its identity
   (dsd_path_same_file()), so `keys.csv` and `./keys.csv` beside one list file, a link to it and, on Windows, another case
   of its name are one file. When either identity cannot be read the canonical paths compare, and a path that cannot be
   canonicalised either (a file that is missing) compares as its text. */
static int
scan_paths_same(const char* a, const char* b) {
    if (strcmp(a, b) == 0) {
        return 1;
    }
    if (a[0] == '\0' || b[0] == '\0') {
        return 0;
    }
    int same = 0;
    if (dsd_path_same_file(a, b, &same) == 0) {
        return same;
    }
    char canonical_a[4096];
    char canonical_b[4096];
    return dsd_path_canonical(a, canonical_a, sizeof canonical_a) == 0
           && dsd_path_canonical(b, canonical_b, sizeof canonical_b) == 0 && strcmp(canonical_a, canonical_b) == 0;
}

/* Every bit two TETRA air keys differ by, field by field (the struct has padding bytes), with no early exit. */
static unsigned int
scan_tetra_key_diff(const dsd_tetra_air_key* x, const dsd_tetra_air_key* y) {
    unsigned int diff = (unsigned int)(x->loaded ^ y->loaded) | (unsigned int)(x->kind ^ y->kind)
                        | (unsigned int)(x->alg ^ y->alg) | (unsigned int)(x->cc ^ y->cc)
                        | (unsigned int)(x->mcc ^ y->mcc) | (unsigned int)(x->mnc ^ y->mnc)
                        | (unsigned int)(x->la ^ y->la) | (unsigned int)(x->carrier ^ y->carrier);
    for (size_t k = 0; k < sizeof x->key; k++) {
        diff |= (unsigned int)(x->key[k] ^ y->key[k]);
    }
    return diff;
}

static unsigned long long
scan_key_slot_diff(const dsd_key_scalars* x, const dsd_key_scalars* y, size_t slot) {
    return (x->A1[slot] ^ y->A1[slot]) | (x->A2[slot] ^ y->A2[slot]) | (x->A3[slot] ^ y->A3[slot])
           | (x->A4[slot] ^ y->A4[slot]) | (unsigned int)(x->aes_key_loaded[slot] ^ y->aes_key_loaded[slot])
           | (unsigned int)(x->aes_key_segments[slot] ^ y->aes_key_segments[slot])
           | (unsigned int)(x->scalar_key_present[slot] ^ y->scalar_key_present[slot]);
}

/* Whether two rows' direct keys differ. Their presence first; the scalars of two rows that both carry keys in constant
   time: every field of both is read whatever any of them holds, and only the verdict leaves. */
static int
scan_direct_keys_differ(const dsd_trunk_scan_target* a, const dsd_trunk_scan_target* b) {
    if (a->single_keys_present != b->single_keys_present) {
        return 1;
    }
    const dsd_key_scalars* x = &a->single_key_scalars;
    const dsd_key_scalars* y = &b->single_key_scalars;
    unsigned long long diff = (x->K ^ y->K) | (x->K1 ^ y->K1) | (x->K2 ^ y->K2) | (x->K3 ^ y->K3) | (x->K4 ^ y->K4)
                              | (x->R ^ y->R) | (x->RR ^ y->RR) | (x->H ^ y->H)
                              | (unsigned int)(x->basic_key_present ^ y->basic_key_present)
                              | (unsigned int)(x->hytera_key_segments ^ y->hytera_key_segments);
    for (size_t slot = 0; slot < 2U; slot++) {
        diff |= scan_key_slot_diff(x, y, slot);
    }
    for (size_t i = 0; i < sizeof x->aes_key; i++) {
        diff |= (unsigned int)(x->aes_key[i] ^ y->aes_key[i]);
    }
    for (size_t i = 0; i < DSD_TETRA_AIR_KEY_SLOTS; i++) {
        diff |= scan_tetra_key_diff(&x->tetra_air_keys[i], &y->tetra_air_keys[i]);
    }
    return a->single_keys_present != 0U && diff != 0U;
}

/* How a row option's value compares (scan_option_column). */
typedef enum {
    SCAN_OPTION_PRESENCE = 0, /* no value of its own here: a switch, or one whose value the target holds elsewhere */
    /* Neither its presence nor a value: the target's keys_hex_csv/keys_dec_csv hold the key file whether the row
       named it with -K/-k in its options or in that column, and the file is compared there, so the same file named
       both ways is the same setting (scan_target_first_file_difference()). */
    SCAN_OPTION_TARGET_FILE,
    SCAN_OPTION_INTS,
    SCAN_OPTION_TONE,
    SCAN_OPTION_FILTER,
    SCAN_OPTION_NAMES,
    SCAN_OPTION_PATH,
    SCAN_OPTION_TEXT,
} scan_option_compare;

/* One row option of dsd_scan_option_values, meaningful only while its DSD_SCAN_OPT_* bit is set: the name a refusal
   gives it (its switches; NULL for a direct key, said as k_scan_key_columns), its bit and how its value compares.
   field: for INTS up to three int members' offsets (0, which is `present`'s, ends the list), for FILTER the receive
   filter kind, for PATH and TEXT the member's offset. */
typedef struct {
    const char* name;
    size_t field[3];
    uint32_t bit;
    scan_option_compare compare;
} scan_option_column;

#define SCAN_OPTION_AT(member) offsetof(dsd_scan_option_values, member)

static const scan_option_column k_scan_option_columns[] = {
    {"-4/-0/--dmr-force-algid/--no-force-key", {SCAN_OPTION_AT(force)}, DSD_SCAN_OPT_FORCE, SCAN_OPTION_INTS},
    {"-F/--strict-crc", {SCAN_OPTION_AT(strict_crc)}, DSD_SCAN_OPT_CRC, SCAN_OPTION_INTS},
    {"--scan-voice-only/--no-scan-voice-only", {SCAN_OPTION_AT(voice_only)}, DSD_SCAN_OPT_VOICE, SCAN_OPTION_INTS},
    {"--scan-voice-qualify-ms", {SCAN_OPTION_AT(qualify_ms)}, DSD_SCAN_OPT_QUALIFY, SCAN_OPTION_INTS},
    {"--scan-voice-hold-ms", {SCAN_OPTION_AT(hold_ms)}, DSD_SCAN_OPT_HOLD, SCAN_OPTION_INTS},
    {NULL, {0}, DSD_SCAN_OPT_BP, SCAN_OPTION_PRESENCE},
    {NULL, {0}, DSD_SCAN_OPT_HYTERA, SCAN_OPTION_PRESENCE},
    {NULL, {0}, DSD_SCAN_OPT_SCALAR, SCAN_OPTION_PRESENCE},
    {NULL, {0}, DSD_SCAN_OPT_SCRAMBLER, SCAN_OPTION_PRESENCE},
    {"-K", {0}, DSD_SCAN_OPT_HEX_FILE, SCAN_OPTION_TARGET_FILE},
    {"-k", {0}, DSD_SCAN_OPT_DEC_FILE, SCAN_OPTION_TARGET_FILE},
    {"-G", {SCAN_OPTION_AT(group_file)}, DSD_SCAN_OPT_GROUP, SCAN_OPTION_PATH},
    {k_scan_options_column, {SCAN_OPTION_AT(mute_dmr)}, DSD_SCAN_OPT_MUTE_DMR, SCAN_OPTION_INTS},
    {"-e/--no-data-calls", {SCAN_OPTION_AT(tune_data_calls)}, DSD_SCAN_OPT_DATA, SCAN_OPTION_INTS},
    {"--enc-follow/--enc-lockout", {SCAN_OPTION_AT(tune_enc_calls)}, DSD_SCAN_OPT_ENC, SCAN_OPTION_INTS},
    {NULL, {0}, DSD_SCAN_OPT_MUTE_P25, SCAN_OPTION_PRESENCE},
    {"-^", {0}, DSD_SCAN_OPT_P25_CANDIDATES, SCAN_OPTION_PRESENCE},
    {"--dmr-tg-key-csv/--dmr-tg-key-clear", {SCAN_OPTION_AT(dmr_map_file)}, DSD_SCAN_OPT_DMR_MAP, SCAN_OPTION_PATH},
    {"--no-decryption-keys", {0}, DSD_SCAN_OPT_CLEAR_KEYS, SCAN_OPTION_PRESENCE},
    {"--key-profile-ref", {SCAN_OPTION_AT(key_profile_ref)}, DSD_SCAN_OPT_KEY_PROFILE_REF, SCAN_OPTION_TEXT},
    {"--scan-max-visit-ms", {SCAN_OPTION_AT(max_visit_ms)}, DSD_SCAN_OPT_MAX_VISIT, SCAN_OPTION_INTS},
    {"--squelch/--squelch-db",
     {SCAN_OPTION_AT(squelch_db), SCAN_OPTION_AT(squelch_mode), SCAN_OPTION_AT(squelch_margin_db)},
     DSD_SCAN_OPT_SQUELCH,
     SCAN_OPTION_INTS},
    {"--nfm-bandwidth-hz/--am-bandwidth-hz",
     {SCAN_OPTION_AT(channel_bw_hz), SCAN_OPTION_AT(channel_bw_kind)},
     DSD_SCAN_OPT_BANDWIDTH,
     SCAN_OPTION_INTS},
    {"--tone-allow/--tone-block/--no-tone-filter", {0}, DSD_SCAN_OPT_TONE, SCAN_OPTION_TONE},
    {"--slot-allow/--slot-block/--no-slot-filter", {0}, DSD_SCAN_OPT_SLOT, SCAN_OPTION_FILTER},
    {"--dcc-allow/--dcc-block/--no-dcc-filter", {1}, DSD_SCAN_OPT_DCC, SCAN_OPTION_FILTER},
    {"--ran-allow/--ran-block/--no-ran-filter", {2}, DSD_SCAN_OPT_RAN, SCAN_OPTION_FILTER},
    {"--nac-allow/--nac-block/--no-nac-filter", {3}, DSD_SCAN_OPT_NAC, SCAN_OPTION_FILTER},
    {"--slot-name/--dcc-name/--ran-name/--nac-name/--tone-name/--no-service-names",
     {0},
     DSD_SCAN_OPT_NAMES,
     SCAN_OPTION_NAMES},
};

#undef SCAN_OPTION_AT

/* An INTS column's offsets end at the first 0, which only `present` can have. */
_Static_assert(offsetof(dsd_scan_option_values, present) == 0, "an INTS row option ends its offsets at present's");

static int
scan_option_ints_differ(const scan_option_column* column, const dsd_scan_option_values* a,
                        const dsd_scan_option_values* b) {
    for (size_t i = 0; i < sizeof column->field / sizeof column->field[0] && column->field[i] != 0U; i++) {
        int x = 0;
        int y = 0;
        DSD_MEMCPY(&x, (const unsigned char*)a + column->field[i], sizeof x);
        DSD_MEMCPY(&y, (const unsigned char*)b + column->field[i], sizeof y);
        if (x != y) {
            return 1;
        }
    }
    return 0;
}

/* Whether row option @p column, set on both rows, holds another value on one. */
static int
scan_option_value_differs(const scan_option_column* column, const dsd_scan_option_values* a,
                          const dsd_scan_option_values* b) {
    const char* text_a = (const char*)a + column->field[0];
    const char* text_b = (const char*)b + column->field[0];
    switch (column->compare) {
        case SCAN_OPTION_INTS: return scan_option_ints_differ(column, a, b);
        /* By the signals the list detects: D023I and D047N are one DCS signal (dsd_tone_set_same_signals()). */
        case SCAN_OPTION_TONE:
            return a->tone_filter != b->tone_filter || !dsd_tone_set_same_signals(&a->tone_set, &b->tone_set);
        case SCAN_OPTION_FILTER:
            return !dsd_receive_filter_equal(&a->receive.filters[column->field[0]],
                                             &b->receive.filters[column->field[0]]);
        case SCAN_OPTION_NAMES: return !dsd_receive_names_equal(&a->receive.names, &b->receive.names);
        case SCAN_OPTION_PATH: return !scan_paths_same(text_a, text_b);
        case SCAN_OPTION_TEXT: return strcmp(text_a, text_b) != 0;
        case SCAN_OPTION_PRESENCE:
        case SCAN_OPTION_TARGET_FILE:
        default: return 0;
    }
}

/* The first row option two rows set differently: one sets it and the other does not, or both do with other values. */
static const char*
scan_options_first_difference(const dsd_scan_option_values* a, const dsd_scan_option_values* b) {
    uint32_t not_compared = 0U;
    for (size_t i = 0; i < sizeof k_scan_option_columns / sizeof k_scan_option_columns[0]; i++) {
        const scan_option_column* column = &k_scan_option_columns[i];
        if (column->compare == SCAN_OPTION_TARGET_FILE) {
            not_compared |= column->bit;
            continue;
        }
        const uint32_t set_a = a->present & column->bit;
        const uint32_t set_b = b->present & column->bit;
        if (set_a != set_b || (set_a != 0U && scan_option_value_differs(column, a, b))) {
            return column->name != NULL ? column->name : k_scan_key_columns;
        }
    }
    /* A switch the table does not know yet still keeps two rows apart. */
    return ((a->present ^ b->present) & ~not_compared) != 0U ? k_scan_options_column : NULL;
}

/* The first companion file, direct key or row option two rows set differently. */
static const char*
scan_target_first_file_difference(const dsd_trunk_scan_target* a, const dsd_trunk_scan_target* b) {
    if (!scan_paths_same(a->chan_csv, b->chan_csv)) {
        return "chan_csv";
    }
    if (!scan_paths_same(a->p25_bandplan_csv, b->p25_bandplan_csv)) {
        return "p25_bandplan_csv";
    }
    if (!scan_paths_same(a->keys_hex_csv, b->keys_hex_csv)) {
        return "keys_hex_csv";
    }
    if (!scan_paths_same(a->keys_dec_csv, b->keys_dec_csv)) {
        return "keys_dec_csv";
    }
    if (scan_direct_keys_differ(a, b)) {
        return k_scan_key_columns;
    }
    return scan_options_first_difference(&a->row_options, &b->row_options);
}

/* The first setting two rows of one target id set differently (issue #697 D2), by its column's name in the target CSV
   or its row option's switches, k_scan_key_columns for a direct key, or NULL when every parsed setting is the same:
   every field of dsd_trunk_scan_target but the id, which matches already, and csv_row, which is where the row sits. */
static const char*
scan_target_first_difference(const dsd_trunk_scan_target* a, const dsd_trunk_scan_target* b) {
    if (a->type != b->type) {
        return "type";
    }
    if (a->frequency_hz != b->frequency_hz) {
        return "frequency_hz";
    }
    if (strcmp(a->label, b->label) != 0) {
        return "label";
    }
    if (a->modulation != b->modulation) {
        return "modulation";
    }
    if (a->dwell_is_set != b->dwell_is_set || a->dwell_ms != b->dwell_ms) {
        return "dwell_ms";
    }
    if (a->activity_hold_is_set != b->activity_hold_is_set || a->activity_hold_ms != b->activity_hold_ms) {
        return "activity_hold_ms";
    }
    if (a->rtl_gain_is_set != b->rtl_gain_is_set || (a->rtl_gain_is_set && a->rtl_gain_db != b->rtl_gain_db)) {
        return "rtl_gain";
    }
    return scan_target_first_file_difference(a, b);
}

/* One row of the id index: sorted by id, then list, then row, so an id's first entry is its earliest row. */
typedef struct {
    const char* id;
    size_t list;
    size_t row;
} scan_row_ref;

static int
scan_row_ref_compare(const void* left, const void* right) {
    const scan_row_ref* x = (const scan_row_ref*)left;
    const scan_row_ref* y = (const scan_row_ref*)right;
    const int by_id = strcmp(x->id, y->id);
    if (by_id != 0) {
        return by_id;
    }
    if (x->list != y->list) {
        return x->list < y->list ? -1 : 1;
    }
    return (x->row > y->row) - (x->row < y->row);
}

/* The earliest row with @p id among the @p count sorted entries of @p index, or NULL when none has it. */
static const scan_row_ref*
scan_row_ref_first(const scan_row_ref* index, size_t count, const char* id) {
    size_t lo = 0U;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + ((hi - lo) / 2U);
        if (strcmp(index[mid].id, id) < 0) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    return lo < count && strcmp(index[lo].id, id) == 0 ? &index[lo] : NULL;
}

/* The lists dsd_trunk_scan_check_target_lists() merges, as it walks them. */
typedef struct {
    const dsd_trunk_scan_target_list* lists;
    const char* const* names;
    size_t offsets[DSD_TRUNK_SCAN_MAX_LISTS]; /* each list's first row in row_targets */
    size_t rows;                              /* the rows of every list */
    scan_row_ref* index;                      /* every row, built once and sorted (scan_row_ref_compare()) */
    size_t* row_targets;                      /* each row's target, list after list */
    size_t row_target_count;                  /* the entries row_targets holds, which bound every index into it */
    size_t distinct;                          /* targets so far */
} scan_list_merge;

static void
scan_set_shared_row_error(char* err, size_t err_sz, const scan_list_merge* m, size_t l,
                          const dsd_trunk_scan_target* row, const scan_row_ref* first, const char* column) {
    const unsigned int first_row = m->lists[first->list].targets[first->row].csv_row;
    if (column == k_scan_key_columns) {
        scan_set_error(err, err_sz,
                       "%s row %u: target id '%s' is also %s row %u, but the key columns differ; a target in two lists "
                       "must have the same settings in both",
                       m->names[l], row->csv_row, TRUNK_SCAN_TARGET_SHOWN(row), m->names[first->list], first_row);
        return;
    }
    scan_set_error(err, err_sz,
                   "%s row %u: target id '%s' is also %s row %u, with another %s; a target in two lists must have the "
                   "same settings in both",
                   m->names[l], row->csv_row, TRUNK_SCAN_TARGET_SHOWN(row), m->names[first->list], first_row, column);
}

/* Where list @p l's rows land: a row whose id no earlier list holds is a new target; one whose id an earlier list holds
   is that target, when every setting is the same (else the lists are refused). Ids are unique within a file, so the
   earliest row with a row's id is either the row itself or an earlier list's. */
static int
scan_merge_list_rows(scan_list_merge* m, size_t l, char* err, size_t err_sz) {
    const dsd_trunk_scan_target_list* list = &m->lists[l];
    for (size_t r = 0; r < list->count; r++) {
        const dsd_trunk_scan_target* row = &list->targets[r];
        const scan_row_ref* first = scan_row_ref_first(m->index, m->rows, row->id);
        const size_t at = m->offsets[l] + r;
        /* Every row is in the index, its earliest row comes no later, and both have room in row_targets. */
        if (first == NULL || at >= m->row_target_count || m->offsets[first->list] + first->row > at) {
            scan_set_error(err, err_sz, "failed to merge the trunk scan target lists");
            return -1;
        }
        const size_t first_at = m->offsets[first->list] + first->row;
        if (first_at == at) {
            m->row_targets[at] = m->distinct++;
            continue;
        }
        const char* column = scan_target_first_difference(&m->lists[first->list].targets[first->row], row);
        if (column != NULL) {
            scan_set_shared_row_error(err, err_sz, m, l, row, first, column);
            return -1;
        }
        m->row_targets[at] = m->row_targets[first_at];
    }
    return 0;
}

/* Index every row by id, once: a row finds its id's earliest row by a binary search, not by a walk of every earlier
   list, so large lists merge in n log n. */
static int
scan_list_merge_index(scan_list_merge* m, size_t count) {
    m->index = (scan_row_ref*)calloc(m->rows > 0U ? m->rows : 1U, sizeof *m->index);
    if (m->index == NULL) {
        return -1;
    }
    size_t at = 0U;
    for (size_t l = 0; l < count; l++) {
        for (size_t r = 0; r < m->lists[l].count && at < m->rows; r++) {
            m->index[at].id = m->lists[l].targets[r].id;
            m->index[at].list = l;
            m->index[at].row = r;
            at++;
        }
    }
    qsort(m->index, m->rows, sizeof *m->index, scan_row_ref_compare);
    return 0;
}

static int
scan_merge_lists_in_order(scan_list_merge* m, size_t count, char* err, size_t err_sz) {
    for (size_t l = 0; l < count; l++) {
        if (scan_merge_list_rows(m, l, err, err_sz) != 0) {
            return -1;
        }
        if (m->distinct > dsd_trunk_scan_max_targets()) {
            scan_set_error(err, err_sz,
                           "%s: the lists hold %zu targets together, more than the %zu that fit in the %d MB target "
                           "budget",
                           m->names[l], m->distinct, dsd_trunk_scan_max_targets(),
                           DSD_TRUNK_SCAN_TARGET_MEMORY_BUDGET_BYTES / (1024 * 1024));
            return -1;
        }
    }
    return 0;
}

int
dsd_trunk_scan_check_target_lists(const dsd_trunk_scan_target_list* lists, const char* const* names, size_t count,
                                  size_t* row_targets, size_t row_target_count, size_t* distinct, char* err,
                                  size_t err_sz) {
    if (distinct != NULL) {
        *distinct = 0U;
    }
    if (lists == NULL || names == NULL) {
        scan_set_error(err, err_sz, "no trunk scan target lists");
        return -1;
    }
    if (count > DSD_TRUNK_SCAN_MAX_LISTS) {
        scan_set_error(err, err_sz, "a trunk scan takes 1 to %d target lists", DSD_TRUNK_SCAN_MAX_LISTS);
        return -1;
    }
    scan_list_merge m;
    DSD_MEMSET(&m, 0, sizeof m);
    m.lists = lists;
    m.names = names;
    for (size_t l = 0; l < count; l++) {
        m.offsets[l] = m.rows;
        m.rows += lists[l].count;
    }
    if (row_targets != NULL && row_target_count < m.rows) {
        scan_set_error(err, err_sz, "failed to merge the trunk scan target lists");
        return -1;
    }
    size_t* own_targets = NULL;
    if (row_targets == NULL) {
        row_target_count = m.rows > 0U ? m.rows : 1U;
        own_targets = (size_t*)calloc(row_target_count, sizeof *own_targets);
    }
    m.row_targets = row_targets != NULL ? row_targets : own_targets;
    m.row_target_count = row_target_count;
    int rc = m.row_targets != NULL ? scan_list_merge_index(&m, count) : -1;
    if (rc != 0) {
        scan_set_error(err, err_sz, "failed to allocate the trunk scan target lists");
    } else {
        rc = scan_merge_lists_in_order(&m, count, err, err_sz);
    }
    free(m.index);
    free(own_targets);
    if (rc == 0 && distinct != NULL) {
        *distinct = m.distinct;
    }
    return rc;
}

void
dsd_trunk_scan_target_list_reset(dsd_trunk_scan_target_list* list) {
    if (!list) {
        return;
    }
    if (list->targets != NULL) {
        const size_t wipe_count = list->count < list->capacity ? list->count : list->capacity;
        for (size_t i = 0U; i < wipe_count; i++) {
            DSD_SECURE_ZERO(&list->targets[i].single_key_scalars, sizeof(list->targets[i].single_key_scalars));
        }
        free(list->targets);
    }
    list->targets = NULL;
    list->count = 0U;
    list->capacity = 0U;
}

static int
trunk_scan_snapshot_lcn_ext_reserve(dsd_trunk_scan_snapshot* snapshot, size_t ext_needed) {
    if (ext_needed <= snapshot->trunk_lcn_freq_ext_capacity) {
        return 0;
    }
    size_t capacity = snapshot->trunk_lcn_freq_ext_capacity > 0 ? snapshot->trunk_lcn_freq_ext_capacity : 8;
    while (capacity < ext_needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = ext_needed;
            break;
        }
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(long int)) {
        return -1;
    }
    long int* ext = (long int*)realloc(snapshot->trunk_lcn_freq_ext, capacity * sizeof *ext);
    if (!ext) {
        return -1;
    }
    DSD_MEMSET(ext + snapshot->trunk_lcn_freq_ext_capacity, 0,
               (capacity - snapshot->trunk_lcn_freq_ext_capacity) * sizeof *ext);
    snapshot->trunk_lcn_freq_ext = ext;
    snapshot->trunk_lcn_freq_ext_capacity = capacity;
    return 0;
}

/* nxdn_trunk_diag_chan_freq_fn over a snapshot's sparse channel map. */
static long int
trunk_scan_snapshot_chan_lookup(const void* ctx, uint16_t channel) {
    const dsd_trunk_scan_snapshot* snapshot = (const dsd_trunk_scan_snapshot*)ctx;
    return snapshot ? dsd_p25_site_snapshot_chan_freq(&snapshot->site, channel) : 0;
}

static void
trunk_scan_snapshot_clear(dsd_trunk_scan_snapshot* snapshot) {
    free(snapshot->trunk_lcn_freq_ext);
    free(snapshot->site.chan_map_chan);
    free(snapshot->site.chan_map_freq);
    DSD_MEMSET(snapshot, 0, sizeof(*snapshot));
    dsd_p25_site_snapshot_clear(&snapshot->site);
    snapshot->dmr_mfid = -1;
    snapshot->dmr_color_code = 16;
    snapshot->dmr_confidence_color_code = 16;
    snapshot->dmr_confidence_candidate_cc = 16;
    snapshot->dmr_rest_channel = -1;
    snapshot->lcn_on_air_row = -1;
    snapshot->lcn_back_retry_row = -1;
    snapshot->p25_vc_cqpsk_pref = -1;
    snapshot->p25_vc_cqpsk_override = -1;
    snapshot->p25_p1_validated_rf_mod = -1;
    /* NXDN "not decoded yet" sentinels, matching initState() (src/core/util/dsd_init.c) and
     * noCarrier(): RAN 0 is a legal value, so a zeroed snapshot would publish a fabricated
     * RAN 0 for a target that has never decoded one. */
    snapshot->nxdn_last_ran = (unsigned int)-1;
    snapshot->nxdn_location_category[0] = ' ';
}

static void
trunk_scan_save_dmr_confidence_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->dmr_color_code = state->dmr_color_code;
    snapshot->dmr_confidence_locked = state->dmr_confidence_locked;
    snapshot->dmr_confidence_color_code = state->dmr_confidence_color_code;
    snapshot->dmr_confidence_candidate_cc = state->dmr_confidence_candidate_cc;
    snapshot->dmr_confidence_candidate_count = state->dmr_confidence_candidate_count;
    DSD_MEMCPY(snapshot->dmr_confidence_voice_sync_seen, state->dmr_confidence_voice_sync_seen,
               sizeof(snapshot->dmr_confidence_voice_sync_seen));
    DSD_MEMCPY(snapshot->dmr_confidence_voice_open, state->dmr_confidence_voice_open,
               sizeof(snapshot->dmr_confidence_voice_open));
    DSD_MEMCPY(snapshot->dmr_confidence_voice_count, state->dmr_confidence_voice_count,
               sizeof(snapshot->dmr_confidence_voice_count));
    snapshot->dmr_confidence_mismatch_count = state->dmr_confidence_mismatch_count;
    snapshot->dmr_confidence_voice_m[0] = state->dmr_confidence_voice_m[0];
    snapshot->dmr_confidence_voice_m[1] = state->dmr_confidence_voice_m[1];
    snapshot->dmr_xpt_parked = state->dmr_xpt_parked;
}

static void
trunk_scan_restore_dmr_confidence_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->dmr_color_code = snapshot->dmr_color_code;
    state->dmr_confidence_locked = snapshot->dmr_confidence_locked;
    state->dmr_confidence_color_code = snapshot->dmr_confidence_color_code;
    state->dmr_confidence_candidate_cc = snapshot->dmr_confidence_candidate_cc;
    state->dmr_confidence_candidate_count = snapshot->dmr_confidence_candidate_count;
    DSD_MEMCPY(state->dmr_confidence_voice_sync_seen, snapshot->dmr_confidence_voice_sync_seen,
               sizeof(state->dmr_confidence_voice_sync_seen));
    DSD_MEMCPY(state->dmr_confidence_voice_open, snapshot->dmr_confidence_voice_open,
               sizeof(state->dmr_confidence_voice_open));
    DSD_MEMCPY(state->dmr_confidence_voice_count, snapshot->dmr_confidence_voice_count,
               sizeof(state->dmr_confidence_voice_count));
    state->dmr_confidence_mismatch_count = snapshot->dmr_confidence_mismatch_count;
    state->dmr_confidence_voice_m[0] = snapshot->dmr_confidence_voice_m[0];
    state->dmr_confidence_voice_m[1] = snapshot->dmr_confidence_voice_m[1];
    state->dmr_xpt_parked = snapshot->dmr_xpt_parked;
}

static void
trunk_scan_save_call_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    (void)dsd_call_context_copy_snapshot(state, &snapshot->call_context);
    if (state->event_history_s != NULL) {
        dsd_event_history_transaction transaction;
        dsd_event_history_transaction_begin((dsd_state*)state, &transaction);
        for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
            DSD_MEMCPY(&snapshot->event_current[slot], &state->event_history_s[slot].Event_History_Items[0],
                       sizeof(snapshot->event_current[slot]));
        }
        dsd_event_history_transaction_end(&transaction);
    } else {
        DSD_MEMSET(snapshot->event_current, 0, sizeof(snapshot->event_current));
    }
    snapshot->dmr_so = state->dmr_so;
    snapshot->dmr_soR = state->dmr_soR;
}

static void
trunk_scan_restore_call_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    (void)dsd_call_context_restore_snapshot(state, &snapshot->call_context);
    // The restore drops the commit references into the global ring, and the per-call recordings closed before their
    // call's row lose that row with them (issue #708): another target's commit must not claim them, and this target's
    // revisit resumes with them already resolved.
    dsd_wav_journal_unlink_pending();
    if (state->event_history_s != NULL) {
        dsd_event_history_transaction transaction;
        dsd_event_history_transaction_begin(state, &transaction);
        for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
            Event_History* current = &state->event_history_s[slot].Event_History_Items[0];
            // Saved rows are exact byte copies, so padding bytes have defined snapshot values.
            // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c)
            if (memcmp(current, &snapshot->event_current[slot], sizeof(*current)) != 0) {
                DSD_MEMCPY(current, &snapshot->event_current[slot], sizeof(*current));
                dsd_event_history_mark_dirty(&state->event_history_s[slot]);
            }
        }
        dsd_event_history_transaction_end(&transaction);
    }
    // A target change cancels any PDU in flight; staging is never part of a saved call row.
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_event_stage_clear(state, (uint8_t)slot);
    }
    state->dmr_so = snapshot->dmr_so;
    state->dmr_soR = snapshot->dmr_soR;
}

// The encrypted-target lockout ledger is snapshot per scan target so one
// system's lockouts never bleed into another. The global key epoch is
// deliberately NOT snapshot: entries restored from before a key import carry
// a stale epoch and re-verify with one probe, exactly like live entries. The
// eviction sequence counter is global for the same reason -- restored entries
// keep their older ticket and so evict ahead of freshly confirmed ones.
static void
trunk_scan_save_enc_lockout_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    DSD_MEMCPY(snapshot->enc_lockout_entries, state->enc_lockout_entries, sizeof(snapshot->enc_lockout_entries));
}

static void
trunk_scan_restore_enc_lockout_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    DSD_MEMCPY(state->enc_lockout_entries, snapshot->enc_lockout_entries, sizeof(state->enc_lockout_entries));
}

static void
trunk_scan_save_p25_identity_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    if (dsd_p25_site_snapshot_save(state, &snapshot->site) != 0) {
        LOG_WARN("trunk scan: could not capture %u mapped channels for the parked target; its "
                 "channel map will be relearned\n",
                 (unsigned int)state->trunk_chan_map_used_count);
    }
    snapshot->p2_cc_verified = state->p2_cc_verified;
    snapshot->p2_proven_nac = state->p2_proven_nac;
    snapshot->trunk_recovery_protocol = state->trunk_recovery_protocol;
    DSD_MEMCPY(snapshot->p25_vc_freq, state->p25_vc_freq, sizeof(snapshot->p25_vc_freq));
    DSD_MEMCPY(snapshot->p25_conventional_grant_freq, state->p25_conventional_grant_freq,
               sizeof(snapshot->p25_conventional_grant_freq));
    DSD_MEMCPY(snapshot->p25_conventional_grant_target, state->p25_conventional_grant_target,
               sizeof(snapshot->p25_conventional_grant_target));
    DSD_MEMCPY(snapshot->trunk_vc_freq, state->trunk_vc_freq, sizeof(snapshot->trunk_vc_freq));
    trunk_scan_save_enc_lockout_snapshot(state, snapshot);
    DSD_MEMCPY(snapshot->trunk_lcn_freq, state->trunk_lcn_freq, sizeof(snapshot->trunk_lcn_freq));
    if (state->lcn_freq_count > DSD_TRUNK_LCN_EMBEDDED) {
        const size_t ext_count = (size_t)state->lcn_freq_count - (size_t)DSD_TRUNK_LCN_EMBEDDED;
        if (trunk_scan_snapshot_lcn_ext_reserve(snapshot, ext_count) == 0) {
            DSD_MEMCPY(snapshot->trunk_lcn_freq_ext, state->trunk_lcn_freq_ext,
                       ext_count * sizeof(snapshot->trunk_lcn_freq_ext[0]));
            snapshot->trunk_lcn_freq_ext_count = ext_count;
        } else {
            /* Tail capture failed; the dmr save clamps the snapshot count to
             * the embedded slots so the snapshot stays self-consistent. */
            snapshot->trunk_lcn_freq_ext_count = 0;
        }
    } else {
        snapshot->trunk_lcn_freq_ext_count = 0;
    }
    dmr_t3_chan_save(state, &snapshot->dmr_chan);
    snapshot->p25_vc_cqpsk_pref = state->p25_vc_cqpsk_pref;
    snapshot->p25_vc_cqpsk_override = state->p25_vc_cqpsk_override;
    /* A chain comparison in flight has the other chain's frames in p25_p1_validated_rf_mod: the target keeps the chain
       leading so far. */
    snapshot->p25_p1_validated_rf_mod = dsd_frame_sync_p25p1_learned_rf_mod(state);
    snapshot->p25_p1_mod_verdict_valid = state->p25_p1_mod_compare.verdict_valid;
    snapshot->p25_p1_mod_verdict_rf_mod = state->p25_p1_mod_compare.verdict_rf_mod;
    snapshot->p25_sm_mode = state->p25_sm_mode;
    snapshot->nac = state->nac;
    snapshot->samples_per_symbol = state->samplesPerSymbol;
    snapshot->symbol_center = state->symbolCenter;
    snapshot->symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
    snapshot->rf_mod = state->rf_mod;
}

static void
trunk_scan_restore_p25_identity_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    /* A target holds its site, not the session's hand-set flag: -X stays as the session set it. */
    const int hardset = state->p2_hardset;
    dsd_p25_site_snapshot_restore(state, &snapshot->site);
    state->p2_hardset = hardset;
    state->p2_cc_verified = snapshot->p2_cc_verified;
    state->p2_proven_nac = snapshot->p2_proven_nac;
    state->trunk_recovery_protocol = snapshot->trunk_recovery_protocol;
    DSD_MEMCPY(state->p25_vc_freq, snapshot->p25_vc_freq, sizeof(state->p25_vc_freq));
    DSD_MEMCPY(state->p25_conventional_grant_freq, snapshot->p25_conventional_grant_freq,
               sizeof(state->p25_conventional_grant_freq));
    DSD_MEMCPY(state->p25_conventional_grant_target, snapshot->p25_conventional_grant_target,
               sizeof(state->p25_conventional_grant_target));
    DSD_MEMCPY(state->trunk_vc_freq, snapshot->trunk_vc_freq, sizeof(state->trunk_vc_freq));
    trunk_scan_restore_enc_lockout_snapshot(state, snapshot);
    DSD_MEMCPY(state->trunk_lcn_freq, snapshot->trunk_lcn_freq, sizeof(state->trunk_lcn_freq));
    dmr_t3_chan_restore(state, &snapshot->dmr_chan);
    dmr_t3_overlay_discard(state); /* the user's channels are the one global map's: a target has none */
    state->p25_vc_cqpsk_pref = snapshot->p25_vc_cqpsk_pref;
    state->p25_vc_cqpsk_override = snapshot->p25_vc_cqpsk_override;
    state->p25_p1_validated_rf_mod = snapshot->p25_p1_validated_rf_mod;
    /* The chain comparison's verdict is learned modulation too. A comparison in flight was the target left's, and the
       switch's dsd_frame_sync_reset_acquisition() ends it. */
    state->p25_p1_mod_compare.verdict_valid = snapshot->p25_p1_mod_verdict_valid;
    state->p25_p1_mod_compare.verdict_rf_mod = snapshot->p25_p1_mod_verdict_rf_mod;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    state->p25_sm_mode = snapshot->p25_sm_mode;
    state->nac = snapshot->nac;
    dsd_state_set_symbol_timing(state, snapshot->samples_per_symbol, snapshot->symbol_center, snapshot->symbol_rate_hz);
    state->rf_mod = snapshot->rf_mod;
}

static void
trunk_scan_save_p25_metadata_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->p25_prot_valid = state->p25_prot_valid;
    snapshot->p25_prot_algid = state->p25_prot_algid;
    snapshot->p25_prot_kid = state->p25_prot_kid;
    snapshot->p25_sys_time_valid = state->p25_sys_time_valid;
    snapshot->p25_sys_time = state->p25_sys_time;
    snapshot->p25_sys_time_offset_valid = state->p25_sys_time_offset_valid;
    snapshot->p25_sys_time_offset = state->p25_sys_time_offset;
}

static void
trunk_scan_restore_p25_metadata_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->p25_prot_valid = snapshot->p25_prot_valid;
    state->p25_prot_algid = snapshot->p25_prot_algid;
    state->p25_prot_kid = snapshot->p25_prot_kid;
    state->p25_sys_time_valid = snapshot->p25_sys_time_valid;
    state->p25_sys_time = snapshot->p25_sys_time;
    state->p25_sys_time_offset_valid = snapshot->p25_sys_time_offset_valid;
    state->p25_sys_time_offset = snapshot->p25_sys_time_offset;
}

static void
trunk_scan_save_p25_catalog_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->p25_aff_count = state->p25_aff_count;
    DSD_MEMCPY(snapshot->p25_aff_rid, state->p25_aff_rid, sizeof(snapshot->p25_aff_rid));
    DSD_MEMCPY(snapshot->p25_aff_last_seen, state->p25_aff_last_seen, sizeof(snapshot->p25_aff_last_seen));
    DSD_MEMCPY(snapshot->p25_aff_assoc, state->p25_aff_assoc, sizeof(snapshot->p25_aff_assoc));
    snapshot->p25_ga_count = state->p25_ga_count;
    DSD_MEMCPY(snapshot->p25_ga_rid, state->p25_ga_rid, sizeof(snapshot->p25_ga_rid));
    DSD_MEMCPY(snapshot->p25_ga_tg, state->p25_ga_tg, sizeof(snapshot->p25_ga_tg));
    DSD_MEMCPY(snapshot->p25_ga_last_seen, state->p25_ga_last_seen, sizeof(snapshot->p25_ga_last_seen));
    snapshot->p25_nb_count = state->p25_nb_count;
    DSD_MEMCPY(snapshot->p25_nb_entries, state->p25_nb_entries, sizeof(snapshot->p25_nb_entries));
    snapshot->p25_src_nid = state->p25_src_nid;
}

static void
trunk_scan_restore_p25_catalog_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->p25_aff_count = snapshot->p25_aff_count;
    DSD_MEMCPY(state->p25_aff_rid, snapshot->p25_aff_rid, sizeof(state->p25_aff_rid));
    DSD_MEMCPY(state->p25_aff_last_seen, snapshot->p25_aff_last_seen, sizeof(state->p25_aff_last_seen));
    DSD_MEMCPY(state->p25_aff_assoc, snapshot->p25_aff_assoc, sizeof(state->p25_aff_assoc));
    state->p25_ga_count = snapshot->p25_ga_count;
    DSD_MEMCPY(state->p25_ga_rid, snapshot->p25_ga_rid, sizeof(state->p25_ga_rid));
    DSD_MEMCPY(state->p25_ga_tg, snapshot->p25_ga_tg, sizeof(state->p25_ga_tg));
    DSD_MEMCPY(state->p25_ga_last_seen, snapshot->p25_ga_last_seen, sizeof(state->p25_ga_last_seen));
    state->p25_nb_count = snapshot->p25_nb_count;
    DSD_MEMCPY(state->p25_nb_entries, snapshot->p25_nb_entries, sizeof(state->p25_nb_entries));
    state->p25_src_nid = snapshot->p25_src_nid;
}

static void
trunk_scan_save_p25_eval_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    trunk_scan_save_call_snapshot(state, snapshot);
    snapshot->p25_cc_eval_freq = state->p25_cc_eval_freq;
    snapshot->p25_cc_eval_start_m = state->p25_cc_eval_start_m;
    snapshot->p25_cc_cache_loaded = state->p25_cc_cache_loaded;
}

static void
trunk_scan_restore_p25_eval_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    trunk_scan_restore_call_snapshot(state, snapshot);
    state->p25_cc_eval_freq = snapshot->p25_cc_eval_freq;
    state->p25_cc_eval_start_m = snapshot->p25_cc_eval_start_m;
    state->p25_cc_cache_loaded = snapshot->p25_cc_cache_loaded;
}

/* The position records go with the cursor, under the same clamp: a list cut back to its embedded slots makes a record
   past them read as none (dsd_state_lcn_heard_row()). */
static void
trunk_scan_save_lcn_nav_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->lcn_on_air_row = state->lcn_on_air_row;
    snapshot->lcn_on_air_freq = state->lcn_on_air_freq;
    snapshot->lcn_back_retry_row = state->lcn_back_retry_row;
    snapshot->lcn_back_retry_freq = state->lcn_back_retry_freq;
}

static void
trunk_scan_restore_lcn_nav_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->lcn_on_air_row = snapshot->lcn_on_air_row;
    state->lcn_on_air_freq = snapshot->lcn_on_air_freq;
    state->lcn_back_retry_row = snapshot->lcn_back_retry_row;
    state->lcn_back_retry_freq = snapshot->lcn_back_retry_freq;
}

static void
trunk_scan_save_dmr_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->dmr_mfid = state->dmr_mfid;
    snapshot->dmr_fid = state->dmr_fid;
    snapshot->dmr_so = state->dmr_so;
    snapshot->dmr_fidR = state->dmr_fidR;
    snapshot->dmr_soR = state->dmr_soR;
    DSD_MEMCPY(snapshot->dmr_le_vendor, state->dmr_le_vendor, sizeof(snapshot->dmr_le_vendor));
    snapshot->dmr_t3_syscode = state->dmr_t3_syscode;
    trunk_scan_save_dmr_confidence_snapshot(state, snapshot);
    DSD_MEMCPY(snapshot->dmr_branding, state->dmr_branding, sizeof(snapshot->dmr_branding));
    DSD_MEMCPY(snapshot->dmr_branding_sub, state->dmr_branding_sub, sizeof(snapshot->dmr_branding_sub));
    DSD_MEMCPY(snapshot->dmr_site_parms, state->dmr_site_parms, sizeof(snapshot->dmr_site_parms));
    snapshot->dmr_rest_channel = state->dmr_rest_channel;
    snapshot->lcn_freq_count = state->lcn_freq_count;
    snapshot->lcn_freq_roll = state->lcn_freq_roll;
    trunk_scan_save_lcn_nav_snapshot(state, snapshot);
    /* Compare against the tail actually captured rather than testing it for 0: the clamp then
     * holds whatever order the per-protocol savers run in, instead of depending on
     * trunk_scan_save_p25_identity_snapshot() having refreshed ext_count first. */
    if (snapshot->lcn_freq_count > DSD_TRUNK_LCN_EMBEDDED
        && snapshot->trunk_lcn_freq_ext_count < (size_t)(snapshot->lcn_freq_count - DSD_TRUNK_LCN_EMBEDDED)) {
        snapshot->lcn_freq_count = DSD_TRUNK_LCN_EMBEDDED;
        snapshot->lcn_freq_roll = 0;
    }
    snapshot->is_con_plus = state->is_con_plus;
}

static void
trunk_scan_restore_dmr_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->dmr_mfid = snapshot->dmr_mfid;
    state->dmr_fid = snapshot->dmr_fid;
    state->dmr_so = snapshot->dmr_so;
    state->dmr_fidR = snapshot->dmr_fidR;
    state->dmr_soR = snapshot->dmr_soR;
    DSD_MEMCPY(state->dmr_le_vendor, snapshot->dmr_le_vendor, sizeof(state->dmr_le_vendor));
    state->dmr_t3_syscode = snapshot->dmr_t3_syscode;
    trunk_scan_restore_dmr_confidence_snapshot(state, snapshot);
    DSD_MEMCPY(state->dmr_branding, snapshot->dmr_branding, sizeof(state->dmr_branding));
    DSD_MEMCPY(state->dmr_branding_sub, snapshot->dmr_branding_sub, sizeof(state->dmr_branding_sub));
    DSD_MEMCPY(state->dmr_site_parms, snapshot->dmr_site_parms, sizeof(state->dmr_site_parms));
    state->dmr_rest_channel = snapshot->dmr_rest_channel;
    state->lcn_freq_roll = snapshot->lcn_freq_roll;
    trunk_scan_restore_lcn_nav_snapshot(state, snapshot);
    state->lcn_freq_count = snapshot->lcn_freq_count;
    if (state->lcn_freq_count > DSD_TRUNK_LCN_EMBEDDED) {
        /* The tail the snapshot actually captured is authoritative, not lcn_freq_count:
         * the save path clamps the count when the capture failed, but bounding the copy
         * here means no save ordering can make this read past the snapshot buffer. */
        const size_t ext_count = (size_t)state->lcn_freq_count - (size_t)DSD_TRUNK_LCN_EMBEDDED;
        if (snapshot->trunk_lcn_freq_ext != NULL && ext_count <= snapshot->trunk_lcn_freq_ext_count
            && dsd_state_trunk_lcn_reserve(state, (size_t)state->lcn_freq_count) == 0) {
            DSD_MEMCPY(state->trunk_lcn_freq_ext, snapshot->trunk_lcn_freq_ext,
                       ext_count * sizeof(state->trunk_lcn_freq_ext[0]));
        } else {
            LOG_WARN("WARNING: Trunk scan could not restore %d scan-list entries; keeping the first %d\n",
                     snapshot->lcn_freq_count, (int)DSD_TRUNK_LCN_EMBEDDED);
            state->lcn_freq_count = DSD_TRUNK_LCN_EMBEDDED;
            state->lcn_freq_roll = 0;
        }
    }
    state->is_con_plus = snapshot->is_con_plus;
}

static void
trunk_scan_save_nxdn_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->nxdn_grant_chan = state->nxdn_grant_chan;
    snapshot->nxdn_grant_freq = state->nxdn_grant_freq;
    // The followed route and held call are the target's: its route names its own channel map's frequency, and the
    // preemption a later grant there is judged by compares against its held call.
    snapshot->nxdn_follow = state->nxdn_follow;
    snapshot->nxdn_call = state->nxdn_call;
    snapshot->nxdn_tx_source = state->nxdn_tx_source;
    snapshot->nxdn_last_ran = state->nxdn_last_ran;
    snapshot->nxdn_last_ran_stand_in = state->nxdn_last_ran_stand_in;
    snapshot->nxdn_location_sys_code = state->nxdn_location_sys_code;
    snapshot->nxdn_location_site_code = state->nxdn_location_site_code;
    DSD_MEMCPY(snapshot->nxdn_location_category, state->nxdn_location_category,
               sizeof(snapshot->nxdn_location_category));
    snapshot->nxdn_idas_system_id = state->nxdn_idas_system_id;
    snapshot->nxdn_idas_site_code = state->nxdn_idas_site_code;
    snapshot->nxdn_rcn = state->nxdn_rcn;
    snapshot->nxdn_base_freq = state->nxdn_base_freq;
    snapshot->nxdn_step = state->nxdn_step;
    snapshot->nxdn_bw = state->nxdn_bw;
    // The parameters' site and generation, and the map rows DFA learned under them, travel with the target's own map.
    snapshot->nxdn_ca = state->nxdn_ca;
    snapshot->nxdn_dfa_learned = state->nxdn_dfa_learned;
    // What the target's system is known to be, as its own site identity is.
    snapshot->nxdn_site = state->nxdn_site;
    // Channels seen without a mapping are a property of the site, not of the decoder, so each
    // target keeps its own ledger rather than accumulating every target's misses in one.
    nxdn_trunk_diag_ledger_save(state, &snapshot->nxdn_diag);
}

static void
trunk_scan_restore_nxdn_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->nxdn_grant_chan = snapshot->nxdn_grant_chan;
    state->nxdn_grant_freq = snapshot->nxdn_grant_freq;
    state->nxdn_follow = snapshot->nxdn_follow;
    state->nxdn_call = snapshot->nxdn_call;
    state->nxdn_tx_source = snapshot->nxdn_tx_source;
    state->nxdn_last_ran = snapshot->nxdn_last_ran;
    state->nxdn_last_ran_stand_in = snapshot->nxdn_last_ran_stand_in;
    state->nxdn_location_sys_code = snapshot->nxdn_location_sys_code;
    state->nxdn_location_site_code = snapshot->nxdn_location_site_code;
    DSD_MEMCPY(state->nxdn_location_category, snapshot->nxdn_location_category, sizeof(state->nxdn_location_category));
    state->nxdn_idas_system_id = snapshot->nxdn_idas_system_id;
    state->nxdn_idas_site_code = snapshot->nxdn_idas_site_code;
    state->nxdn_rcn = snapshot->nxdn_rcn;
    state->nxdn_base_freq = snapshot->nxdn_base_freq;
    state->nxdn_step = snapshot->nxdn_step;
    state->nxdn_bw = snapshot->nxdn_bw;
    state->nxdn_ca = snapshot->nxdn_ca;
    state->nxdn_dfa_learned = snapshot->nxdn_dfa_learned;
    state->nxdn_site = snapshot->nxdn_site;
    nxdn_trunk_diag_ledger_restore(state, &snapshot->nxdn_diag);
}

static void
trunk_scan_save_timing_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    snapshot->last_cc_sync_time = state->last_cc_sync_time;
    snapshot->p25_last_cc_msg_time = state->p25_last_cc_msg_time;
    snapshot->last_vc_sync_time = state->last_vc_sync_time;
    snapshot->p25_last_vc_tune_time = state->p25_last_vc_tune_time;
    snapshot->last_t3_tune_time = state->last_t3_tune_time;
    snapshot->last_cc_sync_time_m = state->last_cc_sync_time_m;
    snapshot->p25_last_cc_msg_time_m = state->p25_last_cc_msg_time_m;
    snapshot->last_vc_sync_time_m = state->last_vc_sync_time_m;
    snapshot->p25_last_vc_tune_time_m = state->p25_last_vc_tune_time_m;
    snapshot->last_t3_tune_time_m = state->last_t3_tune_time_m;
}

static void
trunk_scan_restore_timing_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    state->last_cc_sync_time = snapshot->last_cc_sync_time;
    state->p25_last_cc_msg_time = snapshot->p25_last_cc_msg_time;
    state->last_vc_sync_time = snapshot->last_vc_sync_time;
    state->p25_last_vc_tune_time = snapshot->p25_last_vc_tune_time;
    state->last_t3_tune_time = snapshot->last_t3_tune_time;
    state->last_cc_sync_time_m = snapshot->last_cc_sync_time_m;
    state->p25_last_cc_msg_time_m = snapshot->p25_last_cc_msg_time_m;
    state->last_vc_sync_time_m = snapshot->last_vc_sync_time_m;
    state->p25_last_vc_tune_time_m = snapshot->p25_last_vc_tune_time_m;
    state->last_t3_tune_time_m = snapshot->last_t3_tune_time_m;
}

static void
trunk_scan_save_cc_candidate_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    const dsd_trunk_cc_candidates* cc_candidates = dsd_trunk_cc_candidates_peek(state);
    snapshot->has_cc_candidates = cc_candidates ? 1 : 0;
    if (cc_candidates) {
        snapshot->cc_candidates = *cc_candidates;
    } else {
        DSD_MEMSET(&snapshot->cc_candidates, 0, sizeof(snapshot->cc_candidates));
    }
}

static void
trunk_scan_restore_cc_candidate_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    if (snapshot->has_cc_candidates) {
        dsd_trunk_cc_candidates* cc_candidates = dsd_trunk_cc_candidates_get(state);
        if (cc_candidates) {
            *cc_candidates = snapshot->cc_candidates;
        }
    } else {
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES, NULL, NULL);
    }
}

static void
trunk_scan_save_snapshot(const dsd_state* state, dsd_trunk_scan_snapshot* snapshot) {
    if (!state || !snapshot) {
        return;
    }
    trunk_scan_save_p25_identity_snapshot(state, snapshot);
    trunk_scan_save_p25_metadata_snapshot(state, snapshot);
    dsd_p25_patch_snapshot_save(state, &snapshot->p25_patches);
    trunk_scan_save_p25_catalog_snapshot(state, snapshot);
    trunk_scan_save_p25_eval_snapshot(state, snapshot);
    trunk_scan_save_dmr_snapshot(state, snapshot);
    trunk_scan_save_nxdn_snapshot(state, snapshot);
    trunk_scan_save_timing_snapshot(state, snapshot);
    trunk_scan_save_cc_candidate_snapshot(state, snapshot);
}

static void
trunk_scan_restore_snapshot(dsd_state* state, const dsd_trunk_scan_snapshot* snapshot) {
    if (!state || !snapshot) {
        return;
    }
    /* The target's own LCN list replaces the one on the state wholesale (issue #672). The global -Y avoid flags are
       empty under a trunk scan; the coordinator's avoid list is not part of a target's snapshot and stays as it is. */
    dsd_state_trunk_lcn_replace_begin(state);
    trunk_scan_restore_p25_identity_snapshot(state, snapshot);
    trunk_scan_restore_p25_metadata_snapshot(state, snapshot);
    /* Breaks listening continuity: the clock's previous reading belongs to the carrier the scan just left, so the
       restored clock runs again only from the next control-channel PDU heard here. */
    dsd_p25_patch_snapshot_restore(state, &snapshot->p25_patches);
    trunk_scan_restore_p25_catalog_snapshot(state, snapshot);
    trunk_scan_restore_p25_eval_snapshot(state, snapshot);
    trunk_scan_restore_dmr_snapshot(state, snapshot);
    trunk_scan_restore_nxdn_snapshot(state, snapshot);
    trunk_scan_restore_timing_snapshot(state, snapshot);
    trunk_scan_restore_cc_candidate_snapshot(state, snapshot);
}

static void
trunk_scan_note_chan_map_seq(dsd_trunk_scan_coord* coord, uint64_t seq) {
    if (coord && seq > coord->last_trunk_chan_map_seq) {
        coord->last_trunk_chan_map_seq = seq;
    }
}

static uint64_t
trunk_scan_next_chan_map_seq(dsd_trunk_scan_coord* coord, uint64_t restored_seq) {
    if (!coord) {
        return restored_seq;
    }
    trunk_scan_note_chan_map_seq(coord, restored_seq);
    if (coord->last_trunk_chan_map_seq == UINT64_MAX) {
        coord->last_trunk_chan_map_seq = 0;
    }
    return ++coord->last_trunk_chan_map_seq;
}

/* A park's judgement for the DMR calls: its service options say nothing of how the carrier's calls are encrypted, so a
   stale privacy bit would decrypt this carrier's frames before their own LC with a key set directly, nor does a slot's
   next call key from the talkgroups the target's or the left target's calls keyed from. Until each slot's call there
   says whether it is encrypted, by its LC or PI header, its voice is held (dmr_enc_class_hold()), unless nothing has
   landed yet in the run (dsd_state::run_landed): the first park of a scan the run started with. A park lands, and uses
   that up, once its tune is confirmed (trunk_scan_note_landing()). Only when @p judges: the restore's, or a walk's or
   a resume's switch's once its retune is accepted (dsd_trunk_scan_coord::judge_on_accept). */
static void
trunk_scan_judge_park(dsd_state* state, int judges) {
    if (!judges) {
        return;
    }
    dmr_forget_call_privacy(state);
    if (state->run_landed != 0U) {
        dmr_enc_class_hold(state);
    }
}

static void
trunk_scan_restore_target_snapshot(dsd_trunk_scan_coord* coord, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    if (!rt) {
        return;
    }
    trunk_scan_restore_snapshot(state, &rt->snapshot);
    state->nac = 0;
    state->p25_frame_nac_valid = 0U; // the last Phase 1 frame's NAC is the target left's (issue #804)
    /* And so is the NAC the target left's Phase 1 NIDs established, and where its next data unit or Phase 2 window
       would start. */
    dsd_state_forget_p25p1_carrier_nac(state);
    dsd_state_forget_p25p1_sync_anchor(state);
    dsd_state_forget_p25p2_sync_anchor(state);
    dsd_state_forget_p2_proof(state);
    state->dmr_color_code = 16;
    state->dmr_mono_rx_slot = DSD_DMR_MONO_RX_NONE;
    state->dmr_mono_rx_candidate = DSD_DMR_MONO_RX_NONE;
    state->nxdn_last_ran = (unsigned int)-1;
    state->nxdn_last_ran_stand_in = 0;
    // A new visit is a new reception: the old call's vendor evidence cannot suppress this visit's SB/MI decoding, nor
    // can a PI the old reception held for a call its lost voice LC header would have opened (trunk_scan_judge_park()).
    // The raw snapshot keeps the service options and vendor evidence only for rollback to a carrier that a failed
    // switch never left (issue #657). A walk's or resume's attempt is judged by its switch once its retune is accepted.
    trunk_scan_judge_park(state, !coord || !coord->judge_on_accept);
    state->trunk_chan_map_seq = trunk_scan_next_chan_map_seq(coord, state->trunk_chan_map_seq);
    rt->snapshot.site.trunk_chan_map_seq = state->trunk_chan_map_seq;
}

static void
trunk_scan_save_target_snapshot(dsd_trunk_scan_coord* coord, const dsd_state* state,
                                dsd_trunk_scan_target_runtime* rt) {
    if (!rt) {
        return;
    }
    trunk_scan_save_snapshot(state, &rt->snapshot);
    trunk_scan_note_chan_map_seq(coord, rt->snapshot.site.trunk_chan_map_seq);
}

static dsd_trunk_scan_coord*
trunk_scan_get(const dsd_state* state) {
    return (dsd_trunk_scan_coord*)dsd_engine_scan_owned(state, 0);
}

/* The published id and label are the target's verbatim, so the buffers have to agree. */
_Static_assert(sizeof(((dsd_trunk_scan_target*)0)->id) <= DSD_CHANNEL_LABEL_SIZE,
               "a trunk scan target id must fit the published channel label");
_Static_assert(sizeof(((dsd_trunk_scan_target*)0)->label) <= DSD_CHANNEL_LABEL_SIZE,
               "a trunk scan target label must fit the published channel label");

/* The options a target runs: its profile's -- its list options with any live decryption change over them -- or,
   without a profile, its list options, with the operator's session edit laid over them (issue #518). @p scratch holds
   the merged copy when there is an edit. */
static const dsd_scan_option_values*
trunk_scan_target_values(const dsd_trunk_scan_target_runtime* rt, dsd_scan_option_values* scratch) {
    const dsd_scan_option_values* base = rt->profile ? &rt->profile->values : &rt->target.row_options;
    if ((dsd_scan_row_edit_fields_edited(&rt->edit) & ~(uint32_t)DSD_SCAN_ROW_FIELD_GAIN) == 0U) {
        return base;
    }
    dsd_scan_row_edit_apply(base, &rt->edit, trunk_scan_target_mode(rt->target.type), scratch);
    return scratch;
}

/* Whether a target runs a tuner gain of its own -- its rtl_gain column, or a session edit -- and which (@p db, 0 for
   the tuner's AGC; may be NULL). */
static int
trunk_scan_target_gain(const dsd_trunk_scan_target_runtime* rt, int* db) {
    int is_set = 0;
    dsd_scan_row_edit_gain(rt->target.rtl_gain_is_set, rt->target.rtl_gain_db, &rt->edit, &is_set, db);
    return is_set;
}

/* Whether the parked target runs a tuner gain of its own, which a configured gain does not reach while it is on
   air. A paused scan has none on air: the configured gain is in force. */
static int
trunk_scan_active_target_sets_gain(const dsd_trunk_scan_coord* coord) {
    return coord && !coord->paused && coord->active < coord->count
           && trunk_scan_target_gain(&coord->targets[coord->active], NULL);
}

/* Whether the input runs a tuner gain the scan sets per target (the retune gain profile): an RTL-family input other
   than an Airspy. */
static int
trunk_scan_gain_editable(const dsd_opts* opts) {
    return opts && opts->audio_in_type == AUDIO_IN_RTL && !dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev);
}

/* Take the published label back down. The coordinator is not the owner of dsd_state, so the
 * sites that detach it -- shutdown, and initState for a fresh run -- clear the publication;
 * trunk_scan_free() gets no state pointer and cannot. */
static void
trunk_scan_clear_published_target(dsd_state* state) {
    if (!state) {
        return;
    }
    state->trunk_scan_active_id[0] = '\0';
    state->trunk_scan_active_label[0] = '\0';
    state->trunk_scan_active_ordinal = 0U;
    state->trunk_scan_target_count = 0U;
    state->trunk_scan_hold = 0U;
    state->trunk_scan_entry_hold = 0U;
    state->trunk_scan_paused = 0U;
    state->trunk_scan_active_avoided = 0U;
    state->trunk_scan_avoided_count = 0U;
    state->trunk_scan_configured_gain = 0;
    state->trunk_scan_gain_override = 0U;
    state->trunk_scan_configured_autogain = 0U;
    state->trunk_scan_configured_trunk_enable = 0U;
    state->trunk_scan_list_count = 0U;
    state->trunk_scan_active_list = 0U;
    state->trunk_scan_active_list_off = 0U;
    state->trunk_scan_active_lists = 0U;
    state->trunk_scan_rotation_ordinal = 0U;
    state->trunk_scan_rotation_count = 0U;
    state->trunk_scan_lists_seq = 0U;
    DSD_MEMSET(state->trunk_scan_lists, 0, sizeof state->trunk_scan_lists);
    DSD_MEMSET(state->trunk_scan_membership_counts, 0, sizeof state->trunk_scan_membership_counts);
    state->scan_row_session = 0U;
    state->scan_row_index = -1;
    state->scan_row_scanner = (uint8_t)DSD_SCAN_ROW_SCANNER_NONE;
    state->scan_row_editable = 0U;
    state->scan_row_edited = 0U;
    state->scan_row_listed = 0U;
    dsd_scan_timing_clear(state);
    /* The avoid list goes with its session (issue #672), under a new revision so no snapshot keeps the entries. */
    state->trunk_scan_session = 0U;
    dsd_state_trunk_scan_avoids_free(state);
    state->trunk_scan_avoids_ok = 1U;
    state->trunk_scan_avoid_rev = dsd_state_rev_next();
    dsd_state_trunk_scan_entry_reasons_free(state);
    state->trunk_scan_entry_on_air = -1;
    state->trunk_scan_entry_rev = dsd_state_rev_next();
}

static size_t
trunk_scan_avoided_count(const dsd_trunk_scan_coord* coord) {
    size_t avoided = 0;
    for (size_t i = 0; i < coord->count; i++) {
        avoided += coord->targets[i].avoided ? 1U : 0U;
    }
    return avoided;
}

/* Rebuild the published avoid list (issue #672) from the targets' flags, in list order, under a new
 * trunk_scan_avoid_rev, which the snapshot's copy keys on. Called where the membership changes (an avoid, a clear, a
 * put back, the attach) and nowhere else: a hop, a pause or a resume changes no flag. A list that cannot allocate is
 * published empty with trunk_scan_avoids_ok 0, never with stale entries, and the tick tries again. */
static void
trunk_scan_publish_avoids(dsd_state* state, dsd_trunk_scan_coord* coord) {
    const size_t avoided = trunk_scan_avoided_count(coord);
    if (dsd_state_trunk_scan_avoids_reserve(state, avoided) != 0) {
        /* A retry that fails again changes nothing published, so it moves no revision. */
        const int changed = state->trunk_scan_avoids_ok != 0U || state->trunk_scan_avoid_count != 0U;
        state->trunk_scan_avoid_count = 0;
        state->trunk_scan_avoids_ok = 0U;
        coord->avoids_publish_retry = 1;
        if (changed) {
            state->trunk_scan_avoid_rev = dsd_state_rev_next();
        }
        return;
    }
    size_t published = 0;
    for (size_t i = 0; i < coord->count && published < avoided; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        if (!rt->avoided) {
            continue;
        }
        dsd_trunk_scan_avoid_entry* entry = &state->trunk_scan_avoids[published++];
        DSD_MEMSET(entry, 0, sizeof(*entry));
        entry->ordinal = (uint32_t)(i + 1U);
        entry->frequency_hz = rt->target.frequency_hz;
        DSD_SNPRINTF(entry->id, sizeof entry->id, "%s", rt->target.id);
        DSD_SNPRINTF(entry->label, sizeof entry->label, "%s", rt->target.label);
    }
    state->trunk_scan_avoid_count = published;
    state->trunk_scan_avoids_ok = 1U;
    coord->avoids_publish_retry = 0;
    state->trunk_scan_avoid_rev = dsd_state_rev_next();
}

/* The end of the lists a walk goes over: coord->list_count, held to the lists[] it indexes. */
static int
trunk_scan_list_end(const dsd_trunk_scan_coord* coord) {
    return coord->list_count < DSD_TRUNK_SCAN_MAX_LISTS ? coord->list_count : DSD_TRUNK_SCAN_MAX_LISTS;
}

/* The lists switched on changed (issue #697), or were set at the attach: coord->lists_on again from each list's state,
   and the distinct targets they hold, avoided ones included (the "n of m" readout's m), a target several of them
   hold counted once. A walk of the targets, at a switch only, never per frame. */
static void
trunk_scan_lists_changed(dsd_trunk_scan_coord* coord) {
    unsigned int on = 0U;
    for (int l = 0; l < trunk_scan_list_end(coord); l++) {
        on |= coord->lists[l].enabled ? 1U << l : 0U;
    }
    coord->lists_on = (uint8_t)on;
    size_t count = 0U;
    for (size_t i = 0; i < coord->count; i++) {
        count += (coord->targets[i].lists & on) != 0U ? 1U : 0U;
    }
    coord->rotation_count = count;
}

/* The list (0-based) that names target @p rt on air (issue #697 D5): the lowest-numbered list holding it that is on,
   else the lowest-numbered list holding it, its owner. */
static int
trunk_scan_representative_list(const dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt) {
    const unsigned int on = (unsigned int)(rt->lists & coord->lists_on);
    int l = 0;
    while (on != 0U && (on & (1U << l)) == 0U) {
        l++;
    }
    return on != 0U ? l : (int)rt->list;
}

static uint16_t
trunk_scan_clamp_u16(size_t value) {
    return (uint16_t)(value > UINT16_MAX ? UINT16_MAX : value);
}

/* The lists as they stand (issue #697): each one's name, state and size, and the targets of those switched on. Written
   only when the coordinator publishes (its start, a hop, a command, a pause), never per frame. */
static void
trunk_scan_publish_lists(dsd_state* state, const dsd_trunk_scan_coord* coord) {
    DSD_MEMSET(state->trunk_scan_lists, 0, sizeof state->trunk_scan_lists);
    for (int l = 0; l < coord->list_count; l++) {
        dsd_trunk_scan_list_publication* pub = &state->trunk_scan_lists[l];
        DSD_SNPRINTF(pub->name, sizeof pub->name, "%s", coord->lists[l].name);
        pub->enabled = coord->lists[l].enabled ? 1U : 0U;
        pub->targets = trunk_scan_clamp_u16(coord->lists[l].member_count);
    }
    DSD_MEMCPY(state->trunk_scan_membership_counts, coord->membership_counts,
               sizeof state->trunk_scan_membership_counts);
    state->trunk_scan_list_count = (uint8_t)coord->list_count;
    state->trunk_scan_rotation_count = trunk_scan_clamp_u16(coord->rotation_count);
    state->trunk_scan_lists_seq = coord->lists_seq;
}

/* The target on air's position among the targets of the lists switched on ("n of m", issue #697): the targets a list
   that is on holds, in target order up to it, it included, so a target several lists hold is counted once, at its
   owner's place; 0 while none of its lists is on. Counted again only when the target on air or the lists on moved
   since it was last counted, not at each publication. */
static size_t
trunk_scan_rotation_ordinal(dsd_trunk_scan_coord* coord) {
    if (coord->ordinal_active == coord->active && coord->ordinal_lists_on == coord->lists_on) {
        return coord->ordinal;
    }
    const unsigned int on = coord->lists_on;
    size_t ordinal = 0U;
    if ((coord->targets[coord->active].lists & on) != 0U) {
        for (size_t i = 0; i <= coord->active; i++) {
            ordinal += (coord->targets[i].lists & on) != 0U ? 1U : 0U;
        }
    }
    coord->ordinal = ordinal;
    coord->ordinal_active = coord->active;
    coord->ordinal_lists_on = coord->lists_on;
    return ordinal;
}

/* What the coordinator publishes whether or not a target is on air: the list's size and avoids, the operator hold, the
   target lists, and the configured gain, autogain and trunking a save writes and a resume runs. */
static void
trunk_scan_publish_configured(dsd_state* state, const dsd_trunk_scan_coord* coord) {
    trunk_scan_publish_lists(state, coord);
    const size_t avoided = trunk_scan_avoided_count(coord);
    state->trunk_scan_target_count = (uint16_t)(coord->count > UINT16_MAX ? UINT16_MAX : coord->count);
    state->trunk_scan_hold = coord->hold_active ? 1U : 0U;
    state->trunk_scan_entry_hold = coord->hold_active && coord->entry_hold ? 1U : 0U;
    state->trunk_scan_avoided_count = (uint16_t)(avoided > UINT16_MAX ? UINT16_MAX : avoided);
    state->trunk_scan_configured_gain = (int16_t)coord->configured_rtl_gain_value;
    state->trunk_scan_configured_autogain = coord->configured_tuner_autogain_on ? 1U : 0U;
    state->trunk_scan_configured_trunk_enable = coord->saved_trunk_enable ? 1U : 0U;
    /* Half of a trunk-scan avoid identity (issue #672), so it stays while paused, unlike scan_row_session. */
    state->trunk_scan_session = coord->session;
}

/* A paused scan (issue #671) names no target: no id, label (issue #644), ordinal or scan row (the "this channel"
   editors see none), no timing, and no target gain over the configured one. What it keeps for a resume and a save
   stays published. */
static void
trunk_scan_publish_paused(dsd_state* state, const dsd_trunk_scan_coord* coord) {
    trunk_scan_publish_configured(state, coord);
    state->trunk_scan_paused = 1U;
    state->trunk_scan_active_id[0] = '\0';
    state->trunk_scan_active_label[0] = '\0';
    state->trunk_scan_active_ordinal = 0U;
    state->trunk_scan_active_avoided = 0U;
    state->trunk_scan_active_list = 0U;
    state->trunk_scan_active_list_off = 0U;
    state->trunk_scan_active_lists = 0U;
    state->trunk_scan_rotation_ordinal = 0U;
    state->trunk_scan_gain_override = 0U;
    state->scan_row_session = 0U;
    state->scan_row_index = -1;
    state->scan_row_scanner = (uint8_t)DSD_SCAN_ROW_SCANNER_NONE;
    state->scan_row_editable = 0U;
    state->scan_row_edited = 0U;
    state->scan_row_listed = 0U;
    dsd_scan_timing_clear(state);
}

/* Publish which target the receiver is parked on, for the frontends that label the channel
 * being heard. Written on the decoder thread beside every other dsd_state field, so it
 * reaches the UI through the snapshot rather than through the coordinator. A paused scan
 * publishes its paused form instead, so every caller that edits the coordinator republishes
 * it as it stands. */
static void
trunk_scan_publish_active_target(dsd_state* state, dsd_trunk_scan_coord* coord) {
    if (!state || !coord || coord->active >= coord->count) {
        trunk_scan_clear_published_target(state);
        return;
    }
    if (coord->paused) {
        trunk_scan_publish_paused(state, coord);
        return;
    }
    const size_t ordinal = coord->active + 1U;
    DSD_SNPRINTF(state->trunk_scan_active_id, sizeof state->trunk_scan_active_id, "%s",
                 coord->targets[coord->active].target.id);
    DSD_SNPRINTF(state->trunk_scan_active_label, sizeof state->trunk_scan_active_label, "%s",
                 coord->targets[coord->active].target.label);
    state->trunk_scan_active_ordinal = (uint16_t)(ordinal > UINT16_MAX ? UINT16_MAX : ordinal);
    trunk_scan_publish_configured(state, coord);
    state->trunk_scan_paused = 0U;
    state->trunk_scan_active_avoided = coord->targets[coord->active].avoided ? 1U : 0U;
    const dsd_trunk_scan_target_runtime* on_air = &coord->targets[coord->active];
    state->trunk_scan_active_list = (uint8_t)(trunk_scan_representative_list(coord, on_air) + 1);
    state->trunk_scan_active_list_off = (on_air->lists & coord->lists_on) != 0U ? 0U : 1U;
    state->trunk_scan_active_lists = on_air->lists;
    state->trunk_scan_rotation_ordinal = trunk_scan_clamp_u16(trunk_scan_rotation_ordinal(coord));
    state->trunk_scan_gain_override = trunk_scan_active_target_sets_gain(coord) ? 1U : 0U;
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    const dsd_scan_option_values* listed = rt->profile ? &rt->profile->values : &rt->target.row_options;
    state->scan_row_session = coord->session;
    state->scan_row_index = (int32_t)coord->active;
    state->scan_row_scanner = (uint8_t)DSD_SCAN_ROW_SCANNER_TRUNK_SCAN;
    state->scan_row_editable =
        (uint16_t)dsd_scan_row_edit_fields(trunk_scan_target_mode(rt->target.type), coord->gain_editable);
    state->scan_row_edited = (uint16_t)dsd_scan_row_edit_fields_edited(&rt->edit);
    state->scan_row_listed = (uint16_t)dsd_scan_row_edit_fields_listed(listed, rt->target.rtl_gain_is_set);
}

// A user purge clears the live ledger; every parked target keeps its own copy,
// so scrub those as well or the next target switch restores entries the user
// just forgot. The key epoch is global and intentionally untouched.
static void
trunk_scan_clear_enc_lockout_snapshots(const dsd_state* state) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!coord) {
        return;
    }
    for (size_t i = 0; i < coord->count; i++) {
        DSD_MEMSET(coord->targets[i].snapshot.enc_lockout_entries, 0,
                   sizeof(coord->targets[i].snapshot.enc_lockout_entries));
    }
    DSD_MEMSET(coord->scratch_snapshot.enc_lockout_entries, 0, sizeof(coord->scratch_snapshot.enc_lockout_entries));
}

static const dsd_trunk_scan_coord*
trunk_scan_get_const(const dsd_state* state) {
    return (const dsd_trunk_scan_coord*)dsd_engine_scan_owned(state, 0);
}

#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
int
trunk_scan_test_target_embedded_keys_cleared(const dsd_state* state, size_t index) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (coord == NULL || index >= coord->count) {
        return 0;
    }
    dsd_key_set probe;
    dsd_key_set empty;
    DSD_MEMSET(&probe, 0, sizeof(probe));
    DSD_MEMSET(&empty, 0, sizeof(empty));
    probe.scalars = coord->targets[index].target.single_key_scalars;
    const int cleared = coord->targets[index].target.single_keys_present == 0U && dsd_key_set_equal(&probe, &empty);
    DSD_SECURE_ZERO(&probe, sizeof(probe));
    return cleared;
}
#endif

static int
trunk_scan_target_is_p25(const dsd_trunk_scan_target* target) {
    return target && trunk_scan_type_is_p25_class(target->type);
}

static int
trunk_scan_p25_sm_mode_from_ctx(const p25_sm_ctx_t* ctx) {
    switch (p25_sm_get_state(ctx)) {
        case P25_SM_ON_CC: return DSD_P25_SM_MODE_ON_CC;
        case P25_SM_TUNED:
            if (ctx->slots[0].voice_active || ctx->slots[1].voice_active) {
                return DSD_P25_SM_MODE_FOLLOW;
            }
            return ctx->vc_activity_seen ? DSD_P25_SM_MODE_HANG : DSD_P25_SM_MODE_ARMED;
        case P25_SM_HUNTING: return DSD_P25_SM_MODE_HUNTING;
        case P25_SM_IDLE: break;
    }
    return DSD_P25_SM_MODE_UNKNOWN;
}

static void
trunk_scan_sync_active_sm_mode(dsd_state* state, const dsd_trunk_scan_target_runtime* rt) {
    if (!state || !rt) {
        return;
    }
    state->p25_sm_mode = rt->target.type == DSD_TRUNK_SCAN_TARGET_P25_TRUNK
                             ? trunk_scan_p25_sm_mode_from_ctx(&rt->p25_ctx)
                             : DSD_P25_SM_MODE_UNKNOWN;
}

static int
trunk_scan_has_open_rtl_stream(const dsd_opts* opts, const dsd_state* state) {
    return opts && state && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx;
}

/* A radio input answers for itself: a rigctl peer beside a fixed-tuning input moves a receiver the scan does not hear. */
static int
trunk_scan_has_tuning_backend(const dsd_opts* opts, const dsd_state* state) {
    return opts && !dsd_opts_input_has_fixed_tuning(opts)
           && (opts->use_rigctl == 1 || trunk_scan_has_open_rtl_stream(opts, state));
}

/* The P25 class runs the CQPSK symbol output when the target's decoder does (state->rf_mod, decided before this is
 * asked; the stream's own rule, which reads DSD_NEO_CQPSK, decides where the tune switches family); the rate is the one the target's tune lands on, which differs from the live rate while the front end still
 * runs the analog family after an analog (nfm- or am-conventional) target, or while a retune that carries the digital
 * family is still outstanding (dsd_scan_mode_symbol_timing_rate_hz()). */
static int
trunk_scan_p25_cc_sps(const dsd_opts* opts, const dsd_state* state) {
    int sym_rate = (state && state->p25_cc_is_tdma == 1) ? 6000 : 4800;
    const int demod_rate = dsd_scan_mode_symbol_timing_rate_hz(opts, state, sym_rate, state && state->rf_mod == 1);
    return dsd_opts_compute_sps_rate(opts, sym_rate, demod_rate);
}

/* The chain a class runs and its channel filter (dsd_rtl_channel_profile_for()): the P25 class the CQPSK chain when @p
 * p25_cqpsk says so, or with -1 its decoder runs CQPSK (its P25 CQPSK or C4FM filter, as the engine's P25 chain asks
 * for them), TETRA DMO the CQPSK chain with the TETRA filter, every other class the FSK discriminator with its rate's
 * filter: 12.5 kHz at 4800 sym/s over four levels (DMR, NXDN96, YSF, M17), 6.25 kHz at 2400 sym/s (NXDN48, dPMR) or two
 * levels (D-STAR). */
static void
trunk_scan_landing_chain(dsd_trunk_scan_landing* l, int p25_cqpsk) {
    if (l->mode == DSD_SCAN_MODE_P25) {
        l->cqpsk = p25_cqpsk >= 0 ? p25_cqpsk : l->rf_mod == 1;
        l->channel_profile =
            l->cqpsk ? DSD_RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : DSD_RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
        return;
    }
    l->cqpsk = l->mode == DSD_SCAN_MODE_TETRA_DMO;
    l->channel_profile = dsd_rtl_channel_profile_for(NULL, l->symbol_rate_hz, l->levels, l->cqpsk ? 1 : 2);
}

int
dsd_trunk_scan_type_landing(dsd_trunk_scan_target_type type, dsd_trunk_scan_landing* out) {
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->mode = trunk_scan_target_mode(type);
    if (out->mode == DSD_SCAN_MODE_INHERIT || dsd_scan_mode_is_analog(out->mode)) {
        return 0;
    }
    const dsd_decode_mode_profile profile = dsd_scan_mode_profile(out->mode);
    out->symbol_rate_hz = profile.symbol_rate_hz;
    out->levels = profile.levels;
    out->sps_hunt_idx = (int)profile.sps_profile_index;
    out->rf_mod = dsd_scan_mode_auto_rf_mod(out->mode);
    trunk_scan_landing_chain(out, -1);
    return 1;
}

int
dsd_trunk_scan_landing_ted_agrees(const dsd_trunk_scan_landing* landing, int applied_ted_sps) {
    if (!landing || landing->symbol_rate_hz <= 0 || landing->complex_rate_hz <= 0 || landing->ted_sps <= 0
        || landing->complex_rate_hz % landing->symbol_rate_hz != 0) {
        return 0;
    }
    return applied_ted_sps <= 0 || applied_ted_sps == landing->ted_sps;
}

/* The decoder's modulation for a landing of @p target: a P25 target's own modulation, without one the chain
 * DSD_NEO_CQPSK names on a radio, as its retune asks for it (@p out_cqpsk: the chain, which -mg's slicer does not name,
 * issue #967), or under auto (or with no -m lock) the one it learned on this site (CQPSK for Phase 2 or a validated
 * CQPSK Phase 1), a GFSK target's gfsk, every other class's own under auto or with no lock
 * (dsd_scan_mode_auto_rf_mod()); otherwise the -m lock in force, from the options for P25 and the simplex
 * classes and as the decoder runs it (state->rf_mod) for DMR and NXDN: the lock keeps owning symbol slicing whatever
 * chain the class lands. */
static int
trunk_scan_landing_rf_mod(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target,
                          const dsd_trunk_scan_landing* l, int* out_cqpsk) {
    if (l->mode == DSD_SCAN_MODE_P25) {
        if (target->modulation == DSD_TRUNK_SCAN_MODULATION_CQPSK) {
            return 1;
        }
        if (target->modulation == DSD_TRUNK_SCAN_MODULATION_C4FM) {
            return 0;
        }
        const int override =
            target->modulation == DSD_TRUNK_SCAN_MODULATION_AUTO ? -1 : dsd_engine_p25_override_rf_mod(opts, out_cqpsk);
        if (override >= 0) {
            return override;
        }
        if (target->modulation == DSD_TRUNK_SCAN_MODULATION_AUTO || !opts->mod_cli_lock) {
            return (state->p25_cc_is_tdma == 1 || state->p25_p1_validated_rf_mod == 1) ? 1 : 0;
        }
        /* The lock in force, as the retune asks for it, not the modulation the target's snapshot was left with. */
        return dsd_opts_modulation(opts);
    }
    if (target->modulation == DSD_TRUNK_SCAN_MODULATION_GFSK) {
        return 2;
    }
    if (target->modulation == DSD_TRUNK_SCAN_MODULATION_AUTO || !opts->mod_cli_lock) {
        return l->rf_mod;
    }
    /* A simplex class under a -m lock: the lock's own modulation, from the options in force, never the rf_mod the
       target's snapshot just restored, which is whatever the decoder ran when the target was left. DMR and NXDN keep
       the decoder's, as they always have. */
    return trunk_scan_type_is_simplex_digital(target->type) ? dsd_opts_modulation(opts) : state->rf_mod;
}

/* The landing profile of @p target now (dsd_trunk_scan_landing): the class's facts, then what this landing decides
 * from the live decoder: the P25 class's rate (Phase 2 on a TDMA control channel) and learned modulation, the
 * modulation a -m lock keeps, and the two rates and their timings. The decoder is timed for the rate the tune lands on
 * (dsd_scan_mode_symbol_timing_rate_hz(), which records that decision on the scan scope for the retune to spend), and
 * the TED for the complex rate the front end runs. An analog target gets an empty profile: no symbol clock. */
static void
trunk_scan_resolve_landing(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target,
                           dsd_trunk_scan_landing* out) {
    if (!dsd_trunk_scan_type_landing(target->type, out)) {
        return;
    }
    if (out->mode == DSD_SCAN_MODE_P25 && state->p25_cc_is_tdma == 1) {
        out->symbol_rate_hz = 6000;
        out->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    }
    int p25_cqpsk = -1;
    out->rf_mod = trunk_scan_landing_rf_mod(opts, state, target, out, &p25_cqpsk);
    trunk_scan_landing_chain(out, p25_cqpsk);
    out->output_rate_hz = dsd_scan_mode_symbol_timing_rate_hz(opts, state, out->symbol_rate_hz, out->cqpsk);
    out->samples_per_symbol = dsd_opts_compute_sps_rate(opts, out->symbol_rate_hz, out->output_rate_hz);
    out->symbol_center = dsd_opts_symbol_center(out->samples_per_symbol);
    const int complex_rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    if (complex_rate_hz > 0) {
        out->complex_rate_hz = complex_rate_hz;
        out->ted_sps = dsd_opts_compute_sps_rate(opts, out->symbol_rate_hz, complex_rate_hz);
    }
}

/* Resolve the landing of @p rt and put it in force on the decoder: the hunt profile, the modulation and the timing.
 * The one place a landing writes them, after the target's snapshot is restored (which carries the timing the target
 * left with, under whatever class was on air then), so the incoming class's own always wins. Kept on @p rt for its
 * retune and for its readers on the decoder thread (dsd_engine_trunk_scan_active_landing()); the tuning layer's chain
 * reads the class part from the type (dsd_engine_trunk_scan_active_class_landing()). An analog target keeps the timing
 * in force: it has no symbol clock. */
static void
trunk_scan_apply_target_demod(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    if (!opts || !state || !rt) {
        return;
    }
    trunk_scan_resolve_landing(opts, state, &rt->target, &rt->landing);
    const dsd_trunk_scan_landing* l = &rt->landing;
    if (l->symbol_rate_hz <= 0) {
        return;
    }
    state->sps_hunt_idx = l->sps_hunt_idx;
    state->sps_hunt_counter = 0;
    state->rf_mod = l->rf_mod;
    dsd_state_set_symbol_timing(state, l->samples_per_symbol, l->symbol_center, l->symbol_rate_hz);
}

static void
trunk_scan_restore_saved_mod_gain_opts(dsd_opts* opts, const dsd_trunk_scan_coord* coord) {
    if (!opts || !coord) {
        return;
    }
    opts->mod_c4fm = coord->saved_mod_c4fm;
    opts->mod_qpsk = coord->saved_mod_qpsk;
    opts->mod_gfsk = coord->saved_mod_gfsk;
    opts->mod_p25p2_c4fm = coord->saved_mod_p25p2_c4fm;
    opts->mod_p25p2_profile_lock = coord->saved_mod_p25p2_profile_lock;
    opts->mod_cli_lock = coord->saved_mod_cli_lock;
    opts->rtl_gain_value = coord->configured_rtl_gain_value;
}

static void
trunk_scan_apply_target_mod_opts(dsd_opts* opts, const dsd_trunk_scan_target* target) {
    if (!target) {
        return;
    }
    /* The target's own class decides what auto means (issue #890), not DMR's GFSK for every class but P25. */
    dsd_scan_mode_apply_modulation(opts, trunk_scan_target_mode(target->type), (dsd_scan_modulation)target->modulation);
}

static void
trunk_scan_apply_target_gain_opts(dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt) {
    int db = 0;
    if (!opts || !rt || !trunk_scan_target_gain(rt, &db)) {
        return;
    }
    opts->rtl_gain_value = db;
}

static void
trunk_scan_apply_target_opts(dsd_opts* opts, const dsd_trunk_scan_coord* coord,
                             const dsd_trunk_scan_target_runtime* rt) {
    if (!opts || !coord || !rt) {
        return;
    }
    const dsd_trunk_scan_target* target = &rt->target;
    opts->rtl_gain_value = coord->configured_rtl_gain_value;
    trunk_scan_apply_target_mod_opts(opts, target);
    trunk_scan_apply_target_gain_opts(opts, rt);
    opts->trunk_is_tuned = 0;
    opts->trunk_enable = trunk_scan_target_is_trunked(target->type) ? 1 : 0;
}

static void
trunk_scan_seed_target_state(dsd_state* state, const dsd_trunk_scan_target* target, double now_m) {
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = now_m;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    state->p25_last_vc_tune_time = 0;
    state->p25_last_vc_tune_time_m = 0.0;
    state->dmr_rest_channel = -1;

    if (trunk_scan_type_anchors_p25_cc_freq(target->type)) {
        state->p25_cc_freq = (long int)target->frequency_hz;
        state->trunk_cc_freq = (long int)target->frequency_hz;
        (void)dsd_state_trunk_lcn_freq_write(state, 0, (long int)target->frequency_hz);
        dsd_state_trunk_lcn_count_raise(state, 1);
    } else if (target->type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
        state->p25_cc_freq = 0;
        state->trunk_cc_freq = (long int)target->frequency_hz;
        (void)dsd_state_trunk_lcn_freq_write(state, 0, (long int)target->frequency_hz);
        dsd_state_trunk_lcn_count_raise(state, 1);
    } else {
        state->p25_cc_freq = 0;
        state->trunk_cc_freq = 0;
    }
}

static void
trunk_scan_seed_empty_snapshot(dsd_trunk_scan_snapshot* snapshot, const dsd_opts* opts, const dsd_state* state) {
    if (!snapshot) {
        return;
    }
    trunk_scan_snapshot_clear(snapshot);
    if (!opts || !state || !opts->mod_cli_lock) {
        return;
    }
    snapshot->samples_per_symbol = state->samplesPerSymbol;
    snapshot->symbol_center = state->symbolCenter;
    snapshot->symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
    snapshot->rf_mod = state->rf_mod;
}

static int
trunk_scan_import_target_chan_csv(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                                  char* err, size_t err_sz) {
    const dsd_trunk_scan_target* target = &rt->target;
    if (!target->chan_csv[0]) {
        return 0;
    }
    dsd_opts* tmp_opts = (dsd_opts*)calloc(1, sizeof(*tmp_opts));
    if (!tmp_opts) {
        scan_set_error(err, err_sz, "failed to allocate channel import options for trunk scan target '%s'",
                       TRUNK_SCAN_SHOWN(rt));
        return -1;
    }
    *tmp_opts = *opts;
    DSD_SNPRINTF(tmp_opts->chan_in_file, sizeof tmp_opts->chan_in_file, "%s", target->chan_csv);
    tmp_opts->chan_in_file[sizeof tmp_opts->chan_in_file - 1] = '\0';
    int import_rc = csvChanImport(tmp_opts, state);
    /* A chan_csv `name` column is accepted but never shown under trunk scan: the per-target
     * snapshot carries the positional scan list and not the names, so a kept name would end
     * up over the next target's list. Drop them before that can happen. */
    dsd_state_trunk_lcn_name_free(state);
    /* Per-row key columns are likewise discarded: keys arrive per trunk-scan target, not
     * per chan_csv row, and a kept set would install on the wrong target's hop. */
    dsd_channel_modes_clear(state);
    dsd_state_trunk_lcn_keys_free(state);
    free(tmp_opts);
    if (import_rc != 0) {
        scan_set_error(err, err_sz, "failed to import chan_csv '%s' for trunk scan target '%s'", target->chan_csv,
                       TRUNK_SCAN_SHOWN(rt));
        return -1;
    }
    /* A DMR target's map makes its DMR record here, as the -C map does at start, before the build saves the target's
       snapshot: a checked grant for a mapped channel then keeps its Tier III evidence (the grant path never allocates
       the record), and the map's rows are the file's. */
    if (target->type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK || target->type == DSD_TRUNK_SCAN_TARGET_DMR_CONVENTIONAL) {
        dmr_t3_chan_note_map_loaded(state);
    }
    return 0;
}

/* The importer writes the store and seeds the live tables in place, and the build loop snapshots
 * both right after, so each target's plan travels with its snapshot and never reaches a peer. */
static int
trunk_scan_import_target_p25_bandplan(dsd_state* state, const dsd_trunk_scan_target_runtime* rt, char* err,
                                      size_t err_sz) {
    const dsd_trunk_scan_target* target = &rt->target;
    if (!target->p25_bandplan_csv[0]) {
        return 0;
    }
    if (csvP25BandplanImportPath(target->p25_bandplan_csv, state) != 0) {
        scan_set_error(err, err_sz, "failed to import p25_bandplan_csv '%s' for trunk scan target '%s'",
                       target->p25_bandplan_csv, TRUNK_SCAN_SHOWN(rt));
        return -1;
    }
    return 0;
}

static int
trunk_scan_load_profile(dsd_trunk_scan_target_runtime* rt, char* error, size_t error_size) {
    if (!rt->target.row_options.present) {
        return 0;
    }
    rt->profile = (dsd_scan_row_profile*)calloc(1, sizeof(*rt->profile));
    if (!rt->profile) {
        scan_set_error(error, error_size, "out of memory loading target options");
        return -1;
    }
    rt->profile->values = rt->target.row_options;
    if ((rt->profile->values.present & DSD_SCAN_OPT_GROUP)
        && dsd_tg_policy_load(rt->profile->values.group_file, &rt->profile->groups)) {
        scan_set_error(error, error_size, "failed to load group policy for target '%s'", TRUNK_SCAN_SHOWN(rt));
        return -1;
    }
    if ((rt->profile->values.present & DSD_SCAN_OPT_DMR_MAP) && rt->profile->values.dmr_map_file[0]
        && dsd_dmr_key_map_load(rt->profile->values.dmr_map_file, &rt->profile->dmr_map)) {
        scan_set_error(error, error_size, "failed to import DMR key mapping for target '%s'", TRUNK_SCAN_SHOWN(rt));
        return -1;
    }
    return 0;
}

/* A target's keys_hex_csv and keys_dec_csv, as one key set. The error names the file the load stopped at: with both
   given, the dec file may be the one refused. */
static int
trunk_scan_load_target_key_files(const dsd_opts* opts, dsd_trunk_scan_target_runtime* rt, char* err, size_t err_sz) {
    const char* failed = NULL;
    if (dsd_key_set_load_csv_naming(&rt->keys, rt->target.keys_hex_csv[0] != '\0' ? rt->target.keys_hex_csv : NULL,
                                    rt->target.keys_dec_csv[0] != '\0' ? rt->target.keys_dec_csv : NULL,
                                    opts->show_keys, &failed)
        == 0) {
        return 0;
    }
    if (failed != NULL) {
        scan_set_error(err, err_sz, "failed to import keys for trunk scan target '%s' from '%s'", TRUNK_SCAN_SHOWN(rt),
                       failed);
    } else {
        scan_set_error(err, err_sz, "failed to import keys for trunk scan target '%s'", TRUNK_SCAN_SHOWN(rt));
    }
    return -1;
}

static int
trunk_scan_build_target_runtime(dsd_trunk_scan_coord* coord, dsd_opts* opts, dsd_state* state,
                                const dsd_trunk_scan_target_list* list, char* err, size_t err_sz) {
    /* A watchdog tune still pending is the session's before the scan: reconciled now, it reaches no target. */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    dsd_trunk_scan_snapshot* empty_snapshot = &coord->scratch_snapshot;
    trunk_scan_seed_empty_snapshot(empty_snapshot, opts, state);
    double now_m = trunk_scan_now_m();

    /* coord->count is what coord->targets was sized to, so it -- not the caller's list --
     * bounds the fill. */
    const size_t build_count = list->count < coord->count ? list->count : coord->count;
    for (size_t i = 0; i < build_count; i++) {
        dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        rt->target = list->targets[i];
        if (trunk_scan_load_profile(rt, err, err_sz)) {
            return -1;
        }
        const int have_key_files = rt->target.keys_hex_csv[0] != '\0' || rt->target.keys_dec_csv[0] != '\0';
        if (rt->target.single_keys_present != 0U && have_key_files) {
            scan_set_error(err, err_sz, "trunk scan target '%s' combines direct keys with key CSV files",
                           TRUNK_SCAN_SHOWN(rt));
            return -1;
        }
        if (rt->target.single_keys_present != 0U) {
            rt->keys.present = 1U;
            rt->keys.keyloader = 0;
            rt->keys.scalars = rt->target.single_key_scalars;
            DSD_SECURE_ZERO(&rt->target.single_key_scalars, sizeof(rt->target.single_key_scalars));
            rt->target.single_keys_present = 0U;
        }
        trunk_scan_restore_saved_mod_gain_opts(opts, coord);
        trunk_scan_restore_snapshot(state, empty_snapshot);
        trunk_scan_apply_target_opts(opts, coord, rt);
        trunk_scan_apply_target_demod(opts, state, rt);
        trunk_scan_seed_target_state(state, &rt->target, now_m);
        if (trunk_scan_import_target_chan_csv(opts, state, rt, err, err_sz) != 0) {
            return -1;
        }
        if (trunk_scan_import_target_p25_bandplan(state, rt, err, err_sz) != 0) {
            return -1;
        }
        if (have_key_files && trunk_scan_load_target_key_files(opts, rt, err, err_sz) != 0) {
            return -1;
        }
        if (dsd_managed_use_profile(rt->target.row_options.key_profile_ref) < 0) {
            scan_set_error(err, err_sz, "the decryption profile of trunk scan target '%s' is %s", TRUNK_SCAN_SHOWN(rt),
                           dsd_managed_refusal());
            return -1;
        }
        DSD_SNPRINTF(rt->keys.profile_ref, sizeof(rt->keys.profile_ref), "%s", rt->target.row_options.key_profile_ref);
        p25_sm_init_ctx(&rt->p25_ctx, opts, state);
        dmr_sm_init_ctx(&rt->dmr_ctx, opts, state);
        trunk_scan_save_snapshot(state, &rt->snapshot);
        trunk_scan_note_chan_map_seq(coord, rt->snapshot.site.trunk_chan_map_seq);
        /* Nothing is parked yet: the first switch anchors the visit when its retune lands. */
        rt->visit_since_m = -1.0;
        rt->idle_since_m = now_m;
        rt->dwell_serviced_start_m = -1.0;
    }
    return 0;
}

static long int
trunk_scan_p25_retune_freq(const dsd_state* state, const dsd_trunk_scan_target* target) {
    if (state) {
        if (state->p25_cc_freq > 0) {
            return state->p25_cc_freq;
        }
        if (state->trunk_cc_freq > 0) {
            return state->trunk_cc_freq;
        }
    }
    return (long int)target->frequency_hz;
}

static long int
trunk_scan_dmr_retune_freq(const dsd_state* state, const dsd_trunk_scan_target* target) {
    if (state && state->trunk_cc_freq > 0) {
        return state->trunk_cc_freq;
    }
    return (long int)target->frequency_hz;
}

static long int
trunk_scan_retune_freq(const dsd_state* state, const dsd_trunk_scan_target* target) {
    if (!target) {
        return 0;
    }
    if (target->type == DSD_TRUNK_SCAN_TARGET_P25_TRUNK) {
        return trunk_scan_p25_retune_freq(state, target);
    }
    if (!trunk_scan_type_is_conventional(target->type)) {
        return trunk_scan_dmr_retune_freq(state, target);
    }
    return (long int)target->frequency_hz;
}

static dsd_trunk_tune_result
trunk_scan_retune_active(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                         uint64_t* out_request_id) {
    if (out_request_id) {
        *out_request_id = 0U;
    }
    const long int freq = trunk_scan_retune_freq(state, &rt->target);
    if (trunk_scan_type_is_analog(rt->target.type)) {
        /* No symbol clock: the tune queues the target's analog receive profile (its options already hold
         * the width), and no symbol rate ever reaches the SPS arithmetic. */
        rt->tune_analog_kind = opts->analog_demod;
        rt->tune_analog_width_hz = dsd_opts_analog_width_hz(opts);
        return dsd_engine_scan_tune_to_freq(opts, state, freq, 0, 1, out_request_id);
    }
    if (trunk_scan_type_is_conventional(rt->target.type)) {
        /* A TETRA DMO target whose chain cannot run is skipped at every visit, refused before any backend moves as an
           analog width the rate cannot filter is (issue #890). */
        if (trunk_scan_type_is_tetra(rt->target.type)
            && dsd_engine_scan_tetra_row_check(opts, state, dsd_engine_scan_dsp_rate_hz(opts, state), 0)
                   != DSD_ENGINE_TETRA_ROW_OK) {
            return DSD_TRUNK_TUNE_RESULT_FAILED;
        }
        /* The landing the switch just resolved and applied (trunk_scan_apply_target_demod()): every digital class
           queues its own symbol profile with this TED, the simplex classes included (issue #890). */
        return dsd_engine_scan_tune_to_freq(opts, state, freq, rt->landing.samples_per_symbol, 1, out_request_id);
    }
    /* Trunk targets re-park on their control channel; only the two axes differ per type. The park judges the move
       for the DMR calls' privacy and voice hold itself (trunk_scan_judge_park(): its restore, or a walk's or
       resume's switch once this retune is accepted), so the engine's tune hook leaves it to the park
       (dsd_trunk_tuning_caller_judges()), as the conventional tunes above run no judge. The park switches targets, so
       it lands on a new channel, as the conventional retunes above do (issue #899): the outgoing target's squelch gate
       does not run on the control channel until the decoder writes the incoming one's. */
    state->p25_cc_freq = trunk_scan_type_anchors_p25_cc_freq(rt->target.type) ? freq : 0;
    state->trunk_cc_freq = freq;
    /* A P25 control channel is timed for the rate its anchor's TDMA flag gives now. */
    const int cc_sps =
        trunk_scan_target_is_p25(&rt->target) ? trunk_scan_p25_cc_sps(opts, state) : rt->landing.samples_per_symbol;
    dsd_trunk_tuning_caller_judges_begin();
    dsd_trunk_tuning_new_channel_begin();
    const dsd_trunk_tune_result result = dsd_trunk_tuning_hook_tune_to_cc(opts, state, freq, cc_sps, out_request_id);
    dsd_trunk_tuning_new_channel_end();
    dsd_trunk_tuning_caller_judges_end();
    return result;
}

/*
 * Peer IDEN sharing (#402). Two scan targets that are sites of one P25 system (same WACN/SYS)
 * announce the same IDEN_UP tables, so an identifier one target has already learned is a valid
 * seed for the other. Fill empty slots or replace untyped FDMA with typed FDMA, from a parked peer's entry
 * that carries this system's identity, and only at trust 1: the over-the-air announcement on
 * this site confirms it, and an entry from a different system (or with no provenance at all)
 * never crosses. Everything else in the snapshots stays isolated per target.
 */
static int
trunk_scan_share_peer_iden_slot(const dsd_trunk_scan_coord* coord, size_t self, unsigned long long wacn,
                                unsigned long long sysid, int iden, int is_tdma, int skip_untyped,
                                p25_iden_entry_t* live) {
    for (size_t j = 0; j < coord->count; j++) {
        if (j == self) {
            continue;
        }
        const dsd_trunk_scan_snapshot* peer = &coord->targets[j].snapshot;
        const p25_iden_entry_t* src = is_tdma ? &peer->site.p25_iden_tdma[iden] : &peer->site.p25_iden_fdma[iden];
        if (!src->populated || !dsd_p25_iden_params_usable(src->base_freq, src->chan_spac)) {
            continue;
        }
        if ((src->wacn == 0ULL && src->sysid == 0ULL) || src->wacn != wacn || src->sysid != sysid) {
            continue;
        }
        if (skip_untyped && (src->flags & P25_IDEN_F_UNTYPED)) {
            continue;
        }
        *live = *src;
        live->trust = 1;
        live->populated = 1;
        return 1;
    }
    return 0;
}

static int
trunk_scan_share_peer_fdma(const dsd_trunk_scan_coord* coord, size_t self, dsd_state* state, int iden) {
    p25_iden_entry_t* fdma = &state->p25_iden_fdma[iden];
    const int occupied = fdma->populated;
    if (occupied && !(fdma->flags & P25_IDEN_F_UNTYPED)) {
        return 0;
    }
    /* A typed peer first, from any peer; an untyped fallback only into an empty slot, only while no TDMA entry
       applies, and only when no peer has a typed one. */
    if (!trunk_scan_share_peer_iden_slot(coord, self, state->p2_wacn, state->p2_sysid, iden, 0, 1, fdma)
        && (occupied || dsd_state_p25_iden_tdma_applies(state, iden)
            || !trunk_scan_share_peer_iden_slot(coord, self, state->p2_wacn, state->p2_sysid, iden, 0, 0, fdma))) {
        return 0;
    }
    state->p25_chan_tdma_explicit[iden] |= 0x01;
    return occupied ? 2 : 1; // replacement or fill
}

static void
trunk_scan_share_peer_idens(const dsd_trunk_scan_coord* coord, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    if (!coord || !state || !rt) {
        return;
    }
    rt->iden_share_wacn = state->p2_wacn;
    rt->iden_share_sysid = state->p2_sysid;
    if (rt->target.type != DSD_TRUNK_SCAN_TARGET_P25_TRUNK || coord->count < 2
        || (state->p2_wacn == 0ULL && state->p2_sysid == 0ULL)) {
        return;
    }
    const size_t self = (size_t)(rt - coord->targets);
    int shared = 0;
    for (int iden = 0; iden < 16; iden++) {
        if (!state->p25_iden_tdma[iden].populated
            && trunk_scan_share_peer_iden_slot(coord, self, state->p2_wacn, state->p2_sysid, iden, 1, 0,
                                               &state->p25_iden_tdma[iden])) {
            state->p25_chan_tdma_explicit[iden] |= 0x02;
            shared++;
        }
        int invalidate = dsd_state_p25_iden_reconcile(state, iden);
        const int fdma_shared = trunk_scan_share_peer_fdma(coord, self, state, iden);
        invalidate |= fdma_shared == 2;
        shared += fdma_shared != 0;
        if (invalidate) {
            dsd_state_p25_invalidate_iden_chan_map(state, iden);
        }
    }
    if (shared > 0) {
        LOG_INFO("NOTICE: Trunk scan target '%s' seeded %d P25 identifier(s) from peer targets on WACN %05llX SYS "
                 "%03llX\n",
                 TRUNK_SCAN_SHOWN(rt), shared, state->p2_wacn, state->p2_sysid);
    }
}

/*
 * Per-target keys ride the scan key swap: a keyed target installs its set, an
 * unkeyed one hands the foreground keyring back to the globals. Trunk scan
 * never bumps the lockout key epoch -- every target carries its own lockout
 * ledger snapshot, so no global invalidation is owed on a switch.
 *
 * Every allocation a switch needs (scan-mode scope, group scope, key copies) happens here,
 * before the outgoing target's snapshot is saved or anything else moves, so a failure
 * leaves the receiver exactly where it was and the caller can simply try another target.
 */
static int
trunk_scan_prepare_switch(const dsd_opts* opts, dsd_state* state, const dsd_key_set* keys,
                          dsd_scan_key_change* change) {
    if (dsd_scan_mode_begin(opts, state) || dsd_scan_groups_begin(state)) {
        return -1;
    }
    return dsd_scan_key_change_prepare(state, keys, change);
}

/* TRUNK_SCAN_PREPARE_FAILED: the receiver never left the active target; nothing was saved, published or retuned.
   TRUNK_SCAN_RETUNE_DEFERRED: the target was installed and its retune deferred behind another owner's, which every
   caller takes as a failed retune (-1). */
enum { TRUNK_SCAN_PREPARE_FAILED = -2, TRUNK_SCAN_RETUNE_DEFERRED = -3 };

/*
 * Anchor the per-visit cap at the instant the receiver actually parked. `parked_m` is the
 * tuner's own completion stamp when one exists, and is believed only while it lies in the
 * coordinator's past: a stamp from any other clock -- or one recorded after this read -- could
 * only lengthen the visit, and the tick measures against trunk_scan_now_m() alone.
 */
static void
trunk_scan_arm_visit(dsd_trunk_scan_target_runtime* rt, double parked_m) {
    const double now_m = trunk_scan_now_m();
    rt->visit_since_m = (parked_m > 0.0 && parked_m <= now_m) ? parked_m : now_m;
    rt->visit_rearm_pending = 0;
    rt->retry_released_park = 0;
}

/* The retune to @p rt completed: the target is confirmed on air (issue #644), and a conventional one is on its own
   frequency, which an analog call on audio input is heard on (issue #667 D9). A trunked target's park is its control
   channel, never a call's frequency, so it names none. */
static void
trunk_scan_note_landing(dsd_state* state, const dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt,
                        uint64_t request) {
    const uint32_t hz = trunk_scan_type_is_conventional(rt->target.type) ? rt->target.frequency_hz : 0U;
    dsd_engine_scan_landing_note_target(state, (int)(rt - coord->targets), coord->session, hz, request);
    state->run_landed = 1U; // the run's first landing is used up; a tune still pending or one that failed leaves it
}

/*
 * Hand the tuned carrier back before the receiver is moved off it. Only a forced advance owes
 * this: an ordinary rotation leaves a row that is not following anything. Both trunked state
 * machines come to rest on their control channel without tuning -- the coordinator owns the
 * tuner and is already moving it -- and the shared call-state release then clears what the
 * protocol layer does not: the canonical call rows, the VC mirrors and trunk_is_tuned.
 */
static void
trunk_scan_release_active_carrier(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    if (!opts || !state || !rt) {
        return;
    }
    /* Whose carrier it is, from the type's axes: a trunked state machine's, or the shared call state alone. */
    switch ((trunk_scan_carrier_owner)trunk_scan_type_axes_of(rt->target.type)->carrier) {
        case TRUNK_SCAN_CARRIER_P25_SM: p25_sm_abandon_carrier(&rt->p25_ctx, opts, state, "scan-visit-limit"); break;
        case TRUNK_SCAN_CARRIER_DMR_SM: dmr_sm_abandon_carrier(&rt->dmr_ctx, opts, state, "scan-visit-limit"); break;
        case TRUNK_SCAN_CARRIER_SHARED: break;
    }
    dsd_engine_release_tuned_call_state(opts, state);
    rt->last_allowed_activity_m = 0.0;
}

/* A forced advance's release of the carrier it leaves (#507): the park that follows judges the move for the DMR calls'
   privacy and voice hold, once (trunk_scan_judge_park()), so the release leaves both to it
   (dsd_trunk_tuning_caller_judges()). */
static void
trunk_scan_release_for_park(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    dsd_trunk_tuning_caller_judges_begin();
    trunk_scan_release_active_carrier(opts, state, rt);
    dsd_trunk_tuning_caller_judges_end();
}

/* The idle dwell runs from the park's landing, as the visit does (discussion #717): the retune armed it when it was
   asked for, and a tune that blocks (rigctl) or completes later would otherwise count its latency as listening time.
   A dwell disarmed since (an operator's hold toggled, activity reported) stays disarmed, so the next tick grants it
   fresh from then. */
static void
trunk_scan_arm_idle_at_landing(dsd_trunk_scan_target_runtime* rt) {
    if (rt->idle_since_m >= 0.0 && rt->visit_since_m >= 0.0) {
        rt->idle_since_m = rt->visit_since_m;
    }
}

/*
 * Close out a retune the tuner accepted. A request still in flight is remembered so the tick can
 * resolve it later; one the backend already completed anchors the visit at the stamp it completed
 * on. A P25 target additionally hands its state machine the same request, so the control-channel
 * acquisition the SM waits on is the one the coordinator asked for.
 */
static void
trunk_scan_arm_tune_completion(dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord,
                               dsd_trunk_scan_target_runtime* rt, dsd_trunk_tune_result tune_result,
                               uint64_t tune_request_id) {
    const int p25 = rt->target.type == DSD_TRUNK_SCAN_TARGET_P25_TRUNK;
    if (tune_result == DSD_TRUNK_TUNE_RESULT_PENDING && tune_request_id != 0U) {
        if (p25) {
            (void)p25_sm_await_pending_cc_tune(&rt->p25_ctx, opts, state, tune_request_id, "scan-retune");
        }
        /* The P25 SM can observe completion before the scan coordinator's
         * next tick. Track the same request here so dwell still restarts. */
        rt->tune_request_id = tune_request_id;
        rt->tune_pending = 1;
        dsd_engine_scan_quiet_note_change(state);
        const long int hz = trunk_scan_retune_freq(state, &rt->target);
        rt->tune_hz = hz > 0 && (unsigned long)hz <= UINT32_MAX ? (uint32_t)hz : 0U;
        return;
    }
    rt->tune_request_id = 0U;
    rt->tune_pending = 0;
    if (dsd_trunk_tune_result_is_complete(tune_result)) {
        trunk_scan_note_landing(state, coord, rt, tune_request_id);
    }
    double completed_m = 0.0;
    (void)dsd_trunk_tuning_request_status(tune_request_id, &completed_m);
    if (p25) {
        if (completed_m <= 0.0) {
            completed_m = trunk_scan_now_m();
        }
        (void)p25_sm_restart_pending_cc_acquisition(&rt->p25_ctx, opts, state, completed_m, "scan-retune");
    }
    trunk_scan_arm_visit(rt, completed_m);
    trunk_scan_arm_idle_at_landing(rt);
}

/* An RTL stream that has published no DSP rate yet: an analog target's width cannot be checked, so the checks wait. */
#define TRUNK_SCAN_ANALOG_CHECK_DEFERRED (-1)

static int
trunk_scan_analog_check_rate(const dsd_opts* opts, const dsd_state* state) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    return (opts->audio_in_type == AUDIO_IN_RTL && rate_hz <= 0) ? TRUNK_SCAN_ANALOG_CHECK_DEFERRED : rate_hz;
}

/* @p shown: how the target is named (TRUNK_SCAN_SHOWN() once its runtime exists, else TRUNK_SCAN_TARGET_SHOWN()). */
static void
trunk_scan_analog_target_label(const char* shown, char* label, size_t label_size) {
    DSD_SNPRINTF(label, label_size, "Trunk scan target '%s'", shown);
}

/* Hold an analog target's width to @p dsp_rate_hz, counting it in @p skipped (for the status line) when that skips it
 * at every visit. @p configured_changed: 0 names the target, else it is named again only when it runs a configured
 * width that changed and is counted otherwise (dsd_engine_scan_row_named_again()). */
static void
trunk_scan_warn_analog_width(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target,
                             const char* shown, const dsd_scan_option_values* values, int dsp_rate_hz,
                             unsigned configured_changed, dsd_engine_scan_skipped* skipped) {
    char label[96];
    char brief[DSD_ANALOG_ERROR_TEXT_MAX];
    trunk_scan_analog_target_label(shown, label, sizeof label);
    const int kind = dsd_scan_mode_analog_kind(trunk_scan_target_mode(target->type));
    const int target_skipped =
        dsd_engine_scan_row_named_again(values, kind, configured_changed)
            ? dsd_engine_scan_warn_analog_width(opts, state, values, kind, dsp_rate_hz, label, brief, sizeof brief)
                  == DSD_ENGINE_SCAN_WIDTH_SKIPPED
            : dsd_engine_scan_analog_width_skipped(opts, state, values, kind, dsp_rate_hz, brief, sizeof brief);
    if (target_skipped) {
        dsd_engine_scan_skipped_add(skipped, label, brief);
    }
}

/* Why the list-wide checks name a TETRA DMO target of @p type at DSP rate @p rate_hz (issue #890): its cause when the
 * scan skips it at every visit, else DSD_ENGINE_TETRA_ROW_OK (a cause that only waits for the radio's rate included). */
static dsd_engine_tetra_row
trunk_scan_tetra_warn_cause(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_target_type type,
                            int rate_hz) {
    const dsd_engine_tetra_row why = trunk_scan_type_tetra_skip(opts, state, type, rate_hz > 0 ? rate_hz : 0);
    return dsd_engine_scan_tetra_row_waits(why) ? DSD_ENGINE_TETRA_ROW_OK : why;
}

/* Name a TETRA DMO target the scan skips at every visit at DSP rate @p rate_hz (issue #890), as an analog target's
 * width is named, counting it in @p skipped for the status line. A rate the radio has not published yet is named once it
 * is, should the target still be skipped then. The log line shares the on-air judge's once-per-session record
 * (@p warned, dsd_trunk_scan_target_runtime::tetra_warned; NULL at the start, before the runtimes exist, whose marks
 * the start sets after), so a target named on air is not named again when the rate moves, nor the other way round;
 * the status line still counts every target skipped. */
static void
trunk_scan_warn_tetra_target(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target,
                             const char* shown, int rate_hz, int* warned, dsd_engine_scan_skipped* skipped) {
    const dsd_engine_tetra_row why = trunk_scan_tetra_warn_cause(opts, state, target->type, rate_hz);
    if (why == DSD_ENGINE_TETRA_ROW_OK) {
        return;
    }
    char text[DSD_ENGINE_TETRA_ROW_TEXT_MAX];
    if (!warned || !*warned) {
        dsd_engine_scan_tetra_row_text(opts, why, rate_hz, 0, text, sizeof text);
        LOG_WARN("WARNING: Trunk scan target '%s': %s; it is skipped at every visit%s.\n", shown, text,
                 why == DSD_ENGINE_TETRA_ROW_INPUT ? "" : " until then");
    }
    if (warned) {
        *warned = 1;
    }
    char label[96];
    trunk_scan_analog_target_label(shown, label, sizeof label);
    dsd_engine_scan_tetra_row_text(opts, why, rate_hz, 1, text, sizeof text);
    dsd_engine_scan_skipped_add(skipped, label, text);
}

/* The retune skips an analog target whose width the DSP rate cannot fit without a word (dsd_engine_scan_tune_to_freq()),
 * so the analog targets' widths are named again whenever that rate has changed since they were checked -- the operator
 * changed the RTL DSP bandwidth -- or first became known, and the widths of the targets that run the configured NFM or
 * AM width whenever that width has changed (a width command, a config apply); the status line still counts every
 * target skipped, those with a width of their own included. Their squelch was named when the scan started. */
static void
trunk_scan_recheck_analog_targets(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    const int rate_hz = trunk_scan_analog_check_rate(opts, state);
    const int nfm_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM);
    const int am_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM);
    const unsigned configured_changed = (nfm_hz != coord->analog_checked_nfm_hz ? 1U << DSD_ANALOG_DEMOD_FM : 0U)
                                        | (am_hz != coord->analog_checked_am_hz ? 1U << DSD_ANALOG_DEMOD_AM : 0U);
    if (rate_hz == TRUNK_SCAN_ANALOG_CHECK_DEFERRED
        || (rate_hz == coord->analog_checked_rate_hz && configured_changed == 0U)) {
        return;
    }
    const int same_rate = rate_hz == coord->analog_checked_rate_hz;
    coord->analog_checked_rate_hz = rate_hz;
    coord->analog_checked_nfm_hz = nfm_hz;
    coord->analog_checked_am_hz = am_hz;
    dsd_engine_scan_skipped skipped = {0};
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target* target = &coord->targets[i].target;
        if (trunk_scan_type_is_analog(target->type)) {
            dsd_scan_option_values scratch;
            trunk_scan_warn_analog_width(opts, state, target, TRUNK_SCAN_SHOWN(&coord->targets[i]),
                                         trunk_scan_target_values(&coord->targets[i], &scratch), rate_hz,
                                         same_rate ? configured_changed : 0U, &skipped);
        } else if (!same_rate && trunk_scan_type_is_tetra(target->type)) {
            /* A TETRA DMO target's chain follows the rate, not a configured width (issue #890). */
            trunk_scan_warn_tetra_target(opts, state, target, TRUNK_SCAN_SHOWN(&coord->targets[i]), rate_hz,
                                         &coord->targets[i].tetra_warned, &skipped);
        }
    }
    dsd_engine_scan_note_skipped_rows(state, &skipped);
}

/* Whether the retune refuses an analog target's width at the published DSP rate before any backend moves
 * (dsd_engine_scan_tune_to_freq()): the width in force once the target's options apply, its own or the configured width
 * of its kind it runs, where dsd_engine_scan_width_refused() refuses it (that rate cannot filter it, or
 * DSD_NEO_CHANNEL_LPF=0). trunk_scan_recheck_analog_targets(), which runs before every retune, has named such a target
 * for that rate and width already, and that it is skipped at every visit, so the failed visit adds nothing. */
static int
trunk_scan_analog_width_refused(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target) {
    if (!trunk_scan_type_is_analog(target->type) || !dsd_opts_is_analog_family(opts)) {
        return 0;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    return rate_hz > 0
           && dsd_engine_scan_width_refused(opts, opts->analog_demod, dsd_opts_analog_width_hz(opts), rate_hz, NULL,
                                            0U);
}

/* Whether the retune skips @p target before any backend moves (trunk_scan_analog_width_refused()): an analog target
 * whose width, of the kind its type's demodulator runs, the front end refuses at the published @p rate_hz. */
static int
trunk_scan_target_width_skipped(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                                int rate_hz) {
    if (rate_hz <= 0 || !trunk_scan_type_is_analog(rt->target.type)) {
        return 0;
    }
    const int kind = dsd_scan_mode_analog_kind(trunk_scan_target_mode(rt->target.type));
    dsd_scan_option_values scratch;
    return dsd_engine_scan_analog_width_skipped(opts, state, trunk_scan_target_values(rt, &scratch), kind, rate_hz,
                                                NULL, 0U);
}

/* Why the scan cannot visit TETRA DMO target @p rt at DSP rate @p rate_hz (issue #890), the one answer every walk and
   count (trunk_scan_target_skipped()), a typed frequency's pick and its published reason read: the target on air with its park landed
   (dsd_engine_trunk_scan_target_confirmed()) by what the stream applied for it, its landed verdict
   (trunk_scan_judge_tetra_on_air() judges it the same way), so a frequency typed for a target the scan is already
   leaving for its TED or chain is refused rather than held; any other target prospectively
   (trunk_scan_type_tetra_skip()), since its park sets its own TED and chain. OK for any other type. */
static dsd_engine_tetra_row
trunk_scan_target_tetra_skip(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                             const dsd_trunk_scan_target_runtime* rt, int rate_hz) {
    if (!trunk_scan_type_is_tetra(rt->target.type)) {
        return DSD_ENGINE_TETRA_ROW_OK;
    }
    const int on_air = dsd_engine_trunk_scan_target_confirmed(state, (int)(rt - coord->targets));
    return dsd_engine_scan_tetra_row_check(opts, state, rate_hz, on_air);
}

/* Whether the scan skips @p rt at every visit, the rule every candidate walk and count applies: an analog target
 * whose width the DSP rate at @p rate_hz cannot filter (trunk_scan_target_width_skipped()), or a TETRA DMO target
 * whose chain cannot run (trunk_scan_target_tetra_skip(), issue #890: the target on air by its landed verdict, so a
 * list toggle or an avoid never counts as usable a target the scan is leaving for its TED or chain). */
static int
trunk_scan_target_skipped(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                          const dsd_trunk_scan_target_runtime* rt, int rate_hz) {
    return trunk_scan_target_width_skipped(opts, state, rt, rate_hz)
           || trunk_scan_target_tetra_skip(opts, state, coord, rt, rate_hz) != DSD_ENGINE_TETRA_ROW_OK;
}

/* Whether @p rt is in the rotation (issue #697): a list that holds it is switched on and the operator has not avoided
 * it. The one predicate every candidate walk and count below starts from; a target out of the rotation keeps
 * everything it learned and is passed over until both hold again. A target several lists hold stays in while any of
 * them is on. */
static int
trunk_scan_target_in_rotation(const dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt) {
    return !rt->avoided && (rt->lists & coord->lists_on) != 0U;
}

/* Whether the target on air is out of the rotation, and so owes a departure (trunk_scan_service_departure()). */
static int
trunk_scan_active_out_of_rotation(const dsd_trunk_scan_coord* coord) {
    if (coord->active >= coord->count) {
        return 0;
    }
    /* A TETRA DMO target whose chain cannot run on air leaves as one out of the rotation does (issue #890). */
    const dsd_engine_tetra_row skip = (dsd_engine_tetra_row)coord->active_tetra_skip;
    return !trunk_scan_target_in_rotation(coord, &coord->targets[coord->active])
           || (skip != DSD_ENGINE_TETRA_ROW_OK && !dsd_engine_scan_tetra_row_waits(skip));
}

/* Whether the advance would try @p alt in place of the target on air: in the rotation, not cooling down from a failed
 * retune, and not a target the retune skips at every visit (trunk_scan_target_skipped(): an analog width the published
 * @p rate_hz cannot filter, a TETRA DMO chain that cannot run), which the advance would only switch away and back
 * for. */
static int
trunk_scan_alternate_is_candidate(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                  const dsd_trunk_scan_target_runtime* alt, int rate_hz, double now_m) {
    return trunk_scan_target_in_rotation(coord, alt) && alt->retry_until_m <= now_m
           && !trunk_scan_target_skipped(opts, state, coord, alt, rate_hz);
}

/* The first list at or after @p l (0-based) of mask @p lists (bit l for list l), or trunk_scan_list_end(). The
 * existence walks below go list by list over the members of the lists of a mask, never over a list outside it, so a
 * target only lists that are off hold is never looked at. A target several lists of the mask hold is looked at in the
 * first of them only (trunk_scan_member_seen()). */
static int
trunk_scan_next_list_in(const dsd_trunk_scan_coord* coord, int l, unsigned int lists) {
    const int end = trunk_scan_list_end(coord);
    while (l < end && (lists & (1U << l)) == 0U) {
        l++;
    }
    return l;
}

/* Whether a walk of the members of the lists of mask @p lists has looked at @p rt already, in a list before list
 * @p l (0-based): one of those holds it. */
static int
trunk_scan_member_seen(const dsd_trunk_scan_target_runtime* rt, int l, unsigned int lists) {
    return (rt->lists & lists & ((1U << l) - 1U)) != 0U;
}

/* Whether a target list @p l (0-based) holds, other than the one on air, would be tried in its place
   (trunk_scan_alternate_is_candidate()). */
static int
trunk_scan_list_has_alternate(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, int l,
                              int rate_hz, double now_m) {
    const dsd_trunk_scan_list_entry* entry = &coord->lists[l];
    for (size_t r = 0; r < entry->member_count; r++) {
        const size_t i = entry->members[r];
        if (i >= coord->count) {
            continue;
        }
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
#if defined(DSD_TRUNK_SCAN_TEST_CLOCK)
        g_trunk_scan_alternate_walk_off_list_steps += (rt->lists & coord->lists_on) == 0U ? 1U : 0U;
#endif
        if (i != coord->active && !trunk_scan_member_seen(rt, l, coord->lists_on)
            && trunk_scan_alternate_is_candidate(opts, state, coord, rt, rate_hz, now_m)) {
            return 1;
        }
    }
    return 0;
}

/* Somewhere else to go: the same candidate filter trunk_scan_advance_candidate() applies
 * (trunk_scan_alternate_is_candidate()), so the cap can never fire on a rotation the advance would refuse. An alternate
 * out of the rotation (every list holding it off, or avoided for the session), still cooling down from a failed
 * retune, or skipped at every visit for a width the DSP rate cannot filter is not an alternate. The visit cap and the
 * receive expiry ask at every burst boundary of a held carrier, so the walk covers only the members of the lists that
 * are on: a target another list on holds is found though its owner is off, and one only lists that are off hold is
 * never looked at. */
static int
trunk_scan_visit_alternate_is_eligible(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                       double now_m) {
    if (coord->count < 2) {
        return 0;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    for (int l = trunk_scan_next_list_in(coord, 0, coord->lists_on); l < trunk_scan_list_end(coord);
         l = trunk_scan_next_list_in(coord, l + 1, coord->lists_on)) {
        if (trunk_scan_list_has_alternate(opts, state, coord, l, rate_hz, now_m)) {
            return 1;
        }
    }
    return 0;
}

/* The distinct targets the rotation could reach besides @p except (coord->count for none) were the lists of mask
 * @p lists the ones on (bit l for list l: coord->lists_on as it stands, or a toggle's proposed mask): not avoided and
 * not skipped at every visit for a width the published DSP rate cannot filter, cooling down or not, each counted once
 * however many of those lists hold it. What avoid's and a list toggle's last-usable refusals count, so neither leaves
 * the operator on a target the scan can only pass over. Walks only the members of the lists of the mask. */
static size_t
trunk_scan_usable_count(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, size_t except,
                        unsigned int lists) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    size_t usable = 0U;
    for (int l = trunk_scan_next_list_in(coord, 0, lists); l < trunk_scan_list_end(coord);
         l = trunk_scan_next_list_in(coord, l + 1, lists)) {
        const dsd_trunk_scan_list_entry* entry = &coord->lists[l];
        for (size_t r = 0; r < entry->member_count; r++) {
            const size_t i = entry->members[r];
            const dsd_trunk_scan_target_runtime* rt = i < coord->count ? &coord->targets[i] : NULL;
            usable += rt != NULL && i != except && !rt->avoided && !trunk_scan_member_seen(rt, l, lists)
                      && !trunk_scan_target_skipped(opts, state, coord, rt, rate_hz);
        }
    }
    return usable;
}

/* Whether targets @p a and @p b are one channel: the same type on the same frequency, which two lists may both hold
 * (issue #697). */
static int
trunk_scan_targets_are_copies(const dsd_trunk_scan_target_runtime* a, const dsd_trunk_scan_target_runtime* b) {
    return a->target.type == b->target.type && a->target.frequency_hz == b->target.frequency_hz;
}

/* trunk_scan_prepare_switch() for a switch to @p rt. One that cannot be prepared cools its target down as a failed
   retune does (issue #697), so the advance, the departure and a resume walk pass it over for a while rather
   than trying it again at once. */
static int
trunk_scan_prepare_target_switch(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                                 dsd_scan_key_change* change) {
    if (trunk_scan_prepare_switch(opts, state, &rt->keys, change)) {
        rt->retry_until_m = trunk_scan_now_m() + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        return -1;
    }
    return 0;
}

/* A park gets past its preparation. The receiver leaves the target it is on: only a retune that completes says where it
   is next (issue #667 D9). And another park begins: an entry waiting on one is no longer the operator's last word
   (issue #644); a go-to sets its own once this park is in flight. */
static void
trunk_scan_park_begins(dsd_state* state) {
    dsd_engine_scan_landing_forget(state);
    dsd_engine_scan_entry_intent_cancel(state);
}

/* Whether a canonical call is active on either slot: the analog call's included. */
static int
trunk_scan_call_active(const dsd_state* state) {
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE) {
            return 1;
        }
    }
    return 0;
}

/* The tuner leaves the carrier on air (issue #575), once the switch ended the outgoing target's calls. Their commits
   closed their recordings; audio no call owns closes too, so the incoming carrier's never joins it (issue #809 B4). The
   snapshots carry each target's codes and caches; what the decoders gathered on that carrier (confirmation evidence,
   half-built assemblies such as an NXDN SACCH superframe) is in none of them, and the incoming carrier's pieces would
   complete it, so it goes. So does the identity it received: the incoming target's carrier names its own. And the
   dibits the frame sync and the decoders hold buffered from the outgoing carrier head no frame of the incoming one. Nor
   does the DMR RAS evidence (no target snapshot holds it). The digital voice level starts the incoming carrier's
   reception at its start gain (issue #518). */
static void
trunk_scan_leave_carrier(dsd_opts* opts, dsd_state* state) {
    dsd_event_flush_orphan_recordings(opts, state);
    dsd_engine_forget_carrier_decoding(opts, state);
    nxdn_cipher_leave_carrier(state);
    dsd_voice_level_reset(state, -1);
    dsd_rxid_reset(state);
    dmr_ras_reset(state);
    dsd_state_note_carrier_change(state);
}

/* trunk_scan_switch_to()'s entry into the scope of the target it switches to: its state, options, keys and
   demodulator. */
static void
trunk_scan_enter_target_scope(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                              dsd_trunk_scan_target_runtime* rt, dsd_scan_key_change* key_change) {
    /* The scope was reserved by the prepare and every target type maps to a valid mode. */
    (void)dsd_scan_mode_enter(opts, state, trunk_scan_target_mode(rt->target.type));
    trunk_scan_restore_target_snapshot(coord, state, rt);
    trunk_scan_share_peer_idens(coord, state, rt);
    trunk_scan_apply_target_opts(opts, coord, rt);
    dsd_scan_mode_target_modulation(state, (dsd_scan_modulation)rt->target.modulation);
    (void)dsd_scan_key_change_commit(state, key_change);
    dsd_scan_option_values values_scratch;
    (void)dsd_scan_mode_options(opts, state, trunk_scan_target_values(rt, &values_scratch));
    dsd_engine_scan_ensure_output(opts, state);
    dsd_scan_groups_enter(state, rt->profile);
    (void)dsd_scan_maps_enter(state, rt->profile);
    trunk_scan_apply_target_demod(opts, state, rt);
    trunk_scan_sync_active_sm_mode(state, rt);
    dsd_frame_sync_reset_acquisition(opts, state, 0);
}

/* The switch makes target @p next the one on air, the receiver having left the outgoing carrier. A session with a TETRA
   DMO target holds the TETRA state from its first park, and starts every visit from it cold (issue #890): a target of
   another family leaves it dormant, never freed. The incoming target's TETRA chain is judged once it lands
   (trunk_scan_judge_tetra_on_air()). */
static void
trunk_scan_enter_target(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t next) {
    dsd_engine_scan_tetra_landing(opts, state, coord->has_tetra);
    coord->active = next;
    coord->active_tetra_skip = DSD_ENGINE_TETRA_ROW_OK;
    coord->gain_editable = trunk_scan_gain_editable(opts);
}

/* Whether a failed retune of @p target was the scan's own skip, named already by the start's and the rate recheck's
   warnings: a width the front end refuses at the rate (trunk_scan_analog_width_refused()), or a TETRA DMO chain that
   cannot run (issue #890). The failed visit adds nothing then. */
static int
trunk_scan_retune_skip_named(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target* target) {
    return trunk_scan_analog_width_refused(opts, state, target)
           || (trunk_scan_type_is_tetra(target->type)
               && dsd_engine_scan_tetra_row_check(opts, state, dsd_engine_scan_dsp_rate_hz(opts, state), 0)
                      != DSD_ENGINE_TETRA_ROW_OK);
}

static int
trunk_scan_switch_to(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t next, int save_current) {
    if (!coord || next >= coord->count) {
        return -1;
    }
    /* A P25 watchdog tune's notice still pending belongs to the target it tuned, the one being left: reconciled into
       that target's state before its snapshot is saved, it never reaches the next target's
       (dsd_frame_sync_apply_off_thread_tunes()). */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    dsd_scan_key_change key_change = {0};
    if (trunk_scan_prepare_target_switch(opts, state, &coord->targets[next], &key_change)) {
        return TRUNK_SCAN_PREPARE_FAILED;
    }
    trunk_scan_park_begins(state);
    if (save_current && coord->active < coord->count) {
        dsd_trunk_scan_target_runtime* outgoing = &coord->targets[coord->active];
        /* A forced advance is the one rotation allowed to interrupt a call (#507). The release
         * sits here on purpose: after the prepare succeeded, so a prepare failure never kills a
         * call the receiver then stays on, and before the snapshot, so the saved state is idle by
         * construction and revisiting the target cannot restore a call that ended a rotation ago. */
        if (coord->forced_visit_release) {
            trunk_scan_release_for_park(opts, state, outgoing);
            /* Rollback must preserve this release too. Restoring the pre-release call and
             * ending it again duplicates its history event if every park fails. */
            trunk_scan_save_snapshot(state, &coord->scratch_snapshot);
            /* The release's own return to the control channel; the RAS evidence goes at the switch below either way. */
            (void)dsd_rxid_apply_trunk_tune(state);
            (void)dsd_engine_apply_dmr_leave(state);
            coord->rollback_rx_id = state->rx_id;
            coord->forced_visit_release = 0;
        } else {
            /* Any other departure ends the outgoing target's calls too (issue #637): its carrier is left, a call held
             * past its hold (a terminator missed, idle bursts after it) cannot go on, and its row and per-call
             * recordings close under the target's own label and names before the next target's replace them. The
             * rollback snapshot keeps them ended, so a failed park cannot commit them twice. */
            dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 0);
            trunk_scan_save_snapshot(state, &coord->scratch_snapshot);
        }
        trunk_scan_save_target_snapshot(coord, state, outgoing);
    } else if (trunk_scan_call_active(state)) {
        /* A park that saves no target (a retry's, after a failed park left the receiver where it was) leaves that
           carrier too: a call heard there since ends with it, rather than under the restored snapshot, so its
           recording closes under its own row (issue #809). The start's, a resume's and a walk's later attempts have
           none left to end. */
        dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 0);
    }
    trunk_scan_leave_carrier(opts, state);

    trunk_scan_enter_target(opts, state, coord, next);
    /* Before the retune, not after: a retune that fails still leaves the receiver parked
     * here until the caller decides otherwise, and the label has to say so. */
    trunk_scan_publish_active_target(state, coord);
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    /* The target's settings are in force from here, but its squelch gate is written only once its retune has landed
       (issue #899): the target left keeps its gate until then. */
    dsd_engine_receiver_gate_hold(1);
    trunk_scan_enter_target_scope(opts, state, coord, rt, &key_change);

    double now_m = trunk_scan_now_m();
    /* Every attempt starts disarmed: only a retune that actually lands anchors the visit, so a
     * failed park or a request still in flight can never spend a target's limit. */
    rt->visit_since_m = -1.0;
    rt->idle_since_m = now_m;
    /* The incoming target publishes its own voice-gate phase on the next tick. */
    state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    trunk_scan_recheck_analog_targets(opts, state, coord);
    uint64_t tune_request_id = 0U;
    /* The output generation before the retune is issued: only a newer capture can be the target's (issue #834). */
    dsd_engine_scan_landing_note_tune(state);
    dsd_trunk_tune_result tune_result = trunk_scan_retune_active(opts, state, rt, &tune_request_id);
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        dsd_engine_receiver_gate_hold(0);
        rt->retry_until_m = now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        if (!trunk_scan_retune_skip_named(opts, state, &rt->target)) {
            LOG_WARN("WARNING: Trunk scan target '%s' retune failed; cooling down briefly\n", TRUNK_SCAN_SHOWN(rt));
        }
        return tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED ? TRUNK_SCAN_RETUNE_DEFERRED : -1;
    }
    trunk_scan_judge_park(state, coord->judge_on_accept);

    if (rt->target.type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
        dmr_sm_begin_cc_acquisition(&rt->dmr_ctx, opts, state, trunk_scan_retune_freq(state, &rt->target),
                                    tune_request_id);
    }

    trunk_scan_arm_tune_completion(opts, state, coord, rt, tune_result, tune_request_id);
    dsd_engine_receiver_gate_hold(0);
    rt->retry_until_m = 0.0;
    LOG_INFO("NOTICE: Trunk scan target '%s' at %ld Hz\n", TRUNK_SCAN_SHOWN(rt),
             trunk_scan_retune_freq(state, &rt->target));
    return 0;
}

/* One park of a target a resume or a go-to names (issue #644), noting the frequency it asked the tuner for and whether
   the tuner deferred it (coord->park_tried_hz, park_tried_deferred; issue #644 B-6): past its preparation the switch
   restored the target's state and tuned from it, so trunk_scan_retune_freq() reads the same frequency now, whatever
   the retune's outcome. */
static int
trunk_scan_park_noting(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t next, int save_current) {
    const int rc = trunk_scan_switch_to(opts, state, coord, next, save_current);
    coord->park_tried_hz =
        rc == TRUNK_SCAN_PREPARE_FAILED ? 0 : trunk_scan_retune_freq(state, &coord->targets[next].target);
    coord->park_tried_deferred = rc == TRUNK_SCAN_RETUNE_DEFERRED;
    return rc;
}

/* One advance's walk: where it starts and which way it goes, the DSP rate the widths are held to (read once per
 * advance), and whether the original's same-type same-frequency copies are passed over (a tone rejection). A go-to's
 * walk (issue #644) names its @p target instead: that one target, then the recovery park of the original; coord->count
 * for a walk over the rotation. */
typedef struct {
    size_t original;
    int step;
    int rate_hz;
    int skip_copies;
    double now_m;
    size_t target;
} trunk_scan_walk;

/* A go-to's @p attempts-th candidate: its target first, whatever its cooldown (the pick is explicit), then, once its
 * retune failed, the original as the walk's own fallback, under the original's cooldown. Nothing else is tried. */
static size_t
trunk_scan_goto_candidate(const dsd_trunk_scan_coord* coord, const trunk_scan_walk* walk, size_t attempts,
                          int attempted_alternate_retune) {
    if (attempts == 0U) {
        return walk->target;
    }
    const int recovery =
        attempts == 1U && attempted_alternate_retune && coord->targets[walk->original].retry_until_m <= walk->now_m;
    return recovery ? walk->original : coord->count;
}

/* The walk's @p attempts-th candidate: forward (step > 0) from the target after the original, backward (step < 0)
 * from the one before it, wrapping either way. The last candidate is the original in both directions, so the fallback
 * onto it and the rollback behave the same whichever way the operator stepped. Returns coord->count when the walk
 * passes the candidate over. */
static size_t
trunk_scan_advance_candidate(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                             const trunk_scan_walk* walk, size_t attempts, int attempted_alternate_retune) {
    if (walk->target < coord->count) {
        return trunk_scan_goto_candidate(coord, walk, attempts, attempted_alternate_retune);
    }
    const size_t offset = walk->step < 0 ? coord->count - 1U - attempts : 1U + attempts;
    const size_t next = (walk->original + offset) % coord->count;
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[next];
    if (next == walk->original) {
        /* The fallback onto the original, after an alternate's retune failed. Its own cooldown applies; neither an
         * operator avoid nor its list being off does: when every alternate fails the receiver stays on it and the
         * publication says so. */
        return attempted_alternate_retune && rt->retry_until_m <= walk->now_m ? next : coord->count;
    }
    if (walk->skip_copies && trunk_scan_targets_are_copies(rt, &coord->targets[walk->original])) {
        return coord->count;
    }
    return trunk_scan_alternate_is_candidate(opts, state, coord, rt, walk->rate_hz, walk->now_m) ? next : coord->count;
}

/* A walk none of whose parks was accepted puts the receiver back on the original, which coord->active names again:
 * the published target, its decoder mode, its saved state and received identity, then its options, keys (the
 * @p rollback reserved before the first switch), policy, maps and demodulator. */
static void
trunk_scan_walk_rollback(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, dsd_scan_key_change* rollback) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    /* The walk published every target it tried, and the last one it tried is not necessarily this one -- the original
     * is skipped when its own retry cooldown is still running. Republish, or the label names a target the receiver
     * never reached. */
    trunk_scan_publish_active_target(state, coord);
    (void)dsd_scan_mode_enter(opts, state, trunk_scan_target_mode(rt->target.type));
    trunk_scan_restore_snapshot(state, &coord->scratch_snapshot);
    state->rx_id = coord->rollback_rx_id;
    state->rx_id_trunk_tune_pending = 0U; /* a retune of the switches undone, whose carriers the receiver left */
    /* The switches reset the RAS evidence, which no snapshot keeps: the restored record shows none until the carrier
       proves it again. */
    dmr_ras_reset(state);
    trunk_scan_apply_target_opts(opts, coord, rt);
    dsd_scan_mode_target_modulation(state, (dsd_scan_modulation)rt->target.modulation);
    (void)dsd_scan_key_change_commit(state, rollback);
    dsd_scan_option_values values_scratch;
    (void)dsd_scan_mode_options(opts, state, trunk_scan_target_values(rt, &values_scratch));
    dsd_scan_groups_enter(state, rt->profile);
    (void)dsd_scan_maps_enter(state, rt->profile);
    trunk_scan_apply_target_demod(opts, state, rt);
    trunk_scan_sync_active_sm_mode(state, rt);
}

/* Return 1 when a target park was accepted, including a pending fallback park. @p step picks the direction: the
 * operator's previous-target control walks backward (issue #666); every automatic rotation walks forward.
 * @p skip_copies: a tone rejection's advance, which passes over the original's copies (trunk_scan_walk). @p target: a
 * go-to's (issue #644), coord->count for a walk over the rotation; a go-to walks a one-target scan too, and leaves the
 * dwell alone when it tried nothing. */
static int
trunk_scan_walk_to(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step, int skip_copies,
                   size_t target) {
    const int rotation = target >= coord->count;
    if (rotation && coord->count < 2) {
        return 0;
    }
    /* The walk passes over a target its width skips at every visit without retuning it, so the widths a changed rate or
     * configured width leaves unfit are named here rather than at that target's retune. */
    trunk_scan_recheck_analog_targets(opts, state, coord);
    /* Reserve rollback keys before the first switch can change the foreground. */
    dsd_scan_key_change rollback = {0};
    if (dsd_scan_key_change_prepare(state, &coord->targets[coord->active].keys, &rollback)) {
        if (rotation) {
            coord->targets[coord->active].idle_since_m = trunk_scan_now_m();
        }
        return 0;
    }
    double now_m = trunk_scan_now_m();
    /* The rollback snapshot is the original target's whole, a watchdog tune still pending reconciled into it. */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    (void)dsd_engine_apply_dmr_leave(state);
    trunk_scan_save_snapshot(state, &coord->scratch_snapshot);
    if (dsd_rxid_apply_trunk_tune(state)) {
        dmr_ras_reset(state);
    }
    coord->rollback_rx_id = state->rx_id;
    size_t original_active = coord->active;
    /* A cause the original's TETRA chain was judged for stays with it should the walk come back (issue #890). */
    const int original_tetra_skip = coord->active_tetra_skip;
    const trunk_scan_walk walk = {
        .original = original_active,
        .step = step,
        .rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state),
        .skip_copies = skip_copies,
        .now_m = now_m,
        .target = target,
    };
    int save_current = 1;
    int attempted_alternate_retune = 0;
    int tried = 0;

    for (size_t attempts = 0; attempts < coord->count; attempts++) {
        const size_t next =
            trunk_scan_advance_candidate(opts, state, coord, &walk, attempts, attempted_alternate_retune);
        if (next >= coord->count) {
            continue;
        }
        coord->judge_on_accept = 1;
        const int switch_rc = next == walk.target ? trunk_scan_park_noting(opts, state, coord, next, save_current)
                                                  : trunk_scan_switch_to(opts, state, coord, next, save_current);
        coord->judge_on_accept = 0;
        if (switch_rc == 0) {
            dsd_scan_key_change_clear(&rollback);
            return 1;
        }
        if (switch_rc == TRUNK_SCAN_PREPARE_FAILED) {
            /* Nothing moved: the outgoing snapshot is still owed to the next real attempt. */
            continue;
        }
        tried = 1;
        if (next != original_active) {
            attempted_alternate_retune = 1;
        }
        save_current = 0;
    }

    coord->active = original_active;
    /* The receiver is back on the original, or never left it: so is the cause its TETRA chain was judged for, which a
       failed departure keeps without naming it again or re-arming the departure over its retry time (issue #890). */
    coord->active_tetra_skip = original_tetra_skip;
    if (!tried) {
        if (rotation) {
            /* Nothing was eligible (every alternate avoided, cooling down or skipped for its width): the receiver
             * never left, so there is nothing to restore. Re-arm the dwell rather than
             * re-running this walk on every tick until something changes. */
            coord->targets[original_active].idle_since_m = now_m;
            /* Nor was anything tried (none eligible, or none whose switch could be prepared): a retry in place that
               waited for this rotation is owed at its due time, not a re-check later, or it could keep waiting in step
               with an alternate whose preparation fails at every attempt. */
            coord->targets[original_active].retry_recheck_m = 0.0;
        }
        trunk_scan_publish_active_target(state, coord);
        dsd_scan_key_change_clear(&rollback);
        return 0;
    }
    trunk_scan_walk_rollback(opts, state, coord, &rollback);
    return 0;
}

/* trunk_scan_walk_to() over the rotation. */
static int
trunk_scan_advance_walk(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step, int skip_copies) {
    return coord ? trunk_scan_walk_to(opts, state, coord, step, skip_copies, coord->count) : 0;
}

static int
trunk_scan_advance_step(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step) {
    return trunk_scan_advance_walk(opts, state, coord, step, 0);
}

static int
trunk_scan_advance(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    return trunk_scan_advance_step(opts, state, coord, 1);
}

/* Single/held targets retry in place, and so does a target with no eligible alternate (every other one out of the
 * rotation, cooling down or skipped for its width): the advance after its failed park found nowhere to go and stayed,
 * and no later dwell would retune it. A failed forced fallback also owes a fresh CC park, because releasing its call
 * may have left the receiver on a voice channel. With an alternate the rotation takes the receiver instead, and the
 * question is asked again a cooldown later rather than at every tick. */
static void
trunk_scan_retry_active_if_due(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, double now_m) {
    if (!coord || coord->active >= coord->count) {
        return;
    }
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->retry_until_m <= 0.0 || rt->retry_until_m > now_m || rt->retry_recheck_m > now_m) {
        return;
    }
    if (coord->count != 1 && !coord->hold_active && !rt->retry_released_park
        && trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)) {
        rt->retry_recheck_m = now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        return;
    }
    if (trunk_scan_switch_to(opts, state, coord, coord->active, 0) == TRUNK_SCAN_PREPARE_FAILED) {
        rt->retry_until_m = now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
    }
}

/*
 * Conventional voice-gate intervals. The target list's dwell_ms/activity_hold_ms play the
 * qualify/hold roles, and a target's own `--scan-voice-qualify-ms`/`--scan-voice-hold-ms`
 * options replace them while the gate is on. The scanner-wide `-Y` timings never apply
 * here (docs/trunk-scan.md).
 */
static int
trunk_scan_target_hold_ms(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt) {
    if (opts->scan_voice_only == 1 && rt->profile && (rt->profile->values.present & DSD_SCAN_OPT_HOLD)) {
        return rt->profile->values.hold_ms;
    }
    return rt->target.activity_hold_ms;
}

static int
trunk_scan_target_dwell_ms(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt) {
    if (opts->scan_voice_only == 1 && rt->profile && (rt->profile->values.present & DSD_SCAN_OPT_QUALIFY)) {
        return rt->profile->values.qualify_ms;
    }
    return rt->target.dwell_ms;
}

/* Whether a conventional target's activity hold, measured from the last activity the policy allowed, still runs. */
static int
trunk_scan_activity_hold_running(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt, double now_m) {
    const double hold_s = (double)trunk_scan_target_hold_ms(opts, rt) / 1000.0;
    return rt->last_allowed_activity_m > 0.0 && (now_m - rt->last_allowed_activity_m) < hold_s;
}

/*
 * The effective per-visit cap in ms (#507). Unlike the voice-gate windows above this is not
 * gated on scan_voice_only: the cap applies to every target type. A row that carries the option
 * wins outright, including the row `0` that switches the cap off while the global is set.
 * Callers treat anything below 1000 as disabled -- config loading is range-free by design, so a
 * hand-written 1..999 reaches the engine and must mean off, not a millisecond visit.
 */
static int
trunk_scan_target_max_visit_ms(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt) {
    if (rt->profile && (rt->profile->values.present & DSD_SCAN_OPT_MAX_VISIT)) {
        return rt->profile->values.max_visit_ms;
    }
    return opts->scan_max_visit_ms;
}

/* A wanted call on the channel a DMR trunked row is parked on (a Capacity Plus rest channel, a composite control channel,
 * an XPT repeater), which the receiver plays without following it anywhere: as good as a followed one. */
static int
trunk_scan_dmr_resident_call(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt) {
    return rt->target.type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK && dmr_sm_resident_call(&rt->dmr_ctx, opts, state);
}

/*
 * While this holds, the cap neither counts down nor expires: the operator's target hold, and a
 * talkgroup hold on the very call being followed (requirements 6 and 7) -- cutting that call
 * short is exactly what the operator asked the hold to prevent. A trunked row additionally has
 * to be on the call's channel (a followed voice channel, or a DMR call on the channel it is parked
 * on), because its call rows can still describe a call the tuner left.
 * Read-only: the tick and the publication must agree, so they ask the same question.
 */
static int
trunk_scan_visit_suspended(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                           const dsd_trunk_scan_target_runtime* rt) {
    if (coord->hold_active) {
        return 1;
    }
    if (!dsd_scan_tg_hold_call_active(opts, state)) {
        return 0;
    }
    return !trunk_scan_target_is_trunked(rt->target.type) || opts->trunk_is_tuned == 1
           || trunk_scan_dmr_resident_call(opts, state, rt);
}

/* A trunked row stays for whatever its protocol state machine is doing. The SM owns those
 * deadlines, not the coordinator, so none of these reasons carries a window. */
static dsd_scan_stay_reason
trunk_scan_trunked_stay_reason(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt) {
    if (rt->target.type == DSD_TRUNK_SCAN_TARGET_P25_TRUNK) {
        if (rt->p25_ctx.cc_tune_pending) {
            return DSD_SCAN_STAY_CC_ACQUIRE;
        }
        return (opts->trunk_is_tuned == 1 || p25_sm_get_state(&rt->p25_ctx) == P25_SM_TUNED) ? DSD_SCAN_STAY_CALL_FOLLOW
                                                                                             : DSD_SCAN_STAY_NONE;
    }
    if (rt->target.type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
        if (rt->dmr_ctx.cc_tune_request_id != 0U) {
            return DSD_SCAN_STAY_CC_ACQUIRE;
        }
        return (opts->trunk_is_tuned == 1 || dmr_sm_get_state(&rt->dmr_ctx) == DMR_SM_TUNED
                || trunk_scan_dmr_resident_call(opts, state, rt))
                   ? DSD_SCAN_STAY_CALL_FOLLOW
                   : DSD_SCAN_STAY_NONE;
    }
    /* NXDN trunking keeps no coordinator-visible state machine: tuned is all it can say. */
    return opts->trunk_is_tuned == 1 ? DSD_SCAN_STAY_CALL_FOLLOW : DSD_SCAN_STAY_NONE;
}

/* The one window the coordinator owns outright: a conventional row holds for its effective
 * activity hold, measured from the last activity the policy allowed. A carrier the tone policy is
 * still checking holds an analog row while it lasts, whatever that hold says, with no window: the
 * check is no activity, and the policy's window bounds it (issue #527). */
static dsd_scan_stay_reason
trunk_scan_conventional_stay_reason(const dsd_opts* opts, const dsd_state* state,
                                    const dsd_trunk_scan_target_runtime* rt, double now_m, double* started_m,
                                    double* deadline_m, uint32_t* span_ms) {
    if (trunk_scan_type_is_analog(rt->target.type)
        && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_PENDING) {
        return DSD_SCAN_STAY_TONE_PENDING;
    }
    if (!trunk_scan_activity_hold_running(opts, rt, now_m)) {
        return DSD_SCAN_STAY_NONE;
    }
    const int hold_ms = trunk_scan_target_hold_ms(opts, rt);
    const double hold_s = (double)hold_ms / 1000.0;
    if (started_m) {
        *started_m = rt->last_allowed_activity_m;
    }
    if (deadline_m) {
        *deadline_m = rt->last_allowed_activity_m + hold_s;
    }
    if (span_ms) {
        *span_ms = hold_ms > 0 ? (uint32_t)hold_ms : 0U;
    }
    if (trunk_scan_type_is_analog(rt->target.type)) {
        /* The carrier is what holds an analog row; once it drops the hold's tail runs out. */
        return dsd_scan_analog_carrier_open(opts, state) ? DSD_SCAN_STAY_CARRIER : DSD_SCAN_STAY_ACTIVITY_HOLD;
    }
    return (state->scan_voice_gate_phase == (uint8_t)DSD_SCAN_VOICE_GATE_VOICE) ? DSD_SCAN_STAY_VOICE
                                                                                : DSD_SCAN_STAY_ACTIVITY_HOLD;
}

/*
 * Why the receiver is staying on the active target, in the branch order the old boolean
 * verdict used: every reason but DSD_SCAN_STAY_NONE is exactly what the tick used to treat
 * as "held", so no rotation decision moves.
 *
 * Evaluated twice per tick -- once for the rotation policy, once for the publication -- and
 * must therefore stay side-effect free: it only reads opts, state and the target runtime.
 * started_m/deadline_m/span_ms describe the live window, may each be NULL, and are left
 * untouched by the reasons that have no coordinator-owned deadline.
 */
static dsd_scan_stay_reason
trunk_scan_active_stay_reason(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                              double now_m, double* started_m, double* deadline_m, uint32_t* span_ms) {
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->tune_pending) {
        return DSD_SCAN_STAY_RETUNE_PENDING;
    }
    if (trunk_scan_target_is_trunked(rt->target.type)) {
        return trunk_scan_trunked_stay_reason(opts, state, rt);
    }
    return trunk_scan_conventional_stay_reason(opts, state, rt, now_m, started_m, deadline_m, span_ms);
}

/* Disarm the idle dwell of @p rt, saying why: the tick that arms it again starts it from what @p cause says. */
static void
trunk_scan_disarm_dwell(dsd_trunk_scan_target_runtime* rt, trunk_scan_dwell_disarm cause) {
    rt->idle_since_m = -1.0;
    rt->dwell_disarm = cause;
}

/* Where a disarmed idle dwell starts (issue #834 B4): at its activity hold's end once the hold is over, so dead air
 * after it counts toward the dwell whenever a tick first sees it, clamped to @p now_m; -1 while the hold runs, and for
 * a stay whose end the coordinator does not know (an operator's hold, a recovery, a trunked call, a rejection), whose
 * dwell starts afresh at the tick that arms it. */
static double
trunk_scan_disarmed_dwell_start(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (rt->dwell_disarm != TRUNK_SCAN_DWELL_DISARM_ACTIVITY_HOLD || rt->last_allowed_activity_m <= 0.0
        || trunk_scan_activity_hold_running(opts, rt, now_m)) {
        return -1.0;
    }
    const double end_m = rt->last_allowed_activity_m + (double)trunk_scan_target_hold_ms(opts, rt) / 1000.0;
    return end_m < now_m ? end_m : now_m;
}

/* Arm a disarmed idle dwell at this tick: from where trunk_scan_disarmed_dwell_start() says it started, else afresh
 * from @p now_m. Returns 1 when it started earlier, so the tick weighs what has already run of it. */
static int
trunk_scan_rearm_dwell(const dsd_opts* opts, dsd_trunk_scan_target_runtime* rt, double now_m) {
    const double start_m = trunk_scan_disarmed_dwell_start(opts, rt, now_m);
    rt->idle_since_m = start_m >= 0.0 ? start_m : now_m;
    return start_m >= 0.0;
}

/* Why a stay disarms the dwell: a conventional hold has a known end, the stays a trunked state machine or a retune in
   flight own do not. */
static trunk_scan_dwell_disarm
trunk_scan_stay_disarm_cause(dsd_scan_stay_reason stay) {
    if (stay == DSD_SCAN_STAY_CARRIER || stay == DSD_SCAN_STAY_ACTIVITY_HOLD || stay == DSD_SCAN_STAY_VOICE) {
        return TRUNK_SCAN_DWELL_DISARM_ACTIVITY_HOLD;
    }
    return TRUNK_SCAN_DWELL_DISARM_OTHER;
}

/* Whether the target on air stays at this tick for a reason of its own. Every such reason but a tone check disarms the
 * idle dwell, saying why, so it is armed again once the stay ends: from an activity hold's end, afresh after any other
 * (trunk_scan_rearm_dwell()). A carrier the tone policy is still checking (issue #527) is no activity, and the dwell
 * runs through it as it would with no carrier: left where it was when armed, and, when the activity hold or the
 * operator's hold had disarmed it, armed at the check's first tick with neither on, as the first quiet tick would arm
 * it. So a check its carrier ends before a verdict adds no dwell, and short bursts the policy never passes cannot park
 * the rotation. Returns 1 when the tick is spent. */
static int
trunk_scan_service_hold(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord, double now_m) {
    const dsd_scan_stay_reason stay = trunk_scan_active_stay_reason(opts, state, coord, now_m, NULL, NULL, NULL);
    if (stay == DSD_SCAN_STAY_NONE) {
        return 0;
    }
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (stay != DSD_SCAN_STAY_TONE_PENDING) {
        trunk_scan_disarm_dwell(rt, trunk_scan_stay_disarm_cause(stay));
    } else if (rt->idle_since_m < 0.0 && !coord->hold_active && !trunk_scan_activity_hold_running(opts, rt, now_m)) {
        (void)trunk_scan_rearm_dwell(opts, rt, now_m);
    }
    return 1;
}

/* What the end of a scan puts back beside the scope leave: the configured gain and the trunking flags. The leave
   restores the configured modulation, which a modulation change made during the scan recaptured
   (dsd_scan_mode_resume()), so the modulation the scan started with is not put back over it (issue #671). */
static void
trunk_scan_restore_saved_trunk_gain_opts(dsd_opts* opts, const dsd_trunk_scan_coord* coord) {
    if (!opts || !coord) {
        return;
    }
    opts->rtl_gain_value = coord->configured_rtl_gain_value;
    opts->trunk_enable = coord->saved_trunk_enable;
    opts->trunk_is_tuned = coord->saved_trunk_is_tuned;
}

/* A failed init puts back everything it captured, the modulation too: nothing can have changed it since. */
static void
trunk_scan_restore_saved_opts(dsd_opts* opts, const dsd_trunk_scan_coord* coord) {
    if (!opts || !coord) {
        return;
    }
    trunk_scan_restore_saved_mod_gain_opts(opts, coord);
    trunk_scan_restore_saved_trunk_gain_opts(opts, coord);
}

/* The modulation the session runs outside the scan. A resume takes it again (issue #671): the paused session ran the
   configured modulation, and a change made then is the configured one. */
static void
trunk_scan_capture_saved_mod_opts(dsd_trunk_scan_coord* coord, const dsd_opts* opts) {
    coord->saved_mod_c4fm = opts->mod_c4fm;
    coord->saved_mod_qpsk = opts->mod_qpsk;
    coord->saved_mod_gfsk = opts->mod_gfsk;
    coord->saved_mod_p25p2_c4fm = opts->mod_p25p2_c4fm;
    coord->saved_mod_p25p2_profile_lock = opts->mod_p25p2_profile_lock;
    coord->saved_mod_cli_lock = opts->mod_cli_lock;
}

static void
trunk_scan_capture_saved_opts(dsd_trunk_scan_coord* coord, const dsd_opts* opts) {
    if (!coord || !opts) {
        return;
    }
    coord->saved_trunk_enable = opts->trunk_enable;
    coord->saved_trunk_is_tuned = opts->trunk_is_tuned;
    trunk_scan_capture_saved_mod_opts(coord, opts);
    coord->configured_rtl_gain_value = opts->rtl_gain_value;
#ifdef USE_RADIO
    coord->configured_tuner_autogain_on = rtl_stream_get_tuner_autogain() ? 1 : 0;
    coord->configured_tuner_autogain_is_set = 1;
#endif
}

static void
trunk_scan_warn_ignored_target_gain(const dsd_opts* opts, const dsd_state* state,
                                    const dsd_trunk_scan_target_list* list) {
    if (!opts || !state || trunk_scan_has_open_rtl_stream(opts, state)
        || !scan_target_list_has_rtl_gain_override(list)) {
        return;
    }
    LOG_WARN("WARNING: Trunk scan rtl_gain target overrides require RTL-family input; ignoring target gain settings\n");
}

/* A target squelch gates the RTL demodulator. With rigctl tuning a PCM input there is no
 * demodulator for it to gate, so it cannot gate digital acquisition; the threshold in dsd_opts
 * only reaches the analog input monitor (-8, with audio output on) and the carrier activity that
 * monitor stamps. Said once per affected digital target when the scan starts, beside what an analog
 * target owes the operator: a squelch that lets noise hold it (dsd_engine_scan_warn_analog_squelch()),
 * also said once here, and its width (dsd_engine_scan_warn_analog_width()), which is held to the DSP
 * rate. Returns the rate the widths were checked at, or TRUNK_SCAN_ANALOG_CHECK_DEFERRED when that
 * check waits for the rate (trunk_scan_recheck_analog_targets()). */
static int
trunk_scan_warn_targets(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_target_list* list) {
    if (!opts || !list) {
        return TRUNK_SCAN_ANALOG_CHECK_DEFERRED;
    }
    const int check_rate_hz = trunk_scan_analog_check_rate(opts, state);
    dsd_engine_scan_skipped skipped = {0};
    int nfm_targets = 0;
    dsd_scan_option_baseline configured;
    dsd_scan_option_baseline_configured(opts, state, &configured);
    for (size_t i = 0; i < list->count; i++) {
        const dsd_trunk_scan_target* target = &list->targets[i];
        nfm_targets |= trunk_scan_target_mode(target->type) == DSD_SCAN_MODE_NFM;
        /* A service name the target's filters, or the configured ones it inherits, reject never shows (issue #637). */
        char names[160];
        if (dsd_scan_option_unreachable_names(&target->row_options, &configured, names, sizeof names) > 0) {
            LOG_WARN("WARNING: Trunk scan target '%s': service names that never show, because the receive filters "
                     "reject their traffic: %s\n",
                     TRUNK_SCAN_TARGET_SHOWN(target), names);
        }
        if (!trunk_scan_type_is_analog(target->type)) {
            if (opts->audio_in_type != AUDIO_IN_RTL && (target->row_options.present & DSD_SCAN_OPT_SQUELCH)) {
                LOG_WARN("WARNING: Trunk scan target '%s': --squelch-db %d cannot gate digital acquisition without a "
                         "radio input; here it gates only the analog input monitor (-8) and the carrier activity it "
                         "stamps.\n",
                         TRUNK_SCAN_TARGET_SHOWN(target), target->row_options.squelch_db);
            }
            if (trunk_scan_type_is_tetra(target->type)) {
                trunk_scan_warn_tetra_target(opts, state, target, TRUNK_SCAN_TARGET_SHOWN(target), check_rate_hz, NULL,
                                             &skipped);
            }
            continue;
        }
        char label[96];
        const char* shown = TRUNK_SCAN_TARGET_SHOWN(target); /* before the runtimes exist: by its row */
        trunk_scan_analog_target_label(shown, label, sizeof label);
        const int am = trunk_scan_target_mode(target->type) == DSD_SCAN_MODE_AM;
        (void)dsd_engine_scan_warn_analog_squelch(opts, state, &target->row_options, am, label);
        if (check_rate_hz != TRUNK_SCAN_ANALOG_CHECK_DEFERRED) {
            trunk_scan_warn_analog_width(opts, state, target, shown, &target->row_options, check_rate_hz, 0U, &skipped);
        }
    }
    dsd_engine_scan_note_skipped_rows(state, &skipped);
    /* Only an nfm-conventional target runs the FM monitor that detects tones; every target runs its own type's mode,
       never the configured one (issue #527). */
    (void)dsd_scan_mode_warn_tone_filter_unused(opts, state, nfm_targets);
    return check_rate_hz;
}

static void
trunk_scan_tick_active_target_sm(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt) {
    if (!opts || !state || !rt) {
        return;
    }
    if (rt->target.type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
        dmr_sm_tick_ctx(&rt->dmr_ctx, opts, state);
    }
}

/* Return 1 when the P25 SM already recovered, 0 while it still owns recovery,
 * and -1 when no P25 recovery superseded the failed coordinator request. */
static int
trunk_scan_reconcile_p25_retune_recovery(dsd_trunk_scan_target_runtime* rt, uint64_t failed_request_id) {
    if (!rt || rt->target.type != DSD_TRUNK_SCAN_TARGET_P25_TRUNK) {
        return -1;
    }

    if (rt->p25_ctx.cc_tune_pending) {
        const uint64_t sm_request_id = rt->p25_ctx.cc_tune_request_id;
        if (sm_request_id == failed_request_id) {
            /* The coordinator observed the backend result first. Leave the
             * request with the P25 SM so its next tick owns recovery. */
            return 0;
        }
        if (sm_request_id > failed_request_id) {
            rt->tune_request_id = sm_request_id;
            rt->tune_pending = 1;
            rt->tune_hz = 0U; /* the recovery's own tune: its frequency is the state machine's */
            LOG_INFO("Trunk scan target '%s' adopted P25 recovery retune request %llu\n", TRUNK_SCAN_SHOWN(rt),
                     (unsigned long long)sm_request_id);
            return 0;
        }
    }

    const p25_sm_state_e sm_state = p25_sm_get_state(&rt->p25_ctx);
    if (sm_state == P25_SM_ON_CC || sm_state == P25_SM_TUNED) {
        /* A replacement tune completed synchronously (or was decoded and
         * followed) before the coordinator revisited the failed request. */
        rt->tune_request_id = 0U;
        rt->tune_pending = 0;
        rt->retry_until_m = 0.0;
        trunk_scan_disarm_dwell(rt, TRUNK_SCAN_DWELL_DISARM_RECOVERY);
        return 1;
    }
    return -1;
}

/*
 * An analog target's retune lands the analog profile it queued, captured with the width in force then. A width edit
 * made while it was in flight (a width command, a config apply, on a target that runs the configured width of its kind)
 * reached the front end as a live request, which that profile may then have landed over: the front end would run the
 * old width while the options and the Radio controls say the new one, until the next rotation. Once the retune lands,
 * the width in force is requested again wherever it differs from the one queued, as the -Y scanner restages a tune
 * whose configured width moved while it was outstanding.
 */
static void
trunk_scan_reapply_analog_width(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt) {
    if (!opts || opts->audio_in_type != AUDIO_IN_RTL || !trunk_scan_type_is_analog(rt->target.type)
        || !dsd_opts_is_analog_family(opts)) {
        return;
    }
    const int width_hz = dsd_opts_analog_width_hz(opts);
    if (width_hz == rt->tune_analog_width_hz && opts->analog_demod == rt->tune_analog_kind) {
        return;
    }
    (void)dsd_rtl_stream_metrics_hook_apply_analog_profile(DSD_RX_FAMILY_ANALOG, opts->analog_demod, width_hz);
}

/* The scan holds the target on air, marked an entry hold (issue #644), and no entry waits on a park any more: a
   go-to's target on air already, or one whose park landed. */
static void
trunk_scan_entry_hold_now(dsd_state* state, dsd_trunk_scan_coord* coord) {
    dsd_engine_scan_entry_intent_cancel(state);
    coord->hold_active = 1;
    coord->entry_hold = 1;
    dsd_engine_scan_quiet_note_change(state);
    trunk_scan_publish_active_target(state, coord);
}

/* The park @p request of @p rt completed (issue #644): an entry waiting on it holds the target. Every landing spends
   the intent. */
static void
trunk_scan_entry_park_landed(dsd_state* state, dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt,
                             uint64_t request) {
    if (dsd_engine_scan_entry_landed_target(state, (int)(rt - coord->targets), coord->session, request)) {
        trunk_scan_entry_hold_now(state, coord);
    }
}

static void trunk_scan_judge_tetra_on_air(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord);

static int
trunk_scan_resolve_pending_retune(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                                  dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (!rt || !rt->tune_pending) {
        return 1;
    }
    const uint64_t request_id = rt->tune_request_id;
    double completed_m = 0.0;
    dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(request_id, &completed_m);
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        return 0;
    }

    if (result == DSD_TRUNK_TUNE_RESULT_OK) {
        rt->tune_request_id = 0U;
        rt->tune_pending = 0;
        trunk_scan_note_landing(state, coord, rt, request_id);
        /* The target's retune landed: the receiver, closed on an analog target since, runs its gate now (issue #899). */
        dsd_engine_receiver_gate_settle(opts, state, 1);
        trunk_scan_reapply_analog_width(opts, rt);
        /* The visit began when the backend finished the tune, not when this tick noticed, and so did the idle dwell
           (discussion #717): this tick may come a no-sync pass after the landing. */
        trunk_scan_arm_visit(rt, completed_m);
        trunk_scan_arm_idle_at_landing(rt);
        trunk_scan_entry_park_landed(state, coord, rt, request_id);
        /* A TETRA DMO target's landing is verified against what the stream applied (issue #890). */
        if (rt == &coord->targets[coord->active]) {
            trunk_scan_judge_tetra_on_air(opts, state, coord);
        }
        return 1;
    }

    const int p25_recovery = trunk_scan_reconcile_p25_retune_recovery(rt, request_id);
    if (p25_recovery >= 0) {
        if (p25_recovery == 1) {
            /* A replacement tune the P25 SM owned completed while the coordinator was not
             * looking; its completion stamp belongs to a request this target no longer tracks,
             * so the visit starts from the tick that found the receiver parked again. */
            trunk_scan_note_landing(state, coord, rt, request_id);
            trunk_scan_arm_visit(rt, now_m);
            trunk_scan_entry_park_landed(state, coord, rt, request_id);
        } else {
            /* The park now waits on the P25 SM's own recovery tune, when it adopted one: so does an entry. */
            dsd_engine_scan_entry_intent_rebind(state, request_id, rt->tune_request_id);
        }
        return p25_recovery;
    }

    /* An entry waiting on the park holds nothing: it never landed, and its failure is kept, with the target's name, for
       its toast (issue #644). */
    dsd_engine_scan_entry_intent_fail_request(state, request_id, DSD_SCAN_GOTO_REFUSED,
                                              rt->target.label[0] != '\0' ? rt->target.label : rt->target.id);
    rt->tune_request_id = 0U;
    rt->tune_pending = 0;
    rt->retry_until_m = now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
    LOG_WARN("WARNING: Trunk scan target '%s' asynchronous retune failed; cooling down briefly\n",
             TRUNK_SCAN_SHOWN(rt));
    return -1;
}

/* Whether an observation made now is the target on air's (issue #890): the coordinator's active target has landed in
   this session -- a park still in flight, failed or superseded by another has no landing in force -- and the
   observation was obtained on that landing and carrier (dsd_state_scan_observation_origin(): a frame whose read began
   on them and that nothing cut since). What a frame read on another visit says, delayed or not, and a frame of a tune
   in flight, hold nothing, even on two rows of one family on one frequency. An ordinary sync loss moves neither, so
   the hold a visit earned before one stays. One rule for every protocol's report and for checked voice media. */
static int
trunk_scan_observation_on_target(const dsd_state* state, const dsd_trunk_scan_coord* coord) {
    if (state->scan_landing_visit == 0U
        || !dsd_engine_scan_landing_is_target(state, (int)coord->active, coord->session)) {
        return 0;
    }
    dsd_scan_observation_origin origin;
    return dsd_state_scan_observation_origin(state, &origin) && dsd_state_scan_observation_is_current(state, &origin);
}

/* The voice probe (dsd_scan_voice_probe()) for @p rt, the target on air: the probe takes only media of the visit in
   force, and that visit must be this target's landing (issue #890), so media decoded while its park is in flight is
   no media of it. Fills @p out (-1 for none) and returns the probe's result, 0 when the visit is not the target's. */
static int
trunk_scan_probe_target_voice(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                              dsd_scan_voice_probe_result* out) {
    out->active_media_m = -1.0;
    out->retained_media_m = -1.0;
    const dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!coord || coord->active >= coord->count || &coord->targets[coord->active] != rt
        || !trunk_scan_observation_on_target(state, coord)) {
        return 0;
    }
    return dsd_scan_voice_probe(opts, state, out);
}

/* Voice-only scan (issue #381): conventional targets hold only from decoded voice
 * media, stamped with the media time so LC-less voice still holds. Trunked targets
 * are unchanged: control-channel-only traffic already rotates after dwell. The
 * status-line phase is published here for the parked target (the -Y tick leaves it
 * alone while scanner_mode is off): VOICE while media is fresh, TAIL while the
 * activity hold still runs, QUALIFY otherwise, OFF on trunked targets. */
static void
trunk_scan_refresh_voice_media_hold(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                                    double now_m) {
    if (!opts || !state || !rt) {
        return;
    }
    if (opts->scan_voice_only != 1 || trunk_scan_target_is_trunked(rt->target.type)) {
        state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
        return;
    }
    const double hold_s = (double)trunk_scan_target_hold_ms(opts, rt) / 1000.0;
    dsd_scan_voice_probe_result media;
    const int probe_rc = trunk_scan_probe_target_voice(opts, state, rt, &media);
    if (probe_rc > 0 && media.retained_media_m > rt->last_allowed_activity_m) {
        rt->last_allowed_activity_m = media.retained_media_m;
    }
    if (media.active_media_m >= 0.0 && (now_m - media.active_media_m) < hold_s) {
        state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_VOICE;
    } else if (rt->last_allowed_activity_m > 0.0 && (now_m - rt->last_allowed_activity_m) < hold_s) {
        state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_TAIL;
    } else {
        state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY;
    }
}

/* An analog target's activity is its carrier (issue #526): every tick that finds the squelch open
 * restarts the activity hold, whatever the voice gate says, since an analog channel never produces
 * the decoded voice media that gate waits for. Under the tone policy only traffic it passes does
 * (issue #527): a carrier it rejected or is still checking restarts nothing. The gate's phase is not
 * this row's to publish. */
static void
trunk_scan_refresh_analog_carrier_hold(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                                       double now_m) {
    state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    if (dsd_scan_analog_carrier_open(opts, state)) {
        rt->last_allowed_activity_m = now_m;
    }
}

/* Refresh what holds the target on air besides protocol reports: its carrier on an analog target,
 * decoded voice media under --scan-voice-only on a digital one. */
static void
trunk_scan_refresh_activity(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (trunk_scan_type_is_analog(rt->target.type)) {
        trunk_scan_refresh_analog_carrier_hold(opts, state, rt, now_m);
        return;
    }
    trunk_scan_refresh_voice_media_hold(opts, state, rt, now_m);
}

/* An idle dwell start @p start_m held to the input: a retune's mute discards what the device still delivers from before
   it (a HackRF's bounded queue, over half a second at its lowest rates), so the dwell, which times listening on the
   target, starts no earlier than the first samples after it (dsd_engine_scan_input_listening_since_m()). -1 while the
   input is still muted, as for a dwell not armed. */
static double
trunk_scan_listening_dwell_start(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                                 double start_m) {
    if (start_m < 0.0) {
        return start_m;
    }
    if (rt->listening_latched && fabs(rt->listening_armed_m - start_m) < 1e-9) {
        return rt->listening_start_m;
    }
    const double listening_m = dsd_engine_scan_input_listening_since_m(opts, state);
    if (listening_m < 0.0) {
        return -1.0;
    }
    return listening_m > start_m ? listening_m : start_m;
}

/* Latch, for the dwell armed at @p start_m, the start the input's return gave it (trunk_scan_listening_dwell_start()),
   once the input is back: the park's mute decides the dwell's start once, and a later retune's mute on the same target
   (a control channel probe every few seconds) leaves it where it is, so the dwell still runs out. */
static void
trunk_scan_latch_listening(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                           double start_m) {
    if (start_m < 0.0 || (rt->listening_latched && fabs(rt->listening_armed_m - start_m) < 1e-9)) {
        return;
    }
    const double listening_start_m = trunk_scan_listening_dwell_start(opts, state, rt, start_m);
    if (listening_start_m < 0.0) {
        return;
    }
    rt->listening_latched = 1;
    rt->listening_armed_m = start_m;
    rt->listening_start_m = listening_start_m;
}

/* Pick the reason the row on air is staying, and the window it runs for when the coordinator
 * owns one. Split out of trunk_scan_publish_timing() so both stay small; the report arrives
 * with no timer armed and its effective dwell/hold already resolved. */
static void
trunk_scan_timing_select_reason(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                double now_m, dsd_scan_timing_publication* report) {
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->tune_pending) {
        /* The backend owns an unresolved request; there is no deadline to name. */
        report->reason = (uint8_t)DSD_SCAN_STAY_RETUNE_PENDING;
        return;
    }
    if (rt->retry_until_m > now_m) {
        report->reason = (uint8_t)DSD_SCAN_STAY_RETUNE_RETRY;
        report->started_m = rt->retry_until_m - TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        report->deadline_m = rt->retry_until_m;
        report->span_ms = (uint32_t)(TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S * 1000.0);
        return;
    }
    double started_m = -1.0;
    double deadline_m = -1.0;
    uint32_t span_ms = 0U;
    const dsd_scan_stay_reason stay =
        trunk_scan_active_stay_reason(opts, state, coord, now_m, &started_m, &deadline_m, &span_ms);
    if (stay != DSD_SCAN_STAY_NONE) {
        report->reason = (uint8_t)stay;
        report->started_m = started_m;
        report->deadline_m = deadline_m;
        report->span_ms = span_ms;
        return;
    }
    if (coord->hold_active) {
        /* The operator hold disarms the dwell rather than expiring it: nothing counts down. */
        report->reason = (uint8_t)DSD_SCAN_STAY_MANUAL_HOLD;
        return;
    }
    if (trunk_scan_type_is_analog(rt->target.type)
        && dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_REJECTED) {
        /* Traffic the tone policy rejected (issue #527) holds the target only while the rotation has nowhere else to
           take it, muted, for as long as its carrier lasts, with the idle dwell disarmed; with somewhere to go the next
           tick advances. Either way no window runs: an "Idle dwell" with no timer would name a rotation that is not
           counting. */
        report->reason = (uint8_t)DSD_SCAN_STAY_CARRIER;
        return;
    }
    report->reason = (uint8_t)DSD_SCAN_STAY_IDLE_DWELL;
    /* A dwell waiting for the input after a retune's mute names no window until it starts. */
    const double start_m = trunk_scan_listening_dwell_start(opts, state, rt, rt->idle_since_m);
    if (start_m >= 0.0) {
        report->started_m = start_m;
        report->deadline_m = start_m + (double)trunk_scan_target_dwell_ms(opts, rt) / 1000.0;
        report->span_ms = report->dwell_ms;
    }
}

static void
trunk_scan_timing_fill_visit(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                             const dsd_trunk_scan_target_runtime* rt, double now_m,
                             dsd_scan_timing_publication* report) {
    /* The cap the row on air is subject to, and the deadline only while one is really counting:
     * the same suspension the tick honours, nothing to count from before the park lands, and
     * somewhere for the expiry to go. Without that last test a rotation with no eligible
     * alternate -- a single target, or every other row avoided or cooling down -- would publish a
     * countdown the tick re-arms at each boundary instead of firing, drawing a sawtooth the
     * operator can never see end. The effective limit stays published either way. */
    const int visit_limit_ms = trunk_scan_target_max_visit_ms(opts, rt);
    report->visit_limit_ms = visit_limit_ms >= 1000 ? (uint32_t)visit_limit_ms : 0U;
    if (report->visit_limit_ms != 0U && rt->visit_since_m >= 0.0 && !rt->tune_pending && !rt->visit_rearm_pending
        && !trunk_scan_visit_suspended(opts, state, coord, rt)
        && trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)) {
        report->visit_deadline_m = rt->visit_since_m + (double)visit_limit_ms / 1000.0;
    }
}

/* The silent-channel skip's status on the target on air (issue #834 R6): shown on its idle dwell, said of a
   conventional target only. One load with the setting off. */
static void
trunk_scan_timing_fill_quiet(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord,
                             dsd_scan_timing_publication* report) {
    if (!opts->scan_skip_silent) {
        return;
    }
    const dsd_trunk_scan_target* target = &coord->targets[coord->active].target;
    scan_quiet_visit_ref ref;
    DSD_MEMSET(&ref, 0, sizeof ref);
    ref.owner = SCAN_QUIET_OWNER_TRUNK;
    ref.index = (int)coord->active;
    ref.session = coord->session;
    ref.list_id = coord->session;
    /* An edit of a target in place, or a list switched on or off, is a revision of the lists: a line logs again. */
    ref.list_rev = ((uint64_t)coord->edit_seq << 32) | (uint64_t)coord->lists_seq;
    ref.name = target->label[0] != '\0' ? target->label : TRUNK_SCAN_SHOWN(&coord->targets[coord->active]);
    ref.shows_status = report->reason == (uint8_t)DSD_SCAN_STAY_IDLE_DWELL;
    ref.conventional = !trunk_scan_target_is_trunked(target->type);
    scan_quiet_timing_fill(opts, state, &ref, report);
}

/*
 * One scan-timing report for the target on air (issue #508). Absolute monotonic anchors only:
 * the frontends difference them against their own clock, so a stalled UI cannot invent a
 * countdown the decoder is not running. Additive -- it decides nothing.
 */
static void
trunk_scan_publish_timing(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord, double now_m) {
    if (!opts || !state) {
        return;
    }
    /* A paused scan has no visit (issue #671): whatever reaches here then leaves the timing cleared. */
    if (!coord || coord->active >= coord->count || coord->paused) {
        dsd_scan_timing_clear(state);
        return;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    const int conventional = !trunk_scan_target_is_trunked(rt->target.type);
    const int dwell_ms = trunk_scan_target_dwell_ms(opts, rt);
    /* A trunked row has no activity hold to speak of, and publishing one would only invite
     * the frontends to draw a timer the coordinator never runs. */
    const int hold_ms = conventional ? trunk_scan_target_hold_ms(opts, rt) : 0;
    dsd_scan_timing_publication report;
    DSD_MEMSET(&report, 0, sizeof report);
    report.started_m = -1.0;
    report.deadline_m = -1.0;
    /* A zeroed double would read as a deadline at monotonic 0, so "no cap" is explicit. */
    report.visit_deadline_m = -1.0;
    report.conventional = conventional ? 1U : 0U;
    report.dwell_ms = dwell_ms > 0 ? (uint32_t)dwell_ms : 0U;
    report.hold_ms = hold_ms > 0 ? (uint32_t)hold_ms : 0U;
    trunk_scan_timing_fill_visit(opts, state, coord, rt, now_m, &report);
    trunk_scan_timing_select_reason(opts, state, coord, now_m, &report);
    if (report.reason == (uint8_t)DSD_SCAN_STAY_CALL_FOLLOW) {
        double hang_s = opts->trunk_hangtime;
        if (rt->target.type == DSD_TRUNK_SCAN_TARGET_P25_TRUNK) {
            hang_s = p25_sm_effective_hangtime(state, rt->p25_ctx.config.hangtime_s);
        } else if (rt->target.type == DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
            hang_s = rt->dmr_ctx.hangtime_s;
        }
        /* Bound the conversion, including invalid/nonfinite configured values. */
        if (hang_s >= (double)UINT32_MAX / 1000.0) {
            report.hang_ms = UINT32_MAX;
        } else if (hang_s > 0.0) {
            report.hang_ms = (uint32_t)((hang_s * 1000.0) + 0.5);
        }
    }
    trunk_scan_timing_fill_quiet(opts, state, coord, &report);
    dsd_scan_timing_publish(state, &report);
}

/*
 * The per-visit cap (issue #507): the ceiling on how long one visit may last, opt-in and off by
 * default. Without it a busy trunked system or an open microphone on a conventional row keeps
 * the receiver on one target indefinitely, because every reason to stay disarms the idle dwell.
 * Maintains the clock before checking expiry, including while every alternate is ineligible.
 * This predicate can run inside a protocol loop: tuning waits until that loop unwinds.
 */
static int
trunk_scan_visit_expired(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                         dsd_trunk_scan_target_runtime* rt, double now_m) {
    const int limit_ms = trunk_scan_target_max_visit_ms(opts, rt);
    if (limit_ms < 1000) {
        /* Disabled. Writes nothing at all, so the default rotation is byte-for-byte the old one. */
        return 0;
    }
    if (rt->tune_pending || rt->visit_since_m < 0.0) {
        /* No park to measure from: a retune is in flight, or the last one never landed. */
        return 0;
    }
    if (trunk_scan_visit_suspended(opts, state, coord, rt)
        || !trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)) {
        /* Remember the suspension so an input stall between ticks cannot spend the fresh
         * interval owed when a hold ends or an alternate becomes eligible. */
        rt->visit_since_m = now_m;
        rt->visit_rearm_pending = 1;
        return 0;
    }
    if (rt->visit_rearm_pending) {
        rt->visit_since_m = now_m;
        rt->visit_rearm_pending = 0;
    }
    return (now_m - rt->visit_since_m) >= (double)limit_ms / 1000.0;
}

int
dsd_engine_trunk_scan_visit_expired(const dsd_opts* opts, dsd_state* state) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    /* A paused scan has no visit: nothing to expire, and no timing to publish. */
    if (!opts || !state || !coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    const double now_m = trunk_scan_now_m();
    const int expired = trunk_scan_visit_expired(opts, state, coord, &coord->targets[coord->active], now_m);
    trunk_scan_publish_timing(opts, state, coord, now_m);
    return expired;
}

/* A departure that hands the outgoing carrier back before the target is saved (#507): the visit cap's, and an operator's
 * advance, retreat or avoid, which ends the call in progress the same way (issue #637). @p operator_departure leaves
 * out the cap's own bookkeeping, a fresh limit after a preparation failure, since an operator's departure is not
 * retried. @p step is the walk's direction (trunk_scan_advance_step()), @p target a go-to's (trunk_scan_walk_to()).
 * Returns whether a park was accepted. */
static int
trunk_scan_advance_releasing(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, double now_m,
                             int operator_departure, int step, size_t target) {
    const size_t before = coord->active;
    coord->forced_visit_release = 1;
    const int park_accepted = trunk_scan_walk_to(opts, state, coord, step, 0, target);
    /* The switch clears the flag exactly when it hands the carrier back, so a flag still set means
     * no attempt ever got that far and there is nothing to scrub below. */
    const int released = coord->forced_visit_release == 0;
    /* Cleared unconditionally: a flag left armed would tear down a call on the next ordinary
     * dwell rotation, which is not a forced advance at all. */
    coord->forced_visit_release = 0;
    if (coord->active == before) {
        if (released) {
            /* Clear transient decoder state from failed candidates. The rollback snapshot
             * already contains the ended call, so this cannot emit its end a second time. A fallback park accepted
             * onto the original was judged by its switch (judge_on_accept); a walk rolled back is judged here. */
            if (park_accepted) {
                dsd_trunk_tuning_caller_judges_begin();
            }
            dsd_engine_release_tuned_call_state(opts, state);
            if (park_accepted) {
                dsd_trunk_tuning_caller_judges_end();
            }
        }
        dsd_trunk_scan_target_runtime* restored = &coord->targets[before];
        if (released) {
            restored->retry_released_park = !park_accepted || restored->tune_pending;
        }
        if (released && !park_accepted) {
            /* The radio may still be on the abandoned VC. Retry its CC park after
             * cooldown even in a multi-target rotation; idle dwell cannot recover it. */
            restored->visit_since_m = -1.0;
            restored->retry_until_m = trunk_scan_now_m() + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        } else if (!released && !operator_departure) {
            /* Preparation failed before any release or tune: keep the current call,
             * but grant a fresh limit instead of retrying the advance every tick. */
            restored->visit_since_m = now_m;
        }
        /* An accepted fallback owns its anchor: pending stays unarmed, and a completed
         * park keeps the tuner's completion stamp rather than this tick's start time. */
    }
    return park_accepted;
}

static int
trunk_scan_service_visit_limit(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                               dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (!trunk_scan_visit_expired(opts, state, coord, rt, now_m)) {
        return 0;
    }
    const int limit_ms = trunk_scan_target_max_visit_ms(opts, rt);
    LOG_INFO("NOTICE: Trunk scan target '%s' reached its %d ms visit limit; advancing\n", TRUNK_SCAN_SHOWN(rt),
             limit_ms);
    (void)trunk_scan_advance_releasing(opts, state, coord, now_m, 0, 1, coord->count);
    return 1;
}

/* Whether the rotation has somewhere to take traffic the receive policy rejected (issue #637): another target the
 * advance would try, as the per-visit cap asks (trunk_scan_visit_alternate_is_eligible(): in the rotation, not cooling
 * down from a failed retune, and not an analog one whose width the front end refuses at the published DSP rate,
 * trunk_scan_target_width_skipped()). An advance with none of those would only switch back to the target on air,
 * ending the reception and judging the same traffic again. Unlike a -Y list (dsd_engine_channel_scan_has_other_row()),
 * a target on the frequency on air counts, a copy of the same type from another list included (issue #697): its own
 * filters (a color code, a NAC) may admit what this one's rejected. */
static int
trunk_scan_rejection_has_alternate(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                   double now_m) {
    return trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m);
}

/* The same for traffic the tone policy rejected (issue #527), with one target fewer (issue #697): a copy of the
 * target on air (the same type on the same frequency, from another list) is passed over whatever tone list it runs,
 * so a rejection never bounces between two copies of one channel. A target of another type on that frequency counts:
 * nfm-conventional is the one type that runs a tone check, so it runs none and takes the traffic as its own type does.
 * Its advance takes the destination by the same rule (trunk_scan_walk). */
static int
trunk_scan_tone_rejection_has_alternate(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                        double now_m) {
    if (coord->count < 2) {
        return 0;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    const dsd_trunk_scan_target_runtime* active = &coord->targets[coord->active];
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        if (i != coord->active && !trunk_scan_targets_are_copies(rt, active)
            && trunk_scan_alternate_is_candidate(opts, state, coord, rt, rate_hz, now_m)) {
            return 1;
        }
    }
    return 0;
}

/* Traffic the tone policy rejected on an analog target (issue #527) holds nothing: its carrier stamped no activity,
 * and the hold that earlier traffic left is released, so the rotation moves on at this tick. So does traffic that was
 * rejected and has ended since the last tick (dsd_scan_analog_tone_rejection_ended()): the hold it or earlier traffic
 * earned while the policy passed it is released the same way. The operator's hold keeps the target, muted. With
 * nowhere else to go (a single target, as a fixed-frequency session, or every other one out of the rotation, cooling
 * down, refused its width or a copy of this one: trunk_scan_tone_rejection_has_alternate()) the target keeps traffic
 * still on air, muted, and the idle dwell does not run meanwhile, since its rotation could only come back to this
 * target; the Scan Timing row reads "Carrier", with no timer (trunk_scan_timing_select_reason()). Traffic that has
 * ended then leaves the hold and the dwell to run as after any carrier. Returns 1 when the tick is spent. The decision
 * is the DSP tap's verdict, which it logs ("Tone filter: rejected"); only this engine tick, under the tick guard, acts
 * on it. */
static int
trunk_scan_service_tone_rejection(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                                  dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (!trunk_scan_type_is_analog(rt->target.type) || coord->hold_active) {
        return 0;
    }
    const int on_air = dsd_scan_analog_tone_gate(opts, state) == DSD_ANALOG_TONE_GATE_REJECTED;
    if (!on_air && !dsd_scan_analog_tone_rejection_ended(opts, state)) {
        return 0;
    }
    const int alternate = trunk_scan_tone_rejection_has_alternate(opts, state, coord, now_m);
    if (!on_air && !alternate) {
        /* Rejected traffic that ended between two ticks, with nowhere else to go: the hold and the dwell run as after
           any carrier. */
        return 0;
    }
    rt->last_allowed_activity_m = 0.0;
    trunk_scan_disarm_dwell(rt, TRUNK_SCAN_DWELL_DISARM_OTHER);
    if (alternate) {
        (void)trunk_scan_advance_walk(opts, state, coord, 1, 1);
    }
    return 1;
}

/* Whether the receive policy releases the conventional target on air (issue #637): its traffic is not admitted past the
   acquisition window, with no activity hold and no operator hold keeping it. Only admitted activity stamps the activity
   hold (trunk_scan_conventional_activity(), the voice gate's media), data included, so a hold still running keeps the
   target whatever the receive verdict on air. */
static int
trunk_scan_receive_releases(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                            const dsd_trunk_scan_target_runtime* rt, double now_m) {
    return trunk_scan_type_is_conventional(rt->target.type) && !coord->hold_active
           && !trunk_scan_activity_hold_running(opts, rt, now_m)
           && dsd_scan_receive_should_leave(opts, state, rt->visit_since_m, now_m);
}

/* A keep with no stay reason (issue #834 B3): the receive policy releases the target on air but nowhere else can take
   the receiver, so the tick keeps it in place (trunk_scan_service_release()) until an alternate becomes eligible. */
static int
trunk_scan_receive_keeps_in_place(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                  const dsd_trunk_scan_target_runtime* rt, double now_m) {
    return trunk_scan_receive_releases(opts, state, coord, rt, now_m)
           && !trunk_scan_rejection_has_alternate(opts, state, coord, now_m);
}

int
dsd_engine_trunk_scan_receive_expired(const dsd_opts* opts, const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    const double now_m = trunk_scan_now_m();
    return trunk_scan_receive_releases(opts, state, coord, rt, now_m)
           && trunk_scan_rejection_has_alternate(opts, state, coord, now_m);
}

/* What may release the target on air before its holds are weighed: the per-visit cap, then a tone-policy rejection.
 * Returns 1 when the tick is spent. */
static int
trunk_scan_service_release(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                           dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (trunk_scan_receive_releases(opts, state, coord, rt, now_m)) {
        rt->last_allowed_activity_m = 0.0;
        if (trunk_scan_rejection_has_alternate(opts, state, coord, now_m)) {
            trunk_scan_advance(opts, state, coord);
        }
        return 1;
    }
    return trunk_scan_service_visit_limit(opts, state, coord, rt, now_m)
           || trunk_scan_service_tone_rejection(opts, state, coord, rt, now_m);
}

static int trunk_scan_control_advance_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step);

/* Owe the target on air a departure from now, should it be out of the rotation: whatever took it out of the rotation
   or put an alternate in it can let it leave at once, and the frame loop may yield for it. */
static void
trunk_scan_arm_departure(dsd_trunk_scan_coord* coord) {
    coord->depart_due_m = 0.0;
    coord->depart_yield = 1;
    /* The same change can take the last alternate away, which makes a due retry in place owed at once. */
    if (coord->active < coord->count) {
        coord->targets[coord->active].retry_recheck_m = 0.0;
    }
}

/* With no alternate yet, when one will be: the soonest a target that only its cooldown keeps out comes out of it, or
   -1.0 when none waits on a cooldown (every other one is out of the rotation or skipped for its width). */
static double
trunk_scan_next_alternate_m(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    double next_m = -1.0;
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        if (i != coord->active && trunk_scan_alternate_is_candidate(opts, state, coord, rt, rate_hz, rt->retry_until_m)
            && (next_m < 0.0 || rt->retry_until_m < next_m)) {
            next_m = rt->retry_until_m;
        }
    }
    return next_m;
}

/* With no alternate yet, the departure waits for the first cooldown to end; with none coming (every other target out
   of the rotation or skipped for its width) the tick asks again a cooldown later, and the frame loop is not asked to
   yield for it, so a continuous carrier is not unwound for a departure with nowhere to go. */
static void
trunk_scan_departure_wait(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord, double now_m) {
    const double next_m = trunk_scan_next_alternate_m(opts, state, coord);
    coord->depart_yield = next_m >= 0.0;
    coord->depart_due_m = next_m >= 0.0 ? next_m : now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
}

/* A departure that did not move: every alternate it tried failed, its retune or its preparation, and cools down, so
   it waits for the soonest of those cooldowns (trunk_scan_departure_wait()). When none cooled (the rollback's own
   preparation failed before any was tried), it is tried again a cooldown later, never at the next tick. */
static void
trunk_scan_departure_retry_later(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord,
                                 double now_m) {
    trunk_scan_departure_wait(opts, state, coord, now_m);
    if (coord->depart_due_m <= now_m) {
        coord->depart_due_m = now_m + TRUNK_SCAN_RETUNE_RETRY_COOLDOWN_S;
        coord->depart_yield = 1;
    }
}

/*
 * The departure obligation (issue #697): the target on air is out of the rotation -- every list holding it was
 * switched off and the departure could not tune anywhere, or every alternate failed when it was avoided and the
 * receiver fell back onto it -- so it leaves as soon as another target can take the receiver, ahead of its hold, dwell
 * and activity. It leaves as an operator's `L` does (trunk_scan_control_advance_locked(): a parked visit hands its
 * carrier back and its call commits under its own name; a park in flight takes the plain advance; the hold carries
 * over). Nothing is stored: the reasons are read again at every tick, so the obligation ends the moment a list holding
 * it is on and it is not avoided, and stays while either holds. One that did not move waits for the soonest cooldown
 * of what it tried (trunk_scan_departure_retry_later()), and with no alternate yet it waits
 * (trunk_scan_departure_wait()). Returns 1 when the tick is spent.
 */
static int
trunk_scan_service_departure(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, double now_m) {
    if (!trunk_scan_active_out_of_rotation(coord) || now_m < coord->depart_due_m) {
        return 0;
    }
    if (!trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)) {
        trunk_scan_departure_wait(opts, state, coord, now_m);
        return 0;
    }
    const size_t original = coord->active;
    (void)trunk_scan_control_advance_locked(opts, state, coord, 1);
    if (coord->active == original) {
        trunk_scan_departure_retry_later(opts, state, coord, trunk_scan_now_m());
    }
    return 1;
}

/* An entry waits on its target's park in flight (issue #644). One naming no park, or one that is no longer in flight on
   the target on air in this session, would wait for good: it fails here, kept with the target's name for its toast,
   as the park's failure would have failed it. */
static void
trunk_scan_end_entry_waiting_on_nothing(dsd_state* state, const dsd_trunk_scan_coord* coord) {
    const dsd_engine_scan_entry_intent intent = dsd_engine_scan_entry_intent_get(state);
    if (!intent.active || intent.by != DSD_ENGINE_SCAN_LANDING_TARGET || coord->paused) {
        return;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (intent.request != 0U && intent.session == coord->session && intent.row == (int)coord->active && rt->tune_pending
        && rt->tune_request_id == intent.request) {
        return;
    }
    const char* label = NULL;
    if (intent.row >= 0 && (size_t)intent.row < coord->count) {
        const dsd_trunk_scan_target* target = &coord->targets[intent.row].target;
        label = target->label[0] != '\0' ? target->label : target->id;
    }
    dsd_engine_scan_entry_note_failure(state, &intent, DSD_SCAN_GOTO_REFUSED, label);
    dsd_engine_scan_entry_intent_cancel(state);
}

/* Whether the idle dwell of @p rt has run out at a tick that nothing else spent. The first tick after a stay ends arms
   it again: after an activity hold it runs from the hold's end and is weighed now, so a tick that first sees the hold
   over once the dwell has passed too advances in it (issue #834 B4); after any other stay it is a fresh full dwell from
   here. */
static int
trunk_scan_idle_dwell_ran_out(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_target_runtime* rt,
                              double now_m) {
    if (rt->idle_since_m < 0.0 && !trunk_scan_rearm_dwell(opts, rt, now_m)) {
        return 0;
    }
    trunk_scan_latch_listening(opts, state, rt, rt->idle_since_m);
    const double start_m = trunk_scan_listening_dwell_start(opts, state, rt, rt->idle_since_m);
    const double dwell_s = (double)trunk_scan_target_dwell_ms(opts, rt) / 1000.0;
    return start_m >= 0.0 && (now_m - start_m) >= dwell_s;
}

/* The width classes a conventional target is judged in by the scan quiet check (issue #834): its mode's, and for an
   analog target the kind its type runs at the width the stream runs it (its own width, else the configured one). A
   digital target's decoder runs with the -8 analog monitor beside it when the session has one, judged in its class
   too. */
static void
trunk_scan_quiet_classes(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                         scan_quiet_eligibility* e) {
    if (!trunk_scan_type_is_conventional(rt->target.type)) {
        return; /* a trunked target: in no class, and never checked by design */
    }
    const dsd_scan_mode mode = trunk_scan_target_mode(rt->target.type);
    const int kind = dsd_scan_mode_analog_kind(mode);
    e->classes = scan_quiet_mode_classes(mode);
    if (kind < 0) {
        e->classes = scan_quiet_monitor_classes(opts, e->classes, &e->analog_kind, &e->analog_width_hz);
    } else {
        dsd_scan_option_values scratch;
        scan_quiet_analog_facts(opts, state, kind, trunk_scan_target_values(rt, &scratch), e);
    }
    /* Whether the target can carry a single DMR radio: a shortened reading keeps the DMR floor on it. */
    e->dmr = scan_quiet_visit_dmr(opts, mode);
    /* Why these facts give the target no check, if they give none (issue #834 R6). */
    e->reason = scan_quiet_facts_reason(opts, e, mode);
}

/* The visit of the target on air: its landing in this session, or its park still in flight. 0 for neither. */
static int
trunk_scan_quiet_key(const dsd_state* state, const dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt,
                     scan_quiet_visit_key* key) {
    if (rt->tune_pending) {
        key->tune_request = rt->tune_request_id;
        return rt->tune_request_id != 0U;
    }
    if (!dsd_engine_scan_landing_is_target(state, (int)coord->active, coord->session)) {
        return 0;
    }
    const dsd_engine_scan_landing* landing = dsd_engine_scan_landing_get(state);
    key->epoch = landing->epoch;
    key->tune_request = landing->tune_request;
    return 1;
}

/* The coordinator's conditions for checking the conventional target on air: a park in flight, or a landed
   visit whose idle dwell is armed with nothing keeping it (no stay reason), no operator hold, no forced eviction to
   recover, and an eligible alternate to skip to. */
static int
trunk_scan_quiet_visit_eligible(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                const dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (!trunk_scan_type_is_conventional(rt->target.type) || coord->hold_active || coord->paused
        || rt->retry_released_park) {
        return 0;
    }
    if (!rt->tune_pending
        && (rt->idle_since_m < 0.0
            || trunk_scan_active_stay_reason(opts, state, coord, now_m, NULL, NULL, NULL) != DSD_SCAN_STAY_NONE)) {
        return 0;
    }
    return trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m);
}

/* The facts engine service publishes for the target on air, and the skip decision compares with what was measured. */
static void
trunk_scan_quiet_facts(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, double now_m,
                       scan_quiet_eligibility* e) {
    DSD_MEMSET(e, 0, sizeof *e);
    e->key.owner = SCAN_QUIET_OWNER_TRUNK;
    e->key.index = -1;
    if (coord->active >= coord->count) {
        return;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    e->key.index = (int)coord->active;
    e->key.session = coord->session;
    e->frequency_hz = rt->target.frequency_hz;
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    e->dsp_rate_hz = rate_hz > 0 ? (uint32_t)rate_hz : 0U;
    trunk_scan_quiet_classes(opts, state, rt, e);
    scan_quiet_revisions_read(opts, state, &e->revisions);
    e->eligible = trunk_scan_quiet_key(state, coord, rt, &e->key)
                  && trunk_scan_quiet_visit_eligible(opts, state, coord, rt, now_m);
}

/* Whether the idle decision skips the target on air for its quiet result: only once every earlier step
   of the tick let it be, with an eligible alternate (the walk repeated here) and the facts it was measured under still
   in force. The result is consumed either way; one the tick saw but never applied is declined at its end
   (trunk_scan_quiet_tick_end()). RF power is no activity: nothing here touches a hold, the dwell or an activity
   stamp. */
static int
trunk_scan_quiet_skip(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord, double now_m) {
    if (!opts->scan_skip_silent || scan_quiet_phase_get(state) != SCAN_QUIET_READY) {
        return 0;
    }
    scan_quiet_eligibility facts;
    trunk_scan_quiet_facts(opts, state, coord, now_m, &facts);
    if (!facts.eligible || !scan_quiet_apply(opts, state, SCAN_QUIET_OWNER_TRUNK, &facts)) {
        return 0;
    }
    const dsd_trunk_scan_target* target = &coord->targets[coord->active].target;
    scan_quiet_log_skip(state,
                        target->label[0] != '\0' ? target->label : TRUNK_SCAN_SHOWN(&coord->targets[coord->active]),
                        (int)coord->active);
    return 1;
}

/* The scan's tune count (dsd_engine_scan_owner::tune_seq, moved by every scan tune), so a tick can tell whether it tuned
   another target; 0 with no scan owner. */
static uint64_t
trunk_scan_quiet_tune_mark(const dsd_state* state) {
    const dsd_engine_scan_owner* owner =
        (const dsd_engine_scan_owner*)dsd_state_ext_get_const(state, DSD_STATE_EXT_ENGINE_TRUNK_SCAN);
    return owner ? owner->tune_seq : 0U;
}

/* The tail of a tick under the coordinator's guard, for the scan quiet check (issue #834): a READY result the tick saw
   and did not apply is declined (a stay, a hold, a release or any other step that spent the tick came first), then the
   visit on air is published, after any landing or advance this tick made: on the outer loop's pass, and on a per-frame
   tick that tuned another target (@p tunes_before, trunk_scan_quiet_tune_mark() at the tick's start), whose new visit
   no outer pass may publish while the frames keep coming (issue #834 R4, the trunk scan's twin of the -Y landing
   publication). */
static void
trunk_scan_quiet_tick_end(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, double now_m,
                          uint64_t tunes_before) {
    if (!opts->scan_skip_silent) {
        return; /* one load: no pass is ever owed with the setting off */
    }
    const int pass = coord->quiet_pass_owed || trunk_scan_quiet_tune_mark(state) != tunes_before;
    coord->quiet_pass_owed = 0;
    scan_quiet_reconcile_declined(opts, state, SCAN_QUIET_OWNER_TRUNK, 0);
    if (!pass || !scan_quiet_wants_eligibility(opts, state, SCAN_QUIET_OWNER_TRUNK)) {
        return;
    }
    scan_quiet_eligibility e;
    trunk_scan_quiet_facts(opts, state, coord, now_m, &e);
    scan_quiet_publish_eligibility(opts, state, SCAN_QUIET_OWNER_TRUNK, &e);
}

void
dsd_engine_trunk_scan_quiet_service_pass(const dsd_state* state) {
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (coord) {
        coord->quiet_pass_owed = 1;
    }
}

/* The tail of the tick: with nothing earlier spending it, the operator hold suspends the idle dwell, and
   otherwise the target leaves once its dwell runs out, or once the quiet check found its channel quiet. */
static void
trunk_scan_tick_idle_decision(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                              dsd_trunk_scan_target_runtime* rt, double now_m) {
    /* The operator hold only suspends the idle dwell: the state machine keeps following calls on the held system.
     * Disarming the dwell here means a release re-arms it on the next tick and the target gets a full dwell before
     * rotation. */
    if (coord->hold_active) {
        trunk_scan_disarm_dwell(rt, TRUNK_SCAN_DWELL_DISARM_OPERATOR);
        return;
    }
    if (trunk_scan_idle_dwell_ran_out(opts, state, rt, now_m) || trunk_scan_quiet_skip(opts, state, coord, now_m)) {
        trunk_scan_advance(opts, state, coord);
    }
}

static void
trunk_scan_tick_targets_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, double now_m) {
    trunk_scan_end_entry_waiting_on_nothing(state, coord);
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->tune_pending && rt->dmr_ctx.cc_tune_request_id != 0U) {
        /* Resolve the DMR backend deadline even while the initial park keeps
         * the coordinator waiting for its request. */
        trunk_scan_tick_active_target_sm(opts, state, rt);
    }
    int pending_status = trunk_scan_resolve_pending_retune(opts, state, coord, rt, now_m);
    if (pending_status == 0) {
        return;
    }
    if (pending_status < 0) {
        if (coord->count > 1 && !coord->hold_active) {
            trunk_scan_advance(opts, state, coord);
        }
        return;
    }
    trunk_scan_retry_active_if_due(opts, state, coord, now_m);
    rt = &coord->targets[coord->active];
    if (rt->retry_released_park) {
        return;
    }
    /* Before the state machine runs, which can retune on its own (a control channel probe). */
    trunk_scan_latch_listening(opts, state, rt, rt->idle_since_m);
    trunk_scan_tick_active_target_sm(opts, state, rt);
    if (state->p2_wacn != rt->iden_share_wacn || state->p2_sysid != rt->iden_share_sysid) {
        trunk_scan_share_peer_idens(coord, state, rt);
    }
    trunk_scan_refresh_activity(opts, state, rt, now_m);
    if (trunk_scan_service_release(opts, state, coord, rt, now_m)
        || trunk_scan_service_hold(opts, state, coord, now_m)) {
        return;
    }
    trunk_scan_tick_idle_decision(opts, state, coord, rt, now_m);
}

/* When the idle dwell of the target on air started, or would start once a tick notices its landing: the park's
   completion (trunk_scan_arm_idle_at_landing()), or, disarmed, the end of an activity hold that is over
   (trunk_scan_disarmed_dwell_start()). -1 while nothing is armed, the park is in flight, or its dwell was disarmed by a
   stay the tick that ends it grants a fresh dwell after. */
static double
trunk_scan_idle_dwell_start(const dsd_opts* opts, const dsd_trunk_scan_target_runtime* rt, double now_m) {
    if (rt->idle_since_m < 0.0) {
        return rt->tune_pending ? -1.0 : trunk_scan_disarmed_dwell_start(opts, rt, now_m);
    }
    if (!rt->tune_pending) {
        return rt->idle_since_m;
    }
    double completed_m = 0.0;
    if (dsd_trunk_tuning_request_status(rt->tune_request_id, &completed_m) != DSD_TRUNK_TUNE_RESULT_OK) {
        return -1.0;
    }
    return (completed_m > 0.0 && completed_m <= now_m) ? completed_m : now_m;
}

/* The start of the idle dwell of the target on air when it has run out by @p now_m, else -1. */
static double
trunk_scan_due_dwell_start(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                           double now_m) {
    const double start_m =
        trunk_scan_listening_dwell_start(opts, state, rt, trunk_scan_idle_dwell_start(opts, rt, now_m));
    const double dwell_s = (double)trunk_scan_target_dwell_ms(opts, rt) / 1000.0;
    return (start_m >= 0.0 && (now_m - start_m) >= dwell_s) ? start_m : -1.0;
}

int
dsd_engine_trunk_scan_dwell_due(const dsd_opts* opts, const dsd_state* state) {
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (!opts || !coord || coord->paused || coord->hold_active || coord->count < 2 || coord->active >= coord->count) {
        return 0;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    /* A failed forced eviction recovers its park before any idle dwell (trunk_scan_tick_targets_locked()). */
    if (rt->retry_released_park) {
        return 0;
    }
    const double now_m = trunk_scan_now_m();
    const double start_m = trunk_scan_due_dwell_start(opts, state, rt, now_m);
    if (start_m < 0.0) {
        return 0;
    }
    /* Due until a tick under the coordinator's guard decides it (trunk_scan_note_dwell_serviced()): a tick that lost
       the guard decided nothing, so the next point asks again (issue #834 B3). One that kept the target for a reason
       of its own (a tone check, a receive leave or a rotation with nowhere else to go) is not asked again while that
       reason stands, so a stay never makes the hunt hand back every 300 symbols, and is asked again once it changes.
       The receive keep is weighed only while the mark holds one: a keep that began since then is the tick's choice
       anyway, as nothing else can take the receiver. */
    const int serviced =
        fabs(start_m - rt->dwell_serviced_start_m) < 1e-9
        && trunk_scan_active_stay_reason(opts, state, coord, now_m, NULL, NULL, NULL) == rt->dwell_serviced_stay
        && (!rt->dwell_serviced_receive_keep || trunk_scan_receive_keeps_in_place(opts, state, coord, rt, now_m));
    return serviced ? 0 : 1;
}

/* A tick under the coordinator's guard ran: whatever it decided for the dwell of the target now on air that has run
   out (an advance whose walk re-armed or rolled back, a stay) is that dwell start's decision for the stay reason it
   left standing (dsd_engine_trunk_scan_dwell_due()). */
static void
trunk_scan_note_dwell_serviced(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord,
                               double now_m) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->tune_pending || rt->retry_released_park) {
        return;
    }
    const double start_m = trunk_scan_due_dwell_start(opts, state, rt, now_m);
    if (start_m < 0.0) {
        return;
    }
    rt->dwell_serviced_start_m = start_m;
    rt->dwell_serviced_stay = trunk_scan_active_stay_reason(opts, state, coord, now_m, NULL, NULL, NULL);
    rt->dwell_serviced_receive_keep = trunk_scan_receive_keeps_in_place(opts, state, coord, rt, now_m);
}

/* Judge the TETRA DMO target on air again (issue #890): once its park landed, against the TED timing the stream applied
 * for it (dsd_engine_scan_tetra_row_check() with @c landed), which is the landing's verification; with no park in
 * flight and none landed (a failed park, the fallback onto it), prospectively. A park still in flight is judged when it
 * lands. A cause that makes it ineligible on air (a rate change, a reopen at another rate, the channel
 * filter, --tetra-uplink) owes the departure a target out of the rotation owes (trunk_scan_active_out_of_rotation()),
 * and is named once per target for the session (dsd_trunk_scan_target_runtime::tetra_warned): a failed departure's
 * fallback onto the target, its next visit and a later cause name nothing again, each still leaving it. A rate the
 * reopening radio has not published yet sends nothing away. Cheap:
 * a few loads, and only while a TETRA DMO target is on air. */
static void
trunk_scan_judge_tetra_on_air(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    if (coord->active >= coord->count) {
        return;
    }
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (!trunk_scan_type_is_tetra(rt->target.type) || rt->tune_pending) {
        return;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    const int landed = dsd_engine_scan_landing_is_target(state, (int)coord->active, coord->session);
    const dsd_engine_tetra_row why = dsd_engine_scan_tetra_row_check(opts, state, rate_hz, landed);
    if ((int)why == coord->active_tetra_skip) {
        return;
    }
    coord->active_tetra_skip = (int)why;
    if (why == DSD_ENGINE_TETRA_ROW_OK) {
        return;
    }
    if (dsd_engine_scan_tetra_row_waits(why)) {
        return;
    }
    trunk_scan_arm_departure(coord);
    if (rt->tetra_warned) {
        return;
    }
    rt->tetra_warned = 1;
    char text[DSD_ENGINE_TETRA_ROW_TEXT_MAX];
    dsd_engine_scan_tetra_row_text(opts, why, rate_hz, 0, text, sizeof text);
    LOG_WARN("WARNING: Trunk scan target '%s': %s; the scan leaves it.\n", TRUNK_SCAN_SHOWN(rt), text);
    char label[96];
    DSD_SNPRINTF(label, sizeof label, "Trunk scan target '%s'", TRUNK_SCAN_SHOWN(rt));
    dsd_engine_scan_tetra_row_text(opts, why, rate_hz, 1, text, sizeof text);
    dsd_engine_scan_skipped skipped = {0};
    dsd_engine_scan_skipped_add(&skipped, label, text);
    dsd_engine_scan_note_skipped_rows(state, &skipped);
}

/* The body above has a dozen early returns and can rotate; publishing here, once, means the
 * report always describes whichever target the tick actually left on air. */
static void
trunk_scan_tick_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    const double now_m = trunk_scan_now_m();
    const uint64_t tunes_before = opts->scan_skip_silent ? trunk_scan_quiet_tune_mark(state) : 0U;
    trunk_scan_judge_tetra_on_air(opts, state, coord);
    /* A departure the target on air owes comes first, ahead of everything that could keep it (issue #697). */
    if (!trunk_scan_service_departure(opts, state, coord, now_m)) {
        trunk_scan_tick_targets_locked(opts, state, coord, now_m);
    }
    trunk_scan_note_dwell_serviced(opts, state, coord, now_m);
    trunk_scan_quiet_tick_end(opts, state, coord, now_m, tunes_before);
    trunk_scan_publish_timing(opts, state, coord, now_m);
}

static void trunk_scan_publish_entry_reasons(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord);
static void trunk_scan_publish_entry_on_air(dsd_state* state, const dsd_trunk_scan_coord* coord);

void
dsd_engine_trunk_scan_tick(dsd_opts* opts, dsd_state* state) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->count == 0) {
        return;
    }
    /* An avoid list that could not allocate is rebuilt before the paused return, so a paused scan's list recovers too.
       The rebuild touches the list alone: no rotation, timing, tuner, hold or clock. */
    if (coord->avoids_publish_retry) {
        trunk_scan_publish_avoids(state, coord);
    }
    /* Paused too: what a frequency typed by hand would pick is a paused scan's question most of all. */
    trunk_scan_publish_entry_reasons(opts, state, coord);
    /* A paused scan rotates nothing and publishes nothing else until a resume. */
    if (coord->paused) {
        return;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        /* A tick that lost the guard decided nothing: a quiet result it would have seen stays READY, so the next hunt
           point hands back again (issue #834). */
        if (opts->scan_skip_silent) {
            scan_quiet_reconcile_declined(opts, state, SCAN_QUIET_OWNER_TRUNK, 1);
        }
        return;
    }
    trunk_scan_tick_locked(opts, state, coord);
    /* What this tick landed or left is the entry match's on-air target now. With a TETRA DMO target the reasons move
       with it (the one on air is judged landed, issue #890), so a change of that target publishes them again with it;
       any other session reads nothing more here. */
    const int32_t on_air_before = state->trunk_scan_entry_on_air;
    trunk_scan_publish_entry_on_air(state, coord);
    if (coord->has_tetra && state->trunk_scan_entry_on_air != on_air_before) {
        trunk_scan_publish_entry_reasons(opts, state, coord);
    }
    p25_sm_tick_guard_leave();
}

/* The operator's move (issue #666, #644): advance (@p step 1) or retreat (@p step -1) over the rotation, or go to
 * @p target (coord->count for none), under the same guard the tick takes: trunk_scan_switch_to() drives the P25 SM.
 * Returns 0 when the receiver moved, 1 when it stayed. */
static int
trunk_scan_operator_move_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step,
                                size_t target) {
    const size_t original = coord->active;
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[original];
    /* The operator chose to leave: a parked visit's call ends with its carrier handed back, as the visit cap ends it
       (issue #637), so its row and recording close under this target. A park still in flight, or one that never
       landed, carries no call to hand back, and its ordinary departure keeps the request the switch reconciles. */
    if (!rt->tune_pending && rt->visit_since_m >= 0.0) {
        (void)trunk_scan_advance_releasing(opts, state, coord, trunk_scan_now_m(), 1, step, target);
    } else {
        (void)trunk_scan_walk_to(opts, state, coord, step, 0, target);
    }
    return coord->active != original ? 0 : 1;
}

/* Advance (@p step 1) or retreat (@p step -1) under the same guard the tick takes: `L`, `J`, an avoid's step and a
 * departure. They act on the scan, so an entry still waiting on a park is cancelled whether or not they move: one that
 * tries nothing (every alternate cooling down, or none prepared) must not leave that park to set a hold when it lands
 * (issue #644). Returns 0 when the receiver moved, 1 when it stayed. */
static int
trunk_scan_control_advance_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step) {
    dsd_engine_scan_entry_intent_cancel(state);
    return trunk_scan_operator_move_locked(opts, state, coord, step, coord->count);
}

/* `Y`. Over an entry (issue #644) it toggles the hold as an ordinary one: an entry hold loses its mark and is released,
   and an entry still waiting on its park is cancelled, so the park's landing holds nothing. */
static int
trunk_scan_control_hold_toggle(dsd_state* state, dsd_trunk_scan_coord* coord) {
    dsd_engine_scan_entry_intent_cancel(state);
    coord->entry_hold = 0;
    coord->hold_active = coord->hold_active ? 0 : 1;
    dsd_engine_scan_quiet_note_change(state);
    // Disarm at the command boundary: both toggles can arrive before another
    // tick observes the hold. Release must still grant a fresh idle dwell.
    trunk_scan_disarm_dwell(&coord->targets[coord->active], TRUNK_SCAN_DWELL_DISARM_OPERATOR);
    // A held target's due retry is owed in place at once, whatever re-check the rotation had armed.
    coord->targets[coord->active].retry_recheck_m = 0.0;
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->visit_since_m >= 0.0) {
        rt->visit_since_m = trunk_scan_now_m();
        rt->visit_rearm_pending = 0;
    }
    trunk_scan_publish_active_target(state, coord);
    return coord->hold_active;
}

/* A hold for the target on air (issue #1086): refused when the scan is to leave it, as the hold would go on with the
   target it leaves for; one that stands stays. */
static int
trunk_scan_control_hold_active(dsd_state* state, dsd_trunk_scan_coord* coord) {
    if (trunk_scan_active_out_of_rotation(coord)) {
        return DSD_TRUNK_SCAN_CONTROL_REFUSED;
    }
    return coord->hold_active ? 1 : trunk_scan_control_hold_toggle(state, coord);
}

/* A change that gave the visit on air its first eligible alternate (an avoid cleared, a list switched on) restarts its
   cap: the limit it re-armed against while there was nowhere to go starts again in full, not part-spent. */
static void
trunk_scan_restart_visit_for_new_alternate(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord,
                                           int had_alternate, double now_m) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (!had_alternate && trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)
        && rt->visit_since_m >= 0.0) {
        rt->visit_since_m = now_m;
        rt->visit_rearm_pending = 0;
    }
}

static int
trunk_scan_control_avoid_clear(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    const double now_m = trunk_scan_now_m();
    const int had_alternate = trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m);
    const size_t cleared = trunk_scan_avoided_count(coord);
    for (size_t i = 0; i < coord->count; i++) {
        coord->targets[i].avoided = 0;
    }
    trunk_scan_restart_visit_for_new_alternate(opts, state, coord, had_alternate, now_m);
    if (cleared > 0U || coord->avoids_publish_retry) {
        trunk_scan_publish_avoids(state, coord);
    }
    trunk_scan_arm_departure(coord);
    trunk_scan_publish_active_target(state, coord);
    return cleared > INT_MAX ? INT_MAX : (int)cleared;
}

static int
trunk_scan_control_avoid_active(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    /* The receiver fell back onto an avoided target (every alternate failed or was cooling down): it is avoided
       already, and avoiding it again must not release its call and walk the list once more (issue #672, B4). */
    if (coord->targets[coord->active].avoided) {
        return DSD_TRUNK_SCAN_CONTROL_ALREADY_AVOIDED;
    }
    /* Somewhere to go: a target the rotation can reach, cooling down or not, other than this one. One that is skipped
       at every visit for its width is none, or the avoid would only leave the operator on the target avoided. */
    if (trunk_scan_usable_count(opts, state, coord, coord->active, coord->lists_on) == 0U) {
        return DSD_TRUNK_SCAN_CONTROL_REFUSED;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_TRUNK_SCAN_CONTROL_BUSY;
    }
    coord->targets[coord->active].avoided = 1;
    trunk_scan_publish_avoids(state, coord);
    const int rc = trunk_scan_control_advance_locked(opts, state, coord, 1);
    if (trunk_scan_active_out_of_rotation(coord)) {
        /* Every alternate failed and the receiver fell back onto the target avoided: it owes the departure, which is
           tried again once their cooldowns end. */
        trunk_scan_departure_retry_later(opts, state, coord, trunk_scan_now_m());
    }
    trunk_scan_publish_active_target(state, coord);
    p25_sm_tick_guard_leave();
    return rc;
}

static int
trunk_scan_control_advance(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int step) {
    if (coord->count < 2) {
        return DSD_TRUNK_SCAN_CONTROL_REFUSED;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_TRUNK_SCAN_CONTROL_BUSY;
    }
    const int rc = trunk_scan_control_advance_locked(opts, state, coord, step);
    p25_sm_tick_guard_leave();
    return rc;
}

/* The timing a control leaves behind (B5). The command queue publishes right after a control, possibly while input is
   stalled, so the label and the timing should already describe the same visit. The report reads the parked target's
   P25 machine, which the watchdog thread changes under the P25 SM tick guard, so it is built only with the guard held;
   a control that finds it held publishes nothing. The caller holds no guard (avoid, advance and retreat leave theirs
   first): the guard is not re-entrant. A paused scan publishes no timing. */
static void
trunk_scan_control_publish_timing(const dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord) {
    if (coord->paused) {
        dsd_scan_timing_clear(state);
        return;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        /* The next tick that takes the guard publishes the timing anyway, as every tick does. */
        return;
    }
    trunk_scan_publish_timing(opts, state, coord, trunk_scan_now_m());
    p25_sm_tick_guard_leave();
}

int
dsd_engine_trunk_scan_control(dsd_opts* opts, dsd_state* state, int op) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->count == 0 || coord->active >= coord->count) {
        return DSD_TRUNK_SCAN_CONTROL_UNAVAILABLE;
    }
    /* Every control but clear acts on the target on air, and a paused scan has none: a resume comes first. Clearing
       the avoids only edits flags, so a paused scan takes it too (issue #672). The hold stays as it is. */
    if (coord->paused && op != DSD_TRUNK_SCAN_CONTROL_AVOID_CLEAR) {
        return DSD_TRUNK_SCAN_CONTROL_PAUSED;
    }
    int rc;
    switch (op) {
        case DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE: rc = trunk_scan_control_hold_toggle(state, coord); break;
        case DSD_TRUNK_SCAN_CONTROL_HOLD_ACTIVE: rc = trunk_scan_control_hold_active(state, coord); break;
        case DSD_TRUNK_SCAN_CONTROL_AVOID_CLEAR: rc = trunk_scan_control_avoid_clear(opts, state, coord); break;
        case DSD_TRUNK_SCAN_CONTROL_AVOID_ACTIVE: rc = trunk_scan_control_avoid_active(opts, state, coord); break;
        case DSD_TRUNK_SCAN_CONTROL_ADVANCE: rc = trunk_scan_control_advance(opts, state, coord, 1); break;
        case DSD_TRUNK_SCAN_CONTROL_RETREAT: rc = trunk_scan_control_advance(opts, state, coord, -1); break;
        default: return DSD_TRUNK_SCAN_CONTROL_REFUSED;
    }
    if (rc >= 0) {
        trunk_scan_control_publish_timing(opts, state, coord);
    }
    return rc;
}

/* A list toggle's session, list and paused state (issue #697): the refusals nothing has to be read for. */
static int
trunk_scan_list_set_check(const dsd_trunk_scan_coord* coord, uint32_t session, int list) {
    if (coord->paused) {
        return DSD_TRUNK_SCAN_LIST_SET_PAUSED;
    }
    if (session == 0U || session != coord->session
        || (list != DSD_TRUNK_SCAN_LIST_ALL && (list < 1 || list > coord->list_count))) {
        return DSD_TRUNK_SCAN_LIST_SET_STALE;
    }
    return DSD_TRUNK_SCAN_LIST_SET_OK;
}

/* The 0-based lists a toggle of @p list (1-based, or DSD_TRUNK_SCAN_LIST_ALL) reaches: [*first, *end). */
static void
trunk_scan_list_span(const dsd_trunk_scan_coord* coord, int list, int* first, int* end) {
    *first = list == DSD_TRUNK_SCAN_LIST_ALL ? 0 : list - 1;
    *end = list == DSD_TRUNK_SCAN_LIST_ALL ? coord->list_count : list;
}

static int
trunk_scan_list_set_changes(const dsd_trunk_scan_coord* coord, int list, int enabled) {
    int first = 0;
    int end = 0;
    trunk_scan_list_span(coord, list, &first, &end);
    for (int l = first; l < end; l++) {
        if (coord->lists[l].enabled != enabled) {
            return 1;
        }
    }
    return 0;
}

/* Whether switching @p list off leaves the rotation a target it can reach, counted over the lists that would be on
   then: not when they hold only avoided targets, or targets skipped at every visit for their width, or none. A target
   @p list shares with a list that stays on counts; one only @p list holds does not. Every list off leaves none. A read:
   the lists stay as they are until the switch. */
static int
trunk_scan_list_off_leaves_a_target(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                    int list) {
    if (list < 1 || list > trunk_scan_list_end(coord)) {
        return 0;
    }
    const unsigned int proposed = coord->lists_on & ~(1U << (list - 1));
    return trunk_scan_usable_count(opts, state, coord, coord->count, proposed) > 0U;
}

/* dsd_state::trunk_scan_lists_seq's next value: process-wide, never 0 and never repeated, so a frontend that keyed a
   copy on one coordinator's value never takes the next coordinator's lists for it. Decoder thread only. */
static uint32_t
trunk_scan_next_lists_seq(void) {
    static uint32_t s_lists_seq;
    s_lists_seq = s_lists_seq == UINT32_MAX ? 1U : s_lists_seq + 1U;
    return s_lists_seq;
}

static void
trunk_scan_log_list_switch(const dsd_trunk_scan_coord* coord, int list, int enabled) {
    int lists_on = 0;
    for (int l = 0; l < coord->list_count; l++) {
        lists_on += coord->lists[l].enabled ? 1 : 0;
    }
    const size_t targets = coord->rotation_count;
    if (list == DSD_TRUNK_SCAN_LIST_ALL) {
        LOG_INFO("NOTICE: Trunk scan lists all on; %d lists, %zu targets\n", lists_on, targets);
    } else {
        LOG_INFO("NOTICE: Trunk scan list %d (%s) %s; %d of %d lists on, %zu targets\n", list,
                 coord->lists[list - 1].name, enabled ? "on" : "off", lists_on, coord->list_count, targets);
    }
}

/* Switch the lists (the caller holds the P25 SM tick guard). The target on air that leaves the rotation leaves it at
   once (trunk_scan_service_departure()): switched off with the last of its lists that was on. One that stays, another
   list holding it still on included, gets a fresh visit cap when the change gave it its first eligible alternate, as
   clearing the avoids does. */
static void
trunk_scan_list_switch(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int list, int enabled) {
    const double now_m = trunk_scan_now_m();
    const int had_alternate = trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m);
    int first = 0;
    int end = 0;
    trunk_scan_list_span(coord, list, &first, &end);
    for (int l = first; l < end; l++) {
        coord->lists[l].enabled = enabled;
    }
    trunk_scan_lists_changed(coord);
    coord->lists_seq = trunk_scan_next_lists_seq();
    trunk_scan_log_list_switch(coord, list, enabled);
    trunk_scan_arm_departure(coord);
    if (!trunk_scan_service_departure(opts, state, coord, now_m)) {
        trunk_scan_restart_visit_for_new_alternate(opts, state, coord, had_alternate, now_m);
    }
    trunk_scan_publish_active_target(state, coord);
}

int
dsd_engine_trunk_scan_list_set(dsd_opts* opts, dsd_state* state, uint32_t session, int list, int enabled,
                               uint32_t request) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->count == 0 || coord->active >= coord->count) {
        return DSD_TRUNK_SCAN_LIST_SET_UNAVAILABLE;
    }
    const int checked = trunk_scan_list_set_check(coord, session, list);
    if (checked != DSD_TRUNK_SCAN_LIST_SET_OK) {
        return checked;
    }
    const int on = enabled ? 1 : 0;
    if (!trunk_scan_list_set_changes(coord, list, on)) {
        return DSD_TRUNK_SCAN_LIST_SET_UNCHANGED;
    }
    if (!on && !trunk_scan_list_off_leaves_a_target(opts, state, coord, list)) {
        return DSD_TRUNK_SCAN_LIST_SET_REFUSED_LAST;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_TRUNK_SCAN_LIST_SET_BUSY;
    }
    /* The request id is the caller's, which matches the result to it (app-control); the switch is the same whoever
       asks. */
    (void)request;
    trunk_scan_list_switch(opts, state, coord, list, on);
    /* The timing reads the parked target's P25 machine, which the watchdog changes under the guard: publish it before
       leaving (trunk_scan_control_publish_timing()). */
    trunk_scan_publish_timing(opts, state, coord, trunk_scan_now_m());
    p25_sm_tick_guard_leave();
    return DSD_TRUNK_SCAN_LIST_SET_OK;
}

/* The frame loop's question (issue #697): whether a departure the target on air owes is due now, so a decoder holding
   a carrier in a loop of its own (dmrBS()) unwinds at its next boundary and the tick runs it. Two flags and the clock:
   no target walk. */
int
dsd_engine_trunk_scan_departure_due(const dsd_opts* opts, const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!opts || !coord || coord->paused || !coord->depart_yield || !trunk_scan_active_out_of_rotation(coord)) {
        return 0;
    }
    return trunk_scan_now_m() >= coord->depart_due_m;
}

/* A live key change for a target of @p type (issue #890 key matrix, dsd_scan_mode_key_capability()): a class that takes
   no keys of its own (D-STAR, YSF, TETRA DMO, M17, analog) refuses every one, a force choice or a map alone included;
   dPMR takes its scrambler key and a force choice of 0 or 1 (-4), as its options cell does. */
static int
target_decryption_capable(unsigned int mode, uint32_t fields, int force) {
    const dsd_scan_key_capability capability = dsd_scan_mode_key_capability((dsd_scan_mode)mode);
    if (capability == DSD_SCAN_KEYS_NONE || capability == DSD_SCAN_KEYS_SESSION) {
        return 0;
    }
    return capability != DSD_SCAN_KEYS_SCRAMBLER || (fields & DSD_TRUNK_KEY_FORCE) == 0U || force == 0 || force == 1;
}

static int
validate_target_decryption(dsd_trunk_scan_target_type type, uint32_t fields, const dsd_key_set* keys,
                           const dsd_dmr_key_map* map, int force) {
    const unsigned int mode = (unsigned int)trunk_scan_target_mode(type);
    if (!target_decryption_capable(mode, fields, force)) {
        return DSD_TRUNK_KEY_INVALID;
    }
    if (((fields & DSD_TRUNK_KEY_MATERIAL) && !dsd_scan_keys_compatible(keys, mode))
        || ((fields & DSD_TRUNK_KEY_MAP) && map->count && mode != DSD_SCAN_MODE_DMR)) {
        return DSD_TRUNK_KEY_INVALID;
    }
    if ((fields & ~(DSD_TRUNK_KEY_MATERIAL | DSD_TRUNK_KEY_MAP | DSD_TRUNK_KEY_FORCE))
        || ((fields & DSD_TRUNK_KEY_MAP) && dsd_dmr_key_map_validate(map))
        || ((fields & DSD_TRUNK_KEY_FORCE) && (force < 0 || force > 255 || (force > 1 && force < 32)))) {
        return DSD_TRUNK_KEY_INVALID;
    }
    return DSD_TRUNK_KEY_APPLIED;
}

static void
target_decryption_mute_policy(dsd_trunk_scan_target_runtime* rt) {
    const dsd_key_scalars* scalar = &rt->keys.scalars;
    const int direct = !rt->keys.keyloader
                       && (scalar->basic_key_present || scalar->scalar_key_present[0] || scalar->scalar_key_present[1]
                           || scalar->aes_key_loaded[0] || scalar->hytera_key_segments);
    rt->profile->values.present &= ~(DSD_SCAN_OPT_MUTE_DMR | DSD_SCAN_OPT_MUTE_P25);
    /* The DMR encrypted-audio mute stays the session's: a call the target's key decrypts plays by the vocoder's
       verdict (issue #655). */
    if (direct) {
        rt->profile->values.present |= DSD_SCAN_OPT_MUTE_P25;
    }
}

static int
commit_target_decryption(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, uint32_t fields,
                         const dsd_key_set* keys, const dsd_dmr_key_map* map, int force) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    dsd_key_set replacement = {0};
    dsd_scan_key_change change = {0};
    int result = DSD_TRUNK_KEY_INVALID;
    if ((fields & DSD_TRUNK_KEY_MATERIAL)
        && (dsd_key_set_copy(&replacement, keys) || dsd_scan_key_change_prepare(state, keys, &change))) {
        goto done;
    }
    /* Preparation is complete before publishing a new owned profile. No
     * fallible operation follows this ownership transfer. */
    if (dsd_scan_profile_ensure(&rt->profile)) {
        goto done;
    }
    if (fields & DSD_TRUNK_KEY_MATERIAL) {
        dsd_key_set_free(&rt->keys);
        rt->keys = replacement;
        DSD_MEMSET(&replacement, 0, sizeof(replacement));
        (void)dsd_scan_key_change_commit(state, &change);
        target_decryption_mute_policy(rt);
    }
    if (fields & DSD_TRUNK_KEY_MAP) {
        rt->profile->dmr_map = *map;
        rt->profile->values.present |= DSD_SCAN_OPT_DMR_MAP;
        rt->profile->values.dmr_map_file[0] = '\0';
    }
    if (fields & DSD_TRUNK_KEY_FORCE) {
        rt->profile->values.present |= DSD_SCAN_OPT_FORCE;
        rt->profile->values.force = force;
    }
    dsd_scan_option_values values_scratch;
    (void)dsd_scan_mode_options(opts, state, trunk_scan_target_values(rt, &values_scratch));
    (void)dsd_scan_maps_enter(state, rt->profile);
    if (fields) {
        dsd_enc_lockout_bump_key_epoch(state);
        trunk_scan_clear_enc_lockout_snapshots(state);
    }
    result = DSD_TRUNK_KEY_APPLIED;
done:
    dsd_key_set_free(&replacement);
    dsd_scan_key_change_clear(&change);
    return result;
}

static int
trunk_scan_apply_decryption(dsd_opts* opts, dsd_state* state, const char* target_id, uint64_t generation,
                            uint32_t fields, const dsd_key_set* keys, const dsd_dmr_key_map* map, int force) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->active >= coord->count || !keys || !map) {
        return DSD_TRUNK_KEY_UNAVAILABLE;
    }
    /* The target a live change named is not on air while the scan is paused. */
    if (coord->paused) {
        return DSD_TRUNK_KEY_STALE;
    }
    const dsd_trunk_scan_target_type type = coord->targets[coord->active].target.type;
    /* An analog target decrypts nothing: no material, map or forcing applies to it. */
    if (trunk_scan_type_is_analog(type)
        || validate_target_decryption(type, fields, keys, map, force) != DSD_TRUNK_KEY_APPLIED) {
        return DSD_TRUNK_KEY_INVALID;
    }
    if (!target_id || strcmp(coord->targets[coord->active].target.id, target_id) != 0
        || !dsd_trunk_tuning_frame_is_current(generation)) {
        return DSD_TRUNK_KEY_STALE;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_TRUNK_KEY_BUSY;
    }
    const int result = commit_target_decryption(opts, state, coord, fields, keys, map, force);
    p25_sm_tick_guard_leave();
    return result;
}

/* The parked target's state machines, which a paused scan has none of: the global ones answer for the manual session.
   Read under the P25 SM tick guard (the watchdog), which a pause and a resume hold. */
int
dsd_engine_trunk_scan_retune_pending(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    return coord && coord->active < coord->count && coord->targets[coord->active].tune_pending;
}

void*
dsd_engine_trunk_scan_active_p25_ctx(void) {
    if (!g_trunk_scan_coord || g_trunk_scan_coord->count == 0 || g_trunk_scan_coord->paused) {
        return NULL;
    }
    dsd_trunk_scan_target_runtime* rt = &g_trunk_scan_coord->targets[g_trunk_scan_coord->active];
    if (rt->target.type != DSD_TRUNK_SCAN_TARGET_P25_TRUNK) {
        return NULL;
    }
    return &rt->p25_ctx;
}

const char*
dsd_engine_trunk_scan_active_chan_csv(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (!coord || coord->paused || coord->active >= coord->count) {
        return NULL;
    }
    const char* chan_csv = coord->targets[coord->active].target.chan_csv;
    return (chan_csv[0] != '\0') ? chan_csv : NULL;
}

int
dsd_engine_trunk_scan_uses_file(const dsd_state* state, const char* path) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    for (size_t i = 0; coord && i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        const int own_list = rt->profile && (rt->profile->values.present & DSD_SCAN_OPT_GROUP);
        /* Filled in once when the target list was read, and once more by the reader of the file. */
        if (dsd_path_user_names_file(rt->target.chan_csv, path)
            || (own_list && dsd_path_user_names_file(rt->profile->values.group_file, path))) {
            return 1;
        }
    }
    return 0;
}

void*
dsd_engine_trunk_scan_active_dmr_ctx(void) {
    if (!g_trunk_scan_coord || g_trunk_scan_coord->count == 0 || g_trunk_scan_coord->paused) {
        return NULL;
    }
    dsd_trunk_scan_target_runtime* rt = &g_trunk_scan_coord->targets[g_trunk_scan_coord->active];
    if (rt->target.type != DSD_TRUNK_SCAN_TARGET_DMR_TRUNK) {
        return NULL;
    }
    return &rt->dmr_ctx;
}

/* Whether @p type is of the conventional @p family whose protocol's activity reports may claim its park
 * (trunk_scan_conventional_family). */
static int
trunk_scan_type_in_conventional_family(dsd_trunk_scan_target_type type, trunk_scan_conventional_family family) {
    return family != TRUNK_SCAN_CONVENTIONAL_FAMILY_NONE && trunk_scan_type_axes_of(type)->family == (uint8_t)family;
}

/* Whether policy lets the reported call hold its target. A P25 group call on a live patch's supergroup is judged by the
 * patch resolver's admission (the supergroup, then each current member), so a listened member carrying the patch holds
 * it; every other call by its own target. A source checked as the literal 0 (DSD_SCAN_ACTIVITY_CHECKED_ZERO_SOURCE,
 * issue #1036) is judged by the radio list's exact `0` row on the decision finally used, as a known radio by its row. */
static int
trunk_scan_activity_tune_allowed(trunk_scan_conventional_family family, const dsd_opts* opts, const dsd_state* state,
                                 const dsd_trunk_scan_activity_identity* call) {
    dsd_tg_policy_decision decision;
    int rc = 0;
    if (call->is_private) {
        rc = dsd_tg_policy_evaluate_private_call(opts, state, call->source, call->target, call->encrypted,
                                                 call->data_call, &decision);
    } else if (family == TRUNK_SCAN_CONVENTIONAL_FAMILY_P25 && dsd_p25_patch_sg_live(state, call->target)) {
        dsd_p25_patch_resolution patch;
        rc = dsd_p25_patch_resolve(opts, state, call->target, call->source, call->encrypted, call->data_call,
                                   DSD_P25_PATCH_RESOLVE_ADMIT, NULL, NULL, &patch);
        decision = patch.decision;
    } else {
        rc = dsd_tg_policy_evaluate_group_call(opts, state, call->target, call->source, call->encrypted,
                                               call->data_call, &decision);
    }
    if (rc == 0 && (call->known & DSD_SCAN_ACTIVITY_CHECKED_ZERO_SOURCE) != 0U && call->source == 0U) {
        (void)dsd_tg_policy_apply_checked_zero_source(state, &decision);
    }
    return rc == 0 && decision.tune_allowed;
}

/* A numeric conventional report as the hold decision reads it: its fields as given, and the checked-zero mark. */
static dsd_trunk_scan_activity_identity
trunk_scan_report_identity(uint32_t target, uint32_t source, int is_private, int encrypted, int data_call,
                           int source_zero_checked) {
    dsd_trunk_scan_activity_identity call;
    DSD_MEMSET(&call, 0, sizeof call);
    call.target = target;
    call.source = source;
    call.is_private = (uint8_t)(is_private != 0);
    call.encrypted = (uint8_t)(encrypted != 0);
    call.data_call = (uint8_t)(data_call != 0);
    if (source_zero_checked && source == 0U) {
        call.known = DSD_SCAN_ACTIVITY_CHECKED_ZERO_SOURCE;
    }
    return call;
}

/* The target a conventional @p family's report may hold, or NULL: the parked target, of that family, while the scan
 * runs, the report's call admitted by the receive policy on its own protocol and slot (issue #637), voice-only scanning
 * off, and the report heard on the target's own landed visit (issue #890). The hold decision is protocol-independent,
 * so every entry point below goes through here and differs only in the family and the policy it applies. */
static dsd_trunk_scan_target_runtime*
trunk_scan_conventional_report_target(trunk_scan_conventional_family family, const dsd_opts* opts,
                                      const dsd_state* state, int protocol, int slot) {
    if (!dsd_receive_allows(opts, state, protocol, slot)) {
        return NULL;
    }
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    /* A paused scan's target is not on air: the manual session's traffic holds nothing. */
    if (!opts || !state || !coord || coord->count == 0 || coord->paused) {
        return NULL;
    }
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    /* Voice-only scan: headers alone never hold, voice headers included; decoded voice media refreshes the hold in
     * trunk_scan_tick_locked(). */
    if (!trunk_scan_type_in_conventional_family(rt->target.type, family) || opts->scan_voice_only == 1
        || !trunk_scan_observation_on_target(state, coord)) {
        return NULL;
    }
    return rt;
}

static void
trunk_scan_conventional_hold(dsd_trunk_scan_target_runtime* rt) {
    rt->last_allowed_activity_m = trunk_scan_now_m();
    trunk_scan_disarm_dwell(rt, TRUNK_SCAN_DWELL_DISARM_ACTIVITY_HOLD);
}

static void
trunk_scan_conventional_activity(trunk_scan_conventional_family family, const dsd_opts* opts, const dsd_state* state,
                                 int protocol, int slot, const dsd_trunk_scan_activity_identity* call) {
    dsd_trunk_scan_target_runtime* rt = trunk_scan_conventional_report_target(family, opts, state, protocol, slot);
    if (rt && trunk_scan_activity_tune_allowed(family, opts, state, call)) {
        trunk_scan_conventional_hold(rt);
    }
}

/* The conventional family a simplex digital protocol's report claims (issue #890), NONE for any other protocol. */
static trunk_scan_conventional_family
trunk_scan_digital_family(int protocol) {
    if (DSD_SYNC_IS_YSF(protocol)) {
        return TRUNK_SCAN_CONVENTIONAL_FAMILY_YSF;
    }
    if (DSD_SYNC_IS_DSTAR(protocol)) {
        return TRUNK_SCAN_CONVENTIONAL_FAMILY_DSTAR;
    }
    if (DSD_SYNC_IS_DPMR(protocol)) {
        return TRUNK_SCAN_CONVENTIONAL_FAMILY_DPMR;
    }
    if (DSD_SYNC_IS_M17(protocol)) {
        return TRUNK_SCAN_CONVENTIONAL_FAMILY_M17;
    }
    return DSD_SYNC_IS_TETRA(protocol) ? TRUNK_SCAN_CONVENTIONAL_FAMILY_TETRA_DMO : TRUNK_SCAN_CONVENTIONAL_FAMILY_NONE;
}

void
dsd_engine_trunk_scan_digital_conventional_activity(const dsd_opts* opts, const dsd_state* state, int protocol,
                                                    int slot, const dsd_trunk_scan_activity_identity* identity) {
    const trunk_scan_conventional_family family = trunk_scan_digital_family(protocol);
    if (!identity || family == TRUNK_SCAN_CONVENTIONAL_FAMILY_NONE) {
        return;
    }
    /* The scan's policy table, as checked voice media is judged (dsd_scan_activity_policy_allows()). */
    dsd_trunk_scan_target_runtime* rt = trunk_scan_conventional_report_target(family, opts, state, protocol, slot);
    if (rt && dsd_scan_activity_policy_allows(opts, state, protocol, identity)) {
        trunk_scan_conventional_hold(rt);
    }
}

void
dsd_engine_trunk_scan_dmr_conventional_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target,
                                                uint32_t source, int is_private, int encrypted, int data_call) {
    /* A DMR report comes from the slot being decoded. */
    const dsd_trunk_scan_activity_identity call =
        trunk_scan_report_identity(target, source, is_private, encrypted, data_call, 0);
    trunk_scan_conventional_activity(TRUNK_SCAN_CONVENTIONAL_FAMILY_DMR, opts, state, DSD_SYNC_DMR_BS_VOICE_POS,
                                     state ? state->currentslot : 0, &call);
}

void
dsd_engine_trunk_scan_nxdn_conventional_activity(const dsd_opts* opts, const dsd_state* state, uint32_t target,
                                                 uint32_t source, int is_private, int encrypted, int data_call) {
    const dsd_trunk_scan_activity_identity call =
        trunk_scan_report_identity(target, source, is_private, encrypted, data_call, 0);
    trunk_scan_conventional_activity(TRUNK_SCAN_CONVENTIONAL_FAMILY_NXDN, opts, state, DSD_SYNC_NXDN_POS, 0, &call);
}

void
dsd_engine_trunk_scan_p25_conventional_activity(const dsd_opts* opts, const dsd_state* state, int protocol, int slot,
                                                uint32_t target, uint32_t source, int is_private, int encrypted,
                                                int data_call, int source_zero_checked) {
    const dsd_trunk_scan_activity_identity call =
        trunk_scan_report_identity(target, source, is_private, encrypted, data_call, source_zero_checked);
    trunk_scan_conventional_activity(TRUNK_SCAN_CONVENTIONAL_FAMILY_P25, opts, state, protocol, slot, &call);
}

static void
trunk_scan_uninstall_runtime_hooks(const dsd_trunk_scan_coord* coord) {
    if (g_trunk_scan_coord != coord) {
        return;
    }
    g_trunk_scan_coord = NULL;
    dsd_trunk_scan_hooks_set(NULL);
}

static void
trunk_scan_coord_free(dsd_trunk_scan_coord* coord) {
    if (!coord) {
        return;
    }
    for (size_t i = 0; i < coord->count; i++) {
        free(coord->targets[i].snapshot.trunk_lcn_freq_ext);
        dsd_p25_site_snapshot_clear(&coord->targets[i].snapshot.site);
        dsd_key_set_free(&coord->targets[i].keys);
        dsd_scan_profile_free(coord->targets[i].profile);
        DSD_SECURE_ZERO(&coord->targets[i].target.single_key_scalars,
                        sizeof(coord->targets[i].target.single_key_scalars));
    }
    free(coord->scratch_snapshot.trunk_lcn_freq_ext);
    dsd_p25_site_snapshot_clear(&coord->scratch_snapshot.site);
    free(coord->empty_snapshot.trunk_lcn_freq_ext);
    dsd_p25_site_snapshot_clear(&coord->empty_snapshot.site);
    free(coord->list_index);
    free(coord->targets);
    free(coord);
}

static void
trunk_scan_free(void* ptr) {
    trunk_scan_uninstall_runtime_hooks((const dsd_trunk_scan_coord*)ptr);
    trunk_scan_coord_free((dsd_trunk_scan_coord*)ptr);
}

static void
trunk_scan_install_runtime_hooks(dsd_trunk_scan_coord* coord) {
    g_trunk_scan_coord = coord;
    dsd_trunk_scan_hooks hooks = {0};
    hooks.p25_ctx = dsd_engine_trunk_scan_active_p25_ctx;
    hooks.dmr_ctx = dsd_engine_trunk_scan_active_dmr_ctx;
    hooks.tick = dsd_engine_trunk_scan_tick;
    hooks.dwell_due = dsd_engine_trunk_scan_dwell_due;
    hooks.dmr_conventional_activity = dsd_engine_trunk_scan_dmr_conventional_activity;
    hooks.nxdn_conventional_activity = dsd_engine_trunk_scan_nxdn_conventional_activity;
    hooks.p25_conventional_activity = dsd_engine_trunk_scan_p25_conventional_activity;
    hooks.digital_conventional_activity = dsd_engine_trunk_scan_digital_conventional_activity;
    hooks.active_chan_csv = dsd_engine_trunk_scan_active_chan_csv;
    hooks.enc_lockout_clear_snapshots = trunk_scan_clear_enc_lockout_snapshots;
    hooks.control = dsd_engine_trunk_scan_control;
    hooks.unavoid = dsd_engine_trunk_scan_unavoid_target;
    hooks.list_set = dsd_engine_trunk_scan_list_set;
    hooks.decryption_apply = trunk_scan_apply_decryption;
    dsd_trunk_scan_hooks_set(&hooks);
}

static int
trunk_scan_init_validate(const dsd_opts* opts, const dsd_state* state, char* err, size_t err_sz) {
    if (opts->scanner_mode == 1) {
        scan_set_error(err, err_sz, "--trunk-scan cannot be combined with -Y scanner mode");
        return -1;
    }
    if (opts->chan_in_file[0] != '\0') {
        scan_set_error(err, err_sz, "--trunk-scan cannot use a global channel map; use per-target chan_csv values");
        return -1;
    }
    if (opts->p25_bandplan_in_file[0] != '\0') {
        scan_set_error(err, err_sz,
                       "--trunk-scan cannot use a global P25 band plan; use per-target p25_bandplan_csv values");
        return -1;
    }
    if (opts->trunk_scan_list_count <= 0 || opts->trunk_scan_lists[0].path[0] == '\0') {
        scan_set_error(err, err_sz, "--trunk-scan requires targets_csv");
        return -1;
    }
    char why[160];
    if (dsd_trunk_scan_lists_describe_fault(opts->trunk_scan_lists, opts->trunk_scan_list_count, why, sizeof why)
        != 0) {
        scan_set_error(err, err_sz, "%s", why);
        return -1;
    }
    if (dsd_opts_input_is_iq_replay(opts)) {
        scan_set_error(err, err_sz, "--trunk-scan cannot use IQ replay input because replay cannot retune");
        return -1;
    }
    if (dsd_opts_input_is_fixed_stream(opts)) {
        const dsd_fixed_stream_words* words = dsd_opts_fixed_stream_words(opts);
        scan_set_error(err, err_sz, "--trunk-scan cannot use %s: it decodes only %s", words->a_input, words->channel);
        return -1;
    }
    if (!trunk_scan_has_tuning_backend(opts, state)) {
        scan_set_error(err, err_sz, "--trunk-scan requires an open RTL input or rigctl tuning");
        return -1;
    }
    return 0;
}

static dsd_trunk_scan_coord*
trunk_scan_coord_create(const dsd_trunk_scan_target_list* list, const dsd_opts* opts, char* err, size_t err_sz) {
    dsd_trunk_scan_coord* coord = (dsd_trunk_scan_coord*)calloc(1, sizeof(*coord));
    if (!coord) {
        scan_set_error(err, err_sz, "failed to allocate trunk scan coordinator");
        return NULL;
    }
    /* The parser refuses a list with no targets and startup a session with no list, so none comes here empty. */
    if (list->count == 0U) {
        scan_set_error(err, err_sz, "trunk scan target CSV has no targets");
        trunk_scan_coord_free(coord);
        return NULL;
    }
    if (list->count > dsd_trunk_scan_max_targets()) {
        scan_set_error(err, err_sz, "%zu trunk scan targets exceed the %d MB target budget (%zu KB each; %zu maximum)",
                       list->count, DSD_TRUNK_SCAN_TARGET_MEMORY_BUDGET_BYTES / (1024 * 1024),
                       sizeof(dsd_trunk_scan_target_runtime) / 1024U, dsd_trunk_scan_max_targets());
        trunk_scan_coord_free(coord);
        return NULL;
    }
    /* count is what trunk_scan_coord_free() walks, so publish it only once the array
     * it indexes exists. */
    coord->targets = (dsd_trunk_scan_target_runtime*)calloc(list->count, sizeof *coord->targets);
    if (!coord->targets) {
        scan_set_error(err, err_sz, "failed to allocate trunk scan targets");
        trunk_scan_coord_free(coord);
        return NULL;
    }
    coord->count = list->count;
    coord->session = dsd_scan_row_edit_new_session();
    coord->gain_editable = trunk_scan_gain_editable(opts);
    trunk_scan_capture_saved_opts(coord, opts);
    return coord;
}

// Each target carries its own missing-channel ledger and channel map, so the exit summary the
// engine logs once for a single system becomes one line per target here: an NXDN target with a
// channel map, and any target whose DMR ledger holds a channel, named by its id (discussion #900 F1;
// an empty ledger logs nothing).
static void
trunk_scan_log_missing_channel_summaries(dsd_trunk_scan_coord* coord, const dsd_state* state) {
    if (!coord || coord->count == 0) {
        return;
    }
    /* A paused scan saved its target as it paused: the live state is the manual session's, never a target's. */
    if (!coord->paused && coord->active < coord->count) {
        trunk_scan_save_target_snapshot(coord, state, &coord->targets[coord->active]);
    }
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        dmr_t3_missing_log_summary_for(&rt->snapshot.dmr_chan.missing, TRUNK_SCAN_SHOWN(rt));
        if (!trunk_scan_type_is_nxdn_trunk(rt->target.type)) {
            continue;
        }
        nxdn_trunk_diag_log_summary_for(rt->target.chan_csv, &rt->snapshot.nxdn_diag, trunk_scan_snapshot_chan_lookup,
                                        &rt->snapshot);
    }
}

/* Detach the attached coordinator @p coord and release it. @p failed_init: an init that attached it and then failed,
   whose rollback puts back the scan-start modulation as well (trunk_scan_restore_saved_opts()). */
static void
trunk_scan_detach(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int failed_init) {
    trunk_scan_log_missing_channel_summaries(coord, state);
    dsd_engine_channel_scan_leave(opts, state);
    if (failed_init) {
        trunk_scan_restore_saved_opts(opts, coord);
    } else {
        trunk_scan_restore_saved_trunk_gain_opts(opts, coord);
    }
    dsd_scan_groups_leave(state);
    dsd_scan_maps_leave(state);
    dsd_scan_keys_leave(state);
    trunk_scan_uninstall_runtime_hooks(coord);
    /* No entry outlives its coordinator (issue #644). */
    dsd_engine_scan_entry_intent_cancel(state);
    /* Nor does a quiet check of its targets (issue #834). */
    dsd_engine_scan_quiet_note_change(state);
    trunk_scan_clear_published_target(state);
    (void)dsd_engine_scan_own(state, 0, NULL, NULL);
}

/* Undo a partially-attached init: restore the global opts the coordinator
 * captured, release the coordinator and its snapshots, and drop the target
 * list's owned storage. */
static void
trunk_scan_init_release(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord,
                        dsd_trunk_scan_target_list* list) {
    dsd_engine_channel_scan_leave(opts, state);
    trunk_scan_restore_saved_opts(opts, coord);
    dsd_scan_groups_leave(state);
    dsd_scan_maps_leave(state);
    dsd_scan_keys_leave(state);
    trunk_scan_coord_free(coord);
    dsd_trunk_scan_target_list_reset(list);
}

/* A list's name (issue #697): its file name without folder and extension, sanitized and cut to fit
   (dsd_channel_label_sanitize(): never inside a UTF-8 character, no control characters). A file name that is only an
   extension (".csv") keeps it. */
static void
trunk_scan_list_name(const char* path, char* out, size_t out_size) {
    const char* base = path;
    for (const char* p = path; *p != '\0'; p++) {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
    }
    /* The extension is found on the whole name before any of it is cut. */
    const char* dot = strrchr(base, '.');
    const size_t stem_len = (dot != NULL && dot != base) ? (size_t)(dot - base) : strlen(base);
    char stem[DSD_TRUNK_SCAN_LIST_NAME_SIZE * 4];
    const size_t keep = stem_len < sizeof stem ? stem_len : sizeof stem - 1U;
    DSD_MEMCPY(stem, base, keep);
    stem[keep] = '\0';
    dsd_channel_label_sanitize(stem, out, out_size);
}

/* Load one list's CSV into @p out. A parser error is said with the file it is about first, unless it names it (the
   file that does not open). */
static int
trunk_scan_load_list_csv(const char* path, const dsd_opts* opts, dsd_trunk_scan_target_list* out, char* err,
                         size_t err_sz) {
    char detail[DSD_TRUNK_SCAN_ROW_ERROR_MAX];
    detail[0] = '\0';
    if (dsd_trunk_scan_load_targets_csv(path, opts, out, detail, sizeof detail) == 0) {
        return 0;
    }
    if (strstr(detail, path) != NULL) {
        scan_set_error(err, err_sz, "%s", detail);
    } else {
        scan_set_error(err, err_sz, "%s: %s", path, detail);
    }
    return -1;
}

/* The lists merged into the session's targets (issue #697), as trunk_scan_merge_lists() hands them to
   trunk_scan_attach_lists(): each list's entry, each target's lists (bit l for list l) and the storage every entry's
   members point into. trunk_scan_merged_lists_release() frees what the attach did not take. */
typedef struct {
    dsd_trunk_scan_list_entry lists[DSD_TRUNK_SCAN_MAX_LISTS];
    uint8_t* masks;
    size_t* index;
} trunk_scan_merged_lists;

static void
trunk_scan_merged_lists_release(trunk_scan_merged_lists* merged) {
    free(merged->masks);
    free(merged->index);
    DSD_MEMSET(merged, 0, sizeof *merged);
}

/* List @p l's rows into @p entry and @p out: each row's target into @p members (its index, @p row_targets), the list's
   bit into that target's mask, and a row that loads a new target appended to @p out, so the list's own run is the
   targets it appended. */
static int
trunk_scan_merge_list_rows(const dsd_trunk_scan_target_list* list, int l, const size_t* row_targets, size_t* members,
                           dsd_trunk_scan_target_list* out, trunk_scan_merged_lists* merged) {
    dsd_trunk_scan_list_entry* entry = &merged->lists[l];
    entry->first = out->count;
    entry->members = members;
    entry->member_count = list->count;
    for (size_t r = 0; r < list->count; r++) {
        const size_t target = row_targets[r];
        /* A row is a target merged already or the next new one (dsd_trunk_scan_check_target_lists()). */
        if (target > out->count || target >= out->capacity) {
            return -1;
        }
        members[r] = target;
        merged->masks[target] |= (uint8_t)(1U << l);
        if (target == out->count) {
            out->targets[out->count++] = list->targets[r];
        }
    }
    entry->count = out->count - entry->first;
    return 0;
}

/* The storage a merge of @p rows rows into @p distinct targets fills: @p out's targets (its capacity set) and
   @p merged's masks and member indices (one per row). Returns whether all of it allocated. */
static int
trunk_scan_merged_lists_alloc(size_t rows, size_t distinct, dsd_trunk_scan_target_list* out,
                              trunk_scan_merged_lists* merged) {
    const size_t slots = distinct > 0U ? distinct : 1U;
    out->targets = (dsd_trunk_scan_target*)calloc(slots, sizeof *out->targets);
    merged->masks = (uint8_t*)calloc(slots, sizeof *merged->masks);
    merged->index = (size_t*)calloc(rows > 0U ? rows : 1U, sizeof *merged->index);
    const int allocated = out->targets != NULL && merged->masks != NULL && merged->index != NULL;
    out->capacity = allocated ? distinct : 0U;
    return allocated;
}

/* Put @p count loaded lists into @p out: the @p distinct rows that load a new target (@p row_targets, every row of
   every list in order, from dsd_trunk_scan_check_target_lists()), in list order, then row order; and into @p merged
   each list's name, start state, own run and members, and each target's lists. On a failure nothing
   is kept. */
static int
trunk_scan_merge_lists(const dsd_opts* opts, const dsd_trunk_scan_target_list* lists, int count,
                       const size_t* row_targets, size_t distinct, dsd_trunk_scan_target_list* out,
                       trunk_scan_merged_lists* merged, char* err, size_t err_sz) {
    size_t rows = 0U;
    for (int l = 0; l < count; l++) {
        rows += lists[l].count;
    }
    const int allocated = trunk_scan_merged_lists_alloc(rows, distinct, out, merged);
    int rc = allocated ? 0 : -1;
    /* Each list's members sit where its rows sit in row_targets. */
    size_t at = 0U;
    for (int l = 0; l < count && rc == 0; l++) {
        merged->lists[l].enabled = opts->trunk_scan_lists[l].start_off ? 0 : 1;
        trunk_scan_list_name(opts->trunk_scan_lists[l].path, merged->lists[l].name, sizeof merged->lists[l].name);
        rc = trunk_scan_merge_list_rows(&lists[l], l, row_targets + at, merged->index + at, out, merged);
        at += lists[l].count;
    }
    if (rc != 0) {
        /* Past the allocation, only a row index the merge rule did not hand out fails. */
        scan_set_error(err, err_sz, "%s",
                       allocated ? "failed to merge the trunk scan target lists"
                                 : "failed to allocate trunk scan targets");
        trunk_scan_merged_lists_release(merged);
        dsd_trunk_scan_target_list_reset(out);
    }
    return rc;
}

/*
 * Load every configured list (issue #697), in order, into @p out and @p merged: each through the one parser, its
 * errors naming its file, then merged by the rule across lists (dsd_trunk_scan_check_target_lists(): a row whose id an
 * earlier list holds is that target when its settings are the same, else refused naming both files and rows; the
 * distinct targets within the target budget). Each list loaded is reset (its keys erased) whatever happens; on a
 * failure nothing is left to undo, since nothing is attached yet.
 */
static int
trunk_scan_load_lists(const dsd_opts* opts, dsd_trunk_scan_target_list* out, trunk_scan_merged_lists* merged, char* err,
                      size_t err_sz) {
    dsd_trunk_scan_target_list lists[DSD_TRUNK_SCAN_MAX_LISTS];
    DSD_MEMSET(lists, 0, sizeof lists);
    const char* names[DSD_TRUNK_SCAN_MAX_LISTS] = {0};
    const int count = opts->trunk_scan_list_count;
    if (count < 1 || count > DSD_TRUNK_SCAN_MAX_LISTS) {
        scan_set_error(err, err_sz, "a trunk scan takes 1 to %d target lists", DSD_TRUNK_SCAN_MAX_LISTS);
        return -1;
    }
    int rc = 0;
    int loaded = 0;
    size_t rows = 0U;
    for (; loaded < count && rc == 0; loaded++) {
        names[loaded] = opts->trunk_scan_lists[loaded].path;
        rc = trunk_scan_load_list_csv(names[loaded], opts, &lists[loaded], err, err_sz);
        rows += lists[loaded].count;
    }
    const size_t row_target_count = rows > 0U ? rows : 1U;
    size_t* row_targets = rc == 0 ? (size_t*)calloc(row_target_count, sizeof *row_targets) : NULL;
    if (rc == 0 && row_targets == NULL) {
        scan_set_error(err, err_sz, "failed to allocate trunk scan targets");
        rc = -1;
    }
    size_t distinct = 0U;
    if (rc == 0) {
        rc = dsd_trunk_scan_check_target_lists(lists, names, (size_t)count, row_targets, row_target_count, &distinct,
                                               err, err_sz);
    }
    if (rc == 0) {
        rc = trunk_scan_merge_lists(opts, lists, count, row_targets, distinct, out, merged, err, err_sz);
    }
    free(row_targets);
    for (int l = 0; l < loaded; l++) {
        dsd_trunk_scan_target_list_reset(&lists[l]);
    }
    return rc;
}

/* Give the coordinator the lists (issue #697): each target learns its owner and every list that holds it, the
   coordinator takes the lists' member indices, and counts the distinct targets of each set of lists. */
static void
trunk_scan_attach_lists(dsd_trunk_scan_coord* coord, trunk_scan_merged_lists* merged, int count) {
    for (int l = 0; l < count; l++) {
        coord->lists[l] = merged->lists[l];
        for (size_t i = merged->lists[l].first; i < merged->lists[l].first + merged->lists[l].count && i < coord->count;
             i++) {
            coord->targets[i].list = (uint8_t)l;
        }
    }
    DSD_MEMSET(coord->membership_counts, 0, sizeof coord->membership_counts);
    for (size_t i = 0; i < coord->count; i++) {
        const uint8_t mask = merged->masks[i];
        coord->targets[i].lists = mask;
        if (mask != 0U && coord->membership_counts[mask - 1U] < UINT16_MAX) {
            coord->membership_counts[mask - 1U]++;
        }
    }
    coord->list_index = merged->index;
    merged->index = NULL;
    coord->list_count = count;
    coord->lists_seq = trunk_scan_next_lists_seq();
    trunk_scan_lists_changed(coord);
    coord->ordinal_active = SIZE_MAX; /* counted at the first publication */
}

/* The target the scan starts on: the first in the rotation (one whose every list starts off is passed over) the scan
   can visit (trunk_scan_target_skipped(): a width the DSP rate can filter, a TETRA DMO chain that can run), else the
   first that only waits for the radio to publish its DSP rate (a TETRA DMO target, whose park the retune refuses until
   then, the cooldown's retry landing it once the rate is known). coord->count when the scan can visit none of them,
   which refuses the start (issue #890 A3): it used to start on a target its park then refused, and run on nowhere. */
static size_t
trunk_scan_start_target(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    size_t waiting = coord->count;
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        if (!trunk_scan_target_in_rotation(coord, rt)) {
            continue;
        }
        if (!trunk_scan_target_skipped(opts, state, coord, rt, rate_hz)) {
            return i;
        }
        if (waiting == coord->count
            && dsd_engine_scan_tetra_row_waits(trunk_scan_type_tetra_skip(opts, state, rt->target.type, rate_hz))) {
            waiting = i;
        }
    }
    return waiting;
}

/* Room for either reason trunk_scan_skip_text() writes. */
#define TRUNK_SCAN_SKIP_TEXT_MAX                                                                                       \
    (DSD_ANALOG_ERROR_TEXT_MAX > DSD_ENGINE_TETRA_ROW_TEXT_MAX ? DSD_ANALOG_ERROR_TEXT_MAX                             \
                                                               : DSD_ENGINE_TETRA_ROW_TEXT_MAX)

/* Why target @p rt is skipped at every visit at DSP rate @p rate_hz, in @p out: its TETRA DMO chain's reason (the full
   text, @p brief 0, or the status line's), else its width's. */
static void
trunk_scan_skip_text(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt, int rate_hz,
                     int brief, char* out, size_t out_size) {
    const dsd_engine_tetra_row tetra = trunk_scan_type_tetra_skip(opts, state, rt->target.type, rate_hz);
    if (tetra != DSD_ENGINE_TETRA_ROW_OK) {
        dsd_engine_scan_tetra_row_text(opts, tetra, rate_hz, brief, out, out_size);
        return;
    }
    dsd_scan_option_values scratch;
    (void)dsd_engine_scan_analog_width_skipped(opts, state, trunk_scan_target_values(rt, &scratch),
                                               dsd_scan_mode_analog_kind(trunk_scan_target_mode(rt->target.type)),
                                               rate_hz, out, out_size);
}

/* A start none of whose targets in the rotation the scan can visit (trunk_scan_start_target()), refused in @p err with
   the first one's reason and how many more there are. */
static void
trunk_scan_start_refusal(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, char* err,
                         size_t err_sz) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    const dsd_trunk_scan_target_runtime* first = NULL;
    size_t skipped = 0U;
    for (size_t i = 0; i < coord->count; i++) {
        if (trunk_scan_target_in_rotation(coord, &coord->targets[i])) {
            first = first ? first : &coord->targets[i];
            skipped++;
        }
    }
    if (!first) {
        scan_set_error(err, err_sz, "--trunk-scan: no target is in a list that is on");
        return;
    }
    char why[TRUNK_SCAN_SKIP_TEXT_MAX];
    trunk_scan_skip_text(opts, state, first, rate_hz, 0, why, sizeof why);
    if (skipped > 1U) {
        scan_set_error(err, err_sz,
                       "--trunk-scan: no target can be visited on this input; target \"%s\" (and %zu more): %s",
                       TRUNK_SCAN_SHOWN(first), skipped - 1U, why);
        return;
    }
    scan_set_error(err, err_sz, "--trunk-scan: no target can be visited on this input; target \"%s\": %s",
                   TRUNK_SCAN_SHOWN(first), why);
}

/* What list @p l shares with the lists before it, for its start log line (issue #697): " (3 also in list 1)", or
   " (5 also in lists 1, 2)" when its shared rows were loaded by more than one earlier list; "" when it shares none.
   A row an earlier list loaded is that list's target, so the lines' targets less their "also" add up to the total. */
static void
trunk_scan_list_also(const dsd_trunk_scan_coord* coord, int l, char* out, size_t out_size) {
    const dsd_trunk_scan_list_entry* entry = &coord->lists[l];
    size_t also = 0U;
    unsigned int owners = 0U;
    for (size_t r = 0; r < entry->member_count; r++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[entry->members[r]];
        if (rt->list != (uint8_t)l) {
            also++;
            owners |= 1U << rt->list;
        }
    }
    out[0] = '\0';
    if (also == 0U) {
        return;
    }
    char named[DSD_TRUNK_SCAN_MAX_LISTS * 4];
    named[0] = '\0';
    size_t used = 0U;
    int lists = 0;
    for (int k = 0; k < l && used < sizeof named; k++) {
        if ((owners & (1U << k)) != 0U) {
            const int n = DSD_SNPRINTF(named + used, sizeof named - used, "%s%d", lists > 0 ? ", " : "", k + 1);
            used += n > 0 ? (size_t)n : 0U;
            lists++;
        }
    }
    DSD_SNPRINTF(out, out_size, " (%zu also in list%s %s)", also, lists > 1 ? "s" : "", named);
}

static void
trunk_scan_log_lists(const dsd_trunk_scan_coord* coord) {
    if (coord->list_count < 2) {
        LOG_INFO("NOTICE: Trunk scan enabled with %zu targets\n", coord->count);
        return;
    }
    LOG_INFO("NOTICE: Trunk scan enabled with %zu targets in %d lists\n", coord->count, coord->list_count);
    for (int l = 0; l < coord->list_count; l++) {
        char also[64];
        trunk_scan_list_also(coord, l, also, sizeof also);
        LOG_INFO("NOTICE: Trunk scan list %d (%s): %zu targets%s, %s\n", l + 1, coord->lists[l].name,
                 coord->lists[l].member_count, also, coord->lists[l].enabled ? "on" : "off");
    }
}

static dsd_scan_entry_reason trunk_scan_entry_reason(const dsd_opts* opts, const dsd_state* state,
                                                     const dsd_trunk_scan_coord* coord,
                                                     const dsd_trunk_scan_target_runtime* rt, int rate_hz);
static dsd_scan_goto_result trunk_scan_goto_outcome(dsd_state* state, dsd_trunk_scan_coord* coord, size_t index);

/* --trunk-scan-hold's refusal of target @p rt for its lists (issue #644): each list that holds it and is off, by
   number and name ("list 1, conv; list 2, low"), and how to start it. A target in one list names that list. */
static void
trunk_scan_hold_lists_off(const dsd_trunk_scan_coord* coord, const dsd_trunk_scan_target_runtime* rt, char* err,
                          size_t err_sz) {
    char named[DSD_TRUNK_SCAN_MAX_LISTS * (DSD_TRUNK_SCAN_LIST_NAME_SIZE + 12)];
    size_t used = 0U;
    int off = 0;
    named[0] = '\0';
    for (int l = 0; l < coord->list_count && used < sizeof named; l++) {
        if ((rt->lists & (1U << l)) != 0U && !coord->lists[l].enabled) {
            const int n = DSD_SNPRINTF(named + used, sizeof named - used, "%slist %d, %s", off > 0 ? "; " : "", l + 1,
                                       coord->lists[l].name);
            used += n > 0 ? (size_t)n : 0U;
            off++;
        }
    }
    if (off > 1) {
        scan_set_error(err, err_sz,
                       "--trunk-scan-hold: target \"%s\" is in lists that are off (%s); start one of them on",
                       TRUNK_SCAN_SHOWN(rt), named);
        return;
    }
    scan_set_error(err, err_sz, "--trunk-scan-hold: target \"%s\" is in a list that is off (%s); start that list on",
                   TRUNK_SCAN_SHOWN(rt), named);
}

/* Why --trunk-scan-hold cannot start on target @p rt (issue #644), in @p err: the reason a typed frequency's toast
   gives, with what it is about, the list off or the width the DSP rate cannot filter. */
static void
trunk_scan_hold_refusal(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                        const dsd_trunk_scan_target_runtime* rt, dsd_scan_entry_reason reason, int rate_hz, char* err,
                        size_t err_sz) {
    const char* id = TRUNK_SCAN_SHOWN(rt);
    if (reason == DSD_SCAN_ENTRY_AVOIDED) {
        scan_set_error(err, err_sz, "--trunk-scan-hold: target \"%s\" is avoided", id);
        return;
    }
    if (reason == DSD_SCAN_ENTRY_LIST_OFF) {
        trunk_scan_hold_lists_off(coord, rt, err, err_sz);
        return;
    }
    char brief[TRUNK_SCAN_SKIP_TEXT_MAX];
    if (reason != DSD_SCAN_ENTRY_WIDTH) {
        /* A TETRA DMO target whose chain cannot run (issue #890). */
        trunk_scan_skip_text(opts, state, rt, rate_hz, 0, brief, sizeof brief);
        scan_set_error(err, err_sz, "--trunk-scan-hold: target \"%s\" cannot be visited: %s", id, brief);
        return;
    }
    trunk_scan_skip_text(opts, state, rt, rate_hz, 1, brief, sizeof brief);
    scan_set_error(err, err_sz, "--trunk-scan-hold: target \"%s\"'s width does not fit (%s)", id, brief);
}

/* The target --trunk-scan-hold starts the scan on (issue #644), into @p out: the one whose id it names, which the
   rotation takes (trunk_scan_entry_reason(), the rule a typed frequency's pick follows). An id is one target, however
   many lists hold it (issue #697). Refused, the error naming the id and why, for an id no target has, a target every
   list of which starts off, one avoided, and one whose width does not fit. */
static int
trunk_scan_hold_target(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, size_t* out,
                       char* err, size_t err_sz) {
    size_t index = 0U;
    while (index < coord->count && strcmp(coord->targets[index].target.id, opts->trunk_scan_hold_id) != 0) {
        index++;
    }
    if (index >= coord->count) {
        /* Never the id given: a value the command line took whatever it starts with (issue #1037). */
        scan_set_error(err, err_sz, "--trunk-scan-hold: no target in the trunk-scan lists has that id");
        return -1;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[index];
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    const dsd_scan_entry_reason reason = trunk_scan_entry_reason(opts, state, coord, rt, rate_hz);
    if (reason != DSD_SCAN_ENTRY_OK) {
        trunk_scan_hold_refusal(opts, state, coord, rt, reason, rate_hz, err, err_sz);
        return -1;
    }
    *out = index;
    return 0;
}

/* The start park of the --trunk-scan-hold target @p index came to what a go-to's would (trunk_scan_goto_outcome()):
   on air, the entry hold now; in flight, the entry waits on that park, whose landing holds it and whose failure is
   kept; refused or deferred, the failure is kept for app-control to name once, and the scan runs on unheld. The start
   logs which, once. */
static void
trunk_scan_hold_started(dsd_state* state, dsd_trunk_scan_coord* coord, size_t index) {
    const dsd_scan_goto_result result = trunk_scan_goto_outcome(state, coord, index);
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[index];
    const dsd_trunk_scan_target* target = &rt->target;
    if (result == DSD_SCAN_GOTO_HOLDING) {
        LOG_INFO("NOTICE: Trunk scan starts held on target '%s' (--trunk-scan-hold)\n", TRUNK_SCAN_SHOWN(rt));
        return;
    }
    if (result == DSD_SCAN_GOTO_PENDING) {
        LOG_INFO("NOTICE: Trunk scan starts on target '%s' (--trunk-scan-hold); it holds there once the tune lands\n",
                 TRUNK_SCAN_SHOWN(rt));
        return;
    }
    LOG_WARN("WARNING: --trunk-scan-hold: the tune to target '%s' was %s; the scan runs on unheld\n",
             TRUNK_SCAN_SHOWN(rt), result == DSD_SCAN_GOTO_DEFERRED ? "deferred" : "refused");
    const dsd_engine_scan_entry_intent intent = {
        .active = 1U,
        .by = (uint8_t)DSD_ENGINE_SCAN_LANDING_TARGET,
        .row = (int)index,
        .session = coord->session,
    };
    dsd_engine_scan_entry_note_failure(state, &intent, result, target->label[0] != '\0' ? target->label : target->id);
}

/* The target this start parks first, into @p out: the one --trunk-scan-hold names (refused as
   trunk_scan_hold_target() says), else trunk_scan_start_target()'s, the start refused when that finds none it can
   visit (trunk_scan_start_refusal(), issue #890). The start takes the option, whatever comes of its park. */
static int
trunk_scan_pick_start(dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord, size_t* out, char* err,
                      size_t err_sz) {
    *out = trunk_scan_start_target(opts, state, coord);
    int rc = 0;
    if (opts->trunk_scan_hold_id[0] != '\0') {
        rc = trunk_scan_hold_target(opts, state, coord, out, err, err_sz);
    } else if (*out >= coord->count) {
        trunk_scan_start_refusal(opts, state, coord, err, err_sz);
        rc = -1;
    }
    opts->trunk_scan_hold_id[0] = '\0';
    return rc;
}

/* The start's park of target @p start; a held start's (@p hold) is noted and read as a go-to's
   (trunk_scan_hold_started()) once past its preparation. Returns trunk_scan_switch_to()'s answer. */
static int
trunk_scan_start_park(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t start, int hold) {
    if (!hold) {
        return trunk_scan_switch_to(opts, state, coord, start, 0);
    }
    const int rc = trunk_scan_park_noting(opts, state, coord, start, 0);
    if (rc != TRUNK_SCAN_PREPARE_FAILED) {
        trunk_scan_hold_started(state, coord, start);
    }
    return rc;
}

/* Count the TETRA DMO targets (coord->has_tetra, issue #890) and mark those the start named
   (trunk_scan_warn_targets(), at @p checked_rate_hz, the rate the widths were checked at) as named for the session
   (dsd_trunk_scan_target_runtime::tetra_warned), so neither the on-air judge nor a rate recheck names them again. */
static void
trunk_scan_note_tetra_targets(const dsd_opts* opts, const dsd_state* state, dsd_trunk_scan_coord* coord,
                              int checked_rate_hz) {
    for (size_t i = 0; i < coord->count; i++) {
        dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        const int tetra = trunk_scan_type_is_tetra(rt->target.type);
        coord->has_tetra |= tetra;
        rt->tetra_warned =
            tetra
            && trunk_scan_tetra_warn_cause(opts, state, rt->target.type, checked_rate_hz) != DSD_ENGINE_TETRA_ROW_OK;
    }
}

int
dsd_engine_trunk_scan_init(dsd_opts* opts, dsd_state* state, char* err, size_t err_sz) {
    if (!opts || !state || !opts->trunk_scan_enabled) {
        return 0;
    }
    if (trunk_scan_init_validate(opts, state, err, err_sz) != 0) {
        return -1;
    }

    dsd_trunk_scan_target_list list;
    DSD_MEMSET(&list, 0, sizeof list);
    trunk_scan_merged_lists merged;
    DSD_MEMSET(&merged, 0, sizeof merged);
    if (trunk_scan_load_lists(opts, &list, &merged, err, err_sz) != 0) {
        dsd_trunk_scan_target_list_reset(&list);
        return -1;
    }
    trunk_scan_warn_ignored_target_gain(opts, state, &list);
    const int analog_checked_rate_hz = trunk_scan_warn_targets(opts, state, &list);

    dsd_trunk_scan_coord* coord = trunk_scan_coord_create(&list, opts, err, err_sz);
    if (!coord) {
        trunk_scan_merged_lists_release(&merged);
        dsd_trunk_scan_target_list_reset(&list);
        return -1;
    }
    trunk_scan_attach_lists(coord, &merged, opts->trunk_scan_list_count);
    trunk_scan_merged_lists_release(&merged);
    coord->analog_checked_rate_hz = analog_checked_rate_hz;
    coord->analog_checked_nfm_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM);
    coord->analog_checked_am_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM);

    if (dsd_scan_mode_begin(opts, state) != 0
        || trunk_scan_build_target_runtime(coord, opts, state, &list, err, err_sz) != 0) {
        trunk_scan_init_release(opts, state, coord, &list);
        return -1;
    }
    trunk_scan_note_tetra_targets(opts, state, coord, analog_checked_rate_hz);
    const int hold = opts->trunk_scan_hold_id[0] != '\0';
    size_t start = 0U;
    if (trunk_scan_pick_start(opts, state, coord, &start, err, err_sz) != 0) {
        trunk_scan_init_release(opts, state, coord, &list);
        return -1;
    }

    if (dsd_engine_scan_own(state, 0, coord, trunk_scan_free) != 0) {
        trunk_scan_init_release(opts, state, coord, &list);
        scan_set_error(err, err_sz, "failed to attach trunk scan coordinator");
        return -1;
    }
    dsd_trunk_scan_target_list_reset(&list);
    trunk_scan_install_runtime_hooks(coord);
    /* The session's list starts empty, under a revision of its own. */
    trunk_scan_publish_avoids(state, coord);
    const int switch_rc = trunk_scan_start_park(opts, state, coord, start, hold);
    if (switch_rc == TRUNK_SCAN_PREPARE_FAILED) {
        trunk_scan_detach(opts, state, coord, 1);
        scan_set_error(err, err_sz, "unable to prepare initial trunk scan key/policy scope");
        return -1;
    }
    if (switch_rc != 0 && coord->count > 1) {
        trunk_scan_advance(opts, state, coord);
    }
    trunk_scan_log_lists(coord);
    return 0;
}

void
dsd_engine_trunk_scan_shutdown(dsd_opts* opts, dsd_state* state) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!coord) {
        return;
    }
    trunk_scan_detach(opts, state, coord, 0);
}

/* The requests in flight for the target a pause leaves (issue #671 F2): the coordinator's park, and a newer recovery
   request either state machine made since (trunk_scan_reconcile_p25_retune_recovery()). Captured before the target's
   release, which forgets the DMR machine's (dmr_sm_abandon_carrier()). */
typedef struct {
    uint64_t park;
    uint64_t p25;
    uint64_t dmr;
} trunk_scan_pause_requests;

static void
trunk_scan_capture_pause_requests(const dsd_trunk_scan_target_runtime* rt, trunk_scan_pause_requests* out) {
    out->park = rt->tune_pending ? rt->tune_request_id : 0U;
    out->p25 = rt->p25_ctx.cc_tune_pending ? rt->p25_ctx.cc_tune_request_id : 0U;
    out->dmr = rt->dmr_ctx.cc_tune_request_id;
}

/* Let go of every request captured, completing none: nothing of the target's waits on them any more, so a failure has
   nothing to roll back and cannot keep the manual session's frames withheld, while one still in flight keeps the frame
   gate closed until the backend answers it, as any tune does (dsd_trunk_tuning_request_disown()). The handles go with
   them: a resume's park replaces them, and nothing reads them while the scan is paused. */
static void
trunk_scan_disown_pause_requests(dsd_trunk_scan_target_runtime* rt, const trunk_scan_pause_requests* requests) {
    const uint64_t ids[] = {requests->park, requests->p25, requests->dmr};
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        if (ids[i] != 0U) {
            dsd_trunk_tuning_request_disown(ids[i]);
        }
    }
    rt->tune_request_id = 0U;
    rt->tune_pending = 0;
    rt->p25_ctx.cc_tune_request_id = 0U;
    rt->p25_ctx.cc_tune_pending = 0;
    rt->dmr_ctx.cc_tune_request_id = 0U;
}

/* A paused target runs no visit: its clocks start again at the resume's park (trunk_scan_switch_to()). */
static void
trunk_scan_clear_target_clocks(dsd_trunk_scan_target_runtime* rt) {
    rt->visit_since_m = -1.0;
    rt->visit_rearm_pending = 0;
    trunk_scan_disarm_dwell(rt, TRUNK_SCAN_DWELL_DISARM_OTHER);
    rt->retry_until_m = 0.0;
    rt->retry_released_park = 0;
    rt->last_allowed_activity_m = 0.0;
}

/* What the coordinator puts back for the session in force once its scopes are left, the paused session's and a
   refused resume's alike: the configured gain (never the scan-start modulation, B7: the scope leave puts the configured
   one back), trunking off (the configured trunking is the coordinator's, for the save and shutdown: a parked trunked
   target's own would route a frequency entry to the P25 control-channel selection), and the target's keys, talkgroup
   policy and key map. */
static void
trunk_scan_leave_target_opts(dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_coord* coord) {
    opts->rtl_gain_value = coord->configured_rtl_gain_value;
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 0;
    dsd_scan_groups_leave(state);
    dsd_scan_maps_leave(state);
    dsd_scan_keys_leave(state);
}

int
dsd_engine_trunk_scan_pause_ex_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_pause_kind kind,
                                      dsd_trunk_scan_leave_report* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->active >= coord->count) {
        return -1;
    }
    if (coord->paused) {
        return 0;
    }
    /* A watchdog tune's notice still pending belongs to the target left, as at a target switch. */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    trunk_scan_pause_requests requests;
    trunk_scan_capture_pause_requests(rt, &requests);
    /* A target's own gain stays on the device until the stream reopens: only the caller can reopen it. */
    int target_gain_db = 0;
    const int restart_gain =
        trunk_scan_target_gain(rt, &target_gain_db) && target_gain_db != coord->configured_rtl_gain_value;
    /* The forced advance's release (#507): a Phase 2 superframe in progress is delivered while its call and audio gates
       exist, the state machines come to rest without tuning, and the calls end and commit under the target still
       published, with its keys and policy. */
    trunk_scan_release_active_carrier(opts, state, rt);
    trunk_scan_disown_pause_requests(rt, &requests);
    /* Idle by construction: a resume cannot restore a call that ended here. */
    trunk_scan_save_target_snapshot(coord, state, rt);
    coord->paused = 1;
    coord->forced_visit_release = 0;
    dsd_engine_scan_quiet_note_change(state);
    /* The operator left the target an entry held, or was still waiting on (issue #644): the hold and its mark go, and
       nothing waits. An ordinary hold stays for the resume. */
    dsd_engine_scan_entry_intent_cancel(state);
    if (coord->entry_hold) {
        coord->hold_active = 0;
        coord->entry_hold = 0;
    }
    trunk_scan_clear_target_clocks(rt);
    state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    state->operator_tuned = 1U;
    /* Published before the scopes are left, so everything the leave reads already sees the scan paused (the running
       predicate). */
    trunk_scan_publish_active_target(state, coord);
    /* The manual session starts from no target's tables (channel map, IDENs and band plan, control channel and its
       candidates, lockout and NXDN ledgers, call context). Before the scope leave: the empty state writes the symbol
       timing a fresh target starts from, and the leave puts the configured timing back over it. */
    trunk_scan_seed_empty_snapshot(&coord->empty_snapshot, opts, state);
    trunk_scan_restore_snapshot(state, &coord->empty_snapshot);
    state->trunk_chan_map_seq = trunk_scan_next_chan_map_seq(coord, state->trunk_chan_map_seq);
    const int monitor_request = dsd_engine_channel_scan_leave(opts, state);
    trunk_scan_leave_target_opts(opts, state, coord);
    if (kind == DSD_TRUNK_SCAN_PAUSE_IN_PLACE) {
        /* No tune follows, so no carrier boundary forgets what the decoders gathered under the target's policy. */
        dsd_engine_scan_forget_carrier(opts, state);
    }
    if (out) {
        out->monitor_request = monitor_request;
        out->restart_gain = restart_gain;
    }
    LOG_INFO("NOTICE: Trunk scan paused at target '%s'\n", TRUNK_SCAN_SHOWN(rt));
    return 0;
}

int
dsd_engine_trunk_scan_pause_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_pause_kind kind) {
    return dsd_engine_trunk_scan_pause_ex_locked(opts, state, kind, NULL);
}

/* A resume that did not park (F1): the scan is paused again at once, internally and as published, so no tick or hook
   acts on the target the attempt began, then what the attempt began goes. A refused retune had installed the target:
   the manual session's state and received identity come back first (they write the timing and modulation the scope
   leave then replaces), then the target's options, keys, policy and maps leave, and the scope leave's front-end request
   comes last. Returns the scope leave's monitor request. */
static int
trunk_scan_resume_rollback(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int prepare_failed) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    coord->paused = 1;
    dsd_engine_scan_quiet_note_change(state);
    trunk_scan_publish_active_target(state, coord);
    trunk_scan_clear_target_clocks(rt);
    int monitor_request = 0;
    if (prepare_failed) {
        /* Nothing was installed: only the scopes the preparation began, around the session as it was, go. */
        dsd_scan_mode_leave(opts, state);
        dsd_scan_groups_leave(state);
    } else {
        trunk_scan_restore_snapshot(state, &coord->scratch_snapshot);
        state->rx_id = coord->rollback_rx_id;
        state->rx_id_trunk_tune_pending = 0U;
        /* No snapshot keeps the RAS evidence the switch reset: none until the carrier proves it again. */
        dmr_ras_reset(state);
        trunk_scan_leave_target_opts(opts, state, coord);
        monitor_request = dsd_engine_channel_scan_leave(opts, state);
    }
    trunk_scan_publish_active_target(state, coord);
    return monitor_request;
}

/* One park a resume tries (a revisit, save_current 0). A resume that fails everywhere rolls back as a walk does
   (trunk_scan_resume_rollback()), so, as a walk's, the attempt is judged by its switch once its retune is accepted,
   never at the restore: a failed one judges nothing, and the carrier the receiver stays on keeps its calls' privacy and
   holds nothing (trunk_scan_judge_park()). */
static int
trunk_scan_resume_attempt(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t next) {
    coord->judge_on_accept = 1;
    const int rc = trunk_scan_park_noting(opts, state, coord, next, 0);
    coord->judge_on_accept = 0;
    return rc;
}

/*
 * A resume's park (issue #671): the target coord->active names, the one the scan paused at or a go-to's (issue #644),
 * as a revisit (trunk_scan_park_noting(), save_current 0). One out of the rotation (issue #697: its list was switched
 * off, or it is the avoided fallback; a go-to's never is) resumes on the targets after it the advance would try
 * instead -- in the rotation, not cooling down, not skipped for its width -- in order, until one parks, as the -Y
 * resume walks its rows past one it cannot reach. With none of those yet it resumes where it paused, and the departure
 * it owes runs once one is eligible. Returns trunk_scan_switch_to()'s answer for the last target tried (@p tried);
 * after a total failure coord->active is the target it started from again. @p installed: the last target an attempt
 * got past the preparation of and installed (coord->count for none), which the rollback then has to take down, and
 * whose own tuner gain the refused retune may have left on the device.
 */
static int
trunk_scan_resume_park(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t* tried,
                       size_t* installed) {
    const size_t original = coord->active;
    const double now_m = trunk_scan_now_m();
    coord->park_tried_hz = 0;
    if (!trunk_scan_active_out_of_rotation(coord)
        || !trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m)) {
        const int rc = trunk_scan_resume_attempt(opts, state, coord, original);
        *installed = rc != TRUNK_SCAN_PREPARE_FAILED ? original : coord->count;
        if (trunk_scan_active_out_of_rotation(coord)) {
            /* Out of the rotation with nowhere to go yet: it owes the departure once somewhere is. */
            trunk_scan_departure_wait(opts, state, coord, now_m);
        }
        return rc;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    int rc = TRUNK_SCAN_PREPARE_FAILED;
    for (size_t k = 1; k < coord->count; k++) {
        const size_t next = (original + k) % coord->count;
        if (!trunk_scan_alternate_is_candidate(opts, state, coord, &coord->targets[next], rate_hz, now_m)) {
            continue;
        }
        *tried = next;
        rc = trunk_scan_resume_attempt(opts, state, coord, next);
        if (rc == 0) {
            return 0;
        }
        if (rc != TRUNK_SCAN_PREPARE_FAILED) {
            *installed = next;
        }
    }
    coord->active = original;
    return rc;
}

/* The frequency a failed resume names: the one its last park asked for, a trunked target's learned control channel
   included; the CSV seed of target @p tried when its preparation failed before any tune. */
static long int
trunk_scan_resume_tried_hz(const dsd_trunk_scan_coord* coord, size_t tried) {
    return coord->park_tried_hz > 0 ? coord->park_tried_hz : (long int)coord->targets[tried].target.frequency_hz;
}

/* Resume the paused scan by parking target @p at (issue #671): the target it paused at (coord->active), or a go-to's
   (issue #644). The manual session's calls end first, while no target is published: they commit under no target's
   name, and the switch restores the target's state over them. Every failure leaves coord->active the target it paused
   at, so a later resume parks that one. Returns dsd_engine_trunk_scan_resume_ex_locked()'s answers. */
static int
trunk_scan_resume_from(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t at,
                       dsd_trunk_scan_leave_report* out) {
    dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 0);
    trunk_scan_save_snapshot(state, &coord->scratch_snapshot);
    coord->rollback_rx_id = state->rx_id;
    trunk_scan_capture_saved_mod_opts(coord, opts);
    const size_t paused_at = coord->active;
    coord->paused = 0;
    dsd_engine_scan_quiet_note_change(state);
    coord->active = at;
    /* A TETRA DMO target whose chain cannot run now resumes on the targets after it, as one out of the rotation does
       (issue #890). */
    coord->active_tetra_skip = (int)trunk_scan_type_tetra_skip(opts, state, coord->targets[at].target.type,
                                                               dsd_engine_scan_dsp_rate_hz(opts, state));
    trunk_scan_arm_departure(coord);
    /* The target re-parked as a revisit: scopes begun again around the session as it is now, its keys, policy, options
       and trunking installed, fresh visit and acquisition clocks. The operator hold stays. */
    size_t tried = at;
    size_t installed = coord->count;
    const int rc = trunk_scan_resume_park(opts, state, coord, &tried, &installed);
    dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rc == 0) {
        state->operator_tuned = 0U;
        LOG_INFO("NOTICE: Trunk scan resumed at target '%s'\n", TRUNK_SCAN_SHOWN(rt));
        return rt->tune_pending ? 1 : 0;
    }
    if (coord->active != paused_at) {
        /* A go-to's target runs no visit while paused either, and the target paused at stays the one to resume. */
        trunk_scan_clear_target_clocks(rt);
        coord->active = paused_at;
    }
    const int prepare_failed = installed >= coord->count;
    const int monitor_request = trunk_scan_resume_rollback(opts, state, coord, prepare_failed);
    if (out) {
        out->monitor_request = monitor_request;
        /* A refused retune may have put the installed target's own gain on the device before the refusal (a receive
           profile refused at the rate it landed on): it stays there until the stream reopens, as at a pause. That
           target is the one the resume walk installed last, not necessarily the one the scan stays paused at. */
        int target_gain_db = 0;
        out->restart_gain = !prepare_failed && trunk_scan_target_gain(&coord->targets[installed], &target_gain_db)
                            && target_gain_db != coord->configured_rtl_gain_value;
    }
    int why = DSD_SCAN_RESUME_FAILED_TUNE;
    if (prepare_failed) {
        why = DSD_SCAN_RESUME_FAILED_SETUP;
    } else if (coord->park_tried_deferred) {
        why = DSD_SCAN_RESUME_FAILED_DEFERRED;
    }
    dsd_engine_scan_toast_resume_failed(state, trunk_scan_resume_tried_hz(coord, tried), why);
    return prepare_failed ? -2 : -3;
}

int
dsd_engine_trunk_scan_resume_ex_locked(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_leave_report* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->active >= coord->count) {
        return -1;
    }
    if (!coord->paused) {
        /* Running: a park still in flight is the resume pending, which a second request leaves as it is. */
        return coord->targets[coord->active].tune_pending ? 1 : 0;
    }
    return trunk_scan_resume_from(opts, state, coord, coord->active, out);
}

int
dsd_engine_trunk_scan_resume_locked(dsd_opts* opts, dsd_state* state) {
    return dsd_engine_trunk_scan_resume_ex_locked(opts, state, NULL);
}

/* Why target @p rt is no pick for a typed frequency (issue #644 D5), or DSD_SCAN_ENTRY_OK: the rotation's own rules
   (trunk_scan_target_in_rotation(), the width skip at @p rate_hz, a TETRA DMO target's chain, issue #890,
   trunk_scan_target_tetra_skip()), but not its cooldown: the pick is explicit. */
static dsd_scan_entry_reason
trunk_scan_entry_reason(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                        const dsd_trunk_scan_target_runtime* rt, int rate_hz) {
    if (rt->avoided) {
        return DSD_SCAN_ENTRY_AVOIDED;
    }
    if ((rt->lists & coord->lists_on) == 0U) {
        return DSD_SCAN_ENTRY_LIST_OFF;
    }
    const dsd_engine_tetra_row tetra = trunk_scan_target_tetra_skip(opts, state, coord, rt, rate_hz);
    if (tetra != DSD_ENGINE_TETRA_ROW_OK) {
        return dsd_engine_scan_tetra_entry_reason(tetra);
    }
    return trunk_scan_target_width_skipped(opts, state, rt, rate_hz) ? DSD_SCAN_ENTRY_WIDTH : DSD_SCAN_ENTRY_OK;
}

/* Publish whether a frequency typed by hand could pick each target (dsd_state::trunk_scan_entry_reasons, issue #644),
   as trunk_scan_entry_reason() decides it, so a frontend names the row the engine takes without deciding it again.
   Decided again only when the DSP rate, the lists, the avoids, a session edit or the TETRA DMO targets' eligibility
   (issue #890) moved, or once a second (for what no counter here follows: a configured width); stamped
   trunk_scan_entry_rev only when a byte or the count changed. The
   target the match would take as on air (dsd_engine_trunk_scan_target_confirmed()) is checked at every call, a few
   loads, and stamped the same way when it changes: a park landing, a pause. */
static void
trunk_scan_publish_entry_on_air(dsd_state* state, const dsd_trunk_scan_coord* coord) {
    const int32_t on_air =
        coord->active < coord->count && dsd_engine_trunk_scan_target_confirmed(state, (int)coord->active)
            ? (int32_t)coord->active
            : -1;
    if (state->trunk_scan_entry_on_air != on_air) {
        state->trunk_scan_entry_on_air = on_air;
        state->trunk_scan_entry_rev = dsd_state_rev_next();
    }
}

/* The TETRA DMO part of the published entry reasons' cache key (issue #890): the targets' eligibility moves with
   settings no counter of the cache follows, and the target on air with what the stream applied for it
   (trunk_scan_target_tetra_skip()), so both answers key it. 0 for a session with no TETRA DMO target. */
static int
trunk_scan_entry_tetra_key(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                           int rate_hz) {
    if (!coord->has_tetra) {
        return 0;
    }
    int key = (int)dsd_engine_scan_tetra_row_check(opts, state, rate_hz, 0);
    const int on_air = state->trunk_scan_entry_on_air;
    if (on_air >= 0 && (size_t)on_air < coord->count) {
        key |= (int)trunk_scan_target_tetra_skip(opts, state, coord, &coord->targets[on_air], rate_hz) << 8;
    }
    return key;
}

/* Whether the published entry reasons still stand: decided, with nothing their cache follows moved since (the DSP rate
   @p rate_hz, the lists, the avoids, a session edit, the TETRA key @p tetra and, with a TETRA DMO target, the target
   on air), and the recheck at @p now_s not due. */
static int
trunk_scan_entry_reasons_fresh(const dsd_state* state, const dsd_trunk_scan_coord* coord, int rate_hz, int tetra,
                               double now_s) {
    return coord->entry_decided && coord->entry_rate_hz == rate_hz && coord->entry_lists_seq == coord->lists_seq
           && coord->entry_avoid_rev == state->trunk_scan_avoid_rev && coord->entry_edit_seq == coord->edit_seq
           && coord->entry_tetra == tetra
           && (!coord->has_tetra || coord->entry_on_air == state->trunk_scan_entry_on_air)
           && now_s < coord->entry_recheck_s;
}

static void
trunk_scan_publish_entry_reasons(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord) {
    trunk_scan_publish_entry_on_air(state, coord);
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    const double now_s = dsd_realtime_mono_s();
    const int tetra = trunk_scan_entry_tetra_key(opts, state, coord, rate_hz);
    if (trunk_scan_entry_reasons_fresh(state, coord, rate_hz, tetra, now_s)) {
        return;
    }
    coord->entry_decided = 1;
    coord->entry_rate_hz = rate_hz;
    coord->entry_tetra = tetra;
    coord->entry_on_air = state->trunk_scan_entry_on_air;
    coord->entry_lists_seq = coord->lists_seq;
    coord->entry_avoid_rev = state->trunk_scan_avoid_rev;
    coord->entry_edit_seq = coord->edit_seq;
    coord->entry_recheck_s = now_s + 1.0;
    int changed = state->trunk_scan_entry_reason_count != coord->count;
    if (changed && dsd_state_trunk_scan_entry_reasons_reserve(state, coord->count) != 0) {
        state->trunk_scan_entry_reason_count = 0;
        state->trunk_scan_entry_rev = dsd_state_rev_next();
        coord->entry_decided = 0;
        return;
    }
    for (size_t i = 0; i < coord->count; i++) {
        const uint8_t reason = (uint8_t)trunk_scan_entry_reason(opts, state, coord, &coord->targets[i], rate_hz);
        if (changed || state->trunk_scan_entry_reasons[i] != reason) {
            state->trunk_scan_entry_reasons[i] = reason;
            changed = 1;
        }
    }
    if (changed) {
        state->trunk_scan_entry_reason_count = coord->count;
        state->trunk_scan_entry_rev = dsd_state_rev_next();
    }
}

void
dsd_engine_trunk_scan_entry_rows(const dsd_opts* opts, const dsd_state* state, uint32_t hz,
                                 dsd_scan_entry_tally* tally) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (!coord) {
        return;
    }
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    /* The targets sit in list order already: list number, then each list's file order (trunk_scan_merge_lists()). */
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target_runtime* rt = &coord->targets[i];
        if (rt->target.frequency_hz != hz) {
            continue;
        }
        const char* label = rt->target.label[0] != '\0' ? rt->target.label : rt->target.id;
        dsd_scan_entry_tally_row(tally, DSD_SCAN_ENTRY_TRUNK, (int)i,
                                 trunk_scan_entry_reason(opts, state, coord, rt, rate_hz),
                                 dsd_engine_trunk_scan_target_confirmed(state, (int)i),
                                 trunk_scan_target_is_trunked(rt->target.type), label);
    }
}

int
dsd_engine_trunk_scan_target_confirmed(const dsd_state* state, int index) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || coord->paused || index < 0 || (size_t)index >= coord->count || coord->active != (size_t)index) {
        return 0;
    }
    /* A park in flight is movement outstanding: the landing it replaces was forgotten when it began, and its own is
       noted only once it completes. */
    return !coord->targets[index].tune_pending && dsd_engine_scan_landing_is_target(state, index, coord->session);
}

/* Whether @p rt's park is in flight and may still land: a request that already failed (a stream stop fails the one it
   queued) is dead, its end only waiting for the next tick, so a go-to never waits on it (issue #644). */
static int
trunk_scan_park_live(const dsd_trunk_scan_target_runtime* rt) {
    if (!rt->tune_pending) {
        return 0;
    }
    const dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(rt->tune_request_id, NULL);
    return result == DSD_TRUNK_TUNE_RESULT_PENDING || result == DSD_TRUNK_TUNE_RESULT_OK;
}

/* What a go-to's park of target @p index came to (issue #644), once its switch or resume ran: on air, the hold now; in
   flight, the entry waits on that park; otherwise what stopped it, the preparation (no park tried) or the retune. */
static dsd_scan_goto_result
trunk_scan_goto_outcome(dsd_state* state, dsd_trunk_scan_coord* coord, size_t index) {
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[index];
    if (!coord->paused && coord->active == index) {
        if (dsd_engine_trunk_scan_target_confirmed(state, (int)index)) {
            trunk_scan_entry_hold_now(state, coord);
            return DSD_SCAN_GOTO_HOLDING;
        }
        if (trunk_scan_park_live(rt)) {
            dsd_engine_scan_entry_intent_set_target(state, (int)index, coord->session, rt->tune_request_id);
            return DSD_SCAN_GOTO_PENDING;
        }
    }
    if (coord->park_tried_hz <= 0) {
        return DSD_SCAN_GOTO_SETUP_FAILED;
    }
    return coord->park_tried_deferred ? DSD_SCAN_GOTO_DEFERRED : DSD_SCAN_GOTO_REFUSED;
}

/* The frequency a go-to of target @p index names (issue #644 D3): the one its park asked for, else the one it would
   ask for on air (its live control channel, for a trunked target), else its CSV seed. */
static long int
trunk_scan_goto_park_hz(const dsd_state* state, const dsd_trunk_scan_coord* coord, size_t index) {
    if (coord->park_tried_hz > 0) {
        return coord->park_tried_hz;
    }
    const dsd_trunk_scan_target* target = &coord->targets[index].target;
    return !coord->paused && coord->active == index ? trunk_scan_retune_freq(state, target)
                                                    : (long int)target->frequency_hz;
}

/* A running scan's go-to of @p target: the hold only when it is on air; otherwise the wait on its park in flight, or
   the operator's move to it, one target long. Either way the go-to replaces an entry hold: the hold and its mark go,
   and only the target's confirmed park sets them again, so a park that fails late leaves the scan unheld. A move that
   got no further than its preparation moved nothing, and puts them back. An ordinary hold carries over, as `L` carries
   it. */
static dsd_scan_goto_result
trunk_scan_goto_running(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t target) {
    if (dsd_engine_trunk_scan_target_confirmed(state, (int)target)) {
        return trunk_scan_goto_outcome(state, coord, target);
    }
    const int entry_held = coord->hold_active && coord->entry_hold;
    if (entry_held) {
        coord->hold_active = 0;
        coord->entry_hold = 0;
        dsd_engine_scan_quiet_note_change(state);
    }
    /* A park of the target in flight that may still land is waited on, named from the one read that found it so: its
       failure can come on the controller's thread at any time, and an outcome read after it would name no park. */
    dsd_scan_goto_result result;
    if (coord->active == target && trunk_scan_park_live(&coord->targets[target])) {
        dsd_engine_scan_entry_intent_set_target(state, (int)target, coord->session,
                                                coord->targets[target].tune_request_id);
        result = DSD_SCAN_GOTO_PENDING;
    } else {
        (void)trunk_scan_operator_move_locked(opts, state, coord, 1, target);
        result = trunk_scan_goto_outcome(state, coord, target);
    }
    if (entry_held && result == DSD_SCAN_GOTO_SETUP_FAILED) {
        coord->hold_active = 1;
        coord->entry_hold = 1;
        dsd_engine_scan_quiet_note_change(state);
    }
    trunk_scan_publish_active_target(state, coord);
    return result;
}

dsd_scan_goto_result
dsd_engine_trunk_scan_goto_locked(dsd_opts* opts, dsd_state* state, int index, dsd_trunk_scan_goto_report* report) {
    dsd_trunk_scan_goto_report scratch;
    dsd_trunk_scan_goto_report* out = report ? report : &scratch;
    DSD_MEMSET(out, 0, sizeof(*out));
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (!opts || !coord || coord->active >= coord->count || index < 0 || (size_t)index >= coord->count) {
        return DSD_SCAN_GOTO_REFUSED;
    }
    const size_t target = (size_t)index;
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[target];
    /* Only a target the rotation takes: one it passes over would be left again at once, or skipped at every visit. */
    if (trunk_scan_entry_reason(opts, state, coord, rt, dsd_engine_scan_dsp_rate_hz(opts, state))
        != DSD_SCAN_ENTRY_OK) {
        return DSD_SCAN_GOTO_REFUSED;
    }
    coord->park_tried_hz = 0;
    coord->park_tried_deferred = 0;
    dsd_scan_goto_result result;
    if (coord->paused) {
        dsd_trunk_scan_leave_report leave;
        DSD_MEMSET(&leave, 0, sizeof leave);
        (void)trunk_scan_resume_from(opts, state, coord, target, &leave);
        out->monitor_request = leave.monitor_request;
        out->restart_gain = leave.restart_gain;
        result = trunk_scan_goto_outcome(state, coord, target);
    } else {
        result = trunk_scan_goto_running(opts, state, coord, target);
        /* The caller holds the tick guard the timing report reads the parked P25 machine under. */
        trunk_scan_publish_timing(opts, state, coord, trunk_scan_now_m());
    }
    out->park_hz = trunk_scan_goto_park_hz(state, coord, target);
    return result;
}

void
dsd_engine_trunk_scan_entry_release_locked(const dsd_opts* opts, dsd_state* state) {
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (!coord || coord->active >= coord->count) {
        return;
    }
    dsd_engine_scan_entry_intent_cancel(state);
    if (!coord->entry_hold || !coord->hold_active) {
        return;
    }
    /* As `Y` off: the hold and its mark go, and the target gets a fresh dwell and visit cap. */
    (void)trunk_scan_control_hold_toggle(state, coord);
    if (opts && !coord->paused) {
        trunk_scan_publish_timing(opts, state, coord, trunk_scan_now_m());
    }
}

int
dsd_engine_trunk_scan_entry_pending(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    const dsd_engine_scan_entry_intent intent = dsd_engine_scan_entry_intent_get(state);
    return rt->tune_pending && intent.request == rt->tune_request_id
           && dsd_engine_scan_entry_intent_is_target(state, (int)coord->active, coord->session);
}

int
dsd_engine_trunk_scan_paused(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    return coord && coord->paused ? 1 : 0;
}

uint32_t
dsd_engine_trunk_scan_quiet_edit_seq(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    return coord ? coord->edit_seq : 0U;
}

int
dsd_engine_trunk_scan_quiet_activity_since(const dsd_state* state, double since_m) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || coord->active >= coord->count) {
        return 0;
    }
    const double activity_m = coord->targets[coord->active].last_allowed_activity_m;
    return activity_m > 0.0 && activity_m >= since_m;
}

#ifdef DSD_TRUNK_SCAN_TEST_CLOCK
size_t
dsd_engine_trunk_scan_active_index(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    return coord ? coord->active : (size_t)-1;
}

int
trunk_scan_test_list_layout(const dsd_state* state, int l, trunk_scan_test_layout* out) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (coord == NULL || l < 0 || l >= coord->list_count) {
        return -1;
    }
    const dsd_trunk_scan_list_entry* entry = &coord->lists[l];
    out->first = entry->first;
    out->count = entry->count;
    out->members = entry->members;
    out->member_count = entry->member_count;
    return 0;
}

int
trunk_scan_test_target_lists(const dsd_state* state, size_t index, unsigned int* owner) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (coord == NULL || index >= coord->count) {
        return -1;
    }
    *owner = coord->targets[index].list;
    return coord->targets[index].lists;
}
#endif

size_t
dsd_engine_trunk_scan_target_count(const dsd_state* state) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    return coord ? coord->count : 0;
}

/* Whether an analog target of demodulator @p kind sets no width of its own, and so runs the configured width of that
 * kind while it is parked. */
static int
trunk_scan_targets_run_configured_width(const dsd_trunk_scan_coord* coord, int kind) {
    for (size_t i = 0; i < coord->count; i++) {
        const dsd_trunk_scan_target* target = &coord->targets[i].target;
        dsd_scan_option_values scratch;
        if (dsd_scan_mode_analog_kind(trunk_scan_target_mode(target->type)) == kind
            && !(trunk_scan_target_values(&coord->targets[i], &scratch)->present & DSD_SCAN_OPT_BANDWIDTH)) {
            return 1;
        }
    }
    return 0;
}

/* The same for the -Y channel map's rows, leaving out a placeholder row (frequency 0), which is never tuned. */
static int
channel_rows_run_configured_width(const dsd_state* state, int kind) {
    for (int row = 0; row < state->lcn_freq_count; row++) {
        if (*dsd_state_trunk_lcn_slot_const(state, row) == 0
            || dsd_scan_mode_analog_kind(dsd_channel_mode_get(state, (size_t)row)) != kind) {
            continue;
        }
        dsd_scan_option_values scratch;
        const dsd_scan_option_values* values = dsd_engine_channel_scan_row_values(state, row, &scratch);
        if (!values || !(values->present & DSD_SCAN_OPT_BANDWIDTH)) {
            return 1;
        }
    }
    return 0;
}

static int
scan_runs_configured_width(const dsd_opts* opts, const dsd_state* state, int kind) {
    if (!opts || !state) {
        return 0;
    }
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (coord) {
        return trunk_scan_targets_run_configured_width(coord, kind);
    }
    return opts->scanner_mode == 1 && opts->trunk_scan_enabled != 1 && channel_rows_run_configured_width(state, kind);
}

int
dsd_engine_scan_runs_configured_nfm_width(const dsd_opts* opts, const dsd_state* state) {
    return scan_runs_configured_width(opts, state, DSD_ANALOG_DEMOD_FM);
}

int
dsd_engine_scan_runs_configured_am_width(const dsd_opts* opts, const dsd_state* state) {
    return scan_runs_configured_width(opts, state, DSD_ANALOG_DEMOD_AM);
}

/* Whether a target runs the FM monitor, where received-tone detection, and so the tone policy, runs (issue #527). */
static int
trunk_scan_targets_hear_tones(const dsd_trunk_scan_coord* coord) {
    for (size_t i = 0; i < coord->count; i++) {
        if (trunk_scan_target_mode(coord->targets[i].target.type) == DSD_SCAN_MODE_NFM) {
            return 1;
        }
    }
    return 0;
}

int
dsd_engine_scan_hears_tones(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    /* A paused scan's targets are not on air: the configured session is (issue #671). */
    if (coord && !coord->paused) {
        return trunk_scan_targets_hear_tones(coord);
    }
    if (!coord && opts->trunk_scan_enabled == 1) {
        return 1;
    }
    return dsd_channel_modes_conventional_hear_tones(opts, state);
}

int
dsd_engine_trunk_scan_append_p25_idens(const dsd_state* state, struct p25_bandplan_row* rows, int count, int cap,
                                       int* skipped) {
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || !rows) {
        return count;
    }
    for (size_t i = 0; i < coord->count; i++) {
        if (i == coord->active && !coord->paused) {
            continue; /* live in state: the caller collects those; a paused target's are in its snapshot */
        }
        const dsd_trunk_scan_snapshot* snapshot = &coord->targets[i].snapshot;
        count = dsd_p25_bandplan_append_tables(rows, count, cap, snapshot->site.p25_iden_fdma,
                                               snapshot->site.p25_iden_tdma, skipped);
    }
    return count;
}

int
dsd_engine_trunk_scan_active_class_landing(const dsd_state* state, dsd_trunk_scan_landing* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    dsd_trunk_scan_landing landing;
    if (!dsd_trunk_scan_type_landing(coord->targets[coord->active].target.type, &landing)) {
        return 0;
    }
    if (out) {
        *out = landing;
    }
    return 1;
}

int
dsd_engine_trunk_scan_active_landing(const dsd_state* state, dsd_trunk_scan_landing* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    const dsd_trunk_scan_coord* coord = state ? trunk_scan_get_const(state) : NULL;
    if (!coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    const dsd_trunk_scan_landing* landing = &coord->targets[coord->active].landing;
    if (landing->symbol_rate_hz <= 0) {
        return 0;
    }
    if (out) {
        *out = *landing;
    }
    return 1;
}

int
dsd_engine_trunk_scan_active_is_p25_class(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (!coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    return trunk_scan_type_is_p25_class(coord->targets[coord->active].target.type);
}

int
dsd_engine_trunk_scan_active_p25_cqpsk_request(const dsd_state* state, int* out_enable) {
    if (!state || !out_enable) {
        return 0;
    }
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (!coord || coord->paused || coord->active >= coord->count) {
        return 0;
    }
    const dsd_trunk_scan_target* target = &coord->targets[coord->active].target;
    if (!trunk_scan_type_is_p25_class(target->type)) {
        return 0;
    }
    if (target->modulation == DSD_TRUNK_SCAN_MODULATION_C4FM) {
        *out_enable = 0;
        return 1;
    }
    if (target->modulation == DSD_TRUNK_SCAN_MODULATION_CQPSK) {
        *out_enable = 1;
        return 1;
    }
    if (target->modulation == DSD_TRUNK_SCAN_MODULATION_AUTO) {
        /* The rate of the control-channel tune being made: the parked target's own machine's pick while it probes in
           place (dsd_engine_cc_tune_is_tdma()), else the stored type. */
        *out_enable = (dsd_engine_cc_tune_is_tdma(state) || state->p25_p1_validated_rf_mod == 1) ? 1 : 0;
        return 1;
    }
    return 0;
}

int
dsd_engine_trunk_scan_saved_tuner_autogain(const dsd_state* state, int* out_on) {
    const dsd_trunk_scan_coord* coord = trunk_scan_get_const(state);
    if (out_on) {
        *out_on = 0;
    }
    if (!coord || !coord->configured_tuner_autogain_is_set) {
        return 0;
    }
    if (out_on) {
        *out_on = coord->configured_tuner_autogain_on ? 1 : 0;
    }
    return 1;
}

int
dsd_engine_trunk_scan_set_configured_gain(dsd_opts* opts, dsd_state* state, int gain) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !coord) {
        return -1;
    }
    coord->configured_rtl_gain_value = gain;
    const int in_force = trunk_scan_active_target_sets_gain(coord) ? 0 : 1;
    if (in_force) {
        opts->rtl_gain_value = gain;
    }
    trunk_scan_publish_active_target(state, coord);
    return in_force;
}

int
dsd_engine_trunk_scan_set_configured_autogain(const dsd_opts* opts, dsd_state* state, int on) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !coord) {
        return -1;
    }
    coord->configured_tuner_autogain_on = on ? 1 : 0;
    coord->configured_tuner_autogain_is_set = 1;
    trunk_scan_publish_active_target(state, coord);
    /* A retune forces the supervisor off under a manual gain (the scan's gain profile), so the setting is in force only
       while the gain in force is AGC. */
    return opts->rtl_gain_value > 0 ? 0 : 1;
}

int
dsd_engine_trunk_scan_set_configured_trunk_enable(dsd_state* state, int enabled) {
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!coord) {
        return -1;
    }
    coord->saved_trunk_enable = enabled ? 1 : 0;
    state->trunk_scan_configured_trunk_enable = (uint8_t)coord->saved_trunk_enable;
    return 0;
}

/* The target @p target_id of the scan session @p session names, or -1 when this coordinator is another session or has
   no such target. */
static int
trunk_scan_edit_find(const dsd_trunk_scan_coord* coord, uint32_t session, const char* target_id) {
    if (session == 0U || session != coord->session || !target_id) {
        return -1;
    }
    for (size_t i = 0; i < coord->count; i++) {
        if (strcmp(coord->targets[i].target.id, target_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* The target at @p index as a person knows it: its list position and label column, what the avoid list shows. */
static void
trunk_scan_target_name_fill(const dsd_trunk_scan_coord* coord, size_t index, dsd_trunk_scan_target_name* name) {
    if (!name) {
        return;
    }
    name->ordinal = (uint32_t)(index + 1U);
    DSD_SNPRINTF(name->label, sizeof name->label, "%s", coord->targets[index].target.label);
}

int
dsd_engine_trunk_scan_unavoid_target(const dsd_opts* opts, dsd_state* state, uint32_t session, const char* target_id,
                                     dsd_trunk_scan_target_name* name) {
    if (name) {
        DSD_MEMSET(name, 0, sizeof(*name));
    }
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || coord->count == 0 || coord->active >= coord->count) {
        return DSD_TRUNK_SCAN_CONTROL_UNAVAILABLE;
    }
    const int index = trunk_scan_edit_find(coord, session, target_id);
    if (index < 0) {
        return DSD_TRUNK_SCAN_CONTROL_STALE;
    }
    trunk_scan_target_name_fill(coord, (size_t)index, name);
    if (!coord->targets[index].avoided) {
        return DSD_TRUNK_SCAN_CONTROL_NOT_AVOIDED;
    }
    /* A flag edit, as clear's: no retune, and the hold, cooldowns and dwell stay. Putting back the parked fallback
       gives the visit no new alternate (the active target is none), so only its published avoided mark changes. */
    const double now_m = trunk_scan_now_m();
    const int had_alternate = trunk_scan_visit_alternate_is_eligible(opts, state, coord, now_m);
    coord->targets[index].avoided = 0;
    trunk_scan_restart_visit_for_new_alternate(opts, state, coord, had_alternate, now_m);
    /* A departure the target on air owes (issue #697) may now have somewhere to go, as after clear. */
    trunk_scan_arm_departure(coord);
    trunk_scan_publish_avoids(state, coord);
    trunk_scan_publish_active_target(state, coord);
    trunk_scan_control_publish_timing(opts, state, coord);
    return DSD_TRUNK_SCAN_CONTROL_OK;
}

/* Install @p next as target @p index's session edit: from its next visit when it is not parked, at once when it is.
   On air the scope takes its options again (the squelch reaches the demod), and the caller learns whether the width or
   the gain in force changed, which only it can hand to the front end. Caller holds the P25 SM tick guard. */
static int
trunk_scan_install_edit(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, size_t index,
                        const dsd_scan_row_edit* next, dsd_scan_row_edit_result* out) {
    dsd_trunk_scan_target_runtime* rt = &coord->targets[index];
    out->previous = rt->edit;
    coord->edit_seq++;
    /* A paused scan has no target on air: the edit, or its rollback, waits for the target's next visit. */
    if (index != coord->active || coord->paused) {
        rt->edit = *next;
        dsd_scan_option_values stored;
        out->options = *trunk_scan_target_values(rt, &stored);
        return DSD_SCAN_ROW_EDIT_STORED;
    }
    int gain_before = 0;
    const int gain_set_before = trunk_scan_target_gain(rt, &gain_before);
    const int width_before = dsd_opts_analog_width_hz(opts);
    dsd_scan_option_values before_scratch;
    const dsd_scan_option_values before = *trunk_scan_target_values(rt, &before_scratch);
    rt->edit = *next;
    dsd_scan_option_values scratch;
    const dsd_scan_option_values* after = trunk_scan_target_values(rt, &scratch);
    out->options = *after;
    const int receive_changed = dsd_scan_option_receive_differs(&before, after);
    const int filters_were_enabled = dsd_receive_filters_enabled(opts);
    (void)dsd_scan_mode_options(opts, state, after);
    if (receive_changed) {
        dsd_frame_sync_hook_receive_policy_boundary(opts, state, filters_were_enabled);
    }
    /* The receiver's request changed: the width the decoder runs, or, for a rigctl peer, whether the target sets one of
       its own. Only a rollback reaches here with a retune still in flight (an edit of the width is BUSY then), which
       lands with the width now in dsd_opts (trunk_scan_reapply_analog_width()). */
    out->publish_width =
        trunk_scan_type_is_analog(rt->target.type) && !rt->tune_pending
        && (dsd_opts_analog_width_hz(opts) != width_before || dsd_scan_row_edit_width_request_differs(&before, after));
    int gain_after = 0;
    const int gain_set_after = trunk_scan_target_gain(rt, &gain_after);
    if (gain_set_after != gain_set_before || gain_after != gain_before) {
        opts->rtl_gain_value = gain_set_after ? gain_after : coord->configured_rtl_gain_value;
        out->restart_gain = 1;
    }
    trunk_scan_publish_active_target(state, coord);
    return DSD_SCAN_ROW_EDIT_APPLIED;
}

/* Whether the width @p next leaves target @p rt running is one the front end refuses at the published DSP rate: a width
   the target would then be skipped for at every visit. Nothing is checked before the rate is known. */
static int
trunk_scan_edit_width_refused(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                              const dsd_scan_row_edit* next, char* err, size_t err_size) {
    const int rate_hz = dsd_engine_scan_dsp_rate_hz(opts, state);
    if (rate_hz <= 0 || !trunk_scan_type_is_analog(rt->target.type)) {
        return 0;
    }
    const unsigned int mode = trunk_scan_target_mode(rt->target.type);
    const dsd_scan_option_values* base = rt->profile ? &rt->profile->values : &rt->target.row_options;
    dsd_scan_option_values after;
    dsd_scan_row_edit_apply(base, next, mode, &after);
    char brief[DSD_ANALOG_ERROR_TEXT_MAX] = {0};
    if (!dsd_engine_scan_analog_width_skipped(opts, state, &after, dsd_scan_mode_analog_kind((dsd_scan_mode)mode),
                                              rate_hz, brief, sizeof brief)) {
        return 0;
    }
    DSD_SNPRINTF(err, err_size, "%s", brief[0] ? brief : "the DSP rate cannot filter that width");
    return 1;
}

/* Whether target @p rt takes @p action on @p field (with @p value for SET), building the edit it would run in @p next:
   0, or the dsd_scan_row_edit_status that refuses it, with why in @p result. */
static int
trunk_scan_edit_check(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_target_runtime* rt,
                      uint32_t field, int action, const dsd_scan_row_edit_value* value, dsd_scan_row_edit* next,
                      dsd_scan_row_edit_result* result) {
    const unsigned int mode = trunk_scan_target_mode(rt->target.type);
    if (!(dsd_scan_row_edit_fields(mode, trunk_scan_gain_editable(opts)) & field)) {
        DSD_SNPRINTF(result->err, sizeof result->err, "%s", "this channel cannot take that setting");
        return DSD_SCAN_ROW_EDIT_REFUSED;
    }
    if (action == DSD_SCAN_ROW_EDIT_SET
        && !dsd_scan_row_edit_value_valid(mode, field, value, result->err, sizeof result->err)) {
        return DSD_SCAN_ROW_EDIT_REFUSED;
    }
    *next = rt->edit;
    if (dsd_scan_row_edit_change(next, field, (dsd_scan_row_edit_action)action, value) != 0) {
        DSD_SNPRINTF(result->err, sizeof result->err, "%s", "invalid edit");
        return DSD_SCAN_ROW_EDIT_REFUSED;
    }
    /* A width the DSP rate cannot filter would only skip the target at every visit; the list's own width (RESET) is
       the list's to answer for, and was named when the scan started. */
    if (field == DSD_SCAN_ROW_FIELD_WIDTH && action != DSD_SCAN_ROW_EDIT_RESET
        && trunk_scan_edit_width_refused(opts, state, rt, next, result->err, sizeof result->err)) {
        return DSD_SCAN_ROW_EDIT_REFUSED;
    }
    return 0;
}

int
dsd_engine_trunk_scan_edit_target(dsd_opts* opts, dsd_state* state, uint32_t session, const char* target_id,
                                  uint32_t field, int action, const dsd_scan_row_edit_value* value,
                                  dsd_scan_row_edit_result* out) {
    dsd_scan_row_edit_result local;
    dsd_scan_row_edit_result* result = out ? out : &local;
    DSD_MEMSET(result, 0, sizeof(*result));
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord) {
        return DSD_SCAN_ROW_EDIT_UNAVAILABLE;
    }
    const int index = trunk_scan_edit_find(coord, session, target_id);
    if (index < 0) {
        return DSD_SCAN_ROW_EDIT_STALE;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[index];
    dsd_scan_row_edit next;
    const int refused = trunk_scan_edit_check(opts, state, rt, field, action, value, &next, result);
    if (refused != 0) {
        return refused;
    }
    /* The parked target's retune is still in flight: it lands the width it queued, and only the request this call's
       caller makes can be put back if the front end refuses it, so a width or a gain waits for the landing. */
    if ((size_t)index == coord->active && !coord->paused && rt->tune_pending
        && (field & (DSD_SCAN_ROW_FIELD_WIDTH | DSD_SCAN_ROW_FIELD_GAIN))) {
        return DSD_SCAN_ROW_EDIT_BUSY;
    }
    if (!p25_sm_tick_guard_try_enter()) {
        return DSD_SCAN_ROW_EDIT_BUSY;
    }
    const int rc = trunk_scan_install_edit(opts, state, coord, (size_t)index, &next, result);
    p25_sm_tick_guard_leave();
    return rc;
}

/* The restore both entry points share: the @p fields of the target's edit go back to @p edit's. Caller holds the P25
   SM tick guard. */
static int
trunk_scan_restore_edit_locked(dsd_opts* opts, dsd_state* state, uint32_t session, const char* target_id,
                               uint32_t fields, const dsd_scan_row_edit* edit, dsd_scan_row_edit_result* out) {
    dsd_scan_row_edit_result local;
    dsd_scan_row_edit_result* result = out ? out : &local;
    /* @p edit may be @p out's previous edit: take it before the result is cleared. */
    dsd_scan_row_edit from = {0};
    if (edit) {
        from = *edit;
    }
    DSD_MEMSET(result, 0, sizeof(*result));
    dsd_trunk_scan_coord* coord = trunk_scan_get(state);
    if (!opts || !state || !coord || !edit) {
        return DSD_SCAN_ROW_EDIT_UNAVAILABLE;
    }
    const int index = trunk_scan_edit_find(coord, session, target_id);
    if (index < 0) {
        return DSD_SCAN_ROW_EDIT_STALE;
    }
    dsd_scan_row_edit next = coord->targets[index].edit;
    dsd_scan_row_edit_take_fields(&next, &from, fields);
    return trunk_scan_install_edit(opts, state, coord, (size_t)index, &next, result);
}

int
dsd_engine_trunk_scan_restore_target_edit_locked(dsd_opts* opts, dsd_state* state, uint32_t session,
                                                 const char* target_id, uint32_t fields, const dsd_scan_row_edit* edit,
                                                 dsd_scan_row_edit_result* out) {
    return trunk_scan_restore_edit_locked(opts, state, session, target_id, fields, edit, out);
}

int
dsd_engine_trunk_scan_restore_target_edit(dsd_opts* opts, dsd_state* state, uint32_t session, const char* target_id,
                                          uint32_t fields, const dsd_scan_row_edit* edit,
                                          dsd_scan_row_edit_result* out) {
    /* A rollback the caller owes the receiver: wait for the guard rather than leave the edit it could not apply. */
    p25_sm_tick_guard_enter();
    const int rc = trunk_scan_restore_edit_locked(opts, state, session, target_id, fields, edit, out);
    p25_sm_tick_guard_leave();
    return rc;
}

void
dsd_engine_trunk_scan_stream_stopping(const dsd_opts* opts, const dsd_state* state) {
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (!coord) {
        return;
    }
    coord->stop_request = 0U;
    coord->stop_landed = 0;
    if (!opts || coord->paused || coord->active >= coord->count) {
        return;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (!rt->tune_pending && trunk_scan_type_is_conventional(rt->target.type) && rt->target.frequency_hz != 0U
        && dsd_engine_scan_landing_is_target(state, (int)coord->active, coord->session)) {
        coord->stop_landed = 1;
        coord->stop_target = coord->active;
        coord->stop_hz = rt->target.frequency_hz;
        coord->stop_source_key = state->carrier_source_key;
        return;
    }
    if (!trunk_scan_park_live(rt) || rt->tune_hz == 0U) {
        return;
    }
    coord->stop_request = rt->tune_request_id;
    coord->stop_target = coord->active;
    coord->stop_hz = rt->tune_hz;
    coord->stop_source_key = state->carrier_source_key;
}

/* Whether the stream a restart reopened (@p opened) is where the stop found the target on air: the scan running, the
   target the stop noted still the active one, and the new stream on the same radio source and frequency. */
static int
trunk_scan_reopened_where_stopped(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                                  int opened) {
    return opened && !coord->paused && coord->active == coord->stop_target && coord->active < coord->count
           && dsd_engine_stream_reopened_on(opts, state, coord->stop_source_key, coord->stop_hz);
}

/* The target landed before the stop, with no park in flight, and the stream reopened where it was (issue #890): it
   lands again, under a new visit, so what was read before the restart stays the old visit's and traffic after it holds
   the target. The visit's clocks and the hold it earned go on. */
static void
trunk_scan_reland_after_reopen(const dsd_opts* opts, dsd_state* state, dsd_trunk_scan_coord* coord, int opened) {
    if (trunk_scan_reopened_where_stopped(opts, state, coord, opened) && !coord->targets[coord->active].tune_pending) {
        trunk_scan_note_landing(state, coord, &coord->targets[coord->active], 0U);
    }
}

/* The park in flight at the stop, @p request: when the new stream opened on the frequency it asked for, the receiver is
   there, so the park landed. */
static void
trunk_scan_land_park_at_reopen(const dsd_opts* opts, const dsd_state* state, const dsd_trunk_scan_coord* coord,
                               uint64_t request, int opened) {
    if (request == 0U || !trunk_scan_reopened_where_stopped(opts, state, coord, opened)) {
        return;
    }
    const dsd_trunk_scan_target_runtime* rt = &coord->targets[coord->active];
    if (rt->tune_pending && rt->tune_request_id == request) {
        dsd_trunk_tuning_request_land_at_reopen(request);
    }
}

void
dsd_engine_trunk_scan_stream_reopened(const dsd_opts* opts, dsd_state* state, int opened) {
    dsd_trunk_scan_coord* coord = state ? trunk_scan_get(state) : NULL;
    if (!coord) {
        return;
    }
    const int landed = coord->stop_landed;
    const uint64_t request = coord->stop_request;
    coord->stop_landed = 0;
    coord->stop_request = 0U;
    if (landed) {
        trunk_scan_reland_after_reopen(opts, state, coord, opened);
    } else {
        trunk_scan_land_park_at_reopen(opts, state, coord, request, opened);
    }
}
