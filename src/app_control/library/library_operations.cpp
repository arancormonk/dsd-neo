// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The changes of a Library that go over more than one record, or that hold whatever is stored now. */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_merge.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

/* ---- The settings ---- */

/* Saves the settings with @p change made to their fields; Ok at once when that changes nothing. */
template <typename Edit>
Change
edit_settings(const Loaded& now, const Edit& edit) {
    if (unreadable(now, Store::Settings)) {
        return only(Status::CannotRead);
    }
    const Row& settings = now.at(Store::Settings).stored.rows.front();
    Fields fields = settings.fields;
    edit(&fields);
    return fields == settings.fields ? only(Status::Ok)
                                     : write_record(now, Store::Settings, settings, std::move(fields));
}

Json
pins_json(const std::vector<StoredPin>& pins) {
    std::vector<Json> elements;
    std::transform(pins.begin(), pins.end(), std::back_inserter(elements), [](const StoredPin& pin) {
        return object_json({{u"kind", text_json(pin.kind)}, {u"uid", text_json(pin.uid)}});
    });
    const Json list = list_json(elements);
    return text_json(dsd_session::from_c_text(std::string(list.begin(), list.end())));
}

void
set_pins(const std::vector<StoredPin>& pins, Fields* fields) {
    if (pins.empty()) {
        fields->erase(u"listen/pinned");
    } else {
        (*fields)[u"listen/pinned"] = pins_json(pins);
    }
}

/* @p pin as it is stored and read again; without a kind when it is none. */
StoredPin
stored_form(const StoredPin& pin) {
    Fields fields;
    set_pins({pin}, &fields);
    const std::vector<StoredPin> read = read_settings(fields).pinned;
    return read.empty() ? StoredPin() : read.front();
}

bool
same_pin(const StoredPin& a, const StoredPin& b) {
    return a.kind == b.kind && a.uid == b.uid;
}

/* Whether what @p pin names is there: Ok, Deleted, or CannotRead when nobody can tell. */
Status
pinned_record(const Loaded& now, const StoredPin& pin) {
    if (pin.uid.empty()) {
        return Status::Ok;
    }
    const Store store = pin.kind == u"scan" ? Store::ScanLists : Store::Systems;
    const StoredRows& stored = now.at(store).stored;
    if (find_row(stored.rows, store, pin.uid) != nullptr) {
        return Status::Ok;
    }
    return stored.state == StoredRows::State::Whole ? Status::Deleted : Status::CannotRead;
}

/* ---- A list that a session exported ---- */

bool
same_frequency(const Text& a, const Text& b) {
    const std::uint32_t hz = dsd_session::freq_hz(a);
    return a == b || (hz != 0U && hz == dsd_session::freq_hz(b));
}

/* What of @p now is no longer as in @p started, so that a list from a session on that one says nothing of this one; the
   talkgroup list also when both have the same. */
std::vector<Text>
moved_on(const StoredSystem& started, const StoredSystem& now) {
    const auto receiver = [](const StoredSystem& system) {
        return dsd_session::receiver_identity(system_input(system).tuner, system.file_path);
    };
    const std::pair<const char16_t*, bool> fields[] = {
        {u"freqMhz", same_frequency(started.freq_mhz, now.freq_mhz)},
        {u"decodeFlag", started.decode_flag == now.decode_flag},
        {u"chanCsvPath", started.channel_csv == now.channel_csv},
        {u"groupCsvPath", started.group_csv.empty() && now.group_csv.empty()},
        {u"keyCsvPath", started.key_csv == now.key_csv},
        {u"keyCsvHex", started.key_csv_hex == now.key_csv_hex},
        {u"p25BandplanCsvPath", started.bandplan_csv == now.bandplan_csv},
        {u"srcCsvPath", started.source_csv == now.source_csv},
        {u"rrSid", started.rr_sid == now.rr_sid},
        {u"rrSiteId", started.rr_site_id == now.rr_site_id},
        {u"sourceType", receiver(started) == receiver(now)}};
    std::vector<Text> out;
    for (const auto& field : fields) {
        if (!field.second) {
            out.emplace_back(field.first);
        }
    }
    return out;
}

Change
attached(const Loaded& now, const Row& started, const PickedFile& list) {
    const Row* const present = find_row(now.at(Store::Systems).stored.rows, Store::Systems, started.uid);
    if (present == nullptr) {
        return not_there(now, Store::Systems, Status::Deleted);
    }
    const std::vector<Text> moved = moved_on(read_system(started.fields), read_system(present->fields));
    if (!moved.empty()) {
        Change out = only_clashes(clashes_of(Store::Systems, moved, present->fields), started.uid);
        out.saved.present = *present;
        return out;
    }
    Fields fields = present->fields;
    fields[u"groupCsvPath"] = text_json(list.path);
    const auto condition = files_as_picked(Store::Systems, present->fields, fields,
                                           std::make_shared<Picks>(std::vector<PickedFile>(1, list)));
    Change out = write_record(now, Store::Systems, *present, std::move(fields));
    out.condition = condition;
    return out;
}

} // namespace

Saved
Library::heard(Store store, const std::string& from, const Text& uid, std::int64_t when) {
    if (store != Store::Systems && store != Store::ScanLists) {
        return Saved();
    }
    return guarded([&]() {
        const Text record(uid.begin(), uid.end()); /* it can be that of a row, which a change replaces */
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            const Row* const row = find_row(now.at(store).stored.rows, store, record);
            if (row == nullptr) {
                return not_there(now, store, Status::Deleted);
            }
            std::int64_t before = 0;
            (void)int64_of(value_in(row->fields, u"lastHeard"), &before);
            if (when <= before) {
                return only(Status::Ok, record);
            }
            Fields fields = row->fields;
            fields[u"lastHeard"] = whole_json(when);
            return write_record(now, store, *row, std::move(fields));
        });
    });
}

Saved
Library::pin(const std::string& from, const StoredPin& which) {
    return guarded([&]() {
        const StoredPin added = stored_form(which);
        if (added.kind.empty()) {
            LOG_ERROR("Library: this cannot be pinned\n");
            return Saved();
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            Status status = Status::Ok;
            Change change = edit_settings(now, [&](Fields* fields) {
                std::vector<StoredPin> pins = read_settings(*fields).pinned;
                if (std::any_of(pins.begin(), pins.end(), [&](const StoredPin& p) { return same_pin(p, added); })) {
                    return;
                }
                status = pins.size() >= kMostPins ? Status::Full : pinned_record(now, added);
                pins.push_back(added);
                set_pins(pins, fields);
            });
            return status == Status::Ok ? change : only(status);
        });
    });
}

Saved
Library::unpin(const std::string& from, const StoredPin& which) {
    return guarded([&]() {
        const StoredPin gone = stored_form(which);
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            return edit_settings(now, [&](Fields* fields) {
                std::vector<StoredPin> pins = read_settings(*fields).pinned;
                const auto end =
                    std::remove_if(pins.begin(), pins.end(), [&](const StoredPin& p) { return same_pin(p, gone); });
                if (end != pins.end()) {
                    pins.erase(end, pins.end());
                    set_pins(pins, fields);
                }
            });
        });
    });
}

Saved
Library::last_started(const std::string& from, const Text& kind, const Text& uid, const std::vector<Text>& companions,
                      const Check& check) {
    return guarded([&]() {
        std::vector<Json> others;
        std::transform(companions.begin(), companions.end(), std::back_inserter(others),
                       [](const Text& uid) { return text_json(uid); });
        Fields started = {{u"listen/lastStartedKind", text_json(kind)}, {u"listen/lastStartedUid", text_json(uid)}};
        const Text companions_key = u"listen/lastStartedCompanions";
        if (!others.empty()) {
            started[companions_key] = list_json(others);
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            if (check && !check(*this)) {
                return only(Status::Clash);
            }
            return edit_settings(now, [&](Fields* fields) {
                fields->erase(companions_key);
                for (const auto& field : started) {
                    (*fields)[field.first] = field.second;
                }
            });
        });
    });
}

Saved
Library::attach_list(const Row& started, const PickedFile& list) {
    return guarded([&]() {
        const Row row = copy_of(started);
        if (list.path.empty()) {
            return Saved();
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return attached(now, row, list); });
    });
}

} // namespace dsd_library
