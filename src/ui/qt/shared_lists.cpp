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
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>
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
SharedLists::lookAgain(bool content) {
    if (content || m_shown.reading() == Status::Busy || m_shown.changed(false)) {
        readAgain();
    }
}

Status
SharedLists::lookFor(Store store, const OpenedRecord& form) {
    readAgain();
    const SharedRow opened = opened_row(form);
    if (m_shown.reading() != Status::Ok || isUnread(store) || !opened) {
        return m_shown.reading() == Status::Busy ? Status::Busy : Status::CannotRead;
    }
    return m_shown.mark() != opened->mark                ? Status::OtherLibrary
           : m_shown.find(store, opened->uid) == nullptr ? Status::Deleted
                                                         : Status::Ok;
}

void
SharedLists::readIfUnread(Store store) {
    if (isUnread(store)) {
        readAgain();
    }
}

OpenedRecord
open_record(const SharedRow& row) {
    auto form = std::make_shared<Opened>();
    if (row) {
        form->rows.push_back(row);
        form->first = row;
    }
    return form;
}

SharedRow
opened_row(const OpenedRecord& form) {
    return form && !form->rows.empty() ? form->rows.front() : nullptr;
}

namespace {

/* Puts the fields of @p draft into @p fields, with what follows from them. */
void
put_in(Store store, const dsd_library::Fields& draft, dsd_library::Fields* fields) {
    const dsd_library::Fields before = *fields;
    for (const auto& field : draft) {
        (*fields)[field.first] = field.second;
    }
    dsd_library::settle(store, before, draft, fields);
}

/* The form has what it saved. */
void
take_saved(Store store, const std::vector<dsd_library::Row>& saved, Opened* form) {
    for (const dsd_library::Row& one : saved) {
        const auto at = std::find_if(form->rows.begin(), form->rows.end(),
                                     [&one](const SharedRow& row) { return row->uid == one.uid; });
        if (at == form->rows.end()) {
            form->rows.push_back(std::make_shared<const dsd_library::Row>(one));
            continue;
        }
        dsd_library::Row next = **at;
        put_in(store, one.fields, &next.fields);
        *at = std::make_shared<const dsd_library::Row>(std::move(next));
    }
}

const dsd_library::Row*
find_in(const std::vector<dsd_library::Row>& rows, const dsd_library::Text& uid) {
    const auto at =
        std::find_if(rows.begin(), rows.end(), [&uid](const dsd_library::Row& row) { return row.uid == uid; });
    return at != rows.end() ? &*at : nullptr;
}

dsd_library::Saved
only(Status status) {
    dsd_library::Saved out;
    out.status = status;
    return out;
}

/* What a record says of a save that was to change it. */
enum class Tells { Arrived, Not, Nothing };

/* Whether the profile @p now is what @p tried would have made of it. Each save gives it a reference of its own, or else, when
   it only compiles what is stored, files of its own. Nothing else tells: another program can have saved the same. */
bool
is_that_try(const dsd_library::Row& tried, const dsd_library::Row& now) {
    const char16_t* const own = tried.fields.count(u"runtimeRef") != 0 ? u"runtimeRef" : u"compiled";
    const auto wanted = tried.fields.find(own);
    const auto stored = now.fields.find(own);
    return wanted != tried.fields.end() && stored != now.fields.end() && wanted->second == stored->second;
}

/* What @p now, which was @p before, says of the edit @p tried of it: that it arrived when a field that was another one
   before is as it was tried, and nothing when no field was another one. */
Tells
look_at(Store store, const dsd_library::Row& before, const dsd_library::Row& tried, const dsd_library::Row* now) {
    dsd_library::Fields mine = before.fields;
    put_in(store, tried.fields, &mine);
    const std::vector<dsd_library::Text> wanted = dsd_library::differing_fields(store, before.fields, mine);
    if (wanted.empty() || now == nullptr) {
        return wanted.empty() ? Tells::Nothing : Tells::Not;
    }
    const std::vector<dsd_library::Text> others = dsd_library::differing_fields(store, mine, now->fields);
    const bool arrived = std::any_of(wanted.begin(), wanted.end(), [&others](const dsd_library::Text& key) {
        return std::find(others.begin(), others.end(), key) == others.end();
    });
    return arrived ? Tells::Arrived : Tells::Not;
}

} // namespace

Status
SharedLists::whatBecameOf(Store store, const Attempt& attempt) const {
    bool nothing = true;
    for (const dsd_library::Row& tried : attempt.tried) {
        const dsd_library::Row* const before = find_in(attempt.before, tried.uid);
        const dsd_library::Row* const now = m_saves.find(store, tried.uid);
        Tells tells = Tells::Not;
        if (attempt.removal) {
            // Of a damaged store nobody can tell that something is not there.
            const bool gone = now == nullptr && m_saves.state(store) == dsd_library::StoredRows::State::Whole;
            tells = before == nullptr ? Tells::Nothing : gone ? Tells::Arrived : Tells::Not;
        } else if (store == Store::Profiles) {
            tells = now != nullptr && is_that_try(tried, *now) ? Tells::Arrived : Tells::Not;
        } else if (before != nullptr) {
            tells = look_at(store, *before, tried, now);
        } else if (now != nullptr) {
            tells = Tells::Arrived; // the id of a new record was made at random here, so nobody else added one with it
        }
        if (tells == Tells::Arrived) {
            return Status::Ok;
        }
        nothing = nothing && tells == Tells::Nothing;
    }
    return nothing ? Status::MaybeSaved : Status::Failed;
}

dsd_library::Saved
SharedLists::lookAtOpen(Store store) {
    std::unique_ptr<Attempt>& open = m_open[static_cast<std::size_t>(store)];
    if (m_saves.load() != Status::Ok || m_saves.state(store) == dsd_library::StoredRows::State::CannotRead) {
        return only(Status::Busy);
    }
    const std::unique_ptr<Attempt> attempt = std::move(open);
    if (m_saves.mark() != attempt->mark) {
        return only(Status::OtherLibrary);
    }
    const Status status = whatBecameOf(store, *attempt);
    if (attempt->removal ? status == Status::Ok : status == Status::Failed) {
        removeMadeFor(store, attempt->tried);
    }
    if (status != Status::Ok) {
        return only(status);
    }
    const OpenedRecord form = attempt->form.lock();
    if (form && !attempt->removal) {
        take_saved(store, attempt->tried, form.get());
    }
    dsd_library::Saved out = only(Status::Ok);
    out.uid = attempt->tried.size() == 1 ? attempt->tried.front().uid : dsd_library::Text();
    return out;
}

void
SharedLists::removeMadeFor(Store store, std::vector<dsd_library::Row> rows) {
    for (dsd_library::Row& row : rows) {
        if (store != Store::Profiles || m_removesMade == nullptr || row.fields.count(u"compiled") == 0) {
            continue;
        }
        row.mark = m_saves.mark(); // they were made in the library that is there
        const dsd_library::Saved removed = (m_saves.*m_removesMade)(row);
        if (removed.status != Status::Ok) {
            m_keyFilesStay = true;
        }
    }
}

void
SharedLists::removeLeftKeyFiles() {
    if (!has_library() || !m_keyFilesStay || m_removesLeft == nullptr) {
        return;
    }
    m_keyFilesStay = (m_saves.*m_removesLeft)().status != Status::Ok;
}

Status
SharedLists::canChange() {
    if (!has_library()) {
        return Status::NotShared;
    }
    if (m_shown.may_change() == Status::ReadOnly) {
        readAgain(); // another program was busy as this one wanted a slot, and that can have been why
    }
    return m_shown.may_change();
}

bool
SharedLists::settle(Store store) {
    if (isOpen(store)) {
        if (lookAtOpen(store).status == Status::Busy) {
            return false;
        }
        readAgain();
    }
    return true;
}

dsd_library::Saved
SharedLists::carryOut(Store store, Attempt attempt, const Change& call) {
    m_wasUncertain = false;
    if (!has_library()) {
        return only(Status::NotShared);
    }
    if (isOpen(store)) {
        return only(Status::Busy);
    }
    dsd_library::Saved out = call(m_saves);
    m_wasUncertain = out.status == Status::MaybeSaved;
    if (out.status == Status::OtherLibrary) {
        readAgain(); // what is shown is of the one before
    }
    if (out.status == Status::Ok && !attempt.removal) {
        if (const OpenedRecord form = attempt.form.lock()) {
            take_saved(store, attempt.tried, form.get());
        }
    }
    if (out.status != Status::MaybeSaved) {
        if (out.status == Status::Ok && attempt.removal) {
            removeMadeFor(store, attempt.tried);
        }
        return out;
    }
    // Until it is read again the library has the records as they were when that write began.
    for (const dsd_library::Row& tried : attempt.tried) {
        if (const dsd_library::Row* const before = m_saves.find(store, tried.uid)) {
            attempt.before.push_back(*before);
        }
    }
    attempt.mark = m_saves.mark();
    m_open[static_cast<std::size_t>(store)] = std::make_unique<Attempt>(std::move(attempt));
    dsd_library::Saved found = lookAtOpen(store);
    if (found.status == Status::Busy) {
        return out;
    }
    if (found.status == Status::OtherLibrary) {
        readAgain();
    }
    found.kept_as = std::move(out.kept_as);
    return found;
}

dsd_library::Saved
SharedLists::change(Store store, const std::vector<dsd_library::Row>& tried, const Change& call) {
    return carryOut(store, {{}, {}, tried, {}, false}, call);
}

dsd_library::Saved
SharedLists::remove(Store store, const dsd_library::Row& opened, const std::vector<dsd_library::Text>& agreed) {
    return carryOut(store, {{}, {}, {opened}, {}, true},
                    [&](dsd_library::Library& library) { return library.remove(store, opened, agreed); });
}

Status
SharedLists::heard(Store store, const dsd_library::Row& row, qint64 when) {
    dsd_library::Row tried{row.mark, row.uid, {}};
    if (!shared_fields(store, {{QStringLiteral("lastHeard"), when}}, &tried.fields)) {
        return Status::Failed;
    }
    return change(store, {tried},
                  [&](dsd_library::Library& library) { return library.heard(store, row.mark, row.uid, when); })
        .status;
}

dsd_library::Saved
SharedLists::editAdded(Store store, const OpenedRecord& form, const std::vector<dsd_library::Row>& drafts,
                       const std::vector<dsd_library::PickedFile>& files) {
    std::vector<dsd_library::RecordEdit> edits;
    for (std::size_t i = 0; i < drafts.size(); ++i) {
        const dsd_library::Row& was = *form->rows[i];
        dsd_library::Fields changed;
        for (const auto& field : drafts[i].fields) {
            const auto before = was.fields.find(field.first);
            if (field.first != u"uid" && (before == was.fields.end() || before->second != field.second)) {
                changed.insert(field);
            }
        }
        if (!changed.empty()) {
            edits.push_back({was, std::move(changed)});
        }
    }
    dsd_library::Saved out = only(Status::Ok);
    out.uid = drafts.size() == 1 ? form->rows.front()->uid : dsd_library::Text();
    for (const dsd_library::RecordEdit& next : edits) {
        const dsd_library::Saved one = carryOut(
            store, {form, {}, {{next.opened.mark, next.opened.uid, next.draft}}, {}, false},
            [&](dsd_library::Library& library) { return library.save(store, next.opened, next.draft, files); });
        if (one.status == Status::MaybeSaved || one.status == Status::Busy) {
            return one;
        }
        out = one.status != Status::Ok && out.status == Status::Ok ? one : out;
    }
    return out;
}

dsd_library::Saved
SharedLists::add(Store store, const OpenedRecord& form, std::vector<dsd_library::Row> drafts,
                 const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check) {
    if (form && !form->rows.empty() && form->rows.size() == drafts.size()) {
        return editAdded(store, form, drafts, files);
    }
    if (form) {
        // What was tried for one library goes into no other one.
        form->mark = form->mark.empty() ? m_shown.mark() : form->mark;
        for (dsd_library::Row& draft : drafts) {
            draft.mark = form->mark;
        }
    }
    return carryOut(store, {form, {}, drafts, {}, false},
                    [&](dsd_library::Library& library) { return library.add(store, drafts, files, check, nullptr); });
}

dsd_library::Saved
SharedLists::edit(Store store, const OpenedRecord& form, const QJsonObject& was, const QJsonObject& edited,
                  const std::vector<dsd_library::PickedFile>& files, const dsd_library::Library::Check& check,
                  bool insists, const SharedRow& seen) {
    const SharedRow opened = form->rows.front();
    dsd_library::Fields draft;
    const Status status = shared_changes(store, *opened, changed_members(was, edited), &draft);
    if (status != Status::Ok) {
        m_wasUncertain = false;
        return only(status);
    }
    return carryOut(store, {form, {}, {{opened->mark, opened->uid, draft}}, {}, false},
                    [&](dsd_library::Library& library) {
                        return library.save(store, *opened, draft, files, check, insists, seen.get());
                    });
}

namespace {

/* The records in @p text; the settings are one object, and not in a list. */
QJsonArray
array_of(const dsd_library::Json& text) {
    const QJsonDocument document =
        QJsonDocument::fromJson(QByteArray::fromRawData(text.data(), static_cast<qsizetype>(text.size())));
    return document.isObject() ? QJsonArray{document.object()} : document.array();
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
    const bool alone = store == Store::Settings;
    QByteArray text =
        (alone ? QJsonDocument(record) : QJsonDocument(QJsonArray{record})).toJson(QJsonDocument::Compact);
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
same_record(const SharedRow& shown, const dsd_library::Row& read) {
    return shown && shown->uid == read.uid && shown->mark == read.mark && shown->fields == read.fields;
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

OpenedRecord
take_opened(QVariantMap* edit) {
    const auto form = edit->take(QStringLiteral("opened")).value<OpenedRecord>();
    return opened_row(form) ? form : nullptr;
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

bool
was_changed_meanwhile(const QVariantMap& said) {
    const QString reason = said.value(QStringLiteral("reason")).toString();
    return reason == reason_of(Status::Clash) || reason == reason_of(Status::Deleted);
}

void
put_question(Store store, const dsd_library::Saved& saved, QVariantMap* said) {
    if (saved.status != Status::Clash || saved.present.uid.empty()) {
        return;
    }
    QStringList words;
    for (const std::string& word : dsd_library::clash_words(store, saved.replaced)) {
        words.append(QString::fromStdString(word));
    }
    if (!words.isEmpty()) {
        said->insert(QStringLiteral("question"), session_sentence({dsd_session::MessageId::LibraryClashOf,
                                                                   {to_text(words.join(QStringLiteral(", ")))}}));
    }
    said->insert(QStringLiteral("theirs"),
                 QVariant::fromValue(std::make_shared<const dsd_library::Row>(saved.present)));
}

QVariantMap
own_lists_refusal() {
    dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON;
    if (dsd_library::source() != DSD_APP_LISTS_OLD || dsd_app_old_lists_may_change(&why) != 0) {
        return {};
    }
    const QString text = session_sentence(dsd_library::old_change_said(why));
    LOG_WARN("A list of the window's own was not changed: %s\n", qUtf8Printable(text));
    return {{QStringLiteral("ok"), false}, {QStringLiteral("uncertain"), false}, {QStringLiteral("text"), text}};
}

} // namespace dsd_qt
