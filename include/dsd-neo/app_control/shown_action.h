// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a Skip, Lock out, scan Hold or scan Avoid was aimed at (issue #1086).
 *
 * A frontend acts on what it shows, and the decoder takes the command later, when another call can hold the slot or
 * another channel can be on air. So the frontend names its target from the snapshot pair it drew, and the decoder names
 * the live one from its own structs, both through these functions, and refuses the action when the two differ.
 *
 * A call is named by what the action writes, not by its epoch: every transmission begins an epoch, so an epoch would
 * refuse a press on the talkgroup shown each time its talker changes.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SHOWN_ACTION_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SHOWN_ACTION_H_

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The -Y row or trunk-scan target on air, named as an avoided entry is (dsd_app_scan_avoid_remove_payload).
 *
 * KIND_NONE, all zero, with no scan running, a paused one, or -Y with no channel list to step through. KIND_UNKNOWN with no row heard yet, or on a -Y scan whose
 * receiver is not on the frequency of the row heard last (a step under way, a manual tune made while the scan was
 * stopped, a snapshot pair a hop falls between) or, tuned through rigctl, has not confirmed where it is. @p out is zeroed first. A NULL @p opts or @p state reads as no scan.
 */
void dsd_app_shown_scan_on_air(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_avoid_remove_payload* out);

/** @brief Whether @p a and @p b name the same row or target. Two KIND_NONE do; two KIND_UNKNOWN can be two rows, so they do
 * not. Fields the kind ignores are ignored. */
int dsd_app_shown_scan_same(const dsd_app_scan_avoid_remove_payload* a, const dsd_app_scan_avoid_remove_payload* b);

/**
 * @brief The call on @p slot (0 or 1) as @p cmd_id (DSD_APP_CMD_SKIP_SLOT or DSD_APP_CMD_LOCKOUT_SLOT) acts on it.
 *
 * @c target is 0, and with it every field but @c slot and @c persist, for a slot whose call the action cannot act on
 * (dsd_app_call_skip_target(), dsd_app_call_lockout_target()), a call the receive policy withholds, which no display
 * names, and one played from a file. @p out is zeroed first. A NULL @p opts or @p state reads as no call.
 */
void dsd_app_shown_call_action(const dsd_opts* opts, const dsd_state* state, uint8_t slot, int cmd_id,
                               dsd_app_call_action_payload* out);

/** @brief Whether @p a and @p b name one target: its number, group or private, voice or data, protocol family and, on NXDN,
 * the target as shown. */
int dsd_app_shown_call_same_target(const dsd_app_call_action_payload* a, const dsd_app_call_action_payload* b);

/** @brief The scan's Hold and Avoid as shown; @c hold asks for the opposite of the hold in force. */
void dsd_app_shown_scan_action(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_action_payload* out);

/** @brief Whether the scan's rotation is held: the running or configured kind's own flag. */
int dsd_app_shown_scan_held(const dsd_opts* opts, const dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SHOWN_ACTION_H_ */
