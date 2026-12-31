// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_IMPORTS: what the user does with a shared import. A removal with its question, the systems that let go
 * of a site when their file is updated, and what is cleared after a start. */

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <algorithm>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/core/managed_share.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "imported_files_model.h"
#include "qt_ui.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "shared_imports_checks.h"

namespace shared_imports_checks {

namespace {

using dsd_qt::ImportedFilesModel;

constexpr const char* kChanged = "This file changed meanwhile. Look at it again.";
constexpr const char* kFirst = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kSecond = "0a0b0c0d-0000-4000-8000-000000000002";
constexpr const char* kLibraryUnread =
    "The saved systems, scan lists and decryption profiles could not be read, so nothing was removed. Try again.";
constexpr const char* kTargets = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";

/* The saved system @p uid, a site from RadioReference, with the file @p name in its field @p key. */
QVariantMap
site(const QString& uid, const QString& name, const char* key, const QString& file) {
    return {{"uid", uid},          {"name", name},   {"rrSid", 7},        {"rrSiteId", 3},
            {"siteName", "North"}, {"siteLat", 1.5}, {"avoidSite", true}, {key, file}};
}

/* A path that no system opens, so that nobody can tell where it leads. */
QString
unplaced() {
    return QLatin1Char('/') + QString(5000, QLatin1Char('a'));
}

bool
is_site(const QVariantMap& system) {
    return system.value("rrSid") == 7 && system.value("rrSiteId") == 3 && system.value("siteName") == "North"
           && system.value("avoidSite").toBool();
}

bool
is_ended(const QVariantMap& system) {
    return system.value("rrSid") == 0 && system.value("rrSiteId") == 0 && system.value("siteName") == ""
           && system.value("siteLat") == 0 && !system.value("avoidSite").toBool();
}

/* Asks for a removal, or agrees to one, and waits for the answer. */
QVariantMap
answer_to(ImportedFilesModel& model, const std::function<int()>& request) {
    QVariantMap answer;
    int id = 0;
    const QMetaObject::Connection told =
        QObject::connect(&model, &ImportedFilesModel::removalAnswered, &model, [&](int asked, const QVariantMap& said) {
            if (asked == id) {
                answer = said;
            }
        });
    id = request();
    expect("a removal is answered", wait_for(model, [&answer]() { return !answer.isEmpty(); }));
    QObject::disconnect(told);
    settle(model); // the list comes after the answer
    return answer;
}

QVariantMap
ask(ImportedFilesModel& model, const QVariantMap& row) {
    return answer_to(model,
                     [&]() { return model.askRemoval(row.value("path").toString(), row.value("mark").toString()); });
}

QVariantMap
agree(ImportedFilesModel& model, const QVariantMap& question) {
    return answer_to(model, [&]() { return model.confirmRemoval(question.value("id").toInt()); });
}

bool
is_refused(const QVariantMap& answer, const QString& message) {
    return answer.value("state") == "refused" && answer.value("message") == message;
}

/* An import that was refused with @p error. */
bool
is_refused(const QVariantMap& result, const QString& error, const QString& detail) {
    return !result.value("ok").toBool() && result.value("error") == error && result.value("detail") == detail;
}

bool
is_there(const QString& name) {
    return QFile::exists(import_path(name)) && QFile::exists(import_path(name + ".rr"));
}

bool
is_gone(const QString& name) {
    return !QFile::exists(import_path(name)) && !QFile::exists(import_path(name + ".rr"));
}

/* ---- Removing ---- */

void
check_question() {
    const QString file = named_path("a.csv");
    QVariantMap twice = site(kFirst, "One", "groupCsvPath", file);
    twice.insert("srcCsvPath", file);
    const QString third = "0a0b0c0d-0000-4000-8000-000000000003";
    const QVariantMap place{{"states", QVariantList{QVariantMap{{"stid", 1}}}}};
    clean(json_rows({twice,
                     site(kSecond, "", "chanCsvPath", file),
                     {{"uid", third}, {"name", "Repeaters"}, {"place", place}, {"chanCsvPath", file}},
                     // What an old version left of a site is neither a site nor a place.
                     {{"uid", "0a0b0c0d-0000-4000-8000-000000000004"},
                      {"name", "Old"},
                      {"siteName", "South"},
                      {"chanCsvPath", file}}}),
          json_rows({{{"uid", "l1"}, {"name", "Tour"}, {"targetSource", "csv"}, {"targetsCsvPath", file}},
                     {{"uid", "l2"}, {"name", "Night"}, {"groupCsvPath", file}}}));
    put_import("a.csv", kList, kSiteRecord);
    put_import("b.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap seen = row_of(model, "a.csv");
    // What another program puts in above changes nothing about which file this is.
    put_import("0.csv", kList, kOwnRecord);
    settle(model);
    const QVariantMap question = ask(model, seen);
    expect("the question names all who use it",
           question.value("state") == "ask" && question.value("name") == "a.csv"
               && question.value("systems").toStringList() == QStringList({"One", "a saved system", "Repeaters", "Old"})
               && question.value("lists").toStringList() == QStringList("Tour")
               && question.value("fallbackLists").toStringList() == QStringList("Night"));
    expect("nobody holds it, two systems end as sites and one only loses where it is",
           question.value("profiles").toStringList().isEmpty() && question.value("held").toStringList().isEmpty()
               && question.value("sites") == 2 && question.value("places") == 1 && !question.value("again").toBool());
    expect("nothing went by asking", is_there("a.csv") && is_site(stored("saved_systems", kFirst)));
    expect("an old question is none",
           is_refused(answer_to(model, [&]() { return model.confirmRemoval(question.value("id").toInt() - 1); }),
                      kChanged));

    const QVariantMap again = ask(model, seen);
    expect("it goes", agree(model, again).value("state") == "removed" && is_gone("a.csv")
                          && shown_names(model) == QStringList({"0.csv", "b.csv"}));
    const QVariantMap first = stored("saved_systems", kFirst);
    const QVariantMap tour = stored("scan_lists", "l1");
    expect("the systems let go of the file and of their site",
           first.value("groupCsvPath") == "" && first.value("srcCsvPath") == "" && is_ended(first)
               && stored("saved_systems", kSecond).value("chanCsvPath") == ""
               && is_ended(stored("saved_systems", kSecond)));
    expect("and the lists", tour.value("targetsCsvPath") == "" && tour.value("isDraft").toBool()
                                && stored("scan_lists", "l2").value("groupCsvPath") == "");
    expect("an agreement is good once", is_refused(agree(model, again), kChanged));
    expect("what is gone cannot be asked about", is_refused(ask(model, seen), kChanged));

    const QVariantMap own = ask(model, row_of(model, "b.csv"));
    expect("nobody uses the other one", own.value("systems").toStringList().isEmpty() && own.value("sites") == 0);
}

/* Who cannot let go is said by name, and the file stays. */
void
check_held() {
    const QString file = named_path("a.csv");
    const QString targets = named_path("t.csv");
    clean("[]", json_rows({{{"uid", "l1"}, {"name", "Tour"}, {"targetSource", "csv"}, {"targetsCsvPath", targets}}}),
          json_rows({{{"uid", kFirst}, {"label", "Keys"}, {"protocol", "dmr"}, {"mappingCsvPath", file}},
                     {{"uid", kSecond}, {"mappingCsvPath", file}},
                     {{"uid", kSecond}, {"label", "Same id"}, {"mappingCsvPath", file}},
                     {{"label", "No id"}, {"mappingCsvPath", file}, {"legacyCsvPath", file}}}));
    put_import("a.csv", "tg_dec,keyid_hex\n101,02\n", "kind = tgkeys\nsid = 0\n");
    put_import("m.csv", kMap, "kind = chan\nsid = 0\n");
    put_import("t.csv", QByteArray(kTargets) + "one,p25-trunk,450000000,m.csv,250,2000,x\n",
               "kind = targets\nsid = 0\nname = My sites.csv\n");
    put_import("damaged.csv", kList, "kind = what\n");
    put_import("free.csv", kList, "kind = what\n");
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap keys = ask(model, row_of(model, "a.csv"));
    expect("the profiles are named",
           keys.value("profiles").toStringList() == QStringList({"Keys", "a decryption profile", "Same id", "No id"}));
    const QVariantMap still = agree(model, keys);
    expect("a profile does not let go, whatever is agreed to",
           still.value("state") == "ask" && still.value("again").toBool()
               && still.value("profiles") == keys.value("profiles") && is_there("a.csv"));
    const QVariantMap through = ask(model, row_of(model, "m.csv"));
    expect("who names it through a list is named with the list",
           through.value("held").toStringList()
               == QStringList("Tour uses it through My sites.csv. Update or remove My sites.csv first."));
    expect("and it stays", agree(model, through).value("state") == "ask" && is_there("m.csv"));

    const QVariantMap unreadable = ask(model, row_of(model, "free.csv"));
    expect("one whose record cannot be read goes with it when nobody names it",
           agree(model, unreadable).value("state") == "removed" && is_gone("free.csv"));
    expect("a system names the other one",
           put_file(in_config("library/saved_systems.json"),
                    json_rows({{{"uid", kFirst}, {"name", "One"}, {"groupCsvPath", named_path("damaged.csv")}}})));
    const QVariantMap named = ask(model, row_of(model, "damaged.csv"));
    expect("then that is said",
           named.value("held").toStringList() == QStringList("Used by One. Choose another file there first."));
    expect("and it stays with its record", agree(model, named).value("state") == "ask" && is_there("damaged.csv"));
}

/* The other program at each point between the question and the removal. */
void
check_removing_beside_another() {
    const QString file = named_path("a.csv");
    clean(json_rows({{{"uid", kFirst}, {"name", "One"}, {"groupCsvPath", file}}}));
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    QVariantMap question = ask(model, row_of(model, "a.csv"));
    expect(
        "the other program names the file too",
        other(
            {"system",
             json_rows({{{"uid", kSecond}, {"name", "Two"}, {"srcCsvPath", file}}}).chopped(1).mid(1).toStdString()}));
    question = agree(model, question);
    expect("the question comes again with both",
           question.value("state") == "ask" && question.value("again").toBool()
               && question.value("systems").toStringList() == QStringList({"Two", "One"})
               && question.value("new").toStringList() == QStringList("Two"));
    expect("nothing was changed", is_there("a.csv") && stored("saved_systems", kFirst).value("groupCsvPath") == file);

    expect("its session uses the file", other({"use", "a.csv"}));
    expect("then it stays, and that is said",
           is_refused(agree(model, question), "The file is in use by the terminal program.") && is_there("a.csv")
               && stored("saved_systems", kFirst).value("groupCsvPath") == file);
    expect("its session is over", other({"use"}));

    question = ask(model, row_of(model, "a.csv"));
    dsd_managed_session_begin();
    expect("the window's session uses it",
           dsd_managed_use(file.toUtf8().constData()) == 1 && dsd_managed_session_narrow() == 0);
    expect("that is said in other words",
           is_refused(agree(model, question), "Stop listening to remove this file.") && is_there("a.csv"));
    dsd_managed_session_end();

    const QVariantMap before = row_of(model, "a.csv");
    question = ask(model, before);
    expect("the other program replaces it", other({"put", "a.csv", kOtherList, kOwnRecord}));
    expect("another file is not removed", is_refused(agree(model, question), kChanged) && is_there("a.csv")
                                              && stored("saved_systems", kFirst).value("groupCsvPath") == file);
    expect("the row is the new file's at once", row_of(model, "a.csv").value("accepted") == 1);
    expect("nobody is asked about it for the old row", is_refused(ask(model, before), kChanged));

    question = ask(model, row_of(model, "a.csv"));
    expect("the lock is held", other({"hold"}));
    expect("that is said too",
           is_refused(agree(model, question),
                      "Another program is saving at the moment, so nothing was removed. Try again."));
    expect("it lets go", other({"let"}));
    settle(model);

    question = ask(model, row_of(model, "a.csv"));
    expect("the library is another one", put_file(in_config("library/mark"), "0f0e0d0c0f0e0d0c0f0e0d0c0f0e0d0c"));
    question = agree(model, question);
    expect("its users are asked about anew", question.value("state") == "ask" && question.value("otherLibrary").toBool()
                                                 && !question.value("again").toBool()
                                                 && question.value("new").toStringList().isEmpty()
                                                 && is_there("a.csv"));
    expect("then it goes", agree(model, question).value("state") == "removed" && is_gone("a.csv"));
}

void
check_failures() {
    clean(json_rows({{{"uid", kFirst}, {"name", "One"}, {"groupCsvPath", named_path("a.csv")}}}));
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    QVariantMap question = ask(model, row_of(model, "a.csv"));
    const QString staging = import_path(".staging");
    QDir(staging).removeRecursively();
    expect("no change can be made", put_file(staging, "x"));
    expect("nothing was changed, and that is said",
           is_refused(agree(model, question), "The file could not be removed. Nothing was changed. Try again.")
               && is_there("a.csv") && stored("saved_systems", kFirst).value("groupCsvPath") == named_path("a.csv"));
    expect("it can be again", QFile::remove(staging));

    question = ask(model, row_of(model, "a.csv"));
    before_steps([](dsd_app_import_step step) {
        return step == DSD_APP_IMPORT_STEP_MOVE ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap half = agree(model, question);
    before_steps(nullptr);
    expect("the system let go, and the file stayed",
           is_refused(half, "The file was not fully removed. Look at Imported files again.") && is_there("a.csv")
               && stored("saved_systems", kFirst).value("groupCsvPath") == "");

    for (const char* const name : {"saved_systems", "scan_lists", "decryption_profiles"}) {
        const QString store = in_config(QStringLiteral("library/%1.json").arg(QLatin1String(name)));
        question = ask(model, row_of(model, "a.csv"));
        expect("a store cannot be read", QFile::remove(store) && QDir().mkpath(store));
        expect("what was agreed to before does not hold",
               is_refused(agree(model, question), kLibraryUnread) && is_there("a.csv"));
        expect("nobody knows who uses it", is_refused(ask(model, row_of(model, "a.csv")), kLibraryUnread));
        expect("the store is back", QDir().rmdir(store) && put_file(store, "[]"));
    }

    // The file goes, and a record that nobody understands cannot: it is listed again.
    put_import("odd.csv", kList, "kind = what\n");
    settle(model);
    question = ask(model, row_of(model, "odd.csv"));
    before_steps([](dsd_app_import_step step) {
        const std::string& file = file_of_step();
        const bool record = file.size() > 3 && file.compare(file.size() - 3, 3, ".rr") == 0;
        return step == DSD_APP_IMPORT_STEP_MOVE && record ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap record_left = agree(model, question);
    before_steps(nullptr);
    expect("that is not said to be removed",
           is_refused(record_left, "The file was not fully removed. Look at Imported files again.")
               && !QFile::exists(import_path("odd.csv")) && row_of(model, "odd.csv").value("unreadable").toBool());
    expect("then it goes", agree(model, ask(model, row_of(model, "odd.csv"))).value("state") == "removed");

    // Gone, with a list that nobody can read after it: a file is where the folder was.
    question = ask(model, row_of(model, "a.csv"));
    before_steps([](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_REMOVE) {
            (void)(QDir().rename(in_config("imports"), in_config("away")) && put_file(in_config("imports"), "x"));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap removed = agree(model, question);
    before_steps(nullptr);
    expect("it is removed", removed.value("state") == "removed" && is_gone("a.csv"));
    expect("the list is said to be old, not the folder unchanged",
           model.readError() == "The list of imported files could not be read again and may be out of date.");
    expect("it can be read again",
           QFile::remove(in_config("imports")) && QDir().rename(in_config("away"), in_config("imports")));
    settle(model);
    expect("then it is", model.readError().isEmpty() && model.count() == 0);
}

/* What came of a removal is told before the list is read again, which can take long. */
void
check_answer_before_the_list() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap question = ask(model, row_of(model, "a.csv"));
    int listed = -1;
    QObject::connect(&model, &ImportedFilesModel::removalAnswered, &model, [&]() { listed = model.count(); });
    expect("it is removed", agree(model, question).value("state") == "removed");
    expect("the list was the one of before then, and is right after it", listed == 1 && model.count() == 0);
}

/* A bundle that is there goes with its import, and stays whole while a session uses one file of it. */
void
check_bundle() {
    clean();
    expect("a bundle", QDir().mkpath(import_path("bundles/b1/r1"))
                           && put_file(import_path("bundles/b1/r1/0.csv"), "id,key\n1,5\n"));
    put_import("bundles/b1/map.csv", kMap, "kind = chan\nsid = 0\nbundle = b1\n");
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QMap<QString, QByteArray> before = all_imports();
    expect("the other program uses a companion", other({"use", "bundles/b1/r1/0.csv"}));
    const QVariantMap question = ask(model, row_of(model, "bundles/b1/map.csv"));
    expect("then all of it stays, and it is said whose session that is",
           is_refused(agree(model, question), "The file is in use by the terminal program.")
               && all_imports() == before);
    expect("its session is over", other({"use"}));
    expect("it goes whole", agree(model, ask(model, row_of(model, "bundles/b1/map.csv"))).value("state") == "removed"
                                && !QFileInfo::exists(import_path("bundles/b1")) && model.count() == 0);
}

/* A file for the running session is protected while the command that names it is sent, and only then. */
void
check_session_file() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    QStringList told;
    bool replaced = true;
    QObject::connect(&model, &ImportedFilesModel::sessionFileHeld, &model, [&](int, const QString& refusal) {
        replaced = other({"put", "a.csv", kOtherList, kOwnRecord});
        told.append(refusal);
    });
    const auto hold = [&](const QVariantMap& row) {
        told.clear();
        (void)model.holdForSession(row.value("path").toString(), row.value("mark").toString());
        expect("that is answered", told.isEmpty() && wait_for(model, [&told]() { return !told.isEmpty(); }));
        settle(model);
        return told.value(0);
    };
    dsd_managed_session_begin();
    expect("a session that uses nothing yet", dsd_managed_session_narrow() == 0);
    const QVariantMap seen = row_of(model, "a.csv");
    expect("the other program cannot replace it meanwhile", hold(seen).isEmpty() && !replaced);
    expect("the lock is held", other({"hold"}));
    expect("then nothing is sent, and it is said who is at it",
           hold(seen).startsWith("The file is ") && told.size() == 1);
    expect("it lets go", other({"let"}));
    expect("the other program can replace it after that", other({"put", "a.csv", kList, kOwnRecord}));
    expect("another file is not sent", hold(seen) == kChanged);
    dsd_managed_session_end();
}

/* A press on a sheet is about the file that the user saw. */
void
check_still() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap seen = row_of(model, "a.csv");
    const auto still = [&]() { return model.rowStill(seen.value("path").toString(), seen.value("mark").toString()); };
    expect("it is still that", still() == 0);
    expect("the other program replaces it", other({"put", "a.csv", kOtherList, kOwnRecord}));
    expect("another file is not, although the list does not know yet",
           row_of(model, "a.csv").value("mark") == seen.value("mark") && still() == -1);
    expect("then the list is read",
           wait_for(model, [&]() { return row_of(model, "a.csv").value("mark") != seen.value("mark"); }));
}

/* ---- Updating ---- */

void
check_sites_let_go() {
    const QString file = named_path("site.csv");
    clean(json_rows(
        {site(kFirst, "One", "groupCsvPath", file), site(kSecond, "Two", "groupCsvPath", named_path("own.csv"))}));
    put_import("site.csv", kList, kSiteRecord);
    put_import("own.csv", kList, kOwnRecord);
    int asked = 0;
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QString source = source_file("new.csv", kOtherList);
    (void)ask(model, row_of(model, "site.csv")); // the library is read, and then changed by the other program
    expect("the other program saves the system",
           other({"system", json_rows({{{"uid", kFirst}, {"name", "Uno"}}}).chopped(1).mid(1).toStdString()}));
    model.setAfterUserReplace([&asked](const QString&) { return ++asked > 0; });
    const QVariantMap result = import_file(model, source, "group", row_of(model, "site.csv"));
    const QVariantMap first = stored("saved_systems", kFirst);
    expect("the file is updated", result.value("ok").toBool() && !result.contains("sitesKept"));
    expect("the system that uses it is no site any more, and keeps the file and the other program's name",
           is_ended(first) && first.value("groupCsvPath") == file && first.value("name") == "Uno");
    expect("another one keeps its site", is_site(stored("saved_systems", kSecond)));
    expect("the window's own systems are not asked", asked == 0);
    expect("the user's own file ends no site",
           import_file(model, source, "group", row_of(model, "own.csv")).value("ok").toBool()
               && is_site(stored("saved_systems", kSecond)));

    put_import("site.csv", kList, kSiteRecord);
    settle(model);
    const QString store = in_config("library/saved_systems.json");
    expect("the systems cannot be read", QFile::rename(store, store + ".held") && QDir().mkpath(store));
    const QVariantMap kept = import_file(model, source, "group", row_of(model, "site.csv"));
    expect("the update stands, and that is said", kept.value("ok").toBool() && kept.value("sitesKept").toBool()
                                                      && file_at(import_path("site.csv")) == kOtherList);
    expect("the store is back", QDir().rmdir(store) && QFile::rename(store + ".held", store));
}

/* A system of the library, one more or with other fields, as words for the other program. */
std::vector<std::string>
save_words(const QVariantMap& system) {
    return {"system", json_rows({system}).chopped(1).mid(1).toStdString()};
}

/* The other program between the update and the systems that let go. */
void
check_sites_changed_meanwhile() {
    const QString file = named_path("site.csv");
    const QList<QVariantMap> systems{site(kFirst, "One", "groupCsvPath", file),
                                     site(kSecond, "Two", "groupCsvPath", file)};
    const QString third = "0a0b0c0d-0000-4000-8000-000000000003";
    clean(json_rows(systems));
    put_import("site.csv", kList, kSiteRecord);
    put_import("later.csv", kList, kSiteRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    // The folder of the change goes last, with the new file there and nobody holding the lock.
    before_steps([&](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_REMOVE) {
            expect("one system names another import",
                   other(save_words({{"uid", kFirst}, {"groupCsvPath", named_path("later.csv")}})));
            expect("a site that is new names the file", other(save_words(site(third, "Three", "groupCsvPath", file))));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result =
        import_file(model, source_file("new.csv", kOtherList), "group", row_of(model, "site.csv"));
    before_steps(nullptr);
    expect("the update stands, and a system that changed is said",
           result.value("ok").toBool() && result.value("sitesKept").toBool());
    expect("the one that names another import keeps its site", is_site(stored("saved_systems", kFirst)));
    expect("so does the new one, which nobody asked about", is_site(stored("saved_systems", third)));
    expect("the other one lets go", is_ended(stored("saved_systems", kSecond)));
}

/* Who names a file that nobody can place may mean the one that was updated. */
void
check_sites_unplaced() {
    QVariantMap lost = site(kSecond, "Two", "groupCsvPath", unplaced());
    clean(json_rows({site(kFirst, "One", "groupCsvPath", named_path("site.csv")), lost}));
    put_import("site.csv", kList, kSiteRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap asked = ask(model, row_of(model, "site.csv"));
    expect("it cannot be told what it names", asked.value("held").toStringList().size() == 1);
    const QVariantMap result =
        import_file(model, source_file("new.csv", kOtherList), "group", row_of(model, "site.csv"));
    expect("that is said", result.value("ok").toBool() && result.value("sitesKept").toBool());
    expect("the known one lets go, the other one stays as it is",
           is_ended(stored("saved_systems", kFirst)) && is_site(stored("saved_systems", kSecond)));
}

/* An update that fails: a site ends only when the file may be another one. */
void
check_sites_of_a_failed_update() {
    const QByteArray systems = json_rows({site(kFirst, "One", "groupCsvPath", named_path("site.csv"))});
    clean(systems);
    put_import("site.csv", kList, kSiteRecord);
    const QMap<QString, QByteArray> before = all_imports();
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QString source = source_file("new.csv", kOtherList);
    const auto saved = []() { return file_at(in_config("library/saved_systems.json")); };
    expect("the other program uses the file", other({"use", "site.csv"}));
    expect("an update that is refused leaves the file, its record and the site",
           is_refused(import_file(model, source, "group", row_of(model, "site.csv")), "busy",
                      "The file is in use by the terminal program.")
               && all_imports() == before && saved() == systems);
    expect("its session is over", other({"use"}));

    int moves = 0;
    before_steps([&moves](dsd_app_import_step step) {
        const bool moving = step == DSD_APP_IMPORT_STEP_MOVE && ++moves > 1;
        return moving || step == DSD_APP_IMPORT_STEP_BACK ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result = import_file(model, source, "group", row_of(model, "site.csv"));
    before_steps(nullptr);
    const QString told = result.value("detail").toString();
    expect(
        "the record alone could not be put back",
        result.value("error") == "untold"
            && told.startsWith(
                "site.csv was not replaced, but its details could not be put back: look at it before you use it. What "
                "was there before is in "));
    const QString kept = QDir::fromNativeSeparators(told.mid(told.indexOf(" is in ") + 7).chopped(1));
    const QMap<QString, QByteArray> all = all_imports();
    expect("the record of before is in the folder it says",
           std::any_of(all.keyBegin(), all.keyEnd(), [&](const QString& path) {
               return path.startsWith(kept + '/') && all.value(path) == kSiteRecord;
           }));
    expect("the file is the one of before, so no site ends",
           file_at(import_path("site.csv")) == kList && saved() == systems);
}

/* ---- After a start ---- */

void
clean_up(ImportedFilesModel& model) {
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::prune_missing_csv_paths(&model, &systems, &lists);
    settle(model);
}

void
check_clean_up() {
    const QString elsewhere = in_config("not here.csv");
    QVariantMap own = site(kFirst, "One", "groupCsvPath", named_path("own.csv"));
    own.insert("srcCsvPath", named_path("there.csv"));
    QList<QVariantMap> systems{own};
    systems.append(site(kSecond, "Two", "groupCsvPath", named_path("site.csv")));
    systems.append(site("0a0b0c0d-0000-4000-8000-000000000003", "Three", "groupCsvPath", named_path("unknown.csv")));
    systems.append(site("0a0b0c0d-0000-4000-8000-000000000004", "Four", "groupCsvPath", elsewhere));
    systems.append(site("0a0b0c0d-0000-4000-8000-000000000005", "Five", "keyCsvPath", named_path("keys.csv")));
    const QByteArray stores = json_rows(systems);
    const QString profiles = in_config("library/decryption_profiles.json");
    const QString lists = in_config("library/scan_lists.json");
    const QByteArray tours = json_rows(
        {{{"uid", "l1"}, {"name", "Tour"}, {"targetSource", "csv"}, {"targetsCsvPath", named_path("t.csv")}}});
    clean(stores, tours);
    put_import("there.csv", "radio_id,mode,alias\n1001,A,One\n", "kind = src\nsid = 0\n");
    for (const char* const name : {"own.csv.rr", "t.csv.rr", "nobody.csv.rr"}) {
        expect("a record that is left", put_file(import_path(name), kOwnRecord));
    }
    expect("one from RadioReference", put_file(import_path("site.csv.rr"), kSiteRecord));
    Host host;
    ImportedFilesModel model(&host);
    settle(model); // or a listing would have the folder open that is renamed
    const QMap<QString, QByteArray> imports_before = all_imports();
    const auto is_as_it_was = [&]() {
        return file_at(in_config("library/saved_systems.json")) == stores && file_at(lists) == tours
               && all_imports() == imports_before;
    };
    const QString imports = in_config("imports");
    expect("the folder cannot be listed", QDir().rename(imports, in_config("away")) && put_file(imports, "x"));
    clean_up(model);
    expect("the folder is back", QFile::remove(imports) && QDir().rename(in_config("away"), imports));
    expect("nothing is cleared then", is_as_it_was());
    expect("the lock is held", other({"hold"}));
    clean_up(model);
    expect("nor then", is_as_it_was());
    expect("it lets go", other({"let"}));

    // One folder that nobody can look into is enough: what is in it is not known. Not for a user who may read all.
    const QString closed = import_path("bundles/b1");
    expect("a bundle", QDir().mkpath(closed));
    const QFileDevice::Permissions open = QFile::permissions(closed);
    if (QFile::setPermissions(closed, QFileDevice::Permissions()) && !QDir(closed).isReadable()) {
        clean_up(model);
        expect("nor while a part of it cannot be listed", file_at(in_config("library/saved_systems.json")) == stores
                                                              && file_at(lists) == tours
                                                              && QFile::exists(import_path("own.csv.rr")));
    }
    expect("it can be looked into again", QFile::setPermissions(closed, open) && QDir().rmdir(closed));

    // Each of these is the only reason.
    expect("a profile names one that is gone",
           put_file(profiles,
                    json_rows({{{"uid", kFirst}, {"label", "Keys"}, {"legacyCsvPath", named_path("keys.csv")}}})));
    clean_up(model);
    expect("nor while somebody cannot let go", is_as_it_was());
    expect("a store is damaged", put_file(profiles, "[{\"uid\""));
    clean_up(model);
    expect("nor while a store is not whole", is_as_it_was());
    expect("a profile names what nobody can place",
           put_file(profiles, json_rows({{{"uid", kFirst}, {"label", "Keys"}, {"legacyCsvPath", unplaced()}}})));
    clean_up(model);
    expect("nor while it cannot be told which file somebody names", is_as_it_was());

    expect("there is none", put_file(profiles, "[]"));
    clean_up(model);
    const QVariantMap first = stored("saved_systems", kFirst);
    expect("the user's own list that is gone ends no site",
           first.value("groupCsvPath") == "" && is_site(first) && first.value("srcCsvPath") == named_path("there.csv"));
    const QVariantMap second = stored("saved_systems", kSecond);
    expect("one from RadioReference does", second.value("groupCsvPath") == "" && is_ended(second));
    expect("so does one whose record is gone too",
           is_ended(stored("saved_systems", "0a0b0c0d-0000-4000-8000-000000000003")));
    const QVariantMap fourth = stored("saved_systems", "0a0b0c0d-0000-4000-8000-000000000004");
    expect("a file elsewhere is the user's own affair", fourth.value("groupCsvPath") == elsewhere && is_site(fourth));
    expect("what a profile named goes when it does not any more",
           stored("saved_systems", "0a0b0c0d-0000-4000-8000-000000000005").value("keyCsvPath") == "");
    expect("the scan list is a draft", stored("scan_lists", "l1").value("isDraft").toBool()
                                           && stored("scan_lists", "l1").value("targetsCsvPath") == "");
    expect("the records that were left are gone", names_there() == QStringList({"there.csv", "there.csv.rr"}));
    const QByteArray settled = file_at(in_config("library/saved_systems.json"));
    clean_up(model);
    expect("a second time changes nothing", file_at(in_config("library/saved_systems.json")) == settled);
}

/* A record that was left, which nobody is known to name, while a list names a file that nobody can place. */
void
check_clean_up_unplaced() {
    clean("[]",
          json_rows({{{"uid", "l1"}, {"name", "Tour"}, {"targetSource", "csv"}, {"targetsCsvPath", unplaced()}}}));
    expect("a record that is left", put_file(import_path("own.csv.rr"), kOwnRecord));
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    clean_up(model);
    expect("it stays: the list can mean its file", names_there() == QStringList("own.csv.rr"));
    expect("the list is gone", put_file(in_config("library/scan_lists.json"), "[]"));
    clean_up(model);
    expect("then the record goes", names_there().isEmpty());

    // The clean-up is through, and the list cannot be read after it: a file is where the folder was.
    expect("a record that is left again", put_file(import_path("own.csv.rr"), kOwnRecord));
    before_steps([](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_REMOVE) {
            (void)(QDir().rename(in_config("imports"), in_config("away")) && put_file(in_config("imports"), "x"));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    clean_up(model);
    before_steps(nullptr);
    expect("the list is said to be old, not the folder unchanged",
           model.readError() == "The list of imported files could not be read again and may be out of date.");
    expect("it can be read again",
           QFile::remove(in_config("imports")) && QDir().rename(in_config("away"), in_config("imports")));
    settle(model);
    expect("then it is", model.readError().isEmpty() && names_there().isEmpty());
}

/* An import whose file is gone and whose bundle is there: another system can name a file in that. */
void
check_clean_up_beside_a_bundle() {
    const QByteArray systems = json_rows(
        {site(kFirst, "One", "chanCsvPath", named_path("bundles/b1/map.csv")),
         site(kSecond, "Two", "groupCsvPath", named_path("bundles/b1/r1/0.csv")),
         site("0a0b0c0d-0000-4000-8000-000000000003", "Three", "groupCsvPath", named_path("gone.csv")),
         site("0a0b0c0d-0000-4000-8000-000000000004", "Four", "srcCsvPath", named_path("bundles/b1/r1/1.csv"))});
    clean(systems);
    expect("a bundle without its map",
           QDir().mkpath(import_path("bundles/b1/r1")) && put_file(import_path("bundles/b1/r1/0.csv"), kList)
               && put_file(import_path("bundles/b1/map.csv.rr"), "kind = chan\nsid = 0\nbundle = b1\n"));
    const QMap<QString, QByteArray> before = all_imports();
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    clean_up(model);
    expect("all of it stays", all_imports() == before);
    expect("and so do those who name it",
           stored("saved_systems", kFirst).value("chanCsvPath") == named_path("bundles/b1/map.csv")
               && stored("saved_systems", kSecond).value("groupCsvPath") == named_path("bundles/b1/r1/0.csv")
               && stored("saved_systems", "0a0b0c0d-0000-4000-8000-000000000004").value("srcCsvPath")
                      == named_path("bundles/b1/r1/1.csv"));
    expect("another one that is gone is cleared",
           stored("saved_systems", "0a0b0c0d-0000-4000-8000-000000000003").value("groupCsvPath") == "");
}

/* The window is closed while an import goes, before its files move: those that named it have let go, and it went whole.
 * */
void
check_closing_while_removing() {
    for (int round = 0; round < 5; round++) {
        clean(json_rows({{{"uid", kFirst}, {"name", "One"}, {"groupCsvPath", named_path("a.csv")}}}));
        put_import("a.csv", kList, kOwnRecord);
        put_import("b.csv", kList, kOwnRecord);
        QMap<QString, QByteArray> others = all_imports();
        others.remove(import_path("a.csv"));
        others.remove(import_path("a.csv.rr"));
        Gate gate;
        Host host;
        auto model = std::make_unique<ImportedFilesModel>(&host);
        settle(*model);
        const QVariantMap question = ask(*model, row_of(*model, "a.csv"));
        before_steps([&gate](dsd_app_import_step step) {
            if (step == DSD_APP_IMPORT_STEP_MOVE) {
                gate.pass_at_last();
            }
            return DSD_APP_IMPORT_STEP_GO;
        });
        (void)model->confirmRemoval(question.value("id").toInt());
        expect("its files are about to move", gate.await());
        gate.open();
        model.reset();
        expect("the worker is through", gate.await_end()); // the model waits for two seconds only
        before_steps(nullptr);
        expect("nobody names it, and it is gone with its record",
               stored("saved_systems", kFirst).value("groupCsvPath") == "" && is_gone("a.csv"));
        expect("the other one is as it was, and nothing is left of the change", all_imports() == others);
    }
}

} // namespace

void
check_actions() {
    check_question();
    check_held();
    check_removing_beside_another();
    check_failures();
    check_answer_before_the_list();
    check_bundle();
    check_session_file();
    check_still();
    check_sites_let_go();
    check_sites_changed_meanwhile();
    check_sites_unplaced();
    check_sites_of_a_failed_update();
    check_clean_up();
    check_clean_up_unplaced();
    check_clean_up_beside_a_bundle();
    check_closing_while_removing();
}

} // namespace shared_imports_checks
