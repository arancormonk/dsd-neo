// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_CORE_FILE_MBE_PLAYLIST_TEST_SUPPORT_H_
#define DSD_NEO_SRC_CORE_FILE_MBE_PLAYLIST_TEST_SUPPORT_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Test seam (issue #1093); not part of any public header. The clock a playlist publishes and paces by, its sleep, and what
   the sound device has been given (dsd_audio_sink_device_frames()): NULL (the default) for the real ones. */
typedef struct {
    uint64_t (*now_ns)(void);
    void (*sleep_ns)(uint64_t ns);
    uint64_t (*device_frames)(void);
} dsd_mbe_playlist_test_clock;

void dsd_mbe_playlist_test_set_clock(dsd_mbe_playlist_test_clock clock);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_CORE_FILE_MBE_PLAYLIST_TEST_SUPPORT_H_ */
