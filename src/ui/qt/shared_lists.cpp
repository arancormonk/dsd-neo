// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_lists.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLatin1Char>
#include <QMap>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QtGlobal>
#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <map>
#include <string>
#include <utility>

#include "session_input_qt.h"

namespace dsd_qt {

using dsd_library::Status;
using dsd_library::Store;

SharedLists*
SharedLists::instance() {
    if (dsd_library::source() == DSD_APP_LISTS_OLD) {
        return nullptr;
    }
    static SharedLists* const lists = new SharedLists();
    return lists;
}

namespace {

/* Whether this run works on the library: without lists of either kind nothing is read and nothing saved, whatever is in
 * the folder by now. */
bool
has_library() {
    return dsd_library::source() == DSD_APP_LISTS_LIBRARY;
}

} // namespace

SharedLists::SharedLists() {
    if (has_library()) {
        (void)m_shown.load();
    }
}

SharedRow
SharedLists::saved(Store store, const QString& uid) const {
    const dsd_library::Row* const row = m_saves.find(store, to_text(uid));
    return row != nullptr ? std::make_shared<const dsd_library::Row>(*row) : nullptr;
}

void
SharedLists::whenRead(QObject* owner, std::function<void()> tell) {
    m_readers.removeIf([](const Reader& reader) { return reader.owner.isNull(); });
    m_readers.append({owner, std::move(tell)});
}

void
SharedLists::readAgain() {
    if (!has_library() || m_shown.load() == Status::Busy) {
        return; // it has what it had
    }
    const QList<Reader> readers = m_readers; // a model can come or go while they are told
    for (const Reader& reader : readers) {
        if (!reader.owner.isNull()) {
            reader.tell();
        }
    }
}

void
SharedLists::readIfUnread(Store store) {
    if (isUnread(store)) {
        readAgain();
    }
}

namespace {

/* Whether an add says of records with these ids that they are there, as they were tried or changed since. */
bool
are_there(const dsd_library::Saved& saved) {
    return saved.status == Status::Ok
           || (saved.status == Status::Clash && !saved.clashes.empty() && saved.clashes.front().key == u"uid");
}

/* Whether an add says that it cannot go in as it was tried, and so that it is not there. */
bool
is_refused(Status status) {
    return status == Status::FileChanged || status == Status::ProfileMissing || status == Status::ProfileUnusable
           || status == Status::ProfileMismatch;
}

bool
same_ids(const std::vector<dsd_library::Row>& a, const std::vector<dsd_library::Row>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const dsd_library::Row& x, const dsd_library::Row& y) { return x.uid == y.uid; });
}

} // namespace

dsd_library::Saved
SharedLists::addMissing(Store store, const TriedAdd& tried) {
    std::vector<dsd_library::Row> missing;
    std::copy_if(tried.drafts.begin(), tried.drafts.end(), std::back_inserter(missing),
                 [this, store](const dsd_library::Row& draft) { return m_saves.find(store, draft.uid) == nullptr; });
    if (!missing.empty()) {
        return m_saves.add(store, missing, tried.files, nullptr, nullptr);
    }
    dsd_library::Saved all;
    all.status = Status::Ok;
    return all;
}

dsd_library::Saved
SharedLists::editTried(Store store, const std::vector<dsd_library::Row>& drafts,
                       const std::vector<dsd_library::PickedFile>& files, TriedAdd* tried) {
    std::vector<dsd_library::RecordEdit> edits;
    std::vector<std::size_t> edited;
    for (std::size_t i = 0; i < drafts.size(); ++i) {
        const dsd_library::Fields& before = tried->drafts[i].fields;
        dsd_library::Fields changed;
        for (const auto& field : drafts[i].fields) {
            const auto was = before.find(field.first);
            if (was == before.end() || was->second != field.second) {
                changed.insert(field);
            }
        }
        if (!changed.empty()) {
            edits.push_back({tried->drafts[i], std::move(changed)});
            edited.push_back(i);
        }
    }
    dsd_library::Saved out;
    out.status = Status::Ok;
    if (edits.size() == 1) {
        out = m_saves.save(store, edits.front().opened, edits.front().draft, files);
    } else if (!edits.empty()) {
        const dsd_library::SavedAll all = m_saves.save_all(store, edits);
        out.status = all.status;
        for (std::size_t i = 0; all.status == Status::Ok && i < edits.size(); ++i) {
            if (all.each[i].status == Status::Ok) {
                tried->drafts[edited[i]].fields = drafts[edited[i]].fields;
            } else if (out.status == Status::Ok) {
                out = all.each[i];
            }
        }
    }
    if (out.status == Status::Ok) {
        *tried = {};
    }
    return out;
}

dsd_library::Saved
SharedLists::add(Store store, const std::vector<dsd_library::Row>& drafts,
                 const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check,
                 bool again, TriedAdd* tried) {
    if (!has_library()) {
        dsd_library::Saved refused;
        refused.status = Status::NotShared;
        return refused;
    }
    if (again && same_ids(tried->drafts, drafts)) {
        dsd_library::Saved said = m_saves.add(store, tried->drafts, tried->files, check, nullptr);
        if (are_there(said)) {
            dsd_library::Saved all = addMissing(store, *tried);
            return all.status == Status::Ok ? editTried(store, drafts, files, tried) : all;
        }
        if (!is_refused(said.status)) {
            return said;
        }
    }
    *tried = {drafts, files};
    dsd_library::Saved out = m_saves.add(store, drafts, files, check, nullptr);
    if (out.status != Status::MaybeSaved) {
        *tried = {};
    }
    return out;
}

namespace {

/* Puts into @p base what of the edit @p draft of @p opened is in @p present exactly so, with what follows from it. */
void
add_arrived(Store store, const dsd_library::Row& opened, const dsd_library::Fields& draft,
            const dsd_library::Row& present, dsd_library::Fields* base) {
    dsd_library::Fields mine = opened.fields;
    for (const auto& field : draft) {
        mine[field.first] = field.second;
    }
    dsd_library::settle(store, opened.fields, draft, &mine);
    const std::vector<dsd_library::Text> others = dsd_library::differing_fields(store, mine, present.fields);
    for (const auto& field : mine) {
        const auto was = opened.fields.find(field.first);
        if ((was == opened.fields.end() || was->second != field.second)
            && std::find(others.begin(), others.end(), field.first) == others.end()) {
            (*base)[field.first] = field.second;
        }
    }
}

} // namespace

dsd_library::Saved
SharedLists::edit(Store store, const SharedRow& opened, const QJsonObject& was, const QJsonObject& edited,
                  const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check,
                  std::vector<TriedEdit>* tried) {
    dsd_library::Row base = *opened;
    QJsonObject changed = changed_members(was, edited);
    dsd_library::Saved out;
    if (as_tried(opened, *tried) != opened) {
        out.status = m_saves.load();
        if (out.status == Status::Busy) {
            return out; // what became of it is not known yet
        }
        const dsd_library::Row* const present = m_saves.find(store, opened->uid);
        for (const TriedEdit& one : *tried) {
            if (one.opened.lock() != opened) {
                continue;
            }
            for (const auto& field : one.draft.fields) {
                const QString key = to_qstring(field.first);
                if (edited.contains(key)) {
                    changed.insert(key, edited.value(key));
                }
            }
            if (present != nullptr) {
                add_arrived(store, *opened, one.draft.fields, *present, &base.fields);
            }
        }
    }
    dsd_library::Fields draft;
    out.status = shared_changes(store, *opened, changed, &draft);
    if (out.status != Status::Ok) {
        return out;
    }
    out = m_saves.save(store, base, draft, files, check);
    tried->erase(std::remove_if(tried->begin(), tried->end(),
                                [&](const TriedEdit& one) {
                                    return one.opened.expired()
                                           || (out.status == Status::Ok && one.opened.lock() == opened);
                                }),
                 tried->end());
    if (out.status == Status::MaybeSaved) {
        tried->push_back({opened, {opened->mark, opened->uid, std::move(draft)}});
    }
    return out;
}

SharedRow
as_tried(const SharedRow& opened, const std::vector<TriedEdit>& tried) {
    const auto last = std::find_if(tried.rbegin(), tried.rend(),
                                   [&opened](const TriedEdit& one) { return opened && one.opened.lock() == opened; });
    if (last == tried.rend()) {
        return opened;
    }
    dsd_library::Row row = *opened;
    for (const auto& field : last->draft.fields) {
        row.fields[field.first] = field.second;
    }
    return std::make_shared<const dsd_library::Row>(std::move(row));
}

namespace {

QJsonArray
array_of(const dsd_library::Json& text) {
    return QJsonDocument::fromJson(QByteArray::fromRawData(text.data(), static_cast<qsizetype>(text.size()))).array();
}

/* An object with @p field of a record alone; empty when Qt cannot read its value. */
QJsonObject
object_of(Store store, const dsd_library::Fields::value_type& field) {
    return array_of(dsd_library::join_rows(store, {dsd_library::Row{{}, {}, {{field.first, field.second}}}}))
        .at(0)
        .toObject();
}

} // namespace

QJsonArray
shared_objects(Store store, const std::vector<dsd_library::Row>& rows) {
    QJsonArray objects = array_of(dsd_library::join_rows(store, rows));
    if (static_cast<std::size_t>(objects.size()) == rows.size()) {
        return objects;
    }
    // Qt cannot read a value that the library keeps, such as a number beyond a double: then all but that.
    QJsonArray readable;
    for (const dsd_library::Row& row : rows) {
        QJsonObject object;
        for (const auto& field : row.fields) {
            const QString key = to_qstring(field.first);
            object.insert(key, object_of(store, field).value(key));
        }
        readable.append(object);
    }
    return readable;
}

bool
shared_fields(Store store, const QJsonObject& record, dsd_library::Fields* fields) {
    QByteArray text = QJsonDocument(QJsonArray{record}).toJson(QJsonDocument::Compact);
    std::vector<dsd_library::Row> rows =
        dsd_library::split_rows(store, text.constData(), static_cast<std::size_t>(text.size()), {}).rows;
    DSD_SECURE_ZERO(text.data(), static_cast<std::size_t>(text.size()));
    if (rows.empty()) {
        LOG_ERROR("Library: a record is too large to be saved\n");
        return false;
    }
    *fields = std::move(rows.front().fields);
    return true;
}

Status
shared_changes(Store store, const dsd_library::Row& opened, const QJsonObject& changed, dsd_library::Fields* fields) {
    if (!shared_fields(store, changed, fields)) {
        return Status::Failed;
    }
    const bool seen = std::all_of(fields->begin(), fields->end(), [&](const dsd_library::Fields::value_type& field) {
        const auto stored = opened.fields.find(field.first);
        return stored == opened.fields.end() || !object_of(store, *stored).isEmpty();
    });
    return seen ? Status::Ok : Status::CannotRead;
}

bool
added_by_terminal(const SharedRow& row) {
    static const QByteArray kTerminal("\"terminal\"");
    if (!row) {
        return false;
    }
    const auto field = row->fields.find(u"addedBy");
    return field != row->fields.end()
           && QByteArray::fromRawData(field->second.data(), static_cast<qsizetype>(field->second.size())) == kTerminal;
}

QJsonObject
changed_members(const QJsonObject& from, const QJsonObject& to) {
    QJsonObject out;
    for (auto it = to.constBegin(); it != to.constEnd(); ++it) {
        if (from.value(it.key()) != it.value()) {
            out.insert(it.key(), it.value());
        }
    }
    return out;
}

SharedRow
take_opened(QVariantMap* edit) {
    return edit->take(QStringLiteral("opened")).value<SharedRow>();
}

std::vector<dsd_library::PickedFile>
take_picked(QVariantMap* edit) {
    std::vector<dsd_library::PickedFile> out;
    const QVariantMap picked = edit->take(QStringLiteral("pickedFiles")).toMap();
    for (auto it = picked.cbegin(); it != picked.cend(); ++it) {
        const QVariantMap file = it.value().toMap();
        const QString path = file.value(QStringLiteral("path")).toString();
        if (!path.isEmpty() && edit->value(it.key()).toString() == path) {
            out.push_back(picked_file(path, file.value(QStringLiteral("mark")).toString(), it.key()));
        }
    }
    return out;
}

namespace {

constexpr qsizetype kMarkParts = 7;

void
append_mark(const dsd_file_mark_t& mark, QStringList* parts) {
    const dsd_file_object_t& object = mark.object;
    const QByteArray id(reinterpret_cast<const char*>(object.id), sizeof object.id);
    *parts << QString::number(object.kind) << QString::number(object.volume) << QString::fromLatin1(id.toHex())
           << QString::number(mark.identity.kind) << QString::number(mark.identity.size)
           << QString::number(mark.identity.mtime_s) << QString::number(mark.identity.mtime_ns);
}

dsd_file_mark_t
read_mark(const QStringList& parts, qsizetype first) {
    dsd_file_mark_t mark = {};
    const QByteArray id = QByteArray::fromHex(parts.at(first + 2).toLatin1());
    if (id.size() != static_cast<qsizetype>(sizeof mark.object.id)) {
        return mark;
    }
    std::copy(id.cbegin(), id.cend(), mark.object.id);
    mark.object.kind = parts.at(first).toInt();
    mark.object.volume = parts.at(first + 1).toULongLong();
    mark.identity.kind = parts.at(first + 3).toInt();
    mark.identity.size = parts.at(first + 4).toLongLong();
    mark.identity.mtime_s = parts.at(first + 5).toLongLong();
    mark.identity.mtime_ns = parts.at(first + 6).toInt();
    return mark;
}

QString
reason_of(Status status) {
    switch (status) {
        case Status::Clash: return QStringLiteral("clash");
        case Status::Deleted: return QStringLiteral("deleted");
        case Status::OtherLibrary: return QStringLiteral("other-library");
        case Status::InUse: return QStringLiteral("in-use");
        default: return QString();
    }
}

} // namespace

QString
file_mark_text(const dsd_file_mark_t& file, const dsd_file_mark_t& record) {
    QStringList parts;
    append_mark(file, &parts);
    append_mark(record, &parts);
    return parts.join(QLatin1Char(' '));
}

dsd_library::PickedFile
picked_file(const QString& path, const QString& mark, const QString& key) {
    dsd_library::PickedFile out;
    out.path = to_text(path);
    out.key = to_text(key);
    const QStringList parts = mark.split(QLatin1Char(' '));
    if (parts.size() == 2 * kMarkParts) {
        out.mark = read_mark(parts, 0);
        out.record = read_mark(parts, kMarkParts);
    }
    return out;
}

QVariantMap
shared_answer(const dsd_library::Saved& saved, const QString& name) {
    QVariantList users;
    for (const dsd_library::ListUser& user : saved.users) {
        users.append(QVariantMap{{QStringLiteral("uid"), to_qstring(user.uid)},
                                 {QStringLiteral("name"), to_qstring(user.name)}});
    }
    return {{QStringLiteral("ok"), saved.status == Status::Ok},
            {QStringLiteral("uncertain"), saved.status == Status::MaybeSaved},
            {QStringLiteral("text"), session_sentence(dsd_library::library_said(saved, to_text(name)))},
            {QStringLiteral("uid"), to_qstring(saved.uid)},
            {QStringLiteral("reason"), reason_of(saved.status)},
            {QStringLiteral("users"), users}};
}

} // namespace dsd_qt
