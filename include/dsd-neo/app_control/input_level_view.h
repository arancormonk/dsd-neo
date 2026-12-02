// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The input level a frontend shows (issue #936): the live reading, and the recent radio warning a frontend
 * that polls holds on screen.
 *
 * The live reading is the terminal's rule: a radio input shows the stream's own copy of the level, classified by the
 * decoder's classifier and "No input" once it is older than DSD_INPUT_LEVEL_STALE_MS; any other input shows the
 * decoder's last measurement (`state->input_level`).
 *
 * The recent warning is for radio inputs, whose warnings the engine decides on the classification and the gain control
 * the level was measured under (HOT and CLIP, DSD_INPUT_LEVEL_NOTIFY_RF, from a fresh level that dsd_input_level_warns()
 * accepts, issue #963): a frontend observes each fresh reading once, by the time it was measured, and keeps, per warning
 * status, the last reading that had it and warned. The warning it shows is the most severe one
 * measured within DSD_APP_INPUT_LEVEL_RECENT_MS, so clipping seen only on a voice channel or one scan target stays up
 * after the receiver moves on. Readings age by measurement time, so a source that stopped renews nothing. A new
 * decoder run, a new stream (a stream opening or stopping, which a change between live and replayed input does,
 * never a retune or an rtl_tcp reconnect) or a change between a radio and an audio input starts it over, and the reading of that tick is dropped: it may pair one
 * input's options with the other's samples. Whether a warning names the recording follows the reading's own
 * `replay` flag, set by the replay reader, never an options snapshot, which can lag a switch.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_LEVEL_VIEW_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_LEVEL_VIEW_H_

#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief How long a radio warning stays recent after its last measurement: the default warning cooldown. */
#define DSD_APP_INPUT_LEVEL_RECENT_MS     10000U

/** @brief Room for dsd_app_input_level_warning::advisory, terminator included. */
#define DSD_APP_INPUT_LEVEL_ADVISORY_SIZE 160U

/** What a frontend shows for the input level. */
typedef enum dsd_app_input_level_presence {
    DSD_APP_INPUT_LEVEL_NONE = 0,     /**< Nothing: not a radio, and no measurement yet. */
    DSD_APP_INPUT_LEVEL_NO_INPUT = 1, /**< A radio input with no fresh level: stopped, stalled or none received yet. */
    DSD_APP_INPUT_LEVEL_READING = 2,  /**< A classified reading. */
} dsd_app_input_level_presence;

/**
 * @brief Classify the radio level @p raw (the stream's copy, as dsd_frontend_metrics::input_level carries it) for
 * @p opts at real-time monotonic @p now_ms.
 *
 * @return 1 with the classified level in @p out; 0 when it is stale or empty ("No input"); -1 when @p opts is not a
 *         radio input or an argument is NULL. @p out is blank unless the result is 1.
 */
int dsd_app_input_level_from_raw(const dsd_opts* opts, const dsd_input_level_snapshot* raw, uint64_t now_ms,
                                 dsd_input_level_snapshot* out);

/**
 * @brief The live reading for @p opts / @p state: the radio level @p raw (dsd_app_input_level_from_raw()) for a radio
 * input, the decoder's last measurement in @p state otherwise. @p out is blank unless the result is READING.
 */
dsd_app_input_level_presence dsd_app_input_level_present(const dsd_opts* opts, const dsd_state* state,
                                                         const dsd_input_level_snapshot* raw, uint64_t now_ms,
                                                         dsd_input_level_snapshot* out);

/**
 * @brief Whether @p level on a radio input is one the engine warns about: a HOT or CLIP reading that warns under the
 * gain control it was measured with (dsd_input_level_warns(), issue #963); 0 for NULL.
 */
int dsd_app_input_level_radio_warns(const dsd_input_level_snapshot* level);

/** What a recent warning belongs to. */
typedef struct dsd_app_input_level_identity {
    uint64_t run;            /**< The decoder run: dsd_app_command_session_generation(). */
    uint32_t stream_session; /**< The stream: rtl_stream_session_generation(). */
    uint8_t radio;           /**< 1 while the input is a radio (dsd_opts_input_is_radio()): a switch to an audio input
                                  leaves the radio stream running, so the stream alone does not show it. */
} dsd_app_input_level_identity;

/** One warning status's last reading. */
typedef struct dsd_app_input_level_slot {
    dsd_input_level_snapshot level; /**< The reading, classified; its updated_ms is when it was measured. */
    uint8_t held;                   /**< 1 once a reading with this status was observed. */
} dsd_app_input_level_slot;

/** The recent-warning observer a frontend owns. Zero it, or dsd_app_input_level_recent_reset(), before first use. */
typedef struct dsd_app_input_level_recent {
    dsd_app_input_level_identity identity;
    uint8_t have_identity;
    uint8_t have_measurement;
    dsd_input_level_snapshot last;     /**< The last reading observed (dsd_app_input_level_recent_is_new()). */
    dsd_app_input_level_slot hot;      /**< The last HOT reading. */
    dsd_app_input_level_slot clipping; /**< The last CLIP reading. */
} dsd_app_input_level_recent;

/** The warning a frontend shows. */
typedef struct dsd_app_input_level_warning {
    dsd_input_level_snapshot level; /**< Its reading; status UNKNOWN when there is no recent warning. */
    uint8_t replay;                 /**< Its reading's `replay` flag: its advice names the recording. */
    /** 1 while the status was measured within DSD_INPUT_LEVEL_STALE_MS: still what the receiver gets, as far as the
        readings say; 0 once it is only recent. */
    uint8_t current;
    uint64_t expires_ms;                              /**< When it stops being recent (real-time monotonic). */
    const char* advice;                               /**< dsd_input_level_advice() for it; NULL with none. */
    char advisory[DSD_APP_INPUT_LEVEL_ADVISORY_SIZE]; /**< dsd_input_level_format_advisory_for() for it. */
} dsd_app_input_level_warning;

/**
 * @brief Whether @p level is a measurement @p recent has not observed: measured later than the last one, or at the same
 * millisecond with other readings or another gain control (two blocks a bursty sender delivered within one millisecond).
 * The same block read again is not new, whatever status it was classified with.
 */
int dsd_app_input_level_recent_is_new(const dsd_app_input_level_recent* recent, const dsd_input_level_snapshot* level);

/** @brief Forget every reading and the identity. */
void dsd_app_input_level_recent_reset(dsd_app_input_level_recent* recent);

/**
 * @brief Observe one poll: the identity it ran under, and its live radio reading.
 *
 * A changed identity (or the first one) starts the observer over and drops this poll's reading. Otherwise a READING
 * it has not observed (dsd_app_input_level_recent_is_new()) is taken once; on a radio input (@p identity's `radio`) a
 * HOT or CLIP one that warns (dsd_input_level_warns()) becomes that status's last reading.
 *
 * @return 1 when the identity changed and the observer started over, 0 otherwise, -1 for NULL arguments.
 */
int dsd_app_input_level_recent_observe(dsd_app_input_level_recent* recent, const dsd_app_input_level_identity* identity,
                                       dsd_app_input_level_presence presence, const dsd_input_level_snapshot* level);

/**
 * @brief The recent warning at real-time monotonic @p now_ms: the most severe status measured within
 * DSD_APP_INPUT_LEVEL_RECENT_MS of it.
 *
 * @return 1 with the warning in @p out; 0 with none (@p out blank, status UNKNOWN); -1 for NULL arguments.
 */
int dsd_app_input_level_recent_get(const dsd_app_input_level_recent* recent, uint64_t now_ms,
                                   dsd_app_input_level_warning* out);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_LEVEL_VIEW_H_ */
