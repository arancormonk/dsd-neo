// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "stored_json.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/json.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/c_numeric.h>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"

namespace dsd_library {

void
wipe_storage(void* storage, std::size_t size) noexcept {
    DSD_SECURE_ZERO(storage, size);
}

namespace {

/* What a store's file may hold. */
constexpr dsd_json_limits kLimits = {std::size_t{16} * 1024 * 1024, 1000000, DSD_JSON_MAX_DEPTH};
/* A text that was accepted once may be read again, whatever its values have become since. */
constexpr dsd_json_limits kNoLimits = {std::numeric_limits<std::size_t>::max(), std::numeric_limits<std::size_t>::max(),
                                       std::numeric_limits<int>::max()};

/* 2^63, the first number above what 64 bits hold. */
constexpr double kWholeEnd = 9223372036854775808.0;

using Units = std::vector<char16_t, WipingAllocator<char16_t>>;

enum class Origin {
    /* What a file or another program holds. */
    Outside,
    /* A Json, which this wrote. */
    Stored
};

/* The values of one text, which has to outlive it. Too little memory is std::bad_alloc, as for all else here. */
class Scan {
  public:
    Scan(const char* text, std::size_t size, Origin origin) : m_text(text), m_origin(origin) {
        (void)dsd_json_scan(text, size, origin == Origin::Outside ? &kLimits : &kNoLimits, &m_root, &m_error);
        if (m_error.code == DSD_JSON_SCAN_MEMORY) {
            throw std::bad_alloc();
        }
    }

    ~Scan() { dsd_json_scan_free(m_root); }

    Scan(const Scan&) = delete;
    Scan& operator=(const Scan&) = delete;

    const char*
    text() const {
        return m_text;
    }

    Origin
    origin() const {
        return m_origin;
    }

    /* Null when the text is no JSON. */
    const dsd_json_span_node*
    root() const {
        return m_root;
    }

    bool
    over_limit() const {
        return m_error.code == DSD_JSON_SCAN_LIMIT;
    }

  private:
    const char* m_text;
    Origin m_origin;
    dsd_json_span_node* m_root = nullptr;
    dsd_json_scan_error m_error = {DSD_JSON_SCAN_OK, 0, ""};
};

/* ---- Texts ---- */

unsigned
hex_value(char digit) {
    if (digit <= '9') {
        return static_cast<unsigned>(digit - '0');
    }
    return (static_cast<unsigned>(digit) | 0x20U) - 'a' + 10U;
}

/* How long the escape at @p at is; 0 when @p left bytes do not hold it. */
std::size_t
escape_length(const char* at, std::size_t left) {
    const std::size_t length = left >= 2 && at[1] == 'u' ? 6 : 2;
    return length <= left ? length : 0;
}

/* The unit that the escape at @p at stands for. */
char16_t
escaped_unit(const char* at) {
    switch (at[1]) {
        case 'b': return u'\b';
        case 'f': return u'\f';
        case 'n': return u'\n';
        case 'r': return u'\r';
        case 't': return u'\t';
        case 'u': break;
        default: return static_cast<char16_t>(at[1]);
    }
    unsigned unit = 0;
    for (int i = 2; i < 6; ++i) {
        unit = unit * 16U + hex_value(at[i]);
    }
    return static_cast<char16_t>(unit);
}

/* The character of @p length bytes at @p at, 2 to 4 of them, as two units past U+FFFF. */
void
append_character(const char* at, std::size_t length, Units* out) {
    const unsigned lead = static_cast<unsigned char>(*at);
    unsigned scalar = lead & (0x7FU >> length);
    for (std::size_t i = 1; i < length; ++i) {
        scalar = (scalar << 6) | (static_cast<unsigned char>(at[i]) & 0x3FU);
    }
    if (scalar >= 0x10000U) {
        out->push_back(static_cast<char16_t>(0xD800U + ((scalar - 0x10000U) >> 10)));
        scalar = 0xDC00U + ((scalar - 0x10000U) & 0x3FFU);
    }
    out->push_back(static_cast<char16_t>(scalar));
}

/* The first of @p at to @p end that is no plain ASCII character of a JSON text. */
const char*
plain_end(const char* at, const char* end) {
    return std::find_if(at, end, [](char c) { return static_cast<signed char>(c) < 0x20 || c == '"' || c == '\\'; });
}

/* What stands from @p at to @p end, between the quotes of a text. */
Units
decoded(const char* at, const char* end, Origin origin) {
    Units out;
    out.reserve(static_cast<std::size_t>(end - at));
    /* The window's reader takes a text without an escape as UTF-8 and drops a byte order mark at its start. So a mark
       that came as an escape stays until it is read from the file again, where it is one no more. */
    if (origin == Origin::Outside && end - at >= 3 && std::memcmp(at, "\xEF\xBB\xBF", 3) == 0
        && std::find(at, end, '\\') == end) {
        at += 3;
    }
    while (at < end) {
        const char* const plain = plain_end(at, end);
        out.insert(out.end(), at, plain);
        at = plain;
        if (at == end) {
            break;
        }
        const std::size_t left = static_cast<std::size_t>(end - at);
        const std::size_t length = *at == '\\' ? escape_length(at, left) : dsd_utf8_sequence_len(at, left);
        if (length == 0) {
            break; /* not a text that a scan has passed */
        }
        if (*at == '\\') {
            out.push_back(escaped_unit(at));
        } else {
            append_character(at, length, &out);
        }
        at += length;
    }
    return out;
}

/* The same as a text of its own, which is not wiped. */
Text
decoded_text(const char* at, const char* end, Origin origin) {
    if (plain_end(at, end) == end) {
        return Text(at, end);
    }
    const Units units = decoded(at, end, origin);
    return Text(units.begin(), units.end());
}

void
append(const std::string& text, Json* out) {
    out->insert(out->end(), text.begin(), text.end());
}

void
append_unit_escape(char16_t unit, Json* out) {
    append("\\u", out);
    for (int shift = 12; shift >= 0; shift -= 4) {
        out->push_back("0123456789abcdef"[(static_cast<unsigned>(unit) >> shift) & 0xFU]);
    }
}

/* '"', '\' or a control character. */
void
append_ascii_escape(char16_t unit, Json* out) {
    static const char kShort[] = "\"\"\\\\\bb\ff\nn\rr\tt";
    for (std::size_t i = 0; i + 1 < sizeof kShort; i += 2) {
        if (unit == static_cast<char16_t>(kShort[i])) {
            out->push_back('\\');
            out->push_back(kShort[i + 1]);
            return;
        }
    }
    append_unit_escape(unit, out);
}

void
append_text(const char16_t* units, std::size_t count, Json* out) {
    out->push_back('"');
    std::size_t at = 0;
    while (at < count) {
        const char16_t unit = units[at++];
        if (unit < 0x20 || unit == u'"' || unit == u'\\') {
            append_ascii_escape(unit, out);
            continue;
        }
        if (unit < 0x80) {
            out->push_back(static_cast<char>(unit));
            continue;
        }
        std::uint32_t scalar = unit;
        if (dsd_utf16_is_high_surrogate(unit) != 0 && at < count && dsd_utf16_is_low_surrogate(units[at]) != 0) {
            scalar = 0x10000U + ((scalar - 0xD800U) << 10) + (units[at++] - 0xDC00U);
        } else if (dsd_utf16_is_high_surrogate(unit) != 0 || dsd_utf16_is_low_surrogate(unit) != 0) {
            append_unit_escape(unit, out);
            continue;
        }
        char bytes[DSD_UTF8_MAX_BYTES + 1];
        out->insert(out->end(), bytes, bytes + dsd_utf8_encode_scalar(scalar, bytes, sizeof bytes));
    }
    out->push_back('"');
}

/* ---- Numbers ---- */

/* Whether 64 bits hold @p value. A subnormal one can compare equal to 0. */
bool
is_whole(double value) {
    return value >= -kWholeEnd && value < kWholeEnd && same_real(value, std::trunc(value))
           && dsd_double_kind_of(value, nullptr) != DSD_DOUBLE_SUBNORMAL;
}

/* The number @p start to @p end in @p out: whole when it has no fraction and 64 bits hold it, whatever its spelling.
   Nothing when it is beyond a double or too small to tell from zero. */
void
read_number(const char* start, const char* end, Value* out) {
    /* Nearly every number is a short row of digits, which cannot overflow. */
    if (end - start <= 18 && std::all_of(start, end, [](char c) { return c >= '0' && c <= '9'; })) {
        out->kind = Kind::Whole;
        out->whole = std::accumulate(start, end, std::int64_t{0},
                                     [](std::int64_t sum, char digit) { return sum * 10 + (digit - '0'); });
        return;
    }
    const Text literal(start, end);
    if (dsd_session::parse_int64(literal, &out->whole)) {
        out->kind = Kind::Whole;
        return;
    }
    double real = 0.0;
    if (!dsd_session::parse_real(literal, &real)) {
        return;
    }
    if (is_whole(real)) {
        out->kind = Kind::Whole;
        out->whole = static_cast<std::int64_t>(real);
        return;
    }
    out->kind = Kind::Real;
    out->real = real;
}

/* @p value in digits that read back as it, printf()'s way; empty when there are none. */
std::string
round_trip_text(double value) {
    char text[40];
    if (dsd_double_kind_of(value, nullptr) != DSD_DOUBLE_SUBNORMAL) {
        const int length = dsd_format_double_round_trip_c(text, sizeof text, value);
        return std::string(text, length > 0 ? static_cast<std::size_t>(length) : 0);
    }
    /* That refuses a subnormal number where reading one reports an underflow, and gives it more digits than it needs
       elsewhere. */
    for (int digits = 1; digits <= 17; ++digits) {
        double back = 0.0;
        const int length = dsd_format_double_c(text, sizeof text, digits, value);
        if (length > 0 && dsd_session::parse_real(dsd_session::from_c_text(text), &back)
            && dsd_double_same_bits(back, value) != 0) {
            return std::string(text, static_cast<std::size_t>(length));
        }
    }
    return std::string();
}

/* The same in the shorter of the two notations, for a value that is finite and not zero: "0.5", "1e-04", "1.5e+19". */
std::string
real_text(double value) {
    std::string written = round_trip_text(value);
    if (written.empty() || (written.find('e') == std::string::npos && std::fabs(value) >= 0.001)) {
        return written; /* the other notation is never shorter here */
    }
    const std::size_t e = std::min(written.find('e'), written.size());
    const std::size_t dot = std::min(written.find('.'), e);
    const std::size_t sign = written[0] == '-' ? 1 : 0;
    std::string digits = written.substr(sign, dot - sign) + (dot < e ? written.substr(dot + 1, e - dot - 1) : "");
    /* The value is 0.<digits> times ten to this. */
    int exponent = 0;
    if (e < written.size()) {
        (void)dsd_session::parse_int(Text(written.begin() + static_cast<std::ptrdiff_t>(e) + 1, written.end()),
                                     &exponent);
    }
    int point = static_cast<int>(dot - sign) + exponent;
    const std::size_t zeros = std::min(digits.find_first_not_of('0'), digits.size());
    digits.erase(0, zeros);
    point -= static_cast<int>(zeros);
    const int count = static_cast<int>(digits.size());
    const std::string power = std::to_string(std::abs(point - 1));
    const std::string scientific = digits.substr(0, 1) + (count > 1 ? "." + digits.substr(1) : "")
                                   + (point < 1 ? "e-" : "e+") + (power.size() < 2 ? "0" : "") + power;
    /* Written with an exponent, a number of 0.001 or more has no digit after the point. */
    const std::string plain = point <= 0
                                  ? "0." + std::string(static_cast<std::size_t>(-point), '0') + digits
                                  : digits + std::string(static_cast<std::size_t>(std::max(point - count, 0)), '0');
    return written.substr(0, sign) + (plain.size() <= scientific.size() ? plain : scientific);
}

/* ---- Values ---- */

void write_value(const Scan& scan, const dsd_json_span_node* node, Json* out);

Fields
members(const Scan& scan, const dsd_json_span_node* object) {
    Fields out;
    for (const dsd_json_span_node* m = dsd_json_span_first(object); m != nullptr; m = dsd_json_span_next(object, m)) {
        const Text name = decoded_text(scan.text() + m->name_start + 1, scan.text() + m->name_end - 1, scan.origin());
        write_value(scan, m, &out[name]); /* the last of equal names counts */
    }
    return out;
}

std::vector<Json>
elements(const Scan& scan, const dsd_json_span_node* list) {
    std::vector<Json> out;
    for (const dsd_json_span_node* e = dsd_json_span_first(list); e != nullptr; e = dsd_json_span_next(list, e)) {
        out.emplace_back();
        write_value(scan, e, &out.back());
    }
    return out;
}

/* Writes a value the way the window does. Recurses as deep as the scan's limit at the most. */
void
write_value(const Scan& scan, const dsd_json_span_node* node, Json* out) {
    const char* const start = scan.text() + node->start;
    const char* const end = scan.text() + node->end;
    if (scan.origin() == Origin::Stored) {
        out->assign(start, end);
        return;
    }
    Json written;
    Value number;
    switch (node->type) {
        case DSD_JSON_OBJECT: written = object_json(members(scan, node)); break;
        case DSD_JSON_ARRAY: written = list_json(elements(scan, node)); break;
        case DSD_JSON_STRING:
            if (plain_end(start + 1, end) != end - 1) { /* a plain one has one spelling */
                const Units units = decoded(start + 1, end - 1, scan.origin());
                append_text(units.data(), units.size(), &written);
            }
            break;
        case DSD_JSON_NUMBER: read_number(start, end, &number); break;
        default: break;
    }
    if (number.kind == Kind::Whole) {
        written = whole_json(number.whole);
    } else if (number.kind == Kind::Real) {
        written = real_json(number.real);
    }
    if (written.empty()) {
        out->assign(start, end); /* also a word, and a number that cannot be read */
    } else {
        *out = std::move(written);
    }
}

/* Whether every number of @p scan can be read. */
bool
numbers_readable(const Scan& scan) {
    const dsd_json_span_node* const root = scan.root();
    return std::none_of(root, root + root->nodes, [&scan](const dsd_json_span_node& node) {
        Value number;
        if (node.type == DSD_JSON_NUMBER) {
            read_number(scan.text() + node.start, scan.text() + node.end, &number);
        }
        return node.type == DSD_JSON_NUMBER && number.kind == Kind::Nothing;
    });
}

/* What a record is found by. */
Text
row_uid(Store store, const Fields& fields) {
    const Text uid = store == Store::Settings ? Text() : text_of(value_in(fields, u"uid"));
    if (store == Store::Systems) {
        return canonical_uuid(uid);
    }
    const auto word = [](char16_t unit) {
        return (unit >= u'0' && unit <= u'9') || (unit >= u'A' && unit <= u'Z') || (unit >= u'a' && unit <= u'z')
               || unit == u'_' || unit == u'-';
    };
    const bool profile_id = uid.size() <= 63 && std::all_of(uid.begin(), uid.end(), word);
    return store == Store::Profiles && !profile_id ? Text() : uid;
}

/* The records of @p scan, or why there are none. */
void
read_rows(Store store, const Scan& scan, const std::string& mark, StoredRows* out) {
    const dsd_json_span_node* const root = scan.root();
    const bool single = store == Store::Settings;
    if (root == nullptr || root->type != (single ? DSD_JSON_OBJECT : DSD_JSON_ARRAY)) {
        out->state = scan.over_limit() ? StoredRows::State::CannotRead : StoredRows::State::Damaged;
        return;
    }
    const dsd_json_span_node* record = single ? root : dsd_json_span_first(root);
    while (record != nullptr) {
        if (record->type == DSD_JSON_OBJECT) {
            Row row;
            row.mark = mark;
            row.fields = members(scan, record);
            row.uid = row_uid(store, row.fields);
            out->rows.push_back(std::move(row));
        } else {
            out->state = StoredRows::State::Damaged;
        }
        record = single ? nullptr : dsd_json_span_next(root, record);
    }
}

} // namespace

Value
value_of(const Json& json) {
    Value out;
    if (json.empty()) {
        return out;
    }
    const char* const start = json.data();
    const char* const end = start + json.size();
    switch (*start) {
        case '{': out.kind = Kind::Object; break;
        case '[': out.kind = Kind::List; break;
        case 't':
        case 'f':
            out.kind = Kind::Flag;
            out.flag = *start == 't';
            break;
        case 'n': break;
        case '"':
            out.kind = Kind::String;
            out.text = decoded_text(start + 1, std::max(start + 1, end - 1), Origin::Stored);
            break;
        default: read_number(start, end, &out); break;
    }
    return out;
}

Value
value_in(const Fields& fields, const char16_t* key) {
    const auto field = fields.find(key);
    return field == fields.end() ? Value() : value_of(field->second);
}

bool
parse_object(const char* text, std::size_t size, Fields* out) {
    const Scan scan(text, size, Origin::Outside);
    if (scan.root() == nullptr || scan.root()->type != DSD_JSON_OBJECT || !numbers_readable(scan)) {
        return false;
    }
    *out = members(scan, scan.root());
    return true;
}

bool
parse_list(const char* text, std::size_t size, std::vector<Json>* out) {
    const Scan scan(text, size, Origin::Outside);
    if (scan.root() == nullptr || scan.root()->type != DSD_JSON_ARRAY || !numbers_readable(scan)) {
        return false;
    }
    *out = elements(scan, scan.root());
    return true;
}

Fields
members_of(const Json& json) {
    const Scan scan(json.data(), json.size(), Origin::Stored);
    return scan.root() != nullptr && scan.root()->type == DSD_JSON_OBJECT ? members(scan, scan.root()) : Fields();
}

std::vector<Json>
elements_of(const Json& json) {
    const Scan scan(json.data(), json.size(), Origin::Stored);
    return scan.root() != nullptr && scan.root()->type == DSD_JSON_ARRAY ? elements(scan, scan.root())
                                                                         : std::vector<Json>();
}

Text
text_of(const Value& value) {
    switch (value.kind) {
        case Kind::Flag: return value.flag ? u"true" : u"false";
        case Kind::Whole: return dsd_session::from_c_text(std::to_string(value.whole));
        case Kind::Real: return dsd_session::from_c_text(real_text(value.real));
        default: return value.text;
    }
}

bool
int64_of(const Value& value, std::int64_t* out) {
    switch (value.kind) {
        case Kind::Flag: *out = value.flag ? 1 : 0; return true;
        case Kind::Whole: *out = value.whole; return true;
        case Kind::Real:
            if (!(std::fabs(value.real) < kWholeEnd)) {
                return false;
            }
            *out = static_cast<std::int64_t>(std::round(value.real));
            return true;
        case Kind::String: return dsd_session::parse_int64(value.text, out);
        default: return false;
    }
}

bool
int_of(const Value& value, int* out) {
    std::int64_t wide = 0;
    if (!int64_of(value, &wide) || wide < std::numeric_limits<int>::min() || wide > std::numeric_limits<int>::max()) {
        return false;
    }
    *out = static_cast<int>(wide);
    return true;
}

bool
real_of(const Value& value, double* out) {
    switch (value.kind) {
        case Kind::Flag: *out = value.flag ? 1.0 : 0.0; return true;
        case Kind::Whole: *out = static_cast<double>(value.whole); return true;
        case Kind::Real: *out = value.real; return true;
        case Kind::String: return dsd_session::parse_real(value.text, out);
        default: return false;
    }
}

bool
flag_of(const Value& value) {
    if (value.kind == Kind::Real) {
        return std::fabs(value.real) >= 0.5;
    }
    if (value.kind == Kind::String) {
        const Text text = dsd_session::lower_ascii(value.text);
        return !text.empty() && text != u"0" && text != u"false";
    }
    return value.flag || value.whole != 0;
}

OptionalInt
optional_int(const Value& value) {
    OptionalInt out;
    out.valid = int_of(value, &out.value);
    return out;
}

Json
text_json(const Text& text) {
    Json out;
    append_text(text.data(), text.size(), &out);
    return out;
}

Json
whole_json(std::int64_t value) {
    Json out;
    append(std::to_string(value), &out);
    return out;
}

Json
real_json(double value) {
    if (is_whole(value)) {
        return whole_json(static_cast<std::int64_t>(value));
    }
    Json out;
    append(real_text(value), &out);
    return out;
}

Json
flag_json(bool value) {
    Json out;
    append(value ? "true" : "false", &out);
    return out;
}

Json
object_json(const Fields& members) {
    Json out(1, '{');
    for (const auto& member : members) {
        if (out.size() > 1) {
            out.push_back(',');
        }
        append_text(member.first.data(), member.first.size(), &out);
        out.push_back(':');
        out.insert(out.end(), member.second.begin(), member.second.end());
    }
    out.push_back('}');
    return out;
}

Json
list_json(const std::vector<Json>& elements) {
    Json out(1, '[');
    for (const Json& element : elements) {
        if (out.size() > 1) {
            out.push_back(',');
        }
        out.insert(out.end(), element.begin(), element.end());
    }
    out.push_back(']');
    return out;
}

Text
canonical_uuid(const Text& text) {
    constexpr std::size_t kLength = 36;
    static const Text kDigits = u"0123456789abcdef";
    const std::size_t start = !text.empty() && text[0] == u'{' ? 1 : 0;
    const Text uuid = dsd_session::lower_ascii(text.substr(start, kLength));
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? uuid[i] != u'-' : kDigits.find(uuid[i]) == Text::npos) {
            return Text();
        }
    }
    return uuid.size() == kLength && uuid.find_first_not_of(u"0-") != Text::npos ? uuid : Text();
}

bool
only_digits(const Text& text) {
    const Text trimmed = dsd_session::trim(text);
    return std::all_of(trimmed.begin(), trimmed.end(), [](char16_t c) { return c >= u'0' && c <= u'9'; });
}

StoredRows
split_rows(Store store, const char* text, std::size_t size, const std::string& mark) {
    StoredRows out;
    try {
        read_rows(store, Scan(text, size, Origin::Outside), mark, &out);
        /* Numbers can grow: "1e18" has 19 digits as the window writes it. */
        if (join_rows(store, out.rows).size() > kLimits.bytes) {
            out.state = StoredRows::State::CannotRead;
        }
    } catch (const std::bad_alloc&) {
        out.state = StoredRows::State::CannotRead;
    }
    if (out.state == StoredRows::State::CannotRead) {
        out.rows.clear();
    }
    return out;
}

Json
join_rows(Store store, const std::vector<Row>& rows) {
    if (store == Store::Settings) {
        return object_json(rows.empty() ? Fields() : rows.front().fields);
    }
    std::vector<Json> records;
    records.reserve(rows.size());
    std::transform(rows.begin(), rows.end(), std::back_inserter(records),
                   [](const Row& row) { return object_json(row.fields); });
    return list_json(records);
}

} // namespace dsd_library
