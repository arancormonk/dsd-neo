// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One piece of work at a time beside the thread that draws, for what waits for the disk or another program.
 *
 * A job owns all it needs: it runs on a thread of its own, reads no option, state or widget, and hands what came of it
 * back to the UI thread. While one runs, menu_core.c takes every key for it, so nothing else begins and the answer
 * meets the screen it was asked on. All functions are the UI thread's.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed. It names no curses type.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_UI_JOB_H_
#define DSD_NEO_SRC_UI_TERMINAL_UI_JOB_H_

/** What becomes of a job: first @c run, then @c done or @c drop. */
typedef struct {
    void (*run)(void* job);  /**< on the job's thread; bounded waits only, for the terminal's end waits for it */
    void (*done)(void* job); /**< on the UI thread, which owns the job from there on; it may start another one */
    void (*drop)(void* job); /**< in place of @c done when the terminal closed meanwhile: frees the job */
} UiJobKind;

/** @brief Start @p job. @return 0; -1 when it did not start, or another one runs: @p job stays the caller's. */
int ui_job_start(const UiJobKind* kind, void* job);

/** @brief Whether a job runs, or has run and waits for ui_job_tick(). */
int ui_job_active(void);

/** @brief Each frame: hand over a job that has run. */
void ui_job_tick(void);

/** @brief On the job's thread: a command goes to the decoder now, so what the decoder says from here on is its answer. */
void ui_job_sends(void);

/** @brief The status line shows a new message of the decoder. */
void ui_job_decoder_spoke(void);

/** @brief In @c done: whether the decoder has said something since the job's command went. Then it is on the status line
 * and says more than the job can: that is not written over. */
int ui_job_was_answered(void);

/** @brief Wait for the job that runs, if one does, and drop it. */
void ui_job_shutdown(void);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Have the next start fail. */
void ui_job_fail_next_start_for_test(void);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_UI_JOB_H_ */
