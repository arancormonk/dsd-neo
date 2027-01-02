// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_start.h"

#include <QLatin1String>
#include <QMap>
#include <QVariant>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <memory>
#include <string>
#include <utility>

#include "decoder_host.h"
#include "scan_protocol_catalog.h"
#include "session_input_qt.h"
#include "shared_lists.h"

namespace dsd_qt {

using dsd_library::Status;
using dsd_library::Store;

namespace {
bool g_under_way = false; /* some start of the window, on its thread */
std::unique_ptr<SharedStart> g_kept;

constexpr std::uint64_t kWaitNs = 250000000;

/* Of the record @p uid of @p store in m_owners. */
QString
key_of(Store store, const QString& uid) {
    return QString::number(static_cast<int>(store)) + uid;
}

QString
uid_of(const QVariantMap& record) {
    return record.value(QStringLiteral("uid")).toString();
}

/* The decryption profile that the enabled @p entry of a list is scanned with, by its id: its own, or that of its
   @p system. Empty for none. */
QString
used_profile(const QVariantMap& entry, const QVariantMap& system) {
    const bool is_system = entry.value(QStringLiteral("kind")).toString() == QLatin1String("system");
    const dsd_session::ScanProtocol* const protocol =
        is_system ? scan_protocol_for_flag(system.value(QStringLiteral("decodeFlag")).toString())
                  : scan_protocol_by_id(entry.value(QStringLiteral("protocol")).toString());
    const QString mode = entry.value(QStringLiteral("decryptionMode"), QStringLiteral("inherit")).toString();
    const dsd_session::EntryDecryption with = dsd_session::entry_decryption(to_text(mode), protocol);
    const QVariantMap& from = with == dsd_session::EntryDecryption::AsSaved ? system : entry;
    return with == dsd_session::EntryDecryption::AsSaved || with == dsd_session::EntryDecryption::OwnProfile
               ? from.value(QStringLiteral("decryptionProfileUid")).toString()
               : QString();
}

#ifdef DSD_NEO_TEST_HOOKS
std::function<void()> g_before_look;
#endif
} // namespace

#ifdef DSD_NEO_TEST_HOOKS
void
shared_start_before_last_look_for_test(std::function<void()> hook) {
    g_before_look = std::move(hook);
}
#endif

QString
StartRefusal::saidOf(const QVariantList& lists) const {
    for (const QVariant& each : lists) {
        const QVariantMap list = each.toMap();
        if (lists.size() > 1 && !uid.isEmpty() && uid_of(list) == uid) {
            return QStringLiteral("\u201c%1\u201d: %2").arg(list.value(QStringLiteral("name")).toString(), text);
        }
    }
    return text;
}

SharedStart::SharedStart() = default;

SharedStart::~SharedStart() { end(false); }

std::unique_ptr<SharedStart>
SharedStart::ofSystem(const QVariantMap& record) {
    auto start = std::make_unique<SharedStart>();
    start->m_subject.append(uid_of(record));
    start->use(Store::Systems, record, uid_of(record));
    return start;
}

std::unique_ptr<SharedStart>
SharedStart::ofLists(const QVariantList& lists, const RecordOf& system_of, const RecordOf& profile_of) {
    auto start = std::make_unique<SharedStart>();
    if (SharedLists::instance() == nullptr) {
        return start;
    }
    for (const QVariant& each : lists) {
        const QVariantMap list = each.toMap();
        const QString owner = uid_of(list);
        start->m_subject.append(owner);
        start->use(Store::ScanLists, list, owner);
        for (const QVariant& item : list.value(QStringLiteral("entries")).toList()) {
            const QVariantMap entry = item.toMap();
            if (!entry.value(QStringLiteral("enabled"), true).toBool()) {
                continue;
            }
            QVariantMap record;
            if (system_of && entry.value(QStringLiteral("kind")).toString() == QLatin1String("system")) {
                const QString uid = entry.value(QStringLiteral("systemUid")).toString();
                record = system_of(uid);
                start->useNamed(Store::Systems, uid, [&record](const QString& /*uid*/) { return record; }, owner);
            }
            start->useNamed(Store::Profiles, used_profile(entry, record), profile_of, owner);
        }
    }
    return start;
}

bool
SharedStart::isNew(Store store, const QString& uid, const QString& owner) {
    const QString key = key_of(store, uid);
    const bool is_new = !m_owners.contains(key);
    if (is_new) {
        m_owners.insert(key, owner);
    }
    return is_new;
}

void
SharedStart::use(Store store, const QVariantMap& record, const QString& owner) {
    const SharedLists* const lists = SharedLists::instance();
    const QString uid = uid_of(record);
    if (lists == nullptr || uid.isEmpty() || !isNew(store, uid, owner)) {
        return;
    }
    const auto form = record.value(QStringLiteral("opened")).value<OpenedRecord>();
    const SharedRow opened = form ? form->first : nullptr; // what was saved since is not what this is made from
    dsd_library::UsedRecord used{store, {}};
    if (opened) {
        used.row = *opened;
    } else { // nobody knows what it is made from: it is no record as it is stored
        used.row.uid = to_text(uid);
        used.row.mark = lists->shown().mark();
    }
    m_used.push_back(std::move(used));
}

void
SharedStart::useNamed(Store store, const QString& uid, const RecordOf& record, const QString& owner) {
    SharedLists* const lists = SharedLists::instance();
    if (lists == nullptr || uid.isEmpty() || !record) {
        return;
    }
    if (store == Store::Profiles && !m_hasRead
        && lists->shown().state(store) != dsd_library::StoredRows::State::Whole) {
        m_hasRead = true;
        lists->readAgain(); // those that were kept then are compiled only once all can be read
    }
    const QVariantMap named = record(uid);
    if (!named.isEmpty()) {
        use(store, named, owner);
    } else if (isNew(store, uid, owner)) {
        m_missing.emplace_back(store, uid);
    }
}

bool
SharedStart::begin(DecoderHost* host, StartRefusal* refusal) {
    *refusal = {};
    if (host == nullptr || SharedLists::instance() == nullptr) {
        return true;
    }
    if (g_under_way) {
        return false;
    }
    g_under_way = true;
    m_underWay = true;
    if (!host->takesStart()) {
        return false;
    }
    if (m_used.empty() && m_missing.empty()) {
        return true;
    }
    m_begun = dsd_managed_session_try_begin(kWaitNs) == 0;
    if (!m_begun) {
        const dsd_session::Text why = to_text(QString::fromUtf8(dsd_managed_refusal()));
        refusal->text = session_sentence({dsd_session::MessageId::LibraryStartUnprotected, {why}});
    } else {
        *refusal = look();
    }
    return refusal->text.isEmpty();
}

StartRefusal
SharedStart::holds() const {
    if (!m_begun) {
        return {};
    }
#ifdef DSD_NEO_TEST_HOOKS
    if (g_before_look) {
        g_before_look();
    }
#endif
    return look();
}

dsd_library::Saved
SharedStart::lookAtRecords() const {
    dsd_library::Library library; // what the window saves through is changed by SharedLists alone
    dsd_library::Saved now = library.start_holds(m_used);
    for (auto missing = m_missing.cbegin(); now.status == Status::Ok && missing != m_missing.cend(); ++missing) {
        // One that is not there either is for the start's own checks to say.
        now.uid = to_text(missing->second);
        now.store = missing->first;
        if (library.state(missing->first) != dsd_library::StoredRows::State::Whole) {
            now.status = Status::CannotRead;
        } else if (library.find(missing->first, now.uid) != nullptr) {
            now.status = Status::Clash;
            now.message.id = dsd_session::MessageId::LibraryStartChanged;
        }
    }
    return now;
}

StartRefusal
SharedStart::look() const {
    SharedLists* const lists = SharedLists::instance();
    if (lists == nullptr || (m_used.empty() && m_missing.empty())) {
        return {};
    }
    const dsd_library::Saved now = lookAtRecords();
    if (now.status == Status::Ok) {
        return {};
    }
    if (now.status != Status::Busy) {
        lists->readAgain(); // the next start is made from what is there now
    }
    StartRefusal refusal;
    refusal.text = session_sentence(dsd_library::library_start_said(now));
    refusal.changed =
        now.status == Status::Clash || now.status == Status::Deleted || now.status == Status::OtherLibrary;
    refusal.uid = m_owners.value(key_of(now.store, to_qstring(now.uid)));
    return refusal;
}

void
SharedStart::keep(std::unique_ptr<SharedStart> begun) {
    g_kept = std::move(begun);
}

std::unique_ptr<SharedStart>
SharedStart::take(const SharedStart& asked) {
    return g_kept && g_kept->m_subject == asked.m_subject ? std::exchange(g_kept, nullptr) : nullptr;
}

void
SharedStart::end(bool started) {
    if (m_begun && !started) {
        dsd_managed_session_end();
    }
    m_begun = false;
    g_under_way = g_under_way && !m_underWay;
    m_underWay = false;
}

} // namespace dsd_qt
