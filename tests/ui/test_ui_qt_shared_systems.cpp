// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* SavedSystemsModel on the library that the programs share: what the other program changes meanwhile, and the three
 * answers of a save. That it does there what it does on the window's own lists is UI_QT_PERSISTENCE_LIBRARY's. */

#include <QAbstractListModel>
#include <QByteArray>
#include <QChar>
#include <QDateTime>
#include <QDebug>
#include <QFile>
#include <QHash>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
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
#include <QtGlobal>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_models_checks.h"

using dsd_library::Library;
using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::SavedSystemsModel;
using dsd_qt::SharedLists;

namespace {

QString
said(const SavedSystemsModel& model, const char* key) {
    return model.lastSave().value(QLatin1String(key)).toString();
}

QString
mark_now(const QString& path) {
    const dsd_library::PickedFile file = dsd_library::pick_file(dsd_qt::to_text(path));
    return dsd_qt::file_mark_text(file.mark, file.record);
}

/* A system of a site, and the same one to begin each check with. */
const QJsonObject&
site() {
    static const QJsonObject record{{QStringLiteral("name"), QStringLiteral("County — North")},
                                    {QStringLiteral("sourceType"), QStringLiteral("usb")},
                                    {QStringLiteral("freqMhz"), QStringLiteral("851.0125")},
                                    {QStringLiteral("siteName"), QStringLiteral("North")},
                                    {QStringLiteral("rrSid"), 12},
                                    {QStringLiteral("rrSiteId"), 3}};
    return record;
}

/* Another program has the lock as the window starts: the lists say that they could not be read, and the first thing that
 * is added to one is there beside what it had. To be the first case: a window reads the library once by itself. */
void
test_the_lock_is_held_at_the_start() {
    OtherProgram other(Store::Systems);
    OtherProgram lists(Store::ScanLists);
    const QString uid = other.add(site());
    const QString list = lists.add({{"name", "Evening"}});
    auto held = std::make_unique<HeldLock>();
    SavedSystemsModel model;
    const dsd_qt::ScanListsModel scanLists;
    expect("not read", model.count() == 0 && model.isUnreadable() && !model.storeLoaded() && scanLists.count() == 0
                           && scanLists.isUnreadable());
    const QVariantMap mine{{"name", "Mine"}};
    expect("nor can anything be added", !model.add(mine) && !said(model, "text").isEmpty() && model.isUnreadable());
    held.reset();
    expect("added", model.add(mine) && model.count() == 2 && !model.isUnreadable() && model.rowForUid(uid) == 0
                        && other.count() == 2);
    expect("the other list is read with it", scanLists.count() == 1 && !scanLists.isUnreadable());
    while (model.count() != 0 && model.remove(0)) {}
    expect("nothing is left", other.count() == 0 && lists.remove(list) == Status::Ok);
}

/* The systems cannot be read: there is no row to remove, which is said, and the next time there is. */
void
test_changes_of_an_unread_list() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    const auto fail = [] {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
    };
    fail();
    SavedSystemsModel model;
    expect("unreadable", model.isUnreadable() && model.count() == 0);
    expect("no row to remove", !model.remove(model.rowForUid(uid)) && !said(model, "text").isEmpty());
    expect("now there is", !model.isUnreadable() && model.count() == 1 && model.remove(model.rowForUid(uid)));
    expect("a row that is not there says nothing", !model.remove(0) && model.lastSave().isEmpty());
    (void)other.add(site());
    SharedLists::instance()->readAgain();
    fail();
    expect("what was shown stays", model.isUnreadable() && model.count() == 1);
    expect("added beside it", model.add({{"name", "Mine"}}) && model.count() == 2 && other.count() == 2);
    while (model.count() != 0 && model.remove(0)) {}
}

/* An edit has only what the user changed, also when the form hands back everything it was opened with. */
void
test_an_edit_keeps_what_others_changed() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    QVariantMap form = model.get(row);
    expect("the other changes the hang time", other.change(uid, {{"hangtime", "4"}, {"later", true}}) == Status::Ok);
    form.insert("name", "County — South");
    expect("saved", model.update(row, form) && model.lastSave().value("ok").toBool() && said(model, "uid") == uid);
    const QJsonObject stored = other.stored(uid);
    expect("both are stored", stored.value("name") == "County — South" && stored.value("hangtime") == "4"
                                  && stored.value("later") == true && stored.value("rrSid") == 12);
    expect("and shown", model.get(row).value("name") == "County — South" && model.get(row).value("hangtime") == "4");

    // A second edit begins with what is there now.
    expect("the same field", model.update(row, {{"hangtime", "5"}}) && other.stored(uid).value("hangtime") == "5");
    (void)other.remove(uid);
}

/* Another program changed the same: the form's own changes go over it once that is asked for, and no others. What goes
   together is a table of its own (test_app_control_library_screens.cpp). */
void
test_mine_anyway() {
    OtherProgram other(Store::Systems);
    QJsonObject record = site();
    record.insert("encKeyType", "basic");
    record.insert("encKeyValue", "12");
    const QString uid = other.add(record);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const auto save = [&](const QVariantMap& form, bool over) {
        QVariantMap edit = form;
        if (over) {
            edit.insert("over", model.lastSave().value("theirs"));
        }
        return model.update(model.rowForUid(uid), edit);
    };
    QVariantMap form = model.getByUid(uid);
    form.insert("name", "Mine");
    form.insert("hangtime", "2");
    form.insert("encKeyValue", "12"); // typed again: the form hands it over, and it is no change
    expect("theirs", other.change(uid, {{"name", "Theirs"}, {"hangtime", "2"}, {"gainDb", 10}, {"encKeyValue", "34"}})
                         == Status::Ok);
    expect("a clash", !save(form, false) && said(model, "reason") == "clash");
    expect("what would be replaced", said(model, "question") == "Another program changed this too: name (now Theirs).");
    const QVariant first = model.lastSave().value("theirs");
    {
        const HeldLock held;
        const NoPatience at_once;
        QVariantMap edit = form;
        edit.insert("over", first);
        expect("busy is no answer", !model.update(model.rowForUid(uid), edit) && said(model, "reason").isEmpty());
    }
    // It was changed once more since the question: that is a new one, and the hang time is the user's, which both had set.
    expect("theirs again", other.change(uid, {{"hangtime", "5"}}) == Status::Ok);
    form.insert("over", first);
    expect("a new question",
           !model.update(model.rowForUid(uid), form)
               && said(model, "question") == "Another program changed this too: name (now Theirs), hang time.");
    form.remove("over");
    expect("saved", save(form, true));
    const QJsonObject stored = other.stored(uid);
    expect("mine", stored.value("name") == "Mine" && stored.value("hangtime") == "2");
    expect("and the rest of theirs", stored.value("gainDb") == 10 && stored.value("encKeyValue") == "34");
    expect("the list has it", model.getByUid(uid).value("name") == "Mine" && model.getByUid(uid).value("gainDb") == 10);

    // A key that the form kept is the one that it was opened with.
    form = model.getByUid(uid);
    form.insert("encForceKey", 1);
    expect("their key", other.change(uid, {{"encKeyType", "hex"}, {"encKeyValue", "0A0B0C0D0E"}}) == Status::Ok);
    expect("a clash of keys", !save(form, false) && said(model, "question").endsWith(": keys."));
    expect("saved over the keys", save(form, true));
    expect("all of them mine", other.stored(uid).value("encKeyType") == "basic"
                                   && other.stored(uid).value("encKeyValue") == "34"
                                   && other.stored(uid).value("encForceKey") == 1);

    expect("gone", other.remove(uid) == Status::Ok && !save(form, false) && said(model, "reason") == "deleted"
                       && !model.lastSave().contains("theirs") && !model.lastSave().contains("question"));
}

void
test_refusals() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    const auto shown = [&model, row] {
        QVariantMap map = model.get(row);
        map.remove("opened"); // another one each time
        return map;
    };
    const QVariantMap before = shown();
    expect("the other changes the name", other.change(uid, {{"name", "Theirs"}}) == Status::Ok);
    expect("a clash", !model.update(row, {{"name", "Mine"}}) && said(model, "reason") == "clash"
                          && !said(model, "text").isEmpty() && !model.lastSave().value("uncertain").toBool());
    QVariantMap theirs = before;
    theirs["name"] = "Theirs";
    expect("nothing is changed, and theirs is shown", other.stored(uid).value("name") == "Theirs" && shown() == theirs);
    SharedLists::instance()->readAgain();
    expect("the answer is still that of the save", said(model, "reason") == "clash");

    expect("no edit", !model.update(row, {{"importIntent", "none of them"}}) && model.lastSave().isEmpty());

    const QVariantMap form = model.get(row);
    expect("the other removes it", other.remove(uid) == Status::Ok);
    expect("gone", !model.update(row, {{"name", "Mine"}}) && said(model, "reason") == "deleted");
    SharedLists::instance()->readAgain();
    expect("gone from the list too", !model.update(row, form) && said(model, "reason") == "deleted");
}

/* The list was read again under a form: the form edits the system it was opened with, as it was then. */
void
test_the_form_says_which_one() {
    OtherProgram other(Store::Systems);
    const QString first = other.add({{"name", "First"}});
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    QVariantMap form = model.get(row);
    expect("the other tunes it elsewhere",
           other.change(uid, {{"freqMhz", "852.0125"}}) == Status::Ok && other.remove(first) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("it is another row now", model.rowForUid(uid) == row - 1);

    form.insert("name", "Mine");
    expect("saved", model.update(row, form));
    const QVariantMap now = model.getByUid(uid);
    expect("its site is not ended by the frequency of the other",
           now.value("freqMhz") == "852.0125" && now.value("name") == "Mine" && now.value("rrSiteId") == 3);
    form = {{"opened", now.value("opened")}, {"freqMhz", "853.0125"}};
    expect("but by one of its own", model.update(0, form) && model.getByUid(uid).value("rrSiteId") == 0
                                        && other.stored(uid).value("rrSiteId") == 0);
    (void)other.remove(uid);
}

void
test_a_check_goes_with_the_save() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    (void)other.change(uid, {{"ppm", "2"}});
    bool present = false;
    const auto answer = [&](bool yes) {
        return [&present, uid, yes](const Library& now) {
            const dsd_library::Row* const stored = now.find(Store::Systems, dsd_qt::to_text(uid));
            present = stored != nullptr
                      && dsd_qt::shared_objects(Store::Systems, {*stored}).at(0).toObject().value("ppm") == "2";
            return yes;
        };
    };
    expect("no", !model.updateIf(row, {{"name", "Mine"}}, answer(false)) && present && said(model, "reason") == "clash"
                     && other.stored(uid).value("name") == site().value("name"));
    present = false;
    expect("yes", model.updateIf(row, {{"name", "Mine"}}, answer(true)) && present
                      && other.stored(uid).value("name") == "Mine");
    (void)other.remove(uid);
}

/* A file goes into a system as it was when it was picked. */
void
test_picked_files() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    const QString path = make_import(QStringLiteral("groups.csv"), "id,mode,name\n1,A,One\n");
    const auto edit = [&path](const QString& mark) {
        return QVariantMap{{"srcCsvPath", path},
                           {"pickedFiles", QVariantMap{{"srcCsvPath", QVariantMap{{"path", path}, {"mark", mark}}}}}};
    };
    const QString picked = mark_now(path);
    expect("not without the mark", !model.update(row, {{"srcCsvPath", path}}) && !said(model, "text").isEmpty());
    expect("another file", write_file(path, "id,mode,name\n2,A,Another\n"));
    expect("not that one",
           !model.update(row, edit(picked)) && other.stored(uid).value("srcCsvPath").toString().isEmpty());
    expect("picked again", model.update(row, edit(mark_now(path))) && other.stored(uid).value("srcCsvPath") == path
                               && !other.stored(uid).contains("pickedFiles"));
    (void)other.remove(uid);
}

/* Nothing can be read right after an uncertain save: what was shown stays, and is no proof of anything. */
void
test_uncertain_and_unreadable() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QVariantMap form = model.getByUid(uid);
    form.insert("name", "Mine");
    {
        const UncertainSaves uncertain(true, true);
        expect("uncertain", !model.update(0, form) && model.lastSave().value("uncertain").toBool());
        expect("nothing new is known", model.count() == 1 && !model.storeLoaded());
        expect("not removed",
               !model.update(0, form) && said(model, "reason").isEmpty() && !said(model, "text").isEmpty());
    }
    expect("it is read again for the form", model.update(0, form) && model.getByUid(uid).value("name") == "Mine");
    (void)other.remove(uid);
}

/* The system reports an error, and the edit is in the store or not: what is stored tells, and the answer is a plain one. */
void
test_uncertain() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        const QString uid = other.add(site());
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        const int row = model.rowForUid(uid);
        QVariantMap form = model.get(row);
        form.insert("name", "Mine");
        {
            const UncertainSaves uncertain(happens);
            expect("as it is stored", model.update(row, form) == happens);
        }
        expect("a plain answer", model.lastSave().value("ok").toBool() == happens
                                     && !model.lastSave().value("uncertain").toBool()
                                     && said(model, "text").isEmpty() == happens);
        expect("the list shows what is there", model.get(row).value("name") == (happens ? "Mine" : "County — North"));
        expect("saving again is done", model.update(row, form) && other.stored(uid).value("name") == "Mine"
                                           && model.get(row).value("name") == "Mine");
        (void)other.remove(uid);
    }
}

/* What the recording store is told of the files that systems play. */
void
test_played_files() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add({{"name", "Replay"}, {"sourceType", "file"}, {"filePath", "/r/one.wav"}});
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const auto played = [answer = model.filePathsAnswer()] {
        QStringList paths;
        expect("they are known", answer(&paths));
        return paths;
    };
    expect("as it was read", played() == QStringList{"/r/one.wav"});
    const int row = model.rowForUid(uid);
    (void)other.change(uid, {{"filePath", "/r/theirs.wav"}});
    expect("refused, and read again",
           !model.update(row, {{"filePath", "/r/two.wav"}}) && played() == QStringList{"/r/theirs.wav"});
    expect("saved", model.update(row, {{"filePath", "/r/two.wav"}}) && played() == QStringList{"/r/two.wav"});
    (void)other.remove(uid);
}

/* An old form is shown as the window shows it, and the store keeps it until somebody changes that field. */
void
test_old_forms_are_not_written() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add({{"name", "Old"}, {"decodeFlag", "-f1 -mq"}, {"siteName", "left behind"}});
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    expect("shown", model.get(row).value("decodeFlag") == "-mq" && model.get(row).value("siteName") == "");
    expect("stored", other.stored(uid).value("decodeFlag") == "-f1 -mq");
    QVariantMap form = model.get(row);
    form.insert("name", "New");
    expect("an edit of something else", model.update(row, form) && other.stored(uid).value("name") == "New"
                                            && other.stored(uid).value("decodeFlag") == "-f1 -mq");
    (void)other.remove(uid);
}

/* One add of the form, and what is there. */
void
test_add() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int before = model.count();
    const QString path = make_import(QStringLiteral("map.csv"), "channel,frequency\n1,851012500\n");
    QVariantMap form = site().toVariantMap();
    form.insert("chanCsvPath", path);
    expect("not without the mark of its file", !model.add(form) && !said(model, "text").isEmpty());
    form.insert("pickedFiles", QVariantMap{{"chanCsvPath", QVariantMap{{"path", path}, {"mark", mark_now(path)}}}});
    expect("another program adds one", !other.add({{"name", "Theirs"}}).isEmpty());
    expect("added", model.add(form) && model.count() == before + 1);
    const QString uid = model.get(before).value("uid").toString();
    expect("as the store has it", other.stored(uid).value("chanCsvPath") == path
                                      && said(model, "uid").isEmpty() == false && model.sharedRecord(uid) != nullptr
                                      && other.count() == before + 2);
    expect("a copy is another one", model.add(model.get(before)) == false);

    const QString key = QStringLiteral("made up");
    expect("a kept key goes along",
           model.update(before, {{"encKeyType", "basic"}, {"encKeyValue", key}})
               && model.addWithKeyFrom(uid, {{"name", "Copy"}, {"encKeyType", "basic"}})
               && other.stored(model.get(before + 1).value("uid").toString()).value("encKeyValue") == key);
    SharedLists::instance()->readAgain();
    while (model.count() != 0 && model.remove(0)) {}
    expect("all are removed", model.count() == 0);
    expect("none is left", other.count() == 0);
}

/* Nobody can tell whether an add is saved: the form that tries once more does not add it a second time. Another form knows
 * nothing of it, and makes a new one. */
void
test_uncertain_add() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        QVariantMap form = site().toVariantMap();
        {
            const UncertainSaves uncertain(happens);
            expect("it can be read", model.add(form) == happens && model.count() == (happens ? 1 : 0)
                                         && !model.lastSave().value("uncertain").toBool());
        }
        while (model.count() != 0 && model.remove(0)) {}
        form.insert("form", model.newForm());
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.add(form) && model.lastSave().value("uncertain").toBool());
            expect("nor to anything else before it is known", !model.add(site().toVariantMap())
                                                                  && !model.lastSave().value("uncertain").toBool()
                                                                  && !said(model, "text").isEmpty());
        }
        expect("one at most", other.count() == (happens ? 1 : 0));
        form.insert("name", "Another name");
        expect("once more", model.add(form) && model.lastSave().value("ok").toBool() && model.count() == 1);
        const QString uid = model.get(0).value("uid").toString();
        expect("one, as the form is now", other.count() == 1 && other.stored(uid).value("name") == "Another name"
                                              && !other.stored(uid).contains("form"));
        expect("another form", model.add(site().toVariantMap()) && other.count() == 2 && model.count() == 2);

        // Several at once, as the sites of an import are.
        QVariantMap each = site().toVariantMap();
        each.insert("form", model.newForm());
        {
            const UnknownSave unknown(happens);
            expect("no yes to both", model.addAll({each, each}, QString()) < 0);
        }
        const int first = model.addAll({each, each}, QString());
        const QStringList two = model.lastSave().value("uids").toStringList();
        expect("both once more", first == 2 && two.size() == 2 && two.value(0) != two.value(1)
                                     && model.get(first).value("uid") == two.value(0) && other.count() == 4);
        while (model.count() != 0 && model.remove(0)) {}
    }
}

/* It went in, and the other program changed one of them before the form tries once more: the other one tells that they
 * arrived, and only what the user changed since is an edit. */
void
test_uncertain_add_and_another_change() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QVariantMap each = site().toVariantMap();
    each.insert("form", model.newForm());
    {
        const UnknownSave unknown(true);
        expect("no yes", model.addAll({each, each}, QString()) < 0);
    }
    const QStringList uids = model.lastSave().value("uids").toStringList();
    (void)other.change(uids.value(0), {{"hangtime", "4"}, {"name", "Theirs"}});
    expect("they are there", model.addAll({each, each}, QString()) == 0 && model.lastSave().value("ok").toBool());
    expect("and nothing of the other's is lost", other.stored(uids.value(0)).value("hangtime") == "4"
                                                     && other.stored(uids.value(0)).value("name") == "Theirs"
                                                     && model.get(0).value("hangtime") == "4" && other.count() == 2);
    QVariantMap mine = each;
    mine.insert("extraArgs", "--mine");
    expect("an edit of what was saved",
           model.addAll({mine, each}, QString()) == 0 && other.stored(uids.value(0)).value("extraArgs") == "--mine"
               && other.stored(uids.value(0)).value("name") == "Theirs" && other.count() == 2);

    // One alone, which is another one by then: its id tells that it is the form's.
    QVariantMap form{{"name", "Third"}, {"form", model.newForm()}};
    {
        const UnknownSave unknown(true);
        expect("no yes again", !model.add(form));
    }
    const QString third = model.lastSave().value("uids").toStringList().value(0);
    (void)other.change(third, {{"hangtime", "4"}, {"name", "Theirs"}});
    form.insert("extraArgs", "--mine");
    expect("an edit of what was tried", model.add(form) && other.stored(third).value("hangtime") == "4"
                                            && other.stored(third).value("name") == "Theirs"
                                            && other.stored(third).value("extraArgs") == "--mine"
                                            && other.count() == 3);
    while (model.count() != 0 && model.remove(0)) {}
    expect("all are removed", other.count() == 0);
}

/* It did not go in, and its file is another one by then. */
void
test_uncertain_add_with_another_file() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const QString path = make_import(QStringLiteral("again.csv"), "id,mode,name\n1,A,One\n");
    const QVariant opened = model.newForm();
    const auto form = [&path, &opened]() {
        QVariantMap map = site().toVariantMap();
        map.insert("srcCsvPath", path);
        map.insert("pickedFiles", QVariantMap{{"srcCsvPath", QVariantMap{{"path", path}, {"mark", mark_now(path)}}}});
        map.insert("form", opened);
        return map;
    };
    {
        const UnknownSave unknown(false);
        expect("no yes", !model.add(form()));
    }
    expect("another file", write_file(path, "id,mode,name\n2,A,Another\n"));
    expect("added with it", model.add(form()) && other.count() == 1
                                && other.stored(model.get(0).value("uid").toString()).value("srcCsvPath") == path);
    expect("removed", model.remove(0));
}

/* One of them was removed by the other program before the form tries once more: it stays removed, and the other one is not
 * there twice. */
void
test_uncertain_batch_with_a_removal() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QVariantMap each = site().toVariantMap();
    each.insert("form", model.newForm());
    {
        const UnknownSave unknown(true);
        expect("no yes", model.addAll({each, each}, QString()) < 0);
    }
    const QStringList uids = model.lastSave().value("uids").toStringList();
    (void)other.remove(uids.value(1));
    QVariantMap edited = each;
    edited.insert("ppm", "2");
    expect("an edit of the one that is gone",
           model.addAll({each, edited}, QString()) < 0 && said(model, "reason") == "deleted");
    expect("once more", model.addAll({each, each}, QString()) == 0 && model.lastSave().value("ok").toBool());
    expect("one is there, and shown", other.count() == 1 && model.count() == 1 && !other.stored(uids.value(0)).isEmpty()
                                          && model.get(0).value("uid") == uids.value(0));
    expect("removed", model.remove(0) && other.count() == 0);

    // The first one is gone, and then both.
    for (const int gone : {1, 2}) {
        each.insert("form", model.newForm());
        {
            const UnknownSave unknown(true);
            expect("no yes again", model.addAll({each, each}, QString()) < 0);
        }
        const QStringList two = model.lastSave().value("uids").toStringList();
        for (int i = 0; i < gone; ++i) {
            (void)other.remove(two.value(i));
        }
        const int first = model.addAll({each, each}, QString());
        if (gone == 1) {
            expect("it goes on with the one that is there", model.count() == 1 && first == 0
                                                                && model.get(first).value("uid") == two.value(1)
                                                                && model.remove(0));
        } else {
            // Nothing tells that they were ever there.
            expect("both are added", first == 0 && model.count() == 2 && other.count() == 2);
            while (model.count() != 0 && model.remove(0)) {}
        }
    }
}

/* A backup took the place of the library: what was tried for the old one does not go into the new one, and is not looked for
 * there. */
void
test_uncertain_add_and_another_library() {
    {
        // Another library is there as the write is looked at: a new form is for that one.
        OtherProgram other(Store::Systems);
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        QVariantMap form = site().toVariantMap();
        form.insert("form", model.newForm());
        {
            const AnotherLibraryAfterSave replaced;
            expect("not for that one", !model.add(form) && said(model, "reason") == "other-library");
        }
        expect("a new form is for it", model.add(site().toVariantMap()) && model.remove(0) && other.count() == 0);
        expect("the old one is not",
               !model.add(form) && said(model, "reason") == "other-library" && other.count() == 0);
    }
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        QVariantMap form = site().toVariantMap();
        form.insert("form", model.newForm());
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.add(form));
        }
        const QString mark = config_path(QStringLiteral("library/mark"));
        expect("another library", write_file(mark, QByteArray(32, happens ? 'b' : 'c')));
        for (int i = 0; i < 2; ++i) {
            expect("not for that one", !model.add(form) && said(model, "reason") == "other-library");
        }
        expect("nothing went in", other.count() == (happens ? 1 : 0));
        expect("another form is", model.add(site().toVariantMap()) && other.count() == (happens ? 2 : 1));
        while (model.count() != 0 && model.remove(0)) {}
    }
}

/* Who asks for a change by the place in the list means the system that was shown there, also when the lists are read for an
 * open save first and it has another place then. */
void
test_rows_move_with_an_open_save() {
    const auto try_it = [](const char* what, const std::function<bool(SavedSystemsModel&, int)>& ask,
                           const std::function<bool(const QJsonObject&)>& is_done) {
        OtherProgram other(Store::Systems);
        const QString first = other.add({{"name", "First"}});
        const QString last = other.add({{"name", "Last"}});
        const QString uid = other.add({{"name", "County"},
                                       {"place", QJsonObject{{"states", QJsonArray{QJsonObject{{"stid", 39}}}}}},
                                       {"rrSid", 12},
                                       {"rrSiteId", 3}});
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        {
            const UnknownSave unknown(true);
            expect("no yes", !model.update(1, {{"name", "Mine"}}));
        }
        (void)other.remove(first);
        expect(what, ask(model, 2) && is_done(other.stored(uid)) && other.stored(last).value("name") == "Mine");
        expect("the list shows it", model.rowForUid(first) < 0 && model.getByUid(last).value("name") == "Mine");
        (void)other.remove(uid);
        (void)other.remove(last);
    };
    try_it(
        "an edit", [](SavedSystemsModel& model, int row) { return model.update(row, {{"ppm", "2"}}); },
        [](const QJsonObject& stored) { return stored.value("ppm") == "2"; });
    try_it(
        "heard",
        [](SavedSystemsModel& model, int row) {
            model.touch(row);
            return true;
        },
        [](const QJsonObject& stored) { return stored.value("lastHeard").toInteger() > 0; });
    try_it(
        "a removal", [](SavedSystemsModel& model, int row) { return model.remove(row); },
        [](const QJsonObject& stored) { return stored.isEmpty(); });
    try_it(
        "what RadioReference says",
        [](SavedSystemsModel& model, int row) {
            return model.refreshSites({{model.get(row).value("uid").toString(), 12, 3, {{"siteName", "New"}}}}, nullptr)
                   == 1;
        },
        [](const QJsonObject& stored) { return stored.value("siteName") == "New"; });
    try_it(
        "the name of a place",
        [](SavedSystemsModel& model, int /*row*/) { return model.applyPlaceNames(39, "Ohio", {}); },
        [](const QJsonObject& stored) {
            return stored.value("place").toObject().value("states").toArray().at(0).toObject().value("name") == "Ohio";
        });
}

/* A removal is of the system as its user saw it, also when the lists are read for an open save first: what the other program
 * changed in it since, or a save of the window itself, is shown before it goes. */
void
test_removal_after_an_uncertain_edit() {
    OtherProgram other(Store::Systems);
    (void)other.add({{"name", "First"}});
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    {
        const UnknownSave unknown(true);
        expect("no yes", !model.update(0, {{"name", "Mine"}}));
    }
    expect("the other changes the second", other.change(uid, {{"name", "Theirs"}}) == Status::Ok);
    expect("it stays, and is shown", !model.remove(1) && said(model, "reason") == "clash" && other.count() == 2
                                         && model.get(1).value("name") == "Theirs");
    expect("then it goes", model.remove(1) && other.stored(uid).isEmpty() && model.count() == 1);
    expect("and so does the first", model.remove(0) && other.count() == 0);
}

/* Names come in for two systems, and the other program has the first one already: that says nothing of the second. */
void
test_an_uncertain_batch_with_nothing_to_change() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        const auto place = [](const char* name) {
            QJsonObject state{{"stid", 39}};
            if (name != nullptr) {
                state.insert("name", name);
            }
            return QJsonObject{{"states", QJsonArray{state}}};
        };
        const auto is_named = [&other](const QString& uid) {
            const QJsonArray states = other.stored(uid).value("place").toObject().value("states").toArray();
            return states.at(0).toObject().value("name") == "Ohio";
        };
        const QString first = other.add({{"name", "One"}, {"place", place(nullptr)}});
        const QString second = other.add({{"name", "Two"}, {"place", place(nullptr)}});
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        expect("the other has the first", other.change(first, {{"place", place("Ohio")}}) == Status::Ok);
        {
            const UncertainSaves uncertain(happens);
            expect("as the second one is stored", model.applyPlaceNames(39, "Ohio", {}) == happens);
        }
        expect("stored", is_named(second) == happens);
        SharedLists::instance()->readAgain();
        expect("the next time it is", model.applyPlaceNames(39, "Ohio", {}) && is_named(second));
        (void)other.remove(first);
        (void)other.remove(second);
    }
}

/* The lists are busy when an open save would be found out about: nothing is said to be gone. */
void
test_busy_is_not_gone() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    model.setSavedRowCheck([](const QVariantMap&) { return QString(); });
    model.setReceiverOptionCheck([](const QVariantMap&, const QString&) { return QVariantMap(); });
    {
        const UnknownSave unknown(false);
        expect("uncertain", model.applyDmrChannelEdit(uid, 9, 1, 852012500).value("error") == "not-saved");
        expect("still not saved", model.applyDmrChannelEdit(uid, 9, 1, 852012500).value("error") == "not-saved"
                                      && !said(model, "text").isEmpty());
        const QVariantMap receiver = model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", "night"}});
        expect("nor the receiver",
               receiver.value("reason") == "not-saved" && receiver.value("message") == said(model, "text"));
    }
    expect("then it is", model.applyDmrChannelEdit(uid, 9, 1, 852012500).value("ok").toBool());
    (void)other.remove(uid);
    SharedLists::instance()->readAgain();
    expect("one that is gone is", model.applyDmrChannelEdit(uid, 9, 1, 852012500).value("error") == "no-system");
}

/* A site that is gone, or another one, once the lists were read for an open save is not told as refreshed. */
void
test_refreshed_sites_that_are_gone() {
    OtherProgram other(Store::Systems);
    QJsonObject second = site();
    second.insert("rrSiteId", 4);
    const QStringList uids{other.add({{"name", "Open"}}), other.add(site()), other.add(second)};
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    {
        const UnknownSave unknown(true);
        expect("no yes", !model.update(0, {{"name", "Mine"}}));
    }
    (void)other.remove(uids.at(1));
    (void)other.change(uids.at(2), {{"rrSiteId", 5}});
    QStringList left;
    const QVariantMap news{{"siteName", "New"}};
    const QList<SavedSystemsModel::SiteRefresh> refreshes{{uids.at(1), 12, 3, news}, {uids.at(2), 12, 4, news}};
    expect("none of them is refreshed",
           model.refreshSites(refreshes, &left) == 0 && left == QStringList({uids.at(1), uids.at(2)}));
    expect("nor written", other.stored(uids.at(2)).value("siteName") == "North");
    (void)other.remove(uids.at(0));
    (void)other.remove(uids.at(2));
}

/* The system of a save that nobody can tell the end of plays a file, and the lists could not be read after it: the file
 * stays named, whatever is saved then, until they were. */
void
test_uncertain_files_stay_named() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const auto played = [answer = model.filePathsAnswer()] {
        QStringList paths;
        expect("they are known", answer(&paths));
        return paths;
    };
    const QVariantMap file{{"name", "Replay"}, {"sourceType", "file"}, {"filePath", "/r/one.wav"}};
    expect("one", model.add(file));
    QVariantMap two = file;
    two.insert("filePath", "/r/two.wav");
    {
        const UnknownSave unknown(true);
        expect("no yes", !model.add(two));
    }
    expect("not known yet", played().contains("/r/two.wav"));
    expect("another save finds it", model.update(0, {{"name", "Mine"}}) && played().contains("/r/two.wav"));
    expect("they were read", model.count() == 2 && model.remove(1) && played() == QStringList{"/r/one.wav"});
    expect("removed", model.remove(0) && other.count() == 0);
}

/* Several systems, one of which the other program changed in the same field: that one is told, and the next try does not
 * say the others again. */
void
test_uncertain_batch_with_a_clash() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QVariantMap each = site().toVariantMap();
    each.insert("form", model.newForm());
    {
        const UnknownSave unknown(true);
        expect("no yes", model.addAll({each, each}, QString()) < 0);
    }
    const QStringList uids = model.lastSave().value("uids").toStringList();
    (void)other.change(uids.value(0), {{"ppm", "1"}});
    each.insert("ppm", "2");
    expect("one clashes", model.addAll({each, each}, QString()) < 0 && said(model, "reason") == "clash"
                              && said(model, "uid") == uids.value(0));
    expect("the other is in, and shown", other.stored(uids.value(1)).value("ppm") == "2"
                                             && model.getByUid(uids.value(1)).value("ppm") == "2"
                                             && model.getByUid(uids.value(0)).value("ppm") == "1");
    (void)other.change(uids.value(1), {{"ppm", "3"}});
    (void)other.change(uids.value(0), {{"ppm", ""}});
    expect("it is not said again", model.addAll({each, each}, QString()) >= 0
                                       && other.stored(uids.value(0)).value("ppm") == "2"
                                       && other.stored(uids.value(1)).value("ppm") == "3");
    SharedLists::instance()->readAgain();
    while (model.count() != 0 && model.remove(0)) {}
    expect("all are removed", other.count() == 0);
}

/* The system that goes is the one that the user was asked about, as it was then. */
void
test_remove_what_was_asked() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const QVariant asked = model.getByUid(uid).value("opened");
    (void)other.change(uid, {{"name", "Theirs"}});
    SharedLists::instance()->readAgain();
    expect("not another version",
           !model.remove(model.rowForUid(uid), {}, asked) && said(model, "reason") == "clash" && other.count() == 1);
    (void)other.change(uid, {{"ppm", "3"}});
    expect("refused from what is shown", !model.remove(model.rowForUid(uid)) && said(model, "reason") == "clash");
    expect("the list shows it as it is by then", model.getByUid(uid).value("ppm") == "3");
    const QVariant now = model.getByUid(uid).value("opened");
    expect("removed, wherever it is shown",
           model.remove(-1, {}, now) && model.rowForUid(uid) < 0 && other.count() == 0);
    expect("one that is gone is removed", model.remove(-1, {}, now) && model.lastSave().value("ok").toBool());
}

/* Another program has the lock as the lists are to be read again: what is shown stays, with what was saved since. */
void
test_a_busy_library_changes_nothing() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    expect("added", model.add({{"name", "Replay"}, {"sourceType", "file"}, {"filePath", "/r/one.wav"}}));
    int reset = 0;
    QObject::connect(&model, &SavedSystemsModel::modelReset, &model, [&reset] { ++reset; });
    {
        const HeldLock held;
        SharedLists::instance()->readAgain();
    }
    QStringList paths;
    expect("as it was",
           reset == 0 && model.count() == 1 && model.filePathsAnswer()(&paths) && paths == QStringList{"/r/one.wav"});
    SharedLists::instance()->readAgain();
    expect("nothing is told of what is the same", reset == 0);
    expect("theirs", other.change(model.get(0).value("uid").toString(), {{"name", "Theirs"}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    expect("read the next time", reset == 1 && model.get(0).value("name") == "Theirs");
    expect("and removed", model.remove(0) && other.count() == 0);
}

/* Puts @p text, as long as what is there, into @p path in a way that its size and its time do not tell. */
bool
rewrite_like_before(const QString& path, const QByteArray& text) {
    QFile file(path);
    if (!file.open(QIODevice::ReadWrite)) {
        return false;
    }
    const QDateTime when = file.fileTime(QFileDevice::FileModificationTime);
    return file.size() == text.size() && file.write(text) == text.size() && file.flush()
           && file.setFileTime(when, QFileDevice::FileModificationTime);
}

/* The window's own look: at the files' sizes and times, or at what is in them. */
void
test_the_look() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists& lists = *SharedLists::instance();
    lists.readAgain();
    const SavedSystemsModel model;
    int told = 0;
    const QObject owner;
    lists.whenRead(const_cast<QObject*>(&owner), [&told] { ++told; });
    lists.lookAgain(false);
    expect("nothing is read while nothing changed", told == 0);
    const QString file = config_path("library/saved_systems.json");
    const QByteArray text = QJsonDocument(QJsonArray{other.stored(uid)}).toJson();
    expect("as it is", write_file(file, text) && rewrite_like_before(file, text)); // its time is one that Qt can say
    lists.readAgain();
    told = 0;
    expect("another name of the same length", rewrite_like_before(file, QByteArray(text).replace("County", "Theirs")));
    lists.lookAgain(false);
    expect("its size and time say nothing", told == 0);
    lists.lookAgain(true);
    expect("what is in it does", told == 1 && model.getByUid(uid).value("name").toString().startsWith("Theirs"));
    expect("put back", rewrite_like_before(file, text));
    {
        const HeldLock held;
        const NoPatience at_once;
        lists.lookAgain(true);
        expect("nobody can read it", told == 1);
    }
    lists.lookAgain(false);
    expect("so the next look does", told == 2 && model.getByUid(uid).value("name").toString().startsWith("County"));
    expect("tidy", other.remove(uid) == Status::Ok);
    lists.readAgain();
}

void
test_remove() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    OtherProgram lists(Store::ScanLists);
    const QJsonObject entry{
        {"uid", "0c0c0c0c-0000-4000-8000-000000000001"}, {"kind", "system"}, {"systemUid", uid}, {"enabled", true}};
    const QString list = lists.add({{"name", "Evening"}, {"entries", QJsonArray{entry}}});
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QStringList removed;
    QObject::connect(&model, &SavedSystemsModel::systemRemoved, &model,
                     [&removed](const QString& gone) { removed.append(gone); });
    const int row = model.rowForUid(uid);
    expect("a scan list needs it", !model.remove(row) && said(model, "reason") == "in-use" && removed.isEmpty());
    const QVariantMap user = model.lastSave().value("users").toList().value(0).toMap();
    expect("which one", user.value("uid") == list && user.value("name") == "Evening"
                            && said(model, "text").contains(site().value("name").toString()));
    (void)other.change(uid, {{"name", "Theirs"}});
    expect("another program changed it", !model.remove(row, {list}) && said(model, "reason") == "clash");
    SharedLists::instance()->readAgain();
    (void)other.remove(other.add({{"name", "nobody"}}));
    expect("agreed", model.remove(row, {list}) && removed == QStringList{uid} && model.rowForUid(uid) < 0);
    expect("gone, and the list is as it was", other.stored(uid).isEmpty() && lists.count() == 1);
    expect("one that is gone is removed", lists.remove(list) == Status::Ok);
}

/* When it was last heard is no edit: the later time stays, and nobody is told that it changed. */
void
test_touch() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const int row = model.rowForUid(uid);
    (void)other.change(uid, {{"name", "Theirs"}});
    model.setRealtimeClockForTest([]() -> qint64 { return 5000000; });
    model.touch(row);
    expect("heard, whatever else changed", other.stored(uid).value("lastHeard") == 5000
                                               && model.get(row).value("lastHeard") == 5000
                                               && model.lastSave().isEmpty());
    model.setRealtimeClockForTest([]() -> qint64 { return 4000000; });
    model.touch(row);
    expect("not earlier", other.stored(uid).value("lastHeard") == 5000 && model.get(row).value("lastHeard") == 5000);
    model.setRealtimeClockForTest([]() -> qint64 { return 6000000; });
    (void)other.change(uid, {{"name", "Theirs again"}});
    QStringList log;
    QObject::connect(&model, &SavedSystemsModel::dataChanged, &model,
                     [&log](const QModelIndex&, const QModelIndex&, const QList<int>& roles) {
                         log.append(roles.isEmpty() ? "any" : "some");
                     });
    QObject::connect(&model, &SavedSystemsModel::sitesChanged, &model, [&log] { log.append("sites"); });
    model.touch(row);
    expect("what came with it is told too",
           model.get(row).value("name") == "Theirs again" && log == QStringList({"any", "sites"}));
    model.setRealtimeClockForTest([]() -> qint64 { return 7000000; });
    {
        const UncertainSaves uncertain(true);
        model.touch(row);
    }
    expect("it arrived, and no answer of the user's is lost",
           model.get(row).value("lastHeard") == 7000 && model.lastSave().isEmpty());
    model.setRealtimeClockForTest(nullptr);
    (void)other.remove(uid);
}

void
test_channels_from_the_decoder() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const dsd_qt::OpenedRecord asked = model.sharedRecord(uid);
    (void)other.change(uid, {{"dmrChannels", QJsonArray{QJsonObject{{"lpcn", 7}, {"hz", 851012500}}}}});
    SharedLists::instance()->readAgain();
    expect("not over the channels of the other",
           model.applyDmrChannelEdit(uid, 8, 1, 852012500, asked).value("error") == "not-saved"
               && said(model, "reason") == "clash");
    {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
        for (const dsd_qt::OpenedRecord& record : {asked, dsd_qt::OpenedRecord()}) {
            expect("unread is not removed",
                   model.applyDmrChannelEdit(uid, 8, 1, 852012500, record).value("error") == "not-saved"
                       && !said(model, "text").isEmpty());
        }
    }
    expect("they can be read again",
           model.applyDmrChannelEdit(uid, 8, 3, 0).value("error") == "session-only" && model.lastSave().isEmpty());
    {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
    }
    expect("with its record it finds them again",
           model.applyDmrChannelEdit(uid, 8, 1, 852012500, asked).value("error") == "not-saved"
               && said(model, "reason") == "clash" && model.count() == 1);
    {
        const UnknownSave unknown(true);
        expect("uncertain is not told as refused", !model.applyDmrChannelEdit(uid, 9, 1, 852012500).value("ok").toBool()
                                                       && model.lastSave().value("uncertain").toBool());
    }
    expect("on what is there now", model.applyDmrChannelEdit(uid, 8, 1, 852012500).value("ok").toBool()
                                       && other.stored(uid).value("dmrChannels").toArray().size() == 3
                                       && model.dmrChannels(uid).size() == 3);
    (void)other.remove(uid);
}

/* The level that the decoder confirmed goes into the system as it was when it was asked. */
void
test_radio_settings_from_the_decoder() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const QVariant asked = model.getByUid(uid).value("opened");
    (void)other.change(uid, {{"radioSettings", QJsonObject{{"squelch", "-50"}}}});
    SharedLists::instance()->readAgain();
    expect("not over the other's", !model.updateRadioSettings(uid, {{"squelch", "-60"}, {"opened", asked}})
                                       && said(model, "reason") == "clash");
    expect("on what is there now",
           model.updateRadioSettings(uid, {{"squelch", "-60"}})
               && other.stored(uid).value("radioSettings").toObject().value("squelch") == "-60");
    (void)other.remove(uid);
}

void
test_receiver() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    model.setSavedRowCheck([](const QVariantMap&) { return QString(); });
    model.setReceiverOptionCheck([](const QVariantMap&, const QString&) { return QVariantMap(); });
    const QVariantMap form = model.getByUid(uid);
    (void)other.change(uid, {{"rtlSerial", "theirs"}});
    SharedLists::instance()->readAgain();
    const QVariantMap mine{{"kind", "usb"}, {"rtlSerial", "mine"}};
    QVariantMap opened = mine;
    opened.insert("opened", form.value("opened"));
    const QVariantMap refused = model.updateReceiver(uid, opened);
    expect("not over the other's", refused.value("reason") == "not-saved"
                                       && refused.value("message") == model.lastSave().value("text")
                                       && !refused.value("message").toString().isEmpty());
    opened = mine;
    opened.insert("opened", model.getByUid(uid).value("opened"));
    {
        const FailingReads failing;
        SharedLists::instance()->readAgain();
        const QVariantMap unread = model.updateReceiver(uid, opened);
        expect("unread is not removed", !unread.value("ok").toBool()
                                            && unread.value("message") == model.lastSave().value("text")
                                            && !model.lastSave().value("text").toString().isEmpty());
    }
    SharedLists::instance()->readAgain();
    expect("on what is there now",
           model.updateReceiver(uid, mine).value("ok").toBool() && other.stored(uid).value("rtlSerial") == "mine");
    (void)other.remove(uid);
}

/* Sites are added to a card as it is when they are saved. */
void
test_add_sites() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    model.setSavedRowCheck([](const QVariantMap&) { return QString(); });
    const QString path = make_import(QStringLiteral("sites.csv"), "id,mode,name\n1,A,One\n");
    const auto add = [&](int id) {
        const int lead = model.rowForUid(uid);
        return model.addSitesLike(uid, model.siteGroupKey(lead), model.receiverIdentity(lead),
                                  {QVariantMap{{"rrSid", 12},
                                               {"rrSiteId", id},
                                               {"siteName", "West"},
                                               {"freqMhz", "853.5"},
                                               {"groupCsvPath", path},
                                               {"groupCsvMark", mark_now(path)}}});
    };
    QJsonObject theirs = site();
    theirs.insert("rrSiteId", 4);
    const QString fourth = other.add(theirs);
    const QVariantMap twice = add(4);
    expect("another program added that site", twice.value("error") == "not-saved" && other.count() == 2
                                                  && twice.value("message") == model.lastSave().value("text"));
    (void)other.change(uid, {{"gainDb", 20}});
    expect("or changed what they copy", add(5).value("error") == "not-saved" && other.count() == 2);
    SharedLists::instance()->readAgain();
    (void)other.change(uid, {{"avoidSite", true}});
    const QVariantMap done = add(5);
    expect("added", done.value("ok").toBool() && other.count() == 3);
    const QString added = model.get(done.value("first").toInt()).value("uid").toString();
    expect("as the lead is", other.stored(added).value("gainDb") == 20
                                 && other.stored(added).value("groupCsvPath") == path
                                 && other.stored(added).value("avoidSite") == false);
    const int lead = model.rowForUid(uid);
    const auto reuse = [&](int id, const QString& list) {
        return model.addSitesLike(
            uid, model.siteGroupKey(lead), model.receiverIdentity(lead),
            {QVariantMap{{"rrSid", 12}, {"rrSiteId", id}, {"freqMhz", "854"}, {"groupCsvPath", list}}});
    };
    const QString unused = make_import(QStringLiteral("unused.csv"), "id,mode,name\n1,A,One\n");
    expect("not a list that nobody has", reuse(6, unused).value("error") == "not-saved");
    const QVariantMap again = reuse(6, path);
    expect("one that a system has", again.value("ok").toBool());
    expect("removed", model.remove(again.value("first").toInt()));
    for (const QString& gone : {uid, fourth, added}) {
        (void)other.remove(gone);
    }
}

void
test_attach_a_list() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const QVariantMap now = model.getByUid(uid);
    QVariantMap tuning;
    for (const QString& field : model.groupListTuningFields()) {
        tuning.insert(field, now.value(field));
    }
    const QString path = make_import(QStringLiteral("heard.csv"), "id,mode,name\n1,A,One\n");
    expect("not without its mark", !model.attachGroupList(uid, path, tuning));
    (void)other.change(uid, {{"freqMhz", "853.5"}});
    expect("not when it was tuned elsewhere",
           !model.attachGroupList(uid, path, tuning, mark_now(path)) && said(model, "reason") == "clash");
    (void)other.change(uid, {{"freqMhz", site().value("freqMhz")}, {"name", "Theirs"}});
    expect("attached", model.attachGroupList(uid, path, tuning, mark_now(path))
                           && other.stored(uid).value("groupCsvPath") == path
                           && model.getByUid(uid).value("name") == "Theirs");
    (void)other.remove(uid);
}

/* What comes in for several systems goes into those that are as they were. */
void
test_several_at_once() {
    OtherProgram other(Store::Systems);
    QJsonObject record = site();
    record.insert("place", QJsonObject{{"states", QJsonArray{QJsonObject{{"stid", 9}}}}});
    record.insert("sourceType", "file");
    record.insert("filePath", "/r/old.wav");
    const QString changed = other.add(record);
    const QString uid = other.add(record);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    const auto fields = [](const QString& name) { return QVariantMap{{"siteName", name}, {"hasSitePos", false}}; };
    (void)other.change(changed, {{"siteName", "Theirs"}, {"filePath", "/r/theirs.wav"}});

    const QList<SavedSystemsModel::SiteRefresh> refreshes{{changed, 12, 3, fields("New")}, {uid, 12, 3, fields("New")}};
    const QList<SavedSystemsModel::FilePathMove> moves{{changed, "/r/old.wav", "/r/a.wav"},
                                                       {uid, "/r/old.wav", "/r/b.wav"}};
    const QList<SavedSystemsModel::FilePathMove> second{{uid, "/r/b.wav", "/r/c.wav"}};
    QStringList left;
    expect("two are still that site", model.refreshSites(refreshes, &left) == 2 && left == QStringList{changed});
    expect("one is refreshed", other.stored(changed).value("siteName") == "Theirs"
                                   && other.stored(uid).value("siteName") == "New"
                                   && model.getByUid(uid).value("name") == "County — New"
                                   && model.getByUid(changed).value("siteName") == "North");
    expect("names, but for one",
           !model.applyPlaceNames(9, "Iowa", {})
               && model.getByUid(uid).value("place").toMap().value("states").toList().value(0).toMap().value("name")
                      == "Iowa"
               && other.stored(uid).value("place").toObject().value("states").toArray().at(0).toObject().value("name")
                      == "Iowa");

    QStringList applied;
    expect("moved", model.moveFilePaths(moves, &applied) && applied == QStringList{"/r/b.wav"}
                        && other.stored(uid).value("filePath") == "/r/b.wav");
    {
        const UncertainSaves uncertain(true);
        expect("moved, as it is stored", model.moveFilePaths(second, &applied) && applied == QStringList{"/r/c.wav"});
    }
    expect("the list shows it", model.getByUid(uid).value("filePath") == "/r/c.wav" && model.lastSave().isEmpty());
    SharedLists::instance()->readAgain();
    expect("the other name the next time", model.applyPlaceNames(9, "Iowa", {}));
    (void)other.remove(changed);
    (void)other.remove(uid);
}

/* The same site from the window and from the terminal: the list says which is which. */
void
test_labels_of_copies() {
    OtherProgram other(Store::Systems);
    QJsonObject theirs = site();
    theirs.insert("addedBy", "terminal");
    QJsonObject remote = site();
    remote.insert("sourceType", "rtltcp");
    remote.insert("host", "192.0.2.1");
    remote.insert("port", 1234);
    const QStringList uids{other.add(site()), other.add(theirs), other.add(site()), other.add(remote),
                           other.add(theirs)};
    const auto labels = [&uids] {
        SharedLists::instance()->readAgain();
        const SavedSystemsModel model;
        QStringList out;
        for (const QString& uid : uids) {
            if (model.rowForUid(uid) >= 0) {
                out.append(model.siteLabel(uid));
            }
        }
        return out;
    };
    expect("two from the terminal are numbered like the others",
           labels()
               == QStringList({"North · USB (1)", "North · USB (2)", "North · USB (3)",
                               "North · RTL-TCP 192.0.2.1:1234", "North · USB (4)"}));
    (void)other.remove(uids.at(4));
    expect("one says so", labels()
                              == QStringList({"North · USB (1)", "North · USB, from the terminal", "North · USB (2)",
                                              "North · RTL-TCP 192.0.2.1:1234"}));
    (void)other.remove(uids.at(3));
    expect("on one receiver", labels() == QStringList({"North (1)", "North · from the terminal", "North (2)"}));
    (void)other.remove(uids.at(2));
    expect("and the last other one needs nothing", labels() == QStringList({"North", "North · from the terminal"}));
    (void)other.remove(uids.at(0));
    expect("alone it is the site", labels() == QStringList({"North"}));
    (void)other.remove(uids.at(1));
}

/* What replaces the store as a whole is not for the library. */
void
test_whole_lists_are_refused() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add({{"name", "A"}, {"groupCsvPath", "/elsewhere/a.csv"}});
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    expect("no", !model.clearCsvPath("/elsewhere/a.csv")
                     && model.getByUid(uid).value("groupCsvPath") == "/elsewhere/a.csv"
                     && other.stored(uid).value("groupCsvPath") == "/elsewhere/a.csv");
    (void)other.remove(uid);
}

/* After an edit that nobody can tell the end of, the form says something else of what was tried. What of it arrived is the
 * user's own, and nobody else's change is lost. */
void
test_edit_after_an_uncertain_one() {
    struct Case {
        const char* what;
        QJsonObject others;
        const char* name;
        bool happens;
        bool saved;
    };

    const Case cases[] = {
        {"arrived, and changed back", {}, "County — North", true, true},
        {"not arrived, and changed back", {}, "County — North", false, true},
        {"arrived, and another field is another's", {{"hangtime", "4"}}, "County — North", true, true},
        {"arrived, and one of them is another's by now", {{"name", "Theirs"}}, "County — North", true, false},
        {"arrived, and written over", {{"name", "Theirs"}}, "Mine", true, false}};
    for (const Case& one : cases) {
        OtherProgram other(Store::Systems);
        const QString uid = other.add(site());
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        model.setSavedRowCheck([](const QVariantMap&) { return QString(); });
        model.setReceiverOptionCheck([](const QVariantMap&, const QString&) { return QVariantMap(); });
        const QVariantMap opened = model.get(0);
        QVariantMap form = opened;
        form.insert("name", "Night");
        form.insert("freqMhz", "852.5"); // without the site's own fields it ends
        form.remove("rrSiteId");
        {
            const UnknownSave unknown(one.happens);
            expect(one.what, !model.update(0, form) && model.lastSave().value("uncertain").toBool());
            expect("not while nobody can look", !model.update(0, opened) && !said(model, "text").isEmpty());
        }
        expect("tried", (other.stored(uid).value("rrSiteId") == 0) == one.happens);
        if (!one.others.isEmpty()) {
            expect("the other's", other.change(uid, one.others) == Status::Ok);
        }
        form = opened;
        form.insert("name", one.name);
        expect(one.what, model.update(0, form) == one.saved && (one.saved || said(model, "reason") == "clash"));
        if (!one.saved) {
            form.insert("name", "Night"); // as it was tried, so that is the other's to say
            expect("the rest of it", model.update(0, form));
        }
        const QJsonObject stored = other.stored(uid);
        expect(one.what, stored.value("name") == (one.saved ? "County — North" : "Theirs")
                             && stored.value("hangtime").toString() == one.others.value("hangtime").toString()
                             && stored.value("freqMhz") == "851.0125" && stored.value("rrSiteId") == 3);

        // The receiver, which has a form of its own.
        SharedLists::instance()->readAgain();
        QVariantMap serial{{"kind", "usb"}, {"rtlSerial", "night"}, {"opened", model.get(0).value("opened")}};
        {
            const UnknownSave unknown(one.happens);
            expect("no yes to a receiver", !model.updateReceiver(uid, serial).value("ok").toBool());
        }
        serial.insert("rtlSerial", "");
        expect("the receiver changed back", model.updateReceiver(uid, serial).value("ok").toBool()
                                                && other.stored(uid).value("rtlSerial").toString().isEmpty());
        (void)other.remove(uid);
    }
}

/* An uncertain edit is the form's that tried it: another form of the same system, or the same one opened again, begins with
 * what is stored and says nothing of it. */
void
test_an_uncertain_edit_is_of_one_form() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        const QString uid = other.add(site());
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        QVariantMap form = model.get(0);
        form.insert("name", "Night");
        QVariantMap second = model.get(0);
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.update(0, form));
        }
        second.insert("hangtime", "4");
        expect("another form", model.update(0, second) && other.stored(uid).value("hangtime") == "4"
                                   && other.stored(uid).value("name") == (happens ? "Night" : "County — North"));
        form.insert("name", "Day");
        expect("and the one that tried it", model.update(0, form) && other.stored(uid).value("name") == "Day"
                                                && other.stored(uid).value("hangtime") == "4");
        (void)other.remove(uid);
    }
}

/* Two answers of the decoder with one opened system: the second one keeps what arrived of the first. */
void
test_two_requests_after_an_uncertain_one() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        const QString uid = other.add(site());
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        const QVariant opened = model.get(0).value("opened");
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.updateRadioSettings(uid, {{"decodeFlag", "-f1"}, {"opened", opened}}));
            expect("nor to the second", !model.updateRadioSettings(uid, {{"squelch", "-60"}, {"opened", opened}})
                                            && !model.clearRadioSetting(uid, "squelch"));
        }
        expect("the third", model.updateRadioSettings(uid, {{"modulation", 1}, {"opened", opened}}));
        const QJsonObject stored = other.stored(uid);
        const QJsonObject settings = stored.value("radioSettings").toObject();
        expect("with what arrived", (stored.value("decodeFlag") == "-f1") == happens
                                        && (settings.value("decodeFlag") == "-f1") == happens
                                        && !settings.contains("squelch") && settings.value("modulation") == 1);
        (void)other.remove(uid);
    }
}

/* A removal that nobody can tell the end of. */
void
test_uncertain_removal() {
    for (const bool happens : {false, true}) {
        OtherProgram other(Store::Systems);
        const QString uid = other.add(site());
        SharedLists::instance()->readAgain();
        SavedSystemsModel model;
        const QVariant asked = model.get(0).value("opened");
        {
            const UncertainSaves uncertain(happens);
            expect("as it is stored", model.remove(0, {}, asked) == happens && model.count() == (happens ? 0 : 1)
                                          && !model.lastSave().value("uncertain").toBool());
        }
        expect("gone", model.remove(0, {}, asked) && model.count() == 0 && other.count() == 0);
        const QString second = other.add(site());
        SharedLists::instance()->readAgain();
        const QVariant again = model.get(0).value("opened");
        {
            const UnknownSave unknown(happens);
            expect("no yes", !model.remove(0, {}, again) && model.lastSave().value("uncertain").toBool());
        }
        expect("then it is known", model.remove(0, {}, again) && other.stored(second).isEmpty() && model.count() == 0);
    }
}

/* A number that Qt cannot read: the form does not show it, so it does not write over it. */
void
test_edit_of_what_cannot_be_shown() {
    OtherProgram other(Store::Systems);
    const QString uid = other.add(site());
    expect("a system of later", other.put_odd_number(uid, u"place", "{\"later\":", "}"));
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    expect("all but the place", model.update(0, {{"name", "Mine"}}) && other.stored(uid).value("name") == "Mine");
    const QVariantMap place{{"states", QVariantList{QVariantMap{{"stid", 39}, {"name", "Ohio"}}}}};
    expect("not the place", !model.update(0, {{"name", "Once more"}, {"place", place}})
                                && said(model, "text").contains("cannot be read")
                                && other.stored(uid).value("name") == "Mine");
    (void)other.remove(uid);
}

/* More than a store can hold is refused, and is no system without anything in it. */
void
test_too_large() {
    OtherProgram other(Store::Systems);
    SharedLists::instance()->readAgain();
    SavedSystemsModel model;
    QVariantMap form = site().toVariantMap();
    form.insert("extraArgs", QString(17 << 20, u'x'));
    expect("not added", !model.add(form) && !said(model, "text").isEmpty() && other.count() == 0);
    expect("added", model.add(site().toVariantMap()));
    expect("not saved", !model.update(0, form) && !said(model, "text").isEmpty()
                            && model.get(0).value("extraArgs").toString().isEmpty());
    expect("removed", model.remove(0));
}

} // namespace

void
check_shared_systems() {
    test_the_lock_is_held_at_the_start();
    test_changes_of_an_unread_list();
    test_an_edit_keeps_what_others_changed();
    test_mine_anyway();
    test_refusals();
    test_the_form_says_which_one();
    test_a_check_goes_with_the_save();
    test_picked_files();
    test_uncertain();
    test_uncertain_and_unreadable();
    test_played_files();
    test_old_forms_are_not_written();
    test_add();
    test_uncertain_add();
    test_uncertain_add_and_another_change();
    test_uncertain_add_with_another_file();
    test_uncertain_batch_with_a_removal();
    test_uncertain_add_and_another_library();
    test_rows_move_with_an_open_save();
    test_removal_after_an_uncertain_edit();
    test_an_uncertain_batch_with_nothing_to_change();
    test_busy_is_not_gone();
    test_refreshed_sites_that_are_gone();
    test_uncertain_files_stay_named();
    test_uncertain_batch_with_a_clash();
    test_remove();
    test_remove_what_was_asked();
    test_a_busy_library_changes_nothing();
    test_the_look();
    test_touch();
    test_channels_from_the_decoder();
    test_radio_settings_from_the_decoder();
    test_receiver();
    test_add_sites();
    test_attach_a_list();
    test_several_at_once();
    test_labels_of_copies();
    test_edit_after_an_uncertain_one();
    test_an_uncertain_edit_is_of_one_form();
    test_two_requests_after_an_uncertain_one();
    test_uncertain_removal();
    test_edit_of_what_cannot_be_shown();
    test_too_large();
    test_whole_lists_are_refused();
}
