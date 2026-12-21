// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file
 * @brief Private P25 trunking state-machine helpers.
 */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_P25_TRUNK_SM_INTERNAL_H_
#define DSD_NEO_SRC_PROTOCOL_P25_P25_TRUNK_SM_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One --p25-sm-log line with the machine's prefix (the singleton's state), for code outside p25_trunk_sm.c. */
void p25_sm_diag_event(const dsd_opts* opts, const dsd_state* state, const char* event, const char* format, ...)
    DSD_ATTR_FORMAT(printf, 4, 5);

/* Accepted manual retunes end both epochs without another tune or resetting session counters. */
void p25_sm_clear_manual_selection_calls(p25_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state);

void p25_sm_note_encrypted_call_typed(dsd_opts* opts, dsd_state* state, int target, int is_group, int algid, int keyid);

/**
 * Emit a decoded P25P2 MAC_PTT with the raw metadata needed to coalesce
 * equivalent SACCH/FACCH retransmissions. Trunk-follow mode rejects the event
 * when no traffic-channel assignment is active. The identity is unchecked
 * provenance; see p25_sm_emit_voice_start().
 */
int p25_sm_emit_ptt_call_metadata(dsd_opts* opts, dsd_state* state, int slot, int tg, int dst, int src, int is_group,
                                  int svc_bits, const uint8_t signature[17], double observed_m, int facch);

/** Report an active conventional call after its crypto metadata is ready.
 *  The target must match the accepted voice-start observation, not a retained call. */
void p25_sm_note_conventional_activity(const dsd_opts* opts, const dsd_state* state, int slot, uint32_t target);

/**
 * A Phase 1 Call Termination for the call its terminator just ended, @p ended_target (a talkgroup when @p ended_group,
 * else a unit): the site released the channel (TIA-102.AABF-D 7.3.8). Leaves the FDMA voice channel
 * ("lcw-call-termination") unless voice is live on it, an assignment accepted since (voice or data) is pending, or the
 * channel's assignment names another destination by now. Returns 1 when the release was requested, 0 when nothing was
 * done.
 */
int p25_sm_release_on_call_termination(dsd_opts* opts, dsd_state* state, uint64_t ended_target, int ended_group);

/**
 * Apply a per-slot MAC Release boundary without releasing a retained carrier.
 */
void p25_sm_emit_mac_release(dsd_opts* opts, dsd_state* state, int slot, double observed_m);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_PROTOCOL_P25_P25_TRUNK_SM_INTERNAL_H_ */
