// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One table for each kind of record: a line for each field, which reads it, compares it and says what it clashes
 * with and whether it may be shown.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECORD_TABLE_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECORD_TABLE_H_

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "stored_json.h"

namespace dsd_library {

template <typename Record>
struct FieldRow {
    Text key;
    FieldRule rule;
    /* Reads the stored value into its member. Called only for a field that is there. */
    void (*read)(const Json& stored, Record* record) = nullptr;
    bool (*same)(const Record& a, const Record& b) = nullptr;
    /* For an object: whether the reader knows the member. The others are compared by their text. Null for any other
       field. */
    bool (*knows)(const Text& member) = nullptr;
};

constexpr FieldRule kAlone = {kNoGroup, kNoGroup, false};
constexpr FieldRule kShown = {kNoGroup, kNoGroup, true};

/* ---- Reading a member. A value that is none leaves the default. ---- */

inline void
take(const Json& stored, Text* out) {
    *out = text_of(value_of(stored));
}

inline void
take(const Json& stored, bool* out) {
    *out = flag_of(value_of(stored));
}

inline void
take(const Json& stored, int* out) {
    (void)int_of(value_of(stored), out);
}

inline void
take(const Json& stored, std::int64_t* out) {
    (void)int64_of(value_of(stored), out);
}

inline void
take(const Json& stored, Json* out) {
    *out = stored;
}

void take(const Json& stored, dsd_session::AirspyInput* out);

/** @brief FieldRow::knows for Airspy settings. */
bool knows_airspy(const Text& member);

void take(const Json& stored, StoredNumber* out);

/** @brief The number of a scan list's entry, which is read by its text: true, a fraction and "5.0" are none. */
void take(const Json& stored, OptionalInt* out);

/* ---- Comparing two members ---- */

template <typename T>
bool
same(const T& a, const T& b) {
    return a == b;
}

inline bool
same(double a, double b) {
    return same_real(a, b);
}

inline bool
same(const OptionalInt& a, const OptionalInt& b) {
    return a.valid == b.valid && a.value == b.value;
}

inline bool
same(const dsd_session::OptionalText& a, const dsd_session::OptionalText& b) {
    return a.present == b.present && a.text == b.text;
}

inline bool
same(const dsd_session::DmrChannel& a, const dsd_session::DmrChannel& b) {
    return a.lpcn == b.lpcn && a.hz == b.hz;
}

inline bool
same(const StoredPin& a, const StoredPin& b) {
    return a.kind == b.kind && a.uid == b.uid;
}

inline bool
same(const StoredNumber& a, const StoredNumber& b) {
    return same(a.number, b.number) && a.text == b.text;
}

bool same(const dsd_session::AirspyInput& a, const dsd_session::AirspyInput& b);
bool same(const StoredScanEntry& a, const StoredScanEntry& b);

template <typename T>
bool
same(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size()
           && std::equal(a.begin(), a.end(), b.begin(), [](const T& x, const T& y) { return same(x, y); });
}

/* ---- Lines of a table ---- */

template <typename Record, typename T, T Record::* Member>
void
read_member(const Json& stored, Record* record) {
    take(stored, &(record->*Member));
}

template <typename Record, typename T, T Record::* Member>
bool
same_member(const Record& a, const Record& b) {
    return same(a.*Member, b.*Member);
}

template <typename Record>
void
read_nothing(const Json& /*stored*/, Record* /*record*/) {}

template <typename Record>
bool
never_differs(const Record& /*a*/, const Record& /*b*/) {
    return true;
}

/* A field that is known and never read, because it follows from another one. */
template <typename Record>
FieldRow<Record>
follows(const char16_t* key, FieldRule rule = kAlone) {
    return {key, rule, &read_nothing<Record>, &never_differs<Record>, nullptr};
}

/* A table is sorted by key, as the fields of a record are. */
template <typename Record>
using Table = std::vector<FieldRow<Record>>;

template <typename Record>
Table<Record>
sorted(Table<Record> table) {
    std::sort(table.begin(), table.end(),
              [](const FieldRow<Record>& a, const FieldRow<Record>& b) { return a.key < b.key; });
    return table;
}

template <typename Record>
const FieldRow<Record>*
find_row(const Table<Record>& table, const Text& key) {
    const auto row = std::lower_bound(table.begin(), table.end(), key,
                                      [](const FieldRow<Record>& r, const Text& k) { return r.key < k; });
    return row != table.end() && row->key == key ? &*row : nullptr;
}

template <typename Record>
void
read_fields(const Table<Record>& table, const Fields& fields, Record* record) {
    auto field = fields.begin();
    for (const FieldRow<Record>& row : table) {
        while (field != fields.end() && field->first < row.key) {
            ++field;
        }
        if (field != fields.end() && field->first == row.key) {
            row.read(field->second, record);
        }
    }
}

const Table<StoredSystem>& system_table();
const Table<StoredScanList>& scan_list_table();
const Table<StoredSettings>& settings_table();

/* The dependent rules of settle(). */
void settle_system(const Fields& before, const Fields& draft, Fields* row);
void settle_scan_list(const Fields& before, const Fields& draft, Fields* row);
void settle_settings(const Fields& before, const Fields& draft, Fields* row);

/** @brief Writes @p value into field @p key of @p row when it has one: a field left out reads as its default. */
void overwrite(Fields* row, const char16_t* key, Json value);

/** @brief Puts what the reader does not know of the object @p key of @p before into the new one that @p draft has put into
 * @p row. What the new one has itself stays; any other value than an object counts as an empty one. */
void keep_unknown(const Fields& before, const Fields& draft, const char16_t* key, bool (*knows)(const Text&),
                  Fields* row);

/** @brief overwrite() for a field that @p draft does not set. */
void overwrite_unless(const Fields& draft, Fields* row, const char16_t* key, Json value);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECORD_TABLE_H_ */
