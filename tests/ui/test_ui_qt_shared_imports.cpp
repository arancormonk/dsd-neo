// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_IMPORTS: the window's list made of the records beside the files, told of what the terminal program does,
 * and single files put in and replaced. */

#include <QAbstractItemModel>
#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <chrono>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/core/managed_share.h>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "import_service.h"
#include "imported_files_model.h"
#include "realtime_clock.h"
#include "shared_imports_checks.h"
#include "shared_imports_probe.h"

namespace shared_imports_checks {

namespace {

using dsd_qt::ImportedFilesModel;

constexpr const char* kTargets = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                 "one,p25-trunk,450000000,,250,2000,x\n";
constexpr const char* kUnread = "The imported files could not be read. Nothing was changed.";
constexpr const char* kChanged = "This file changed meanwhile. Look at it again.";
constexpr const char* kInUse = "The file is in use by the terminal program.";

bool
is_refused(const QVariantMap& result, const char* error, const QString& detail) {
    return !result.value("ok").toBool() && result.value("error") == QLatin1String(error)
           && result.value("detail").toString() == detail;
}

/* ---- What is listed ---- */

/* The four outcomes, and each field of a row by the record. */
void
check_outcomes() {
    clean();
    put_import("own.csv", kList, "kind = group\nsid = 0\nname = Süd: \"alles\".csv\nrows = 120 3\n");
    put_import("site.csv", kList, kSiteRecord);
    put_import("old site.csv", kList, "kind = group\nsid = 7\nsite_ids = 3\npartial_enc_as_de = 0\n");
    put_import("damaged.csv", kList, "sid = 7\n");
    expect("a file without a record", put_file(import_path("mine.csv"), kList));
    expect("a record without a file", put_file(import_path("gone.csv.rr"), kOwnRecord));
    expect("a bundle", QDir().mkpath(import_path("bundles/b1")));
    put_import("bundles/b1/map.csv", kMap, "kind = chan\nsid = 0\nbundle = b1\n");
    Host host;
    ImportedFilesModel model(&host);
    expect("nor how many rows a file has", model.countedRows(import_path("own.csv")) == -1);
    expect("nothing is known before the list was read, and that is said",
           model.shared() && !model.isListed() && model.count() == 0
               && model.listNote() == "Reading the imported files…");
    settle(model);
    expect("it is known then", model.isListed() && model.readError().isEmpty() && model.listNote().isEmpty());
    expect("imports and what cannot be read are listed, and nothing else",
           shown_names(model)
               == QStringList({"map.csv", "damaged.csv", "old site.csv", "Süd: \"alles\".csv", "site.csv"}));

    const QVariantMap own = row_of(model, "own.csv");
    expect("a file that is not there has no rows, and it is known",
           model.countedRows(named_path("own.csv")) == 120 && model.countedRows(named_path("nothing.csv")) == 0);
    expect("nobody knows what one is whose record cannot be read", model.countedRows(named_path("damaged.csv")) == -1);
    expect("the counts are the record's", own.value("accepted") == 120 && own.value("skipped") == 3);
    expect("the user's own file", own.value("type") == "group" && own.value("origin") == "" && own.value("rrSid") == 0
                                      && own.value("rrKind") == "" && !own.value("unreadable").toBool());
    const QVariantMap site = row_of(model, "site.csv");
    expect("a file from RadioReference", site.value("origin") == "radioreference" && site.value("rrSid") == 7
                                             && site.value("rrKind") == "group" && site.value("rrSiteIds") == "3,4"
                                             && site.value("importedAt").toLongLong() == 1700000000);
    expect("its answer about encrypted talkgroups", site.value("rrEncryptionPolicy") == 1);
    expect("rows nobody counted are counted", site.value("accepted") == 2 && site.value("skipped") == 0);
    const QVariantMap old = row_of(model, "old site.csv");
    expect("the answer the terminal stores",
           old.value("rrEncryptionPolicy") == 2 && !old.value("rrPartialEnc").toBool());
    expect("a bundle is named",
           row_of(model, "bundles/b1/map.csv").value("bundleRoot").toString() == import_path("bundles/b1"));

    const int damaged = model.rowForPath(import_path("damaged.csv"));
    expect("a record that cannot be read has no type and no origin",
           model.get(damaged).value("unreadable").toBool() && model.get(damaged).value("type") == ""
               && model.get(damaged).value("origin") == ""
               && model.index(damaged).data(ImportedFilesModel::UnreadableRole).toBool()
               && !model.index(damaged + 1).data(ImportedFilesModel::UnreadableRole).toBool());
    expect("no picker has it", model.entriesForType("group").size() == 3 && model.entriesForType("chan").size() == 1);
    put_import("targets.csv", kTargets, "kind = targets\nsid = 0\n");
    expect("a target list is one, before the list knows of it",
           model.isTargetList(named_path("targets.csv")) && model.unreadableText(named_path("targets.csv")).isEmpty()
               && !model.isTargetList(named_path("own.csv")));
    expect("its record is damaged", put_file(import_path("targets.csv.rr"), "sid = 0\n"));
    expect("then nobody knows",
           !model.isTargetList(named_path("targets.csv"))
               && model.unreadableText(named_path("targets.csv")) == "targets.csv cannot be read.");
    expect("it is no target list, and that is said",
           !model.isTargetList(named_path("damaged.csv"))
               && model.unreadableText(named_path("damaged.csv")) == "damaged.csv cannot be read."
               && model.targetPreview(named_path("damaged.csv")).value("error") == "damaged.csv cannot be read.");
    expect("others are told apart from it", model.unreadableText(named_path("own.csv")).isEmpty()
                                                && model.unreadableText(named_path("mine.csv")).isEmpty()
                                                && model.unreadableText(named_path("nothing.csv")).isEmpty());
    expect("what is gone cost nobody a file and no reference", model.takePrunedPaths().isEmpty());
}

/* A saved system can write a path in another way. */
void
check_spellings() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    expect("the path of the list", model.rowForPath(import_path("a.csv")) == 0);
    expect("one with a detour", model.rowForPath(in_config("imports/../imports/a.csv")) == 0);
    expect("no path", model.rowForPath(QString()) == -1);
    expect("another file", model.rowForPath(import_path("b.csv")) == -1);
    const QString link = in_config("other-way");
    if (shared_imports_link(in_config("imports").toUtf8().constData(), link.toUtf8().constData()) != 0) {
        expect("one through a link", model.rowForPath(link + "/a.csv") == 0);
        shared_imports_unlink(link.toUtf8().constData());
    }
}

/* ---- What another program does ---- */

/* A list on the screen keeps its place: only what is another file is another row. */
void
check_merging() {
    clean();
    put_import("b.csv", kList, kOwnRecord);
    put_import("d.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QPersistentModelIndex kept(model.index(1));
    const QString mark = row_of(model, "d.csv").value("mark").toString();
    const QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    const QSignalSpy changes(&model, &QAbstractItemModel::dataChanged);
    const QSignalSpy told(&model, &ImportedFilesModel::entriesChanged);
    settle(model);
    expect("nothing new is no change", told.isEmpty());
    expect("the other program imports",
           other({"put", "a.csv", kList, kOwnRecord}) && other({"put", "c.csv", kList, kOwnRecord}));
    settle(model);
    expect("rows are put in where they belong",
           shown_names(model) == QStringList({"a.csv", "b.csv", "c.csv", "d.csv"}));
    expect("a row stays the row of its file", kept.row() == 3 && row_of(model, "d.csv").value("mark") == mark);
    expect("no row is another one because of it, and it is said once",
           changes.isEmpty() && resets.isEmpty() && told.size() == 1);

    expect("the other program replaces one and takes one away",
           other({"put", "d.csv", kOtherList, kOwnRecord}) && other({"take", "b.csv"}));
    settle(model);
    expect("the row went", shown_names(model) == QStringList({"a.csv", "c.csv", "d.csv"}));
    expect("the replaced one is told, in its place", changes.size() == 1 && kept.row() == 2
                                                         && row_of(model, "d.csv").value("mark") != mark
                                                         && row_of(model, "d.csv").value("accepted") == 1);
    expect("a file that comes back is not the one of before",
           other({"take", "d.csv"}) && other({"put", "d.csv", kOtherList, kSiteRecord}));
    settle(model);
    expect("its record counts too", row_of(model, "d.csv").value("origin") == "radioreference");
    // Two talkgroups are no targets: the count is of the file as its record says what it is.
    expect("a record alone is another one", put_file(import_path("a.csv.rr"), "kind = targets\nsid = 0\n"));
    settle(model);
    expect("its rows are counted anew", row_of(model, "a.csv").value("type") == "trunkTargets"
                                            && row_of(model, "a.csv").value("accepted") == 0
                                            && row_of(model, "a.csv").value("skipped").toInt() > 0);
    expect("and another one again", put_file(import_path("a.csv.rr"), kSiteRecord));
    settle(model);
    expect("that shows as well", row_of(model, "a.csv").value("origin") == "radioreference");
}

/* An error is no empty list. */
void
check_errors() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    const QString imports = in_config("imports");
    expect("the folder is no folder any more", QDir().rename(imports, in_config("away")) && put_file(imports, "x"));
    settle(model);
    expect("the rows stay, and it is said", model.count() == 1 && removed.isEmpty() && model.readError() == kUnread);
    {
        ImportedFilesModel late(&host);
        settle(late);
        expect("a list that was never read is not known to be empty",
               late.count() == 0 && !late.isListed() && late.readError() == kUnread);
    }
    expect("nothing can be imported then",
           is_refused(import_file(model, source_file("n.csv", kList), "group"), "busy", kUnread));
    expect("the folder is back", QFile::remove(imports) && QDir().rename(in_config("away"), imports));
    settle(model);
    expect("the error is over", model.count() == 1 && model.readError().isEmpty());

    expect("the other program holds the lock", other({"hold"}));
    settle(model);
    expect("a busy lock is an error too", model.count() == 1 && model.readError() == kUnread);
    expect("it lets go", other({"let"}));
    expect("the list is tried again by itself", wait_for(model, [&model]() { return model.readError().isEmpty(); }));
}

/* A list that somebody looks at follows the other program. */
void
check_watching() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    auto screen = std::make_unique<QObject>();
    model.watch(screen.get(), true);
    settle(model);
    // As where the file system counts in long steps: the folder has the time that was seen, which was a new one then.
    const QString folder = in_config("imports");
    const std::filesystem::path path(folder.toStdU16String());
    const auto age_ms = [&folder]() {
        return dsd_qt::realtimeMSecsSinceEpoch() - QFileInfo(folder).lastModified().toMSecsSinceEpoch();
    };
    const auto list_at_age = [&](int ms) {
        const auto now = std::filesystem::last_write_time(path) + std::chrono::milliseconds(age_ms());
        std::filesystem::last_write_time(path, now - std::chrono::milliseconds(ms));
        settle(model);
        return age_ms();
    };
    int tries = 0;
    while (list_at_age(1500) >= 3000 && ++tries < 20) {} // or the machine was too slow for a time that is new
    const auto time = std::filesystem::last_write_time(path);
    expect("the other program imports", other({"put", "b.csv", kList, kOwnRecord}));
    std::filesystem::last_write_time(path, time);
    expect("the new import shows", wait_for(model, [&model]() { return model.count() == 2; }));
    expect("the folder is old", list_at_age(10000) >= 3000);
    expect("the other program imports again", other({"put", "c.csv", kList, kOwnRecord}));
    expect("that shows by the folder's time", wait_for(model, [&model]() { return model.count() == 3; }));
    expect("and goes again", other({"take", "c.csv"}) && wait_for(model, [&model]() { return model.count() == 2; }));
    screen.reset();
    expect("the other program takes it away", other({"take", "b.csv"}));
    QObject viewer;
    model.watch(&viewer, true);
    expect("a screen that opens reads the list", wait_for(model, [&model]() { return model.count() == 1; }));
    model.watch(&viewer, false);
    model.watch(&viewer, false);
}

/* ---- One file ---- */

struct Kind {
    const char* type;
    const char* kind;
    const char* text;
    int rows;
};

/* Each kind of file goes in with a record that says what it is, and nothing else is written. */
void
check_kinds() {
    static const Kind kinds[] = {
        {"group", "group", kList, 2},
        {"chan", "chan", kMap, 2},
        {"p25Bandplan", "iden", "iden,base_hz,spacing_hz,chan_type,tx_offset_hz\n1,851006250,6250,1,-45000000\n", 1},
        {"src", "src", "radio_id,mode,alias\n1001,A,One\n", 1},
        {"keysDec", "keysDec", "id,key\n1,12345\n", 1},
        {"keysHex", "keysHex", "id,value\n01,0A0A0B0B0C\n", 1},
        {"vertexKeys", "vertex", "key_hex,keystream_spec\n1,8:AA\n", 1},
        {"dmrTgKeys", "tgkeys", "tg_dec,keyid_hex\n101,02\n", 1},
        {"trunkTargets", "targets", kTargets, 1}};
    clean();
    const QStringList data = data_files();
    Host host;
    auto service = std::make_unique<dsd_qt::ImportService>(host.importTransport());
    ImportedFilesModel model(&host, service.get());
    for (const Kind& kind : kinds) {
        const QString name = QString::fromLatin1(kind.type) + ".csv";
        const QVariantMap result = import_file(model, source_file(name, kind.text), kind.type);
        const QByteArray record = file_at(import_path(name + ".rr"));
        const std::string what = std::string("imported: ") + kind.type;
        expect(what.c_str(), result.value("ok").toBool() && result.value("error") == ""
                                 && result.value("path").toString() == import_path(name)
                                 && row_of(model, name).value("type") == QLatin1String(kind.type)
                                 && row_of(model, name).value("accepted") == kind.rows
                                 && file_at(import_path(name)) == kind.text);
        expect("its record", record.contains(QByteArray("kind = ") + kind.kind + "\n") && record.contains("\nsid = 0\n")
                                 && record.contains("\nrows = " + QByteArray::number(kind.rows) + " 0\n")
                                 && record.contains("\npartial_enc_as_de = 1\n")
                                 && !record.contains("encryption_policy") && !record.contains("\nname = "));
    }
    expect("all are in the list at once", model.count() == 9);
    expect("the copies are through", wait_for_service(*service));
    service.reset(); // which waits until its last staged copy is gone
    expect("the window's own folder has no index, no journal and no copy", data_files() == data);
    expect("nothing is left of the changes", QDir(import_path(".staging")).isEmpty());
}

void
check_names() {
    clean(json_rows({{{"uid", "0a0b0c0d-0000-4000-8000-000000000001"},
                      {"name", "S"},
                      {"groupCsvPath", named_path("missing.csv")}}}));
    Host host;
    ImportedFilesModel model(&host);
    const QString list = source_file("list.csv", kList);
    expect("the first", import_file(model, list, "group").value("name") == "list.csv");
    const QVariantMap second = import_file(model, list, "group");
    expect("the second is told apart",
           second.value("name") == "list (2).csv" && second.value("path").toString() == import_path("list (2).csv"));
    const QVariantMap taken = import_file(model, source_file("missing.csv", kList), "group");
    expect("a file that a saved system misses does not come back as another one",
           taken.value("path").toString() == import_path("missing (2).csv"));
    const QString odd = source_file("~a$b.csv", kList);
    expect("a name that a path cannot have is kept in the record",
           import_file(model, odd, "group").value("path").toString() == import_path("_a_b.csv")
               && import_file(model, odd, "group").value("name") == "~a$b (2).csv");
    settle(model);
    expect("and shown", shown_names(model).contains("~a$b.csv") && shown_names(model).contains("~a$b (2).csv"));

    // A number that was asked for is part of the name: the one that comes behind it tells the two apart.
    const QString numbered = source_file("keys (2).csv", kList);
    expect("a name with a number", import_file(model, numbered, "group").value("name") == "keys (2).csv"
                                       && import_file(model, numbered, "group").value("name") == "keys (2) (2).csv");

    // A name that was given to an export which is not written yet.
    const QString promised = model.newTalkgroupListPath();
    expect("it is in the shared folder", promised.startsWith(import_path("talkgroups-")));
    const QVariantMap other_one = import_file(model, source_file(QFileInfo(promised).fileName(), kList), "group");
    expect("nobody else gets it", other_one.value("ok").toBool() && other_one.value("path").toString() != promised);
}

/* The library cannot be asked which names are taken. */
void
check_unknown_names() {
    clean(); // or the first listing would have a record open that is removed
    Host host;
    ImportedFilesModel model(&host);
    for (const char* const name : {"saved_systems", "scan_lists", "decryption_profiles"}) {
        settle(model);
        clean();
        const QString store = in_config(QStringLiteral("library/%1.json").arg(QLatin1String(name)));
        expect("the store is a folder", QFile::remove(store) && QDir().mkpath(store));
        expect("nothing is imported, and it says why",
               is_refused(import_file(model, source_file("a.csv", kList), "group"), "busy",
                          "The saved systems, scan lists and decryption profiles could not be read, so nothing was "
                          "imported. Try again.")
                   && names_there().isEmpty());
        expect("the store is back", QDir().rmdir(store) && put_file(store, "[{\"uid\""));
        expect("one that is damaged does not stand in the way",
               import_file(model, source_file("a.csv", kList), "group").value("ok").toBool());
    }
}

/* A record whose file went takes no name, and a new import goes over it. */
void
check_left_record() {
    clean();
    expect("a record without a file", put_file(import_path("a.csv.rr"), kSiteRecord));
    Host host;
    ImportedFilesModel model(&host);
    const QVariantMap result = import_file(model, source_file("a.csv", kList), "group");
    expect("the file gets its name", result.value("ok").toBool()
                                         && result.value("path").toString() == import_path("a.csv")
                                         && file_at(import_path("a.csv.rr")).contains("\nsid = 0\n"));
}

/* Rows that cannot be read are not none. */
void
check_uncounted() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    const QString path = import_path("a.csv");
    const QFileDevice::Permissions open = QFile::permissions(path);
    if (!QFile::setPermissions(path, QFileDevice::Permissions()) || QFileInfo(path).isReadable()) {
        (void)QFile::setPermissions(path, open);
        return; // a user who may read all, or a system that has no such right
    }
    // Old enough that nothing but the missing count has the list read again.
    const std::filesystem::path folder(in_config("imports").toStdU16String());
    std::filesystem::last_write_time(folder, std::filesystem::last_write_time(folder) - std::chrono::hours(1));
    Host host;
    ImportedFilesModel model(&host);
    QObject viewer;
    model.watch(&viewer, true);
    settle(model);
    settle(model); // the watching had asked for one more
    const QVariantMap before = row_of(model, "a.csv");
    expect("nobody knows how many", before.value("accepted") == -1 && model.countedRows(path) == -1);
    expect("it can be read again", QFile::setPermissions(path, open));
    expect("then they are counted, with nothing else changed",
           wait_for(model, [&model]() { return row_of(model, "a.csv").value("accepted") == 2; })
               && row_of(model, "a.csv").value("mark") == before.value("mark"));
}

} // namespace

void
check_list() {
    check_outcomes();
    check_spellings();
    check_merging();
    check_errors();
    check_watching();
    check_uncounted();
}

namespace {

/* ---- Replacing ---- */

void
check_replacing() {
    clean();
    put_import("list.csv", kList, "kind = group\nsid = 7\nsite_ids = 3\nname = Mine.csv\n");
    int asked = 0;
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QVariantMap seen = row_of(model, "list.csv");
    const QString other_file = source_file("new.csv", kOtherList);
    model.setAfterUserReplace([&asked](const QString& path) { return path == import_path("list.csv") && ++asked > 1; });
    const QVariantMap result = import_file(model, other_file, "group", seen);
    const QByteArray record = file_at(import_path("list.csv.rr"));
    expect("the file is replaced under its name",
           result.value("ok").toBool() && result.value("path").toString() == import_path("list.csv")
               && result.value("name") == "Mine.csv" && file_at(import_path("list.csv")) == kOtherList);
    expect("it is the user's own then",
           record.contains("sid = 0\n") && !record.contains("site_ids = 3") && record.contains("\nname = Mine.csv\n")
               && record.contains("\nrows = 1 0\n") && !model.fromRadioReference(0) && model.count() == 1);
    expect("what names it was asked to let go of the site, and could not",
           asked == 1 && result.value("sitesKept").toBool());

    expect("the row of before is another file",
           is_refused(import_file(model, other_file, "group", seen), "changed", kChanged));
    QVariantMap no_mark = row_of(model, "list.csv");
    no_mark.remove("mark");
    expect("so is one that nobody saw",
           is_refused(import_file(model, other_file, "group", no_mark), "changed", kChanged));
    expect("another kind does not go over it",
           is_refused(import_file(model, source_file("map.csv", kMap), "chan", row_of(model, "list.csv")), "path",
                      "Cannot replace this imported file."));
    const QByteArray before = file_at(import_path("list.csv"));
    expect("a file that cannot be read does not go over it",
           !import_file(model, in_config("library"), "group", row_of(model, "list.csv")).value("ok").toBool()
               && file_at(import_path("list.csv")) == before);
    expect("a file of the user's own asks nobody",
           import_file(model, other_file, "group", row_of(model, "list.csv")).value("ok").toBool() && asked == 1);
}

/* The other program is faster, or uses the file. */
void
check_replacing_beside_another() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    const QString file = source_file("new.csv", kOtherList);
    const auto changed_first = [&](const std::vector<std::string>& words) {
        settle(model);
        const QVariantMap seen = row_of(model, "a.csv");
        expect("the other program is first", other(words));
        const QVariantMap result = import_file(model, file, "group", seen);
        return is_refused(result, "changed", kChanged);
    };
    expect("a file that was replaced stays",
           changed_first({"put", "a.csv", kMap, kOwnRecord}) && file_at(import_path("a.csv")) == kMap);
    settle(model);
    const QVariantMap seen = row_of(model, "a.csv");
    const QByteArray chan = "kind = chan\nsid = 0\n";
    expect("the record alone is another one", put_file(import_path("a.csv.rr"), chan));
    expect("then it stays, with its file", is_refused(import_file(model, file, "group", seen), "changed", kChanged)
                                               && file_at(import_path("a.csv")) == kMap
                                               && file_at(import_path("a.csv.rr")) == chan
                                               && row_of(model, "a.csv").value("type") == "chan");
    expect("the list is right at once", row_of(model, "a.csv").value("mark").toString().size() > 0);
    expect("it is a talkgroup list again", other({"put", "a.csv", kList, kOwnRecord}));
    expect("a file that was taken away does not come back",
           changed_first({"take", "a.csv"}) && names_there().isEmpty() && model.count() == 0);

    expect("the other program imports", other({"put", "a.csv", kList, kOwnRecord}) && other({"use", "a.csv"}));
    settle(model);
    expect("a file that it uses stays",
           is_refused(import_file(model, file, "group", row_of(model, "a.csv")), "busy", kInUse)
               && file_at(import_path("a.csv")) == kList);
    expect("one from RadioReference", other({"put", "s.csv", kList, kSiteRecord}) && other({"use", "s.csv"}));
    settle(model);
    int asked = 0;
    model.setAfterUserReplace([&asked](const QString&) { return ++asked > 0; });
    const QMap<QString, QByteArray> before = all_imports();
    expect("a file that was not updated costs nobody a site",
           is_refused(import_file(model, file, "group", row_of(model, "s.csv")), "busy", kInUse) && asked == 0
               && all_imports() == before);
    expect("the first one is used again", other({"use", "a.csv"}));
    expect("another one can be imported meanwhile", import_file(model, file, "group").value("ok").toBool());
    expect("its session is over", other({"use"}));
    expect("then it goes", import_file(model, file, "group", row_of(model, "a.csv")).value("ok").toBool());

    // This program's own session takes a new list in its place, as today.
    dsd_managed_session_begin();
    expect("the window's session uses it",
           dsd_managed_use(named_path("a.csv").toUtf8().constData()) == 1 && dsd_managed_session_narrow() == 0);
    expect("its own session does not stand in the way",
           import_file(model, file, "group", row_of(model, "a.csv")).value("ok").toBool());
    dsd_managed_session_end();
}

/* What the next step brings is refused, never done on the index. */
void
check_refused() {
    clean();
    expect("a bundle", QDir().mkpath(import_path("bundles/b1")));
    put_import("bundles/b1/map.csv", kMap, "kind = chan\nsid = 0\nbundle = b1\n");
    put_import("site.csv", kList, kSiteRecord);
    const QMap<QString, QByteArray> before = all_imports();
    const QStringList data = data_files();
    Host host;
    auto service = std::make_unique<dsd_qt::ImportService>(host.importTransport());
    ImportedFilesModel model(&host, service.get());
    settle(model);
    const QString keys = source_file("keys.csv", "id,value\n01,0A0A0B0B0C\n");
    expect(
        "a map that names a file",
        is_refused(import_file(model, source_file("with.csv", "channel,frequency,keys_hex_csv\n1,450000000,keys.csv\n"),
                               "chan"),
                   "shared",
                   "with.csv needs other files with it. Importing such files does not work with shared files yet."));
    expect("one whose file is not there",
           import_file(model, source_file("with.csv", "channel,frequency,keys_hex_csv\n1,450000000,none.csv\n"), "chan")
                   .value("error")
               == "shared");
    expect("an import with a bundle",
           is_refused(import_file(model, source_file("map.csv", kMap), "chan", row_of(model, "bundles/b1/map.csv")),
                      "shared",
                      "map.csv has other files with it. Updating such files does not work with shared files yet."));
    const QString no_radioreference = "Importing from RadioReference does not work with shared files yet.";
    const QVariantMap generated{
        {"sourcePath", keys}, {"fileName", "keys.csv"}, {"type", "keysHex"}, {"origin", QVariantMap()}};
    expect("files from RadioReference",
           is_refused(model.importGeneratedFiles({generated}), "shared", no_radioreference)
               && is_refused(model.importGeneratedFile(keys, "keys.csv", "keysHex", QVariantMap()), "shared",
                             no_radioreference));
    const int site = model.rowForPath(import_path("site.csv"));
    expect("their refresh", is_refused(model.refreshGeneratedFile(site, keys), "shared", no_radioreference)
                                && is_refused(model.refreshGeneratedFile(model.refreshSnapshot(site), keys), "shared",
                                              no_radioreference));
    expect("nothing of today's removal", !model.canRemove(site) && !model.remove(site)
                                             && !model.takeBackAdopted({import_path("site.csv")})
                                             && !model.registerTalkgroupList(import_path("site.csv")));
    settle(model);
    expect("the copies are through", wait_for_service(*service));
    service.reset();
    expect("nothing was written", all_imports() == before && data_files() == data);
}

/* A cancel holds until the change begins, and each import is answered once. */
void
check_cancelling() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    QList<QVariantMap> answers;
    Gate gate;
    Host host;
    dsd_qt::ImportService service(host.importTransport());
    ImportedFilesModel model(&host, &service);
    settle(model);
    QObject::connect(&model, &ImportedFilesModel::importFinished, &model,
                     [&answers](int, const QVariantMap& result) { answers.append(result); });
    const auto begin = [&model]() {
        return model.beginImport(source_file("b.csv", kList), "b.csv", "group", QVariantMap(), QString());
    };
    const auto was_cancelled = [&]() {
        return answers.size() == 1 && answers[0].value("error") == "cancelled" && !model.importing();
    };
    model.cancelImport(begin());
    expect("a copy that is given up", wait_for_service(service));
    settle(model);
    expect("is answered once", was_cancelled());

    answers.clear();
    model.besideForTest([&gate]() { gate.pass(); });
    const int id = begin();
    expect("the copy is made", gate.await() && wait_for_service(service));
    expect("the import waits for the worker", model.importing() && answers.isEmpty());
    model.cancelImport(id);
    model.cancelImport(id);
    expect("it is answered while that is still held", wait_for(model, [&answers]() { return !answers.isEmpty(); }));
    expect("as cancelled", was_cancelled());
    gate.open();
    settle(model);
    expect("once, and nothing came", was_cancelled() && !QFile::exists(import_path("b.csv")));
}

/* A cancel that comes when files move already: the import is answered as what it is. */
void
check_late_cancel() {
    clean();
    QList<QVariantMap> answers;
    Gate gate;
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    int id = 0;
    QObject::connect(&model, &ImportedFilesModel::importFinished, &model,
                     [&answers](int, const QVariantMap& result) { answers.append(result); });
    // Whoever hears of the list first can still give the import up: it is through.
    QObject::connect(&model, &ImportedFilesModel::entriesChanged, &model, [&]() { model.cancelImport(id); });
    before_steps([&gate](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_MOVE) {
            gate.pass();
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    id = model.beginImport(source_file("b.csv", kList), "b.csv", "group", QVariantMap(), QString());
    // The copy ends on this thread's event loop.
    expect("the files are about to move", wait_for(model, [&gate]() { return gate.is_here(); }));
    model.cancelImport(id);
    QCoreApplication::processEvents();
    expect("there is no answer yet", answers.isEmpty() && model.importing());
    gate.open();
    expect("it is answered", wait_for(model, [&answers]() { return !answers.isEmpty(); }));
    settle(model);
    before_steps(nullptr);
    expect("once, as imported", answers.size() == 1 && answers[0].value("ok").toBool() && !model.importing()
                                    && QFile::exists(import_path("b.csv")));
}

/* What could not be put back is said, whatever ended the change. */
void
check_not_put_back() {
    clean();
    put_import("a.csv", kList, kOwnRecord);
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    int moves = 0;
    before_steps([&moves](dsd_app_import_step step) {
        if (step != DSD_APP_IMPORT_STEP_MOVE || ++moves != 2) {
            return DSD_APP_IMPORT_STEP_GO;
        }
        // Somebody who asks nobody saves the file once its new record is there.
        (void)QFile::remove(import_path("a.csv"));
        (void)put_file(import_path("a.csv"), "by hand");
        return DSD_APP_IMPORT_STEP_FAIL;
    });
    const QVariantMap result = import_file(model, source_file("n.csv", kOtherList), "group", row_of(model, "a.csv"));
    before_steps(nullptr);
    expect("it is said that it cannot be told, and where the old file is",
           result.value("error") == "untold"
               && result.value("detail").toString().startsWith(
                   "a.csv may or may not have been replaced: look at it before "
                   "you use it. What was there before is in "));
    expect("the file of somebody else stays", file_at(import_path("a.csv")) == "by hand");

    // The record alone could not be put back: the file is the old one, so nobody has to let go of its site.
    put_import("site.csv", kList, kSiteRecord);
    settle(model);
    int asked = 0;
    model.setAfterUserReplace([&asked](const QString&) { return ++asked > 0; });
    moves = 0;
    const auto record_stays = [&moves](dsd_app_import_step step) {
        const bool moving = step == DSD_APP_IMPORT_STEP_MOVE && ++moves > 1;
        return moving || step == DSD_APP_IMPORT_STEP_BACK ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    };
    before_steps(record_stays);
    const QVariantMap record = import_file(model, source_file("n.csv", kOtherList), "group", row_of(model, "site.csv"));
    before_steps(nullptr);
    expect("it is said that the file was not replaced",
           record.value("error") == "untold" && !record.contains("mayBeNew")
               && record.value("detail").toString().startsWith("site.csv was not replaced, but "));
    expect("no site ends for that", asked == 0 && file_at(import_path("site.csv")) == kList);

    // A new import whose record could not be taken back: there is no file, and nothing that was there before.
    moves = 0;
    before_steps(record_stays);
    const QVariantMap fresh = import_file(model, source_file("b.csv", kList), "group");
    before_steps(nullptr);
    expect("a record alone is no import",
           is_refused(fresh, "local", "") && names_there().contains("b.csv.rr") && !names_there().contains("b.csv"));
    expect("the next one goes over it",
           import_file(model, source_file("b.csv", kList), "group").value("path").toString() == import_path("b.csv"));
}

/* The mark in the answer is of what was put in, whoever has been there since. */
void
check_installed() {
    clean();
    Host host;
    ImportedFilesModel model(&host);
    const auto still = [&model](const QVariantMap& result) {
        return model.isStill(result.value("path").toString(), result.value("mark").toString());
    };
    const QVariantMap first = import_file(model, source_file("a.csv", kList), "group");
    expect("it is the one that is listed", first.value("mark").toString() == row_of(model, "a.csv").value("mark")
                                               && still(first) && model.arePicked({{"group", first}}));
    // The folder of the change goes last, with the new file there and nobody holding the lock.
    before_steps([](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_REMOVE) {
            expect("the other program replaces it at once", other({"put", "b.csv", kOtherList, kOwnRecord}));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap second = import_file(model, source_file("b.csv", kList), "group");
    before_steps(nullptr);
    expect("the import worked", second.value("ok").toBool() && row_of(model, "b.csv").value("accepted") == 1);
    expect("what is there is not taken for it", second.value("mark").toString() != row_of(model, "b.csv").value("mark")
                                                    && !still(second)
                                                    && !model.arePicked({{"group", first}, {"src", second}}));
    expect("nor anything for a file without a mark", !model.isStill(import_path("a.csv"), QString()));
}

/* A change that worked did change something, whatever becomes of the list after it. */
void
check_outdated_list() {
    clean();
    Host host;
    ImportedFilesModel model(&host);
    settle(model);
    before_steps([](dsd_app_import_step step) {
        if (step == DSD_APP_IMPORT_STEP_REMOVE) {
            expect("the other program takes the lock", other({"hold"}));
        }
        return DSD_APP_IMPORT_STEP_GO;
    });
    const QVariantMap result = import_file(model, source_file("a.csv", kList), "group");
    before_steps(nullptr);
    expect("the import worked", result.value("ok").toBool() && QFile::exists(import_path("a.csv")));
    expect("the list is said to be old, not the folder unchanged",
           model.readError() == "The list of imported files could not be read again and may be out of date.");
    settle(model);
    expect("as long as it is", model.readError().contains("out of date") && model.count() == 0);
    expect("it lets go", other({"let"}));
    expect("then it is read",
           wait_for(model, [&model]() { return model.count() == 1 && model.readError().isEmpty(); }));
}

/* The window's own session begins to run a target list between the press and the change. */
void
check_target_list_in_use() {
    clean();
    put_import("t.csv", kTargets, "kind = targets\nsid = 0\n");
    Gate gate;
    Host host;
    dsd_qt::ImportService service(host.importTransport());
    ImportedFilesModel model(&host, &service);
    settle(model);
    QVariantMap result;
    QObject::connect(&model, &ImportedFilesModel::importFinished, &model,
                     [&result](int, const QVariantMap& answer) { result = answer; });
    model.besideForTest([&gate]() { gate.pass(); });
    const QVariantMap row = row_of(model, "t.csv");
    (void)model.beginImport(source_file("n.csv", kTargets), "n.csv", "trunkTargets", QVariantMap(),
                            row.value("path").toString(), row.value("mark").toString());
    expect("the copy is made", gate.await() && wait_for_service(service));
    dsd_managed_session_begin();
    expect("the session uses it",
           dsd_managed_use(named_path("t.csv").toUtf8().constData()) == 1 && dsd_managed_session_narrow() == 0);
    const QMap<QString, QByteArray> before = all_imports();
    gate.open();
    expect("it is answered", wait_for(model, [&result]() { return !result.isEmpty(); }));
    expect("the list stays",
           is_refused(result, "busy", "Stop the decoder before replacing target files.") && all_imports() == before);
    dsd_managed_session_end();
}

/* The window is closed while files move: the import is there whole, and nothing else changed. */
void
check_closing() {
    for (int round = 0; round < 5; round++) {
        clean();
        put_import("a.csv", kList, kOwnRecord);
        const QMap<QString, QByteArray> before = all_imports();
        Gate gate;
        Host host;
        auto model = std::make_unique<ImportedFilesModel>(&host);
        before_steps([&gate](dsd_app_import_step step) {
            if (step == DSD_APP_IMPORT_STEP_MOVE) {
                gate.pass_at_last();
            }
            return DSD_APP_IMPORT_STEP_GO;
        });
        (void)model->beginImport(source_file("b.csv", kOtherList), "b.csv", "group", QVariantMap(), QString());
        expect("files are about to move", wait_for(*model, [&gate]() { return gate.is_here(); }));
        gate.open();
        model.reset();
        expect("the worker is through", gate.await_end()); // the model waits for two seconds only
        before_steps(nullptr);
        QMap<QString, QByteArray> after = all_imports();
        expect("the import is there with its record",
               after.take(import_path("b.csv")) == kOtherList
                   && after.take(import_path("b.csv.rr")).contains("\nrows = 1 0\n"));
        expect("the other one is as it was, and nothing is left of the change", after == before);
    }
}

/* A talkgroup list that the decoder exported gets a record beside it. */
void
check_describing() {
    clean();
    Host host;
    ImportedFilesModel model(&host);
    const auto describe = [&model](const QString& path) {
        int answer = -1;
        const QMetaObject::Connection told = QObject::connect(
            &model, &ImportedFilesModel::talkgroupListDescribed, &model,
            [&](const QString& described, bool ok) { answer = described == path ? static_cast<int>(ok) : answer; });
        model.describeTalkgroupList(path);
        expect("a list is answered", wait_for(model, [&answer]() { return answer >= 0; }));
        QObject::disconnect(told);
        return answer == 1;
    };
    const QString path = model.newTalkgroupListPath();
    expect("one that is not there has none", !describe(path) && names_there().isEmpty());
    expect("the decoder writes it", put_file(path, kList));
    dsd_managed_session_begin();
    expect("its session uses it", dsd_managed_use(named_path(QFileInfo(path).fileName()).toUtf8().constData()) == 1
                                      && dsd_managed_session_narrow() == 0);
    expect("it is described", describe(path) && model.rowForPath(path) == 0 && file_at(path) == kList);
    dsd_managed_session_end();
    const QByteArray record = file_at(path + ".rr");
    expect("as the user's own talkgroup list",
           record.contains("kind = group\n") && record.contains("\nsid = 0\n") && record.contains("\nrows = 2 0\n"));
    expect("a record is not written again", !describe(path) && file_at(path + ".rr") == record);
    const QString elsewhere = source_file("list.csv", kList);
    expect("a file elsewhere has none", !describe(elsewhere) && !QFile::exists(elsewhere + ".rr"));
    expect("nothing is left of it", QDir(import_path(".staging")).isEmpty());

    // The list goes while its record waits for the lock, which it does for a second: on a slow machine that is over
    // before the list is gone, and says nothing.
    const QString going = model.newTalkgroupListPath();
    int answer = -1;
    const QMetaObject::Connection told = QObject::connect(
        &model, &ImportedFilesModel::talkgroupListDescribed, &model,
        [&](const QString& described, bool ok) { answer = described == going ? static_cast<int>(ok) : answer; });
    const auto is_staged = []() { return !QDir(import_path(".staging")).isEmpty(); };
    bool in_time = false;
    for (int tries = 0; tries < 20 && !in_time; tries++) {
        answer = -1;
        expect("another list", put_file(going, kList) && other({"hold"}));
        model.describeTalkgroupList(going);
        (void)wait_for(model, [&]() { return is_staged() || answer >= 0; });
        expect("the list goes, and the lock is free", QFile::remove(going) && other({"let"}));
        in_time = answer < 0;
        expect("that is answered", wait_for(model, [&answer]() { return answer >= 0; }));
        expect("a list that is gone is not described", answer == 0 && !QFile::exists(going + ".rr"));
    }
    QObject::disconnect(told);
    expect("the record was waiting when it went", in_time);
}

} // namespace

void
check_changes() {
    check_kinds();
    check_names();
    check_unknown_names();
    check_left_record();
    check_replacing();
    check_replacing_beside_another();
    check_refused();
    check_cancelling();
    check_late_cancel();
    check_not_put_back();
    check_installed();
    check_outdated_list();
    check_target_list_in_use();
    check_closing();
    check_describing();
}

} // namespace shared_imports_checks
