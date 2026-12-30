// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The session plan's text rules, by fixed examples. UI_QT_SESSION_INPUT holds them to Qt's own answers.
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <limits>
#include <string>
#include <vector>

#include "text_rules.h"

namespace {

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "session text assertion failed at line %d\n", line);
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

using dsd_session::Text;
using Words = std::vector<Text>;

constexpr char16_t kHigh = 0xD83D;
constexpr char16_t kLow = 0xDE00;

void
test_blanks_and_words() {
    using dsd_session::trim;
    using dsd_session::typed_text;
    using dsd_session::typed_words;
    using dsd_session::words;
    check(trim(u"").empty());
    check(trim(u" \t\u00A0\u3000 ").empty());
    check(trim(u"\u2003 a b\u00A0") == u"a b");
    check(trim(u"\uFEFFa") == u"\uFEFFa");
    check(dsd_session::simplify(u" \u3000-ft \t\u00A0 -^\n") == u"-ft -^" && dsd_session::simplify(u" \n").empty());

    check(words(u"").empty());
    check(words(u" \v ").empty());
    check((words(u" -fs  -mc\t-e\n") == Words{u"-fs", u"-mc", u"-e"}));
    check((words(u"a\u00A0b\u0085c") == Words{u"a\u00A0b\u0085c"}));

    const Text half = Text(u"a ") + kHigh + u" b";
    check(words(half) == Words{half});
    check(typed_text(half) == u"a \uFFFD b");
    check(typed_text(Text{kLow, kHigh, kLow, kHigh}) == (Text{0xFFFD, kHigh, kLow, 0xFFFD}));
    check((typed_words(u"\u00A0" + half + u"\u2009") == Words{u"a", u"\uFFFD", u"b"}));
}

void
test_c_text() {
    using dsd_session::c_text;
    using dsd_session::from_c_text;
    check(c_text(u"").empty());
    check(c_text(Text{u'a', 0xE9, 0x20AC, kHigh, kLow}) == "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80");
    check(c_text(Text{kHigh, u'x', kLow}) == "x");
    check(c_text(Text(1, u'\0')) == std::string(1, '\0'));

    check(from_c_text("a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80") == (Text{u'a', 0xE9, 0x20AC, kHigh, kLow}));
    check(from_c_text("\xEF\xBB\xBF").empty());
    check(from_c_text("\xEF\xBB\xBF\xEF\xBB\xBFx") == u"\uFEFFx");
    check(from_c_text("x\xEF\xBB\xBF") == u"x\uFEFF");
    check(from_c_text("a\xC3") == u"a\uFFFD");
}

/* What parse_int64() stores for @p text, or @p none. */
std::int64_t
int64_or(const Text& text, std::int64_t none) {
    std::int64_t value = none;
    check(dsd_session::parse_int64(text, &value) || value == none);
    return value;
}

int
int_or(const Text& text, int none) {
    int value = none;
    check(dsd_session::parse_int(text, &value) || value == none);
    return value;
}

void
test_whole_numbers() {
    check(int64_or(u"0", 7) == 0);
    check(int64_or(u" +0012\n", 7) == 12);
    check(int64_or(u"-9223372036854775808", 7) == std::numeric_limits<std::int64_t>::min());
    check(int64_or(u"9223372036854775807", 7) == std::numeric_limits<std::int64_t>::max());
    check(int64_or(Text(u"12\0x", 4), 7) == 12);
    for (const char16_t* text :
         {u"", u" ", u"-", u"+-1", u"- 1", u"1 2", u"5.0", u"1e3", u"0x10", u"\u00A05", u"\u0665",
          u"9223372036854775808", u"-9223372036854775809", u"99999999999999999999999"}) {
        check(int64_or(text, 7) == 7);
    }
    check(int_or(u"2147483647", 7) == std::numeric_limits<int>::max());
    check(int_or(u"-2147483648", 7) == std::numeric_limits<int>::min());
    check(int_or(u"2147483648", 7) == 7);
    check(int_or(u"4294967297", 7) == 7);
}

/* Whether parse_real() reads @p text as exactly @p expected. */
bool
reads_as(const Text& text, double expected) {
    double value = 77.0;
    return dsd_session::parse_real(text, &value) && dsd_double_same_bits(value, expected) != 0;
}

void
test_real_numbers() {
    check(reads_as(u"2.5", 2.5));
    check(reads_as(u"\u00A0+2.\u2003", 2.0));
    check(reads_as(u"-.5E+1", -5.0));
    check(reads_as(u"851.0125", 851.0125));
    check(reads_as(u"0e999", 0.0));
    check(reads_as(u"5e-324", std::numeric_limits<double>::denorm_min()));
    for (const char16_t* text : {u"", u".", u"-", u"e5", u"1e", u"1e+", u"1,5", u"1.2.3", u"0x10", u"1 2", u"inf",
                                 u"nan", u"1e400", u"1e-400", u"1.5M"}) {
        double value = 77.0;
        check(!dsd_session::parse_real(text, &value) && dsd_double_same_bits(value, 77.0) != 0);
    }
    double value = 77.0;
    check(!dsd_session::parse_real(Text(u"1\0", 2), &value));
    /* With no C locale to read by, nothing is read: not a zero. */
    dsd_c_numeric_test_fail_init(1);
    check(!dsd_session::parse_real(u"0", &value) && !dsd_session::parse_real(u"1.5", &value));
    dsd_c_numeric_test_fail_init(0);
}

void
test_written_numbers() {
    using dsd_session::hex_number;
    using dsd_session::number;
    using dsd_session::tenths;
    check(tenths(0.0) == u"0.0");
    check(tenths(2.0) == u"2.0");
    check(tenths(0.04) == u"0.0");
    /* 0.25 and 0.75 are held exactly, so half of a tenth goes up; 0.15 and 0.35 are held just below it. */
    check(tenths(0.25) == u"0.3");
    check(tenths(0.75) == u"0.8");
    check(tenths(0.15) == u"0.1");
    check(tenths(0.35) == u"0.3");
    check(tenths(9.96) == u"10.0");
    check(tenths(30.0) == u"30.0");

    check(number(0) == u"0");
    check(number(-120) == u"-120");
    check(number(std::numeric_limits<int>::min()) == u"-2147483648");
    check(hex_number(0) == u"0");
    check(hex_number(0xAB9) == u"ab9");
}

void
test_case() {
    check(dsd_session::upper_ascii(u"az-\u00E9\uFB00") == u"AZ-\u00E9\uFB00");
    check(dsd_session::lower_ascii(u"AZ@[\u00C9") == u"az@[\u00C9");
}

} // namespace

int
main() {
    test_blanks_and_words();
    test_c_text();
    test_whole_numbers();
    test_real_numbers();
    test_written_numbers();
    test_case();
    (void)std::printf("session text rules hold\n");
    return 0;
}
