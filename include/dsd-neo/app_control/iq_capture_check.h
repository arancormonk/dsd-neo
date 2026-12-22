// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a frontend's capture list may say of one dsd-neo I/Q capture (issue #940).
 *
 * A frontend lists the captures it made (`<name>.iq` and its sidecar `<name>.iq.json`, side by side) without reading
 * the I/Q code itself: this asks the replay reader, with its strict checks, what the pair is. The caller has already
 * checked the pair's place: both are regular files, no link, siblings in the folder it owns.
 */

#ifndef DSD_NEO_APP_CONTROL_IQ_CAPTURE_CHECK_H_
#define DSD_NEO_APP_CONTROL_IQ_CAPTURE_CHECK_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The most of a capture's sidecar the app reads to check it. The writer bounds no event count (a long trunked
 * session can write tens of thousands of retunes), so a larger sidecar is no sign of damage: it is unchecked, unread.
 */
#define DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES (17ULL * 1024ULL * 1024ULL)

/** @brief What a capture pair is. */
typedef enum {
    /** Finalized: a positive data_bytes, the data file holds exactly those aligned bytes, and a replay opens it. */
    DSD_APP_IQ_CAPTURE_COMPLETE = 0,
    /** Never finalized (the sidecar still says 0 bytes), or the data file and the sidecar disagree on its size. */
    DSD_APP_IQ_CAPTURE_INTERRUPTED = 1,
    /** The sidecar cannot be read or names another file, or a replay refuses the finalized pair. */
    DSD_APP_IQ_CAPTURE_MALFORMED = 2,
    /** The sidecar is a regular file larger than the bound it was inspected with: not read, so neither complete nor
        damaged as far as this check knows. */
    DSD_APP_IQ_CAPTURE_UNCHECKED = 3,
} dsd_app_iq_capture_state;

/** @brief One capture as dsd_app_iq_capture_inspect() found it. The fields after state are 0 or empty when unknown. */
typedef struct {
    dsd_app_iq_capture_state state;
    uint64_t file_bytes;      /**< the data file's size */
    uint64_t data_bytes;      /**< the sidecar's data_bytes (0 before finalization) */
    uint64_t effective_bytes; /**< whole samples a replay reads: data_bytes when complete, else the file's */
    uint32_t sample_rate_hz;
    uint32_t sample_bytes; /**< bytes per complex sample (2 cu8, 8 cf32) */
    uint64_t center_frequency_hz;
    int size_limit_reached;
    uint64_t capture_drops;
    uint64_t input_ring_drops;
    char sample_format[16];  /**< "cu8", "cf32" */
    char started_utc[64];    /**< capture_started_utc, "YYYY-MM-DDTHH:MM:SSZ" */
    char end_reason[64];     /**< capture_end_reason, empty when it ran to its stream's end */
    char source_backend[32]; /**< "rtl", "rtltcp", "airspy", "soapy" */
} dsd_app_iq_capture_info;

/**
 * @brief Classify the capture whose sidecar is @p sidecar_path and whose data file is its sibling @p data_name.
 *
 * The sidecar is read only when it holds at most @p max_sidecar_bytes (a larger regular file is unchecked, its other
 * fields left unknown), and is malformed when any object key in it is
 * "data_file" more than once (or any key is written with an escape), when that one value is not @p data_name exactly, or
 * when it describes anything but a raw dsd-neo capture. A sidecar that still says 0 bytes, or whose bytes the data file
 * does not hold exactly, is interrupted; a finalized one is complete only when the replay reader's full open, with its
 * strict event checks, takes it.
 *
 * @return 0 with @p out filled; -1 for a NULL or empty argument.
 */
int dsd_app_iq_capture_inspect(const char* sidecar_path, const char* data_name, uint64_t max_sidecar_bytes,
                               dsd_app_iq_capture_info* out);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APP_CONTROL_IQ_CAPTURE_CHECK_H_ */
