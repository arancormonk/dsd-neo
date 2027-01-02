// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ScanListsModel on the library that the programs share: what the other program changes meanwhile, and the three answers
 * of a save. */

#include <QAbstractListModel>
#include <QByteArray>
#include <QChar>
#include <QDebug>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <utility>

#include "scan_lists_model.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_models_checks.h"

using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::ScanListsModel;
using dsd_qt::SharedLists;

namespace {

QString
said(const ScanListsModel& model, const char* key) {
    return model.lastSave().value(QLatin1String(key)).toString();
}

QJsonObject
entry(int number) {
    return {{"uid", QStringLiteral("0d0d0d0d-0000-4000-8000-00000000000%1").arg(number)},
            {"kind", "freq"},
            {"name", QStringLiteral("Entry %1").arg(number)},
            {"protocol", "dmr"},
            {"freqMhz", "460.5"},
            {"enabled", true},
            {"later", "kept"}};
}

QJsonObject
evening() {
    return {{"name", "Evening"}, {"sourceType", "usb"}, {"entries", QJsonArray{entry(1), entry(2)}}};
}

/* An edit has only what the user changed, whatever the form hands back, and members that the window does not know stay. */
void
test_edit() {
    OtherProgram other(Store::ScanLists);
    const QString first = other.add({{"name", "First"}});
    const QString uid = other.add(evening());
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    const int row = model.rowForUid(uid);
    QVariantMap form = model.get(row);
    expect("the other changes the dwell", other.change(uid, {{"defaultDwellMs", 900}, {"later", 7}}) == Status::Ok
                                              && other.remove(first) == Status::Ok);
    SharedLists::instance()->readAgain();
    QVariantList entries = form.value("entries").toList();
    QVariantMap second = entries.at(1).toMap();
    second.insert("name", "Mine");
    entries[1] = second;
    form.insert("entries", entries);
    int changed = -1;
    QObject::connect(&model, &ScanListsModel::dataChanged, &model,
                     [&changed](const QModelIndex& from) { changed = from.row(); });
    expect("saved, though it is another row now",
           model.update(row, form) && changed == row - 1 && model.lastSave().value("ok").toBool());
    const QJsonObject stored = other.stored(uid);
    const QJsonArray kept = stored.value("entries").toArray();
    expect("both are stored", stored.value("defaultDwellMs") == 900 && stored.value("later") == 7 && kept.size() == 2
                                  && kept.at(1).toObject().value("name") == "Mine"
                                  && kept.at(1).toObject().value("later") == "kept"
                                  && kept.at(0).toObject().value("later") == "kept");
    expect("and shown", model.getByUid(uid).value("defaultDwellMs") == 900
                            && model.getByUid(uid).value("entries").toList().at(1).toMap().value("name") == "Mine");

    (void)other.change(uid, {{"name", "Theirs"}});
    expect("a clash", !model.update(row - 1, {{"name", "Mine"}}) && said(model, "reason") == "clash"
                          && !said(model, "text").isEmpty() && model.getByUid(uid).value("name") == "Theirs");
    const QVariantMap before = model.getByUid(uid);
    expect("removed there",
           other.remove(uid) == Status::Ok && !model.update(row - 1, before) && said(model, "reason") == "deleted");
    SharedLists::instance()->readAgain();
    expect("and not in the list", !model.update(0, before) && said(model, "reason") == "deleted");
}

void
test_add_and_remove() {
    OtherProgram other(Store::ScanLists);
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    QVariantMap form = model.newDraft();
    form.insert("name", "New");
    form.insert("lastHeard", 77);
    const QString path = make_import(QStringLiteral("names.csv"), "id,mode,name\n1,A,One\n");
    form.insert("groupCsvPath", path);
    expect("not without the mark of its file", !model.add(form) && !said(model, "text").isEmpty());
    const dsd_library::PickedFile file = dsd_library::pick_file(dsd_qt::to_text(path));
    form.insert("pickedFiles",
                QVariantMap{{"groupCsvPath",
                             QVariantMap{{"path", path}, {"mark", dsd_qt::file_mark_text(file.mark, file.record)}}}});
    expect("added", model.add(form) && model.count() == 1 && other.count() == 1);
    const QString uid = model.get(0).value("uid").toString();
    expect("as the store has it", uid == form.value("uid") && other.stored(uid).value("groupCsvPath") == path
                                      && other.stored(uid).value("lastHeard") == 0
                                      && !other.stored(uid).contains("opened"));
    form.remove("groupCsvPath");
    form.insert("form", model.newDraft().value("form"));
    expect("a copy is another list", model.add(form) && model.count() == 2 && model.get(1).value("uid") != uid);

    (void)other.change(uid, {{"name", "Theirs"}});
    expect("not one that was changed", !model.remove(0) && said(model, "reason") == "clash" && model.count() == 2);
    SharedLists::instance()->readAgain();
    expect("removed", model.remove(0) && other.stored(uid).isEmpty() && model.count() == 1 && model.remove(0)
                          && other.count() == 0);
}

/* Over what another program changed too: what the user changed of the list, and what it scans as a whole. */
void
test_mine_anyway() {
    OtherProgram other(Store::ScanLists);
    const auto entry = [](const char* id, const char* name) {
        return QJsonObject{{"uid", QStringLiteral("0c0c0c0c-0000-4000-8000-00000000000%1").arg(QLatin1String(id))},
                           {"kind", "freq"},
                           {"name", name},
                           {"protocol", "dmr"},
                           {"freqMhz", "460.5"},
                           {"enabled", true}};
    };
    const QString uid =
        other.add({{"name", "Evening"}, {"sourceType", "usb"}, {"entries", QJsonArray{entry("1", "One")}}});
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    QVariantMap form = model.getByUid(uid);
    form["name"] = "Mine";
    expect("theirs",
           other.change(uid, {{"name", "Theirs"}, {"defaultDwellMs", 900}, {"entries", QJsonArray()}}) == Status::Ok);
    expect("a clash", !model.update(model.rowForUid(uid), form));
    expect("what would be replaced", said(model, "question") == "Another program changed this too: name (now Theirs).");
    form["over"] = model.lastSave().value("theirs");
    expect("saved", model.update(model.rowForUid(uid), form));
    QJsonObject stored = other.stored(uid);
    expect("mine, and the rest of theirs", stored.value("name") == "Mine" && stored.value("defaultDwellMs") == 900
                                               && stored.value("entries").toArray().isEmpty());

    form = model.getByUid(uid);
    form["entries"] = QVariantList{entry("2", "Two").toVariantMap()};
    expect("a file there",
           other.change(uid, {{"targetSource", "csv"}, {"targetsCsvPath", "/elsewhere/t.csv"}}) == Status::Ok);
    expect("a clash of what it scans",
           !model.update(model.rowForUid(uid), form) && said(model, "question").endsWith(": what it scans."));
    form["over"] = model.lastSave().value("theirs");
    expect("saved over it", model.update(model.rowForUid(uid), form));
    stored = other.stored(uid);
    expect("the entries, and not the file",
           stored.value("targetSource") != "csv" && stored.value("entries").toArray().size() == 1);
    expect("tidy", other.remove(uid) == Status::Ok);
    SharedLists::instance()->readAgain();
}

/* What another program changed is told of the list that it changed, and no other card is made anew. */
void
test_what_is_told() {
    OtherProgram other(Store::ScanLists);
    const QString first = other.add({{"name", "First"}});
    const QString second = other.add({{"name", "Second"}});
    SharedLists::instance()->readAgain();
    const ScanListsModel model;
    QStringList told;
    QObject::connect(&model, &ScanListsModel::modelReset, &model, [&told] { told << "all"; });
    QObject::connect(&model, &ScanListsModel::countChanged, &model, [&told] { told << "count"; });
    QObject::connect(&model, &ScanListsModel::dataChanged, &model,
                     [&told](const QModelIndex& from, const QModelIndex& to) {
                         told << QStringLiteral("%1-%2").arg(from.row()).arg(to.row());
                     });
    SharedLists::instance()->readAgain();
    expect("nothing of what is the same", told.isEmpty());
    expect("theirs", other.change(second, {{"name", "Theirs"}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("the one", told == QStringList{"1-1"} && model.get(1).value("name") == "Theirs");
    told.clear();
    // Two next to each other are told as one, and whoever hears of them sees both.
    QString seen;
    QObject::connect(&model, &ScanListsModel::dataChanged, &model, [&model, &seen] {
        seen += model.get(0).value("name").toString() + model.get(1).value("name").toString();
    });
    expect("both of them",
           other.change(first, {{"name", "A"}}) == Status::Ok && other.change(second, {{"name", "B"}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("at once", told == QStringList{"0-1"} && seen == "AB");
    told.clear();
    {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
        SharedLists::instance()->readAgain();
        expect("that they cannot be read, once",
               told == QStringList{"count"} && model.isUnreadable() && model.count() == 2);
    }
    told.clear();
    SharedLists::instance()->readAgain();
    expect("and that they can be again", told == QStringList{"count"} && !model.isUnreadable());
    told.clear();
    expect("gone", other.remove(first) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("all when one is gone", told == QStringList({"all", "count"}) && model.count() == 1);
    expect("tidy", other.remove(second) == Status::Ok);
    SharedLists::instance()->readAgain();
}

void
test_uncertain() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::ScanLists);
        SharedLists::instance()->readAgain();
        ScanListsModel model;
        QVariantMap form = model.newDraft();
        form.insert("name", "New");
        form.insert("entries", evening().value("entries").toArray().toVariantList());
        {
            const UncertainSaves uncertain(happens);
            QVariantMap first = form;
            first.insert("form", model.newDraft().value("form"));
            expect("it can be read", model.add(first) == happens && model.count() == (happens ? 1 : 0)
                                         && !model.lastSave().value("uncertain").toBool());
        }
        while (model.count() != 0 && model.remove(0)) {}
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.add(form) && model.lastSave().value("uncertain").toBool());
        }
        expect("one at most", other.count() == (happens ? 1 : 0));
        form.insert("name", "Another name");
        expect("once more", model.add(form) && model.count() == 1 && model.lastSave().value("ok").toBool());
        const QString uid = said(model, "uid");
        const QJsonObject stored = other.stored(uid);
        expect("one, as the form is now",
               other.count() == 1 && stored.value("name") == "Another name"
                   && stored.value("entries").toArray().at(0).toObject().value("uid") == entry(1).value("uid")
                   && !stored.contains("form"));
        QVariantMap closed = model.newDraft();
        closed.insert("name", "New");
        expect("the closed form", model.add(closed) && other.count() == 2 && model.count() == 2);

        const QVariantMap opened = model.get(0);
        QVariantMap edit = opened;
        edit.insert("name", "Mine");
        {
            const UncertainSaves uncertain(happens, true);
            expect("no yes to an edit", !model.update(0, edit) && model.lastSave().value("uncertain").toBool());
            expect("nobody can read them", model.isUnreadable() && model.count() == 2 && !model.update(0, edit)
                                               && said(model, "reason").isEmpty());
        }
        expect("they are read again for the form", model.update(0, edit) && other.stored(uid).value("name") == "Mine");
        while (model.count() != 0 && model.remove(0)) {}
    }
}

/* It went in, and the other program changed it before the editor tries once more. */
void
test_uncertain_add_and_another_change() {
    OtherProgram other(Store::ScanLists);
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    QVariantMap form = model.newDraft();
    form.insert("name", "New");
    form.insert("entries", evening().value("entries").toArray().toVariantList());
    {
        const UnknownSave unknown(true);
        expect("no yes", !model.add(form));
    }
    const QString uid = said(model, "uid");
    form.insert("voiceOnly", true);
    expect("only the edit", model.add(form) && other.stored(uid).value("voiceOnly") == true && other.count() == 1);
    (void)other.change(uid, {{"defaultDwellMs", 900}, {"name", "Theirs"}});
    SharedLists::instance()->readAgain();
    form.insert("voiceOnly", false);
    expect("and the next one", model.add(form) && other.stored(uid).value("defaultDwellMs") == 900
                                   && other.stored(uid).value("name") == "Theirs"
                                   && other.stored(uid).value("voiceOnly") == false && model.count() == 1
                                   && model.get(0).value("name") == "Theirs");

    const QVariant asked = model.get(0).value("opened");
    (void)other.change(uid, {{"name", "Once more"}});
    SharedLists::instance()->readAgain();
    expect("not another version than was asked for",
           !model.remove(0, asked) && said(model, "reason") == "clash" && model.get(0).value("name") == "Once more");
    (void)other.change(uid, {{"name", "And again"}});
    expect("the list shows what is there then", !model.remove(0) && model.get(0).value("name") == "And again");
    {
        const UncertainSaves uncertain(true);
        model.touch(0);
    }
    expect("heard, as far as anybody can tell", model.get(0).value("lastHeard").toLongLong() > 0);
    expect("removed", model.remove(-1, model.get(0).value("opened")) && model.count() == 0 && other.count() == 0);
}

/* After an edit that nobody can tell the end of, the editor says something else of what was tried, with the same opened
 * list. What of it arrived is the user's own, and nobody else's change is lost. */
void
test_edit_after_an_uncertain_one() {
    struct Case {
        const char* what;
        QJsonObject others;
        const char* name;
        bool happens;
        bool saved;
    };

    const Case cases[] = {{"arrived, and changed back", {}, "Evening", true, true},
                          {"not arrived, and changed back", {}, "Evening", false, true},
                          {"arrived, and another field is another's", {{"defaultDwellMs", 900}}, "Evening", true, true},
                          {"arrived, and written over", {{"name", "Theirs"}}, "Mine", true, false}};
    for (const Case& one : cases) {
        OtherProgram other(Store::ScanLists);
        const QString uid = other.add(evening());
        SharedLists::instance()->readAgain();
        ScanListsModel model;
        const QVariantMap opened = model.get(0);
        QVariantMap form = opened;
        QVariantList entries = form.value("entries").toList();
        QVariantMap first = entries.at(0).toMap();
        first.insert("name", "Night");
        entries[0] = first;
        form.insert("entries", entries);
        for (const char* const name : {"Night", "Midnight"}) { // the second is as uncertain, and begins with the first
            form.insert("name", name);
            const UnknownSave unknown(one.happens);
            expect(one.what, !model.update(0, form) && model.lastSave().value("uncertain").toBool());
        }
        expect("tried", other.stored(uid).value("name") == (one.happens ? "Midnight" : "Evening"));
        if (!one.others.isEmpty()) {
            expect("the other's", other.change(uid, one.others) == Status::Ok);
        }
        form = opened;
        form.insert("name", one.name);
        expect(one.what, model.update(0, form) == one.saved && (one.saved || said(model, "reason") == "clash"));
        const QJsonObject stored = other.stored(uid);
        const QJsonObject entry = stored.value("entries").toArray().at(0).toObject();
        expect(one.what, stored.value("name") == (one.saved ? "Evening" : "Theirs")
                             && stored.value("defaultDwellMs").toInt() == one.others.value("defaultDwellMs").toInt()
                             && (!one.saved || (entry.value("name") != "Night" && entry.value("later") == "kept")));
        (void)other.remove(uid);
    }
}

/* The list that an open save was about, where it is by now: heard, edited, and removed by its user. */
void
test_an_open_save_comes_first() {
    OtherProgram other(Store::ScanLists);
    const QString before[] = {other.add({{"name", "First"}}), other.add({{"name", "Second"}})};
    const QString uid = other.add(evening());
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    const auto open_save = [&model](int row, const char* name) {
        const UnknownSave unknown(true);
        expect("no yes", !model.update(row, {{"name", name}}) && model.lastSave().value("uncertain").toBool());
    };
    open_save(2, "Mine");
    (void)other.remove(before[0]);
    model.touch(2);
    expect("heard", other.stored(uid).value("lastHeard").toInteger() > 0 && other.stored(uid).value("name") == "Mine"
                        && model.count() == 2 && model.get(1).value("name") == "Mine");
    open_save(1, "Night");
    (void)other.remove(before[1]);
    expect("edited", model.update(1, {{"voiceOnly", true}}) && other.stored(uid).value("voiceOnly") == true
                         && other.stored(uid).value("name") == "Night" && model.count() == 1);
    open_save(0, "Day");
    expect("one that was shown as it was is shown first",
           !model.remove(0) && said(model, "reason") == "clash" && model.get(0).value("name") == "Day");
    expect("and removed", model.remove(0) && model.count() == 0 && other.count() == 0);
}

/* A number in one of its entries that Qt cannot read: the editor shows none of them, so it writes over none. */
void
test_edit_of_what_cannot_be_shown() {
    OtherProgram other(Store::ScanLists);
    const QString uid = other.add(evening());
    expect("a list of later", other.put_odd_number(uid, u"entries", "[{\"kind\":\"freq\",\"later\":", "}]"));
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    QVariantMap form = model.get(0);
    form.insert("name", "Mine");
    expect("all but the entries",
           model.count() == 1 && model.update(0, form) && other.stored(uid).value("name") == "Mine");
    form = model.get(0);
    form.insert("entries", evening().value("entries").toArray().toVariantList());
    form.insert("name", "Once more");
    expect("not the entries", !model.update(0, form)
                                  && model.lastSave().value("text").toString().contains("cannot be read")
                                  && other.stored(uid).value("name") == "Mine");
    (void)other.remove(uid);
}

/* More than a store can hold is refused, and is no list without anything in it. */
void
test_too_large() {
    OtherProgram other(Store::ScanLists);
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    QVariantMap form = model.newDraft();
    form.insert("name", QString(17 << 20, u'x'));
    expect("not added", !model.add(form) && !said(model, "text").isEmpty() && other.count() == 0);
    form.insert("name", "Evening");
    expect("added", model.add(form));
    expect("not saved", !model.update(0, {{"name", QString(17 << 20, u'x')}}) && !said(model, "text").isEmpty()
                            && model.get(0).value("name") == "Evening");
    expect("removed", model.remove(0));
}

/* The lists cannot be read: there is no row to remove, which is said, and a new one comes beside what was there. */
void
test_changes_of_an_unread_list() {
    OtherProgram other(Store::ScanLists);
    const QString uid = other.add(evening());
    const auto fail = [] {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
    };
    fail();
    ScanListsModel model;
    expect("unreadable", model.isUnreadable() && model.count() == 0);
    expect("no row to remove", !model.remove(model.rowForUid(uid)) && !said(model, "text").isEmpty());
    expect("now there is", !model.isUnreadable() && model.count() == 1 && model.remove(model.rowForUid(uid)));
    (void)other.add({{"name", "Evening"}});
    SharedLists::instance()->readAgain();
    fail();
    expect("what was shown stays", model.isUnreadable() && model.count() == 1);
    QVariantMap draft = model.newDraft();
    draft.insert("name", "Mine");
    expect("added beside it", model.add(draft) && model.count() == 2 && other.count() == 2);
    while (model.count() != 0 && model.remove(0)) {}
}

void
test_touch_and_whole_lists() {
    OtherProgram other(Store::ScanLists);
    const QString uid = other.add({{"name", "Evening"}, {"groupCsvPath", "/elsewhere/a.csv"}});
    SharedLists::instance()->readAgain();
    ScanListsModel model;
    (void)other.change(uid, {{"name", "Theirs"}});
    model.touch(0);
    expect("heard, whatever else changed", other.stored(uid).value("lastHeard").toInteger() > 0
                                               && model.get(0).value("lastHeard").toLongLong() > 0
                                               && model.lastSave().isEmpty());
    expect("not the store as a whole", !model.clearCsvPath("/elsewhere/a.csv")
                                           && other.stored(uid).value("groupCsvPath") == "/elsewhere/a.csv"
                                           && !model.uidsRepaired());
    (void)other.remove(uid);
}

} // namespace

void
check_shared_scan_lists() {
    test_edit();
    test_add_and_remove();
    test_what_is_told();
    test_mine_anyway();
    test_uncertain();
    test_uncertain_add_and_another_change();
    test_edit_after_an_uncertain_one();
    test_an_open_save_comes_first();
    test_edit_of_what_cannot_be_shown();
    test_too_large();
    test_changes_of_an_unread_list();
    test_touch_and_whole_lists();
}
