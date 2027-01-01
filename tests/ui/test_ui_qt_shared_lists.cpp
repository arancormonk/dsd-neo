// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The window's side of the library that the programs share: what the models of saved systems and scan lists build on. */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QFile>
#include <QIODevice>
#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cstdio>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "session_input_qt.h"
#include "shared_lists.h"

using dsd_library::Library;
using dsd_library::Row;
using dsd_library::Saved;
using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::SharedLists;
using dsd_qt::SharedRow;
using dsd_qt::to_text;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

bool
write_file(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

/* The fields of @p record; a failure when it has none to give. */
dsd_library::Fields
fields_of(const QJsonObject& record) {
    dsd_library::Fields fields;
    expect("the fields of a record", dsd_qt::shared_fields(Store::Systems, record, &fields));
    return fields;
}

Row
draft_of(const QJsonObject& record, const Library& library) {
    Row row;
    row.mark = library.mark();
    row.uid = to_text(record.value(QStringLiteral("uid")).toString());
    row.fields = fields_of(record);
    return row;
}

/* The records go from the library to Qt and back without a change, members that the window does not know included. */
void
test_records() {
    const QJsonObject record{{QStringLiteral("uid"), QStringLiteral("0b0b0b0b-0000-4000-8000-000000000001")},
                             {QStringLiteral("name"), QStringLiteral("Räume \"A\"")},
                             {QStringLiteral("trunking"), true},
                             {QStringLiteral("siteLat"), 12.25},
                             {QStringLiteral("rrSiteFreqsHz"), QJsonArray{851012500, 851037500}},
                             {QStringLiteral("encKeyValue"), QStringLiteral("made up")},
                             {QStringLiteral("later"), QJsonObject{{QStringLiteral("than"), QStringLiteral("this")}}}};
    const Row row{{}, to_text(record.value(QStringLiteral("uid")).toString()), fields_of(record)};
    expect("a field for each member", row.fields.size() == static_cast<std::size_t>(record.size()));
    expect("and back", dsd_qt::shared_objects(Store::Systems, {row, row}) == QJsonArray({record, record}));
    expect("none", dsd_qt::shared_objects(Store::Systems, {}).isEmpty() && fields_of(QJsonObject()).empty());

    // A number beyond a double, which Qt does not read: the rest of the record and the other records are there.
    Row odd = row;
    const std::string number = "1e999";
    odd.fields[u"later"] = dsd_library::Json(number.begin(), number.end());
    QJsonObject without = record;
    without.remove(QStringLiteral("later"));
    expect("all but what Qt cannot read",
           dsd_qt::shared_objects(Store::Systems, {row, odd}) == QJsonArray({record, without}));
    dsd_library::Fields draft;
    expect("which no edit writes over",
           dsd_qt::shared_changes(Store::Systems, odd, {{QStringLiteral("later"), 1}}, &draft) == Status::CannotRead
               && dsd_qt::shared_changes(Store::Systems, odd, {{QStringLiteral("name"), 1}}, &draft) == Status::Ok);
    expect("more than a store can hold",
           !dsd_qt::shared_fields(Store::Systems, {{QStringLiteral("name"), QString(17 << 20, u'x')}}, &draft));

    QJsonObject edited = record;
    edited.insert(QStringLiteral("name"), QStringLiteral("B"));
    edited.insert(QStringLiteral("gainDb"), 20);
    edited.insert(QStringLiteral("trunking"), true);
    expect("what an edit changed",
           dsd_qt::changed_members(record, edited)
               == QJsonObject({{QStringLiteral("name"), QStringLiteral("B")}, {QStringLiteral("gainDb"), 20}}));
}

/* The mark of a picked file goes through QML as a text, and is the library's again after it. */
void
test_picked_files(const QString& folder) {
    const QString path = folder + QStringLiteral("/picked.csv");
    expect("a file with its record", write_file(path, "id,mode,name\n1,A,One\n") && write_file(path + ".rr", "kind"));
    const dsd_library::PickedFile now = dsd_library::pick_file(to_text(path));
    const QString mark = dsd_qt::file_mark_text(now.mark, now.record);
    const dsd_library::PickedFile read = dsd_qt::picked_file(path, mark, QStringLiteral("groupCsvPath"));
    expect("the same file with the same record", dsd_file_mark_same(&now.mark, &read.mark) == 1
                                                     && dsd_file_mark_same(&now.record, &read.record) == 1
                                                     && read.path == now.path && read.key == u"groupCsvPath");
    for (const QString& none : {QString(), QStringLiteral("1 2 3"), QString(mark).replace(0, 1, QStringLiteral("x"))}) {
        const dsd_library::PickedFile file = dsd_qt::picked_file(path, none);
        expect("no mark is no file", dsd_file_mark_same(&now.mark, &file.mark) == 0);
    }

    const QVariantMap file{{QStringLiteral("path"), path}, {QStringLiteral("mark"), mark}};
    QVariantMap edit{{QStringLiteral("groupCsvPath"), path},
                     {QStringLiteral("chanCsvPath"), QStringLiteral("another")},
                     {QStringLiteral("pickedFiles"), QVariantMap{{QStringLiteral("groupCsvPath"), file},
                                                                 {QStringLiteral("chanCsvPath"), file},
                                                                 {QStringLiteral("srcCsvPath"), file}}}};
    const std::vector<dsd_library::PickedFile> files = dsd_qt::take_picked(&edit);
    expect("only what the record names", files.size() == 1 && files.front().key == u"groupCsvPath"
                                             && dsd_file_mark_same(&files.front().mark, &now.mark) == 1);
    expect("they are no field", edit.size() == 2 && dsd_qt::take_picked(&edit).empty());
}

/* QML can do nothing with "opened" but hand it on, and it is the same record then: through a copied object, a list and a
 * property. */
void
test_opened_goes_through_qml() {
    const dsd_qt::OpenedRecord row = dsd_qt::open_record(std::make_shared<const Row>(Row{"mark", u"uid", {}}));
    const QVariantMap form{{QStringLiteral("name"), QStringLiteral("A")},
                           {QStringLiteral("opened"), QVariant::fromValue(row)}};
    QJSEngine engine;
    const QJSValue save = engine.evaluate(
        QStringLiteral("(function (form) { var kept = form; var out = Object.assign({}, kept, {name: 'B'});"
                       " return [out, {opened: kept.opened}]; })"));
    const QVariantList said = save.call({engine.toScriptValue(form)}).toVariant().toList();
    expect("two edits", said.size() == 2);
    for (const QVariant& edit : said) {
        QVariantMap map = edit.toMap();
        expect("the record it was opened with",
               dsd_qt::take_opened(&map) == row && !map.contains(QStringLiteral("opened")));
    }
    QVariantMap without{{QStringLiteral("opened"), QStringLiteral("a text")}};
    expect("none", dsd_qt::take_opened(&without) == nullptr && dsd_qt::take_opened(&without) == nullptr);
    QVariantMap fresh{{QStringLiteral("opened"), QVariant::fromValue(dsd_qt::open_record(nullptr))}};
    expect("nor one of a new record", dsd_qt::take_opened(&fresh) == nullptr);
}

void
test_answers() {
    const auto answer = [](Status status) {
        Saved saved;
        saved.status = status;
        saved.uid = u"uid";
        return dsd_qt::shared_answer(saved);
    };
    const QVariantMap ok = answer(Status::Ok);
    expect("saved", ok.value("ok").toBool() && !ok.value("uncertain").toBool() && ok.value("text").toString().isEmpty()
                        && ok.value("uid") == "uid");
    const QVariantMap maybe = answer(Status::MaybeSaved);
    expect("uncertain is neither", !maybe.value("ok").toBool() && maybe.value("uncertain").toBool()
                                       && !maybe.value("text").toString().isEmpty());
    for (const auto& reason : std::vector<std::pair<Status, const char*>>{{Status::Clash, "clash"},
                                                                          {Status::Deleted, "deleted"},
                                                                          {Status::OtherLibrary, "other-library"},
                                                                          {Status::Busy, ""},
                                                                          {Status::Failed, ""}}) {
        const QVariantMap refused = answer(reason.first);
        expect("refused", !refused.value("ok").toBool() && !refused.value("uncertain").toBool()
                              && !refused.value("text").toString().isEmpty()
                              && refused.value("reason") == QLatin1String(reason.second));
    }
    Saved used;
    used.status = Status::InUse;
    used.users = {{u"list", u"Evening"}};
    const QVariantMap in_use = dsd_qt::shared_answer(used, QStringLiteral("County"));
    const QVariantMap user = in_use.value("users").toList().value(0).toMap();
    expect("who needs it", in_use.value("reason") == "in-use" && user.value("uid") == "list"
                               && user.value("name") == "Evening"
                               && in_use.value("text").toString().contains(QStringLiteral("County")));
}

/* A save through one library leaves what is shown as it was, until it is read again. */
void
test_the_library() {
    dsd_file_lock* lock = nullptr;
    (void)dsd_managed_lock(0, dsd_realtime_mono_ns() + 20000000000ULL, &lock);
    SharedLists* const lists = SharedLists::instance();
    const bool nothing = lists != nullptr && lists->shown().mark().empty() && lists->isUnread(Store::Systems);
    dsd_file_lock_release(lock);
    expect("nothing is known while another program has the lock", nothing);
    expect("there is one", lists != nullptr && lists == SharedLists::instance());
    if (lists == nullptr) {
        return;
    }
    lists->readIfUnread(Store::Systems);
    expect("an empty library", !lists->isUnread(Store::Systems) && lists->shown().rows(Store::Systems).empty()
                                   && !lists->shown().mark().empty());
    int told = 0;
    auto owner = std::make_unique<QObject>();
    lists->whenRead(owner.get(), [&told] { told++; });

    const QJsonObject record{{QStringLiteral("name"), QStringLiteral("A")}};
    const Saved saved = lists->add(Store::Systems, nullptr, {draft_of(record, lists->shown())}, {}, nullptr);
    const SharedRow row = lists->saved(Store::Systems, dsd_qt::to_qstring(saved.uid));
    expect("added", saved.status == Status::Ok && row != nullptr && row->mark == lists->shown().mark());
    expect("one that is not there", lists->saved(Store::Systems, QStringLiteral("none")) == nullptr);
    expect("what is shown is old now",
           told == 0 && lists->shown().rows(Store::Systems).empty() && lists->shown().changed(false));
    lists->readAgain();
    expect("read again", told == 1 && lists->shown().rows(Store::Systems).size() == 1 && !lists->shown().changed(true));
    lists->readIfUnread(Store::Systems);
    expect("once is enough", told == 1);
    owner.reset();
    lists->readAgain();
    expect("a model that is gone is not told", told == 1);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("shared-lists-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;

    test_records();
    test_picked_files(folder.path());
    test_opened_goes_through_qml();
    test_answers();
    expect("none on the window's own lists", SharedLists::instance() == nullptr);
    const QString config = folder.filePath(QStringLiteral("config"));
    const int end = dsd_test_library_or_end(folder.path(), config);
    if (end < 0) {
        test_the_library();
        dsd_test_leave_library(config);
    }
    return g_failures != 0 ? 1 : end < 0 ? 0 : end;
}
