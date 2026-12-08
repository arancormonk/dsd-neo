// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The replay open options the command line asks for (issue #947): --iq-replay-if with the IF settings, and
 * --iq-replay-freq. Every first open of a replay (the CLI's check, --iq-info, the stream's open, the decode clock)
 * reads the recording through these, so each reads it the same way.
 */

#ifndef DSD_NEO_IO_IQ_REPLAY_OPTS_H
#define DSD_NEO_IO_IQ_REPLAY_OPTS_H

#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/iq_replay.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/real_if_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void
dsd_iq_replay_open_opts_from(const dsd_opts* opts, dsd_iq_replay_open_opts* out) {
    if (!out) {
        return;
    }
    out->real_if = 0;
    dsd_real_if_settings_default(&out->if_settings);
    out->center_set = 0;
    out->center_hz = 0U;
    if (!opts) {
        return;
    }
    out->real_if = opts->iq_replay_real_if ? 1 : 0;
    out->if_settings = opts->real_if;
    out->center_set = opts->iq_replay_freq_set ? 1 : 0;
    out->center_hz = opts->iq_replay_freq_hz;
}

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_IO_IQ_REPLAY_OPTS_H */
