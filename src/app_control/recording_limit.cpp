// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which call recordings go when they take more than their storage limit (recording_limit.h).
 */

#include <algorithm>
#include <dsd-neo/app_control/recording_limit.h>
#include <stddef.h>
#include <stdint.h>
#include <utility>

namespace {

/* How long a recording stays in a folder another program holds: a call just made, or one that waits for its upload. */
constexpr int64_t kElsewhereSeconds = 3600;

bool
stays(const dsd_app_limit_recording& recording, int64_t now) {
    return recording.stays != 0U || recording.held != 0U
           || (recording.elsewhere != 0U
               && recording.written > (now > INT64_MIN + kElsewhereSeconds ? now - kElsewhereSeconds : INT64_MIN));
}

int64_t
sum(int64_t a, int64_t bytes) {
    const int64_t b = std::max<int64_t>(bytes, 0);
    return a > INT64_MAX - b ? INT64_MAX : a + b;
}

/* @p a without @p bytes, which are in it. */
int64_t
without(int64_t a, int64_t bytes) {
    return a - std::min(a, std::max<int64_t>(bytes, 0));
}

/* Say what counts: all, or, when what stays is over the target by itself, the others alone, which keep the limit on their
   own. Nothing goes for the sake of what stays then. */
void
reckon(dsd_app_limit_walk* walk) {
    walk->aside = walk->kept > walk->target ? 1U : 0U;
    walk->usage = walk->aside != 0U ? walk->others : sum(walk->others, walk->kept);
}

} // namespace

int
dsd_app_recording_limit_exceeded(int64_t limit, int64_t usage) {
    return limit > 0 && usage > limit ? 1 : 0;
}

size_t
dsd_app_recording_limit_begin(dsd_app_limit_walk* walk, int64_t limit, dsd_app_limit_recording* list, size_t count,
                              int64_t now, dsd_app_limit_path_order_fn path_order, void* user) {
    walk->limit = limit;
    // Down to 95%, so one more call does not start again.
    walk->target = limit / 100 * 95;
    walk->others = 0;
    walk->kept = 0;
    walk->held = 0U;
    size_t going = 0;
    for (size_t i = 0; i < count; i++) {
        walk->held = list[i].held != 0U ? 1U : walk->held;
        if (stays(list[i], now)) {
            walk->kept = sum(walk->kept, list[i].bytes);
        } else {
            walk->others = sum(walk->others, list[i].bytes);
            std::swap(list[going], list[i]);
            going++;
        }
    }
    reckon(walk);
    walk->done = dsd_app_recording_limit_exceeded(limit, walk->usage) == 0 ? 1U : 0U;
    if (walk->done != 0U) {
        return 0;
    }
    std::sort(list, list + going,
              [path_order, user](const dsd_app_limit_recording& a, const dsd_app_limit_recording& b) {
                  return a.start != b.start ? a.start < b.start : path_order(user, a.id, b.id) < 0;
              });
    return going;
}

int
dsd_app_recording_limit_next(const dsd_app_limit_walk* walk) {
    return walk->done == 0U && walk->usage > walk->target ? 1 : 0;
}

void
dsd_app_recording_limit_note(dsd_app_limit_walk* walk, const dsd_app_limit_recording* recording,
                             dsd_app_limit_outcome outcome, int64_t found) {
    switch (outcome) {
        case DSD_APP_LIMIT_REMOVED:
        case DSD_APP_LIMIT_GONE:
        case DSD_APP_LIMIT_NOT_RECORDING:
        case DSD_APP_LIMIT_UNREADABLE: walk->others = without(walk->others, recording->bytes); break;
        case DSD_APP_LIMIT_CHANGED:
            walk->others = found >= 0 ? sum(without(walk->others, recording->bytes), found) : walk->others;
            break;
        case DSD_APP_LIMIT_HELD:
            // It stays for now, and counts as what does.
            walk->held = 1U;
            walk->others = without(walk->others, recording->bytes);
            walk->kept = sum(walk->kept, recording->bytes);
            break;
        case DSD_APP_LIMIT_FAILED: break;
    }
    reckon(walk);
    if (outcome == DSD_APP_LIMIT_HELD && walk->aside != 0U) {
        // Known from the start, the others would have been left alone within the limit.
        walk->done = dsd_app_recording_limit_exceeded(walk->limit, walk->others) == 0 ? 1U : 0U;
    }
}

int
dsd_app_recording_limit_retry(const dsd_app_limit_walk* walk) {
    return walk->held != 0U && (walk->aside != 0U || walk->usage > walk->target) ? 1 : 0;
}
