// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The values inside a stored text: read by the rule of stored_record.h for a value that is not of its field's
 * type, and written as the window writes them.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_STORED_JSON_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_STORED_JSON_H_

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_library {

enum class Kind {
    /** null, a number no double holds, and what is no JSON at all. */
    Nothing,
    Flag,
    /** A number without a fraction, however it was written, that 64 bits hold. */
    Whole,
    Real,
    String,
    List,
    Object
};

/** One value; what its kind does not have is empty. */
struct Value {
    Kind kind = Kind::Nothing;
    bool flag = false;
    std::int64_t whole = 0;
    double real = 0.0;
    Text text;
};

Value value_of(const Json& json);

/** @brief The value of field @p key, Nothing when it is left out. */
Value value_in(const Fields& fields, const char16_t* key);

/** @brief The members of an object; none for any other value. */
Fields members_of(const Json& json);

/** @brief The elements of a list; none for any other value. */
std::vector<Json> elements_of(const Json& json);

/** @brief The object in the @p size bytes at @p text, which came from outside, in @p out; false when it is none, or holds
 * a number anywhere that no double can hold, for which the window refuses all of it. */
bool parse_object(const char* text, std::size_t size, Fields* out);

/** @brief The same for a list. */
bool parse_list(const char* text, std::size_t size, std::vector<Json>* out);

/* The readings. Each leaves *out alone and returns false when there is none. */

/** @brief A text as it is, a number or yes/no as it is written, anything else as empty. */
Text text_of(const Value& value);
bool int64_of(const Value& value, std::int64_t* out);
bool int_of(const Value& value, int* out);
bool real_of(const Value& value, double* out);
bool flag_of(const Value& value);
OptionalInt optional_int(const Value& value);

Json text_json(const Text& text);

/** @brief The same of a literal, with the length that it has. Of a text made of it the compiler knows none, and GCC 15 warns
 * of an overlong read when it links. */
template <std::size_t Size>
Json
text_json(const char16_t (&text)[Size]) {
    return text_json(Text(text, Size - 1));
}

Json whole_json(std::int64_t value);
Json real_json(double value);
Json flag_json(bool value);
Json object_json(const Fields& members);
Json list_json(const std::vector<Json>& elements);

/** @brief @p text as a UUID in lower case without braces; empty when it is none or all zero. As the window takes one:
 * with a brace before it or not, and with anything after it. */
Text canonical_uuid(const Text& text);

/** @brief Whether @p text, without the white space around it, has no character but decimal digits. */
bool only_digits(const Text& text);

/** @brief Whether two numbers are equal, which a warning keeps '==' from asking. */
inline bool
same_real(double a, double b) {
    return !(a < b) && !(b < a);
}

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_STORED_JSON_H_ */
