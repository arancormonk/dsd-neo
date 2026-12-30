// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief How a session plan reads and writes text: the rules the window's start has always had from Qt, without Qt.
 *
 * UI_QT_SESSION_INPUT holds each of these to the Qt function it names.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_SESSION_TEXT_RULES_H_
#define DSD_NEO_SRC_APP_CONTROL_SESSION_TEXT_RULES_H_

#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <string>
#include <vector>

namespace dsd_session {

/** @brief Whether @p unit is white space, Unicode's blanks included (QChar::isSpace()). */
bool is_blank(char16_t unit);

/** @brief @p text without the white space around it, Unicode's blanks included (QString::trimmed()). */
Text trim(const Text& text);

/** @brief @p text without the white space around it, and one space for each run of it inside (QString::simplified()). */
Text simplify(const Text& text);

/** @brief Whether @p text holds half of a surrogate pair alone. A regular expression of Qt's finds nothing in such a
 * text. */
bool has_lone_surrogate(const Text& text);

/** @brief The words of @p text, parted by ASCII white space alone: a no-break space is part of a word. A text with half
 * of a surrogate pair in it comes back whole, as Qt's split on "\s+" leaves it. */
std::vector<Text> words(const Text& text);

/** @brief A typed field as the decoder receives it: each half of a surrogate pair alone becomes U+FFFD. */
Text typed_text(const Text& text);

/** @brief The words a decode flag, or an extra-options field read alone, puts into an argv: typed_text(), trimmed, then
 * split. */
std::vector<Text> typed_words(const Text& text);

/** @brief @p text as the UTF-8 a C function gets (QString::toUtf8()): half of a surrogate pair alone is left out. */
std::string c_text(const Text& text);

/** @brief c_text() at the end of @p out, which takes at most three bytes for each unit of @p text. */
void append_c_text(const Text& text, std::string* out);

/** @brief The text of a C function's UTF-8 @p bytes (QString::fromUtf8()): one leading U+FEFF is dropped, and a byte that
 * is no UTF-8 becomes U+FFFD. */
Text from_c_text(const std::string& bytes);

/** @brief Whether @p text is a whole number (QString::toLongLong()), stored in @p value when it is: a sign, then decimal
 * digits, ASCII blanks around them. A NUL after the digits ends the text. */
bool parse_int64(const Text& text, std::int64_t* value);

/** @brief parse_int64() for a number within int (QString::toInt()). */
bool parse_int(const Text& text, int* value);

/** @brief Whether @p text is a finite number (QString::toDouble()), stored in @p value when it is: trimmed, with a '.'
 * and an exponent if any, no hexadecimal. A number too small to be told from zero is none. */
bool parse_real(const Text& text, double* value);

/** @brief @p seconds, from 0 to 30, with one decimal (QString::number(seconds, 'f', 1)): the nearest tenth of the exact
 * value, which printf() does not give on every platform, half of one going up. */
Text tenths(double seconds);

/** @brief @p value in decimal (QString::number(value)). */
Text number(int value);

/** @brief @p value in hexadecimal, lower case (QString::number(value, 16)). */
Text hex_number(int value);

/** @brief @p text with a-z in upper case and everything else as it is. */
Text upper_ascii(const Text& text);

/** @brief @p text with A-Z in lower case and everything else as it is. */
Text lower_ascii(const Text& text);

} // namespace dsd_session

#endif /* DSD_NEO_SRC_APP_CONTROL_SESSION_TEXT_RULES_H_ */
