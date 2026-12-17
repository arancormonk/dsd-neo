// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Test seams of the stderr line state (src/platform/console_line.c). Tests only.
 */

#ifndef DSD_NEO_PLATFORM_CONSOLE_LINE_TEST_SUPPORT_H
#define DSD_NEO_PLATFORM_CONSOLE_LINE_TEST_SUPPORT_H

#include <dsd-neo/platform/console_line.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Stand-in for the fwrite() to stderr: receives each write (the separator and the message separately) under
 * the console lock and returns how many leading bytes it accepted.
 */
typedef size_t (*dsd_console_test_writer_fn)(const char* bytes, size_t len, void* ctx);

/** @brief Route every console write to @p fn (NULL: back to stderr). */
void dsd_console_test_set_writer(dsd_console_test_writer_fn fn, void* ctx);

/** @brief Make the allocation of a print of 1 KiB or more fail while @p fail is nonzero. */
void dsd_console_test_fail_allocation(int fail);

/** @brief Seed the line state. */
void dsd_console_test_set_state(dsd_console_line_state state);

/** @brief The line state now. */
dsd_console_line_state dsd_console_test_state(void);

/** @brief Whether stderr is hidden (dsd_console_hide() succeeded and no dsd_console_show() since). */
int dsd_console_test_hidden(void);

/** @brief Stop hiding and forget what was kept, writing nothing: a test's clean start. */
void dsd_console_test_reset_hidden(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_PLATFORM_CONSOLE_LINE_TEST_SUPPORT_H */
