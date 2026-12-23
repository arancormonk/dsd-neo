// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/**
 * @file
 * @brief The live position of a P25 voice call: the text a frontend shows beside the call on the slot.
 *
 * A position an L3Harris or Motorola link control or MAC carried belongs to the call and the radio it was sent on. Its
 * text is kept in dsd_state::p25_live_position with the call, the talker and the reception it was published under, and
 * shows only while the slot still holds that call with that talker (dsd_live_position_text()). A path that opens another
 * call, or gives the call another talker, so hides it with no clear of its own. The history row, the location file and
 * the position feed have rules of their own (<dsd-neo/core/events.h>, <dsd-neo/core/position.h>).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_P25_LIVE_POSITION_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_P25_LIVE_POSITION_H_

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dsd_gps_report_ctx;

/** One slot's live P25 position. The text and what it belongs to are always written together. */
typedef struct dsd_p25_live_position {
    uint64_t call_epoch; /**< the call it was sent on (dsd_call_snapshot::epoch); 0 = none held */
    uint64_t rx_gen;     /**< the reception generation at publication (dsd_state_reception_generation()) */
    /* The call's talker at publication. */
    uint64_t source;        /**< dsd_call_snapshot::ota_source_id; 0 = the call named none */
    uint32_t home_wacn;     /**< the home SUID (dsd_call_snapshot::source_home), when home_valid */
    uint32_t home_unit;     /**< as home_wacn */
    uint16_t home_sysid;    /**< as home_wacn */
    uint8_t home_valid;     /**< 1 when the call named the talker's home */
    uint8_t source_doubted; /**< dsd_call_snapshot::source_doubted */
    char text[128];
} dsd_p25_live_position;

/** Zero @p position (none held). NULL does nothing. Inline, so state helpers that clear it need no core link. */
static inline void
dsd_p25_live_position_clear(dsd_p25_live_position* position) {
    if (position) {
        DSD_MEMSET(position, 0, sizeof(*position));
    }
}

/**
 * @brief Make @p text, the text of an admitted report of @p ctx, the live position of the call it belongs to on the
 * report's slot: the call its terminator ended (dsd_gps_report_ctx::closing), else the call it names (call_epoch), else
 * the slot's ACTIVE call.
 *
 * Fail closed. The call must be a voice call of the report's own P25 phase. A report with a verified source binds only
 * to a call naming that source; an unverified one only to a call that names no talker, neither by a working address nor
 * by a home SUID, and has had none withdrawn. A report shown to belong to no call (no_call_row) binds to none. One that
 * binds to nothing leaves what the slot holds. Decoder thread.
 *
 * @return 1 when bound, 0 otherwise.
 */
int dsd_p25_live_position_bind(dsd_state* state, const struct dsd_gps_report_ctx* ctx, const char* text);

/**
 * @brief The live position text slot @p slot may show beside the call it holds (ACTIVE or ended); "" for none. The one
 * rule every frontend shows it by, on a snapshot or the live state.
 *
 * A P25 call shows only its own position (dsd_p25_live_position_bind()), and only while it names the talker it named
 * then: the same working address, home SUID and doubt. A home learned later that was named with that same working
 * address is the same radio. Any other call, and a slot with none, shows dsd_state::dmr_embedded_gps.
 *
 * The reception is not compared here: a snapshot does not carry its generation's counters, so publishing one drops a
 * position of another reception (ui_snapshot.c).
 */
const char* dsd_live_position_text(const dsd_state* state, uint8_t slot);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_P25_LIVE_POSITION_H_ */
