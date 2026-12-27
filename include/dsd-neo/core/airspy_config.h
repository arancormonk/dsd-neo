// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_CORE_AIRSPY_CONFIG_H
#define DSD_NEO_CORE_AIRSPY_CONFIG_H

#include <stdint.h>

/* Value types only: safe to copy into configuration and frontend snapshots. */
enum { DSD_AIRSPY_SENSITIVITY = 0, DSD_AIRSPY_LINEARITY = 1, DSD_AIRSPY_MANUAL = 2 };

enum { DSD_AIRSPY_MAX_RATES = 64, DSD_AIRSPY_MAX_RATE = 10000000 };

typedef struct {
    char serial[17];      /* Empty selects the first device; otherwise 16 hexadecimal digits. */
    uint32_t sample_rate; /* 0 = platform automatic policy; never replaced by the effective rate. */
    int gain_mode;
    int sensitivity_gain;
    int linearity_gain;
    int lna_gain;
    int mixer_gain;
    int vga_gain;
    int lna_agc;
    int mixer_agc;
    int bias_tee;
} dsd_airspy_config;

typedef struct {
    char serial[17];
    uint32_t sample_rate;
    uint32_t rates[DSD_AIRSPY_MAX_RATES];
    uint32_t rate_count;
    uint64_t dropped_samples;
} dsd_airspy_info;

static inline void
dsd_airspy_config_defaults(dsd_airspy_config* cfg) {
    const dsd_airspy_config defaults = {{0}, 0, DSD_AIRSPY_SENSITIVITY, 10, 10, 1, 5, 5, 0, 0, 0};
    *cfg = defaults;
}

/** @brief Whether @p a and @p b program an Airspy with the same gain and bias tee (controls() in airspy_source.cpp),
 *  whatever device and sample rate they name. A gain the mode does not use, or an AGC sets, does not count. */
static inline int
dsd_airspy_controls_equal(const dsd_airspy_config* a, const dsd_airspy_config* b) {
    if (a->gain_mode != b->gain_mode || a->bias_tee != b->bias_tee) {
        return 0;
    }
    if (a->gain_mode == DSD_AIRSPY_SENSITIVITY) {
        return a->sensitivity_gain == b->sensitivity_gain;
    }
    if (a->gain_mode == DSD_AIRSPY_LINEARITY) {
        return a->linearity_gain == b->linearity_gain;
    }
    return a->lna_agc == b->lna_agc && a->mixer_agc == b->mixer_agc && (a->lna_agc || a->lna_gain == b->lna_gain)
           && (a->mixer_agc || a->mixer_gain == b->mixer_gain) && a->vga_gain == b->vga_gain;
}

#endif
