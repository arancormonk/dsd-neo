// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the library has to tell the user once (<dsd-neo/app_control/library_left.h>), on the main screen's line for
 * messages.
 *
 * A notice waits until neither the decoder nor a menu has something to show. It counts as told once it was to be read
 * for some seconds without a break: each frame drew all of it, and none came late, as after the program was stopped.
 * Else it comes again, also at the next start. All of it on the UI thread; what reads and changes the library has a
 * thread of its own, so that no menu has to wait for it.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_UI_NOTICE_H_
#define DSD_NEO_SRC_UI_TERMINAL_UI_NOTICE_H_

#include <stdint.h>

/** @brief The screen opened. Nothing comes of it unless this program works on the library and a terminal shows the
 * screen. */
void ui_notice_begin(void);

/** @brief What is to be told now; NULL for nothing. Once in each frame, before ui_notice_drawn(). */
const char* ui_notice_text(void);

/** @brief Whether this frame, at @p now_ns on dsd_realtime_mono_ns()'s clock, @p is_whole: it has drawn all of
 * ui_notice_text(), with nothing over it. */
void ui_notice_drawn(int is_whole, uint64_t now_ns);

/** @brief The screen closes: waits for the library. */
void ui_notice_end(void);

#endif /* DSD_NEO_SRC_UI_TERMINAL_UI_NOTICE_H_ */
