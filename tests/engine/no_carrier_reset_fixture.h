// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the ENGINE_NO_CARRIER_RESET files share. The cases are split over several files because GCC's
 * -fanalyzer needed over 8 GB to analyze them as one. */

#ifndef NO_CARRIER_RESET_FIXTURE_H
#define NO_CARRIER_RESET_FIXTURE_H

#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO

/* A retune profile as the fake stream queues it (the g_pending_* fields). */
typedef struct fake_retune_profile {
    int active;
    uint32_t target_freq_hz;
    int cqpsk;
    int symbol_rate_hz;
    int symbol_levels;
    int channel_profile;
    int ted_sps;
    int analog_family;
    int analog_kind;
    int analog_width_hz;
    int family_requests;
    int cqpsk_explicit;
} fake_retune_profile;

/* A tune the controller still owns (issue #583). */
typedef struct fake_retune {
    int active;
    uint32_t freq;
    uint64_t request_id;
    uint64_t coalesced_request_id; /* the queued tune this one replaced, which completes with it */
    fake_retune_profile profile;
} fake_retune;

/* The receive family attached to each tune's retune profile, recorded before the fake applies it (-1: none), with the
 * profile's CQPSK request (-2: no profile) and whether the family attached says it is the target's own (-1: none). */
#define FAKE_TUNE_LOG_MAX 16
#endif

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __real_dsd_engine_manual_tune_supersede(dsd_state* state);
void __wrap_dsd_engine_manual_tune_supersede(dsd_state* state);
void __real_dmr_enc_class_hold(dsd_state* state);
void __wrap_dmr_enc_class_hold(dsd_state* state);
void __real_dmr_forget_call_privacy(dsd_state* state);
void __wrap_dmr_forget_call_privacy(dsd_state* state);
void __real_dmr_forget_call_decryption(dsd_state* state);
void __wrap_dmr_forget_call_decryption(dsd_state* state);

#ifdef USE_RADIO

uint32_t __wrap_rtl_stream_receive_request_seq(void);
int __wrap_rtl_stream_receive_request_outcome(uint32_t seq);
uint32_t __real_rtl_stream_session_generation(void);
uint32_t __wrap_rtl_stream_session_generation(void);
#endif

/* The live loop's hunt and frame decoder, scripted for its synced-frames pass (issue #671): while a script runs, the
 * hunt finds sync g_frame_syncs_left more times, and each decoded frame records the row it was decoded under (the
 * cursor, the channel label, a key the row's set installs). The controller lands the outstanding tune while frame
 * g_frame_land_at is decoded. With no script both reach the real ones. */
#define FAKE_FRAMES_MAX     16
/* The fixed TEST decode clock of a case whose decode-clock deadlines (a hangtime, a PARTIAL verdict's hold, a dwell)
   must not run out while the host pauses between its steps; ahead of any stamp a system read leaves. */
#define FROZEN_DECODE_T0_NS 1800000000000000000ULL
int __real_getFrameSync(dsd_opts* opts, dsd_state* state);
int __wrap_getFrameSync(dsd_opts* opts, dsd_state* state);
void __real_processFrame(dsd_opts* opts, dsd_state* state);
void __wrap_processFrame(dsd_opts* opts, dsd_state* state);
int __real_getDibitAndSoftSymbol(dsd_opts* opts, dsd_state* state, float* out_soft_symbol);
int __wrap_getDibitAndSoftSymbol(dsd_opts* opts, dsd_state* state, float* out_soft_symbol);
int __real_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal);
int __wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal);
void __real_skipDibit(dsd_opts* opts, dsd_state* state, int count);
void __wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count);

/* Issue #890: a scripted frame may be a real TETRA synchronisation burst, decoded by the real dispatch and decoder
 * (__real_processFrame()): YT_* says which. Its block before the training sequence goes where the frame sync captures
 * it, and the symbols the decoder reads after the training sequence come from g_yt_tail through the three symbol
 * readers, which reach the real ones otherwise. */
enum {
    YT_NONE = 0,
    YT_TMO,      /* a trunked SB: BSCH and SYSINFO that pass their CRCs (MCC 460, MNC 4242, colour code 17) */
    YT_FAILED,   /* a synchronisation burst whose BSCH fails */
    YT_SOFT_DSB, /* a DSB that only the soft decision decodes: SCH/S, its SCH/H going by unread */
    YT_RESERVED, /* a DSB whose SCH/S and SCH/H pass, carrying DM-RESERVED */
};

enum { YT_TAIL_DIBITS = 123, YT_BLOCK1_DIBITS = 60 };

uint32_t __wrap_RigctlConfirmedFreq(dsd_socket_t sockfd);

int __real_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t freq_hz,
                                      uint64_t* out_pending_id, dsd_input_cut* rigctl_mark);
int __wrap_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t freq_hz,
                                      uint64_t* out_pending_id, dsd_input_cut* rigctl_mark);

bool __real_SetModulationKind(dsd_socket_t sockfd, int kind, int bandwidth);

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
#endif

#if defined(DSD_NEO_TEST_RTL_WRAP)

// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
int __real_p25_sm_tick_guard_try_enter(void);
int __wrap_p25_sm_tick_guard_try_enter(void);
void __real_p25_sm_tick_guard_enter(void);
void __wrap_p25_sm_tick_guard_enter(void);
uint64_t __real_dsd_realtime_mono_ms(void);
uint64_t __wrap_dsd_realtime_mono_ms(void);
void __real_dsd_sleep_ms(unsigned int ms);
void __wrap_dsd_sleep_ms(unsigned int ms);

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
#endif

/* Fixture state, helpers and cases one file defines and another uses. */
int expect_true(const char* tag, int cond);
#ifdef USE_RADIO
int fake_rtl_fsk_output_kind(void);
#endif
extern int g_p25p2_blocks;
void stage_p25p2_frame(dsd_opts* opts, dsd_state* state);
#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
extern int g_check_p25_tick_guard;
int p25_tick_guard_is_held(void);
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
extern int g_p25_tick_guard_held_during_tune;
extern int g_rtl_tune_calls;
extern uint32_t g_rtl_tune_freq;
extern int g_rtl_tune_result;
extern uint32_t g_rtl_fail_once_hz;
extern uint32_t g_rtl_last_applied_hz;
extern int g_rtl_output_rate;
extern int g_rtl_cqpsk_enable;
extern int g_rtl_symbol_rate_hz;
extern int g_rtl_symbol_levels;
extern int g_rtl_channel_profile;
extern int g_rtl_ted_sps;
extern int g_rtl_fsk_reacquire_requests;
extern int g_pending_active;
extern int g_refuse_analog_profile;
extern int g_analog_attach_calls;
extern int g_rtl_analog_family;
extern int g_rtl_analog_width_hz;
extern int g_request_demod_calls;
/* The profile the last live demodulator request asked for (rtl_stream_request_demod_profile()). */
extern int g_request_demod_cqpsk;
extern int g_request_demod_symbol_rate_hz;
extern int g_request_demod_channel_profile;
extern int g_rtl_request_rate_hz;
extern int g_analog_attach_max_width_hz;
extern int g_analog_attach_am_calls;
extern uint32_t g_rtl_watch_freq;
extern int g_rtl_watch_tunes;
extern int g_rtl_family_rates;
extern int g_rtl_digital_landing_rate;
extern int g_rtl_complex_rate_hz;
extern int g_rtl_analog_request_queued;
extern int g_stream_rate_explicit;
extern int g_hook_rate_explicit;
extern int g_hook_rate_cqpsk;
extern int g_fail_in_flight_at_tune_snapshot;
extern int g_timing_after_pending;
extern int g_tuning_rises_after_timing;
extern int g_rtl_timeout_outstanding;
extern fake_retune g_retune_in_flight;
extern fake_retune g_retune_queued;
extern int g_tune_log_family[FAKE_TUNE_LOG_MAX];
extern int g_tune_log_cqpsk[FAKE_TUNE_LOG_MAX];
extern int g_tune_log_explicit[FAKE_TUNE_LOG_MAX];
void reset_rtl_profile_fakes(void);
#endif
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
extern int g_rigctl_setfreq_ok;
/* How many of the next rigctl frequency requests the peer refuses, whatever g_rigctl_setfreq_ok says. */
extern int g_rigctl_setfreq_refusals;
extern int g_rigctl_setfreq_calls;
extern int g_rigctl_io_fake;
extern uint32_t g_rigctl_io_freq;
extern long int g_rigctl_setfreq_freq;
extern uint32_t g_rigctl_confirmed_hz;
extern void (*g_setfreq_observer)(long int freq);
extern void (*g_sleep_observer)(void);
extern int (*g_process_frame_observer)(const dsd_opts* opts, const dsd_state* state);
extern int g_rigctl_setmod_calls;
extern int g_rigctl_setmod_bw;
extern int g_rigctl_rowmod_calls;
extern int g_rigctl_rowmod_kind;
extern int g_rigctl_rowmod_bw;
extern int g_rigctl_rowmod_refuse;
extern int g_rigctl_session_marks;
extern int g_rigctl_kindmod_calls;
extern int g_rigctl_kindmod_kind;
extern int g_rigctl_kindmod_bw;
extern int g_rigctl_kindmod_refuse;
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
extern int g_manual_tune_supersedes;
#endif
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
extern int g_dmr_holds;
extern int g_dmr_forgets;
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
unsigned int fake_output_rate_for_family(int family);
extern uint32_t g_rtl_rx_request_seq;
extern int g_rtl_rx_request_outcome;
int fake_retune_lands_analog(const fake_retune* r);
int fake_family_landing_after_pending(void);
extern int g_rtl_listening_rc;
extern uint64_t g_rtl_listening_since_ns;
extern int g_rtl_force_fsk_chain;
extern int g_rtl_force_ted_sps;
void apply_pending_profile(uint32_t target_freq_hz);
void land_outstanding_tune(fake_retune* r, dsd_trunk_tune_result result);
void land_outstanding_tunes(dsd_trunk_tune_result result);
int tune_log_index_for(uint32_t freq);
int tune_family_for(uint32_t freq);
int tune_cqpsk_for(uint32_t freq);
int tune_explicit_for(uint32_t freq);
extern int g_rtl_timeout_failed_first;
extern uint32_t g_session_generation_bump;
extern int g_fail_in_flight_at_read;
void fake_live_width_request(int width_hz);
void fake_demod_boundary(void);
#endif
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
extern int g_frame_sync_type;
extern dsd_trunk_tune_result g_frame_land_result;
extern void (*g_frame_land_action)(dsd_opts* opts, dsd_state* state);
extern int g_frame_count;
extern int g_frame_candidate;
extern int g_frame_candidate_passes[FAKE_FRAMES_MAX];
extern int g_frame_candidate_frames;
extern int g_frame_evidence;
extern uint32_t g_frame_evidence_hold_ms;
extern int g_frame_unchecked;
extern int g_frame_roll[FAKE_FRAMES_MAX];
extern unsigned long long g_frame_rkey[FAKE_FRAMES_MAX];
extern char g_frame_label[FAKE_FRAMES_MAX][DSD_CHANNEL_LABEL_SIZE];
extern int g_frame_tetra;
extern int g_yt_cut_at;
extern int g_yt_cut_interrupt;
void yt_process_burst(dsd_opts* opts, dsd_state* state);

struct hunt_watch_state {
    int armed;
    int in_hunt;
    const dsd_state* state;
    uint32_t entry_symbolcnt;
    int answered_in_call;
    int answered_at;
    int returned_at;
    int returned_sync;
};
extern struct hunt_watch_state g_hunt_watch;
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
void hunt_watch_arm(int on);
int hunt_watch_symbols(void);
#endif
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
void run_synced_frames(dsd_opts* opts, dsd_state* state, int more_syncs, int land_at);
void run_synced_frames_noting(dsd_opts* opts, dsd_state* state, int more_syncs, int land_at, int evidence,
                              uint32_t hold_ms);
#endif
#endif
#if defined(DSD_NEO_TEST_RTL_WRAP)
extern int g_guard_busy_once;
extern int g_guard_enters;
extern _Thread_local int g_live_fake_realtime;
extern _Thread_local uint64_t g_live_realtime_ms;
#endif
int init_test_runtime(dsd_opts** opts_out, dsd_state** state_out);
void free_test_runtime(dsd_opts* opts, dsd_state* state);
void mark_scan_list_imported(dsd_opts* opts);
#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
int test_dmr_explicit_return_destination(void);
int test_trunk_cache_with_mode_metadata(void);
int test_direct_return_after_hook_tune(void);
int test_direct_return_forgets_the_carried_history(void);
int test_direct_cc_return_closes_an_orphaned_recording(void);
int test_trunk_cc_return_closes_an_orphaned_recording(void);
int test_trunk_follow_closes_only_orphaned_recordings(void);
int test_rtl_trunk_tune_leaves_the_timeline_to_the_stream(void);
int test_typed_scan_partial_move_is_a_carrier_boundary(void);
int test_typed_scan_async_move_is_a_carrier_boundary(void);
int test_typed_step_completes_across_a_learned_channel(void);
int test_refused_scan_tune_reports_no_stale_move(void);
int test_direct_rtl_return_records_the_tuner_frequency(void);
int test_no_carrier_binds_nxdn_held_call_to_the_end(void);
int test_no_carrier_drops_dmr_precall_pi(void);
int test_stale_dmr_rest_channel_under_nxdn_owner(void);
int test_typed_scan_tune_boundaries(void);
int test_typed_scan_nfm_rows_switch_family(int configured_analog);
int test_trunk_scan_nfm_target_then_trunked_target(void);
int test_legacy_step_retunes_after_a_manual_tune(void);
int set_untyped_row_key(dsd_state* state, size_t row, unsigned long long value);
int setup_untyped_keyed_list(dsd_opts* opts, dsd_state* state, long int row0_hz, long int row1_hz);
time_t step_into_a_timed_out_tune(dsd_opts* opts, dsd_state* state);
int test_legacy_step_commits_a_timed_out_row_when_it_lands(void);
int import_scan_list(dsd_opts* opts, dsd_state* state, const char* rows);
int test_legacy_step_landing_after_the_scan_changed_commits_nothing(void);
int test_legacy_step_landing_after_a_learned_channel_commits_the_row(void);
int test_legacy_step_failure_reconciles_the_cached_centre(void);
int test_untyped_find_and_enter_row(void);
int land_untyped_row(dsd_opts* opts, dsd_state* state, int row);
int confirmed_rows_are(const char* tag, const dsd_state* state, int row0, int row1);
int test_stream_source_key_moves_off_a_replay(void);
int test_stream_source_change_forgets_the_input_level(void);
int test_iq_stream_start_sets_freq_and_source(void);
int test_if_audio_source_identity(void);
int test_fixed_tuning_legacy_legs_send_the_peer_nothing(void);
void seed_dmr_basic_privacy_call(dsd_state* state, unsigned long long operator_key);
int expect_dmr_privacy_forgotten(const char* tag, dsd_state* state, unsigned long long operator_key);
int test_carrier_boundary_forgets_dmr_call_privacy(void);
int test_run_first_landing_is_never_held(void);
int test_rtl_serial_source_key(void);
int test_frequency_entry_forgets_dmr_call_privacy(void);
int test_scan_walk_landing_forgets_dmr_call_privacy(void);
int test_scan_first_landing_is_never_held(void);
void dmr_hop_put_bits(uint8_t* bits, size_t start, uint32_t value, size_t nbits);
int dmr_hop_active_frame(char frame[4][24]);
int dmr_hop_record_frame(dsd_opts* opts, dsd_state* state, char frame[4][24], char recorded[49]);
void dmr_hop_pi_header_on(dsd_opts* opts, dsd_state* state, int slot, uint8_t alg);
int test_dmr_trunk_hop_leaves_no_call_crypto(void);
int test_dmr_rest_move_leaves_no_call_crypto(void);
int test_dmr_voice_held_until_the_call_says(void);
int dmr_hold_fresh_frame(void (*setup)(dsd_opts*, dsd_state*), char frame[4][24], char recorded[49]);
void dmr_hold_no_key(dsd_opts* opts, dsd_state* state);
int test_dmr_hold_forced_key_plays(char frame[4][24]);
int test_dmr_hold_vendor_keys_play(char frame[4][24]);
int test_dmr_hold_pi_naming_no_cipher(char frame[4][24]);
int test_dmr_hold_failed_embedded_lc(char frame[4][24]);
int test_dmr_hold_failed_embedded_lc_privacy_bit(char frame[4][24]);
int test_dmr_hold_unread_lc_shape(char frame[4][24]);
int test_dmr_hold_unread_lc_classifies_the_slot(char frame[4][24]);
int test_dmr_hold_per_slot(void);
int test_dmr_hold_mono_trunked_slot2_header(char frame[4][24]);
int test_dmr_mono_trunked_lc_stays_on_its_slot(void);
int test_dmr_composite_cc_grant_holds_nothing(char frame[4][24]);
int test_dmr_hold_kirisun_pi_naming_no_cipher(char frame[4][24]);
int test_dmr_hold_unknown_cipher(char frame[4][24]);
int test_dmr_hold_hytera_pi_and_lc(char frame[4][24]);
int test_dmr_hold_heal_keeps_hold(char frame[4][24]);
int test_dmr_hold_ends_on_the_checked_word(char frame[4][24]);
int test_dmr_enc_lockout_needs_a_checked_lc(void);
int test_dmr_hold_checked_clear_lc_drops_the_forced_fallback(char frame[4][24]);
int test_dmr_hold_checked_clear_lc_drops_an_unusable_pi_cipher(char frame[4][24]);
int test_dmr_hold_checked_clear_lc_drops_an_unusable_kirisun_cipher(char frame[4][24]);
int test_dmr_hold_kirisun_clear_lc_reaches_the_call(char frame[4][24]);
int test_trunk_follow_forgets_dmr_call_privacy(void);
int test_untyped_row_confirmed_only_by_its_landing(void);
int test_live_loop_counts_only_checked_frames(void);
int test_live_loop_provisional_syncs_move_the_quiet_sequence_on_their_verdict(void);
int test_legacy_step_landing_ends_the_reception_on_it(void);
int test_untyped_resume_waits_for_its_row(void);
void untyped_step_now(dsd_opts* opts, dsd_state* state);
int open_unrendered_call(dsd_state* state, uint32_t tg);
const char* history_label_of(const dsd_state* state, uint32_t tg);
int expect_label(const char* tag, const char* got, const char* want);
int expect_live_label(const char* tag, const dsd_opts* opts, const dsd_state* state, const char* want);
int test_untyped_step_names_the_outgoing_call_after_the_row_heard(void);
int test_untyped_unlanded_step_keeps_the_row_heard(void);
int test_untyped_first_refusal_names_no_row(void);
int test_untyped_park_keeps_the_row_heard(void);
int test_untyped_step_passes_a_refused_row(void);
int test_untyped_step_drops_a_previous_retry(void);
int test_untyped_resume_says_a_deferral(void);
int test_entry_late_failure_ends_a_synced_reception(void);
int test_rr_import_tune_outcome_ends_a_synced_reception(void);
int test_running_step_dropped_keeps_the_windows(void);
int test_untyped_resume_settles_when_its_row_tune_is_dropped(void);
int test_untyped_resume_settles_when_a_newer_tune_displaces_its_row(void);
int test_in_place_pause_over_a_step_in_flight_runs_the_boundary_at_its_landing(void);
int test_legacy_step_landing_after_a_rigctl_move_and_under_a_hold(void);
int test_legacy_step_with_no_row_reopens_its_windows(void);
void seed_visit_anchor(dsd_state* state, double anchor_m);
int test_visit_cap_scanner_hops(void);
int test_y_hangtime_waits_for_the_input(void);
int test_learned_channels_never_rotate_the_scanner(void);
int test_visit_cap_passes_over_a_width_skipped_row(void);
void install_family_rate_hooks(void);
int test_typed_scan_digital_row_after_nfm_timed_for_digital(void);
int test_scoped_mode_change_on_nfm_row_times_the_baseline_for_digital(void);
int test_trunk_scan_digital_target_after_nfm_timed_for_digital(int configured_analog);
int expect_case(const char* label, const char* what, int cond);
int test_trunk_scan_targets_on_a_resampled_chain(void);
int test_trunk_scan_moves_on_while_an_nfm_retune_is_in_flight(int op, const char* label);
int test_trunk_scan_coalesced_retune_behind_an_nfm_retune(void);
int test_trunk_scan_failed_nfm_retune_with_a_width_edit_queued(void);
int test_trunk_scan_advance_with_a_width_edit_queued(void);
int test_trunk_scan_p25_modulation_stands_after_nfm(void);
int test_trunk_scan_dmr_target_stays_fsk_after_nfm(void);
int test_trunk_scan_p25_target_without_modulation_behind_an_nfm_retune(void);
int test_trunk_scan_nfm_retune_fails_after_the_target_was_timed(void);
int test_trunk_scan_resume_behind_an_outstanding_digital_family_retune(void);
int test_typed_scan_refused_width_skipped_without_the_stream(void);
int test_typed_scan_width_skipped_under_channel_lpf_override(void);
int test_typed_scan_am_default_width_skipped_without_the_stream(void);
int test_typed_scan_analog_rows_hold_on_carrier(void);
int test_typed_scan_nfm_row_tone_rejection_steps(void);
int test_typed_scan_tone_rejection_with_a_refused_row(void);
int test_opening_carrier_does_not_hold_a_typed_scan(void);
int test_typed_scan_tone_rejection_weighs_an_am_row(void);
int test_typed_scan_tone_rejection_weighs_same_frequency_rows(void);
int test_typed_scan_respelled_policy_rejects_alike(void);
int test_typed_scan_am_row_ignores_the_tone_filter(void);
#endif
#ifdef DSD_NEO_TEST_RTL_WRAP
void seed_rx_tone_publication(dsd_state* state, int tenths);
int rx_tone_publication_cleared(const dsd_state* state, uint32_t seeded_generation);
int test_rx_tone_rigctl_scan_step(void);
int test_rigctl_reconnect_forgets_the_legacy_tune_cache(void);
int test_legacy_rigctl_step_asks_the_configured_nfm_width(void);
int test_legacy_rigctl_step_resends_b_after_a_live_width(void);
int test_legacy_rigctl_step_follows_b_where_the_peer_does_not_demodulate(void);
int test_legacy_rigctl_cc_return_weighs_a_typed_list(void);
int test_tone_rejection_steps_the_legacy_scan(void);
int test_tone_rejection_stays_on_a_single_row(void);
#endif
#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
int test_fsk_reacquire_watchdog_runs_on_the_decode_clock(void);
int test_fsk_reacquire_cooldown_runs_across_a_replay_leave(void);
#endif
int test_replay_leave_exports_recordings_on_the_capture_clock(void);
int test_replay_leave_closes_the_nfm_recording(void);
int test_stream_off_recording_is_kept_but_not_exported(void);
int test_dmr_stale_follow_clear_runs_on_the_decode_clock(void);
int test_dmr_mfid_clear_runs_on_the_decode_clock_without_trunking(void);
int test_carrier_boundary_restarts_the_evidence(void);
int test_carrier_boundary_closes_mbe_captures(void);
int test_receive_boundary_keeps_admitted_p25p2_playout(void);
int test_receive_boundary_closes_only_rejected_capture(void);
int test_carrier_boundary_discards_partial_assemblies(void);
int test_no_carrier_reset_disarms_the_mbc_assembly(void);
int test_no_carrier_reset_discards_the_dmr_mix_media(void);
int test_no_carrier_keeps_the_digital_gain_in_either_format(void);
int test_carrier_boundaries_start_the_voice_level_over(void);
int test_tetra_stream_gap_keeps_the_voice_level_a_new_party_starts_it_over(void);
int test_received_identity_lifetime(void);
int test_dmr_ras_carrier_lifetime(void);
int test_dmr_ras_numbering_lifetime(void);
int test_dmr_t3_cc_evidence_ends_with_reception(void);
int test_operator_boundary_forgets_the_nxdn_system_type(void);
int test_carrier_boundary_forgets_the_access_codes(void);
int test_rx_tone_survives_no_carrier(void);
#ifdef DSD_NEO_TEST_RTL_WRAP
int test_tone_rejection_that_ended_steps_the_legacy_scan(void);
int test_opening_stay_ignores_an_ended_rejection(void);
int test_tone_check_holds_the_legacy_scan_while_the_verdict_is_pending(void);
int test_allowed_traffic_holds_the_legacy_scan_before_its_block_ends(void);
int test_tone_check_leaves_no_hangtime_tail(void);
#endif
#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
int test_rx_tone_resets_on_legacy_scan_step(void);
int test_carrier_boundary_forgets_the_landed_cc_tune(void);
int test_p25_nocarrier_deferred_drain_keeps_the_switches(void);
int test_walk_waits_for_its_tune(void);
int test_scan_owned_walk_tunes_both_front_ends(void);
int test_walk_press_while_pending_steps_on(void);
int test_walk_press_while_a_step_is_pending_steps_on(void);
int test_walk_holds_the_timed_step(void);
int test_walk_landing_after_the_list_changed(void);
int test_walk_landing_ends_a_synced_reception(void);
int test_y_stop_ends_the_untyped_scans_calls(void);
int test_y_start_gives_the_tuner_to_the_scan(void);
int test_session_start_forgets_a_pending_walk(void);
int test_y_start_adopts_a_pending_walk(void);
int test_first_row_landing_takes_the_tuner(void);
int test_refused_config_leaves_the_scan_alone(void);
int test_config_stopping_the_scan_ends_its_calls_under_the_old_groups(void);
int test_running_list_left_by_a_config_or_a_map_clear(void);
int test_held_scan_steps_off_an_avoided_row(void);
int test_pending_walk_owns_the_tuner_against_trunk_recovery(void);
int test_walk_owns_the_tuner_through_its_settling(void);
int test_dmr_return_after_a_contradicting_readback(void);
int test_rigctl_reconnect_move_back_leaves(void);
int test_rigctl_reconnect_hook_tunes_leave(void);
int test_dmr_manual_moves_forget_and_hold(void);
int test_trunk_scan_park_judged_once(void);
int test_return_to_cc_judged_once(void);
int test_manual_hook_leg_judged_once(void);
int test_return_to_cc_replaces_a_pending_walk(void);
int test_typed_goto_refused_by_rigctl_keeps_the_frames(void);
void y_tetra_published(int ted_sps);
int y_tetra_start(dsd_opts* opts, dsd_state* state, const char* what);
void y_tetra_finish(dsd_opts* opts, dsd_state* state);
int test_avoided_row_departs_under_a_carrier(void);
int test_untyped_goto_outcomes(void);
int test_untyped_goto_on_air_holds_only(void);
int test_untyped_resume_at(void);
int test_untyped_goto_over_a_pending_goto(void);

struct wd8_card_state {
    int active;
    uint64_t stall_until_ms;
    unsigned long held_samples;      /* samples a held read found ready */
    unsigned long ready_clock_reads; /* clock reads while the card was not stalled */
};
extern struct wd8_card_state g_wd8;
void wd8_note_clock_read(void);
int wd8_device_next(int16_t* out, int blocking);
int test_live_scan_over_silent_inputs(void);
int test_scan_quiet_decisions(void);
#endif

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
uint32_t __wrap_rtl_stream_output_rate(const RtlSdrContext* ctx);
unsigned int __wrap_rtl_stream_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz,
                                                      int cqpsk_explicit);
#endif
#endif
// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

#endif /* NO_CARRIER_RESET_FIXTURE_H */
