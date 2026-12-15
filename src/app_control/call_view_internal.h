// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The slot-call view's deadlines, for a reader that keeps a view instead of rebuilding it: the Android notification's
 * cached record (notification_status.c), which must stop showing a line when the view would, even while no publish
 * comes (a stalled input). The deadlines stay private: the public record (dsd_app_slot_call) is the frontends'.
 */

#ifndef DSD_NEO_SRC_APP_CONTROL_CALL_VIEW_INTERNAL_H_
#define DSD_NEO_SRC_APP_CONTROL_CALL_VIEW_INTERNAL_H_

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * When a shown line stops being shown, on the decode clock: none (deadline_m 0) for a line that waits on nothing; an
 * ENDED line at its hold's end, inclusive (gone at now_m >= deadline_m, as dsd_app_call_line_state() reads it).
 */
typedef struct {
    double deadline_m;
    uint8_t inclusive;
} dsd_app_slot_call_expiry;

/* dsd_app_slot_call_view(), also filling @p expiry (may be NULL), which is set to none before every early return. */
void app_slot_call_view_expiry(const dsd_state* state, uint8_t slot, double now_m, dsd_app_slot_call* out,
                               dsd_app_slot_call_expiry* expiry);

/* Whether @p expiry has passed at @p now_m. False for none. */
int app_slot_call_expired(const dsd_app_slot_call_expiry* expiry, double now_m);

/* Milliseconds from @p started_m to @p ref_m, 0 for a negative span, saturating at UINT32_MAX: the view's elapsed. */
uint32_t app_slot_call_elapsed_ms(double started_m, double ref_m);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_APP_CONTROL_CALL_VIEW_INTERNAL_H_ */
