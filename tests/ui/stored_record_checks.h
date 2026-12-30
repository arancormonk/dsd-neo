// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What the parts of APP_CONTROL_STORED_RECORD share. */
#ifndef DSD_NEO_TESTS_UI_STORED_RECORD_CHECKS_H
#define DSD_NEO_TESTS_UI_STORED_RECORD_CHECKS_H

#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <string>
#include <utility>
#include <vector>

namespace stored_record_checks {

inline void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) stored_record_checks::expect(!!(condition), __FILE__, __LINE__, #condition)

inline std::string
text_of(const dsd_library::Json& json) {
    return std::string(json.begin(), json.end());
}

/* The members of the JSON object @p text. */
inline dsd_library::Fields
fields(const std::string& text) {
    const dsd_library::StoredRows rows =
        dsd_library::split_rows(dsd_library::Store::Settings, text.data(), text.size(), "");
    CHECK(rows.state == dsd_library::StoredRows::State::Whole && rows.rows.size() == 1);
    return rows.rows.front().fields;
}

inline std::string
object(const dsd_library::Fields& members) {
    dsd_library::Row row;
    row.fields = members;
    return text_of(dsd_library::join_rows(dsd_library::Store::Settings, {row}));
}

/* @p record after an edit that sets @p draft. */
inline std::string
saved(dsd_library::Store store, const std::string& record, const std::string& draft) {
    const dsd_library::Fields before = fields(record);
    dsd_library::Fields row = before;
    for (const auto& field : fields(draft)) {
        row[field.first] = field.second;
    }
    dsd_library::settle(store, before, fields(draft), &row);
    return object(row);
}

inline std::vector<dsd_library::Text>
differing(dsd_library::Store store, const std::string& a, const std::string& b) {
    const std::vector<dsd_library::Text> out = dsd_library::differing_fields(store, fields(a), fields(b));
    CHECK(dsd_library::differing_fields(store, fields(b), fields(a)) == out);
    return out;
}

/* Each of @p values, a field and its JSON, put into @p record alone makes that field differ and no other. */
inline void
check_each_field(dsd_library::Store store, const std::string& record,
                 const std::vector<std::pair<const char*, const char*>>& values) {
    for (const auto& value : values) {
        dsd_library::Fields changed = fields(record);
        const std::string key = value.first;
        changed[dsd_library::Text(key.begin(), key.end())] =
            fields(std::string("{\"v\":") + value.second + "}").at(u"v");
        CHECK(differing(store, record, object(changed))
              == std::vector<dsd_library::Text>({dsd_library::Text(key.begin(), key.end())}));
    }
}

/* With too little memory. */
void check_memory();
/* The settings and the scan lists. */
void check_scan_lists();
void check_settings();
/* The decryption profiles. */
void check_profiles();

} // namespace stored_record_checks

#endif /* DSD_NEO_TESTS_UI_STORED_RECORD_CHECKS_H */
