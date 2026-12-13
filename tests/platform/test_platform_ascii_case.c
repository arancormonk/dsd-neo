// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* dsd_strcasecmp(), dsd_strncasecmp() and dsd_ascii_tolower() fold A-Z only, whatever the locale (issue #1042): under
   tr_TR, strcasecmp() leaves 'I' and 'i' apart, and every keyword with an 'I' in it stopped matching. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/posix_compat.h>
#include <locale.h>
#include <stdio.h>
#include "locale_test_support.h"

static int
check_folding(const char* where) {
    int rc = 0;

    static const struct {
        const char* a;
        const char* b;
        size_t n;
        int equal;
    } cases[] = {
        {"INPUT", "input", (size_t)-1, 1},
        {"DIRWATCH", "dirwatch", (size_t)-1, 1},
        {"Profile.Night", "PROFILE.NIGHT", (size_t)-1, 1},
        {"input", "inputs", (size_t)-1, 0},
        {"", "", (size_t)-1, 1},
        {"PULSE:IN", "pulse:", 6U, 1},
        {"pulsf", "PULSE", 5U, 0},
        {"abc", "ABD", 2U, 1},
        {"\xc4\xb0", "i", (size_t)-1, 0}, /* U+0130 is no ASCII letter: never folded to 'i' */
        {"\xc9", "\xe9", (size_t)-1, 0},  /* nor is a Latin-1 byte */
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int r = cases[i].n == (size_t)-1 ? dsd_strcasecmp(cases[i].a, cases[i].b)
                                               : dsd_strncasecmp(cases[i].a, cases[i].b, cases[i].n);
        if ((r == 0) != cases[i].equal) {
            DSD_FPRINTF(stderr, "%s: case %u compared %d\n", where, (unsigned)i, r);
            rc = 1;
        }
    }
    /* The order is the lowered bytes' order, as strcasecmp() gives in the C locale. */
    if (dsd_strcasecmp("Apple", "banana") >= 0 || dsd_strcasecmp("b", "A") <= 0 || dsd_strcasecmp("a", "") <= 0) {
        DSD_FPRINTF(stderr, "%s: wrong order\n", where);
        rc = 1;
    }
    if (dsd_ascii_tolower('I') != 'i' || dsd_ascii_tolower('z') != 'z' || dsd_ascii_tolower('@') != '@'
        || dsd_ascii_tolower(0xC9) != 0xC9 || dsd_ascii_tolower(EOF) != EOF) {
        DSD_FPRINTF(stderr, "%s: dsd_ascii_tolower folds more than A-Z\n", where);
        rc = 1;
    }
    if (dsd_ascii_toupper('i') != 'I' || dsd_ascii_toupper('Z') != 'Z' || dsd_ascii_toupper(0xE9) != 0xE9) {
        DSD_FPRINTF(stderr, "%s: dsd_ascii_toupper raises more than a-z\n", where);
        rc = 1;
    }
    /* The C locale's classes over all 256 byte values: nothing above 0x7F is a space, letter or control. */
    for (int c = 0; c < 256; c++) {
        const int space = c == ' ' || (c >= '\t' && c <= '\r');
        const int alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const int alnum = alpha || (c >= '0' && c <= '9');
        const int cntrl = c < 0x20 || c == 0x7F;
        if (!dsd_ascii_isspace(c) != !space || !dsd_ascii_isalpha(c) != !alpha || !dsd_ascii_isalnum(c) != !alnum
            || !dsd_ascii_iscntrl(c) != !cntrl) {
            DSD_FPRINTF(stderr, "%s: byte 0x%02x classed wrongly\n", where, (unsigned)c);
            rc = 1;
        }
    }
    return rc;
}

int
main(void) {
    int rc = check_folding("C locale");
    if (setlocale(LC_CTYPE, "tr_TR.UTF-8") != NULL || setlocale(LC_CTYPE, "tr_TR.utf8") != NULL
        || setlocale(LC_CTYPE, "tr_TR.ISO-8859-9") != NULL) {
        rc |= check_folding("tr_TR");
    } else {
        printf("no Turkish locale installed\n");
    }
    if (dsd_test_use_latin1_locale()) {
        rc |= check_folding("ISO 8859-1");
    } else {
        printf("no ISO 8859-1 locale installed\n");
    }
    (void)setlocale(LC_CTYPE, "C");
    return rc;
}
