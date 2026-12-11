// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief How a receiver's real IF output is read (issue #947): its centre, its orientation and the lane it is on.
 *
 * A plain value shared by the options, the replay's open and the converter's caller. The converter itself is
 * <dsd-neo/dsp/real_if.h>; the lane values are its dsd_real_if_lane values.
 */

#ifndef DSD_NEO_CORE_REAL_IF_SETTINGS_H
#define DSD_NEO_CORE_REAL_IF_SETTINGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The IF centre a receiver's IF output uses unless told otherwise: Icom's 12 kHz. */
#define DSD_REAL_IF_SETTINGS_DEFAULT_HZ 12000U

/** Which channel of a two-channel stream carries the IF (the converter's dsd_real_if_lane values). */
enum {
    DSD_REAL_IF_SETTINGS_LANE_MIX = 0, /* the average of both */
    DSD_REAL_IF_SETTINGS_LANE_LEFT = 1,
    DSD_REAL_IF_SETTINGS_LANE_RIGHT = 2,
};

typedef struct {
    uint32_t if_hz;   /* the IF centre in the real stream (--if-hz) */
    uint8_t inverted; /* 1 when the IF's spectrum is inverted against RF (--if-spectrum inverted) */
    uint8_t lane;     /* DSD_REAL_IF_SETTINGS_LANE_* (--if-channel) */
} dsd_real_if_settings;

/** The settings with nothing given: 12 kHz, upright, the mix of both channels. */
static inline void
dsd_real_if_settings_default(dsd_real_if_settings* s) {
    if (s) {
        s->if_hz = DSD_REAL_IF_SETTINGS_DEFAULT_HZ;
        s->inverted = 0U;
        s->lane = (uint8_t)DSD_REAL_IF_SETTINGS_LANE_MIX;
    }
}

/** "mix", "left" or "right". */
static inline const char*
dsd_real_if_settings_lane_name(uint8_t lane) {
    switch (lane) {
        case DSD_REAL_IF_SETTINGS_LANE_LEFT: return "left";
        case DSD_REAL_IF_SETTINGS_LANE_RIGHT: return "right";
        case DSD_REAL_IF_SETTINGS_LANE_MIX:
        default: return "mix";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_CORE_REAL_IF_SETTINGS_H */
