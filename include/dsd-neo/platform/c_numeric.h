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

/** @brief strtod() in the "C" locale: errno and @p end as strtod() sets them. */
double dsd_strtod_c(const char* text, char** end);

/** @brief @p value as "%.*g" with @p significant_digits (17 reads back as the same double; 6 is "%g") in the "C"
 * locale. @return as snprintf(); @p out is always NUL-terminated when @p out_size > 0. */
int dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_ */
