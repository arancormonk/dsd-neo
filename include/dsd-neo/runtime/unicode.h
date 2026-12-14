// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Unicode/ASCII fallback utilities for terminal output.
 */

#ifndef DSD_NEO_UNICODE_H
#define DSD_NEO_UNICODE_H

#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/console_line.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Return 1 if UTF-8 output is likely supported, else 0 (cached). */
int dsd_unicode_supported(void);

/**
 * @brief Print one Unicode scalar value without fprintf("%lc").
 *
 * UTF-8 output encodes the value itself (U+FFFD for anything that is not a scalar value); the
 * ASCII fallback keeps the historical best effort of the printable low byte, else '?'. Radio
 * text must come through here: %lc hands the C runtime a UTF-16 unit it may be unable to
 * encode, and the Windows UCRT turns that into an unbounded write of the stack (issue #358).
 */
static inline void
dsd_unicode_fput_scalar(uint32_t scalar, FILE* stream) {
    if (stream == NULL) {
        return;
    }
    if (dsd_unicode_supported()) {
        char utf8[DSD_UTF8_MAX_BYTES + 1];
        // Written by length, not as a string: U+0000 encodes to one NUL byte, which fputs()
        // would silently drop while the ASCII fallback below still prints something.
        const size_t n = dsd_utf8_encode_scalar(scalar, utf8, sizeof utf8);
        if (n > 0U) {
            // stderr's line state follows the bytes (console_line.h): U+000A closes the line.
            if (stream == stderr) {
                (void)dsd_console_write(DSD_CONSOLE_CONTINUATION, utf8, n);
            } else {
                (void)fwrite(utf8, 1U, n, stream);
            }
        }
        return;
    }
    const unsigned char lo = (unsigned char)(scalar & 0xFFU);
    const char c = (char)((lo >= 0x20U && lo < 0x7FU) ? lo : (unsigned char)'?');
    if (stream == stderr) {
        (void)dsd_console_write(DSD_CONSOLE_CONTINUATION, &c, 1U);
    } else {
        (void)fputc((unsigned char)c, stream);
    }
}

/**
 * @brief Best-effort initialization to make UTF-8 output usable.
 *
 * Attempts to select a UTF-8 locale (LC_CTYPE) and, on native Windows, set the
 * console code page to UTF-8. Safe to call multiple times. On Windows the first
 * call that switches the console registers dsd_unicode_restore_console() with
 * atexit(), so the shell gets its own code pages back when the process exits.
 */
void dsd_unicode_init_locale(void);

/**
 * @brief Put back the console code pages dsd_unicode_init_locale() replaced.
 *
 * Native Windows only; a no-op elsewhere, and once the code pages are restored.
 * Runs at exit on its own; call it earlier only to hand the console back sooner.
 */
void dsd_unicode_restore_console(void);

/** @brief Convenience helper to pick Unicode or ASCII string based on support. */
const char* dsd_unicode_or_ascii(const char* unicode_str, const char* ascii_str);

/**
 * @brief Return 1 when dense UI glyphs such as block meters are safe to use.
 *
 * This is intentionally stricter than dsd_unicode_supported(): a terminal may
 * accept UTF-8 or wide-character output while its active console font still
 * cannot render block glyphs.
 */
int dsd_unicode_block_glyphs_supported(void);

/** @brief Degree glyph string with ASCII fallback ("\xC2\xB0" vs " deg"). */
const char* dsd_degrees_glyph(void);

/**
 * @brief Convert a UTF-8 string to ASCII-safe form in out buffer.
 * @return Pointer to out buffer.
 */
char* dsd_ascii_fallback(const char* in, char* out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_UNICODE_H */
