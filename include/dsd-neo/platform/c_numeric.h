// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Numbers read and written in the "C" locale, whatever LC_NUMERIC the process runs under.
 *
 * The decoder runs inside hosts that set LC_NUMERIC from the system (Qt does), where strtod() stops at a '.' and
 * printf() writes a ','. Command-line numbers, the session overrides written from them and the environment readers
 * that read those back always use a '.' (issue #1037).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief strtod() in the "C" locale: errno and @p end as strtod() sets them. When the "C" locale cannot be made or
 * entered, nothing is converted (*@p end == @p text, errno ENOMEM): never the host locale's reading. */
double dsd_strtod_c(const char* text, char** end);

/**
 * @brief @p value as "%.*g" with @p significant_digits (1..40; 17 reads back as the same double, 6 is "%g") in the "C"
 * locale, with snprintf()'s return on every platform: the length of the whole text, also for a sizing call (@p out
 * NULL, @p out_size 0) and a buffer too short for it (which gets as much as fits, NUL-terminated).
 * @return that length, or -1 (@p out "" when it has room) for a digit count outside 1..40 or when the "C" locale
 * cannot be made or entered.
 */
int dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value);

/** The "C" locale setups a test can fail (dsd_c_numeric_test_fail_setup()): reading, writing. */
#define DSD_C_NUMERIC_SETUP_READ  1
#define DSD_C_NUMERIC_SETUP_WRITE 2

#ifdef DSD_NEO_TEST_HOOKS
/* The "C" locale setups that fail from now on, DSD_C_NUMERIC_SETUP_* or'd (0 none). */
void dsd_c_numeric_test_fail_setup(int which);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_ */
