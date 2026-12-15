// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "answer_line.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"

static void
trim_newline(char* s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static int
prompt_int(const char* q, int def_val, int min_val, int max_val) {
    char buf[64];
    DSD_FPRINTF(stderr, "%s [%d]: ", q, def_val);
    if (!fgets(buf, sizeof buf, stdin)) {
        return def_val;
    }
    dsd_bootstrap_answer_done(strchr(buf, '\n') != NULL);
    trim_newline(buf);
    if (buf[0] == '\0') {
        return def_val;
    }
    char* end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf) {
        return def_val;
    }
    if (v < min_val) {
        v = min_val;
    }
    if (v > max_val) {
        v = max_val;
    }
    return (int)v;
}

/* List @p devices (the first @p count initialized ones) under @p heading and ask for one: the picked device's name, or
   NULL for the default. A device whose name is too long to open by (dsd_audio_device::name_too_long) is listed without a
   number, so it cannot be picked. */
static const char*
bootstrap_pick_device(const dsd_audio_device* devices, const char* heading, const char* question) {
    int pickable[16] = {0}; /* the devices[] index of each number offered, from 1 */
    int n = 0;
    DSD_FPRINTF(stderr, "\n%s:\n", heading);
    DSD_FPRINTF(stderr, "  0) Default\n");
    for (int i = 0; i < 16 && devices[i].initialized; i++) {
        if (devices[i].name_too_long) {
            DSD_FPRINTF(stderr, "  -) %s (name too long to open)\n", devices[i].description);
            continue;
        }
        pickable[n++] = i;
        DSD_FPRINTF(stderr, "  %d) %s (%s)\n", n, devices[i].name, devices[i].description);
    }
    const int sel = prompt_int(question, 0, 0, n);
    return sel <= 0 ? NULL : devices[pickable[sel - 1]].name;
}

void
dsd_bootstrap_choose_audio_output(dsd_opts* opts) {
    dsd_audio_device ins[16];
    dsd_audio_device outs[16];

    if (dsd_audio_enumerate_devices(ins, outs, 16) < 0) {
        LOG_WARN("WARNING: Audio device query failed; using default output.\n");
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
        return;
    }
    const char* name = bootstrap_pick_device(outs, "Output Sinks", "Select output sink");
    if (name == NULL) {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
    } else {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "pulse:%s", name);
    }
}

void
dsd_bootstrap_choose_audio_input(dsd_opts* opts) {
    dsd_audio_device ins[16];
    dsd_audio_device outs[16];

    if (dsd_audio_enumerate_devices(ins, outs, 16) < 0) {
        LOG_WARN("WARNING: Audio device query failed; using default input.\n");
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
        return;
    }
    const char* name = bootstrap_pick_device(ins, "Input Sources", "Select input source");
    if (name == NULL) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    } else {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "pulse:%s", name);
    }
}
