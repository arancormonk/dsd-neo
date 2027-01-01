// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_settings.h"

#include <QJsonArray>
#include <QJsonValue>
#include <QList>
#include <QMap>
#include <algorithm>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "session_input_qt.h"

namespace dsd_qt {

using dsd_library::Status;
using dsd_library::Store;

QJsonObject
settings_object(const dsd_library::Row& row) {
    return shared_objects(Store::Settings, {row}).at(0).toObject();
}

SharedSettings::SharedSettings() : m_lists(SharedLists::instance()), m_form(open_record(nullptr)) {
    if (used()) {
        (void)showRead();
    }
}

QStringList
SharedSettings::showRead() {
    const std::vector<dsd_library::Row>& rows = m_lists->shown().rows(Store::Settings);
    m_current = !rows.empty() && m_lists->shown().state(Store::Settings) == dsd_library::StoredRows::State::Whole;
    if (!m_current) {
        return {}; // what was read last stays
    }
    return show(std::make_shared<const dsd_library::Row>(rows.front()));
}

void
SharedSettings::whenRead(QObject* owner, const std::function<void(const QStringList& changed)>& tell) {
    m_lists->whenRead(owner, [this, tell] { tell(showRead()); });
}

QStringList
SharedSettings::show(const SharedRow& row) {
    const QJsonObject before = m_values;
    m_form = open_record(row);
    m_values = row ? settings_object(*row) : QJsonObject();
    QStringList changed = changed_members(before, m_values).keys();
    const QStringList gone = before.keys();
    std::copy_if(gone.cbegin(), gone.cend(), std::back_inserter(changed),
                 [this](const QString& key) { return !m_values.contains(key); });
    return changed;
}

QVariant
SharedSettings::value(const QString& key, const QVariant& otherwise) const {
    return contains(key) ? m_values.value(key).toVariant() : otherwise;
}

bool
SharedSettings::contains(const QString& key) const {
    return m_values.contains(key);
}

OpenedRecord
SharedSettings::open() const {
    return isKnown() ? open_record(opened_row(m_form)) : nullptr;
}

QVariantMap
SharedSettings::settle() {
    if (m_lists->settle(Store::Settings)) {
        return {};
    }
    dsd_library::Saved busy;
    busy.status = Status::Busy;
    return shared_answer(busy);
}

QVariantMap
SharedSettings::taken(const dsd_library::Saved& saved, const QVariantMap& wanted, QStringList* others) {
    if (saved.status == Status::Ok) {
        if (const SharedRow now = m_lists->saved(Store::Settings, QString())) {
            *others = show(now);
        }
        for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
            others->removeAll(it.key()); // the caller tells of those
        }
    } else if (!saved.present.mark.empty()) { // also when nothing is set any more
        // As they are stored now: that is what is shown, and what the user's next try begins with.
        *others = show(std::make_shared<const dsd_library::Row>(saved.present));
    }
    QVariantMap answer = shared_answer(saved);
    if (!saved.clashes.empty()) {
        const dsd_library::Clash& clash = saved.clashes.front();
        answer.insert(QStringLiteral("key"), to_qstring(clash.key));
        if (clash.shown) {
            answer.insert(QStringLiteral("now"), to_qstring(clash.value));
        }
    }
    return answer;
}

/* Nothing was read when another program held the library as the window started. What the user changes then was shown as
   its default: it is not saved over what is stored, which is read now and shown for the next try. */
bool
SharedSettings::hasRead() {
    const bool known = isKnown();
    if (!m_current && !m_reading) { // who is told of it can save something
        m_reading = true;
        m_lists->readAgain();
        m_reading = false;
    }
    return known && m_current;
}

/* What @p call, which asks @p check of the library right when it writes, came to. Settings that are not whole by then are
   not written over: what is missing in them would be gone, whatever was read before. */
dsd_library::Saved
SharedSettings::ifWhole(const std::function<dsd_library::Saved(const dsd_library::Library::Check& check)>& call) {
    bool whole = true;
    dsd_library::Saved saved = call([&whole](const dsd_library::Library& now) {
        whole = now.state(Store::Settings) == dsd_library::StoredRows::State::Whole;
        return whole;
    });
    if (!whole && saved.status == Status::Clash) {
        saved = {};
        saved.status = Status::CannotRead;
        m_current = false; // the next save reads them first
    }
    return saved;
}

QVariantMap
SharedSettings::save(const QVariantMap& values, QStringList* others, const OpenedRecord& form, bool insists) {
    const OpenedRecord begun = form ? form : m_form; // which the user chose over, whatever is read now
    QVariantMap busy = settle();
    if (!busy.isEmpty()) {
        return busy;
    }
    dsd_library::Saved saved;
    saved.status = Status::CannotRead;
    if (hasRead()) {
        // Each of them counts as changed, also one that is shown so: it is part of what the user chose.
        saved = ifWhole([&](const dsd_library::Library::Check& check) {
            return m_lists->edit(Store::Settings, begun, QJsonObject(), QJsonObject::fromVariantMap(values), {}, check,
                                 insists);
        });
    }
    return taken(saved, values, others);
}

QVariantMap
SharedSettings::rememberStarted(const QString& kind, const QString& uid, const QStringList& companions,
                                QStringList* others) {
    QVariantMap busy = settle();
    if (!busy.isEmpty()) {
        return busy;
    }
    std::vector<dsd_library::Text> with;
    std::transform(companions.cbegin(), companions.cend(), std::back_inserter(with), to_text);
    dsd_library::Row tried;
    dsd_library::Saved saved;
    saved.status = Status::CannotRead;
    if (hasRead()
        && shared_fields(Store::Settings,
                         {{QStringLiteral("listen/lastStartedKind"), kind},
                          {QStringLiteral("listen/lastStartedUid"), uid},
                          {QStringLiteral("listen/lastStartedCompanions"), QJsonArray::fromStringList(companions)}},
                         &tried.fields)) {
        const std::string mark = opened_row(m_form)->mark;
        saved = ifWhole([&](const dsd_library::Library::Check& check) {
            return m_lists->change(Store::Settings, {tried}, [&](dsd_library::Library& library) {
                return library.last_started(mark, to_text(kind), to_text(uid), with, check);
            });
        });
    }
    return taken(saved, {}, others);
}

} // namespace dsd_qt
