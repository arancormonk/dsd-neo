// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The advice for a DSP rate too narrow for the FSK decoders in force: which modes and rates get it, and both texts.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/fsk_bandwidth.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"

/* The widest advice row an 80-column terminal shows whole, after its "| ". */
#define ROW_TEXT_MAX 78

typedef struct {
    const char* name;
    size_t flag; /* the dsd_opts int that turns the decoder on */
    dsd_fsk_bandwidth_verdict at_8k;
    dsd_fsk_bandwidth_verdict at_16k;
} mode_case;

static const mode_case k_modes[] = {
    {"P25 Phase 1", offsetof(dsd_opts, frame_p25p1), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"P25 Phase 2", offsetof(dsd_opts, frame_p25p2), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_MARGINAL},
    {"DMR", offsetof(dsd_opts, frame_dmr), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_MARGINAL},
    {"NXDN96", offsetof(dsd_opts, frame_nxdn96), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"X2-TDMA", offsetof(dsd_opts, frame_x2tdma), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"YSF", offsetof(dsd_opts, frame_ysf), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"M17", offsetof(dsd_opts, frame_m17), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"EDACS/ProVoice", offsetof(dsd_opts, frame_provoice), DSD_FSK_BANDWIDTH_TOO_NARROW, DSD_FSK_BANDWIDTH_OK},
    {"NXDN48", offsetof(dsd_opts, frame_nxdn48), DSD_FSK_BANDWIDTH_OK, DSD_FSK_BANDWIDTH_OK},
    {"dPMR", offsetof(dsd_opts, frame_dpmr), DSD_FSK_BANDWIDTH_OK, DSD_FSK_BANDWIDTH_OK},
    {"D-STAR", offsetof(dsd_opts, frame_dstar), DSD_FSK_BANDWIDTH_OK, DSD_FSK_BANDWIDTH_OK},
};

static int
expect_advice(const char* label, const dsd_opts* opts, int rate_hz, dsd_fsk_bandwidth_verdict want) {
    int rc = 0;
    for (int brief = 0; brief <= 1; brief++) {
        char text[DSD_FSK_BANDWIDTH_ADVICE_MAX] = "stale";
        const dsd_fsk_bandwidth_verdict got = dsd_fsk_bandwidth_advice(opts, rate_hz, brief, text, sizeof text);
        if (got != want || (text[0] != '\0') != (want != DSD_FSK_BANDWIDTH_OK) || strlen(text) + 1U >= sizeof text
            || (brief && strlen(text) > ROW_TEXT_MAX)) {
            DSD_FPRINTF(stderr, "%s at %d Hz, brief %d: verdict %d want %d, \"%s\"\n", label, rate_hz, brief, (int)got,
                        (int)want, text);
            rc = 1;
        }
    }
    if (dsd_fsk_bandwidth_advice(opts, rate_hz, 0, NULL, 0U) != want) {
        DSD_FPRINTF(stderr, "%s at %d Hz: the verdict alone differs\n", label, rate_hz);
        rc = 1;
    }
    return rc;
}

static int
expect_text(const dsd_opts* opts, int rate_hz, int brief, const char* want) {
    char text[DSD_FSK_BANDWIDTH_ADVICE_MAX];
    (void)dsd_fsk_bandwidth_advice(opts, rate_hz, brief, text, sizeof text);
    if (strcmp(text, want) != 0) {
        DSD_FPRINTF(stderr, "at %d Hz, brief %d: \"%s\" want \"%s\"\n", rate_hz, brief, text, want);
        return 1;
    }
    return 0;
}

int
main(void) {
    static dsd_opts opts;
    int rc = 0;
    for (size_t i = 0; i < sizeof k_modes / sizeof k_modes[0]; i++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        *(int*)((char*)&opts + k_modes[i].flag) = 1;
        rc |= expect_advice(k_modes[i].name, &opts, 8000, k_modes[i].at_8k);
        rc |= expect_advice(k_modes[i].name, &opts, 15999, k_modes[i].at_8k);
        rc |= expect_advice(k_modes[i].name, &opts, 16000, k_modes[i].at_16k);
        rc |= expect_advice(k_modes[i].name, &opts, 23999, k_modes[i].at_16k);
        rc |= expect_advice(k_modes[i].name, &opts, 24000, DSD_FSK_BANDWIDTH_OK);
        rc |= expect_advice(k_modes[i].name, &opts, 48000, DSD_FSK_BANDWIDTH_OK);
        rc |= expect_advice(k_modes[i].name, &opts, 0, DSD_FSK_BANDWIDTH_OK);
    }
    rc |= expect_advice("no options", NULL, 8000, DSD_FSK_BANDWIDTH_OK);
    DSD_MEMSET(&opts, 0, sizeof opts);
    rc |= expect_advice("no decoder", &opts, 8000, DSD_FSK_BANDWIDTH_OK);
    opts.frame_dmr = 1;
    rc |= expect_text(&opts, 8000, 0,
                      "A 8 kHz DSP bandwidth is too narrow for 12.5 kHz digital channels; use 24 or 48 kHz");
    rc |= expect_text(&opts, 8000, 1, "DSP rate 8 kHz is too narrow for 12.5 kHz channels; use DSP-BW 24 or 48");
    rc |= expect_text(&opts, 23750, 1, "DSP rate 23.75 kHz is marginal for DMR and P25 Phase 2; use DSP-BW 24 or 48");
    rc |= expect_text(&opts, 16000, 1, "DSP rate 16 kHz is marginal for DMR and P25 Phase 2; use DSP-BW 24 or 48");
    return rc;
}
