// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A single-byte locale for tests of locale-independent parsing (issue #1042): ISO 8859-1, whose isalpha() counts 0xE9
   (e acute), which an ASCII-only parser must not. Whether its isspace() counts 0xA0 (no-break space) depends on the C
   library (glibc's does not), so a test of white space there checks only that the result is the C locale's. */

#ifndef DSD_NEO_TESTS_LOCALE_TEST_SUPPORT_H
#define DSD_NEO_TESTS_LOCALE_TEST_SUPPORT_H

#include <ctype.h>
#include <locale.h>

/** Sets LC_CTYPE to an installed ISO 8859-1 locale (isalpha(0xE9) true); 0 when none is installed. */
static inline int
dsd_test_use_latin1_locale(void) {
    static const char* const k_names[] = {"en_US.ISO-8859-1", "en_US.iso88591", "de_DE.ISO-8859-1",
                                          "fr_FR.ISO-8859-1", "C.ISO-8859-1",   0};
    for (int i = 0; k_names[i] != 0; i++) {
        if (setlocale(LC_CTYPE, k_names[i]) != 0 && isalpha(0xE9)) {
            return 1;
        }
    }
    (void)setlocale(LC_CTYPE, "C");
    return 0;
}

/** Sets LC_NUMERIC to an installed locale whose decimal point is ',' (issue #1037: a host such as Qt sets one), and
 * returns its name; NULL, with LC_NUMERIC "C", when none is installed. Put back with setlocale(LC_NUMERIC, "C"). */
static inline const char*
dsd_test_use_comma_numeric_locale(void) {
    static const char* const k_names[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8", "de_DE", 0};
    for (int i = 0; k_names[i] != 0; i++) {
        if (setlocale(LC_NUMERIC, k_names[i]) != 0) {
            const struct lconv* lc = localeconv();
            if (lc != 0 && lc->decimal_point != 0 && lc->decimal_point[0] == ',') {
                return k_names[i];
            }
        }
    }
    (void)setlocale(LC_NUMERIC, "C");
    return 0;
}

#endif /* DSD_NEO_TESTS_LOCALE_TEST_SUPPORT_H */
