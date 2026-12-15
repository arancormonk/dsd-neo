// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Numbers read and written in the "C" locale, whatever LC_NUMERIC the process runs under, and the class of a
 * double read from its bits, whatever floating-point mode the thread runs in.
 *
 * The decoder runs inside hosts that set LC_NUMERIC from the system (Qt does), where strtod() stops at a '.' and
 * printf() writes a ','. Command-line numbers, the session overrides written from them, the environment readers that
 * read those back and the config file's numbers always use a '.' (issue #1037).
 *
 * The "C" locale is made once. dsd_runtime_bootstrap(), dsd_runtime_check_start_argv() and dsd_parse_args() make it
 * first (dsd_c_numeric_init()) and refuse to go on, exit 1, when it cannot be made: after that the conversions below
 * cannot fail for want of it. A direct library caller that converts without them should call dsd_c_numeric_init()
 * first; otherwise the first conversion makes the locale, and if that fails every conversion fails closed:
 * dsd_strtod_c() converts nothing (*end == text, so the value is refused as no number) and dsd_format_double_c()
 * returns -1 with an empty buffer. The host locale is never used instead.
 *
 * The thread's rounding mode is part of the same contract: numbers are written as the shortest text that reads back
 * as the same double, which holds only in round-to-nearest. dsd_c_numeric_init() fails as well when the calling
 * thread runs another rounding mode (a host that set FE_DOWNWARD, say, or only SSE's MXCSR rounding control on x86), and the start stops with exit 1, once, rather
 * than refuse or change each number. A caller that changes the mode after the start is not supported.
 *
 * The implementation keeps IEEE semantics (-fno-fast-math, /fp:precise): built with fast-math, an LTO build carries
 * its "never NaN or infinite" result into the readers that refuse those values and folds their checks away.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** dsd_c_numeric_init()'s refusals. */
enum {
    DSD_C_NUMERIC_NO_LOCALE = -1, /**< the "C" locale cannot be made */
    DSD_C_NUMERIC_ROUNDING = -2,  /**< the calling thread does not round to nearest */
};

/** @brief Make the "C" numeric locale, once (idempotent and cheap after the first call), and check that the calling
 * thread rounds to nearest (where <fenv.h> can tell).
 * @return 0, or DSD_C_NUMERIC_NO_LOCALE or DSD_C_NUMERIC_ROUNDING (startup stops then). */
int dsd_c_numeric_init(void);

/** @brief The message for a refusal @p rc of dsd_c_numeric_init(), for the log or a start check's reply. */
const char* dsd_c_numeric_init_error(int rc);

/** @brief strtod() in the "C" locale: errno and @p end as strtod() sets them (see the file note for a caller that did
 * not run dsd_c_numeric_init()). */
double dsd_strtod_c(const char* text, char** end);

/**
 * @brief @p value as "%.*g" with @p significant_digits (1..40; 17 reads back as the same double, 6 is "%g") in the "C"
 * locale, with snprintf()'s return on every platform: the length of the whole text, also for a sizing call (@p out
 * NULL, @p out_size 0) and a buffer too short for it (which gets as much as fits, NUL-terminated).
 * @return that length, or -1 (@p out "" when it has room) for a digit count outside 1..40 or no "C" locale.
 */
int dsd_format_double_c(char* out, size_t out_size, int significant_digits, double value);

/** @brief @p value as "%.*f" with @p decimals (0..17) in the "C" locale, as dsd_format_double_c() returns: for
 * messages that keep a fixed number of decimals ("-12.00 dB").
 * @return the length of the whole text, or -1 (@p out "" when it has room) for decimals outside 0..17 or no "C" locale.
 */
int dsd_format_fixed_c(char* out, size_t out_size, int decimals, double value);

/**
 * @brief @p value as the shortest "%.15g".."%.17g" text that dsd_strtod_c() reads back as the same double, bit for
 * bit, checked by reading it back: in a host rounding mode other than to-nearest even 17 digits may not read back.
 * @return its length (@p out holds it, as dsd_format_double_c() fills a buffer), or -1 with @p out "" when no such
 * text exists in the thread's rounding mode, or there is no "C" locale.
 */
int dsd_format_double_round_trip_c(char* out, size_t out_size, double value);

/** @brief What a double is, read from its bits: a floating-point mode that treats subnormals as zero (x86's
 * denormals-are-zero) cannot change the answer, as it changes comparisons. */
typedef enum {
    DSD_DOUBLE_ZERO = 0,  /**< +0 or -0 */
    DSD_DOUBLE_SUBNORMAL, /**< exponent 0, significand not 0 */
    DSD_DOUBLE_NORMAL,
    DSD_DOUBLE_INFINITE,
    DSD_DOUBLE_NAN,
} dsd_double_kind;

/** @brief @p value's kind, and its sign bit in *@p negative (may be NULL; -0 and -NaN count as negative). */
dsd_double_kind dsd_double_kind_of(double value, int* negative);

/** @brief Nonzero when @p a and @p b are the same double, bit for bit (no subtraction, which flush-to-zero can make 0
 * for two different values). */
int dsd_double_same_bits(double a, double b);

#ifdef DSD_NEO_TEST_HOOKS
/* While @p fail is nonzero the "C" locale reads as one that could not be made: dsd_c_numeric_init() fails, and so does
   every conversion. */
void dsd_c_numeric_test_fail_init(int fail);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_C_NUMERIC_H_ */
