// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "text_rules.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/c_numeric.h>
#include <limits>

namespace dsd_session {

namespace {

constexpr char16_t kReplacement = DSD_UNICODE_REPLACEMENT;

bool
is_ascii_blank(char16_t unit) {
    return unit == u' ' || (unit >= u'\t' && unit <= u'\r');
}

bool
is_digit(char16_t unit) {
    return unit >= u'0' && unit <= u'9';
}

/* How many units the character at @p at takes: 2 for a surrogate pair, 0 for half of one alone. */
std::size_t
character_units(const Text& text, std::size_t at) {
    if (dsd_utf16_is_high_surrogate(text[at]) != 0) {
        return at + 1 < text.size() && dsd_utf16_is_low_surrogate(text[at + 1]) != 0 ? 2 : 0;
    }
    return dsd_utf16_is_low_surrogate(text[at]) != 0 ? 0 : 1;
}

std::size_t
skip_ascii_blanks(const Text& text, std::size_t at) {
    while (at < text.size() && is_ascii_blank(text[at])) {
        ++at;
    }
    return at;
}

std::size_t
skip_digits(const Text& text, std::size_t at) {
    while (at < text.size() && is_digit(text[at])) {
        ++at;
    }
    return at;
}

std::size_t
skip_sign(const Text& text, std::size_t at) {
    return at < text.size() && (text[at] == u'+' || text[at] == u'-') ? at + 1 : at;
}

/* Whether @p text from @p at on is nothing, or an exponent and nothing after it. */
bool
ends_in_exponent(const Text& text, std::size_t at) {
    if (at == text.size()) {
        return true;
    }
    if (text[at] != u'e' && text[at] != u'E') {
        return false;
    }
    const std::size_t digits = skip_sign(text, at + 1);
    return digits < text.size() && skip_digits(text, digits) == text.size();
}

Text
written(int value, unsigned base) {
    const std::int64_t wide = value;
    std::uint64_t rest = static_cast<std::uint64_t>(wide < 0 ? -wide : wide);
    Text digits;
    do {
        digits += u"0123456789abcdef"[rest % base];
        rest /= base;
    } while (rest != 0);
    if (value < 0) {
        digits += u'-';
    }
    std::reverse(digits.begin(), digits.end());
    return digits;
}

} // namespace

bool
is_blank(char16_t unit) {
    return is_ascii_blank(unit) || unit == 0x85 || unit == 0xA0 || unit == 0x1680 || (unit >= 0x2000 && unit <= 0x200A)
           || unit == 0x2028 || unit == 0x2029 || unit == 0x202F || unit == 0x205F || unit == 0x3000;
}

Text
trim(const Text& text) {
    const auto begin = std::find_if_not(text.begin(), text.end(), is_blank);
    const auto end = std::find_if_not(text.rbegin(), Text::const_reverse_iterator(begin), is_blank).base();
    return Text(begin, end);
}

Text
simplify(const Text& text) {
    Text out;
    out.reserve(text.size());
    for (const char16_t unit : trim(text)) {
        if (!is_blank(unit)) {
            out += unit;
        } else if (out.back() != u' ') {
            out += u' ';
        }
    }
    return out;
}

bool
has_lone_surrogate(const Text& text) {
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t units = character_units(text, at);
        if (units == 0) {
            return true;
        }
        at += units;
    }
    return false;
}

std::vector<Text>
words(const Text& text) {
    if (has_lone_surrogate(text)) {
        return {text};
    }
    std::vector<Text> out;
    auto at = text.begin();
    while ((at = std::find_if_not(at, text.end(), is_ascii_blank)) != text.end()) {
        const auto end = std::find_if(at, text.end(), is_ascii_blank);
        out.emplace_back(at, end);
        at = end;
    }
    return out;
}

Text
typed_text(const Text& text) {
    Text out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t units = character_units(text, at);
        if (units == 0) {
            out += kReplacement;
            ++at;
        } else {
            out.append(text, at, units);
            at += units;
        }
    }
    return out;
}

std::vector<Text>
typed_words(const Text& text) {
    return words(trim(typed_text(text)));
}

std::string
c_text(const Text& text) {
    std::string out;
    out.reserve(text.size());
    append_c_text(text, &out);
    return out;
}

void
append_c_text(const Text& text, std::string* out) {
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t units = character_units(text, at);
        if (units == 0) {
            ++at; /* left out */
            continue;
        }
        const std::uint32_t scalar =
            units == 2 ? 0x10000U + ((text[at] - 0xD800U) << 10) + (text[at + 1] - 0xDC00U) : text[at];
        char bytes[DSD_UTF8_MAX_BYTES + 1];
        out->append(bytes, dsd_utf8_encode_scalar(scalar, bytes, sizeof bytes));
        at += units;
    }
}

Text
from_c_text(const std::string& bytes) {
    Text out;
    out.reserve(bytes.size());
    std::size_t at = bytes.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (at < bytes.size()) {
        const std::size_t length = dsd_utf8_sequence_len(bytes.data() + at, bytes.size() - at);
        if (length == 0) {
            out += kReplacement;
            ++at;
            continue;
        }
        /* The lead byte holds 7, 5, 4 or 3 bits, each byte after it 6. */
        const std::uint32_t lead = static_cast<unsigned char>(bytes[at]);
        std::uint32_t scalar = length == 1 ? lead : lead & (0x7FU >> length);
        for (std::size_t i = 1; i < length; ++i) {
            scalar = (scalar << 6) | (static_cast<unsigned char>(bytes[at + i]) & 0x3FU);
        }
        if (scalar >= 0x10000U) {
            out += static_cast<char16_t>(0xD800U + ((scalar - 0x10000U) >> 10));
            out += static_cast<char16_t>(0xDC00U + ((scalar - 0x10000U) & 0x3FFU));
        } else {
            out += static_cast<char16_t>(scalar);
        }
        at += length;
    }
    return out;
}

bool
parse_int64(const Text& text, std::int64_t* value) {
    const std::size_t sign = skip_ascii_blanks(text, 0);
    const std::size_t begin = skip_sign(text, sign);
    const std::size_t end = skip_digits(text, begin);
    const std::size_t rest = skip_ascii_blanks(text, end);
    if (end == begin || (rest < text.size() && text[rest] != u'\0')) {
        return false;
    }
    const std::string digits = c_text(text.substr(sign, end - sign));
    char* end_read = nullptr;
    errno = 0;
    const long long read = std::strtoll(digits.c_str(), &end_read, 10);
    if (errno != 0 || end_read != digits.c_str() + digits.size()) {
        return false;
    }
    *value = read;
    return true;
}

bool
parse_int(const Text& text, int* value) {
    std::int64_t wide = 0;
    if (!parse_int64(text, &wide) || wide < std::numeric_limits<int>::min() || wide > std::numeric_limits<int>::max()) {
        return false;
    }
    *value = static_cast<int>(wide);
    return true;
}

bool
parse_real(const Text& text, double* value) {
    const Text shape = trim(text);
    const std::size_t begin = skip_sign(shape, 0);
    std::size_t end = skip_digits(shape, begin);
    std::size_t digits = end - begin;
    if (end < shape.size() && shape[end] == u'.') {
        const std::size_t fraction = end + 1;
        end = skip_digits(shape, fraction);
        digits += end - fraction;
    }
    if (digits == 0 || !ends_in_exponent(shape, end)) {
        return false;
    }
    /* Only digits, signs, '.' and 'e' by now; a '.' sorts before '0'. */
    const auto mantissa = shape.begin() + static_cast<std::ptrdiff_t>(begin);
    const bool nonzero = std::any_of(mantissa, shape.begin() + static_cast<std::ptrdiff_t>(end),
                                     [](char16_t unit) { return unit > u'0'; });
    const std::string bytes = c_text(shape);
    char* end_read = nullptr;
    const double read = dsd_strtod_c(bytes.c_str(), &end_read);
    const dsd_double_kind kind = dsd_double_kind_of(read, nullptr);
    /* It reads nothing when the C locale is not to be had. */
    if (end_read != bytes.c_str() + bytes.size() || kind == DSD_DOUBLE_INFINITE
        || (kind == DSD_DOUBLE_ZERO && nonzero)) {
        return false;
    }
    *value = read;
    return true;
}

Text
tenths(double seconds) {
    int whole = static_cast<int>(seconds);
    const double fraction = seconds - whole;
    int tenth = 0;
    /* In whole units of 2^-57, which hold every double from 2^-5 up exactly, so nothing is rounded before the one
       rounding here. Anything smaller is below half of a tenth. */
    if (fraction >= 0.03125) {
        const auto units = static_cast<std::uint64_t>(std::ldexp(fraction, 57));
        tenth = static_cast<int>((units * 10U + (std::uint64_t{1} << 56)) >> 57);
    }
    if (tenth == 10) {
        ++whole;
        tenth = 0;
    }
    return number(whole) + u'.' + number(tenth);
}

Text
number(int value) {
    return written(value, 10);
}

Text
hex_number(int value) {
    return written(value, 16);
}

Text
upper_ascii(const Text& text) {
    Text out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](char16_t unit) {
        return unit >= u'a' && unit <= u'z' ? static_cast<char16_t>(unit - u'a' + u'A') : unit;
    });
    return out;
}

Text
lower_ascii(const Text& text) {
    Text out = text;
    std::transform(out.begin(), out.end(), out.begin(), [](char16_t unit) {
        return unit >= u'A' && unit <= u'Z' ? static_cast<char16_t>(unit - u'A' + u'a') : unit;
    });
    return out;
}

} // namespace dsd_session
