// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the Qt frontend's persistence layer — json_store's load/save
 * behavior on missing and corrupt input, SavedSystemsModel's field-map round
 * trip and reload path, and AppPrefs defaults and persistence. Registered only
 * when the Qt frontend is enabled (DSD_ENABLE_QT_UI), since these link Qt. */

#include <QAbstractListModel>
#include <QAnyStringView>
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDate>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaProperty>
#include <QMetaType>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUuid>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <qflags.h>
#include <stdio.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "../test_support/qt_test_paths.h"
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/runtime/log.h>
#include "app_prefs.h"
#include "backup_apply.h"
#include "dsd-neo/core/safe_api.h"
#include "heard_talkgroup_owners.h"
#include "heard_talkgroup_store.h"
#include "json_store.h"
#include "json_store_test_hooks.h"
#include "listen_pins.h"
#include "local_day_watch.h"
#include "qt_fs_fixtures.h"
#include "qt_library_start.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "shared_lists.h"
#include "site_groups.h"

using dsd_qt::AppPrefs;
using dsd_qt::HeardTalkgroupStore;
using dsd_qt::json_store_load_array;
using dsd_qt::json_store_notices;
using dsd_qt::json_store_path;
using dsd_qt::json_store_read;
using dsd_qt::json_store_save_array;
using dsd_qt::JsonStoreLoad;
using dsd_qt::JsonStoreNotice;
using dsd_qt::ListenPins;
using dsd_qt::LocalDayWatch;
using dsd_qt::ScanListsModel;

namespace {

/* The saved systems as a start of the window reads them. On the library (--library) a program reads it once, so a model
 * made later in this one has it read again first, as every other model here then does. */
class SavedSystemsModel : public dsd_qt::SavedSystemsModel {
  public:
    SavedSystemsModel() : dsd_qt::SavedSystemsModel(readAgain()) {}

  private:
    static QObject*
    readAgain() {
        if (dsd_qt::SharedLists* const lists = dsd_qt::SharedLists::instance()) {
            lists->readAgain();
        }
        return nullptr;
    }
};

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* Issue #832: a startup cleanup may delete only when the store behind it loaded, so a missing file, a good one and an
 * unreadable or mangled one report differently. The status form marks an unreadable store as the one-argument form
 * does. */
void
write_store_fixture(const char* name, const char* text) {
    QFile file(json_store_path(QString::fromLatin1(name)));
    expect("status fixture opens", file.open(QIODevice::WriteOnly));
    file.write(text);
    file.close();
}

void
test_json_store_status(void) {
    JsonStoreLoad status = JsonStoreLoad::Unreadable;
    expect("absent file is an empty array",
           json_store_load_array(QStringLiteral("status_absent.json"), &status).isEmpty());
    expect("absent file reports Missing", status == JsonStoreLoad::Missing);

    write_store_fixture("status_ok.json", "[1]");
    status = JsonStoreLoad::Unreadable;
    expect("good file loads its row", json_store_load_array(QStringLiteral("status_ok.json"), &status).size() == 1);
    expect("good file reports Ok", status == JsonStoreLoad::Ok);

    write_store_fixture("status_empty.json", "[]");
    status = JsonStoreLoad::Unreadable;
    expect("empty array loads empty", json_store_load_array(QStringLiteral("status_empty.json"), &status).isEmpty());
    expect("empty array reports Ok", status == JsonStoreLoad::Ok);

    write_store_fixture("status_object.json", "{}");
    status = JsonStoreLoad::Ok;
    expect("an object loads empty", json_store_load_array(QStringLiteral("status_object.json"), &status).isEmpty());
    expect("an object reports Unreadable", status == JsonStoreLoad::Unreadable);

    write_store_fixture("status_cut.json", "[1,");
    status = JsonStoreLoad::Ok;
    expect("a cut file loads empty", json_store_load_array(QStringLiteral("status_cut.json"), &status).isEmpty());
    expect("a cut file reports Unreadable", status == JsonStoreLoad::Unreadable);

    /* A folder where the file should be cannot be read. */
    QDir().mkpath(json_store_path(QStringLiteral("status_dir.json")));
    status = JsonStoreLoad::Ok;
    expect("a folder loads empty", json_store_load_array(QStringLiteral("status_dir.json"), &status).isEmpty());
    expect("a folder reports Unreadable", status == JsonStoreLoad::Unreadable);

    write_store_fixture("status_locked.json", "[1]");
    const QString locked = json_store_path(QStringLiteral("status_locked.json"));
    DsdTestDeniedAccess lock(locked, DsdTestDeniedAccess::Access::Read);
    expect("a file is made unreadable", lock.applied());
    if (!QFile(locked).open(QIODevice::ReadOnly)) { /* a superuser reads it anyway */
        status = JsonStoreLoad::Ok;
        expect("an unreadable file loads empty",
               json_store_load_array(QStringLiteral("status_locked.json"), &status).isEmpty());
        expect("an unreadable file reports Unreadable", status == JsonStoreLoad::Unreadable);
    }
    lock.restore();

    /* The one-argument form keeps its old behaviour. */
    expect("one-argument load still returns the row",
           json_store_load_array(QStringLiteral("status_ok.json")).size() == 1);
}

/* Store fixtures written and read byte for byte, bypassing json_store. */
bool
write_raw(const QString& name, const QByteArray& bytes) {
    QDir().mkpath(QFileInfo(json_store_path(name)).absolutePath());
    QFile file(json_store_path(name));
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

QByteArray
raw(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<unopenable>");
}

/* Where the store @p name is kept as its @p n-th unreadable copy. */
QString
kept(const QString& name, int n) {
    return json_store_path(name) + QStringLiteral(".unreadable-%1").arg(n);
}

void
remove_kept(const QString& name, int n) {
    expect("kept copy removed", QFile::remove(kept(name, n)));
}

/* The notice posted for @p name, or one with no file name. */
JsonStoreNotice
notice_for(const QString& name) {
    for (const JsonStoreNotice& notice : json_store_notices()) {
        if (notice.fileName == name) {
            return notice;
        }
    }
    return {};
}

/* Temporary files a save left beside @p name. */
QStringList
temps_of(const QString& name) {
    const QFileInfo info(json_store_path(name));
    return QDir(info.absolutePath()).entryList({info.fileName() + QStringLiteral(".tmp.*")}, QDir::AllEntries);
}

void
test_json_store(void) {
    expect("missing file loads as empty array", json_store_load_array(QStringLiteral("absent.json")).isEmpty());

    expect("a folder in the way", QDir().mkpath(json_store_path(QStringLiteral("blocked.json"))));
    expect("save reports an unwritable destination", !json_store_save_array(QStringLiteral("blocked.json"), {}));
    QJsonArray array;
    QJsonObject obj;
    obj.insert(QStringLiteral("name"), QStringLiteral("Hamilton Co P25"));
    obj.insert(QStringLiteral("port"), 1234);
    array.append(obj);
    json_store_save_array(QStringLiteral("roundtrip.json"), array);
    const QJsonArray loaded = json_store_load_array(QStringLiteral("roundtrip.json"));
    expect("round trip keeps the row", loaded.size() == 1);
    expect("round trip keeps fields",
           loaded.at(0).toObject().value(QStringLiteral("name")).toString() == QStringLiteral("Hamilton Co P25")
               && loaded.at(0).toObject().value(QStringLiteral("port")).toInt() == 1234);

    /* Persisted state is external input: a partially written or hand-mangled file must read as empty, never crash
     * or hand garbage rows to a model, and the next save must keep it (issue #828), never overwrite it. */
    const QJsonArray fresh{QJsonObject{{QStringLiteral("name"), QStringLiteral("new")}}};
    for (const auto& [name, junk] : {std::pair<QString, QByteArray>{"corrupt.json", "this is not json {]"},
                                     std::pair<QString, QByteArray>{"object.json", "{\"not\":\"an array\"}"}}) {
        expect("junk fixture written", write_raw(name, junk));
        expect("an unreadable store loads as an empty array", json_store_load_array(name).isEmpty());
        expect("the load moves nothing", raw(json_store_path(name)) == junk && !QFile::exists(kept(name, 1)));
        expect("the next save succeeds", json_store_save_array(name, fresh));
        expect("the unreadable file is kept byte for byte", raw(kept(name, 1)) == junk);
        expect("the new list takes its place", json_store_load_array(name) == fresh);
        expect("a later save keeps nothing more", json_store_save_array(name, fresh) && !QFile::exists(kept(name, 2)));
        remove_kept(name, 1);
    }

    /* Overwrite, not append: a shrunk list must not leave the old tail behind. */
    json_store_save_array(QStringLiteral("roundtrip.json"), QJsonArray());
    expect("save replaces the previous content", json_store_load_array(QStringLiteral("roundtrip.json")).isEmpty());
}

/* What json_store_read() reports for each kind of file, without marking any of them. */
void
test_json_store_read(void) {
    using dsd_qt::JsonStoreLoad;
    const QJsonArray rows{QJsonObject{{QStringLiteral("name"), QStringLiteral("row")}}};
    expect("read: missing", json_store_read(QStringLiteral("read-absent.json")).status == JsonStoreLoad::Missing);
    expect("read: fixture saved", json_store_save_array(QStringLiteral("read-ok.json"), rows));
    const dsd_qt::JsonStoreRead ok = json_store_read(QStringLiteral("read-ok.json"));
    expect("read: ok", ok.status == JsonStoreLoad::Ok && ok.array == rows && ok.reason.isEmpty());
    for (const auto& [name, junk] : {std::pair<QString, QByteArray>{"read-corrupt.json", "[{\"name\":\"a\"}"},
                                     std::pair<QString, QByteArray>{"read-object.json", "{\"rows\":[1]}"},
                                     std::pair<QString, QByteArray>{"read-empty.json", ""}}) {
        expect("read: fixture written", write_raw(name, junk));
        const dsd_qt::JsonStoreRead read = json_store_read(name);
        expect("read: unreadable, with a reason, and no rows",
               read.status == JsonStoreLoad::Unreadable && !read.reason.isEmpty() && read.array.isEmpty());
    }
    expect("read: folder fixture", QDir().mkpath(json_store_path(QStringLiteral("read-folder.json"))));
    expect("read: a folder is unreadable",
           json_store_read(QStringLiteral("read-folder.json")).status == JsonStoreLoad::Unreadable);

    /* A reader that never saves (a backup) must not license moving the file: nothing is marked. */
    expect("read: no notice", notice_for(QStringLiteral("read-corrupt.json")).fileName.isEmpty());
    expect("read: an unmarked file is replaced as before",
           json_store_save_array(QStringLiteral("read-corrupt.json"), rows)
               && !QFile::exists(kept(QStringLiteral("read-corrupt.json"), 1)));
    expect("read: the folder is cleaned up", QDir().rmdir(json_store_path(QStringLiteral("read-folder.json"))));

    /* A read error part way through is not taken as the end of the file. */
    dsd_qt::json_store_test_fail_read(QStringLiteral("read-ok.json"));
    expect("read: a read error is unreadable",
           json_store_read(QStringLiteral("read-ok.json")).status == JsonStoreLoad::Unreadable);
    dsd_qt::json_store_test_fail_read(QString());
}

/* The keep-aside rule beyond a plain corrupt file: the numbering, the mark's lifetime, notices, a path that changed
 * between the load and the save, and a replacement that fails after the move. */
void
test_json_store_keep_aside(void) {
    const QJsonArray rows{QJsonObject{{QStringLiteral("name"), QStringLiteral("new")}}};
    int sinkCalls = 0;
    dsd_qt::json_store_set_notice_sink([&sinkCalls] { ++sinkCalls; });

    /* The first free number: a "-1" already there (a kept copy of an earlier run) is never replaced. */
    const QString taken = QStringLiteral("taken.json");
    expect("taken: fixtures", write_raw(taken, "[") && write_raw(taken + ".unreadable-1", "older"));
    expect("taken: loads empty", json_store_load_array(taken).isEmpty());
    expect("taken: a load posts a notice with no kept name yet",
           sinkCalls == 1 && notice_for(taken).keptName.isEmpty() && !notice_for(taken).reason.isEmpty());
    expect("taken: saved", json_store_save_array(taken, rows));
    expect("taken: kept as the next free name", raw(kept(taken, 2)) == "[" && raw(kept(taken, 1)) == "older");
    expect("taken: the notice names it", sinkCalls == 2 && notice_for(taken).keptName == "taken.json.unreadable-2");
    expect("taken: no temporary file is left", temps_of(taken).isEmpty());
    remove_kept(taken, 1);
    remove_kept(taken, 2);

    /* A read that succeeds later does not clear the mark: what the model was left without is still kept. */
    const QString reread = QStringLiteral("reread.json");
    expect("reread: corrupt fixture", write_raw(reread, "{"));
    expect("reread: loads empty", json_store_load_array(reread).isEmpty());
    expect("reread: repaired behind the store's back", write_raw(reread, "[1]"));
    expect("reread: the repaired file reads", json_store_load_array(reread).size() == 1);
    expect("reread: the save still keeps it", json_store_save_array(reread, rows) && raw(kept(reread, 1)) == "[1]");
    remove_kept(reread, 1);

    /* A folder at the path is never moved or replaced: the save stays owed. Once it is gone, nothing is kept. */
    const QString folder = QStringLiteral("folder.json");
    expect("folder: fixture", QDir().mkpath(json_store_path(folder)));
    expect("folder: loads empty", json_store_load_array(folder).isEmpty());
    expect("folder: the save fails", !json_store_save_array(folder, rows));
    expect("folder: still a folder, nothing kept, no temporary file",
           QFileInfo(json_store_path(folder)).isDir() && !QFile::exists(kept(folder, 1)) && temps_of(folder).isEmpty());
    expect("folder: removed", QDir().rmdir(json_store_path(folder)));
    expect("folder: then the save writes",
           json_store_save_array(folder, rows) && json_store_load_array(folder) == rows);
    expect("folder: and keeps nothing", !QFile::exists(kept(folder, 1)) && notice_for(folder).keptName.isEmpty());

    /* A marked file removed behind the store's back: nothing to keep, the save proceeds. */
    const QString vanished = QStringLiteral("vanished.json");
    expect("vanished: fixture", write_raw(vanished, "nope"));
    expect("vanished: loads empty", json_store_load_array(vanished).isEmpty());
    expect("vanished: removed", QFile::remove(json_store_path(vanished)));
    expect("vanished: the save writes, keeping nothing",
           json_store_save_array(vanished, rows) && !QFile::exists(kept(vanished, 1)));

    /* The replacement fails after the move: the file stays kept, and the retry only writes (no second move). */
    const QString retry = QStringLiteral("retry.json");
    expect("retry: fixture", write_raw(retry, "]"));
    expect("retry: loads empty", json_store_load_array(retry).isEmpty());
    dsd_qt::json_store_test_after_aside([](const QString& path, const QString&) { QDir().mkpath(path); });
    expect("retry: the save fails", !json_store_save_array(retry, rows));
    dsd_qt::json_store_test_after_aside({});
    expect("retry: the file was kept",
           raw(kept(retry, 1)) == "]" && notice_for(retry).keptName == "retry.json.unreadable-1");
    expect("retry: no temporary file is left", temps_of(retry).isEmpty());
    expect("retry: a file is put back at the path", QDir().rmdir(json_store_path(retry)) && write_raw(retry, "junk"));
    expect("retry: the next save writes over it",
           json_store_save_array(retry, rows) && json_store_load_array(retry) == rows);
    expect("retry: without a second move", !QFile::exists(kept(retry, 2)) && raw(kept(retry, 1)) == "]");
    remove_kept(retry, 1);

    /* A read error marks like any unreadable file. */
    const QString readError = QStringLiteral("read-error.json");
    expect("read error: fixture", write_raw(readError, "[2]"));
    dsd_qt::json_store_test_fail_read(readError);
    expect("read error: loads empty", json_store_load_array(readError).isEmpty());
    dsd_qt::json_store_test_fail_read(QString());
    expect("read error: kept at the save", json_store_save_array(readError, rows) && raw(kept(readError, 1)) == "[2]");
    remove_kept(readError, 1);

    /* Settings recovery posts its own notices into the same list, replacing one per file name. */
    const int before = sinkCalls;
    dsd_qt::json_store_post_notice({QStringLiteral("dsd-neo-app.ini"), QStringLiteral("format error"), QString()});
    dsd_qt::json_store_post_notice({QStringLiteral("dsd-neo-app.ini"), QStringLiteral("format error"),
                                    QStringLiteral("dsd-neo-app.ini.unreadable-1")});
    int iniNotices = 0;
    for (const JsonStoreNotice& notice : json_store_notices()) {
        iniNotices += notice.fileName == QStringLiteral("dsd-neo-app.ini") ? 1 : 0;
    }
    expect("posted notices: one per file, the latest",
           iniNotices == 1 && notice_for("dsd-neo-app.ini").keptName == "dsd-neo-app.ini.unreadable-1"
               && sinkCalls == before + 2);
    dsd_qt::json_store_set_notice_sink({});
}

/* A store another thread is reading (the import worker's cleanup does) still takes every save: Windows refuses to
 * replace a file while it is open, so a save waits for the read to end. */
void
test_json_store_saves_beside_a_reader(void) {
    const QString name = QStringLiteral("read-beside.json");
    QJsonArray rows;
    for (int i = 0; i < 2000; ++i) {
        rows.append(QJsonObject{{QStringLiteral("name"), i}});
    }
    expect("beside a reader: fixture", json_store_save_array(name, rows));
    std::atomic<bool> done{false};
    std::atomic<int> reads{0};
    int torn = 0;
    std::thread reader([&name, &rows, &done, &reads, &torn] {
        while (!done.load()) {
            const dsd_qt::JsonStoreRead read = json_store_read(name);
            torn += read.status == JsonStoreLoad::Ok && read.array.size() == rows.size() ? 0 : 1;
            ++reads;
        }
    });
    int failed = 0;
    for (int i = 0; i < 100 || reads.load() < 100; ++i) {
        failed += json_store_save_array(name, rows) ? 0 : 1;
    }
    done = true;
    reader.join();
    expect("beside a reader: every save is written", failed == 0);
    expect("beside a reader: every read is whole", torn == 0);
    expect("beside a reader: removed", QFile::remove(json_store_path(name)));
}

/* A cleanup takes a link itself, however its path is written, and what is in a real folder; it says when it could not. */
void
test_json_store_remove_tree(void) {
    const QTemporaryDir scratch;
    expect("remove tree: a scratch folder", scratch.isValid());
    if (!scratch.isValid()) {
        return; // the paths below would start at "/"
    }
    const auto write_file = [](const QString& path, const QByteArray& bytes) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    const QString outside = scratch.filePath("outside");
    const QString kept = outside + "/kept.csv";
    expect("remove tree: a folder outside", QDir().mkpath(outside) && write_file(kept, "mine"));
    const QString link = scratch.filePath("link");
    for (const QString& spelling : {link, link + "/", link + "/.", link + "//"}) {
        expect("remove tree: a link", dsd_test_qt_symlink(outside, link));
        expect("remove tree: the link goes", dsd_qt::json_store_remove_tree(spelling) && !QFileInfo(link).isSymLink());
        expect("remove tree: what it names stays", QFileInfo::exists(kept));
    }
    const QString folder = scratch.filePath("folder");
    expect("remove tree: a folder", QDir().mkpath(folder + "/below") && write_file(folder + "/below/.hidden", "x")
                                        && write_file(folder + "/locked", "x")
                                        && QFile::setPermissions(folder + "/locked", QFile::ReadOwner)
                                        && dsd_test_qt_symlink(outside, folder + "/below/link"));
    expect("remove tree: the folder goes", dsd_qt::json_store_remove_tree(folder) && !QFileInfo::exists(folder));
    expect("remove tree: its link was not entered", QFileInfo::exists(kept));
    expect("remove tree: nothing there is done", dsd_qt::json_store_remove_tree(folder));
    expect("remove tree: a folder beside a link", QDir().mkpath(folder) && dsd_test_qt_symlink(outside, link)
                                                      && !dsd_qt::json_store_remove_tree(link + "/../folder")
                                                      && QFileInfo::exists(folder));
    expect("remove tree: and that link", dsd_qt::json_store_remove_tree(link));
    expect("remove tree: a relative path is refused", !dsd_qt::json_store_remove_tree("folder"));
    expect("remove tree: a file is refused", !dsd_qt::json_store_remove_tree(kept) && QFileInfo::exists(kept));
#ifndef _WIN32
    const QString closed = scratch.filePath("closed");
    expect("remove tree: a folder that cannot be searched",
           QDir().mkpath(closed + "/in") && QFile::setPermissions(closed, QFile::ReadOwner | QFile::WriteOwner));
    if (!QFileInfo::exists(closed + "/in")) { // root searches it all the same
        expect("remove tree: what cannot be looked at is not gone", !dsd_qt::json_store_remove_tree(closed + "/in"));
    }
    expect("remove tree: searched again",
           QFile::setPermissions(closed, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
#endif
}

/* A link at a store's path is kept aside itself, never its target. */
void
test_json_store_keep_aside_link(void) {
    const QJsonArray rows{QJsonObject{{QStringLiteral("name"), QStringLiteral("new")}}};
    const QString linked = QStringLiteral("link.json");
    expect("link: target fixture", write_raw(QStringLiteral("link-target.json"), "not json"));
    expect("link: fixture", dsd_test_qt_symlink(QStringLiteral("link-target.json"), json_store_path(linked)));
    expect("link: loads empty", json_store_load_array(linked).isEmpty());
    expect("link: saved", json_store_save_array(linked, rows));
    expect("link: the link itself is kept", QFileInfo(kept(linked, 1)).symLinkTarget().endsWith("link-target.json"));
    expect("link: its target is untouched", raw(json_store_path(QStringLiteral("link-target.json"))) == "not json");
    expect("link: the path is a file with the new list",
           !QFileInfo(json_store_path(linked)).isSymLink() && json_store_load_array(linked) == rows);
    remove_kept(linked, 1);
}

#ifndef _WIN32
/* POSIX-only shapes: a FIFO (no hang), a write-only file, a folder that cannot be searched, and a no-replace rename that left the old name (out_source_left). */
void
test_json_store_keep_aside_posix(void) {
    const QJsonArray rows{QJsonObject{{QStringLiteral("name"), QStringLiteral("new")}}};

    const QString fifo = QStringLiteral("fifo.json");
    const QByteArray fifoPath = QFile::encodeName(json_store_path(fifo));
    expect("fifo: fixture", mkfifo(fifoPath.constData(), 0600) == 0);
    expect("fifo: loads empty without waiting for a writer", json_store_load_array(fifo).isEmpty());
    expect("fifo: the save fails", !json_store_save_array(fifo, rows));
    struct stat info = {};
    expect("fifo: never moved or replaced",
           lstat(fifoPath.constData(), &info) == 0 && S_ISFIFO(info.st_mode) && !QFile::exists(kept(fifo, 1)));
    expect("fifo: removed", unlink(fifoPath.constData()) == 0);

    if (geteuid() == 0) {
        DSD_FPRINTF(stderr, "note: running as root, the unreadable-mode cases are skipped\n");
    } else {
        const QString writeOnly = QStringLiteral("write-only.json");
        expect("0200: fixture", write_raw(writeOnly, "[3]")
                                    && chmod(QFile::encodeName(json_store_path(writeOnly)).constData(), 0200) == 0);
        expect("0200: loads empty", json_store_load_array(writeOnly).isEmpty());
        expect("0200: saved", json_store_save_array(writeOnly, rows));
        expect("0200: kept byte for byte",
               chmod(QFile::encodeName(kept(writeOnly, 1)).constData(), 0600) == 0 && raw(kept(writeOnly, 1)) == "[3]");
        remove_kept(writeOnly, 1);

        /* A folder on the way that cannot be searched is no proof the file is gone. */
        const QString locked = QStringLiteral("locked/store.json");
        const QByteArray lockedDir = QFile::encodeName(json_store_path(QStringLiteral("locked")));
        expect("parent: fixture", write_raw(locked, "[4]") && chmod(lockedDir.constData(), 0000) == 0);
        expect("parent: unreadable, not missing", json_store_read(locked).status == dsd_qt::JsonStoreLoad::Unreadable);
        expect("parent: loads empty", json_store_load_array(locked).isEmpty());
        expect("parent: access returns", chmod(lockedDir.constData(), 0700) == 0);
        expect("parent: the original is kept at the save",
               json_store_save_array(locked, rows) && raw(kept(locked, 1)) == "[4]");
        remove_kept(locked, 1);
    }

    /* A FIFO that appears at the path once the file is kept is never replaced, by that save or by its retry. */
    const QString late = QStringLiteral("late-fifo.json");
    const QByteArray latePath = QFile::encodeName(json_store_path(late));
    expect("late fifo: fixture", write_raw(late, "[6"));
    expect("late fifo: loads empty", json_store_load_array(late).isEmpty());
    bool fifoMade = false;
    dsd_qt::json_store_test_after_aside([&fifoMade](const QString& path, const QString&) {
        fifoMade = mkfifo(QFile::encodeName(path).constData(), 0600) == 0;
    });
    expect("late fifo: the save fails", !json_store_save_array(late, rows));
    dsd_qt::json_store_test_after_aside({});
    expect("late fifo: the FIFO was made at the path", fifoMade);
    expect("late fifo: kept", raw(kept(late, 1)) == "[6");
    expect("late fifo: the retry fails too", !json_store_save_array(late, rows));
    expect("late fifo: still a FIFO, no temporary file",
           lstat(latePath.constData(), &info) == 0 && S_ISFIFO(info.st_mode) && temps_of(late).isEmpty());
    expect("late fifo: removed", unlink(latePath.constData()) == 0);
    expect("late fifo: then the retry writes, without a second move",
           json_store_save_array(late, rows) && json_store_load_array(late) == rows && !QFile::exists(kept(late, 2)));
    remove_kept(late, 1);

    /* A no-replace rename that made the new name but left the old one counts as kept: the path is then replaced. */
    const QString left = QStringLiteral("source-left.json");
    expect("source left: fixture", write_raw(left, "[5"));
    expect("source left: loads empty", json_store_load_array(left).isEmpty());
    bool relinked = false;
    dsd_qt::json_store_test_after_aside([&relinked](const QString& path, const QString& keptPath) {
        relinked = ::link(QFile::encodeName(keptPath).constData(), QFile::encodeName(path).constData()) == 0;
    });
    expect("source left: saved", json_store_save_array(left, rows));
    expect("source left: the old name was linked back", relinked);
    dsd_qt::json_store_test_after_aside({});
    expect("source left: the old name was linked back", relinked);
    expect("source left: kept, and the path holds the new list",
           raw(kept(left, 1)) == "[5" && json_store_load_array(left) == rows && !QFile::exists(kept(left, 2)));
    remove_kept(left, 1);
}
#endif

/* Marks are shared by every thread: a store marked on one thread is kept when another saves it (call history saves on
 * its worker), while this thread loads and saves other stores. */
void
test_json_store_marks_across_threads(void) {
    const QJsonArray rows{QJsonObject{{QStringLiteral("name"), QStringLiteral("new")}}};
    QStringList names;
    for (int i = 0; i < 4; ++i) {
        names << QStringLiteral("threaded-%1.json").arg(i);
        expect("threads: fixture", write_raw(names.last(), "x"));
        expect("threads: loads empty", json_store_load_array(names.last()).isEmpty());
    }
    std::atomic<int> saved{0};
    std::vector<std::thread> workers;
    const auto saveOne = [&rows, &saved](const QString& name) {
        if (json_store_save_array(name, rows)) {
            saved.fetch_add(1);
        }
        (void)json_store_notices();
    };
    for (const QString& name : names) {
        workers.emplace_back(saveOne, name);
    }
    QStringList others;
    for (int i = 0; i < 4; ++i) {
        others << QStringLiteral("threaded-other-%1.json").arg(i);
        expect("threads: other fixture", write_raw(others.last(), "y"));
        expect("threads: other loads empty", json_store_load_array(others.last()).isEmpty());
        expect("threads: other saved", json_store_save_array(others.last(), rows));
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
    expect("threads: every save landed", saved.load() == 4);
    for (const QString& other : others) {
        expect("threads: each other file was kept", raw(kept(other, 1)) == "y");
        remove_kept(other, 1);
    }
    for (const QString& name : names) {
        expect("threads: each file was kept",
               raw(kept(name, 1)) == "x" && notice_for(name).keptName == name + ".unreadable-1");
        remove_kept(name, 1);
    }
}

/* The models need no change of their own: the first save after an unreadable load keeps the file. */
void
test_models_keep_unreadable_stores(void) {
    const QString systemsStore = QStringLiteral("saved_systems.json");
    const QString listsStore = QStringLiteral("scan_lists.json");
    expect("models: no stores yet",
           !QFile::exists(json_store_path(systemsStore)) && !QFile::exists(json_store_path(listsStore)));
    expect("models: corrupt saved systems", write_raw(systemsStore, "[{\"name\":\"Lost\""));
    expect("models: corrupt scan lists", write_raw(listsStore, "{\"name\":\"Lost\"}"));
    {
        SavedSystemsModel systems;
        ScanListsModel lists;
        expect("models: both load empty", systems.count() == 0 && lists.count() == 0);
        expect("models: nothing moves before an edit",
               !QFile::exists(kept(systemsStore, 1)) && !QFile::exists(kept(listsStore, 1)));
        expect("models: a system is added", systems.add({{QStringLiteral("name"), QStringLiteral("New")}}));
        expect("models: a list is added", lists.add({{QStringLiteral("name"), QStringLiteral("New")}}));
    }
    expect("models: saved systems kept", raw(kept(systemsStore, 1)) == "[{\"name\":\"Lost\"");
    expect("models: scan lists kept", raw(kept(listsStore, 1)) == "{\"name\":\"Lost\"}");
    expect("models: each holds its new row",
           json_store_load_array(systemsStore).size() == 1 && json_store_load_array(listsStore).size() == 1);
    remove_kept(systemsStore, 1);
    remove_kept(listsStore, 1);
    expect("models: stores removed",
           QFile::remove(json_store_path(systemsStore)) && QFile::remove(json_store_path(listsStore)));
}

void
test_private_key_store() {
#ifndef _WIN32
    const mode_t previous = umask(0);
    const QString name = QStringLiteral("private-keys.json");
    const QByteArray path = QFile::encodeName(json_store_path(name));
    const QJsonArray rows{QJsonObject{{"encKeyValue", "123456789A"}}};
    expect("new private key store saved", json_store_save_array(name, rows));
    struct stat info = {};
    expect("new key store is owner read/write only",
           stat(path.constData(), &info) == 0 && (info.st_mode & 0777) == 0600);
    expect("public replacement fixture prepared", chmod(path.constData(), 0664) == 0);
    expect("replacement private key store saved", json_store_save_array(name, rows));
    expect("replacement key store is owner read/write only",
           stat(path.constData(), &info) == 0 && (info.st_mode & 0777) == 0600);
    expect("permissions preserve key contents", json_store_load_array(name) == rows);
    umask(previous);
#endif
}

QVariantMap
full_system_map(void) {
    QVariantMap map;
    map.insert(QStringLiteral("name"), QStringLiteral("Hamilton Co P25"));
    map.insert(QStringLiteral("sourceType"), QStringLiteral("usb"));
    map.insert(QStringLiteral("host"), QStringLiteral("192.168.1.10"));
    map.insert(QStringLiteral("port"), 1234);
    map.insert(QStringLiteral("freqMhz"), QStringLiteral("851.375"));
    map.insert(QStringLiteral("decodeFlag"), QStringLiteral("-ft"));
    map.insert(QStringLiteral("trunking"), true);
    map.insert(QStringLiteral("gainDb"), 36);
    map.insert(QStringLiteral("ppm"), QStringLiteral("-2"));
    map.insert(QStringLiteral("hangtime"), QStringLiteral("1.5"));
    map.insert(QStringLiteral("bandwidthKhz"), 12);
    map.insert(QStringLiteral("biasTee"), true);
    // Kept exactly as typed: case, inner and outer spaces (the editors refuse an outer space; the store never trims).
    map.insert(QStringLiteral("rtlSerial"), QStringLiteral(" AbC 01"));
    map.insert(QStringLiteral("extraArgs"), QStringLiteral("-C chan.csv"));
    map.insert(QStringLiteral("filePath"), QString());
    return map;
}

void
test_saved_systems(void) {
    {
        SavedSystemsModel model;
        expect("fresh model is empty", model.count() == 0);

        model.add(full_system_map());
        expect("add lands", model.count() == 1);
        const QVariantMap got = model.get(0);
        expect("identity round-trips",
               got.value(QStringLiteral("name")).toString() == QStringLiteral("Hamilton Co P25")
                   && got.value(QStringLiteral("sourceType")).toString() == QStringLiteral("usb")
                   && got.value(QStringLiteral("freqMhz")).toString() == QStringLiteral("851.375")
                   && got.value(QStringLiteral("decodeFlag")).toString() == QStringLiteral("-ft"));
        expect("tuning overrides round-trip",
               got.value(QStringLiteral("gainDb")).toInt() == 36
                   && got.value(QStringLiteral("ppm")).toString() == QStringLiteral("-2")
                   && got.value(QStringLiteral("hangtime")).toString() == QStringLiteral("1.5")
                   && got.value(QStringLiteral("bandwidthKhz")).toInt() == 12
                   && got.value(QStringLiteral("biasTee")).toInt() == 1
                   && got.value(QStringLiteral("extraArgs")).toString() == QStringLiteral("-C chan.csv"));
        expect("the RTL-SDR serial round-trips exactly",
               got.value(QStringLiteral("rtlSerial")).toString() == QStringLiteral(" AbC 01")
                   && model.data(model.index(0), SavedSystemsModel::RtlSerialRole).toString()
                          == QStringLiteral(" AbC 01")
                   && model.roleNames().value(SavedSystemsModel::RtlSerialRole) == QByteArrayLiteral("rtlSerial"));

        /* Absent keys keep the documented sentinels; junk types collapse to
         * QVariant's conversions, never to uninitialized fields. */
        QVariantMap sparse;
        sparse.insert(QStringLiteral("name"), QStringLiteral("Sparse"));
        sparse.insert(QStringLiteral("port"), QStringLiteral("abc"));
        model.add(sparse);
        const QVariantMap sparseGot = model.get(1);
        expect("junk port reads as 0", sparseGot.value(QStringLiteral("port")).toInt() == 0);
        expect("absent overrides keep sentinels",
               sparseGot.value(QStringLiteral("gainDb")).toInt() == -1
                   && sparseGot.value(QStringLiteral("bandwidthKhz")).toInt() == -1
                   && sparseGot.value(QStringLiteral("biasTee")).toInt() == -1
                   && sparseGot.value(QStringLiteral("lastHeard")).toLongLong() == 0);
        expect("an absent RTL-SDR serial reads as none (the first device)",
               sparseGot.contains(QStringLiteral("rtlSerial"))
                   && sparseGot.value(QStringLiteral("rtlSerial")).toString().isEmpty());
        /* Absent trunking is OFF, the same reading session_args gives it - it
         * appends -T only for a present true. The store defaulting it ON meant a
         * map that never mentioned trunking was saved as call-following on while
         * the args built from that same map left it off. */
        expect("an absent trunking key reads as off, as it does everywhere else",
               !sparseGot.value(QStringLiteral("trunking")).toBool());

        /* A partial update must not blank fields it does not mention. */
        QVariantMap rename;
        rename.insert(QStringLiteral("name"), QStringLiteral("Renamed"));
        model.update(0, rename);
        expect("partial update keeps other fields",
               model.get(0).value(QStringLiteral("name")).toString() == QStringLiteral("Renamed")
                   && model.get(0).value(QStringLiteral("gainDb")).toInt() == 36);

        model.touch(1);
        expect("touch stamps lastHeard", model.get(1).value(QStringLiteral("lastHeard")).toLongLong() > 0);

        /* The legacy simulcast chip flags are rewritten on load, not on save. */
        QVariantMap legacy;
        legacy.insert(QStringLiteral("name"), QStringLiteral("Legacy LSM"));
        legacy.insert(QStringLiteral("decodeFlag"), QStringLiteral("-f1 -mq"));
        model.add(legacy);

        /* Bias tee migrates from the legacy bool: true was an explicit choice,
         * false the untouched default whose behavior was to follow the app-wide
         * pref — it must read as follow (-1), never as a frozen off. */
        QVariantMap legacyBias;
        legacyBias.insert(QStringLiteral("name"), QStringLiteral("Legacy bias"));
        legacyBias.insert(QStringLiteral("biasTee"), false);
        model.add(legacyBias);
        expect("legacy bias-tee false reads as follow-default",
               model.get(3).value(QStringLiteral("biasTee")).toInt() == -1);
        QVariantMap explicitOff;
        explicitOff.insert(QStringLiteral("biasTee"), 0);
        model.update(3, explicitOff);
        expect("explicit bias-tee off persists as off", model.get(3).value(QStringLiteral("biasTee")).toInt() == 0);
    }

    auto legacyRows = json_store_load_array(QStringLiteral("saved_systems.json"));
    auto legacyRow = legacyRows.at(1).toObject();
    legacyRow.remove(QStringLiteral("hangtime"));
    legacyRows.replace(1, legacyRow);
    expect("legacy system stored without hang time",
           json_store_save_array(QStringLiteral("saved_systems.json"), legacyRows));

    /* A second instance is the Activity-restart path: everything above must
     * come back from disk, including the legacy decode-flag migration. */
    SavedSystemsModel reloaded;
    expect("reload restores every row", reloaded.count() == 4);
    expect("hang time persists through partial edits and reload",
           reloaded.get(0).value("hangtime") == "1.5"
               && reloaded.data(reloaded.index(0), SavedSystemsModel::HangtimeRole) == "1.5");
    expect("legacy hang time follows app default", reloaded.get(1).value("hangtime").toString().isEmpty());
    expect("reload restores fields",
           reloaded.get(0).value(QStringLiteral("name")).toString() == QStringLiteral("Renamed")
               && reloaded.get(0).value(QStringLiteral("extraArgs")).toString() == QStringLiteral("-C chan.csv"));
    expect("legacy '-f1 -mq' migrates to '-mq' on load",
           reloaded.get(2).value(QStringLiteral("decodeFlag")).toString() == QStringLiteral("-mq"));
    expect("explicit bias-tee off survives the reload", reloaded.get(3).value(QStringLiteral("biasTee")).toInt() == 0);
    expect("the RTL-SDR serial survives partial edits and the reload",
           reloaded.get(0).value(QStringLiteral("rtlSerial")).toString() == QStringLiteral(" AbC 01")
               && reloaded.get(1).value(QStringLiteral("rtlSerial")).toString().isEmpty());

    reloaded.remove(0);
    reloaded.remove(0);
    reloaded.remove(0);
    reloaded.remove(0);
    expect("remove empties the model", reloaded.count() == 0);
    SavedSystemsModel emptied;
    expect("removal persists", emptied.count() == 0);
}

/* A restored systems file whose whole numbers are past int's range (a backup keeps a large JSON number as a 64-bit
 * integer): each reads as the field's default, as an absent key does, never as its low 32 bits. Main read port 1234,
 * gain 36 dB, bandwidth 12 kHz, bias tee on, force key 1, RadioReference system 77 site 5 and a "hex" key type. */
/* Issue #902: localDay is the shared watch's day, {startMs, revision}, and notifies with a new map when it changes. The
 * test runs a QCoreApplication: the watch makes no app-state connection there, and still publishes. */
qint64 g_localDayNowMs = 0;

qint64
local_day_clock() {
    return g_localDayNowMs;
}

void
test_saved_systems_local_day(void) {
    const QDate day(2026, 4, 14);
    g_localDayNowMs = QDateTime(day, QTime(15, 30)).toMSecsSinceEpoch();
    LocalDayWatch::setClockForTest(&local_day_clock);
    {
        SavedSystemsModel model;
        const QVariantMap first = model.property("localDay").toMap();
        expect("localDay: the injected day's start",
               first.value(QStringLiteral("startMs")).toLongLong() == day.startOfDay().toMSecsSinceEpoch());
        int notified = 0;
        QObject::connect(&model, &SavedSystemsModel::localDayChanged, [&]() { notified++; });
        g_localDayNowMs += 3600000;
        LocalDayWatch::shared()->check();
        expect("localDay: the same day notifies nothing", notified == 0);
        g_localDayNowMs = QDateTime(day.addDays(1), QTime(0, 0, 3)).toMSecsSinceEpoch();
        LocalDayWatch::shared()->check();
        const QVariantMap next = model.property("localDay").toMap();
        expect("localDay: a new day notifies once", notified == 1);
        expect("localDay: the new day's start",
               next.value(QStringLiteral("startMs")).toLongLong() == day.addDays(1).startOfDay().toMSecsSinceEpoch());
        expect("localDay: a new revision", next.value(QStringLiteral("revision")).toULongLong()
                                               > first.value(QStringLiteral("revision")).toULongLong());
    }
    LocalDayWatch::resetClockForTest();
}

void
test_saved_systems_past_int_range(void) {
    const qint64 past = qint64(1) << 32;
    QJsonObject row;
    row.insert(QStringLiteral("name"), QStringLiteral("Restored"));
    row.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    row.insert(QStringLiteral("port"), past + 1234);
    row.insert(QStringLiteral("gainDb"), past + 36);
    row.insert(QStringLiteral("bandwidthKhz"), past + 12);
    row.insert(QStringLiteral("biasTee"), past + 1);
    row.insert(QStringLiteral("encForceKey"), past + 1);
    row.insert(QStringLiteral("rrSid"), past + 77);
    row.insert(QStringLiteral("rrSiteId"), past + 5);
    row.insert(QStringLiteral("encKeyType"), past + 1);
    expect("an oversized systems file saves", json_store_save_array(QStringLiteral("saved_systems.json"), {row}));
    {
        SavedSystemsModel model;
        const QVariantMap got = model.get(0);
        expect("an oversized row loads", model.count() == 1);
        expect("an oversized port reads as 0", got.value(QStringLiteral("port")).toInt() == 0);
        expect("oversized tuning overrides follow the app",
               got.value(QStringLiteral("gainDb")).toInt() == -1
                   && got.value(QStringLiteral("bandwidthKhz")).toInt() == -1
                   && got.value(QStringLiteral("biasTee")).toInt() == -1);
        expect("an oversized force key reads as none", got.value(QStringLiteral("encForceKey")).toInt() == 0);
        expect("an oversized RadioReference origin reads as none",
               got.value(QStringLiteral("rrSid")).toInt() == 0 && got.value(QStringLiteral("rrSiteId")).toInt() == 0);
        expect("an oversized legacy key type is no key type",
               got.value(QStringLiteral("encKeyType")).toString() != QStringLiteral("hex"));
        model.remove(0);
    }
}

/* Issue #903: the remembered talkgroups follow the saved systems. Owners missing from them are purged only when
 * saved_systems.json loaded and no restore is Deferred or Stuck; only a system that exists with the switch on learns,
 * as the switch and the rows change; a deleted system's list is cleared and written at once. */
QJsonObject
heard_entry(const QString& owner, int id) {
    return QJsonObject{{"v", 1}, {"owner", owner}, {"variant", 1}, {"id", id}, {"first", 10}, {"last", 20}};
}

/* A heard store over the fixture (owners @p a, @p b and a missing one), following @p systems. */
std::unique_ptr<HeardTalkgroupStore>
heard_following(SavedSystemsModel& systems, dsd_qt::backup::ApplyOutcome restore, const QString& a, const QString& b,
                const QString& gone) {
    const QString name = QStringLiteral("heard_follow.json");
    expect("follow: heard fixture",
           json_store_save_array(name, QJsonArray{heard_entry(a, 1), heard_entry(b, 2), heard_entry(gone, 3)}));
    auto store = std::make_unique<HeardTalkgroupStore>(name);
    dsd_qt::heard_talkgroups_follow_systems(store.get(), &systems, restore);
    store->waitForWrites();
    return store;
}

void
test_heard_talkgroups_follow_systems(void) {
    using dsd_qt::backup::ApplyOutcome;
    const QString systemsStore = QStringLiteral("saved_systems.json");
    const QString a = QStringLiteral("00000000-0000-4000-8000-00000000903a");
    const QString b = QStringLiteral("00000000-0000-4000-8000-00000000903b");
    const QString gone = QStringLiteral("00000000-0000-4000-8000-00000000903c");
    QFile::remove(json_store_path(systemsStore));
    expect("follow: systems fixture",
           write_raw(systemsStore, "[{\"uid\":\"" + a.toUtf8() + "\",\"name\":\"System A\"},{\"uid\":\"" + b.toUtf8()
                                       + "\",\"name\":\"System B\",\"rememberTalkgroups\":false}]"));
    {
        SavedSystemsModel systems;
        expect("follow: may purge after a clean load and a settled restore",
               dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::None)
                   && dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::Applied)
                   && dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::Failed));
        expect("follow: no purge while a restore is Deferred or Stuck",
               !dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::Deferred)
                   && !dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::Stuck));
        for (const ApplyOutcome restore : {ApplyOutcome::Deferred, ApplyOutcome::Stuck}) {
            auto store = heard_following(systems, restore, a, b, gone);
            expect("follow: an unsettled restore keeps every owner", store->entriesFor(gone).size() == 1);
        }
        auto store = heard_following(systems, ApplyOutcome::None, a, b, gone);
        expect("follow: the missing owner is purged and written",
               store->entriesFor(gone).isEmpty() && store->entriesFor(a).size() == 1 && store->entriesFor(b).size() == 1
                   && !store->dirty() && json_store_load_array(QStringLiteral("heard_follow.json")).size() == 2);
        store->observe(a, 1, 11, 30);
        store->observe(b, 1, 12, 30);
        expect("follow: a system with the switch on learns", store->entriesFor(a).size() == 2);
        expect("follow: a system with the switch off does not", store->entriesFor(b).size() == 1);
        expect("follow: switched off", systems.update(0, {{QStringLiteral("rememberTalkgroups"), false}}));
        expect("follow: switched on", systems.update(1, {{QStringLiteral("rememberTalkgroups"), true}}));
        store->observe(a, 1, 13, 40);
        store->observe(b, 1, 14, 40);
        expect("follow: switching off stops learning", store->entriesFor(a).size() == 2);
        expect("follow: switching on starts it", store->entriesFor(b).size() == 2);
        expect("follow: a system added", systems.add({{QStringLiteral("name"), QStringLiteral("System D")}}));
        const QString d = systems.get(2).value(QStringLiteral("uid")).toString();
        store->observe(d, 1, 15, 50);
        expect("follow: a new system learns", store->entriesFor(d).size() == 1);
        // History cannot settle its spill (a refused Forget or Clear): a deletion still clears, as B learns nothing more.
        store->setBeforeEdit([]() { return false; });
        expect("follow: B removed", systems.remove(1));
        store->waitForWrites();
        expect("follow: a deleted system's list is cleared and written",
               store->entriesFor(b).isEmpty() && !store->dirty());
        bool bOnDisk = false;
        for (const auto& value : json_store_load_array(QStringLiteral("heard_follow.json"))) {
            bOnDisk |= value.toObject().value(QStringLiteral("owner")).toString() == b;
        }
        expect("follow: the removal reached the file", !bOnDisk);
        store->observe(b, 1, 16, 60);
        expect("follow: a deleted system learns nothing", store->entriesFor(b).isEmpty());
    }
    /* An unreadable saved_systems.json: nothing is purged and nothing is learnt. */
    expect("follow: corrupt systems", write_raw(systemsStore, "[{\"uid\":"));
    {
        SavedSystemsModel systems;
        expect("follow: no purge when the saved systems are unreadable",
               !dsd_qt::heard_talkgroups_may_purge(systems, ApplyOutcome::None));
        auto store = heard_following(systems, ApplyOutcome::None, a, b, gone);
        expect("follow: every owner kept", store->entriesFor(a).size() == 1 && store->entriesFor(b).size() == 1
                                               && store->entriesFor(gone).size() == 1);
        store->observe(a, 1, 17, 70);
        expect("follow: nothing learnt", store->entriesFor(a).size() == 1);
        /* As test_models_keep_unreadable_stores(): a save moves the corrupt file aside and clears its mark. */
        expect("follow: a system added over the corrupt store",
               systems.add({{QStringLiteral("name"), QStringLiteral("New")}}));
    }
    remove_kept(systemsStore, 1);
    QFile::remove(json_store_path(systemsStore));
    QFile::remove(json_store_path(QStringLiteral("heard_follow.json")));
}

/* Issue #903: "Remember heard talkgroups" is on for a new system and for a row saved before the field existed, a
 * system can turn it off (saved), the uid sets the remembered-talkgroup store reads follow it, and a saved removal names
 * the removed system after its rows are gone. */
void
test_saved_systems_remember_talkgroups(void) {
    const QString older = QStringLiteral("00000000-0000-4000-8000-000000009031");
    QFile::remove(json_store_path(QStringLiteral("saved_systems.json")));
    expect("remember: older row fixture",
           write_raw(QStringLiteral("saved_systems.json"),
                     "[{\"uid\":\"" + older.toUtf8() + "\",\"name\":\"System A\",\"sourceType\":\"usb\"}]"));
    {
        SavedSystemsModel model;
        expect("remember: an older row reads on", model.get(0).value(QStringLiteral("rememberTalkgroups")).toBool());
        expect("remember: the role reads on",
               model.data(model.index(0), SavedSystemsModel::RememberTalkgroupsRole).toBool()
                   && model.roleNames().value(SavedSystemsModel::RememberTalkgroupsRole) == "rememberTalkgroups");
        QVariantMap added;
        added.insert(QStringLiteral("name"), QStringLiteral("System B"));
        expect("remember: added", model.add(added));
        expect("remember: a new system defaults on", model.get(1).value(QStringLiteral("rememberTalkgroups")).toBool());
        QVariantMap off;
        off.insert(QStringLiteral("name"), QStringLiteral("System C"));
        off.insert(QStringLiteral("rememberTalkgroups"), false);
        expect("remember: added off", model.add(off));
        expect("remember: a system added off reads off",
               !model.get(2).value(QStringLiteral("rememberTalkgroups")).toBool());
        expect("remember: turned off", model.update(1, {{QStringLiteral("rememberTalkgroups"), false}}));
        const QString b = model.get(1).value(QStringLiteral("uid")).toString();
        const QString c = model.get(2).value(QStringLiteral("uid")).toString();
        expect("remember: uids lists every system", model.uids() == QSet<QString>{older, b, c});
        expect("remember: rememberingUids follows the switch", model.rememberingUids() == QSet<QString>{older});
    }
    SavedSystemsModel reloaded;
    expect("remember: the switch persists",
           reloaded.get(0).value(QStringLiteral("rememberTalkgroups")).toBool()
               && !reloaded.get(1).value(QStringLiteral("rememberTalkgroups")).toBool()
               && !reloaded.get(2).value(QStringLiteral("rememberTalkgroups")).toBool());
    QStringList removed;
    int rowsWhenRemoved = -1;
    QObject::connect(&reloaded, &SavedSystemsModel::systemRemoved, [&](const QString& uid) {
        removed.append(uid);
        rowsWhenRemoved = reloaded.rowCount();
    });
    expect("remember: removed", reloaded.remove(0));
    expect("remember: a saved removal names its system after the rows changed",
           removed == QStringList{older} && rowsWhenRemoved == 2 && !reloaded.uids().contains(older));
    QFile::remove(json_store_path(QStringLiteral("saved_systems.json")));
}

/* A stored tuner gain past what the editor offers (a hand edit, a restore, an older build's 50..99) reads as the
 * nearest value the app can edit: below -1 follows the app, above 49 is 49. Main loaded 60 and -7 as themselves, so a
 * scan list refused the system ("Gain must be 0..49 dB"). The repair is saved at load, RadioReference rows too; an
 * update that does not name the gain keeps it. */
void
test_saved_systems_gain_range(void) {
    const QString store = QStringLiteral("saved_systems.json");
    QJsonArray rows;
    for (const int gain : {60, -7, 36, 49, -1, 0}) {
        rows.append(
            QJsonObject{{"name", QStringLiteral("Gain %1").arg(gain)}, {"sourceType", "usb"}, {"gainDb", gain}});
    }
    rows.append(
        QJsonObject{{"name", "Site"}, {"sourceType", "usb"}, {"gainDb", 2147483647}, {"rrSid", 77}, {"rrSiteId", 5}});
    expect("an out-of-range gain store saves", json_store_save_array(store, rows));
    {
        SavedSystemsModel model;
        QList<int> gains;
        for (int i = 0; i < model.count(); i++) {
            gains.append(model.get(i).value(QStringLiteral("gainDb")).toInt());
        }
        expect("stored gains load inside -1..49", gains == QList<int>({49, -1, 36, 49, -1, 0, 49}));
        expect("the role reads the loaded gain",
               model.data(model.index(0), SavedSystemsModel::GainDbRole).toInt() == 49);
        QList<int> stored;
        for (const auto& value : json_store_load_array(store)) {
            stored.append(value.toObject().value(QStringLiteral("gainDb")).toInt());
        }
        expect("the repaired gains are saved, a RadioReference site's too",
               stored == QList<int>({49, -1, 36, 49, -1, 0, 49}));

        expect("update to a gain past the range", model.update(2, {{"gainDb", 99}}));
        expect("an updated gain past the range is 49", model.get(2).value(QStringLiteral("gainDb")).toInt() == 49);
        expect("update to a gain below inherit", model.update(2, {{"gainDb", -40}}));
        expect("an updated gain below inherit is -1", model.get(2).value(QStringLiteral("gainDb")).toInt() == -1);
        expect("update back to 36", model.update(2, {{"gainDb", 36}}));
        expect("rename without a gain", model.update(2, {{"name", "Renamed"}}));
        expect("an update without a gain keeps it", model.get(2).value(QStringLiteral("gainDb")).toInt() == 36);

        expect("add a gain past the range", model.add({{"name", "Added"}, {"gainDb", 60}}));
        expect("an added gain past the range is 49",
               model.get(model.count() - 1).value(QStringLiteral("gainDb")).toInt() == 49);
        expect("add two", model.addAll({QVariantMap{{"name", "Low"}, {"gainDb", -9}},
                                        QVariantMap{{"name", "High"}, {"gainDb", 1000}}},
                                       QString())
                              >= 0);
        expect("each of several added gains is held to the range",
               model.get(model.count() - 2).value(QStringLiteral("gainDb")).toInt() == -1
                   && model.get(model.count() - 1).value(QStringLiteral("gainDb")).toInt() == 49);
        while (model.count() > 0) {
            model.remove(0);
        }
    }
}

void
test_saved_systems_csv_fields(void) {
    const QString groupPath = QStringLiteral("/data/imports/county.csv");
    const QString planPath = QStringLiteral("/data/imports/band plan.csv");
    const QString srcPath = QStringLiteral("/data/imports/radio IDs.csv");
    {
        SavedSystemsModel model;
        QVariantMap sys = full_system_map();
        sys.insert(QStringLiteral("chanCsvPath"), QStringLiteral("/data/imports/chan map.csv"));
        sys.insert(QStringLiteral("groupCsvPath"), groupPath);
        sys.insert(QStringLiteral("keyCsvPath"), QStringLiteral("/data/imports/keys.csv"));
        sys.insert(QStringLiteral("keyCsvHex"), true);
        sys.insert(QStringLiteral("p25BandplanCsvPath"), planPath);
        sys.insert(QStringLiteral("srcCsvPath"), srcPath);
        model.add(sys);

        /* Legacy row: fields absent must read as no CSV, not junk. */
        QVariantMap legacy;
        legacy.insert(QStringLiteral("name"), QStringLiteral("Legacy"));
        model.add(legacy);

        QVariantMap second = full_system_map();
        second.insert(QStringLiteral("name"), QStringLiteral("Butler Co DMR"));
        second.insert(QStringLiteral("groupCsvPath"), groupPath);
        model.add(second);
    }

    SavedSystemsModel model;
    const QVariantMap got = model.get(0);
    expect("csv fields round-trip",
           got.value(QStringLiteral("chanCsvPath")).toString() == QStringLiteral("/data/imports/chan map.csv")
               && got.value(QStringLiteral("groupCsvPath")).toString() == groupPath
               && got.value(QStringLiteral("keyCsvPath")).toString() == QStringLiteral("/data/imports/keys.csv")
               && got.value(QStringLiteral("keyCsvHex")).toBool()
               && got.value(QStringLiteral("p25BandplanCsvPath")).toString() == planPath
               && got.value(QStringLiteral("srcCsvPath")).toString() == srcPath);
    expect("legacy row reads empty csv fields",
           model.get(1).value(QStringLiteral("chanCsvPath")).toString().isEmpty()
               && model.get(1).value(QStringLiteral("groupCsvPath")).toString().isEmpty()
               && model.get(1).value(QStringLiteral("keyCsvPath")).toString().isEmpty()
               && !model.get(1).value(QStringLiteral("keyCsvHex")).toBool()
               && model.get(1).value(QStringLiteral("p25BandplanCsvPath")).toString().isEmpty()
               && model.get(1).value(QStringLiteral("srcCsvPath")).toString().isEmpty());

    /* The delete-with-in-use-warning flow: which systems reference a stored
     * file, and clearing that reference everywhere when the file goes away. */
    const QStringList users = model.systemsReferencingPath(groupPath);
    expect("referencing systems are named", users.size() == 2 && users.contains(QStringLiteral("Hamilton Co P25"))
                                                && users.contains(QStringLiteral("Butler Co DMR")));
    expect("unreferenced path names nobody",
           model.systemsReferencingPath(QStringLiteral("/data/imports/nope.csv")).isEmpty());

    model.clearCsvPath(groupPath);
    expect("clear blanks every matching field",
           model.get(0).value(QStringLiteral("groupCsvPath")).toString().isEmpty()
               && model.get(2).value(QStringLiteral("groupCsvPath")).toString().isEmpty());
    expect("clear leaves other csv fields alone",
           model.get(0).value(QStringLiteral("chanCsvPath")).toString() == QStringLiteral("/data/imports/chan map.csv")
               && model.get(0).value(QStringLiteral("p25BandplanCsvPath")).toString() == planPath);

    /* The band plan field is part of the same delete flow: a library removal
     * must name the system using it and then blank the reference. */
    const QStringList planUsers = model.systemsReferencingPath(planPath);
    expect("bandplan users are named", planUsers.size() == 1 && planUsers.contains(QStringLiteral("Hamilton Co P25")));
    model.clearCsvPath(planPath);
    expect("clear blanks the bandplan field",
           model.get(0).value(QStringLiteral("p25BandplanCsvPath")).toString().isEmpty());

    const QStringList srcUsers = model.systemsReferencingPath(srcPath);
    expect("source users are named", srcUsers.size() == 1 && srcUsers.contains(QStringLiteral("Hamilton Co P25")));
    model.clearCsvPath(srcPath);
    expect("clear blanks source aliases", model.get(0).value(QStringLiteral("srcCsvPath")).toString().isEmpty());

    SavedSystemsModel reloaded;
    expect("clear persists", reloaded.get(0).value(QStringLiteral("groupCsvPath")).toString().isEmpty()
                                 && reloaded.get(0).value(QStringLiteral("p25BandplanCsvPath")).toString().isEmpty()
                                 && reloaded.get(0).value(QStringLiteral("srcCsvPath")).toString().isEmpty());
    reloaded.remove(0);
    reloaded.remove(0);
    reloaded.remove(0);
}

void
test_app_prefs(void) {
    {
        AppPrefs prefs;
        expect("default appearance follows the system", prefs.appearance() == AppPrefs::FollowSystem);
        expect("onboarding starts not-done", !prefs.onboardingDone());
        expect("the monitor's Signal & site readings start closed", !prefs.monitorDetailsExpanded());
        expect("files are chosen with Android's picker first", !prefs.chooseFilesInApp());
        expect("compact view starts off", !prefs.compactView());
        expect("background listening defaults on", prefs.backgroundListening());
        expect("skip-encrypted defaults on", prefs.skipEncrypted());
        expect("quick lockouts default to saving", prefs.persistTgLockouts());
        prefs.setPersistTgLockouts(false);
        expect("auto-ppm defaults off", !prefs.autoPpm());
        expect("hang time defaults to two seconds", prefs.hangtimeSec() == 2.0);
        prefs.setHangtimeSec(99);
        expect("hang time is clamped", prefs.hangtimeSec() == 30.0);
        prefs.setHangtimeSec(-1);
        expect("hang time has a zero lower bound", prefs.hangtimeSec() == 0.0);
        prefs.setHangtimeSec(3.5);
        expect("bias tee defaults off", !prefs.biasTee());
        expect("gain defaults to 30 dB", prefs.gainDb() == 30);
        expect("ppm defaults to 0", prefs.ppm() == 0);
        expect("bandwidth defaults to 48 kHz", prefs.bandwidthKhz() == 48);
        expect("extra args default empty", prefs.extraArgs().isEmpty());
        /* Both empty on a fresh install, which is what makes the RadioReference
         * screen open on its credentials gate. An empty app key means "use the
         * key baked in at build time, if this build carries one". */
        expect("RadioReference username defaults empty", prefs.rrUsername().isEmpty());
        expect("RadioReference app key defaults empty", prefs.rrAppKey().isEmpty());
        /* Empty is what makes the first Explore tap ask where to point the radio
         * instead of starting on a guess. */
        expect("explore source starts unchosen", prefs.exploreSourceType().isEmpty());
        expect("explore frequency starts unchosen", prefs.exploreFreqMhz().isEmpty());
        expect("explore port defaults to rtl_tcp's", prefs.explorePort() == 1234);

        /* The getter validates: an out-of-range stored mode must read as the
         * default, not drive a switch statement off the end. */
        prefs.setAppearance(9);
        expect("out-of-range appearance reads as default", prefs.appearance() == AppPrefs::FollowSystem);

        /* Same discipline for the explore source. Only a tuner can be explored, so
         * a stored "udp" is not a source to start on — it reads as unchosen and
         * sends the user back to the setup sheet. */
        prefs.setExploreSourceType(QStringLiteral("udp"));
        expect("a non-tuner explore source reads as unchosen", prefs.exploreSourceType().isEmpty());
        prefs.setExplorePort(70000);
        expect("an out-of-range explore port reads as the default", prefs.explorePort() == 1234);

        prefs.setGainDb(42);
        prefs.setExtraArgs(QStringLiteral("--enc-lockout"));
        prefs.setOnboardingDone(true);
        prefs.setExploreSourceType(QStringLiteral("rtltcp"));
        prefs.setExploreHost(QStringLiteral("10.0.2.2"));
        prefs.setExplorePort(1234);
        /* Text, not a number: the trailing zeros say which channel this was. */
        prefs.setExploreFreqMhz(QStringLiteral("769.76875"));
        prefs.setRrUsername(QStringLiteral("someuser"));
        prefs.setRrAppKey(QStringLiteral("user-supplied-key"));
    }

    AppPrefs reloaded;
    expect("gain persists across instances", reloaded.gainDb() == 42);
    expect("temporary lockout preference persists", !reloaded.persistTgLockouts());
    expect("hang time persists across instances", reloaded.hangtimeSec() == 3.5);
    expect("extra args persist across instances", reloaded.extraArgs() == QStringLiteral("--enc-lockout"));
    expect("onboarding flag persists", reloaded.onboardingDone());
    expect("explore source persists", reloaded.exploreSourceType() == QStringLiteral("rtltcp"));
    expect("explore host persists", reloaded.exploreHost() == QStringLiteral("10.0.2.2"));
    expect("explore port persists", reloaded.explorePort() == 1234);
    expect("explore frequency persists with its digits intact",
           reloaded.exploreFreqMhz() == QStringLiteral("769.76875"));
    expect("RadioReference username persists", reloaded.rrUsername() == QStringLiteral("someuser"));
    expect("RadioReference app key persists", reloaded.rrAppKey() == QStringLiteral("user-supplied-key"));
    /* There is deliberately no password preference: it is held in memory for the
     * session and re-prompted next launch, so it can never reach a settings file
     * or a device backup. */
    expect("no RadioReference password preference exists", reloaded.metaObject()->indexOfProperty("rrPassword") == -1);
}

QSettings
prefs_file() {
    return QSettings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("dsd-neo"),
                     QStringLiteral("dsd-neo-app"));
}

void
clear_prefs_file() {
    QSettings s = prefs_file();
    s.clear();
    s.sync();
}

/*
 * The radio Explore and Signal search start on survives a restart for every tuner
 * source the setup offers. An Airspy used to be stored and read back as empty, so
 * Explore asked for the radio again every time and Signal search fell back to USB.
 */
void
test_receiver_prefs() {
    {
        AppPrefs prefs;
        int explore = 0;
        QObject::connect(&prefs, &AppPrefs::exploreChanged, &prefs, [&explore]() { ++explore; });
        prefs.setExploreSourceType(QStringLiteral("airspy"));
        expect("an Airspy explore source reads back at once", prefs.exploreSourceType() == QStringLiteral("airspy"));
        expect("choosing Airspy for exploring notifies", explore == 1);
    }
    {
        AppPrefs reloaded;
        expect("an Airspy explore source persists", reloaded.exploreSourceType() == QStringLiteral("airspy"));
        reloaded.setExploreSourceType(QStringLiteral("usb"));
    }

    /* Signal search remembers its own radio, apart from Explore's. */
    {
        AppPrefs prefs;
        expect("search source starts unchosen", prefs.searchSourceType().isEmpty());
        expect("search host starts empty", prefs.searchHost().isEmpty());
        expect("search port defaults to rtl_tcp's", prefs.searchPort() == 1234);
        const QString exploreSource = prefs.exploreSourceType();
        const QString exploreHost = prefs.exploreHost();
        const int explorePort = prefs.explorePort();
        int search = 0;
        int explore = 0;
        QObject::connect(&prefs, &AppPrefs::searchChanged, &prefs, [&search]() { ++search; });
        QObject::connect(&prefs, &AppPrefs::exploreChanged, &prefs, [&explore]() { ++explore; });
        prefs.setSearchSourceType(QStringLiteral("udp"));
        expect("a non-tuner search source reads as unchosen", prefs.searchSourceType().isEmpty());
        prefs.setSearchPort(0);
        expect("an out-of-range search port reads as the default", prefs.searchPort() == 1234);
        search = 0;
        for (const char* kind : {"usb", "rtltcp", "airspy"}) {
            prefs.setSearchSourceType(QString::fromLatin1(kind));
            expect("every tuner source is a search source", prefs.searchSourceType() == QString::fromLatin1(kind));
        }
        expect("each search source change notifies once", search == 3);
        prefs.setSearchSourceType(QStringLiteral("airspy"));
        expect("an unchanged search source does not notify", search == 3);
        prefs.setSearchHost(QStringLiteral("10.0.2.2"));
        prefs.setSearchPort(1235);
        prefs.setSearchPort(1235);
        expect("search host and port notify on change only", search == 5);
        expect("search writes never touch Explore", explore == 0 && prefs.exploreSourceType() == exploreSource
                                                        && prefs.exploreHost() == exploreHost
                                                        && prefs.explorePort() == explorePort);
    }
    {
        AppPrefs reloaded;
        expect("an Airspy search source persists", reloaded.searchSourceType() == QStringLiteral("airspy"));
        expect("the search host persists", reloaded.searchHost() == QStringLiteral("10.0.2.2"));
        expect("the search port persists", reloaded.searchPort() == 1235);
        /* The setter compares with what is stored, so the corrective write lands. */
        prefs_file().setValue(QStringLiteral("search/sourceType"), QStringLiteral("file"));
        AppPrefs stale;
        expect("a stored non-tuner search source reads as unchosen", stale.searchSourceType().isEmpty());
        stale.setSearchSourceType(QString());
        AppPrefs corrected;
        expect("clearing a stored non-tuner search source lands",
               corrected.searchSourceType().isEmpty()
                   && prefs_file().value(QStringLiteral("search/sourceType")).toString().isEmpty());
        corrected.setSearchHost(QString());
        corrected.setSearchPort(1234);
    }
}

void
test_units_preference() {
    {
        AppPrefs prefs;
        expect("units default to imperial", !prefs.metricUnits());
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::metricUnitsChanged, &prefs, [&changes]() { ++changes; });
        prefs.setMetricUnits(false);
        expect("unchanged units do not notify", changes == 0);
        prefs.setMetricUnits(true);
        expect("metric selection updates and notifies", prefs.metricUnits() && changes == 1);
        prefs.setMetricUnits(true);
        expect("repeated metric selection does not notify", changes == 1);
    }
    {
        AppPrefs reloaded;
        expect("metric units persist across instances", reloaded.metricUnits());
        reloaded.setMetricUnits(false);
    }
    AppPrefs restored;
    expect("switching back to imperial persists", !restored.metricUnits());
}

/* What the window saves together, on lists of its own: one setting after the other in this order, each in the file
 * before the next. */
void
test_saved_together() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    AppPrefs prefs;
    prefs.rememberStarted("saved", "u1", {"l1"});
    prefs.saveExplore({{"sourceType", "usb"}, {"host", "a.example"}, {"port", 1001}}, "851.5");
    prefs.saveSearch("usb", "a.example", 1001);
    QStringList steps;
    const auto note = [&stored, &steps](const QStringList& keys) {
        return [&stored, &steps, keys] {
            stored.sync();
            QStringList now;
            for (const QString& key : keys) {
                const QVariant value = stored.value(key);
                now.append(value.typeId() == QMetaType::Int ? value.toString()
                                                            : value.toStringList().join(QLatin1Char('+')));
            }
            steps.append(now.join(QLatin1Char(' ')));
        };
    };
    const auto started = note({"listen/lastStartedCompanions", "listen/lastStartedKind", "listen/lastStartedUid"});
    QObject::connect(&prefs, &AppPrefs::lastStartedCompanionsChanged, &prefs, started);
    QObject::connect(&prefs, &AppPrefs::lastStartedKindChanged, &prefs, started);
    QObject::connect(&prefs, &AppPrefs::lastStartedUidChanged, &prefs, started);
    prefs.rememberStarted("scan", "l2", {"l2", "l3"});
    expect("together: what was started", steps == QStringList({"l2+l3 saved u1", "l2+l3 scan u1", "l2+l3 scan l2"}));
    steps.clear();
    QObject::connect(&prefs, &AppPrefs::exploreChanged, &prefs,
                     note({"explore/sourceType", "explore/host", "explore/port", "explore/freqMhz"}));
    prefs.saveExplore({{"sourceType", "rtltcp"}, {"host", "b.example"}, {"port", 1002}}, "852.5");
    prefs.saveExplore({}, "853.5");
    expect("together: Explore", steps
                                    == QStringList({"rtltcp a.example 1001 851.5", "rtltcp b.example 1001 851.5",
                                                    "rtltcp b.example 1002 851.5", "rtltcp b.example 1002 852.5",
                                                    "rtltcp b.example 1002 853.5"}));
    steps.clear();
    QObject::connect(&prefs, &AppPrefs::searchChanged, &prefs,
                     note({"search/sourceType", "search/host", "search/port"}));
    prefs.saveSearch("rtltcp", "b.example", 1002);
    expect("together: Search",
           steps == QStringList({"rtltcp a.example 1001", "rtltcp b.example 1001", "rtltcp b.example 1002"}));
}

/* Issue #1052: how much Signal search detection history is kept. The newest 1,000 of any age unless chosen, one of the
 * offered limits, and anything else reads and is written as the default. */
void
test_search_history_prefs() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString rowsKey = QStringLiteral("search/historyRows"), daysKey = QStringLiteral("search/historyDays");
    stored.remove(rowsKey);
    stored.remove(daysKey);
    {
        AppPrefs prefs;
        int rowChanges = 0, dayChanges = 0;
        QObject::connect(&prefs, &AppPrefs::searchHistoryRowsChanged, &prefs, [&rowChanges]() { ++rowChanges; });
        QObject::connect(&prefs, &AppPrefs::searchHistoryDaysChanged, &prefs, [&dayChanges]() { ++dayChanges; });
        expect("1,000 detections of any age are kept by default",
               prefs.searchHistoryRows() == 1000 && prefs.searchHistoryDays() == 0);
        expect("the detection row limits offered",
               prefs.searchHistoryRowChoices() == QVariantList({1000, 5000, 20000}));
        expect("the detection age limits offered", prefs.searchHistoryDayChoices() == QVariantList({0, 7, 30, 90}));
        prefs.setSearchHistoryRows(20000);
        prefs.setSearchHistoryDays(30);
        prefs.setSearchHistoryRows(20000);
        prefs.setSearchHistoryDays(30);
        expect("a repeated detection limit does not notify", rowChanges == 1 && dayChanges == 1);
    }
    {
        AppPrefs reloaded;
        expect("the detection limits persist",
               reloaded.searchHistoryRows() == 20000 && reloaded.searchHistoryDays() == 30);
        reloaded.setSearchHistoryRows(50000);
        reloaded.setSearchHistoryDays(8);
        expect("an off-list detection limit is written as the default",
               stored.value(rowsKey).toInt() == 1000 && stored.value(daysKey).toString() == QStringLiteral("0"));
        for (const QVariant& damaged :
             {QVariant(50000), QVariant(-1), QVariant(QStringLiteral("abc")), QVariant(999)}) {
            stored.setValue(rowsKey, damaged);
            stored.setValue(daysKey, damaged);
            expect("an unknown stored detection limit reads as the default",
                   reloaded.searchHistoryRows() == 1000 && reloaded.searchHistoryDays() == 0);
        }
    }
    {
        /* A restored number keeps its fraction until the file is read back as text: it is no choice either way, and
           writing the choice beside it is a change. */
        AppPrefs prefs;
        const std::pair<QVariant, QVariant> fractions[] = {{4999.9F, 7.25F}, {4999.9, 7.25}};
        for (const auto& fraction : fractions) {
            expect("a backup with fractional detection limits restores",
                   AppPrefs::replacePortable({{rowsKey, fraction.first}, {daysKey, fraction.second}}));
            expect("a fractional detection limit reads as the default",
                   prefs.searchHistoryRows() == 1000 && prefs.searchHistoryDays() == 0);
        }
        prefs.setSearchHistoryRows(5000);
        prefs.setSearchHistoryDays(7);
        expect("the whole choice replaces a fractional one",
               prefs.searchHistoryRows() == 5000 && prefs.searchHistoryDays() == 7);
        expect("a whole number held as a double is a choice",
               AppPrefs::replacePortable({{rowsKey, 20000.0}, {daysKey, 30.0}}) && prefs.searchHistoryRows() == 20000
                   && prefs.searchHistoryDays() == 30);
    }
    stored.remove(rowsKey);
    stored.remove(daysKey);
}

/* Issue #708: call recording's preferences. Off by default; the storage limit is one of the choices Settings offers
 * (decimal MB, 0 for no limit), 1 GB unless chosen, and a damaged value reads as the default. */
void
test_recording_prefs() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString limitKey = QStringLiteral("recording/limitMb");
    stored.remove(QStringLiteral("recording/recordCalls"));
    stored.remove(QStringLiteral("recording/recordUnknownOnly"));
    stored.remove(limitKey);
    {
        AppPrefs prefs;
        int limitChanges = 0;
        QObject::connect(&prefs, &AppPrefs::recordingLimitMbChanged, &prefs, [&limitChanges]() { ++limitChanges; });
        expect("call recording is off by default", !prefs.recordCalls() && !prefs.recordUnknownOnly());
        expect("the storage limit defaults to 1 GB", prefs.recordingLimitMb() == 1000);
        expect("the limits Settings offers",
               prefs.recordingLimitChoices() == QVariantList({250, 500, 1000, 2000, 5000, 0}));
        prefs.setRecordCalls(true);
        prefs.setRecordUnknownOnly(true);
        prefs.setRecordingLimitMb(0);
        expect("no limit is a choice", prefs.recordingLimitMb() == 0 && limitChanges == 1);
        prefs.setRecordingLimitMb(0);
        expect("a repeated limit does not notify", limitChanges == 1);
        prefs.setRecordingLimitMb(750);
        expect("an off-list limit is written as 1 GB",
               prefs.recordingLimitMb() == 1000 && stored.value(limitKey).toInt() == 1000 && limitChanges == 2);
        prefs.setRecordingLimitMb(2000);
    }
    {
        AppPrefs reloaded;
        expect("the switches persist", reloaded.recordCalls() && reloaded.recordUnknownOnly());
        expect("the limit persists", reloaded.recordingLimitMb() == 2000);
        stored.setValue(limitKey, -5);
        expect("a negative stored limit reads as 1 GB", reloaded.recordingLimitMb() == 1000);
        stored.setValue(limitKey, QStringLiteral("abc"));
        expect("an unparsable stored limit reads as 1 GB", reloaded.recordingLimitMb() == 1000);
        int limitChanges = 0;
        QObject::connect(&reloaded, &AppPrefs::recordingLimitMbChanged, &reloaded,
                         [&limitChanges]() { ++limitChanges; });
        reloaded.setRecordingLimitMb(1000);
        expect("a corrective limit write replaces the damage",
               stored.value(limitKey).toString() == QStringLiteral("1000") && limitChanges == 1);
    }
    stored.remove(QStringLiteral("recording/recordCalls"));
    stored.remove(QStringLiteral("recording/recordUnknownOnly"));
    stored.remove(limitKey);
}

/* Issue #940: the I/Q capture limit. 1 GiB unless chosen, one of 256, 512, 1024 and 2048 MiB, a damaged or off-list value
 * reading as the default; device-local, so it is never in a backup's portable set. */
void
test_iq_capture_limit_pref() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString key = QStringLiteral("capture/maxMb");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::iqCaptureMaxMbChanged, &prefs, [&changes]() { ++changes; });
        expect("the capture limit defaults to 1 GiB", prefs.iqCaptureMaxMb() == 1024);
        expect("the capture limits offered", prefs.iqCaptureLimitChoices() == QVariantList({256, 512, 1024, 2048}));
        prefs.setIqCaptureMaxMb(256);
        expect("a choice is kept", prefs.iqCaptureMaxMb() == 256 && changes == 1);
        prefs.setIqCaptureMaxMb(256);
        expect("a repeat does not notify", changes == 1);
        prefs.setIqCaptureMaxMb(4096);
        expect("an off-list limit is written as 1 GiB", prefs.iqCaptureMaxMb() == 1024 && changes == 2);
        prefs.setIqCaptureMaxMb(2048);
    }
    {
        AppPrefs reloaded;
        expect("the limit persists", reloaded.iqCaptureMaxMb() == 2048);
        stored.setValue(key, 0);
        expect("no limit is no choice: 0 reads as 1 GiB", reloaded.iqCaptureMaxMb() == 1024);
        stored.setValue(key, QStringLiteral("big"));
        expect("an unparsable limit reads as 1 GiB", reloaded.iqCaptureMaxMb() == 1024);
    }
    expect("never portable", !AppPrefs::portableKeys().contains(key));
    stored.remove(key);
}

/* Issue #756: the analog pause hold. Off (200, the decoder's default) unless chosen; any value the decoder takes is
 * kept as it is, offered or not, so a restored or older value shows as itself; anything else reads and writes as off.
 */
void
test_analog_max_gap_pref() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString key = QStringLiteral("recording/analogMaxGapMs");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::analogMaxGapMsChanged, &prefs, [&changes]() { ++changes; });
        expect("the pause hold is off by default", prefs.analogMaxGapMs() == 200 && !stored.contains(key));
        expect("the holds Settings offers",
               prefs.analogMaxGapChoices() == QVariantList({200, 500, 1000, 2000, 3000, 5000, 10000}));
        prefs.setAnalogMaxGapMs(2000);
        expect("a choice is saved",
               prefs.analogMaxGapMs() == 2000 && stored.value(key).toInt() == 2000 && changes == 1);
        prefs.setAnalogMaxGapMs(2000);
        expect("a repeated hold does not notify", changes == 1);
        prefs.setAnalogMaxGapMs(1500);
        expect("a value not offered is kept as it is", prefs.analogMaxGapMs() == 1500 && changes == 2);
        prefs.setAnalogMaxGapMs(0);
        expect("0 is kept (off)", prefs.analogMaxGapMs() == 0 && changes == 3);
        prefs.setAnalogMaxGapMs(10000);
        expect("the largest is kept", prefs.analogMaxGapMs() == 10000 && changes == 4);
        prefs.setAnalogMaxGapMs(10001);
        expect("one past the range is written as off",
               prefs.analogMaxGapMs() == 200 && stored.value(key).toInt() == 200 && changes == 5);
        prefs.setAnalogMaxGapMs(-1);
        expect("a negative hold is written as off, unchanged", prefs.analogMaxGapMs() == 200 && changes == 5);
        prefs.setAnalogMaxGapMs(3000);
    }
    {
        AppPrefs reloaded;
        expect("the hold persists", reloaded.analogMaxGapMs() == 3000);
        stored.setValue(key, 20000);
        expect("a stored hold past the range reads as off", reloaded.analogMaxGapMs() == 200);
        stored.setValue(key, QStringLiteral("abc"));
        expect("an unparsable stored hold reads as off", reloaded.analogMaxGapMs() == 200);
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::analogMaxGapMsChanged, &reloaded, [&changes]() { ++changes; });
        reloaded.setAnalogMaxGapMs(200);
        expect("a corrective hold write replaces the damage",
               stored.value(key).toString() == QStringLiteral("200") && changes == 1);
        stored.setValue(key, 1234);
        expect("a stored custom hold reads as itself", reloaded.analogMaxGapMs() == 1234);
    }
    stored.remove(key);
}

/* Issue #668: the NFM pre-roll. The decoder's default unless chosen; any value the decoder takes (0..1000 ms) is kept
 * as it is, offered or not; anything else reads and writes as the default. */
void
test_analog_preroll_pref() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString key = QStringLiteral("recording/analogPrerollMs");
    const int fallback = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::analogPrerollMsChanged, &prefs, [&changes] { ++changes; });
        expect("the pre-roll is the decoder's default", prefs.analogPrerollMs() == fallback && !stored.contains(key));
        expect("the pre-rolls Settings offers",
               AppPrefs::analogPrerollChoices() == QVariantList({0, 100, 200, 300, 500, 1000}));
        prefs.setAnalogPrerollMs(300);
        expect("a choice is saved", prefs.analogPrerollMs() == 300 && stored.value(key).toInt() == 300 && changes == 1);
        prefs.setAnalogPrerollMs(300);
        expect("a repeated pre-roll does not notify", changes == 1);
        prefs.setAnalogPrerollMs(250);
        expect("a value not offered is kept as it is", prefs.analogPrerollMs() == 250 && changes == 2);
        prefs.setAnalogPrerollMs(1000);
        expect("the largest is kept", prefs.analogPrerollMs() == 1000 && changes == 3);
        prefs.setAnalogPrerollMs(0);
        expect("0 is kept (off)", prefs.analogPrerollMs() == 0 && stored.value(key).toInt() == 0 && changes == 4);
        prefs.setAnalogPrerollMs(500);
        prefs.setAnalogPrerollMs(1001);
        expect("one past the range is written as the default",
               prefs.analogPrerollMs() == fallback && stored.value(key).toInt() == fallback && changes == 6);
        prefs.setAnalogPrerollMs(500);
        prefs.setAnalogPrerollMs(-1);
        expect("a negative pre-roll is written as the default", prefs.analogPrerollMs() == fallback && changes == 8);
        prefs.setAnalogPrerollMs(100);
    }
    {
        AppPrefs reloaded;
        expect("the pre-roll persists", reloaded.analogPrerollMs() == 100);
        stored.setValue(key, 5000);
        expect("a stored pre-roll past the range reads as the default", reloaded.analogPrerollMs() == fallback);
        stored.setValue(key, QStringLiteral("abc"));
        expect("an unparsable stored pre-roll reads as the default", reloaded.analogPrerollMs() == fallback);
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::analogPrerollMsChanged, &reloaded, [&changes] { ++changes; });
        reloaded.setAnalogPrerollMs(fallback);
        expect("a corrective pre-roll write replaces the damage",
               stored.value(key).toString() == QString::number(fallback) && changes == 1);
        stored.setValue(key, 750);
        expect("a stored custom pre-roll reads as itself", reloaded.analogPrerollMs() == 750);
    }
    stored.remove(key);
}

/* Settings' tuner gain: AppPrefs has no inherit, so a stored value below 0 reads as 0 (automatic, what the engine ran
 * for it) and one above 49 as 49. The stored value stays as it is until a write: the setter holds its value to the
 * range and compares with what is stored, so writing 60 over a stored 60 stores 49. Main read -5, 60 and 2147483647
 * as themselves (2147483647 * 10 overflowed in the engine) and left a stored 60 when 60 was written over it. */
void
test_gain_pref_range(void) {
    QSettings stored = prefs_file();
    const QString key = QStringLiteral("tuner/gainDb");
    AppPrefs prefs;
    int changes = 0;
    QObject::connect(&prefs, &AppPrefs::gainDbChanged, &prefs, [&changes] { ++changes; });
    stored.setValue(key, -5);
    expect("a stored negative gain reads as automatic", prefs.gainDb() == 0);
    stored.setValue(key, 60);
    expect("a stored gain past 49 reads as 49", prefs.gainDb() == 49);
    stored.setValue(key, 2147483647);
    expect("the largest stored int reads as 49", prefs.gainDb() == 49);
    stored.setValue(key, QStringLiteral("abc"));
    expect("an unparsable stored gain reads as the default", prefs.gainDb() == 30);
    stored.setValue(key, 60);
    prefs.setGainDb(60);
    expect("writing 60 over a stored 60 stores 49",
           stored.value(key).toInt() == 49 && prefs.gainDb() == 49 && changes == 1);
    prefs.setGainDb(49);
    expect("writing the stored 49 again does not notify", changes == 1);
    prefs.setGainDb(-5);
    expect("a negative gain is written as automatic", stored.value(key).toInt() == 0 && changes == 2);
    prefs.setGainDb(2147483647);
    expect("the largest int is written as 49", stored.value(key).toInt() == 49 && changes == 3);
    stored.remove(key);
}

/* An integer preference read wide: a backup keeps a large JSON number as a 64-bit integer (or a double), and the ini
 * file hands it back as text, and QVariant::toInt() takes either one's low 32 bits and reports success. A value past
 * int's range reads as the preference's default, never as its low bits, and a write of those low bits replaces it. */
struct WideIntPref {
    const char* key;
    int (AppPrefs::*get)() const;
    void (AppPrefs::*set)(int);
    int fallback; /* what a damaged value reads as */
    int low;      /* a valid value, different from the fallback, that the oversized one truncates to */
};

const WideIntPref kWideIntPrefs[] = {
    {"ui/appearance", &AppPrefs::appearance, &AppPrefs::setAppearance, AppPrefs::FollowSystem, AppPrefs::Dark},
    {"listen/screenMode", &AppPrefs::screenMode, &AppPrefs::setScreenMode, 0, AppPrefs::ScreenOffBetweenCalls},
    {"listen/screenDelaySec", &AppPrefs::screenDelaySec, &AppPrefs::setScreenDelaySec, 30, 120},
    {"tuner/gainDb", &AppPrefs::gainDb, &AppPrefs::setGainDb, 30, 42},
    {"tuner/ppm", &AppPrefs::ppm, &AppPrefs::setPpm, 0, 5},
    {"tuner/bandwidthKhz", &AppPrefs::bandwidthKhz, &AppPrefs::setBandwidthKhz, 48, 24},
    {"explore/port", &AppPrefs::explorePort, &AppPrefs::setExplorePort, 1234, 80},
    {"search/port", &AppPrefs::searchPort, &AppPrefs::setSearchPort, 1234, 80},
    {"search/historyRows", &AppPrefs::searchHistoryRows, &AppPrefs::setSearchHistoryRows, 1000, 5000},
    {"search/historyDays", &AppPrefs::searchHistoryDays, &AppPrefs::setSearchHistoryDays, 0, 30},
    {"recording/limitMb", &AppPrefs::recordingLimitMb, &AppPrefs::setRecordingLimitMb, 1000, 2000},
    {"recording/analogMaxGapMs", &AppPrefs::analogMaxGapMs, &AppPrefs::setAnalogMaxGapMs, 200, 2000},
    {
        "recording/analogPrerollMs",
        &AppPrefs::analogPrerollMs,
        &AppPrefs::setAnalogPrerollMs,
        DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS,
        500,
    },
};

/* @p wide as a restored backup holds it (a JSON integer, a JSON number too big for one), or as the file reads back. */
QVariant
oversized_as(int form, qlonglong wide) {
    if (form == 0) {
        return QVariant(wide);
    }
    if (form == 1) {
        return QVariant(static_cast<double>(wide) * 1.0e10);
    }
    return QVariant(QString::number(wide));
}

void
test_prefs_past_int_range() {
    const qlonglong past = 1LL << 32;
    for (int form = 0; form < 3; form++) {
        QVariantMap incoming;
        for (const WideIntPref& pref : kWideIntPrefs) {
            incoming.insert(QLatin1String(pref.key), oversized_as(form, past + pref.low));
        }
        expect("a backup with oversized integers restores", AppPrefs::replacePortable(incoming));
        AppPrefs prefs;
        for (const WideIntPref& pref : kWideIntPrefs) {
            if ((prefs.*pref.get)() != pref.fallback) {
                DSD_FPRINTF(stderr, "FAIL: %s (form %d) read %d, not %d\n", pref.key, form, (prefs.*pref.get)(),
                            pref.fallback);
                g_failures++;
            }
        }
    }
    /* The setters compare with what is stored, read wide: writing the low bits is a change, so it lands. */
    AppPrefs prefs;
    QSettings stored = prefs_file();
    for (const WideIntPref& pref : kWideIntPrefs) {
        stored.setValue(QLatin1String(pref.key), past + pref.low);
        (prefs.*pref.set)(pref.low);
        if (stored.value(QLatin1String(pref.key)).toLongLong() != pref.low || (prefs.*pref.get)() != pref.low) {
            DSD_FPRINTF(stderr, "FAIL: %s: writing %d over its oversized value did not land\n", pref.key, pref.low);
            g_failures++;
        }
        stored.remove(QLatin1String(pref.key));
    }
}

/* Issue #574: the screen mode and its delay, which replaced the keep-awake switch.
 * The mode codes are a contract with the Android policy (ScreenPolicy.Mode). */
void
test_screen_policy_prefs() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString modeKey = QStringLiteral("listen/screenMode");
    const QString delayKey = QStringLiteral("listen/screenDelaySec");
    const QString legacyKey = QStringLiteral("listen/keepAwake");
    stored.remove(modeKey);
    stored.remove(delayKey);
    stored.remove(legacyKey);

    static_assert(AppPrefs::ScreenSystem == 0 && AppPrefs::ScreenAlwaysOn == 1 && AppPrefs::ScreenDimBetweenCalls == 2
                      && AppPrefs::ScreenOffBetweenCalls == 3,
                  "screen mode codes are a contract with ScreenPolicy.Mode");
    expect("screen mode is a registered enum", AppPrefs::staticMetaObject.indexOfEnumerator("ScreenMode") >= 0);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::screenPolicyChanged, &prefs, [&changes]() { ++changes; });
        expect("the keep-awake preference is gone", prefs.metaObject()->indexOfProperty("keepScreenAwake") == -1);
        expect("screen delay choices are the policy's",
               prefs.screenDelayChoices() == QVariantList({10, 30, 60, 120, 300}));
        expect("screen mode defaults to the system's", prefs.screenMode() == AppPrefs::ScreenSystem);
        expect("screen delay defaults to 30 s", prefs.screenDelaySec() == 30);

        /* Migration on read: an install that had the switch on keeps the screen on. */
        stored.setValue(legacyKey, true);
        expect("legacy keep-awake on reads as Always on", prefs.screenMode() == AppPrefs::ScreenAlwaysOn);
        stored.setValue(legacyKey, false);
        expect("legacy keep-awake off reads as System default", prefs.screenMode() == AppPrefs::ScreenSystem);
        stored.setValue(legacyKey, true);
        expect("migrating writes nothing", !stored.contains(modeKey));
        expect("migrating does not notify", changes == 0);

        /* Choosing what the migration already shows is not a change. */
        prefs.setScreenMode(AppPrefs::ScreenAlwaysOn);
        expect("choosing the migrated mode is not a change", changes == 0 && !stored.contains(modeKey));
        prefs.setScreenMode(AppPrefs::ScreenDimBetweenCalls);
        expect("a new mode reads back", prefs.screenMode() == AppPrefs::ScreenDimBetweenCalls);
        expect("a new mode notifies once", changes == 1);
        expect("a new mode lands on the new key", stored.value(modeKey).toInt() == AppPrefs::ScreenDimBetweenCalls);
        expect("the legacy key is left for a downgrade", stored.value(legacyKey).toBool());
        prefs.setScreenMode(AppPrefs::ScreenDimBetweenCalls);
        expect("a repeated mode does not notify", changes == 1);
        prefs.setScreenMode(9);
        expect("an out-of-range mode is written as System default",
               prefs.screenMode() == AppPrefs::ScreenSystem && stored.value(modeKey).toInt() == AppPrefs::ScreenSystem);
        expect("the out-of-range write notifies once", changes == 2);
        prefs.setScreenMode(AppPrefs::ScreenDimBetweenCalls);
        expect("the mode can be chosen again", changes == 3);

        prefs.setScreenDelaySec(120);
        expect("a listed delay is kept", prefs.screenDelaySec() == 120);
        expect("a new delay notifies once", changes == 4);
        prefs.setScreenDelaySec(120);
        expect("a repeated delay does not notify", changes == 4);
        prefs.setScreenDelaySec(45);
        expect("an off-list delay is written as 30 s",
               prefs.screenDelaySec() == 30 && stored.value(delayKey).toInt() == 30);
        expect("the off-list write notifies once", changes == 5);
        prefs.setScreenDelaySec(30);
        expect("re-choosing the corrected delay does not notify", changes == 5);
        prefs.setScreenDelaySec(120);
        expect("the delay can be chosen again", changes == 6);
    }
    {
        AppPrefs reloaded;
        expect("screen mode persists across instances", reloaded.screenMode() == AppPrefs::ScreenDimBetweenCalls);
        expect("screen delay persists across instances", reloaded.screenDelaySec() == 120);
        expect("the stored mode wins over the legacy key",
               stored.value(legacyKey).toBool() && reloaded.screenMode() != AppPrefs::ScreenAlwaysOn);

        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::screenPolicyChanged, &reloaded, [&changes]() { ++changes; });
        /* A damaged or hand-edited file reads as the defaults, never as a mode the
         * policy has no branch for. */
        stored.setValue(modeKey, 9);
        expect("an out-of-range stored mode reads as System default", reloaded.screenMode() == AppPrefs::ScreenSystem);
        stored.setValue(modeKey, QStringLiteral("abc"));
        expect("an unparsable stored mode reads as System default", reloaded.screenMode() == AppPrefs::ScreenSystem);
        stored.setValue(delayKey, 45);
        expect("an off-list stored delay reads as 30 s", reloaded.screenDelaySec() == 30);
        stored.setValue(delayKey, QStringLiteral("abc"));
        expect("an unparsable stored delay reads as 30 s", reloaded.screenDelaySec() == 30);
        expect("reading damaged values does not notify", changes == 0);

        /* The setters compare with what is stored, so the corrective write lands. */
        reloaded.setScreenMode(AppPrefs::ScreenSystem);
        expect("a corrective mode write replaces the damage",
               stored.value(modeKey).toString() == QStringLiteral("0") && changes == 1);
        reloaded.setScreenDelaySec(30);
        expect("a corrective delay write replaces the damage",
               stored.value(delayKey).toString() == QStringLiteral("30") && changes == 2);
    }
    stored.remove(modeKey);
    stored.remove(delayKey);
    stored.remove(legacyKey);
}

/* Issue #786: GPS roaming's switch (off by default) and its two distances, in km. Unset, a distance reads as the
 * default of the unit shown, so it follows the unit; a value offered in either unit is stored as picked and never
 * changes with the unit; anything else is refused, and a stored one reads as the default. */
void
test_roaming_prefs() {
    QSettings stored = prefs_file();
    const QString maxKey = QStringLiteral("roaming/maxDistanceKm");
    const QString marginKey = QStringLiteral("roaming/marginKm");
    const QString unitKey = QStringLiteral("ui/metricUnits");
    for (const QString& key : {maxKey, marginKey, QStringLiteral("roaming/enabled"), unitKey}) {
        stored.remove(key);
    }
    const auto close_to = [](double a, double b) { return std::fabs(a - b) < 1e-9; };
    constexpr double kMile = 1.609344;
    AppPrefs prefs;
    int changes = 0;
    QObject::connect(&prefs, &AppPrefs::roamingDistancesChanged, &prefs, [&changes]() { ++changes; });
    expect("roaming is off by default", !prefs.roamingEnabled());
    expect("unset, miles: 60 mi and 1 mi",
           close_to(prefs.roamingMaxDistanceKm(), 60 * kMile) && close_to(prefs.roamingMarginKm(), 1 * kMile));
    expect("the miles choices", prefs.roamingMaxDistanceChoices().size() == 4
                                    && close_to(prefs.roamingMaxDistanceChoices().at(2).toDouble(), 60 * kMile)
                                    && prefs.roamingMarginChoices().size() == 3
                                    && close_to(prefs.roamingMarginChoices().at(0).toDouble(), 0.5 * kMile));
    prefs.setMetricUnits(true);
    expect("a unit change is a distance change", changes == 1);
    expect("unset, metric: 100 km and 2 km",
           close_to(prefs.roamingMaxDistanceKm(), 100) && close_to(prefs.roamingMarginKm(), 2));
    expect("the km choices", prefs.roamingMaxDistanceChoices() == QVariantList({25.0, 50.0, 100.0, 200.0})
                                 && prefs.roamingMarginChoices() == QVariantList({1.0, 2.0, 5.0}));
    prefs.setRoamingMaxDistanceKm(100);
    expect("picking the default stores it", changes == 2 && stored.contains(maxKey));
    prefs.setMetricUnits(false);
    expect("a picked value stays when the unit changes", close_to(prefs.roamingMaxDistanceKm(), 100));
    prefs.setRoamingMaxDistanceKm(15 * kMile);
    expect("a miles choice is stored in km", close_to(stored.value(maxKey).toDouble(), 15 * kMile));
    prefs.setMetricUnits(true);
    expect("and kept in metric", close_to(prefs.roamingMaxDistanceKm(), 15 * kMile));
    const int before = changes;
    for (const double bad :
         {37.0, 0.0, -100.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
        prefs.setRoamingMaxDistanceKm(bad);
        prefs.setRoamingMarginKm(bad);
    }
    expect("a value no unit offers is refused without a write",
           changes == before && close_to(stored.value(maxKey).toDouble(), 15 * kMile) && !stored.contains(marginKey));
    prefs.setRoamingMarginKm(5);
    prefs.setRoamingMarginKm(5);
    expect("the same choice again is no change", changes == before + 1 && close_to(prefs.roamingMarginKm(), 5));
    for (const QVariant& damaged : {QVariant(37.0), QVariant(QStringLiteral("far")), QVariant(-1)}) {
        stored.setValue(maxKey, damaged);
        expect("a stored value no unit offers reads as the default", close_to(prefs.roamingMaxDistanceKm(), 100));
    }
    prefs.setRoamingEnabled(true);
    expect("the switch persists",
           AppPrefs().roamingEnabled() && stored.value(QStringLiteral("roaming/enabled")).toBool());
    for (const QString& key : {maxKey, marginKey, QStringLiteral("roaming/enabled"), unitKey}) {
        stored.remove(key);
    }
}

/* Issue #800 (spec 4.8): the map's prefs. Defaults, the values each refuses, damaged stored values, and the view's
 * write held in memory until it goes to the file. */
void
test_map_prefs() {
    clear_prefs_file();
    // Taken now: a settings object going writes the file, so the check below must not make one.
    const QString iniPath = prefs_file().fileName();
    const auto view = [](double lat, double lon, double zoom) {
        return QVariantMap{
            {QStringLiteral("latitude"), lat}, {QStringLiteral("longitude"), lon}, {QStringLiteral("zoom"), zoom}};
    };
    const auto close_to = [](const QVariantMap& got, const QVariantMap& want) {
        for (const char* key : {"latitude", "longitude", "zoom"}) {
            if (!got.contains(QLatin1String(key))
                || std::fabs(got.value(QLatin1String(key)).toDouble() - want.value(QLatin1String(key)).toDouble())
                       > 1e-6) {
                return false;
            }
        }
        return got.size() == 3;
    };
    {
        AppPrefs prefs;
        expect("map: tiles start off", !prefs.mapTilesEnabled());
        expect("map: the OpenStreetMap template by default",
               prefs.mapTileUrl() == QStringLiteral("https://tile.openstreetmap.org/{z}/{x}/{y}.png"));
        expect("map: the OpenStreetMap attribution by default",
               prefs.mapTileAttribution() == QStringLiteral("\u00A9 OpenStreetMap contributors"));
        expect("map: every age by default", prefs.mapAgeFilter() == 0);
        expect("map: no view saved", prefs.mapViewport().isEmpty());

        int tiles = 0;
        int ages = 0;
        int views = 0;
        QObject::connect(&prefs, &AppPrefs::mapTilesChanged, &prefs, [&tiles]() { ++tiles; });
        QObject::connect(&prefs, &AppPrefs::mapAgeFilterChanged, &prefs, [&ages]() { ++ages; });
        QObject::connect(&prefs, &AppPrefs::mapViewportChanged, &prefs, [&views]() { ++views; });
        prefs.setMapTileUrl(QStringLiteral("https://tiles.example.org/{z}/{x}/{y}.png"));
        prefs.setMapTileUrl(QStringLiteral("https://tiles.example.org/{z}/{x}/{y}.png"));
        expect("map: a template is kept, once", tiles == 1 && prefs.mapTileUrl().contains("tiles.example.org"));
        prefs.setMapTileUrl(QString());
        expect("map: empty text brings the default back", tiles == 2
                                                              && !prefs_file().contains(QStringLiteral("map/tileUrl"))
                                                              && prefs.mapTileUrl().contains("tile.openstreetmap.org"));
        prefs.setMapTileAttribution(QStringLiteral("Example tiles"));
        prefs.setMapTileAttribution(QString());
        expect("map: an attribution, then the default again",
               tiles == 4 && prefs.mapTileAttribution().contains("OpenStreetMap"));
        for (const int bad : {60, -1, 7200, 1}) {
            prefs.setMapAgeFilter(bad);
        }
        expect("map: an age no pill offers is refused", ages == 0 && !prefs_file().contains("map/ageFilter"));
        prefs.setMapAgeFilter(3600);
        prefs.setMapAgeFilter(3600);
        expect("map: an offered age is kept, once", ages == 1 && prefs.mapAgeFilter() == 3600);
        prefs.setMapAgeFilter(0);
        expect("map: and all again", ages == 2 && prefs.mapAgeFilter() == 0);

        constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
        constexpr double kInf = std::numeric_limits<double>::infinity();
        for (const QVariantMap& bad : {view(86.0, 0, 3), view(-86.0, 0, 3), view(10, 181, 3), view(10, -180.5, 3),
                                       view(10, 20, -0.5), view(10, 20, 19.5), view(kNan, 20, 3), view(10, kInf, 3),
                                       view(10, 20, kNan), QVariantMap{{QStringLiteral("latitude"), 10.0}},
                                       QVariantMap{{QStringLiteral("latitude"), QStringLiteral("north")},
                                                   {QStringLiteral("longitude"), 20.0},
                                                   {QStringLiteral("zoom"), 3.0}}}) {
            prefs.setMapViewport(bad);
        }
        expect("map: a view off the map, or not a view, is refused", views == 0 && prefs.mapViewport().isEmpty());
        prefs.setMapViewport(view(22.5, 45.0, 12.25));
        expect("map: a view reads back at once", views == 1 && close_to(prefs.mapViewport(), view(22.5, 45.0, 12.25)));
        expect("map: and waits before it is written", !prefs_file().contains(QStringLiteral("map/viewport")));
        prefs.setMapViewport(view(22.5, 45.0, 12.25));
        expect("map: the same view again is no change", views == 1);
        prefs.setMapViewport(view(10.0, 20.0, 4.0));
        expect("map: the newest view wins", views == 2 && close_to(prefs.mapViewport(), view(10.0, 20.0, 4.0)));
        // Up to 5 s for the 1 s timer, so a slowed sanitizer run does not flake.
        for (int i = 0; i < 100 && !prefs_file().contains(QStringLiteral("map/viewport")); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            QCoreApplication::processEvents();
        }
        expect("map: a second later the view is in the file", prefs_file().contains(QStringLiteral("map/viewport")));
        prefs.setMapViewport(view(-30.0, -60.0, 8.0));
        prefs.onApplicationStateChanged(Qt::ApplicationActive);
        expect("map: staying in the foreground writes nothing yet",
               !close_to(AppPrefs().mapViewport(), view(-30.0, -60.0, 8.0)));
        prefs.onApplicationStateChanged(Qt::ApplicationSuspended);
        {
            // On disk at once, with no event to come: a suspended app may get none.
            QFile ini(iniPath);
            expect("map: the settings file opens", ini.open(QIODevice::ReadOnly));
            expect("map: leaving the foreground writes the held view to the file",
                   ini.readAll().contains("-300000000"));
        }
        expect("map: and a restart reads it", close_to(AppPrefs().mapViewport(), view(-30.0, -60.0, 8.0)));
        // The edges of the map are views too: the projection's latitude limit, the antimeridian, both zoom ends.
        prefs.setMapViewport(view(85.05112877980659, 180.0, 19.0));
        expect("map: the north-east edge at the closest zoom",
               close_to(prefs.mapViewport(), view(85.0511287, 180.0, 19.0)));
        prefs.setMapViewport(view(-85.05112877980659, -180.0, 0.0));
        expect("map: the south-west edge at the widest zoom",
               close_to(prefs.mapViewport(), view(-85.0511287, -180.0, 0.0)));
        prefs.setMapTilesEnabled(true);
        prefs.setMapViewport(view(22.5, 45.0, 12.25));
    }
    {
        const AppPrefs reloaded;
        expect("map: the switch persists", reloaded.mapTilesEnabled());
        expect("map: a view held when the app closes is written then",
               close_to(reloaded.mapViewport(), view(22.5, 45.0, 12.25)));
    }
    {
        AppPrefs prefs;
        prefs.setMapViewport({});
    }
    expect("map: {} removes the saved view", !prefs_file().contains(QStringLiteral("map/viewport")));

    // What another build or a hand edit leaves reads as no view, or as the default.
    QSettings stored = prefs_file();
    for (const QVariant& damaged : {QVariant(QStringLiteral("{\"latE7\":1}")), QVariant(QStringLiteral("not json")),
                                    QVariant(QStringLiteral("{\"latE7\":900000000,\"lonE7\":0,\"zoomE3\":3000}")),
                                    QVariant(QStringLiteral("{\"latE7\":1.5,\"lonE7\":0,\"zoomE3\":3000}")),
                                    QVariant(QStringLiteral("{\"latE7\":0,\"lonE7\":0,\"zoomE3\":20000}")),
                                    QVariant(QStringList{QStringLiteral("{\"latE7\":0"), QStringLiteral("\"lonE7\":0"),
                                                         QStringLiteral("\"zoomE3\":3000}")})}) {
        stored.setValue(QStringLiteral("map/viewport"), damaged);
        expect("map: a damaged view reads as none", AppPrefs().mapViewport().isEmpty());
    }
    stored.setValue(QStringLiteral("map/viewport"),
                    QStringLiteral("{\"latE7\":225000000,\"lonE7\":-450000000,\"zoomE3\":3500}"));
    expect("map: a stored view reads in degrees", close_to(AppPrefs().mapViewport(), view(22.5, -45.0, 3.5)));
    stored.setValue(QStringLiteral("map/ageFilter"), QStringLiteral("soon"));
    expect("map: an age that is no number reads as all", AppPrefs().mapAgeFilter() == 0);
    stored.setValue(QStringLiteral("map/ageFilter"), 120);
    expect("map: an age no pill offers reads as all", AppPrefs().mapAgeFilter() == 0);
    // PR2 r2: the tile opt-in turns on only for a value that means true. A hand-edited "off" (which QVariant::toBool()
    // reads as true), "on", a list or junk reads as off, so opening the map sends nothing.
    for (const QVariant& notYes :
         {QVariant(QStringLiteral("off")), QVariant(QStringLiteral("on")), QVariant(QStringLiteral("yes")),
          QVariant(QStringLiteral("2")), QVariant(QStringList{QStringLiteral("true"), QStringLiteral("true")}),
          QVariant(QString())}) {
        stored.setValue(QStringLiteral("map/tilesEnabled"), notYes);
        expect(qPrintable(QStringLiteral("map: tiles stay off for a stored ") + notYes.toString()),
               !AppPrefs().mapTilesEnabled());
    }
    for (const QVariant& yes : {QVariant(true), QVariant(QStringLiteral("true")), QVariant(QStringLiteral("TRUE")),
                                QVariant(QStringLiteral("1")), QVariant(1)}) {
        stored.setValue(QStringLiteral("map/tilesEnabled"), yes);
        expect(qPrintable(QStringLiteral("map: tiles are on for a stored ") + yes.toString()),
               AppPrefs().mapTilesEnabled());
    }
    // The same rule for every stored switch: junk reads as the switch's default, never as on.
    stored.setValue(QStringLiteral("listen/background"), QStringLiteral("nope"));
    expect("prefs: a garbled switch reads as its default (on)", AppPrefs().backgroundListening());
    stored.setValue(QStringLiteral("listen/background"), QStringLiteral("false"));
    expect("prefs: a stored false is false", !AppPrefs().backgroundListening());
    stored.setValue(QStringLiteral("roaming/enabled"), QStringLiteral("off"));
    expect("prefs: a garbled opt-in reads as its default (off)", !AppPrefs().roamingEnabled());
    stored.setValue(QStringLiteral("recording/recordCalls"), QStringLiteral("off"));
    expect("prefs: and so does call recording's", !AppPrefs().recordCalls());
    clear_prefs_file();
}

/* The saved-systems sort last chosen, one of five ids, "added" for anything else. */
void
test_systems_sort_pref() {
    QSettings stored = prefs_file();
    const QString key = QStringLiteral("listen/systemsSort");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::systemsSortChanged, &prefs, [&changes]() { ++changes; });
        expect("the sort defaults to the order added", prefs.systemsSort() == QStringLiteral("added"));
        prefs.setSystemsSort(QStringLiteral("added"));
        expect("choosing the default on a fresh install is not a change", changes == 0 && !stored.contains(key));
        int want = 0;
        for (const char* id : {"name", "place", "nearest", "recent", "added"}) {
            const QString sort = QLatin1String(id);
            prefs.setSystemsSort(sort);
            ++want;
            expect(qPrintable(QStringLiteral("%1 reads back and is stored").arg(sort)),
                   prefs.systemsSort() == sort && stored.value(key).toString() == sort);
            expect(qPrintable(QStringLiteral("%1 notifies once").arg(sort)), changes == want);
            prefs.setSystemsSort(sort);
            expect(qPrintable(QStringLiteral("%1 again does not notify").arg(sort)), changes == want);
        }
        prefs.setSystemsSort(QStringLiteral("name"));
        ++want;
        for (const char* text : {"bogus", "", "Name"}) {
            prefs.setSystemsSort(QLatin1String(text));
            expect(qPrintable(QStringLiteral("\"%1\" is refused without a write").arg(QLatin1String(text))),
                   changes == want && stored.value(key).toString() == QStringLiteral("name")
                       && prefs.systemsSort() == QStringLiteral("name"));
        }
    }
    {
        AppPrefs reloaded;
        expect("the sort persists across instances", reloaded.systemsSort() == QStringLiteral("name"));
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::systemsSortChanged, &reloaded, [&changes]() { ++changes; });
        const QVariant damaged[] = {QStringLiteral("bogus"), QStringLiteral("Name"), 2,
                                    QStringList{QStringLiteral("name"), QStringLiteral("place")}};
        for (const QVariant& value : damaged) {
            stored.setValue(key, value);
            expect("a stored unknown value reads as the order added",
                   reloaded.systemsSort() == QStringLiteral("added"));
            expect("reading a stored unknown value writes nothing and does not notify",
                   changes == 0 && stored.value(key) == value);
        }
        stored.setValue(key, QStringLiteral("bogus"));
        reloaded.setSystemsSort(QStringLiteral("added"));
        expect("choosing the default over the damage writes it",
               stored.value(key).toString() == QStringLiteral("added") && changes == 1);
    }
    stored.remove(key);
}

/* Issue #901: compact view, a device-local switch that is off until chosen. */
void
test_compact_view_pref() {
    QSettings stored = prefs_file();
    const QString key = QStringLiteral("ui/compactView");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::compactViewChanged, &prefs, [&changes]() { ++changes; });
        expect("compact view defaults off", !prefs.compactView());
        prefs.setCompactView(false);
        expect("choosing off on a fresh install is not a change", changes == 0 && !stored.contains(key));
        prefs.setCompactView(true);
        expect("compact view on reads back and is stored",
               prefs.compactView() && stored.value(key).toBool() && changes == 1);
        prefs.setCompactView(true);
        expect("compact view on again does not notify", changes == 1);
        prefs.setCompactView(false);
        expect("compact view off reads back and is stored",
               !prefs.compactView() && stored.contains(key) && !stored.value(key).toBool() && changes == 2);
        prefs.setCompactView(true);
        expect("compact view on once more notifies", changes == 3);
    }
    {
        AppPrefs reloaded;
        expect("compact view persists across instances", reloaded.compactView());
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::compactViewChanged, &reloaded, [&changes]() { ++changes; });
        stored.setValue(key, QStringLiteral("off"));
        expect("a garbled stored value reads as off", !reloaded.compactView());
        reloaded.setCompactView(true);
        expect("choosing on over the damage writes it", stored.value(key).toBool() && changes == 1);
    }
    stored.remove(key);
}

/* Issue #924 (gate r3 R21): the app receiver, stored whole as one JSON object text, `receiver/choice`. As saved while
   absent; a whole valid choice stored in one write, each kind's fields kept apart in it; anything stored that is no
   object, or holds a field of the wrong type or that fails its rule, reads as damaged, never as any receiver. The
   accepted session's receiver is its own device-local JSON object. */
void
test_app_receiver_pref() {
    QSettings stored = prefs_file();
    stored.remove(QStringLiteral("receiver/choice"));
    stored.remove(QStringLiteral("listen/acceptedStartReceiver"));
    {
        AppPrefs prefs;
        const QVariantMap fresh = prefs.appReceiver();
        expect("the app receiver starts As saved",
               fresh.value("kind").toString().isEmpty() && !fresh.value("damaged").toBool()
                   && fresh.value("port").toInt() == 1234 && fresh.value("airspy").toMap().isEmpty());
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::appReceiverChanged, &prefs, [&changes]() { ++changes; });
        expect("an unknown kind is refused", !prefs.setAppReceiver({{"kind", "soapy"}}) && changes == 0
                                                 && !stored.contains(QStringLiteral("receiver/choice")));
        expect("an endpoint the rule refuses is refused",
               !prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "10.0.2.2:1234"}, {"port", 1234}})
                   && !stored.contains(QStringLiteral("receiver/choice")));
        expect("its error names the host",
               prefs.appReceiverError({{"kind", "rtltcp"}, {"host", "my host"}, {"port", 1234}})
                   == QStringLiteral("Enter a host name or IPv4 address."));
        expect("a port of 1e3 names the port",
               prefs.appReceiverError({{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", "1e3"}})
                   == QStringLiteral("Enter a port from 1 to 65535."));
        expect("an Airspy serial of 0x... is refused",
               !prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap{{"serial", "0x1234"}}}}));
        expect("an RTL serial no spec carries is refused",
               !prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "A:B"}}));
        expect("nothing refused notified", changes == 0);

        expect("a usb choice is stored", prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000102"}}));
        QVariantMap now = prefs.appReceiver();
        expect("it reads back", now.value("kind") == QStringLiteral("usb")
                                    && now.value("rtlSerial") == QStringLiteral("00000102") && changes == 1);
        expect("storing it again does not notify",
               prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000102"}}) && changes == 1);
        expect("an rtl_tcp choice is stored, the host trimmed",
               prefs.setAppReceiver(
                   {{"kind", "rtltcp"}, {"rtlSerial", "ignored"}, {"host", " 192.168.1.5 "}, {"port", "1235"}}));
        now = prefs.appReceiver();
        expect("the rtl_tcp fields read back, the usb serial kept",
               now.value("kind") == QStringLiteral("rtltcp") && now.value("host") == QStringLiteral("192.168.1.5")
                   && now.value("port").toInt() == 1235 && now.value("rtlSerial") == QStringLiteral("00000102"));
        const QVariantMap airspy{{"serial", "3A2B4C5D6E7F8091"}, {"bias_tee", "on"},      {"gain_mode", "Linearity"},
                                 {"linearity_gain", 12},         {"sample_rate", "auto"}, {"actual_rate", 3000000}};
        expect("an Airspy choice is stored", prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", airspy}}));
        expect("the whole choice is one compact JSON object, the Airspy settings canonical, known keys only",
               stored.value(QStringLiteral("receiver/choice")).toString()
                   == QStringLiteral(R"({"airspy":{"bias_tee":"1","gain_mode":"linearity","linearity_gain":"12",)"
                                     R"("sample_rate":"0","serial":"3A2B4C5D6E7F8091"},"host":"192.168.1.5",)"
                                     R"("kind":"airspy","port":1235,"rtlSerial":"00000102"})"));
        now = prefs.appReceiver();
        expect("the Airspy choice reads back with the other kinds' fields kept",
               now.value("kind") == QStringLiteral("airspy")
                   && now.value("airspy").toMap().value("serial") == QStringLiteral("3A2B4C5D6E7F8091")
                   && now.value("host") == QStringLiteral("192.168.1.5")
                   && now.value("rtlSerial") == QStringLiteral("00000102") && !now.value("damaged").toBool());
        expect("As saved is stored as an empty kind, the fields kept",
               prefs.setAppReceiver({{"kind", ""}})
                   && stored.value(QStringLiteral("receiver/choice")).toString().contains(R"("kind":"")")
                   && prefs.appReceiver().value("host") == QStringLiteral("192.168.1.5"));
        prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", airspy}});
        const QVariantMap accepted{{"kind", "usb"}, {"rtlSerial", "B"}};
        prefs.setAcceptedStartReceiver(accepted);
        expect("the accepted receiver reads back", prefs.acceptedStartReceiver() == accepted);
    }
    {
        AppPrefs reloaded;
        expect("the app receiver persists", reloaded.appReceiver().value("kind") == QStringLiteral("airspy")
                                                && !reloaded.appReceiver().value("damaged").toBool());
        expect("the accepted receiver persists",
               reloaded.acceptedStartReceiver().value("rtlSerial") == QStringLiteral("B"));
        expect("the receiver is one portable key, the accepted receiver device-local",
               AppPrefs::portableKeys().contains(QStringLiteral("receiver/choice"))
                   && !AppPrefs::portableKeys().contains(QStringLiteral("receiver/kind"))
                   && !AppPrefs::portableKeys().contains(QStringLiteral("listen/acceptedStartReceiver")));

        const struct {
            QVariant value;
            bool damaged = false;
            const char* what = nullptr;
        } cases[] = {
            {QStringLiteral(R"({"kind":"airspy","airspy":{"serial":)"), true, "truncated JSON"},
            {QString(), true, "an empty text"},
            {QStringLiteral("[1]"), true, "an array"},
            {QStringLiteral(R"({"kind":"airspy","airspy":{"serial":"0x12"}})"), true, "an Airspy serial no Airspy has"},
            {QStringLiteral(R"({"kind":"airspy","airspy":{"serial":{}}})"), true, "a serial object"},
            {QStringLiteral(R"({"kind":"airspy","airspy":{"serial":1234}})"), true, "a serial number"},
            {QStringLiteral(R"({"kind":"airspy","airspy":{"lna_gain":"99"}})"), true, "a gain the engine refuses"},
            {QStringLiteral(R"({"kind":"airspy","airspy":{"lna_gain":7}})"), true, "a gain number"},
            {QStringLiteral(R"({"kind":"airspy","airspy":"{}"})"), true, "Airspy settings as text"},
            {QStringLiteral(R"({"kind":"usb","rtlSerial":55})"), true, "a serial number (H2)"},
            {QStringLiteral(R"({"kind":"usb","rtlSerial":{}})"), true, "an RTL serial object"},
            {QStringLiteral(R"({"kind":"usb","rtlSerial":""})"), false, "an empty RTL serial: any dongle"},
            {QStringLiteral(R"({"kind":"usb"})"), false, "no RTL serial: any dongle"},
            {QStringLiteral(R"({"kind":"rtltcp","host":"10.0.2.2","port":"1234"})"), true, "a port as text"},
            {QStringLiteral(R"({"kind":"rtltcp","host":"10.0.2.2","port":1234.5})"), true, "a fractional port"},
            {QStringLiteral(R"({"kind":"rtltcp","host":"10.0.2.2","port":true})"), true, "a port true"},
            {QStringLiteral(R"({"kind":"rtltcp","host":"10.0.2.2"})"), false, "no port: rtl_tcp's 1234"},
            {QStringLiteral(R"({"kind":"rtltcp","port":1234})"), true, "no host"},
            {QStringLiteral(R"({"kind":"soapy"})"), true, "an unknown kind"},
            {QStringLiteral(R"({"kind":7})"), true, "a kind number"},
            {QStringLiteral(R"({"kind":"","port":"x"})"), true, "As saved with a malformed field (H3)"},
            {QStringLiteral(R"({"kind":"","port":1235})"), false, "As saved with a valid field"},
            {QVariant(QVariantMap{{QStringLiteral("kind"), QStringLiteral("usb")}}), true, "a map, not text"},
            {QVariant(QByteArray(R"({"kind":"usb"})")), true, "bytes of valid JSON (K1)"},
            {QVariant(QStringList{QStringLiteral(R"({"kind":"usb")"), QStringLiteral(R"("rtlSerial":""})")}), true,
             "a list the ini backend split"},
            {QVariant(), true, "@Invalid()"},
            // Gate r5 L5: a stored choice names its kind; one that names none is no choice.
            {QStringLiteral(R"({"rtlSerial":"A"})"), true, "a choice without a kind"},
            {QStringLiteral("{}"), true, "an empty object"},
            {QStringLiteral(R"({"kind":""})"), false, "As saved, named"},
        };

        for (const auto& c : cases) {
            stored.setValue(QStringLiteral("receiver/choice"), c.value);
            expect(qPrintable(QStringLiteral("%1 %2").arg(QLatin1String(c.what),
                                                          c.damaged ? QStringLiteral("reads as damaged")
                                                                    : QStringLiteral("is a working choice"))),
                   reloaded.appReceiver().value("damaged").toBool() == c.damaged);
        }
        stored.remove(QStringLiteral("receiver/choice"));
        expect("absent is As saved", !reloaded.appReceiver().value("damaged").toBool()
                                         && reloaded.appReceiver().value("kind").toString().isEmpty());
        stored.setValue(QStringLiteral("receiver/choice"),
                        QStringLiteral(R"({"kind":"usb","rtlSerial":55,"host":"x y"})"));
        expect("a new choice over a damaged one drops its malformed fields and works",
               reloaded.setAppReceiver({{"kind", "airspy"}}) && !reloaded.appReceiver().value("damaged").toBool()
                   && !stored.value(QStringLiteral("receiver/choice")).toString().contains(QStringLiteral("55")));
        expect("a choice carrying a serial that is no text is not stored",
               !reloaded.setAppReceiver({{"kind", "usb"}, {"rtlSerial", QVariantMap()}}));
        stored.setValue(QStringLiteral("listen/acceptedStartReceiver"), QStringLiteral("[1]"));
        expect("an accepted receiver that is no object reads as none", reloaded.acceptedStartReceiver().isEmpty());
        reloaded.setAcceptedStartReceiver({});
        expect("clearing the accepted receiver removes it", !stored.contains("listen/acceptedStartReceiver"));
    }
    stored.remove(QStringLiteral("receiver/choice"));
    stored.remove(QStringLiteral("listen/acceptedStartReceiver"));
}

/* Gate r5 L2 (r5t): a receiver choice and the RTL bias tee it powers go to the file in one checked write. Stored, both
   are on the file when the call returns; one the file cannot take is not reported stored: neither changes, in this
   process or on the file (its bytes, which a sync once the file takes writes again are the same), nothing notifies,
   and a write once the file takes it again works. */
void
test_app_receiver_write_failure() {
    QSettings stored = prefs_file();
    stored.remove(QStringLiteral("receiver/choice"));
    stored.remove(QStringLiteral("tuner/biasTee"));
    stored.sync();
    const QString path = stored.fileName();
    AppPrefs prefs;
    expect("a usb choice is stored with its bias tee",
           prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000102"}}, true) && prefs.biasTee());
    const QByteArray before = raw(path);
    expect("both are on the file when it returns",
           before.contains("biasTee=true") && before.contains("00000102") && before.contains("usb"));
    int changes = 0;
    QObject::connect(&prefs, &AppPrefs::appReceiverChanged, &prefs, [&changes]() { ++changes; });
    QObject::connect(&prefs, &AppPrefs::biasTeeChanged, &prefs, [&changes]() { ++changes; });
    DsdTestDeniedAccess fileLock(path, DsdTestDeniedAccess::Access::Write);
    DsdTestDeniedAccess folderLock(QFileInfo(path).absolutePath(), DsdTestDeniedAccess::Access::Write);
    expect("lock: the file and its folder", fileLock.applied() && folderLock.applied());
    if (QFile(path).open(QIODevice::ReadWrite)) {
        DSD_FPRINTF(stderr, "note: a privileged user, the unwritable settings case is skipped\n");
        return;
    }
    const bool saved = prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", 1234}}, false);
    const QString kindAfter = prefs.appReceiver().value("kind").toString();
    const bool teeAfter = prefs.biasTee();
    const QByteArray locked = raw(path);
    expect("unlock", folderLock.restore() && fileLock.restore());
    expect("a write the file cannot take is refused", !saved && changes == 0);
    expect("neither changes in this process", kindAfter == QStringLiteral("usb") && teeAfter);
    stored.sync();
    expect("nor on the file, before or after a sync that can write", locked == before && raw(path) == before);
    expect("a write the file takes works",
           prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", 1234}}, false) && changes == 2
               && prefs.appReceiver().value("kind") == QStringLiteral("rtltcp") && !prefs.biasTee()
               && raw(path).contains("biasTee=false"));
    expect("no tee given leaves it", prefs.setAppReceiver({{"kind", "airspy"}}) && !prefs.biasTee() && changes == 3);
    stored.remove(QStringLiteral("receiver/choice"));
    stored.remove(QStringLiteral("tuner/biasTee"));
}

/* Issue #646: the Listen tab last chosen, one of three ids, Systems for anything else. */
void
test_listen_section_pref() {
    QSettings stored = prefs_file();
    const QString key = QStringLiteral("listen/section");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::listenSectionChanged, &prefs, [&changes]() { ++changes; });
        expect("Listen opens on Systems by default", prefs.listenSection() == QStringLiteral("systems"));
        prefs.setListenSection(QStringLiteral("systems"));
        expect("choosing the default on a fresh install is not a change", changes == 0 && !stored.contains(key));
        int want = 0;
        for (const char* id : {"scanLists", "explore", "systems"}) {
            const QString section = QLatin1String(id);
            prefs.setListenSection(section);
            ++want;
            expect(qPrintable(QStringLiteral("%1 reads back and is stored").arg(section)),
                   prefs.listenSection() == section && stored.value(key).toString() == section);
            expect(qPrintable(QStringLiteral("%1 notifies once").arg(section)), changes == want);
            prefs.setListenSection(section);
            expect(qPrintable(QStringLiteral("%1 again does not notify").arg(section)), changes == want);
        }
        prefs.setListenSection(QStringLiteral("explore"));
        ++want;
        for (const char* text : {"bogus", "", "Systems"}) {
            prefs.setListenSection(QLatin1String(text));
            expect(qPrintable(QStringLiteral("\"%1\" is refused without a write").arg(QLatin1String(text))),
                   changes == want && stored.value(key).toString() == QStringLiteral("explore")
                       && prefs.listenSection() == QStringLiteral("explore"));
        }
    }
    {
        AppPrefs reloaded;
        expect("the Listen tab persists across instances", reloaded.listenSection() == QStringLiteral("explore"));
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::listenSectionChanged, &reloaded, [&changes]() { ++changes; });

        // A downgrade, a hand edit or a newer build's id reads as Systems, never as a tab this build lacks.
        struct Damage {
            const char* tag;
            QVariant value;
        };

        const Damage damaged[] = {
            {"unknown id", QStringLiteral("bogus")},
            {"miscased id", QStringLiteral("Explore")},
            {"number", 2},
            {"list", QStringList{QStringLiteral("explore"), QStringLiteral("systems")}},
        };
        for (const Damage& damage : damaged) {
            stored.setValue(key, damage.value);
            const QString tag = QLatin1String(damage.tag);
            expect(qPrintable(QStringLiteral("a stored %1 reads as Systems").arg(tag)),
                   reloaded.listenSection() == QStringLiteral("systems"));
            expect(qPrintable(QStringLiteral("reading a stored %1 writes nothing and does not notify").arg(tag)),
                   changes == 0 && stored.value(key) == damage.value);
        }
        stored.setValue(key, QStringLiteral("bogus"));
        // The setter compares with what is stored, so the corrective write lands.
        reloaded.setListenSection(QStringLiteral("systems"));
        expect("choosing Systems over the damage writes it",
               stored.value(key).toString() == QStringLiteral("systems") && changes == 1);
    }
    stored.remove(key);
}

bool
seconds_equal(double a, double b) {
    return std::fabs(a - b) < 1e-9;
}

/* A voice hang time stored as text that is no number (a hand edit, or a backup, which passes a known key's scalar
 * through) reads as the 2 s default, not as 0 s, and choosing 0 s over it is a change, so the write lands. */
void
test_hangtime_unreadable_value() {
    QSettings stored = prefs_file();
    const QString key = QStringLiteral("decode/hangtimeSec");
    stored.setValue(key, QStringLiteral("2s"));
    AppPrefs prefs;
    int changes = 0;
    QObject::connect(&prefs, &AppPrefs::hangtimeSecChanged, &prefs, [&changes]() { ++changes; });
    expect("an unreadable stored hang time reads as the default", seconds_equal(prefs.hangtimeSec(), 2.0));
    expect("reading it writes nothing and does not notify",
           stored.value(key).toString() == QStringLiteral("2s") && changes == 0);
    prefs.setHangtimeSec(0.0);
    expect("choosing 0 s over it writes 0 s",
           seconds_equal(stored.value(key).toDouble(), 0.0) && stored.value(key).toString() != QStringLiteral("2s"));
    expect("and reads 0 s", seconds_equal(prefs.hangtimeSec(), 0.0));
    expect("the corrective write notifies once", changes == 1);
    prefs.setHangtimeSec(0.0);
    expect("a repeated 0 s does not notify", changes == 1);
    stored.remove(key);
}

/* Saved-system migration warnings so far. The log tap is installed once and never replaced, so what it counts into
 * must live as long as the process. */
int g_migration_warnings = 0;

void
count_migration_warnings() {
    dsd_neo_log_set_tap(
        [](dsd_neo_log_level_t level, const char* text, void*) {
            if (level == LOG_LEVEL_WARN && QString::fromUtf8(text).contains("migration could not be persisted")) {
                ++g_migration_warnings;
            }
        },
        nullptr);
}

void
test_migration_write_failure() {
    const QString store = QStringLiteral("saved_systems.json");
    expect("legacy fixture saved", json_store_save_array(store, QJsonArray{QJsonObject{{"name", "legacy"}}}));
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    DsdTestDeniedAccess readOnly(directory, DsdTestDeniedAccess::Access::Write);
    expect("migration directory made read only", readOnly.applied());
    count_migration_warnings();
    const int before = g_migration_warnings;
    SavedSystemsModel model;
    expect("migration warns once when write fails", g_migration_warnings - before == 1);
    expect("failed migration keeps readable row", model.count() == 1);
    expect("migration permissions restored", readOnly.restore());
}

void
test_foundation_persistence() {
    const QString store = QStringLiteral("saved_systems.json");
    json_store_save_array(store, QJsonArray{QJsonObject{{QStringLiteral("name"), QStringLiteral("legacy")}}});
    SavedSystemsModel legacy;
    const QString uid = legacy.get(0).value(QStringLiteral("uid")).toString();
    expect("legacy gets a UUID", !QUuid(uid).isNull());
    SavedSystemsModel migrated;
    expect("migration persists without an edit", migrated.get(0).value(QStringLiteral("uid")).toString() == uid);
    expect("UID lookup finds row", migrated.rowForUid(uid) == 0);
    expect("unknown UID never selects a row",
           migrated.rowForUid(QString()) == -1 && migrated.getByUid("missing").isEmpty());
    QVariantMap fields{{"encKeyType", "rc4"}, {"encKeyValue", "0011223344"},
                       {"encForceKey", 2},    {"rrSid", 123},
                       {"rrSiteId", 456},     {"siteName", "North"},
                       {"siteLat", 42.5},     {"siteLon", -87.5},
                       {"hasSitePos", true},  {"avoidSite", true}};
    migrated.update(0, fields);
    SavedSystemsModel reloaded;
    expect("get map hides key", !reloaded.get(0).contains("encKeyValue"));
    expect("UID map hides key", !reloaded.getByUid(uid).contains("encKeyValue"));
    expect("model roles hide key", !reloaded.roleNames().values().contains("encKeyValue"));
    for (auto it = fields.cbegin(); it != fields.cend(); ++it) {
        expect("optional field survives reload", (it.key() == "encKeyValue" ? QVariant(reloaded.keyValueForUid(uid))
                                                                            : reloaded.getByUid(uid).value(it.key()))
                                                     == it.value());
    }
    reloaded.add(reloaded.get(0));
    expect("copy gets a distinct identity", reloaded.get(1).value("uid") != uid);
    reloaded.remove(0);
    expect("deleted UID cannot address a shifted row", reloaded.rowForUid(uid) == -1);

    AppPrefs prefs;
    for (const char* property : {"lastLat", "lastLon", "lastFixAt"}) {
        expect("location properties require atomic fix publication",
               !prefs.metaObject()->property(prefs.metaObject()->indexOfProperty(property)).isWritable());
    }
    expect("attach defaults off", !prefs.autoStartOnAttach());
    prefs.setAutoStartOnAttach(true);
    prefs.setLastStartedKind("saved");
    prefs.setLastStartedUid(uid);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool coherentFix = false;
    const auto connection = QObject::connect(&prefs, &AppPrefs::locationChanged, &prefs, [&]() {
        coherentFix = prefs.lastLat() == 42.5 && prefs.lastLon() == -87.5 && prefs.lastFixAt() == now;
    });
    prefs.setLocationFix(42.5, -87.5, now, 125);
    expect("fix accuracy retained", prefs.lastAccuracyM() == 125);
    {
        dsd_qt::AppPrefs restored;
        expect("fix accuracy survives reload", restored.lastAccuracyM() == 125);
    }
    expect("fix notification sees all coordinates and timestamp", coherentFix);
    QObject::disconnect(connection);
    AppPrefs fresh;
    expect("attach and session prefs persist",
           fresh.autoStartOnAttach() && fresh.lastStartedKind() == "saved" && fresh.lastStartedUid() == uid);
    expect("fresh fix persists", fresh.lastLat() == 42.5 && fresh.lastLon() == -87.5 && fresh.lastFixAt() == now);
    prefs.setLastFixAt(now - 24LL * 60 * 60 * 1000 - 1);
    expect("expired fix reads absent", prefs.lastFixAt() == 0 && prefs.lastLat() == 0 && prefs.lastLon() == 0);
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    expect("expired fix removed from disk", !stored.contains("location/lastLat") && !stored.contains("location/lastLon")
                                                && !stored.contains("location/lastFixAt")
                                                && !stored.contains("location/lastAccuracyM"));
}

/* A fix stamped ahead of the wall clock (GPS time ahead of a phone clock set behind) is kept, stamped now: written as
 * it came, it read as future-dated and expired at once, taking the fix it replaced with it. */
void
test_location_future_stamp_is_kept() {
    AppPrefs prefs;
    const qint64 before = QDateTime::currentMSecsSinceEpoch();
    prefs.setLocationFix(12.5, -40.5, before + 60LL * 1000, 8);
    const qint64 after = QDateTime::currentMSecsSinceEpoch();
    expect("future stamp: the fix is kept", std::abs(prefs.lastLat() - 12.5) < 1e-9 && prefs.lastFixAt() > 0);
    expect("future stamp: stored as now", prefs.lastFixAt() >= before && prefs.lastFixAt() <= after);
}

/* A fix that lapses with no expiry timer (it runs on the monotonic clock, which stops while a phone sleeps) is dropped
 * at the first read 24 wall-clock hours on. That read tells every reader once, queued: never inside the read itself
 * (a reader in the middle of a rebuild), never again for the reads after it, and never for a read with no fix. */
void
test_location_lazy_expiry_notifies() {
    AppPrefs prefs;
    int changes = 0;
    QObject::connect(&prefs, &AppPrefs::locationChanged, &prefs, [&changes]() { ++changes; });
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    prefs.setLocationFix(42.5, -87.5, now, 25);
    QCoreApplication::processEvents();
    changes = 0;
    QSettings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
              AppPrefs::settingsApplication())
        .setValue(QStringLiteral("location/lastFixAt"), now - 25LL * 60 * 60 * 1000);
    expect("lazy expiry: the read finds no fix", prefs.lastFixAt() == 0);
    expect("lazy expiry: not inside the read", changes == 0);
    expect("lazy expiry: later reads find none either", std::abs(prefs.lastLat()) < 1e-9 && prefs.lastFixAt() == 0);
    QCoreApplication::processEvents();
    if (changes != 1) {
        DSD_FPRINTF(stderr, "lazy expiry: %d location changes\n", changes);
    }
    expect("lazy expiry: one location change, after the read", changes == 1);
    changes = 0;
    expect("lazy expiry: no fix to drop", prefs.lastFixAt() == 0 && std::abs(prefs.lastLon()) < 1e-9);
    QCoreApplication::processEvents();
    expect("lazy expiry: no change without a fix", changes == 0);
}

void
test_key_persistence() {
    SavedSystemsModel model;
    while (model.count()) {
        model.remove(0);
    }
    const QStringList types{"", "basic", "hex", "rc4", "scrambler"};
    for (const auto& type : types) {
        QVariantMap row{{"name", "key persistence"},
                        {"encKeyType", type},
                        {"encKeyValue", type.isEmpty() ? QString() : QStringLiteral("0")},
                        {"encForceKey", 2}};
        model.add(row);
    }
    SavedSystemsModel fresh;
    expect("all saved key types reload", fresh.count() == types.size());
    for (int i = 0; i < types.size(); ++i) {
        const auto row = fresh.get(i);
        expect("key type round trip", row.value("encKeyType").toString() == types[i]);
        expect("key value round trip", fresh.keyValueForUid(row.value("uid").toString())
                                           == (types[i].isEmpty() ? QString() : QStringLiteral("0")));
        expect("force round trip", row.value("encForceKey").toInt() == 2);
    }
    const QString uid = fresh.get(1).value("uid").toString();
    auto edit = fresh.getByUid(uid);
    edit.insert("name", "Renamed keyed system");
    fresh.update(1, edit);
    SavedSystemsModel kept;
    expect("redacted update preserves key in memory", fresh.keyValueForUid(uid) == "0");
    expect("redacted update preserves key on disk", kept.keyValueForUid(uid) == "0");
    expect("configured flag survives update", kept.getByUid(uid).value("encKeyConfigured").toBool());
    fresh.update(1, {{"encKeyType", ""}, {"encKeyValue", ""}, {"encForceKey", 0}});
    SavedSystemsModel cleared;
    expect("key clearing persists", cleared.get(1).value("encKeyType").toString().isEmpty()
                                        && cleared.keyValueForUid(cleared.get(1).value("uid").toString()).isEmpty()
                                        && cleared.get(1).value("encForceKey").toInt() == 0);
}

void
test_add_with_retained_key() {
    SavedSystemsModel model;
    while (model.count()) {
        model.remove(0);
    }
    const QString key = QString::number(17 * 3);
    model.add({{"name", "Private source"}, {"encKeyType", "basic"}, {"encKeyValue", key}});
    const QString sourceUid = model.get(0).value("uid").toString();
    auto site = model.get(0);
    expect("source map hides retained key", !site.contains("encKeyValue"));
    site.insert("rrSid", 12);
    site.insert("rrSiteId", 16863);
    expect("retained key copy accepts first site", model.addWithKeyFrom(sourceUid, site));
    site.insert("rrSiteId", 48391);
    expect("retained key copy accepts second site", model.addWithKeyFrom(sourceUid, site));
    SavedSystemsModel reloaded;
    expect("source and both sites persist", reloaded.count() == 3);
    for (int row = 1; row < reloaded.count(); ++row) {
        const auto stored = reloaded.get(row);
        const QString uid = stored.value("uid").toString();
        expect("copied site receives a new identity", uid != sourceUid && !uid.isEmpty());
        expect("private key copied and persisted", reloaded.keyValueForUid(uid) == key);
        expect("copied maps hide private key",
               !stored.contains("encKeyValue") && !reloaded.getByUid(uid).contains("encKeyValue"));
    }
    expect("model roles hide copied key", !reloaded.roleNames().values().contains("encKeyValue"));
    auto mismatched = site;
    mismatched.insert("encKeyType", "rc4");
    expect("retained copy rejects a different type", !model.addWithKeyFrom(sourceUid, mismatched));
    auto replacement = site;
    replacement.insert("encKeyValue", key);
    expect("replacement uses ordinary add", !model.addWithKeyFrom(sourceUid, replacement));
    expect("rejected copies do not append", model.count() == 3);
    model.remove(0);
    const int before = model.count();
    expect("deleted source cannot copy from shifted row", !model.addWithKeyFrom(sourceUid, site));
    expect("failed copy creates no incomplete row", model.count() == before);
}

void
test_site_provenance_edits() {
    SavedSystemsModel model;
    while (model.count()) {
        model.remove(0);
    }
    const QVariantMap site{{"rrSid", 12},        {"rrSiteId", 16863},   {"siteLat", 41.65503}, {"siteLon", -91.60244},
                           {"hasSitePos", true}, {"siteName", "North"}, {"freqMhz", "851"}};
    for (const char* key :
         {"freqMhz", "decodeFlag", "chanCsvPath", "groupCsvPath", "keyCsvPath", "p25BandplanCsvPath", "srcCsvPath"}) {
        model.add(site);
        const int row = model.count() - 1;
        model.update(row, {{key, "changed"}});
        SavedSystemsModel reloaded;
        expect("site editing clears both persisted ids",
               reloaded.get(row).value("rrSid").toInt() == 0 && reloaded.get(row).value("rrSiteId").toInt() == 0);
    }
    auto incomplete = site;
    incomplete.remove("siteLon");
    model.add(incomplete);
    expect("missing coordinate is not a position", !model.get(model.count() - 1).value("hasSitePos").toBool());
    model.add(site);
    model.update(model.count() - 1, {{"siteLat", "invalid"}});
    expect("malformed coordinates cannot become equator", !model.get(model.count() - 1).value("hasSitePos").toBool());
}

/* A directory where the systems file goes fails every save, whatever the permissions the test runs with. */
QString
systems_store_path() {
    return dsd_qt::SharedLists::instance() == nullptr ? json_store_path(QStringLiteral("saved_systems.json"))
                                                      : dsd_test_library_store(QStringLiteral("saved_systems.json"));
}

bool
block_systems_store() {
    const QString path = systems_store_path();
    if (!QFile::rename(path, path + ".saved")) {
        return false;
    }
    if (!QDir().mkpath(path)) {
        // Put the store back, so the tests after this one still read and write it.
        QFile::rename(path + ".saved", path);
        return false;
    }
    return true;
}

bool
unblock_systems_store() {
    const QString path = systems_store_path();
    return QDir().rmdir(path) && QFile::rename(path + ".saved", path);
}

/* What a change of one row sends that is none of its site. On the library what another program changed can have come with
 * it, the site too. */
QStringList
row_changed() {
    return dsd_qt::SharedLists::instance() == nullptr ? QStringList{"dataChanged"}
                                                      : QStringList{"dataChanged", "sitesChanged"};
}

/* Every change signal @p model sends, by name, in order, into @p log (declared before the model, so it outlives it). */
void
record_signals(SavedSystemsModel& model, QStringList& log) {
    const auto note = [&model, &log](auto signal, const char* name) {
        QObject::connect(&model, signal, &model, [&log, name]() { log.append(QString::fromLatin1(name)); });
    };
    note(&SavedSystemsModel::rowsAboutToBeRemoved, "rowsAboutToBeRemoved");
    note(&SavedSystemsModel::rowsRemoved, "rowsRemoved");
    note(&SavedSystemsModel::dataChanged, "dataChanged");
    note(&SavedSystemsModel::sitesChanged, "sitesChanged");
    note(&SavedSystemsModel::countChanged, "countChanged");
}

void
empty_systems(SavedSystemsModel& model) {
    // A removal can fail now (a store left blocked); stop there rather than retry forever.
    while (model.count() && model.remove(0)) {}
    expect("the systems empty", model.count() == 0);
}

/* Discussion #900 F3: a saved system's DMR Tier III channels ({lpcn, hz}, hz 0 = hidden) as they come back: valid
 * entries only, one per channel, by channel; from disk after a reload; through edits of other fields, a tuning change
 * that ends the RadioReference provenance included. */
QVariantList
dmr_channels(std::initializer_list<std::pair<int, qint64>> rows) {
    QVariantList out;
    for (const auto& row : rows) {
        out.append(QVariantMap{{"lpcn", row.first}, {"hz", row.second}});
    }
    return out;
}

void
test_dmr_channels_round_trip() {
    SavedSystemsModel model;
    empty_systems(model);
    const QVariantList given{
        QVariantMap{{"lpcn", 40}, {"hz", 451137500}},     QVariantMap{{"lpcn", 12}, {"hz", 0}},
        QVariantMap{{"lpcn", 12}, {"hz", 451200000}}, // a second entry for 12
        QVariantMap{{"lpcn", 4095}, {"hz", 451000000}},   QVariantMap{{"lpcn", 0}, {"hz", 451000000}},
        QVariantMap{{"lpcn", 7}, {"hz", 99999}},          QVariantMap{{"lpcn", 8}, {"hz", 2147483648LL}},
        QVariantMap{{"lpcn", "nine"}, {"hz", 451000000}}, QVariant(QStringLiteral("not a row"))};
    expect("dmr channels: a Tier III system", model.add({{"name", "Tier III"},
                                                         {"sourceType", "usb"},
                                                         {"freqMhz", "451.0125"},
                                                         {"decodeFlag", "-fs"},
                                                         {"trunking", true},
                                                         {"chanCsvPath", "/data/imports/t3.csv"},
                                                         {"rrSid", 12},
                                                         {"rrSiteId", 16863},
                                                         {"siteName", "North"},
                                                         {"dmrChannels", given}}));
    expect("dmr channels: a system without any", model.add({{"name", "Plain"}}));
    const QVariantList want = dmr_channels({{12, 0}, {40, 451137500}});
    expect("dmr channels: valid entries, one per channel, by channel", model.get(0).value("dmrChannels") == want);
    expect("dmr channels: read by uid", model.dmrChannels(model.get(0).value("uid").toString()) == want);
    expect("dmr channels: none is an empty list", model.get(1).value("dmrChannels").toList().isEmpty());
    {
        SavedSystemsModel reloaded;
        expect("dmr channels: a reload returns them",
               reloaded.get(0).value("dmrChannels") == want && reloaded.get(1).value("dmrChannels").toList().isEmpty());
    }
    expect("dmr channels: an edit of another field keeps them",
           model.update(0, {{"name", "Renamed"}}) && model.get(0).value("dmrChannels") == want);
    /* Ruling (discussion #900 review): a retune that ends the RadioReference provenance keeps the entries, since a
       user may retune within the same network; only an edit that carries the list replaces it. */
    expect("dmr channels: a tuning change ends the provenance and keeps them",
           model.update(0, {{"freqMhz", "451.0250"}}) && model.get(0).value("rrSid").toInt() == 0
               && model.get(0).value("dmrChannels") == want);
    expect("dmr channels: an edit that carries the list stores it",
           model.update(0, {{"dmrChannels", dmr_channels({{3, 451050000}})}})
               && model.get(0).value("dmrChannels") == dmr_channels({{3, 451050000}}));
    expect("dmr channels: a copy of the system carries them",
           model.add(model.get(0)) && model.get(2).value("dmrChannels") == dmr_channels({{3, 451050000}}));
    SavedSystemsModel reloaded;
    expect("dmr channels: the edits persist", reloaded.get(0).value("dmrChannels") == dmr_channels({{3, 451050000}})
                                                  && reloaded.get(0).value("name") == "Renamed");
    empty_systems(model);
}

/* Discussion #900 F3: stored channel entries are whole numbers. A backup restore or a saved-systems file hands a JSON
 * number back as an integer or a double; a bool, a fraction or text is no channel and no frequency, and is skipped
 * rather than read as another channel (12.7 as 13) or a hidden one (false as 0). */
void
test_dmr_channels_whole_numbers() {
    const QVariant restored = QJsonDocument::fromJson(R"([{"lpcn": 12, "hz": false},
                                                         {"lpcn": 12.7, "hz": 451000000},
                                                         {"lpcn": true, "hz": 451000000},
                                                         {"lpcn": 14, "hz": 451012500.5},
                                                         {"lpcn": "15", "hz": 451025000},
                                                         {"lpcn": 16, "hz": "451037500"},
                                                         {"lpcn": 17.0, "hz": 451050000.0},
                                                         {"lpcn": 18, "hz": 0},
                                                         {"lpcn": 19, "hz": 451062500}])")
                                  .toVariant();
    expect("dmr channels: only whole numbers are kept",
           SavedSystemsModel::validDmrChannels(restored) == dmr_channels({{17, 451050000}, {18, 0}, {19, 451062500}}));
    const QVariantList typed{QVariantMap{{"lpcn", 20}, {"hz", false}}, QVariantMap{{"lpcn", 21.5}, {"hz", 0}},
                             QVariantMap{{"lpcn", 22u}, {"hz", 451075000ULL}}};
    expect("dmr channels: as QML or C++ hands them too",
           SavedSystemsModel::validDmrChannels(typed) == dmr_channels({{22, 451075000}}));
}

/* An edit the decoder accepted is kept on its saved system: set, hide and restore of one channel, saved first, no
 * other field touched (the channel map file and the RadioReference provenance above all). A failed save says so and
 * changes nothing. */
void
test_dmr_channel_edit() {
    using Op = int;
    const Op set = 1, hide = 2, restore = 3;
    SavedSystemsModel model;
    empty_systems(model);
    expect("channel edit: a Tier III system", model.add({{"name", "Tier III"},
                                                         {"decodeFlag", "-fs"},
                                                         {"chanCsvPath", "/data/imports/t3.csv"},
                                                         {"rrSid", 12},
                                                         {"rrSiteId", 16863},
                                                         {"siteName", "North"},
                                                         {"dmrChannels", dmr_channels({{12, 0}})}}));
    const QString uid = model.get(0).value("uid").toString();
    const QVariantMap before = model.get(0);
    QStringList log;
    record_signals(model, log);
    const auto ok = [](const QVariantMap& r) {
        return r.value("ok").toBool() && r.value("error").toString().isEmpty();
    };
    const auto error = [](const QVariantMap& r) {
        return r.value("ok").toBool() ? QString() : r.value("error").toString();
    };

    expect("channel edit: a set is kept", ok(model.applyDmrChannelEdit(uid, 40, set, 451137500)));
    expect("channel edit: by channel", model.get(0).value("dmrChannels") == dmr_channels({{12, 0}, {40, 451137500}}));
    expect("channel edit: one dataChanged", log == row_changed());
    expect("channel edit: a second set replaces it",
           ok(model.applyDmrChannelEdit(uid, 40, set, 451150000))
               && model.dmrChannels(uid) == dmr_channels({{12, 0}, {40, 451150000}}));
    expect("channel edit: a hide keeps the channel at 0, its frequency not read",
           ok(model.applyDmrChannelEdit(uid, 7, hide, -5))
               && model.dmrChannels(uid) == dmr_channels({{7, 0}, {12, 0}, {40, 451150000}}));
    expect("channel edit: a restore drops the entry",
           ok(model.applyDmrChannelEdit(uid, 12, restore, 0))
               && model.dmrChannels(uid) == dmr_channels({{7, 0}, {40, 451150000}}));
    log.clear();
    /* Nothing of the system's set it, so a channel file of the user's did: kept for this session
       only, not reported as saved. */
    expect("channel edit: restoring a channel with no entry changes nothing, for this session only",
           error(model.applyDmrChannelEdit(uid, 12, restore, 0)) == "session-only" && log.isEmpty());
    QVariantMap after = model.get(0);
    for (const char* key : {"chanCsvPath", "rrSid", "rrSiteId", "siteName", "name", "decodeFlag", "place"}) {
        expect(qPrintable(QStringLiteral("channel edit: leaves %1 alone").arg(QLatin1String(key))),
               after.value(QLatin1String(key)) == before.value(QLatin1String(key)));
    }
    {
        SavedSystemsModel reloaded;
        expect("channel edit: the edits persist", reloaded.dmrChannels(uid) == dmr_channels({{7, 0}, {40, 451150000}}));
    }

    expect("channel edit: an unknown system",
           error(model.applyDmrChannelEdit("no-such-uid", 40, set, 451150000)) == "no-system");
    expect("channel edit: no such channel", error(model.applyDmrChannelEdit(uid, 0, set, 451150000)) == "invalid"
                                                && error(model.applyDmrChannelEdit(uid, 4095, hide, 0)) == "invalid");
    expect("channel edit: no such frequency",
           error(model.applyDmrChannelEdit(uid, 40, set, 99999)) == "invalid"
               && error(model.applyDmrChannelEdit(uid, 40, set, 2147483648LL)) == "invalid");
    expect("channel edit: no such operation", error(model.applyDmrChannelEdit(uid, 40, 4, 451150000)) == "invalid");
    /* Kept whatever the system's options say. Every start passes the entries, after the user's
       own options, and the decoder decides whether the session takes them. */
    expect("channel edit: an NXDN system with its own channels file",
           model.add({{"name", "NXDN"},
                      {"decodeFlag", "-fi"},
                      {"extraArgs", "--dmr-chan-overrides /data/old.csv"},
                      {"dmrChannels", dmr_channels({{12, 0}})}}));
    const QString other = model.get(model.count() - 1).value("uid").toString();
    expect("channel edit: is kept there too",
           ok(model.applyDmrChannelEdit(other, 40, set, 451150000))
               && model.dmrChannels(other) == dmr_channels({{12, 0}, {40, 451150000}}));
    expect("channel edit: that system removed", model.remove(model.rowForUid(other)));

    QVariantList full;
    for (int lpcn = 1; lpcn <= 256; ++lpcn) {
        full.append(QVariantMap{{"lpcn", lpcn}, {"hz", 0}});
    }
    expect("channel edit: 256 entries",
           model.update(0, {{"dmrChannels", full}}) && model.dmrChannels(uid).size() == 256);
    expect("channel edit: one more is refused", error(model.applyDmrChannelEdit(uid, 300, hide, 0)) == "full");
    expect("channel edit: one it holds is not", ok(model.applyDmrChannelEdit(uid, 256, set, 451000000)));

    log.clear();
    const QVariantList kept = model.dmrChannels(uid);
    expect("channel edit: store blocked", block_systems_store());
    expect("channel edit: a failed save says so",
           error(model.applyDmrChannelEdit(uid, 255, set, 451000000)) == "not-saved");
    expect("channel edit: and changes nothing", model.dmrChannels(uid) == kept && log.isEmpty());
    expect("channel edit: store unblocked", unblock_systems_store());

    /* The channels file a start wrote for the system goes with it. */
    const QString file = SavedSystemsModel::dmrChannelsFilePath(uid);
    QDir().mkpath(QFileInfo(file).absolutePath());
    QFile written(file);
    expect("channel edit: a start's file",
           written.open(QIODevice::WriteOnly) && written.write("lpcn,frequency_hz\n") > 0);
    written.close();
    expect("channel edit: the system removed", model.remove(model.rowForUid(uid)));
    expect("channel edit: and its file", !QFileInfo::exists(file));
    empty_systems(model);
}

/* A removal whose save fails changes nothing: the card stays, and anything that follows rows out (a pinned shortcut)
 * keeps it, because the system is still there on the next launch. A saved removal signals rows, sites, then count. */
void
test_remove_failure_keeps_row() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("remove: first system", model.add({{"name", "First"}}));
    expect("remove: second system", model.add({{"name", "Second"}}));
    record_signals(model, log);
    expect("remove: store blocked", block_systems_store());
    expect("remove: a failed save reports failure", !model.remove(0));
    expect("remove: a failed save keeps the row",
           model.count() == 2 && model.get(0).value("name") == "First" && model.get(1).value("name") == "Second");
    expect("remove: a failed save sends no signal", log.isEmpty());
    expect("remove: store unblocked", unblock_systems_store());
    {
        SavedSystemsModel reloaded;
        expect("remove: a failed removal is still on disk", reloaded.count() == 2);
    }
    log.clear(); // on the library every model here is read again with that one
    expect("remove: a saved removal reports success", model.remove(0));
    expect("remove: a saved removal drops the row", model.count() == 1 && model.get(0).value("name") == "Second");
    expect("remove: a saved removal signals rows, sites and count in order",
           log == QStringList{"rowsAboutToBeRemoved", "rowsRemoved", "sitesChanged", "countChanged"});
    expect("remove: a row past the end is refused", !model.remove(1) && !model.remove(-1));
    SavedSystemsModel reloaded;
    expect("remove: a saved removal persists", reloaded.count() == 1);
}

/* Recency is advisory, so touch() reports nothing, but a stamp that did not save stays out of memory: the recency the
 * app shows is the one the next launch shows. */
void
test_touch_failure_keeps_memory() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("touch: system", model.add({{"name", "Heard"}}));
    record_signals(model, log);
    expect("touch: store blocked", block_systems_store());
    model.touch(0);
    expect("touch: a failed save keeps lastHeard", model.get(0).value("lastHeard").toLongLong() == 0);
    expect("touch: a failed save sends no signal", log.isEmpty());
    expect("touch: store unblocked", unblock_systems_store());
    model.touch(0);
    expect("touch: a saved stamp lands", model.get(0).value("lastHeard").toLongLong() > 0);
    SavedSystemsModel reloaded;
    expect("touch: a saved stamp persists", reloaded.get(0).value("lastHeard").toLongLong() > 0);
}

/* Clearing a removed library file's references saves first: a failure reports false and leaves every reference (and
 * the site's group) as it was, so a retry can finish it. A path nothing references needs no save. */
void
test_clear_csv_failure_keeps_memory() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("clear: grouped site",
           model.add({{"name", "North"}, {"rrSid", 12}, {"rrSiteId", 1}, {"groupCsvPath", path}}));
    expect("clear: second system", model.add({{"name", "Butler"}, {"chanCsvPath", path}}));
    record_signals(model, log);
    expect("clear: store blocked", block_systems_store());
    expect("clear: a failed save reports failure", !model.clearCsvPath(path));
    expect("clear: a failed save keeps every reference",
           model.get(0).value("groupCsvPath") == path && model.get(1).value("chanCsvPath") == path);
    expect("clear: a failed save keeps the site in its group",
           model.get(0).value("rrSid").toInt() == 12 && model.get(0).value("rrSiteId").toInt() == 1);
    expect("clear: a failed save sends no signal", log.isEmpty());
    expect("clear: an unreferenced path needs no save", model.clearCsvPath(QStringLiteral("/data/imports/none.csv")));
    expect("clear: store unblocked", unblock_systems_store());
    expect("clear: a saved clear reports success", model.clearCsvPath(path));
    expect("clear: a saved clear blanks every reference",
           model.get(0).value("groupCsvPath").toString().isEmpty()
               && model.get(1).value("chanCsvPath").toString().isEmpty());
    SavedSystemsModel reloaded;
    expect("clear: a saved clear persists", reloaded.get(0).value("groupCsvPath").toString().isEmpty()
                                                && reloaded.get(1).value("chanCsvPath").toString().isEmpty());
}

/* The site chooser's Avoid reports a failed save, so the toggle can show the stored state. */
void
test_set_avoid_failure_reports() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("avoid: north site", model.add({{"name", "North"}, {"rrSid", 12}, {"rrSiteId", 1}}));
    expect("avoid: south site", model.add({{"name", "South"}, {"rrSid", 12}, {"rrSiteId", 2}}));
    expect("avoid: store blocked", block_systems_store());
    expect("avoid: a failed save reports failure", !model.setAvoidSite(1, true));
    expect("avoid: a failed save leaves the site unavoided", !model.get(1).value("avoidSite").toBool());
    expect("avoid: store unblocked", unblock_systems_store());
    expect("avoid: a saved avoid reports success", model.setAvoidSite(1, true));
    SavedSystemsModel reloaded;
    expect("avoid: a saved avoid persists", reloaded.get(1).value("avoidSite").toBool());
    expect("avoid: a row past the end is refused", !model.setAvoidSite(2, true));
}

/* An avoid is lifted only in the group's site chooser, so a site that leaves its group (an edited frequency, decode
 * flag or file, or a removed library file) drops its avoid with the group; an edit that keeps the group keeps it. */
void
test_avoid_cleared_when_site_leaves_group() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    SavedSystemsModel model;
    empty_systems(model);
    for (int site = 1; site <= 4; ++site) {
        expect("leave: site", model.add({{"name", QStringLiteral("Site %1").arg(site)},
                                         {"freqMhz", "851"},
                                         {"rrSid", 12},
                                         {"rrSiteId", site},
                                         {"groupCsvPath", path}}));
    }
    expect("leave: two sites avoided", model.setAvoidSite(1, true) && model.setAvoidSite(2, true));
    expect("leave: a rename", model.update(1, {{"name", "Renamed"}}));
    expect("leave: a rename keeps the group and the avoid",
           model.get(1).value("rrSid").toInt() == 12 && model.get(1).value("avoidSite").toBool());
    expect("leave: a frequency edit", model.update(1, {{"freqMhz", "852"}}));
    expect("leave: a frequency edit takes the site out of its group and drops its avoid",
           model.get(1).value("rrSid").toInt() == 0 && !model.get(1).value("avoidSite").toBool());
    expect("leave: the other avoided site keeps its avoid", model.get(2).value("avoidSite").toBool());
    // Listening for another protocol from the Radio controls saves the decode flag through the same edit.
    expect("leave: a third site avoided", model.setAvoidSite(3, true));
    expect("leave: a decoder change from the Radio controls",
           model.updateRadioSettings(model.get(3).value("uid").toString(), {{"decodeFlag", "-fs"}}));
    expect("leave: a decoder change takes the site out of its group and drops its avoid",
           model.get(3).value("rrSid").toInt() == 0 && !model.get(3).value("avoidSite").toBool());
    expect("leave: the library file goes", model.clearCsvPath(path));
    expect("leave: a removed library file drops the avoid of the sites it ungroups",
           model.get(2).value("rrSid").toInt() == 0 && !model.get(2).value("avoidSite").toBool());
    SavedSystemsModel reloaded;
    expect("leave: the dropped avoids persist", !reloaded.get(1).value("avoidSite").toBool()
                                                    && !reloaded.get(2).value("avoidSite").toBool()
                                                    && !reloaded.get(3).value("avoidSite").toBool());
}

/* Rows already stored with an avoid outside a group (saved before the rule above) lose it at load, and the load saves
 * that as it saves a UID repair; a lone RadioReference site keeps its avoid, since its "1 site" chooser lifts it. */
void
test_load_migrates_orphaned_avoid() {
    const QString store = QStringLiteral("saved_systems.json");
    const auto row = [](const char* name, int sid, int site) {
        return QJsonObject{{"uid", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                           {"name", name},
                           {"rrSid", sid},
                           {"rrSiteId", site},
                           {"avoidSite", true}};
    };
    expect("orphan: fixture saved",
           json_store_save_array(store, QJsonArray{row("Orphan", 0, 0), row("No site", 12, 0), row("Lone", 12, 5)}));
    {
        SavedSystemsModel model;
        expect("orphan: an ungrouped row loads unavoided", !model.get(0).value("avoidSite").toBool());
        expect("orphan: a row with no site id loads unavoided", !model.get(1).value("avoidSite").toBool());
        expect("orphan: a lone RadioReference site keeps its avoid", model.get(2).value("avoidSite").toBool());
    }
    const QJsonArray stored = json_store_load_array(store);
    expect("orphan: the cleared avoids are saved without an edit",
           !stored.at(0).toObject().value("avoidSite").toBool() && !stored.at(1).toObject().value("avoidSite").toBool()
               && stored.at(2).toObject().value("avoidSite").toBool());

    expect("orphan: unsaved fixture", json_store_save_array(store, QJsonArray{row("Orphan", 0, 0)}));
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    DsdTestDeniedAccess readOnly(directory, DsdTestDeniedAccess::Access::Write);
    expect("orphan: data directory made read only", readOnly.applied());
    count_migration_warnings();
    const int before = g_migration_warnings;
    {
        SavedSystemsModel model;
        expect("orphan: an unsaved clear still clears in memory", !model.get(0).value("avoidSite").toBool());
    }
    expect("orphan: an unsaved clear warns once", g_migration_warnings - before == 1);
    expect("orphan: data directory permissions restored", readOnly.restore());
    SavedSystemsModel model;
    empty_systems(model);
}

/* A RadioReference place as an import stores it: Iowa, Johnson county linked to it, and the system's two states. */
QVariantMap
iowa_place() {
    return {{"states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}}},
            {"counties", QVariantList{QVariantMap{{"ctid", 907}, {"stid", 19}, {"name", "Johnson"}}}},
            {"candidateStates", QVariantList{19, 17}}};
}

QVariantMap
illinois_place() {
    return {{"states", QVariantList{QVariantMap{{"stid", 17}, {"name", "Illinois"}}}},
            {"counties", QVariantList{QVariantMap{{"ctid", 613}, {"stid", 17}, {"name", "Rock Island"}}}},
            {"candidateStates", QVariantList{17}}};
}

/* The place a row shows to QML, by its role name. */
QVariantMap
place_role(const SavedSystemsModel& model, int row) {
    const int role = model.roleNames().key(QByteArrayLiteral("place"), -1);
    return role < 0 ? QVariantMap{{"missing role", true}} : model.data(model.index(row), role).toMap();
}

/* A grouped RadioReference site with a position, an avoid and a place: everything an edit can leave stale. */
QVariantMap
grouped_site(const char* name, int site, const QString& groupCsv = QString()) {
    return {{"name", name},       {"freqMhz", "851.0125"}, {"decodeFlag", "-ft"},      {"rrSid", 12},
            {"rrSiteId", site},   {"siteName", "North"},   {"siteLat", 41.65503},      {"siteLon", -91.60244},
            {"hasSitePos", true}, {"avoidSite", true},     {"groupCsvPath", groupCsv}, {"place", iowa_place()}};
}

/* Every piece of RadioReference provenance and geography @p row may hold is gone. */
bool
geography_cleared(const QVariantMap& row) {
    return row.value("rrSid").toInt() == 0 && row.value("rrSiteId").toInt() == 0 && !row.value("avoidSite").toBool()
           && row.value("siteName").toString().isEmpty() && !row.value("hasSitePos").toBool()
           && std::abs(row.value("siteLat").toDouble()) < 1e-9 && std::abs(row.value("siteLon").toDouble()) < 1e-9
           && row.value("place").toMap().isEmpty();
}

/* A saved place comes back as it went in: from the model, through its role, and from disk after a reload. */
void
test_place_round_trip() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("place: a system with a place", model.add({{"name", "Iowa ISICS"}, {"place", iowa_place()}}));
    expect("place: a state-only place",
           model.add(
               {{"name", "Statewide"}, {"place", QVariantMap{{"states", QVariantList{QVariantMap{{"stid", 19}}}}}}}));
    expect("place: a system without one", model.add({{"name", "Manual"}}));
    expect("place: get() returns it", model.get(0).value("place").toMap() == iowa_place());
    expect("place: the role returns it", place_role(model, 0) == iowa_place());
    const QVariantMap stateOnly{{"states", QVariantList{QVariantMap{{"stid", 19}}}},
                                {"counties", QVariantList{}},
                                {"candidateStates", QVariantList{}}};
    expect("place: state-only data is a place", model.get(1).value("place").toMap() == stateOnly);
    expect("place: no place is an empty map", model.get(2).value("place").toMap().isEmpty());
    SavedSystemsModel reloaded;
    expect("place: reload returns it",
           reloaded.get(0).value("place").toMap() == iowa_place() && place_role(reloaded, 0) == iowa_place());
    expect("place: reload returns the state-only place", reloaded.get(1).value("place").toMap() == stateOnly);
    expect("place: an edit that keeps the tuning keeps the place",
           model.update(0, {{"name", "Renamed"}}) && model.get(0).value("place").toMap() == iowa_place());
    empty_systems(model);
}

/* A place that breaks the schema anywhere is dropped whole at load (the row loads without it), and add() refuses to
 * store one either; duplicates by id are merged. */
void
test_place_malformed_dropped() {
    const auto state = [](const QJsonValue& stid) { return QJsonObject{{"stid", stid}}; };
    const auto states = [](const QJsonArray& list) { return QJsonObject{{"states", list}}; };
    QJsonArray many;
    for (int i = 1; i <= 65; ++i) {
        many.append(QJsonObject{{"stid", i}});
    }
    QJsonArray counties;
    for (int i = 1; i <= 513; ++i) {
        counties.append(QJsonObject{{"ctid", i}});
    }
    const QList<QJsonValue> bad{
        states(QJsonArray{state("19")}),                                                         // a string id
        states(QJsonArray{state(0)}),                                                            // below the id range
        states(QJsonArray{state(2147483648.0)}),                                                 // 2^31, past INT32_MAX
        states(QJsonArray{state(19.5)}),                                                         // not a whole number
        states(QJsonArray{state(true)}),                                                         // a bool
        states(QJsonArray{state(-4)}),                                                           // negative
        states(many),                                                                            // 65 states
        QJsonObject{{"counties", counties}},                                                     // 513 counties
        states(QJsonArray{QJsonObject{{"stid", 19}, {"name", QString(129, QLatin1Char('x'))}}}), // a 129-char name
        states(QJsonArray{QJsonObject{{"stid", 19}, {"name", 7}}}),                              // a name not text
        QJsonObject{{"counties", QJsonArray{QJsonObject{{"ctid", 907}, {"stid", "19"}}}}},       // a county's state
        QJsonObject{{"counties", QJsonArray{QJsonObject{{"name", "Johnson"}}}}},                 // a county with no id
        QJsonObject{{"candidateStates", QJsonArray{19, "17"}}},                                  // a candidate as text
        QJsonObject{{"states", QJsonObject{{"stid", 19}}}},                                      // states not a list
        QJsonObject{{"states", QJsonArray{19}}},                                                 // an entry not a map
        QJsonValue(QStringLiteral("Iowa")),                                                      // not a map at all
    };
    QJsonArray rows;
    for (const QJsonValue& place : bad) {
        rows.append(QJsonObject{{"name", "Bad"}, {"rrSid", 12}, {"rrSiteId", 5}, {"place", place}});
    }
    // The limits themselves are allowed, and duplicates merge: the first entry keeps its place, a later one only fills
    // what it lacked.
    QJsonArray sixtyFour;
    for (int i = 1; i <= 64; ++i) {
        sixtyFour.append(QJsonObject{{"stid", i}});
    }
    rows.append(QJsonObject{
        {"name", "Limits"},
        {"place", QJsonObject{{"states", sixtyFour},
                              {"counties", QJsonArray{QJsonObject{{"ctid", 2147483647.0},
                                                                  {"name", QString(128, QLatin1Char('y'))}}}}}}});
    rows.append(QJsonObject{
        {"name", "Duplicates"},
        {"place",
         QJsonObject{{"states", QJsonArray{QJsonObject{{"stid", 19}}, QJsonObject{{"stid", 19}, {"name", "Iowa"}}}},
                     {"counties", QJsonArray{QJsonObject{{"ctid", 907}, {"name", "Johnson"}},
                                             QJsonObject{{"ctid", 907}, {"stid", 19}, {"name", "Other"}}}},
                     {"candidateStates", QJsonArray{19, 19, 17}}}}});
    expect("malformed: fixture saved", json_store_save_array(QStringLiteral("saved_systems.json"), rows));
    {
        SavedSystemsModel model;
        expect("malformed: every row loads", model.count() == bad.size() + 2);
        for (int i = 0; i < bad.size(); ++i) {
            const QVariantMap row = model.get(i);
            if (!row.value("place").toMap().isEmpty() || row.value("rrSid").toInt() != 12) {
                DSD_FPRINTF(
                    stderr, "malformed place %d: %s\n", i,
                    QJsonDocument(QJsonObject{{"place", bad.at(i)}}).toJson(QJsonDocument::Compact).constData());
            }
            expect("malformed: the row loads without its place, keeping the rest",
                   row.value("place").toMap().isEmpty() && row.value("rrSid").toInt() == 12);
        }
        const QVariantMap limits = model.get(bad.size()).value("place").toMap();
        expect("malformed: 64 states, INT32_MAX and a 128-char name are allowed",
               limits.value("states").toList().size() == 64
                   && limits.value("counties").toList().value(0).toMap().value("ctid").toInt() == 2147483647
                   && limits.value("counties").toList().value(0).toMap().value("name").toString().size() == 128);
        const QVariantMap merged{
            {"states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}}},
            {"counties", QVariantList{QVariantMap{{"ctid", 907}, {"stid", 19}, {"name", "Johnson"}}}},
            {"candidateStates", QVariantList{19, 17}}};
        expect("malformed: duplicates by id merge", model.get(bad.size() + 1).value("place").toMap() == merged);
        const QJsonArray saved = json_store_load_array(QStringLiteral("saved_systems.json"));
        bool dropsSaved = saved.size() == bad.size() + 2;
        for (int i = 0; i < bad.size() && dropsSaved; ++i) {
            dropsSaved = saved.at(i).toObject().value("place").toObject().isEmpty();
        }
        expect("malformed: the load saves the drops", dropsSaved);
        expect("malformed: add() stores no malformed place",
               model.add({{"name", "Added"}, {"place", bad.at(1).toObject().toVariantMap()}})
                   && model.get(model.count() - 1).value("place").toMap().isEmpty());
        expect("malformed: update() stores no malformed place",
               model.update(model.count() - 1, {{"place", bad.at(0).toObject().toVariantMap()}})
                   && model.get(model.count() - 1).value("place").toMap().isEmpty());
        empty_systems(model);
    }
}

/* An edit of the tuning or a CSV field no longer describes the imported site: its group, avoid, site name, position
 * and place all go, in memory and on disk. A conventional multi-repeater row has a place and no ids; it loses
 * the place the same way. */
void
test_update_clears_geography() {
    SavedSystemsModel model;
    empty_systems(model);
    for (const char* key :
         {"freqMhz", "decodeFlag", "chanCsvPath", "groupCsvPath", "keyCsvPath", "p25BandplanCsvPath", "srcCsvPath"}) {
        expect("geography: grouped site", model.add(grouped_site("SARA — North", 3)));
        const int row = model.count() - 1;
        expect("geography: the edit saves", model.update(row, {{key, "changed"}}));
        if (!geography_cleared(model.get(row))) {
            DSD_FPRINTF(stderr, "geography: an edit of %s left provenance behind\n", key);
        }
        expect("geography: an edit clears every piece of provenance", geography_cleared(model.get(row)));
        SavedSystemsModel reloaded;
        expect("geography: the clear persists", geography_cleared(reloaded.get(row)));
    }
    expect("geography: grouped site for the key format", model.add(grouped_site("SARA — North", 3)));
    expect("geography: a key format edit", model.update(model.count() - 1, {{"keyCsvHex", true}}));
    expect("geography: a key format edit clears it too", geography_cleared(model.get(model.count() - 1)));
    expect("geography: a conventional place",
           model.add({{"name", "County fire"}, {"freqMhz", "154.43"}, {"place", iowa_place()}}));
    expect("geography: its frequency edited", model.update(model.count() - 1, {{"freqMhz", "154.13"}}));
    expect("geography: the conventional place goes", model.get(model.count() - 1).value("place").toMap().isEmpty());
    expect("geography: a site whose tuning did not change",
           model.add(grouped_site("SARA — North", 3)) && model.update(model.count() - 1, {{"freqMhz", "851.0125"}}));
    expect("geography: an unchanged value keeps everything",
           model.get(model.count() - 1).value("rrSiteId").toInt() == 3
               && model.get(model.count() - 1).value("siteName") == "North"
               && model.get(model.count() - 1).value("place").toMap() == iowa_place());
    empty_systems(model);
}

/* An edit-mode re-import changes a CSV path and carries the import's own provenance: that fresh identity, position and
 * place are kept, never cleared with the stale ones (update() used to zero rrSid/rrSiteId whatever came in). The
 * old avoid still goes. */
void
test_update_keeps_fresh_import() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("fresh: grouped site", model.add(grouped_site("SARA — North", 3, "/data/imports/old.csv")));
    const QVariantMap reimport{{"groupCsvPath", "/data/imports/new.csv"},
                               {"rrSid", 12},
                               {"rrSiteId", 9},
                               {"siteName", "South"},
                               {"siteLat", 40.5},
                               {"siteLon", -90.25},
                               {"hasSitePos", true},
                               {"place", illinois_place()}};
    expect("fresh: the re-import saves", model.update(0, reimport));
    expect("fresh: the import's system and site ids are kept",
           model.get(0).value("rrSid").toInt() == 12 && model.get(0).value("rrSiteId").toInt() == 9);
    const auto kept = [](const QVariantMap& row) {
        return row.value("rrSid").toInt() == 12 && row.value("rrSiteId").toInt() == 9
               && row.value("siteName") == "South" && row.value("hasSitePos").toBool()
               && std::abs(row.value("siteLat").toDouble() - 40.5) < 1e-9
               && std::abs(row.value("siteLon").toDouble() + 90.25) < 1e-9
               && row.value("place").toMap() == illinois_place() && !row.value("avoidSite").toBool()
               && row.value("groupCsvPath") == "/data/imports/new.csv";
    };
    expect("fresh: the import's identity, position and place are kept", kept(model.get(0)));
    SavedSystemsModel reloaded;
    expect("fresh: and persist", kept(reloaded.get(0)));
    empty_systems(model);
}

/* A conventional multi-repeater re-import carries a place and no ids: the place is kept, the old site's name and
 * position are not. */
void
test_update_keeps_fresh_conventional_place() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("conventional: grouped site", model.add(grouped_site("County", 3)));
    expect("conventional: the re-import saves", model.update(0, {{"freqMhz", "154.43"}, {"place", illinois_place()}}));
    const QVariantMap row = model.get(0);
    expect("conventional: the fresh place is kept", row.value("place").toMap() == illinois_place());
    expect("conventional: the old site's metadata goes",
           row.value("rrSid").toInt() == 0 && row.value("rrSiteId").toInt() == 0
               && row.value("siteName").toString().isEmpty() && !row.value("hasSitePos").toBool()
               && !row.value("avoidSite").toBool());
    empty_systems(model);
}

/* An edit that renames the row's own RadioReference site (a re-import, or an Update from RadioReference that changes no
 * tuning) renames a generated "System — Site" name; a name of the user's own stays, and so does every name when the
 * edit names another site or no site id. */
void
test_update_renames_generated_name() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap generated = grouped_site("SARA — Old", 3);
    generated.insert("siteName", "Old");
    QVariantMap custom = generated;
    custom.insert("name", "My SARA");
    expect("rename: rows", model.add(generated) && model.add(custom) && model.add(generated));
    const QVariantMap reimport{{"freqMhz", "851.5"}, {"rrSid", 12}, {"rrSiteId", 3}, {"siteName", "New"}};
    expect("rename: the re-imports save", model.update(0, reimport) && model.update(1, reimport));
    expect("rename: a generated name follows the site", model.get(0).value("name") == "SARA — New");
    expect("rename: a name of the user's own stays", model.get(1).value("name") == "My SARA");
    QVariantMap withName = reimport;
    withName.insert("name", "SARA — Old"); // the wizard sends the name it showed
    expect("rename: a re-import naming the row", model.update(2, withName));
    expect("rename: the name it sent is renamed", model.get(2).value("name") == "SARA — New");
    SavedSystemsModel reloaded;
    expect("rename: persists", reloaded.get(0).value("name") == "SARA — New");
    expect("rename: a site name without its site id renames nothing",
           model.update(1, {{"name", "SARA — New"}, {"siteName", "Newer"}})
               && model.get(1).value("name") == "SARA — New");
    expect("rename: the same site renamed without a tuning change",
           model.update(0, {{"rrSiteId", 3}, {"siteName", "Newest"}}));
    expect("rename: follows it too", model.get(0).value("name") == "SARA — Newest"
                                         && model.get(0).value("rrSiteId").toInt() == 3
                                         && model.get(0).value("siteName") == "Newest");
    expect("rename: another site's name",
           model.update(0, {{"freqMhz", "852.5"}, {"rrSid", 12}, {"rrSiteId", 4}, {"siteName", "East"}}));
    expect("rename: renames nothing", model.get(0).value("name") == "SARA — Newest");
    empty_systems(model);
}

/* Clearing a removed file's references signals once for all the rows it changed (one dataChanged per row, each
 * re-running every pin's bookkeeping), and takes their geography with their group. */
void
test_clear_csv_path_one_signal() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    SavedSystemsModel model;
    empty_systems(model);
    expect("one signal: rows", model.add({{"name", "A"}, {"groupCsvPath", path}})
                                   && model.add({{"name", "B"}, {"chanCsvPath", path}}) && model.add({{"name", "C"}})
                                   && model.add({{"name", "D"}, {"srcCsvPath", path}}));
    QList<QPair<int, int>> spans;
    QObject::connect(
        &model, &SavedSystemsModel::dataChanged, &model,
        [&spans](const QModelIndex& from, const QModelIndex& to) { spans.append({from.row(), to.row()}); });
    expect("one signal: the clear saves", model.clearCsvPath(path));
    expect("one signal: exactly one dataChanged", spans.size() == 1);
    expect("one signal: spanning every changed row", spans.value(0) == qMakePair(0, 3));
    empty_systems(model);
}

void
test_clear_csv_path_clears_geography() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    SavedSystemsModel model;
    empty_systems(model);
    expect("clear geography: grouped site", model.add(grouped_site("SARA — North", 3, path)));
    expect("clear geography: unrelated site", model.add(grouped_site("SARA — North", 4)));
    expect("clear geography: the clear saves", model.clearCsvPath(path));
    expect("clear geography: the site loses every piece", geography_cleared(model.get(0)));
    expect("clear geography: the other site keeps its own",
           model.get(1).value("place").toMap() == iowa_place() && model.get(1).value("siteName") == "North");
    SavedSystemsModel reloaded;
    expect("clear geography: persists", geography_cleared(reloaded.get(0)));
    empty_systems(model);
}

/* Rows left with a site name and position outside a group (older edits cleared only the ids) drop them at load, and
 * the load saves that; a place stays, since a conventional multi-repeater row has one with no ids. */
void
test_load_drops_orphan_position() {
    const QString store = QStringLiteral("saved_systems.json");
    const QJsonObject place = QJsonObject::fromVariantMap(iowa_place());
    const auto row = [&place](const char* name, int sid, int site) {
        return QJsonObject{{"uid", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                           {"name", name},
                           {"rrSid", sid},
                           {"rrSiteId", site},
                           {"siteName", "North"},
                           {"siteLat", 41.65503},
                           {"siteLon", -91.60244},
                           {"hasSitePos", true},
                           {"place", place}};
    };
    expect("orphan position: fixture saved",
           json_store_save_array(store, QJsonArray{row("Orphan", 0, 0), row("No site", 12, 0), row("Site", 12, 5)}));
    const auto orphaned = [](const QVariantMap& r) {
        return r.value("siteName").toString().isEmpty() && !r.value("hasSitePos").toBool()
               && std::abs(r.value("siteLat").toDouble()) < 1e-9 && std::abs(r.value("siteLon").toDouble()) < 1e-9
               && r.value("place").toMap() == iowa_place();
    };
    {
        SavedSystemsModel model;
        expect("orphan position: an ungrouped row drops its site", orphaned(model.get(0)));
        expect("orphan position: a row with no site id drops it", orphaned(model.get(1)));
        expect("orphan position: a grouped site keeps everything",
               model.get(2).value("siteName") == "North" && model.get(2).value("hasSitePos").toBool()
                   && model.get(2).value("place").toMap() == iowa_place());
    }
    const QJsonArray stored = json_store_load_array(store);
    expect("orphan position: the load saves it", stored.at(0).toObject().value("siteName").toString().isEmpty()
                                                     && !stored.at(1).toObject().value("hasSitePos").toBool()
                                                     && stored.at(2).toObject().value("siteName") == "North");
    SavedSystemsModel model;
    empty_systems(model);
}

/* Replacing a library file with the user's own bytes clears the provenance and geography of the rows naming it, and
 * keeps the path. Saved first: a failure leaves every row as it was and signals nothing. */
void
test_invalidate_path_provenance() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("invalidate: rows",
           model.add(grouped_site("SARA — North", 3, path)) && model.add(grouped_site("SARA — North", 4))
               && model.add({{"name", "Conventional"}, {"chanCsvPath", path}, {"place", iowa_place()}}));
    QList<QPair<int, int>> spans;
    QObject::connect(
        &model, &SavedSystemsModel::dataChanged, &model,
        [&spans](const QModelIndex& from, const QModelIndex& to) { spans.append({from.row(), to.row()}); });
    record_signals(model, log);
    expect("invalidate: store blocked", block_systems_store());
    expect("invalidate: a failed save reports failure", !model.invalidatePathProvenance(path));
    expect("invalidate: a failed save keeps every row", model.get(0).value("rrSiteId").toInt() == 3
                                                            && model.get(0).value("place").toMap() == iowa_place()
                                                            && model.get(2).value("place").toMap() == iowa_place());
    expect("invalidate: a failed save sends no signal", log.isEmpty() && spans.isEmpty());
    expect("invalidate: store unblocked", unblock_systems_store());
    expect("invalidate: an empty path needs nothing", model.invalidatePathProvenance(QString()));
    expect("invalidate: an unreferenced path needs nothing",
           model.invalidatePathProvenance(QStringLiteral("/data/imports/none.csv")) && log.isEmpty());
    expect("invalidate: a saved clear reports success", model.invalidatePathProvenance(path));
    expect("invalidate: the rows naming the file lose their provenance",
           geography_cleared(model.get(0)) && geography_cleared(model.get(2)));
    expect("invalidate: they keep the path",
           model.get(0).value("groupCsvPath") == path && model.get(2).value("chanCsvPath") == path);
    expect("invalidate: another site keeps its own",
           model.get(1).value("rrSiteId").toInt() == 4 && model.get(1).value("place").toMap() == iowa_place());
    expect("invalidate: one dataChanged over the span, then sitesChanged",
           spans == QList<QPair<int, int>>{{0, 2}} && log == QStringList{"dataChanged", "sitesChanged"});
    SavedSystemsModel reloaded;
    expect("invalidate: persists", geography_cleared(reloaded.get(0)) && reloaded.get(0).value("groupCsvPath") == path);
    // Rows that name the file but hold nothing to clear need no save and no signal.
    log.clear();
    spans.clear();
    expect("invalidate: store blocked again", block_systems_store());
    expect("invalidate: rows already clear need no save", model.invalidatePathProvenance(path));
    expect("invalidate: and send no signal", log.isEmpty() && spans.isEmpty());
    expect("invalidate: store unblocked again", unblock_systems_store());
    empty_systems(model);
}

/* What the recording store asks from its own thread: the files the systems name, as they are at each call, unknown while
 * the stored systems could not be read, and still answered once the model is gone. */
void
test_file_paths_answer() {
    const auto ask = [](const SavedSystemsModel::FilePathsAnswer& answer, QStringList* paths) {
        bool known = false;
        paths->clear();
        std::thread worker([&answer, paths, &known]() { known = answer(paths); });
        worker.join();
        return known;
    };
    SavedSystemsModel::FilePathsAnswer answer;
    QStringList paths;
    {
        SavedSystemsModel model;
        empty_systems(model);
        answer = model.filePathsAnswer();
        expect("file paths: none", ask(answer, &paths) && paths.isEmpty());
        const QVariantMap one{{"name", "One"}, {"sourceType", "file"}, {"filePath", "/data/one.wav"}};
        QVariantMap two = one;
        two.insert("filePath", "/data/two.wav");
        expect("file paths: a system is added", model.add(one) && model.add(two));
        expect("file paths: as added", ask(answer, &paths) && paths == QStringList{"/data/one.wav", "/data/two.wav"});
        two.insert("filePath", "/data/three.wav");
        expect("file paths: edited", model.update(1, two));
        expect("file paths: as edited",
               ask(answer, &paths) && paths == QStringList{"/data/one.wav", "/data/three.wav"});
        QStringList applied;
        expect(
            "file paths: moved",
            model.moveFilePaths({{model.get(0).value("uid").toString(), "/data/one.wav", "/data/copy.wav"}}, &applied));
        expect("file paths: as moved",
               ask(answer, &paths) && paths == QStringList{"/data/copy.wav", "/data/three.wav"});
        expect("file paths: store blocked", block_systems_store());
        expect("file paths: a removal that cannot be saved", !model.remove(0));
        two.insert("filePath", "/data/four.wav");
        expect("file paths: an edit that cannot be saved", !model.update(1, two));
        expect("file paths: stays named, since nobody can tell",
               ask(answer, &paths) && paths == QStringList{"/data/copy.wav", "/data/three.wav", "/data/four.wav"});
        expect("file paths: store unblocked", unblock_systems_store());
        two.insert("filePath", "/data/three.wav");
        two.insert("name", "Two");
        model.touch(0);
        expect("file paths: a save that works settles it",
               ask(answer, &paths) && paths == QStringList{"/data/copy.wav", "/data/three.wav"});
        two.insert("sourceType", "usb");
        expect("file paths: a system with a receiver plays no file",
               model.update(1, two) && model.get(1).value("filePath").toString() == "/data/three.wav"
                   && ask(answer, &paths) && paths == QStringList{"/data/copy.wav"});
        two.insert("sourceType", "file");
        expect("file paths: and does with its file again",
               model.update(1, two) && ask(answer, &paths) && paths.size() == 2);
        expect("file paths: changes nothing", ask(answer, &paths) && paths.size() == 2);
        expect("file paths: removed", model.remove(0));
        expect("file paths: as removed", ask(answer, &paths) && paths == QStringList{"/data/three.wav"});
    }
    expect("file paths: answered past the model's end", ask(answer, &paths) && paths == QStringList{"/data/three.wav"});
    SavedSystemsModel loaded;
    expect("file paths: as loaded", ask(loaded.filePathsAnswer(), &paths) && paths == QStringList{"/data/three.wav"});
    expect("file paths: store blocked for a load", block_systems_store());
    {
        const SavedSystemsModel unread;
        expect("file paths: not known when the systems could not be read",
               !unread.storeLoaded() && !ask(unread.filePathsAnswer(), &paths) && paths.isEmpty());
    }
    expect("file paths: store unblocked after it", unblock_systems_store());
    SavedSystemsModel model;
    empty_systems(model);
}

/* The tuning a Save talkgroup list request captures: the fields whose change ends a site's provenance, and the
 * receiver's. */
QVariantMap
captured_tuning(const SavedSystemsModel& model, int row) {
    QVariantMap tuning;
    const QVariantMap system = model.get(row);
    for (const QString& key : model.groupListTuningFields()) {
        tuning.insert(key, system.value(key));
    }
    return tuning;
}

/* The RadioReference site @p row still holds: its ids, avoid, name, position and place (grouped_site()). */
bool
site_kept(const QVariantMap& row, int site) {
    return row.value("rrSid").toInt() == 12 && row.value("rrSiteId").toInt() == site && row.value("avoidSite").toBool()
           && row.value("siteName") == "North" && row.value("hasSitePos").toBool()
           && std::abs(row.value("siteLat").toDouble() - 41.65503) < 1e-9 && row.value("place").toMap() == iowa_place();
}

/* Issue #903 (B2): a saved talkgroup list is attached to the system it was saved for without the edit path, so a
 * RadioReference site keeps its ids, avoid, name, position and place. It attaches only to a system that still exists,
 * has no list and runs the tuning the request captured; a refusal or a failed save changes nothing. */
void
test_attach_group_list_keeps_site() {
    const QString path = QStringLiteral("/data/imports/talkgroups-0001.csv");
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("attach: a site with no list", model.add(grouped_site("Metro — North", 3)));
    expect("attach: a second site with no list", model.add(grouped_site("Metro — North", 4)));
    const QString uid = model.get(0).value("uid").toString();
    const QVariantMap tuning = captured_tuning(model, 0);
    expect("attach: the captured tuning names every provenance and receiver field",
           tuning.size() == model.groupListTuningFields().size()
               && tuning.size() > model.tuningProvenanceFields().size());

    QVariantMap retuned = tuning;
    retuned.insert("freqMhz", "852.0125");
    expect("attach: a changed frequency is refused",
           !model.groupListAttachable(uid, retuned) && !model.attachGroupList(uid, path, retuned));
    QVariantMap rekeyed = tuning;
    rekeyed.insert("keyCsvHex", true);
    expect("attach: a changed key format is refused", !model.attachGroupList(uid, path, rekeyed));
    QVariantMap partial = tuning;
    partial.remove("decodeFlag");
    expect("attach: a tuning missing a field is refused", !model.attachGroupList(uid, path, partial));
    expect("attach: an unknown system is refused",
           !model.groupListAttachable(QStringLiteral("00000000-0000-4000-8000-000000000903"), tuning));
    expect("attach: an empty path is refused", !model.attachGroupList(uid, QString(), tuning));
    expect("attach: refusals change nothing", model.get(0).value("groupCsvPath").toString().isEmpty());

    record_signals(model, log);
    expect("attach: store blocked", block_systems_store());
    expect("attach: still attachable while the store is blocked", model.groupListAttachable(uid, tuning));
    expect("attach: a failed save reports failure", !model.attachGroupList(uid, path, tuning));
    expect("attach: a failed save keeps the row",
           model.get(0).value("groupCsvPath").toString().isEmpty() && site_kept(model.get(0), 3));
    expect("attach: a failed save sends no signal", log.isEmpty());
    expect("attach: store unblocked", unblock_systems_store());

    expect("attach: the attach saves", model.attachGroupList(uid, path, tuning));
    expect("attach: the list is attached", model.get(0).value("groupCsvPath") == path);
    expect("attach: the site keeps its ids, avoid, name, position and place", site_kept(model.get(0), 3));
    expect("attach: the other site is untouched", model.get(1).value("groupCsvPath").toString().isEmpty());
    expect("attach: one dataChanged, the site group unchanged", log == row_changed());
    expect("attach: a system that has a list is refused",
           !model.groupListAttachable(uid, captured_tuning(model, 0))
               && !model.attachGroupList(uid, QStringLiteral("/data/imports/other.csv"), captured_tuning(model, 0)));
    {
        SavedSystemsModel reloaded;
        expect("attach: persists with the site",
               reloaded.get(0).value("groupCsvPath") == path && site_kept(reloaded.get(0), 3));
    }

    // A retune of the same system after the request was captured: the list was exported from the old tuning.
    const QString second = model.get(1).value("uid").toString();
    const QVariantMap before = captured_tuning(model, 1);
    expect("attach: the second site retuned", model.update(1, {{"freqMhz", "852.0125"}}));
    expect("attach: a retuned system is refused", !model.attachGroupList(second, path, before));
    empty_systems(model);
}

/* Issue #903 (r5): a list saved from a session attaches only to a saved system that still names the receiver the session
 * ran: the same source and endpoint. A TCP audio system edited from one receiver to another by its host or port alone
 * keeps every tuning field, yet is refused, as is a request that captured no receiver. */
void
test_attach_group_list_by_receiver() {
    const QString path = QStringLiteral("/data/imports/talkgroups-0003.csv");
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap tcp = grouped_site("Metro — North", 3);
    tcp.insert("sourceType", "tcp");
    tcp.insert("host", "10.0.0.2");
    tcp.insert("port", 7355);
    expect("receiver: a TCP audio system", model.add(tcp));
    const QString uid = model.get(0).value("uid").toString();
    const QVariantMap tuning = captured_tuning(model, 0);
    expect("receiver: attachable on the receiver it ran", model.groupListAttachable(uid, tuning));

    expect("receiver: edited to another host", model.update(0, {{"host", "10.0.0.3"}}));
    expect("receiver: another host is refused",
           !model.groupListAttachable(uid, tuning) && !model.attachGroupList(uid, path, tuning));
    expect("receiver: back on its host", model.update(0, {{"host", "10.0.0.2"}}));
    expect("receiver: edited to another port", model.update(0, {{"port", 7356}}));
    expect("receiver: another port is refused", !model.groupListAttachable(uid, tuning));
    expect("receiver: back on its port", model.update(0, {{"port", 7355}}));
    expect("receiver: edited to another source", model.update(0, {{"sourceType", "udp"}}));
    expect("receiver: another source is refused", !model.groupListAttachable(uid, tuning));
    expect("receiver: back on its source", model.update(0, {{"sourceType", "tcp"}}));

    QVariantMap partial = tuning;
    partial.remove("host");
    expect("receiver: a request that captured no host is refused", !model.groupListAttachable(uid, partial));
    expect("receiver: the receiver it ran attaches",
           model.attachGroupList(uid, path, tuning) && model.get(0).value("groupCsvPath") == path);

    /* A USB dongle chosen by serial is its receiver too, its serial matched exactly. */
    QVariantMap usb = grouped_site("Metro — South", 4);
    usb.insert("sourceType", "usb");
    usb.insert("rtlSerial", "abc");
    expect("receiver: a USB system by serial", model.add(usb));
    const QString usbUid = model.get(1).value("uid").toString();
    const QVariantMap usbTuning = captured_tuning(model, 1);
    expect("receiver: the serial is a captured receiver field",
           usbTuning.value("rtlSerial") == "abc" && model.groupListAttachable(usbUid, usbTuning));
    expect("receiver: edited to the serial in another case", model.update(1, {{"rtlSerial", "ABC"}}));
    expect("receiver: another dongle's serial is refused", !model.groupListAttachable(usbUid, usbTuning));
    expect("receiver: edited to the first device", model.update(1, {{"rtlSerial", ""}}));
    expect("receiver: the first device is another receiver", !model.groupListAttachable(usbUid, usbTuning));
    QVariantMap noSerial = usbTuning;
    noSerial.remove("rtlSerial");
    expect("receiver: a request that captured no serial is refused", !model.groupListAttachable(usbUid, noSerial));
    empty_systems(model);
}

/* Issue #903 (B2, r3 13): removing a library file the user made (an exported talkgroup list) lets the systems naming it
 * as their group list go of it and keeps their site; two sites sharing it both keep theirs. A RadioReference file, or
 * a user file used for any other field, still clears the provenance as before. */
void
test_clear_user_group_csv_keeps_site() {
    const QString mine = QStringLiteral("/data/imports/talkgroups-0002.csv");
    const QString radioReference = QStringLiteral("/data/imports/Metro group.csv");
    SavedSystemsModel model;
    empty_systems(model);
    expect("user list: two sites sharing it",
           model.add(grouped_site("Metro — North", 3, mine)) && model.add(grouped_site("Metro — North", 4, mine)));
    QVariantMap channelMap = grouped_site("Metro — North", 5);
    channelMap.insert("chanCsvPath", mine);
    expect("user list: a site using it as its channel map", model.add(channelMap));
    expect("user list: a site on a RadioReference list", model.add(grouped_site("Metro — North", 6, radioReference)));
    expect("user list: fixture grouped", model.get(2).value("chanCsvPath") == mine && site_kept(model.get(2), 5));

    expect("user list: store blocked", block_systems_store());
    expect("user list: a failed save reports failure", !model.clearCsvPath(mine, false));
    expect("user list: a failed save keeps every reference", model.get(0).value("groupCsvPath") == mine);
    expect("user list: store unblocked", unblock_systems_store());

    expect("user list: the clear saves", model.clearCsvPath(mine, false));
    expect("user list: both sites let go of the list", model.get(0).value("groupCsvPath").toString().isEmpty()
                                                           && model.get(1).value("groupCsvPath").toString().isEmpty());
    expect("user list: both sites keep their site", site_kept(model.get(0), 3) && site_kept(model.get(1), 4));
    expect("user list: a channel map from the user still ends the site",
           model.get(2).value("chanCsvPath").toString().isEmpty() && geography_cleared(model.get(2)));
    {
        SavedSystemsModel reloaded;
        expect("user list: persists", reloaded.get(0).value("groupCsvPath").toString().isEmpty()
                                          && site_kept(reloaded.get(0), 3) && site_kept(reloaded.get(1), 4));
    }
    expect("user list: a RadioReference file still clears provenance", model.clearCsvPath(radioReference, true));
    expect("user list: the RadioReference site is cleared",
           model.get(3).value("groupCsvPath").toString().isEmpty() && geography_cleared(model.get(3)));
    empty_systems(model);
}

/* A resolved state's names reach every row whose place names its ids: the state's name, its counties' names and
 * links, and the state itself on a row whose county now links to it. One save and one ranged signal; a failed save
 * leaves every row as it was. */
void
test_apply_place_names() {
    const QVariantMap unnamed{{"states", QVariantList{QVariantMap{{"stid", 19}}}},
                              {"counties", QVariantList{QVariantMap{{"ctid", 907}}}},
                              {"candidateStates", QVariantList{19}}};
    const QVariantMap countiesOnly{
        {"counties", QVariantList{QVariantMap{{"ctid", 907}}, QVariantMap{{"ctid", 908}}, QVariantMap{{"ctid", 5}}}},
        {"candidateStates", QVariantList{19, 17}}};
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("names: rows", model.add({{"name", "A"}, {"place", unnamed}}) && model.add({{"name", "Manual"}})
                              && model.add({{"name", "B"}, {"place", countiesOnly}})
                              && model.add({{"name", "C"}, {"place", illinois_place()}}));
    QList<QPair<int, int>> spans;
    QList<QList<int>> roles;
    QObject::connect(&model, &SavedSystemsModel::dataChanged, &model,
                     [&](const QModelIndex& from, const QModelIndex& to, const QList<int>& changed) {
                         spans.append({from.row(), to.row()});
                         roles.append(changed);
                     });
    record_signals(model, log);
    const QHash<int, QString> counties{{907, "Johnson"}, {908, "Linn"}};
    expect("names: store blocked", block_systems_store());
    expect("names: a failed save reports failure", !model.applyPlaceNames(19, "Iowa", counties));
    expect("names: a failed save keeps every row",
           model.get(0).value("place").toMap() == unnamed
               && model.get(2).value("place").toMap() == SavedSystemsModel::validPlace(countiesOnly));
    expect("names: a failed save sends no signal", log.isEmpty());
    expect("names: store unblocked", unblock_systems_store());
    expect("names: applied", model.applyPlaceNames(19, "Iowa", counties));
    const QVariantMap a{{"states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}}},
                        {"counties", QVariantList{QVariantMap{{"ctid", 907}, {"stid", 19}, {"name", "Johnson"}}}},
                        {"candidateStates", QVariantList{19}}};
    expect("names: a named state and its county", model.get(0).value("place").toMap() == a);
    const QVariantMap b{{"states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}}},
                        {"counties", QVariantList{QVariantMap{{"ctid", 907}, {"stid", 19}, {"name", "Johnson"}},
                                                  QVariantMap{{"ctid", 908}, {"stid", 19}, {"name", "Linn"}},
                                                  QVariantMap{{"ctid", 5}}}},
                        {"candidateStates", QVariantList{19, 17}}};
    expect("names: linked counties bring their state", model.get(2).value("place").toMap() == b);
    expect("names: other rows untouched",
           model.get(1).value("place").toMap().isEmpty() && model.get(3).value("place").toMap() == illinois_place());
    expect("names: one ranged place-only signal",
           spans == QList<QPair<int, int>>{{0, 2}}
               && roles
                      == QList<QList<int>>{dsd_qt::SharedLists::instance() == nullptr
                                               ? QList<int>{SavedSystemsModel::PlaceRole}
                                               : QList<int>()}
               && log == row_changed());
    SavedSystemsModel reloaded;
    expect("names: persist",
           reloaded.get(0).value("place").toMap() == a && reloaded.get(2).value("place").toMap() == b);
    log.clear();
    expect("names: nothing left to change needs no save", model.applyPlaceNames(19, "Iowa", counties) && log.isEmpty());
    expect("names: an unknown state changes nothing", model.applyPlaceNames(44, "Texas", {}) && log.isEmpty());
    expect("names: a name over the limit is not applied",
           model.applyPlaceNames(17, QString(129, QLatin1Char('x')), {})
               && model.get(3).value("place").toMap() == illinois_place());
    empty_systems(model);
}

/* The place-name cache fills a place whose ids are new on add() and update(), before the save; a place whose ids did
 * not change is left alone. */
void
test_place_name_cache() {
    SavedSystemsModel model;
    empty_systems(model);
    int fills = 0;
    model.setPlaceNameCache([&fills](QVariantMap& place) {
        ++fills;
        QVariantList states = place.value("states").toList();
        for (QVariant& state : states) {
            QVariantMap named = state.toMap();
            named.insert("name", named.value("stid").toInt() == 19 ? "Iowa" : "Illinois");
            state = named;
        }
        place.insert("states", states);
    });
    const QVariantMap unnamed{{"states", QVariantList{QVariantMap{{"stid", 19}}}}};
    expect("cache: add", model.add({{"name", "A"}, {"place", unnamed}}));
    expect("cache: add fills before the save",
           fills == 1
               && model.get(0).value("place").toMap().value("states").toList().value(0).toMap().value("name")
                      == "Iowa");
    {
        SavedSystemsModel reloaded;
        expect("cache: the fill was saved",
               reloaded.get(0).value("place").toMap().value("states").toList().value(0).toMap().value("name")
                   == "Iowa");
    }
    expect("cache: a rename", model.update(0, {{"name", "Renamed"}}));
    expect("cache: the same place ids", model.update(0, {{"place", unnamed}}));
    expect("cache: no fill when the ids did not change", fills == 1);
    expect("cache: new ids",
           model.update(0, {{"place", QVariantMap{{"states", QVariantList{QVariantMap{{"stid", 17}}}}}}}));
    expect("cache: update fills them",
           fills == 2
               && model.get(0).value("place").toMap().value("states").toList().value(0).toMap().value("name")
                      == "Illinois");
    expect("cache: a row without a place", model.add({{"name", "Manual"}}) && fills == 2);
    model.setPlaceNameCache({});
    empty_systems(model);
}

/* @p place as a fresh import carries it: the same ids, no names and no county links. */
QVariantMap
ids_only(const QVariantMap& place) {
    QVariantList states;
    for (const QVariant& state : place.value("states").toList()) {
        states.append(QVariantMap{{"stid", state.toMap().value("stid")}});
    }
    QVariantList counties;
    for (const QVariant& county : place.value("counties").toList()) {
        counties.append(QVariantMap{{"ctid", county.toMap().value("ctid")}});
    }
    return {{"states", states}, {"counties", counties}, {"candidateStates", place.value("candidateStates")}};
}

/* An edit-mode re-import of the same site carries the same place ids without names (rr_site_place()). The names and
 * county links the row already had for those ids stay: whether the import listed the linked state itself (one
 * candidate) or not (several), and with the lookup cache empty (a later launch) or never consulted. A row whose names
 * never arrived (its save failed) takes them from the cache on that commit, though its ids did not change. */
void
test_reimport_keeps_place_names() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap single = iowa_place();
    single.insert("candidateStates", QVariantList{19});
    expect("re-import names: rows", model.add(grouped_site("SARA — North", 3, "/data/imports/old.csv"))
                                        && model.add(grouped_site("SARA — South", 4, "/data/imports/old.csv")));
    expect("re-import names: one candidate", model.update(1, {{"place", single}}));
    for (int row = 0; row < 2; ++row) {
        const QVariantMap stored = model.get(row).value("place").toMap();
        const QVariantMap reimport{{"groupCsvPath", "/data/imports/new.csv"},
                                   {"rrSid", 12},
                                   {"rrSiteId", model.get(row).value("rrSiteId")},
                                   {"siteName", "North"},
                                   {"place", ids_only(stored)}};
        expect("re-import names: the re-import saves", model.update(row, reimport));
        if (model.get(row).value("place").toMap() != stored) {
            DSD_FPRINTF(stderr, "re-import names: row %d lost its place names\n", row);
        }
        expect("re-import names: the stored names and links stay", model.get(row).value("place").toMap() == stored);
        SavedSystemsModel reloaded;
        expect("re-import names: and persist", reloaded.get(row).value("place").toMap() == stored);
    }
    expect("re-import names: an unchanged place sent again",
           model.update(0, {{"name", "SARA — North"}, {"place", ids_only(iowa_place())}})
               && model.get(0).value("place").toMap() == iowa_place());

    int fills = 0;
    model.setPlaceNameCache([&fills](QVariantMap& place) {
        ++fills;
        (void)SavedSystemsModel::namePlace(place, 19, QStringLiteral("Iowa"), {{907, QStringLiteral("Johnson")}});
    });
    expect("re-import names: with the cache too, the kept names are the same",
           model.update(1, {{"groupCsvPath", "/data/imports/newer.csv"}, {"place", ids_only(single)}})
               && model.get(1).value("place").toMap() == single);
    model.setPlaceNameCache({});
    const QVariantMap unnamed = ids_only(iowa_place());
    expect("re-import names: a row whose names never arrived", model.add({{"name", "Repeaters"}, {"place", unnamed}}));
    const int last = model.count() - 1;
    expect("re-import names: stays unnamed without a cache", model.get(last).value("place").toMap() == unnamed);
    fills = 0;
    model.setPlaceNameCache([&fills](QVariantMap& place) {
        ++fills;
        (void)SavedSystemsModel::namePlace(place, 19, QStringLiteral("Iowa"), {{907, QStringLiteral("Johnson")}});
    });
    expect("re-import names: the same ids again", model.update(last, {{"place", unnamed}}));
    expect("re-import names: the cache names it before the save",
           fills == 1 && model.get(last).value("place").toMap() == iowa_place());
    {
        SavedSystemsModel reloaded;
        expect("re-import names: the cache fill persists", reloaded.get(last).value("place").toMap() == iowa_place());
    }
    model.setPlaceNameCache({});
    empty_systems(model);
}

/* A re-import of another site at the same tuning, which RadioReference places nowhere, sends an empty place: that
 * clears the old site's place, on screen and on disk. An edit that sends no place key keeps the stored one. */
void
test_reimport_empty_place_clears() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("empty place: row", model.add(grouped_site("SARA — North", 3, "/data/imports/old.csv")));
    expect("empty place: placed",
           model.update(0, {{"place", iowa_place()}}) && model.get(0).value("place").toMap() == iowa_place());
    expect("empty place: no place key keeps it",
           model.update(0, {{"name", "SARA — North"}}) && model.get(0).value("place").toMap() == iowa_place());
    const QVariantMap other{{"rrSid", 12}, {"rrSiteId", 9}, {"siteName", "Other"}, {"place", QVariantMap()}};
    expect("empty place: the re-import saves", model.update(0, other));
    expect("empty place: the new site", model.get(0).value("rrSiteId").toInt() == 9
                                            && model.get(0).value("siteName").toString() == QStringLiteral("Other"));
    expect("empty place: the old site's place is gone", model.get(0).value("place").toMap().isEmpty());
    {
        SavedSystemsModel reloaded;
        expect("empty place: and stays gone", reloaded.get(0).value("place").toMap().isEmpty());
    }
    empty_systems(model);
}

/* A site's frequencies as an import stores them (rrSiteFreqsHz), in Hz. */
QVariantList
site_freqs(std::initializer_list<qint64> hz) {
    QVariantList out;
    for (const qint64 freq : hz) {
        out.append(freq);
    }
    return out;
}

/* grouped_site() that RadioReference lists at 851.0125 and 852.0125 MHz. */
QVariantMap
listed_site(const char* name, int site) {
    QVariantMap row = grouped_site(name, site);
    row.insert("rrSiteFreqsHz", site_freqs({852012500, 851012500}));
    return row;
}

/* A grouped site's frequencies (rrSiteFreqsHz) come back sorted, each once, from the model and from disk; a stored
 * value that is not a list of whole numbers in range is dropped on load (and the store saved so), and a row outside a
 * group keeps none. */
void
test_site_freqs_round_trip() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap row = grouped_site("Metro — North", 3);
    row.insert("rrSiteFreqsHz", site_freqs({852012500, 851012500, 852012500}));
    expect("site freqs: a site with frequencies", model.add(row));
    const QVariantList want = site_freqs({851012500, 852012500});
    expect("site freqs: sorted, each once", model.get(0).value("rrSiteFreqsHz").toList() == want);
    expect("site freqs: none is an empty list",
           model.add(grouped_site("Metro — South", 4)) && model.get(1).value("rrSiteFreqsHz").toList().isEmpty());
    {
        SavedSystemsModel reloaded;
        expect("site freqs: persist", reloaded.get(0).value("rrSiteFreqsHz").toList() == want);
    }
    expect("site freqs: the bounds are kept",
           SavedSystemsModel::validSiteFreqsHz(QVariantList{100000, 2147483647.0}) == site_freqs({100000, 2147483647}));
    const QString store = QStringLiteral("saved_systems.json");
    const auto stored = [](const QJsonValue& freqs, int sid) {
        return QJsonObject{{"uid", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                           {"name", "Restored"},
                           {"rrSid", sid},
                           {"rrSiteId", sid > 0 ? 7 : 0},
                           {"rrSiteFreqsHz", freqs}};
    };
    const QJsonArray malformed{
        stored(QJsonArray{851012500, true}, 12),     stored(QJsonArray{851012500.5}, 12),
        stored(QJsonArray{"851012500"}, 12),         stored(QJsonArray{99999}, 12),
        stored(QJsonArray{2147483648.0}, 12),        stored(QJsonValue(QStringLiteral("851012500")), 12),
        stored(QJsonObject{{"hz", 851012500}}, 12),  stored(QJsonArray{852012500.0, 851012500}, 12),
        stored(QJsonArray{851012500, 852012500}, 0),
    };
    expect("site freqs: a restored store", json_store_save_array(store, malformed));
    {
        SavedSystemsModel restored;
        bool dropped = true;
        for (int i = 0; i < 7; ++i) {
            dropped = dropped && restored.get(i).value("rrSiteFreqsHz").toList().isEmpty();
        }
        expect("site freqs: a bool, a fraction, text, a value out of range or no list is dropped", dropped);
        expect("site freqs: whole doubles are kept, sorted", restored.get(7).value("rrSiteFreqsHz").toList() == want);
        expect("site freqs: a row in no group keeps none", restored.get(8).value("rrSiteFreqsHz").toList().isEmpty());
    }
    const QJsonArray repaired = json_store_load_array(store);
    expect("site freqs: the repairs are saved without an edit",
           repaired.at(0).toObject().value("rrSiteFreqsHz").toArray().isEmpty()
               && repaired.at(5).toObject().value("rrSiteFreqsHz").toArray().size() == 0
               && repaired.at(7).toObject().value("rrSiteFreqsHz").toArray().first().toDouble() < 851100000.0
               && repaired.at(8).toObject().value("rrSiteFreqsHz").toArray().isEmpty());
    SavedSystemsModel cleanup;
    empty_systems(cleanup);
}

/* A map as a record of the shared library. */
dsd_library::Fields
record_fields(const QVariantMap& map) {
    const QByteArray text = QJsonDocument(QJsonArray{QJsonObject::fromVariantMap(map)}).toJson();
    return dsd_library::split_rows(dsd_library::Store::Systems, text.constData(), static_cast<size_t>(text.size()), "")
        .rows.at(0)
        .fields;
}

/* What the window's rule says, and that of the library, which is the same. */
bool
ends_site(const QVariantMap& previous, const QVariantMap& draft) {
    const bool ends = SavedSystemsModel::tuningChangeEndsSite(previous, draft);
    expect("rule: the library says the same",
           dsd_library::tuning_change_ends_site(record_fields(previous), record_fields(draft)) == ends);
    return ends;
}

/* The one rule for whether an edit ends the imported site (tuningChangeEndsSite()): an omitted field is unchanged,
 * the frequency compares as the Hz it tunes, another frequency of the site keeps it while nothing else changed. */
void
test_tuning_change_ends_site() {
    const SavedSystemsModel model;
    const QVariantMap previous{{"freqMhz", "851.0125"},
                               {"decodeFlag", "-ft"},
                               {"chanCsvPath", "/data/imports/chan.csv"},
                               {"rrSiteFreqsHz", site_freqs({851012500, 852012500})}};
    const auto ends = [&](const QVariantMap& draft) { return ends_site(previous, draft); };
    expect("rule: nothing carried is no change", !ends({}) && !ends({{"name", "Renamed"}}));
    expect("rule: the same text is no change", !ends({{"freqMhz", "851.0125"}, {"decodeFlag", "-ft"}}));
    expect("rule: another spelling of the same Hz is no change (B2)",
           !ends({{"freqMhz", "851.01250"}}) && !ends({{"freqMhz", " +851.0125 "}}));
    expect("rule: another frequency the site lists keeps it", !ends({{"freqMhz", "852.0125"}}));
    expect("rule: with another field changed it ends",
           ends({{"freqMhz", "852.0125"}, {"decodeFlag", "-fs"}})
               && ends({{"freqMhz", "852.0125"}, {"chanCsvPath", "/data/imports/other.csv"}}));
    expect("rule: a frequency the site does not list ends it", ends({{"freqMhz", "853.0125"}}));
    expect("rule: one Hz apart is another frequency", ends({{"freqMhz", "852.012501"}}));
    expect("rule: a frequency that tunes nothing ends it", ends({{"freqMhz", "852.0125M"}}) && ends({{"freqMhz", ""}}));
    expect("rule: any other watched field ends it",
           ends({{"decodeFlag", "-fs"}}) && ends({{"keyCsvHex", true}}) && ends({{"groupCsvPath", "/g.csv"}}));
    expect("rule: two empty frequency fields are no change",
           !ends_site({{"freqMhz", ""}}, {{"freqMhz", ""}}) && !ends_site({}, {{"freqMhz", ""}}));
    QVariantMap unparsed = previous;
    unparsed.insert("freqMhz", "851.0125 MHz");
    expect("rule: a stored text that tunes nothing cannot match a listed frequency",
           ends_site(unparsed, {{"freqMhz", "851.0125"}}));
    QVariantMap unlisted = previous;
    unlisted.remove("rrSiteFreqsHz");
    expect("rule: a site without its frequencies keeps today's rule",
           ends_site(unlisted, {{"freqMhz", "852.0125"}}) && !ends_site(unlisted, {{"freqMhz", "851.01250"}}));
    expect("rule: the import fields name every provenance field",
           model.importProvenanceFields()
               == QStringList{"rrSid", "rrSiteId", "siteName", "siteLat", "siteLon", "hasSitePos", "place",
                              "rrSiteFreqsHz"});
}

/* An ordinary edit (D8, B2): another spelling of the frequency, or another frequency RadioReference lists for the site,
 * keeps the row's site, its avoid and its place; any other frequency, or a listed one with another change, ends it as
 * before, and so does a retune of a row that keeps no frequencies. */
void
test_update_keeps_site_on_listed_freq() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("listed: a site", model.add(listed_site("Metro — North", 3)));
    expect("listed: another spelling saves", model.update(0, {{"freqMhz", "851.01250"}}));
    expect("listed: another spelling keeps the site (B2)", site_kept(model.get(0), 3));
    expect("listed: a listed frequency saves", model.update(0, {{"freqMhz", "852.0125"}}));
    expect("listed: a listed frequency keeps the site",
           site_kept(model.get(0), 3) && model.get(0).value("freqMhz") == "852.0125"
               && model.get(0).value("rrSiteFreqsHz").toList() == site_freqs({851012500, 852012500}));
    {
        SavedSystemsModel reloaded;
        expect("listed: and persists", site_kept(reloaded.get(0), 3));
    }
    expect("listed: an unlisted frequency saves", model.update(0, {{"freqMhz", "853.0125"}}));
    expect("listed: an unlisted frequency ends the site",
           geography_cleared(model.get(0)) && model.get(0).value("rrSiteFreqsHz").toList().isEmpty());

    expect("listed: a second site", model.add(listed_site("Metro — North", 4)));
    expect("listed: one Hz off", model.update(1, {{"freqMhz", "852.012501"}}) && geography_cleared(model.get(1)));
    expect("listed: a third site", model.add(listed_site("Metro — North", 5)));
    expect("listed: a listed frequency with a new decode flag",
           model.update(2, {{"freqMhz", "852.0125"}, {"decodeFlag", "-fs"}}) && geography_cleared(model.get(2)));
    expect("listed: a site with no frequencies", model.add(grouped_site("Metro — North", 6)));
    expect("listed: its retune ends it as before",
           model.update(3, {{"freqMhz", "852.0125"}}) && geography_cleared(model.get(3)));
    expect("listed: a fourth site", model.add(listed_site("Metro — North", 7)));
    expect("listed: a frequency that tunes nothing ends it",
           model.update(4, {{"freqMhz", "abc"}}) && geography_cleared(model.get(4)));
    empty_systems(model);
}

/* Two sites of one system list disjoint frequencies: each keeps only its own, so a retune of one onto the other's
 * frequency ends it. */
void
test_site_freqs_disjoint_sites() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap north = grouped_site("Metro — North", 3);
    north.insert("rrSiteFreqsHz", site_freqs({851012500, 851512500}));
    QVariantMap south = grouped_site("Metro — South", 4);
    south.insert("freqMhz", "852.0125");
    south.insert("rrSiteFreqsHz", site_freqs({852012500, 852512500}));
    expect("disjoint: two sites", model.add(north) && model.add(south));
    expect("disjoint: north on its own other frequency",
           model.update(0, {{"freqMhz", "851.5125"}}) && site_kept(model.get(0), 3));
    expect("disjoint: south on north's frequency ends south",
           model.update(1, {{"freqMhz", "851.0125"}}) && geography_cleared(model.get(1)));
    expect("disjoint: north is untouched", site_kept(model.get(0), 3));
    empty_systems(model);
}

/* A1, B4: an edit-mode re-import says what it is. An accepted re-import of another site at the same tuning replaces
 * the old site as a unit, its avoid included (B4); of the same site, it keeps the avoid and replaces the rest, its
 * frequencies too (never merged); a rejected one, or one without a usable site, keeps none of either site's provenance
 * but a place the import gave; an unknown intent is refused. */
void
test_reimport_intent() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("intent: an avoided site", model.add(listed_site("Metro — North", 3)));
    QVariantMap other{{"importIntent", "accepted"},
                      {"freqMhz", "851.0125"},
                      {"decodeFlag", "-ft"},
                      {"rrSid", 12},
                      {"rrSiteId", 9},
                      {"siteName", "South"},
                      {"siteLat", 40.5},
                      {"siteLon", -90.25},
                      {"hasSitePos", true},
                      {"place", illinois_place()},
                      {"rrSiteFreqsHz", site_freqs({851012500})}};
    expect("intent: another site accepted at the same tuning", model.update(0, other));
    QVariantMap row = model.get(0);
    expect("intent: the other site's identity", row.value("rrSiteId").toInt() == 9 && row.value("siteName") == "South"
                                                    && row.value("place").toMap() == illinois_place());
    expect("intent: the old site's avoid does not carry (B4)", !row.value("avoidSite").toBool());
    expect("intent: its frequencies replace the old site's",
           row.value("rrSiteFreqsHz").toList() == site_freqs({851012500}));
    expect("intent: the intent is never stored", !row.contains("importIntent"));

    expect("intent: avoided again", model.setAvoidSite(0, true));
    QVariantMap same = other;
    same.insert("siteName", "South Hills");
    same.insert("rrSiteFreqsHz", site_freqs({852512500}));
    same.remove("place");
    expect("intent: the same site accepted again", model.update(0, same));
    row = model.get(0);
    expect("intent: the same site keeps its avoid", row.value("avoidSite").toBool()
                                                        && row.value("rrSiteId").toInt() == 9
                                                        && row.value("siteName") == "South Hills");
    expect("intent: its frequencies are replaced, not merged",
           row.value("rrSiteFreqsHz").toList() == site_freqs({852512500}));
    expect("intent: a provenance field it does not carry goes with the rest", row.value("place").toMap().isEmpty());

    QVariantMap rejected = other;
    rejected.insert("importIntent", "rejected");
    expect("intent: a rejected re-import", model.update(0, rejected));
    row = model.get(0);
    expect("intent: a rejected re-import keeps no site",
           row.value("rrSid").toInt() == 0 && row.value("rrSiteId").toInt() == 0 && !row.value("avoidSite").toBool()
               && row.value("siteName").toString().isEmpty() && !row.value("hasSitePos").toBool()
               && row.value("rrSiteFreqsHz").toList().isEmpty());
    expect("intent: but the place it gave", row.value("place").toMap() == illinois_place());

    expect("intent: a site again", model.add(listed_site("Metro — North", 4)));
    QVariantMap siteless = other;
    siteless.insert("rrSiteId", 0);
    siteless.remove("place");
    expect("intent: an accepted import without a site", model.update(1, siteless));
    expect("intent: clears the old site as a rejected one does",
           geography_cleared(model.get(1)) && model.get(1).value("rrSiteFreqsHz").toList().isEmpty());

    expect("intent: a site to refuse an edit on", model.add(listed_site("Metro — North", 5)));
    QVariantMap unknown = other;
    unknown.insert("importIntent", "maybe");
    expect("intent: an unknown intent is refused", !model.update(2, unknown) && site_kept(model.get(2), 5));
    QVariantMap none = other;
    none.insert("importIntent", "none");
    none.insert("freqMhz", "851.01250");
    expect("intent: none is an ordinary edit", model.update(2, none) && model.get(2).value("rrSiteId").toInt() == 9
                                                   && model.get(2).value("avoidSite").toBool());
    empty_systems(model);
}

/* r2 finding 1: an avoided site A saved at 851.0125 MHz; the user re-imports mapless site B at 852 MHz, then edits the
 * draft back to 851.0125, which B does not list. The draft compared with B ends B, so the re-import is rejected, and
 * A's identity and avoid go too: the row was never compared with A's own frequencies. */
void
test_reimport_rejected_back_to_old_frequency() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap siteA = grouped_site("Metro — North", 3);
    siteA.insert("rrSiteFreqsHz", site_freqs({851012500}));
    expect("851-852-851: site A", model.add(siteA));
    // What the wizard compares the draft with: B's answers, and the row's own for what B does not answer.
    QVariantMap importedB = model.get(0);
    for (const auto& field :
         std::initializer_list<std::pair<const char*, QVariant>>{{"freqMhz", "852"},
                                                                 {"decodeFlag", "-ft"},
                                                                 {"chanCsvPath", ""},
                                                                 {"groupCsvPath", ""},
                                                                 {"rrSid", 12},
                                                                 {"rrSiteId", 9},
                                                                 {"rrSiteFreqsHz", site_freqs({852000000})}}) {
        importedB.insert(QLatin1String(field.first), field.second);
    }
    // The wizard's draft: the row's fields as edited, none of a site's provenance (a rejected import copies none).
    QVariantMap draft = model.get(0);
    for (const QString& key : model.importProvenanceFields()) {
        draft.remove(key);
    }
    draft.remove("avoidSite");
    draft.insert("freqMhz", "851.0125");
    expect("851-852-851: the draft ends B", model.tuningChangeEndsSite(importedB, draft));
    expect("851-852-851: though it is A's own frequency", !model.tuningChangeEndsSite(model.get(0), draft));
    draft.insert("importIntent", "rejected");
    expect("851-852-851: the rejected re-import saves", model.update(0, draft));
    expect("851-852-851: A's identity and avoid are gone",
           geography_cleared(model.get(0)) && model.get(0).value("rrSiteFreqsHz").toList().isEmpty());
    {
        SavedSystemsModel reloaded;
        expect("851-852-851: and stay gone", geography_cleared(reloaded.get(0)));
    }
    empty_systems(model);
}

/* addAll() takes update()'s import intents per row: an accepted site keeps what it carries, a rejected one only its
 * place, and an unknown intent refuses every row. */
void
test_add_all_import_intent() {
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap accepted = listed_site("Metro — North", 3);
    accepted.insert("importIntent", "accepted");
    accepted.remove("avoidSite");
    QVariantMap rejected = listed_site("Metro — North", 4);
    rejected.insert("importIntent", "rejected");
    QVariantMap plain = listed_site("Metro — North", 5);
    expect("add intents: three rows", model.addAll({accepted, rejected, plain}, QString()) == 0 && model.count() == 3);
    expect("add intents: the accepted site with its frequencies",
           model.get(0).value("rrSiteId").toInt() == 3
               && model.get(0).value("rrSiteFreqsHz").toList() == site_freqs({851012500, 852012500}));
    expect("add intents: the rejected site keeps only its place",
           model.get(1).value("rrSiteId").toInt() == 0 && model.get(1).value("rrSiteFreqsHz").toList().isEmpty()
               && !model.get(1).value("avoidSite").toBool() && model.get(1).value("place").toMap() == iowa_place());
    expect("add intents: a row without an intent as given", site_kept(model.get(2), 5));
    QVariantMap unknown = plain;
    unknown.insert("importIntent", "later");
    expect("add intents: an unknown intent adds nothing",
           model.addAll({plain, unknown}, QString()) < 0 && model.count() == 3);
    empty_systems(model);
    // An accepted site whose IDs are not whole numbers names no site: a bool read as 1 and a fraction rounded would
    // name another site, so each is saved as a rejected one is, with only its place.
    QVariantMap boolSid = listed_site("Metro — North", 3);
    boolSid.insert("importIntent", "accepted");
    boolSid.insert("rrSid", true);
    QVariantMap fractionSite = listed_site("Metro — North", 3);
    fractionSite.insert("importIntent", "accepted");
    fractionSite.insert("rrSiteId", 1.5);
    QVariantMap wholeDouble = listed_site("Metro — North", 3);
    wholeDouble.insert("importIntent", "accepted");
    wholeDouble.insert("rrSiteId", 4.0);
    QVariantMap text = listed_site("Metro — North", 3);
    text.insert("importIntent", "accepted");
    text.insert("rrSiteId", QStringLiteral("5"));
    expect("add intents: malformed IDs still add",
           model.addAll({boolSid, fractionSite, wholeDouble, text}, QString()) == 0 && model.count() == 4);
    expect("add intents: a bool system ID names no site",
           model.get(0).value("rrSid").toInt() == 0 && model.get(0).value("rrSiteId").toInt() == 0
               && model.get(0).value("rrSiteFreqsHz").toList().isEmpty());
    expect("add intents: a fractional site ID names no site",
           model.get(1).value("rrSiteId").toInt() == 0 && model.get(1).value("rrSiteFreqsHz").toList().isEmpty());
    expect("add intents: a whole double and an integer's text are that site",
           model.get(2).value("rrSiteId").toInt() == 4 && model.get(3).value("rrSiteId").toInt() == 5);
    empty_systems(model);
}

/* A row's frequencies go with the rest of its provenance (rr_provenance_cleared()): a removed or replaced library file
 * clears them, while the user's own talkgroup list removed from a site keeps them with its site. */
void
test_site_freqs_cleared_with_provenance() {
    expect("cleared: rr_provenance_cleared() empties the frequencies",
           dsd_qt::rr_provenance_cleared({{"rrSiteFreqsHz", site_freqs({851012500})}})
               .value("rrSiteFreqsHz")
               .toList()
               .isEmpty());
    const QString mine = QStringLiteral("/data/imports/talkgroups-0004.csv");
    const QString chan = QStringLiteral("/data/imports/chan-0004.csv");
    SavedSystemsModel model;
    empty_systems(model);
    QVariantMap own = listed_site("Metro — North", 3);
    own.insert("groupCsvPath", mine);
    QVariantMap mapped = listed_site("Metro — North", 4);
    mapped.insert("chanCsvPath", chan);
    expect("cleared: fixture", model.add(own) && model.add(mapped) && model.add(listed_site("Metro — North", 5)));
    expect("cleared: the user's list goes", model.clearCsvPath(mine, false));
    expect("cleared: its site keeps its frequencies",
           site_kept(model.get(0), 3)
               && model.get(0).value("rrSiteFreqsHz").toList() == site_freqs({851012500, 852012500}));
    expect("cleared: a library file replaced", model.invalidatePathProvenance(chan));
    expect("cleared: its site loses them",
           geography_cleared(model.get(1)) && model.get(1).value("rrSiteFreqsHz").toList().isEmpty());
    expect("cleared: a third site untouched", model.get(2).value("rrSiteFreqsHz").toList().size() == 2);
    empty_systems(model);
}

/* Update from RadioReference replaces a site's frequencies with what its record lists now (an empty list included),
 * never merging; a row that is no longer the site the refresh names, or a failed save, keeps its own. */
void
test_refresh_replaces_site_freqs() {
    SavedSystemsModel model;
    empty_systems(model);
    expect("refresh freqs: two sites",
           model.add(listed_site("Metro — North", 3)) && model.add(listed_site("Metro — North", 4)));
    const QString north = model.get(0).value("uid").toString();
    const QString south = model.get(1).value("uid").toString();
    SavedSystemsModel::SiteRefresh dropped{north, 12, 3, {{"rrSiteFreqsHz", site_freqs({851012500})}}};
    SavedSystemsModel::SiteRefresh moved{south, 12, 99, {{"rrSiteFreqsHz", site_freqs({853012500})}}};
    expect("refresh freqs: the save is blocked", block_systems_store());
    expect("refresh freqs: a failed save", model.refreshSites({dropped}) == -1);
    expect("refresh freqs: a failed save keeps the list", model.get(0).value("rrSiteFreqsHz").toList().size() == 2);
    expect("refresh freqs: the save is unblocked", unblock_systems_store());
    expect("refresh freqs: one applied", model.refreshSites({dropped, moved}) == 1);
    expect("refresh freqs: a frequency it no longer lists is gone",
           model.get(0).value("rrSiteFreqsHz").toList() == site_freqs({851012500}) && site_kept(model.get(0), 3));
    expect("refresh freqs: another site's record leaves a row alone",
           model.get(1).value("rrSiteFreqsHz").toList() == site_freqs({851012500, 852012500}));
    expect("refresh freqs: a retune to the dropped frequency ends the site now",
           model.update(0, {{"freqMhz", "852.0125"}}) && geography_cleared(model.get(0)));
    SavedSystemsModel::SiteRefresh none{south, 12, 4, {{"rrSiteFreqsHz", QVariantList()}}};
    expect("refresh freqs: an empty record", model.refreshSites({none}) == 1);
    expect("refresh freqs: replaces the list with none",
           model.get(1).value("rrSiteFreqsHz").toList().isEmpty() && site_kept(model.get(1), 4));
    empty_systems(model);
}

/* Add sites (issue #962) takes each site's frequencies with the rest of what the import gives of it. */
void
test_add_sites_carries_site_freqs() {
    SavedSystemsModel model;
    empty_systems(model);
    model.setSavedRowCheck([](const QVariantMap&) { return QString(); });
    QVariantMap lead = listed_site("Metro — North", 3);
    lead.insert("trunking", true);
    expect("add sites freqs: the lead", model.add(lead));
    QVariantMap site{{"freqMhz", "853.0125"},
                     {"decodeFlag", "-ft"},
                     {"trunking", true},
                     {"rrSid", 12},
                     {"rrSiteId", 8},
                     {"siteName", "East"},
                     {"rrSiteFreqsHz", site_freqs({853012500, 853512500})}};
    const QVariantMap added = model.addSitesLike(model.get(0).value("uid").toString(), model.siteGroupKey(0),
                                                 model.receiverIdentity(0), {site});
    expect("add sites freqs: added", added.value("ok").toBool() && model.count() == 2);
    expect("add sites freqs: the new site keeps its own frequencies",
           model.get(1).value("rrSiteFreqsHz").toList() == site_freqs({853012500, 853512500}));
    model.setSavedRowCheck({});
    empty_systems(model);
}

/* B9: a talkgroup list saved from a session attaches only while the row is still the RadioReference site the session
 * started, apart from the frequency rule: a re-import of another site at the same tuning is refused, as is another
 * frequency of the same site; another spelling of the frequency, or a refresh of the site's frequencies, attaches. */
void
test_attach_group_list_site_identity() {
    const QString path = QStringLiteral("/data/imports/talkgroups-0009.csv");
    SavedSystemsModel model;
    empty_systems(model);
    expect("attach id: a site", model.add(listed_site("Metro — North", 3)));
    const QString uid = model.get(0).value("uid").toString();
    const QVariantMap tuning = captured_tuning(model, 0);
    expect("attach id: the ids are captured", tuning.value("rrSid").toInt() == 12
                                                  && tuning.value("rrSiteId").toInt() == 3
                                                  && model.groupListAttachable(uid, tuning));
    QVariantMap noIds = tuning;
    noIds.remove("rrSiteId");
    expect("attach id: a request that captured no site is refused", !model.groupListAttachable(uid, noIds));

    expect("attach id: another spelling", model.update(0, {{"freqMhz", "851.01250"}}));
    expect("attach id: another spelling attaches", model.groupListAttachable(uid, tuning));
    expect("attach id: a refresh of the frequencies",
           model.refreshSites({{uid, 12, 3, {{"rrSiteFreqsHz", site_freqs({851012500})}}}}) == 1);
    expect("attach id: a refresh alone attaches", model.groupListAttachable(uid, tuning));

    QVariantMap other{{"importIntent", "accepted"}, {"rrSid", 12}, {"rrSiteId", 9}, {"siteName", "South"}};
    expect("attach id: another site re-imported at the same tuning", model.update(0, other));
    expect("attach id: another site is refused",
           !model.groupListAttachable(uid, tuning) && !model.attachGroupList(uid, path, tuning));

    expect("attach id: a second site", model.add(listed_site("Metro — North", 4)));
    const QString second = model.get(1).value("uid").toString();
    const QVariantMap before = captured_tuning(model, 1);
    expect("attach id: retuned to a frequency its site lists",
           model.update(1, {{"freqMhz", "852.0125"}}) && site_kept(model.get(1), 4));
    expect("attach id: another frequency of the site is refused", !model.groupListAttachable(second, before));
    empty_systems(model);
}

/* The receiver a saved site was given, every field the quick edit must keep around it. */
QVariantMap
receiver_site() {
    QVariantMap row = listed_site("Metro — North", 3);
    row.insert("sourceType", "usb");
    row.insert("rtlSerial", "abc");
    row.insert("host", "192.0.2.10");
    row.insert("port", 1234);
    row.insert("airspy", QVariantMap{{"serial", "0123456789ABCDEF"}, {"lna_gain", "5"}});
    row.insert("gainDb", 33);
    row.insert("ppm", "5");
    row.insert("biasTee", 0);
    row.insert("bandwidthKhz", 24);
    row.insert("hangtime", "2");
    row.insert("radioSettings", QVariantMap{{"squelch", "auto+6"}});
    row.insert("extraArgs", "-v 3");
    row.insert("chanCsvPath", "/data/imports/chan.csv");
    row.insert("keyCsvPath", "/data/imports/keys.csv");
    row.insert("encKeyType", "hex");
    row.insert("encKeyValue", "0A1B2C3D4E");
    return row;
}

/* @p row without the fields a receiver switch writes, for comparing everything else. */
QVariantMap
without_receiver(QVariantMap row) {
    for (const char* key : {"sourceType", "rtlSerial", "host", "port", "airspy", "opened"}) {
        row.remove(QLatin1String(key));
    }
    return row;
}

/* D6: the quick receiver switch writes the receiver kind and that kind's endpoint as the wizard's Source step does, and
 * nothing else: USB → RTL-TCP → Airspy → USB keeps the tuner settings, the site and the other kinds' fields; each
 * switch is one save, one dataChanged, then sitesChanged; one to what the row holds saves nothing. The checks see the
 * switched row with its own key. */
void
test_update_receiver_round_trip() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    QVariantList seen;
    model.setSavedRowCheck([&seen](const QVariantMap& system) {
        seen.append(system);
        return QString();
    });
    model.setReceiverOptionCheck([](const QVariantMap&, const QString&) { return QVariantMap(); });
    expect("switch: a USB site", model.add(receiver_site()));
    const QString uid = model.get(0).value("uid").toString();
    const QVariantMap kept = without_receiver(model.get(0));
    record_signals(model, log);

    QVariantMap result = model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", " 192.0.2.20 "}, {"port", "1235"}});
    QVariantMap row = model.get(0);
    expect("switch: to RTL-TCP", result.value("ok").toBool() && row.value("sourceType") == "rtltcp"
                                     && row.value("host") == "192.0.2.20" && row.value("port").toInt() == 1235);
    expect("switch: the dongle serial goes with USB", row.value("rtlSerial").toString().isEmpty());
    expect("switch: the Airspy settings stay for a switch back", row.value("airspy").toMap().value("lna_gain") == "5");
    expect("switch: everything else stays", without_receiver(row) == kept);
    expect("switch: one dataChanged, then sitesChanged", log == QStringList{"dataChanged", "sitesChanged"});
    expect("switch: the check saw the switched row with its key",
           seen.size() == 1 && seen.at(0).toMap().value("sourceType") == "rtltcp"
               && seen.at(0).toMap().value("encKeyValue") == "0A1B2C3D4E");

    const QVariantMap airspy{{"serial", "FEDCBA9876543210"}, {"gain_mode", "linearity"}, {"linearity_gain", "10"}};
    result = model.updateReceiver(uid, {{"kind", "airspy"}, {"airspy", airspy}});
    row = model.get(0);
    expect("switch: to Airspy", result.value("ok").toBool() && row.value("sourceType") == "airspy");
    expect("switch: its settings are one unit", row.value("airspy").toMap() == airspy);
    expect("switch: the rtl_tcp endpoint stays for a switch back",
           row.value("host") == "192.0.2.20" && row.value("port").toInt() == 1235);
    expect("switch: everything else still stays", without_receiver(row) == kept);

    result = model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", "def"}});
    row = model.get(0);
    expect("switch: back to USB", result.value("ok").toBool() && row.value("sourceType") == "usb"
                                      && row.value("rtlSerial") == "def" && row.value("airspy").toMap() == airspy);
    expect("switch: the round trip kept the tuner and the site",
           without_receiver(row) == kept && row.value("gainDb").toInt() == 33 && row.value("biasTee").toInt() == 0
               && site_kept(row, 3));
    {
        SavedSystemsModel reloaded;
        expect("switch: persists", reloaded.get(0).value("rtlSerial") == "def"
                                       && without_receiver(reloaded.get(0)) == kept
                                       && reloaded.keyValueForUid(uid) == QStringLiteral("0A1B2C3D4E"));
    }
    log.clear();
    expect("switch: to what it holds is no change",
           model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", "def"}}).value("ok").toBool() && log.isEmpty());
    expect("switch: an empty serial is any dongle",
           model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", ""}}).value("ok").toBool()
               && model.get(0).value("rtlSerial").toString().isEmpty());
    model.setSavedRowCheck({});
    model.setReceiverOptionCheck({});
    empty_systems(model);
}

/* Whether @p result refuses with @p reason and @p field. */
bool
refused(const QVariantMap& result, const char* reason, const char* field = "") {
    return !result.value("ok").toBool() && result.value("reason") == QLatin1String(reason)
           && result.value("field") == QLatin1String(field) && !result.value("message").toString().isEmpty();
}

/* D6, A2: every refusal of the quick receiver switch writes nothing and signals nothing. */
void
test_update_receiver_refusals() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    QString rowRefusal;
    QVariantMap optionConflict;
    expect("refuse: a USB site", model.add(receiver_site()));
    QVariantMap audio = receiver_site();
    audio.insert("sourceType", "tcp");
    audio.insert("rrSiteId", 4);
    expect("refuse: a TCP audio site", model.add(audio));
    QVariantMap twin = receiver_site();
    twin.insert("sourceType", "rtltcp");
    twin.insert("host", "192.0.2.30");
    twin.insert("port", 1240);
    expect("refuse: the same site on rtl_tcp", model.add(twin));
    const QString uid = model.get(0).value("uid").toString();
    const auto shown = [&model](int row) {
        QVariantMap map = model.get(row);
        map.remove("opened"); // another one each time
        return map;
    };
    const QVariantMap before = shown(0);
    const QVariantMap tcp{{"kind", "rtltcp"}, {"host", "192.0.2.20"}, {"port", 1235}};
    expect("refuse: no checks installed", refused(model.updateReceiver(uid, tcp), "start-refused"));
    model.setSavedRowCheck([&rowRefusal](const QVariantMap&) { return rowRefusal; });
    expect("refuse: no option check installed", refused(model.updateReceiver(uid, tcp), "start-refused"));
    model.setReceiverOptionCheck([&optionConflict](const QVariantMap&, const QString&) { return optionConflict; });
    record_signals(model, log);

    expect("refuse: a removed site",
           refused(model.updateReceiver(QStringLiteral("00000000-0000-4000-8000-000000000962"), tcp), "gone"));
    expect("refuse: a site on another source",
           refused(model.updateReceiver(model.get(1).value("uid").toString(), tcp), "unsupported"));
    for (const QVariant& kind : {QVariant(QStringLiteral("soapy")), QVariant(QString()), QVariant(3)}) {
        expect("refuse: a kind the switch does not offer",
               refused(model.updateReceiver(uid, {{"kind", kind}}), "invalid", "kind"));
    }
    expect("refuse: a dongle serial no spec can carry",
           refused(model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", "a:b"}}), "invalid", "rtlSerial"));
    expect("refuse: a host",
           refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "bad host"}, {"port", 1235}}), "invalid",
                   "host"));
    expect("refuse: no host",
           refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"port", 1235}}), "invalid", "host"));
    for (const QVariant& port : {QVariant(0), QVariant(70000), QVariant(QStringLiteral("1e3")), QVariant(1235.5)}) {
        expect("refuse: a port",
               refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "192.0.2.20"}, {"port", port}}),
                       "invalid", "port"));
    }
    expect("refuse: an Airspy serial",
           refused(model.updateReceiver(uid, {{"kind", "airspy"}, {"airspy", QVariantMap{{"serial", "xyz"}}}}),
                   "invalid", "airspy"));
    expect("refuse: an Airspy setting",
           refused(model.updateReceiver(uid, {{"kind", "airspy"}, {"airspy", QVariantMap{{"gain_mode", "turbo"}}}}),
                   "invalid", "airspy"));
    optionConflict = {{"field", "extraArgs"}, {"message", "The extra options choose the receiver."}};
    expect("refuse: options that choose the input", refused(model.updateReceiver(uid, tcp), "options", "extraArgs"));
    optionConflict.clear();
    rowRefusal = QStringLiteral("It would not start.");
    expect("refuse: a row that would not start as saved", refused(model.updateReceiver(uid, tcp), "start-refused"));
    rowRefusal.clear();
    expect(
        "refuse: the same site on the same receiver",
        refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "192.0.2.30"}, {"port", 1240}}), "duplicate"));
    expect("refuse: the store blocked", block_systems_store());
    expect("refuse: a failed save", refused(model.updateReceiver(uid, tcp), "not-saved"));
    expect("refuse: the store unblocked", unblock_systems_store());
    expect("refuse: nothing changed and nothing was signalled", shown(0) == before && log.isEmpty());
    {
        SavedSystemsModel reloaded;
        QVariantMap stored = reloaded.get(0);
        stored.remove("opened");
        expect("refuse: nothing was saved", stored == before);
    }
    expect(
        "refuse: the same site on another port is no duplicate",
        model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "192.0.2.30"}, {"port", 1241}}).value("ok").toBool());
    // A pair saved before (a restore, an older version): either copy saves unchanged, as a no-op.
    expect(
        "refuse: back to the other copy's server is a duplicate again",
        refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "192.0.2.30"}, {"port", 1240}}), "duplicate"));
    QVariantMap pair = twin;
    pair.remove("rtlSerial"); // a dongle serial on an rtl_tcp row would be cleared: a change, not a no-op
    expect("refuse: a pair saved before", model.add(pair));
    const QString pairUid = model.get(model.count() - 1).value("uid").toString();
    const QVariantMap pairBefore = shown(model.count() - 1);
    log.clear();
    expect(
        "refuse: a copy of the pair saves unchanged",
        model.updateReceiver(pairUid, {{"kind", "rtltcp"}, {"host", "192.0.2.30"}, {"port", 1240}}).value("ok").toBool()
            && shown(model.count() - 1) == pairBefore && log.isEmpty());
    expect(
        "refuse: a switch into that pair is still a duplicate",
        refused(model.updateReceiver(uid, {{"kind", "rtltcp"}, {"host", "192.0.2.30"}, {"port", 1240}}), "duplicate"));
    model.setSavedRowCheck({});
    model.setReceiverOptionCheck({});
    empty_systems(model);
}

/* Every insertion signal @p model sends, with its row range, in order, into @p log (declared before the model). */
void
record_inserts(SavedSystemsModel& model, QStringList& log) {
    const auto range = [&log](const char* name) {
        return [&log, name](const QModelIndex&, int first, int last) {
            log.append(QStringLiteral("%1 %2-%3").arg(QString::fromLatin1(name)).arg(first).arg(last));
        };
    };
    QObject::connect(&model, &SavedSystemsModel::rowsAboutToBeInserted, &model, range("rowsAboutToBeInserted"));
    QObject::connect(&model, &SavedSystemsModel::rowsInserted, &model, range("rowsInserted"));
    QObject::connect(&model, &SavedSystemsModel::sitesChanged, &model, [&log]() { log.append("sitesChanged"); });
    QObject::connect(&model, &SavedSystemsModel::countChanged, &model, [&log]() { log.append("countChanged"); });
}

/* One site of a per-site RadioReference import, as the wizard hands it over. */
QVariantMap
batch_site(int siteId, const QString& freq) {
    const QString site = QStringLiteral("Site %1").arg(siteId);
    return {{"name", QStringLiteral("SARA — ") + site},
            {"rrSid", 12},
            {"rrSiteId", siteId},
            {"siteName", site},
            {"freqMhz", freq},
            {"decodeFlag", "-f1"},
            {"trunking", true}};
}

QVariantList
batch_sites() {
    return {batch_site(16863, "851"), batch_site(48391, "852"), batch_site(70001, "853")};
}

bool
rows_are_sites(const SavedSystemsModel& model, int first, const QList<int>& siteIds) {
    if (model.count() != first + siteIds.size()) {
        return false;
    }
    for (int i = 0; i < siteIds.size(); ++i) {
        if (model.get(first + i).value("rrSiteId").toInt() != siteIds.at(i)) {
            return false;
        }
    }
    return true;
}

/* A per-site import saves every site in one save or none. A failed save adds no row and signals nothing; the
 * retry adds each site once. */
void
test_add_all_atomic_on_save_failure() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("add all: an earlier row", model.add({{"name", "Earlier"}}));
    record_inserts(model, log);
    expect("add all: store blocked", block_systems_store());
    expect("add all: a failed save reports -1", model.addAll(batch_sites(), QString()) == -1);
    expect("add all: a failed save adds no row", model.count() == 1);
    expect("add all: a failed save signals nothing", log.isEmpty());
    expect("add all: store unblocked", unblock_systems_store());
    {
        SavedSystemsModel reloaded;
        expect("add all: nothing of a failed batch is on disk", reloaded.count() == 1);
    }
    expect("add all: the retry answers the first new row", model.addAll(batch_sites(), QString()) == 1);
    expect("add all: the retry adds each site once", rows_are_sites(model, 1, {16863, 48391, 70001}));
    {
        SavedSystemsModel reloaded;
        expect("add all: the batch persists", rows_are_sites(reloaded, 1, {16863, 48391, 70001}));
    }
    // A store that fails once a row is in: a batch saved row by row would keep the rows before the failure.
    empty_systems(model);
    expect("part way: an earlier row", model.add({{"name", "Earlier"}}));
    bool blocked = false;
    const auto block = QObject::connect(&model, &SavedSystemsModel::rowsInserted, &model,
                                        [&blocked]() { blocked = blocked || block_systems_store(); });
    const int first = model.addAll(batch_sites(), QString());
    QObject::disconnect(block);
    expect("part way: store unblocked", !blocked || unblock_systems_store());
    expect("part way: the batch is saved whole or not at all",
           (first == 1 && rows_are_sites(model, 1, {16863, 48391, 70001})) || (first == -1 && model.count() == 1));
    SavedSystemsModel reloaded;
    expect("part way: the disk agrees", reloaded.count() == model.count());
    empty_systems(model);
}

/* A row the model refuses anywhere in the batch refuses all of it, before anything is saved. */
void
test_add_all_invalid_later_row() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("invalid: an earlier row", model.add({{"name", "Earlier"}}));
    record_inserts(model, log);
    QVariantList sites = batch_sites();
    QVariantMap refused = sites.at(2).toMap();
    refused.insert("radioSettings", QVariantMap{{"unknown", true}});
    sites[2] = refused;
    expect("invalid: a refused third row refuses the batch", model.addAll(sites, QString()) == -1);
    expect("invalid: a row that is no map refuses the batch",
           model.addAll({batch_site(16863, "851"), QStringLiteral("not a system")}, QString()) == -1);
    expect("invalid: an empty batch adds nothing", model.addAll({}, QString()) == -1);
    expect("invalid: no row was added", model.count() == 1);
    expect("invalid: and nothing signalled", log.isEmpty());
    SavedSystemsModel reloaded;
    expect("invalid: nothing was saved", reloaded.count() == 1);
}

/* With a key source, every row takes its retained key (addWithKeyFrom()'s rule) or the batch adds nothing. */
void
test_add_all_retained_key() {
    SavedSystemsModel model;
    empty_systems(model);
    const QString key = QString::number(17 * 3);
    expect("keyed: source", model.add({{"name", "Private source"}, {"encKeyType", "basic"}, {"encKeyValue", key}}));
    const QString sourceUid = model.get(0).value("uid").toString();
    // The wizard's draft carries the source's own fields, uid included, but never its key.
    QVariantList sites;
    for (const QVariant& site : batch_sites()) {
        QVariantMap keyed = model.get(0);
        keyed.insert(site.toMap());
        sites.append(keyed);
    }
    expect("keyed: a key type mismatch refuses the batch", [&]() {
        QVariantList mismatched = sites;
        QVariantMap last = mismatched.at(2).toMap();
        last.insert("encKeyType", "rc4");
        mismatched[2] = last;
        return model.addAll(mismatched, sourceUid) == -1;
    }());
    expect("keyed: a replacement value refuses the batch", [&]() {
        QVariantList replaced = sites;
        QVariantMap last = replaced.at(2).toMap();
        last.insert("encKeyValue", key);
        replaced[2] = last;
        return model.addAll(replaced, sourceUid) == -1;
    }());
    expect("keyed: an unknown source refuses the batch",
           model.addAll(sites, QUuid::createUuid().toString(QUuid::WithoutBraces)) == -1);
    expect("keyed: refused batches add nothing", model.count() == 1);
    expect("keyed: the batch is added", model.addAll(sites, sourceUid) == 1);
    SavedSystemsModel reloaded;
    expect("keyed: every site persists", rows_are_sites(reloaded, 1, {16863, 48391, 70001}));
    QStringList uids{sourceUid};
    for (int row = 1; row < reloaded.count(); ++row) {
        const QString uid = reloaded.get(row).value("uid").toString();
        expect("keyed: each site has a fresh identity", !uid.isEmpty() && !uids.contains(uid));
        uids.append(uid);
        expect("keyed: each site keeps the private key", reloaded.keyValueForUid(uid) == key);
        expect("keyed: the map hides it", !reloaded.get(row).contains("encKeyValue"));
    }

    empty_systems(model);
    if (dsd_qt::SharedLists::instance() != nullptr) {
        return; // the library takes no system whose profile it does not have
    }
    expect("profile: source", model.add({{"name", "Profiled"}, {"decryptionProfileUid", "profile-1"}}));
    const QString profiled = model.get(0).value("uid").toString();
    QVariantMap viaProfile = batch_site(16863, "851");
    viaProfile.insert("decryptionProfileUid", "profile-1");
    expect("profile: a source's profile carries the batch", model.addAll({viaProfile}, profiled) == 1);
    expect("profile: the site names the profile", model.get(1).value("decryptionProfileUid") == "profile-1");
    expect("profile: without a key", model.keyValueForUid(model.get(1).value("uid").toString()).isEmpty());
    QVariantMap own = batch_site(48391, "852");
    own.insert("encKeyType", "basic");
    own.insert("encKeyValue", QString::number(19 * 3));
    expect("own: without a source, keys come from the maps", model.addAll({own}, QString()) == 2);
    expect("own: the row keeps its own key",
           model.keyValueForUid(model.get(2).value("uid").toString()) == QString::number(19 * 3));
    empty_systems(model);
}

/* The batch inserts once, at the end, after its one save: one range, then sites and count; each row is filled from
 * the place-name cache before that save, and takes a fresh identity. */
void
test_add_all_one_insert_range() {
    QStringList log;
    SavedSystemsModel model;
    empty_systems(model);
    expect("range: first row", model.add({{"name", "First"}}));
    expect("range: second row", model.add({{"name", "Second"}}));
    record_inserts(model, log);
    int fills = 0;
    model.setPlaceNameCache([&fills](QVariantMap& place) {
        ++fills;
        place.insert("states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}});
    });
    const QString takenUid = model.get(0).value("uid").toString();
    QVariantList sites;
    for (const QVariant& site : batch_sites()) {
        QVariantMap placed = site.toMap();
        placed.insert("uid", takenUid);
        placed.insert("place", QVariantMap{{"states", QVariantList{QVariantMap{{"stid", 19}}}}});
        sites.append(placed);
    }
    expect("range: the first new row is answered", model.addAll(sites, QString()) == 2);
    expect("range: one insertion range, then sites and count",
           log == QStringList{"rowsAboutToBeInserted 2-4", "rowsInserted 2-4", "sitesChanged", "countChanged"});
    expect("range: every row was filled", fills == 3);
    QStringList uids;
    for (int row = 0; row < model.count(); ++row) {
        uids.append(model.get(row).value("uid").toString());
    }
    uids.removeDuplicates();
    expect("range: every row has its own identity", uids.size() == 5);
    model.setPlaceNameCache({});
    SavedSystemsModel reloaded;
    expect("range: the fill was saved",
           reloaded.count() == 5
               && reloaded.get(4).value("place").toMap().value("states").toList().value(0).toMap().value("name")
                      == "Iowa");
    empty_systems(model);
}

void
test_foundation_key_type_migration() {
    QJsonArray rows;
    rows.append(QJsonObject{{"encKeyType", 0}, {"encKeyValue", ""}});
    rows.append(QJsonObject{{"encKeyType", 0}, {"encKeyValue", "0"}});
    rows.append(QJsonObject{{"encKeyType", 2}, {"encKeyValue", "0"}});
    json_store_save_array(QStringLiteral("saved_systems.json"), rows);
    SavedSystemsModel model;
    expect("foundation blank key remains absent", model.get(0).value("encKeyType").toString().isEmpty());
    expect("foundation basic type converts", model.get(1).value("encKeyType").toString() == "basic");
    expect("foundation rc4 type converts", model.get(2).value("encKeyType").toString() == "rc4");
}

struct PinnedKey {
    const char* property;
    QVariant value; // differs from the default and passes the setter's sanitiser
    const char* key;
};

void
test_prefs_key_table(void) {
    clear_prefs_file();
    QStringList names;
    for (const AppPrefs::KeySpec& k : AppPrefs::keyTable()) {
        names.append(QString::fromLatin1(k.name));
    }
    expect("key table has no duplicate names", names.removeDuplicates() == 0);

    const PinnedKey pinned[] = {
        {"appearance", 2, "ui/appearance"},
        {"metricUnits", true, "ui/metricUnits"},
        {"onboardingDone", true, "ui/onboardingDone"},
        {"notificationExplained", true, "ui/notificationExplained"},
        {"backgroundListening", false, "listen/background"},
        {"screenMode", 2, "listen/screenMode"},
        {"screenDelaySec", 60, "listen/screenDelaySec"},
        {"autoStartOnAttach", true, "listen/autoStartOnAttach"},
        {"lastStartedKind", QStringLiteral("scan"), "listen/lastStartedKind"},
        {"lastStartedUid", QStringLiteral("uid-1"), "listen/lastStartedUid"},
        {"skipEncrypted", false, "decode/skipEncrypted"},
        {"persistTgLockouts", false, "decode/persistTgLockouts"},
        {"hangtimeSec", 5.5, "decode/hangtimeSec"},
        {"autoPpm", true, "decode/autoPpm"},
        {"relaxedCrc", true, "decode/relaxedCrc"},
        {"extraArgs", QStringLiteral("-x"), "decode/extraArgs"},
        {"gainDb", 41, "tuner/gainDb"},
        {"ppm", 7, "tuner/ppm"},
        {"bandwidthKhz", 96, "tuner/bandwidthKhz"},
        {"biasTee", true, "tuner/biasTee"},
        {"rrUsername", QStringLiteral("user"), "rr/username"},
        {"rrAppKey", QStringLiteral("appkey"), "rr/appKey"},
        {"exploreSourceType", QStringLiteral("usb"), "explore/sourceType"},
        {"exploreHost", QStringLiteral("host"), "explore/host"},
        {"explorePort", 4321, "explore/port"},
        {"exploreFreqMhz", QStringLiteral("851.5"), "explore/freqMhz"},
        {"searchSourceType", QStringLiteral("airspy"), "search/sourceType"},
        {"searchHost", QStringLiteral("host"), "search/host"},
        {"searchPort", 4321, "search/port"},
        {"searchHistoryRows", 5000, "search/historyRows"},
        {"searchHistoryDays", 7, "search/historyDays"},
        {"monitorDetailsExpanded", true, "monitor/detailsExpanded"},
        {"recordCalls", true, "recording/recordCalls"},
        {"recordUnknownOnly", true, "recording/recordUnknownOnly"},
        {"recordingLimitMb", 5000, "recording/limitMb"},
        {"analogMaxGapMs", 2000, "recording/analogMaxGapMs"},
        {"analogPrerollMs", 500, "recording/analogPrerollMs"},
        {"acceptedStartKind", QStringLiteral("scan"), "listen/acceptedStartKind"},
        {"acceptedStartUid", QStringLiteral("uid-2"), "listen/acceptedStartUid"},
        // Issue #697: a scan session's other lists, as accepted and as last started.
        {"acceptedStartCompanions", QStringList{QStringLiteral("uid-3"), QStringLiteral("uid-4")},
         "listen/acceptedStartCompanions"},
        {"lastStartedCompanions", QStringList{QStringLiteral("uid-3")}, "listen/lastStartedCompanions"},
        // Issue #644: the accepted scan session's targets.
        {"acceptedStartTargets",
         QVariantList{QVariantMap{{QStringLiteral("targetId"), QStringLiteral("t1")},
                                  {QStringLiteral("frequencyHz"), 851012500}}},
         "listen/acceptedStartTargets"},
        // Issue #801: the shortcuts pinned to Listen.
        {"pinned", QVariantList{QVariantMap{{QStringLiteral("kind"), QStringLiteral("search")}}}, "listen/pinned"},
        // Issue #646: the Listen tab last chosen.
        {"listenSection", QStringLiteral("explore"), "listen/section"},
        // Issue #830: whether DSD-neo's file browser opens before Android's picker.
        {"chooseFilesInApp", true, "ui/chooseFilesInApp"},
        // The saved-systems sort last chosen.
        {"systemsSort", QStringLiteral("nearest"), "listen/systemsSort"},
        // Issue #786: GPS roaming's switch and its two distances.
        {"roamingEnabled", true, "roaming/enabled"},
        {"roamingMaxDistanceKm", 50.0, "roaming/maxDistanceKm"},
        {"roamingMarginKm", 5.0, "roaming/marginKm"},
        // Issue #800: the map's tile source, age filter and view.
        {"mapTilesEnabled", true, "map/tilesEnabled"},
        {"mapTileUrl", QStringLiteral("https://tiles.example.org/{z}/{x}/{y}.png"), "map/tileUrl"},
        {"mapTileAttribution", QStringLiteral("Example tiles"), "map/tileAttribution"},
        {"mapAgeFilter", 900, "map/ageFilter"},
        {"mapViewport",
         QVariantMap{
             {QStringLiteral("latitude"), 22.5}, {QStringLiteral("longitude"), 45.0}, {QStringLiteral("zoom"), 12.0}},
         "map/viewport"},
        // Issue #899: the squelch a radio session's analog channels run while nothing sets one.
        {"squelch", QStringLiteral("auto+14"), "radio/squelch"},
        // Issue #901: compact view.
        {"compactView", true, "ui/compactView"},
        // Issue #924: the accepted session's receiver.
        {"acceptedStartReceiver", QVariantMap{{QStringLiteral("kind"), QStringLiteral("usb")}},
         "listen/acceptedStartReceiver"},
        // Issue #940: the I/Q capture limit, device-local.
        {"iqCaptureMaxMb", 2048, "capture/maxMb"},
    };
    QStringList covered;
    int writable = 0;
    {
        AppPrefs probe;
        const QMetaObject* mo = probe.metaObject();
        for (int i = mo->propertyOffset(); i < mo->propertyCount(); ++i) {
            writable += mo->property(i).isWritable() ? 1 : 0;
        }
    }
    expect("every writable property is pinned", writable == int(sizeof(pinned) / sizeof(pinned[0])));
    for (const PinnedKey& pin : pinned) {
        clear_prefs_file();
        {
            AppPrefs prefs;
            expect(pin.property, prefs.setProperty(pin.property, pin.value));
        }
        QSettings f = prefs_file();
        f.sync();
        expect(qPrintable(
                   QStringLiteral("%1 lands exactly on %2").arg(QLatin1String(pin.property), QLatin1String(pin.key))),
               f.allKeys() == QStringList{QString::fromLatin1(pin.key)});
        covered.append(QString::fromLatin1(pin.key));
    }
    // The location fix writes four keys together.
    clear_prefs_file();
    {
        AppPrefs prefs;
        prefs.setLocationFix(1.5, 2.5, QDateTime::currentMSecsSinceEpoch(), 7.0);
    }
    {
        QSettings f = prefs_file();
        f.sync();
        QStringList got = f.allKeys();
        got.sort();
        const QStringList want = {QStringLiteral("location/lastAccuracyM"), QStringLiteral("location/lastFixAt"),
                                  QStringLiteral("location/lastLat"), QStringLiteral("location/lastLon")};
        expect("setLocationFix writes exactly the four location keys", got == want);
        covered.append(want);
    }

    // Issue #924: the app receiver writes its kind and the chosen kind's own fields together.
    const struct {
        QVariantMap choice;
        QStringList keys;
    } receivers[] = {
        {{{"kind", "usb"}, {"rtlSerial", "00000102"}}, {"receiver/choice"}},
        {{{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", 1235}}, {"receiver/choice"}},
        {{{"kind", "airspy"}, {"airspy", QVariantMap{{"bias_tee", "1"}}}}, {"receiver/choice"}},
    };

    for (const auto& receiver : receivers) {
        clear_prefs_file();
        {
            AppPrefs prefs;
            expect("the receiver choice is stored", prefs.setAppReceiver(receiver.choice));
        }
        QSettings f = prefs_file();
        f.sync();
        QStringList got = f.allKeys();
        got.sort();
        expect(qPrintable(QStringLiteral("the %1 receiver writes exactly its keys")
                              .arg(receiver.choice.value("kind").toString())),
               got == receiver.keys);
        covered.append(receiver.keys);
    }
    covered.removeDuplicates();
    // The legacy keep-awake switch is read, never written: pin it through the migration.
    clear_prefs_file();
    {
        QSettings f = prefs_file();
        f.setValue(QStringLiteral("listen/keepAwake"), true);
        f.sync();
        AppPrefs prefs;
        expect("legacy listen/keepAwake drives the migrated screen mode",
               prefs.screenMode() == AppPrefs::ScreenAlwaysOn);
        covered.append(QStringLiteral("listen/keepAwake"));
    }
    QStringList sortedCovered = covered;
    QStringList sortedNames = names;
    sortedCovered.sort();
    sortedNames.sort();
    expect("pinned keys cover exactly the key table", sortedCovered == sortedNames);

    // Leave the state the replace checks below expect: one value per portable key.
    clear_prefs_file();
    {
        AppPrefs prefs;
        for (const PinnedKey& pin : pinned) {
            prefs.setProperty(pin.property, pin.value);
        }
        prefs.setLocationFix(1.5, 2.5, QDateTime::currentMSecsSinceEpoch(), 7.0);
        for (const auto& receiver : receivers) {
            prefs.setAppReceiver(receiver.choice);
        }
    }
    QSettings file = prefs_file();
    file.sync();
    expect("the pinned writes persist all but the legacy key", file.allKeys().size() == names.size() - 1);

    QStringList local;
    for (const AppPrefs::KeySpec& k : AppPrefs::keyTable()) {
        if (!k.portable) {
            local.append(QString::fromLatin1(k.name));
        }
    }
    local.sort();
    const QStringList wantLocal = {
        QStringLiteral("capture/maxMb"),
        QStringLiteral("listen/acceptedStartCompanions"),
        QStringLiteral("listen/acceptedStartKind"),
        QStringLiteral("listen/acceptedStartReceiver"),
        QStringLiteral("listen/acceptedStartTargets"),
        QStringLiteral("listen/acceptedStartUid"),
        QStringLiteral("listen/lastStartedCompanions"),
        QStringLiteral("listen/section"),
        QStringLiteral("listen/systemsSort"),
        QStringLiteral("location/lastAccuracyM"),
        QStringLiteral("location/lastFixAt"),
        QStringLiteral("location/lastLat"),
        QStringLiteral("location/lastLon"),
        QStringLiteral("map/ageFilter"),
        QStringLiteral("map/tileAttribution"),
        QStringLiteral("map/tileUrl"),
        QStringLiteral("map/tilesEnabled"),
        QStringLiteral("map/viewport"),
        QStringLiteral("monitor/detailsExpanded"),
        QStringLiteral("roaming/enabled"),
        QStringLiteral("ui/chooseFilesInApp"),
        QStringLiteral("ui/compactView"),
        QStringLiteral("ui/notificationExplained"),
        QStringLiteral("ui/onboardingDone"),
    };
    expect("device-local set is exactly the pinned one", local == wantLocal);
    const QStringList portable = AppPrefs::portableKeys();
    expect("portable keys are the table minus device-local",
           portable.size() + local.size() == names.size() && !portable.contains(QStringLiteral("ui/onboardingDone"))
               && !portable.contains(QStringLiteral("listen/section"))
               && !portable.contains(QStringLiteral("listen/systemsSort"))
               && !portable.contains(QStringLiteral("ui/compactView"))
               && portable.contains(QStringLiteral("listen/keepAwake"))
               && portable.contains(QStringLiteral("listen/lastStartedUid"))
               && portable.contains(QStringLiteral("rr/appKey"))
               && portable.contains(QStringLiteral("explore/sourceType"))
               && portable.contains(QStringLiteral("search/sourceType"))
               && portable.contains(QStringLiteral("search/host")) && portable.contains(QStringLiteral("search/port"))
               && portable.contains(QStringLiteral("search/historyRows"))
               && portable.contains(QStringLiteral("search/historyDays"))
               && portable.contains(QStringLiteral("recording/recordCalls"))
               && portable.contains(QStringLiteral("recording/recordUnknownOnly"))
               && portable.contains(QStringLiteral("recording/limitMb"))
               && portable.contains(QStringLiteral("recording/analogMaxGapMs"))
               && portable.contains(QStringLiteral("recording/analogPrerollMs"))
               && portable.contains(QStringLiteral("listen/pinned"))
               && portable.contains(QStringLiteral("roaming/maxDistanceKm"))
               && portable.contains(QStringLiteral("roaming/marginKm"))
               && portable.contains(QStringLiteral("radio/squelch"))
               && !portable.contains(QStringLiteral("roaming/enabled")));

    const QVariantMap before = AppPrefs::readPortable();
    expect("readPortable returns only portable keys", !before.isEmpty()
                                                          && !before.contains(QStringLiteral("location/lastLat"))
                                                          && !before.contains(QStringLiteral("ui/onboardingDone"))
                                                          && !before.contains(QStringLiteral("monitor/detailsExpanded"))
                                                          && !before.contains(QStringLiteral("listen/section"))
                                                          && !before.contains(QStringLiteral("ui/compactView")));
    for (auto it = before.constBegin(); it != before.constEnd(); ++it) {
        expect("readPortable key is portable", portable.contains(it.key()));
    }
    expect("readPortable reads stored values", before.value(QStringLiteral("rr/username")).toString() == "user"
                                                   && before.value(QStringLiteral("tuner/gainDb")).toInt() == 41);
    expect("readPortable omits absent keys", !before.contains(QStringLiteral("listen/keepAwake")));
    expect("readPortable carries the remembered radios",
           before.value(QStringLiteral("explore/sourceType")).toString() == "usb"
               && before.value(QStringLiteral("search/sourceType")).toString() == "airspy"
               && before.value(QStringLiteral("search/host")).toString() == "host"
               && before.value(QStringLiteral("search/port")).toInt() == 4321);
    // Issue #786: a backup carries roaming's distances, never its switch.
    expect("readPortable carries the roaming distances, not the switch",
           before.contains(QStringLiteral("roaming/maxDistanceKm"))
               && before.contains(QStringLiteral("roaming/marginKm"))
               && !before.contains(QStringLiteral("roaming/enabled")));
    // Issue #800 (spec 4.8): a backup carries none of the map's keys: the tile URL can hold a key, the view is a place
    // the user looked at.
    const QStringList mapKeys = {QStringLiteral("map/tilesEnabled"), QStringLiteral("map/tileUrl"),
                                 QStringLiteral("map/tileAttribution"), QStringLiteral("map/viewport"),
                                 QStringLiteral("map/ageFilter")};
    for (const QString& key : mapKeys) {
        expect(qPrintable(QStringLiteral("a backup leaves %1 out").arg(key)),
               file.contains(key) && !portable.contains(key) && !before.contains(key));
    }

    file.setValue(QStringLiteral("ui/onboardingDone"), true);
    file.setValue(QStringLiteral("location/lastLat"), 9.0);
    file.setValue(QStringLiteral("monitor/detailsExpanded"), true);
    file.setValue(QStringLiteral("listen/section"), QStringLiteral("explore"));
    file.setValue(QStringLiteral("ui/compactView"), true);
    file.sync();

    QVariantMap incoming;
    incoming.insert(QStringLiteral("tuner/gainDb"), 42);
    incoming.insert(QStringLiteral("rr/username"), QStringLiteral("restored"));
    incoming.insert(QStringLiteral("listen/keepAwake"), true);
    incoming.insert(QStringLiteral("ui/onboardingDone"), false);
    incoming.insert(QStringLiteral("monitor/detailsExpanded"), false);
    incoming.insert(QStringLiteral("listen/section"), QStringLiteral("scanLists"));
    // Issue #901: an edited backup's contrary compact view does not replace this device's.
    incoming.insert(QStringLiteral("ui/compactView"), false);
    incoming.insert(QStringLiteral("not/a/key"), 1);
    incoming.insert(QStringLiteral("search/sourceType"), QStringLiteral("airspy"));
    incoming.insert(QStringLiteral("search/port"), 5555);
    expect("replacePortable succeeds", AppPrefs::replacePortable(incoming));

    QSettings after = prefs_file();
    after.sync();
    expect("present portable keys are set", after.value(QStringLiteral("tuner/gainDb")).toInt() == 42
                                                && after.value(QStringLiteral("listen/keepAwake")).toBool());
    expect("absent portable keys are removed",
           !after.contains(QStringLiteral("tuner/ppm")) && !after.contains(QStringLiteral("explore/host")));
    expect("device-local keys are untouched",
           after.value(QStringLiteral("ui/onboardingDone")).toBool()
               && after.value(QStringLiteral("monitor/detailsExpanded")).toBool()
               && after.value(QStringLiteral("location/lastLat")).toInt() == 9
               && after.value(QStringLiteral("listen/section")).toString() == QStringLiteral("explore")
               && after.value(QStringLiteral("ui/compactView")).toBool());
    for (const QString& key : mapKeys) {
        expect(qPrintable(QStringLiteral("a restore leaves %1 as it was").arg(key)), after.contains(key));
    }
    expect("unknown keys are ignored", !after.contains(QStringLiteral("not/a/key")));
    {
        AppPrefs fresh;
        expect("a fresh AppPrefs reads the replaced values",
               fresh.gainDb() == 42 && fresh.rrUsername() == "restored" && fresh.ppm() == 0);
    }
    const QVariantMap again = AppPrefs::readPortable();
    expect("readPortable round-trips replacePortable",
           again.size() == 5 && again.value(QStringLiteral("tuner/gainDb")).toInt() == 42
               && again.value(QStringLiteral("search/sourceType")).toString() == "airspy"
               && again.value(QStringLiteral("search/port")).toInt() == 5555);
    {
        AppPrefs fresh;
        expect("a restored search radio reads back", fresh.searchSourceType() == QStringLiteral("airspy")
                                                         && fresh.searchPort() == 5555 && fresh.searchHost().isEmpty());
    }
    expect("empty replace clears portable keys",
           AppPrefs::replacePortable(QVariantMap()) && AppPrefs::readPortable().isEmpty());
    {
        // Issue #646: a restore without the Listen tab keeps the one this device chose.
        const AppPrefs fresh;
        expect("a restore without the Listen tab keeps the local one",
               fresh.listenSection() == QStringLiteral("explore"));
        // Issue #901: nor does one without compact view turn this device's off.
        expect("a restore without compact view keeps the local one", fresh.compactView());
    }
}

/* Issue #801: what `listen/pinned` holds after a write that is not the app's own. */
QVariantList
pinned_as_stored(const QVariant& raw) {
    clear_prefs_file();
    {
        QSettings f = prefs_file();
        f.setValue(QStringLiteral("listen/pinned"), raw);
        f.sync();
    }
    const AppPrefs prefs;
    return prefs.pinned();
}

QVariantMap
pin_of(const char* kind, const QString& uid = QString()) {
    return {{QStringLiteral("kind"), QLatin1String(kind)}, {QStringLiteral("uid"), uid}};
}

QString
pins_json(const QVariantList& pins) {
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(pins)).toJson(QJsonDocument::Compact));
}

QString
new_uid() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

/* The getter is the only validation a restored or hand-edited value gets (a backup carries the text as it is): text
 * that is no JSON array reads as no pins, and each pin keeps only a known kind with the UID it takes, once, at most
 * six of them. */
void
test_pinned_pref_sanitizes() {
    expect("pinned: nothing stored reads as none", pinned_as_stored(QVariant()).isEmpty());
    expect("pinned: text that is no JSON reads as none", pinned_as_stored(QStringLiteral("[{\"kind\":")).isEmpty());
    expect("pinned: a JSON object reads as none", pinned_as_stored(QStringLiteral("{\"kind\":\"search\"}")).isEmpty());
    // An unquoted hand edit: the ini reader splits it at its commas and strips its quotes.
    clear_prefs_file();
    {
        QFile ini(prefs_file().fileName());
        expect("pinned: ini file opens", ini.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ini.write("[listen]\npinned=[{\"kind\":\"search\"}, {\"kind\":\"explore\"}]\n");
    }
    expect("pinned: the unquoted edit reads back as a list",
           prefs_file().value(QStringLiteral("listen/pinned")).metaType().id() == QMetaType::QStringList);
    {
        const AppPrefs prefs;
        expect("pinned: an unquoted hand edit reads as none", prefs.pinned().isEmpty());
    }

    const QString uid = new_uid();
    const QString longScan(129, QLatin1Char('s'));
    const QString boundScan(128, QLatin1Char('b'));
    const QVariantList messy{
        pin_of("favorite", uid),
        pin_of("system", QStringLiteral("not-a-uuid")),
        pin_of("site", QStringLiteral("12")),
        pin_of("scan", QString()),
        pin_of("scan", longScan),
        QStringLiteral("search"),
        pin_of("system", QLatin1Char('{') + uid.toUpper() + QLatin1Char('}')),
        pin_of("system", uid),
        pin_of("search", QStringLiteral("ignored")),
        pin_of("scan", boundScan),
        pin_of("site", uid),
    };
    const QVariantList want{pin_of("system", uid), pin_of("search"), pin_of("scan", boundScan), pin_of("site", uid)};
    expect("pinned: unknown kinds, bad UIDs and repeats dropped, UUIDs in the stored form, no UID on singletons",
           pinned_as_stored(pins_json(messy)) == want);

    QVariantList seven{pin_of("search"), pin_of("explore")};
    for (int i = 0; i < 5; ++i) {
        seven.append(pin_of("scan", QStringLiteral("list-%1").arg(i)));
    }
    const QVariantList six = pinned_as_stored(pins_json(seven));
    expect("pinned: seven read as the first six", six.size() == AppPrefs::kPinnedCap && six == seven.mid(0, 6));
}

/* The setter writes compact JSON the scalar-only backup carries; a reload, a backup's readPortable() and a restore's
 * replacePortable() give the same pins back. Writing none removes the key. */
void
test_pinned_pref_round_trip() {
    clear_prefs_file();
    const QVariantList pins{pin_of("system", new_uid()), pin_of("scan", QStringLiteral("list-1")), pin_of("explore")};
    {
        AppPrefs prefs;
        int notified = 0;
        QObject::connect(&prefs, &AppPrefs::pinnedChanged, &prefs, [&notified]() { notified++; });
        prefs.setPinned(pins);
        prefs.setPinned(pins);
        expect("pinned: a write notifies once, a repeat not at all", notified == 1);
        prefs.setProperty("lastStartedKind", QStringLiteral("saved"));
    }
    {
        QSettings f = prefs_file();
        f.sync();
        expect("pinned: stored as one compact JSON string",
               f.value(QStringLiteral("listen/pinned")).metaType().id() == QMetaType::QString
                   && f.value(QStringLiteral("listen/pinned")).toString() == pins_json(pins));
    }
    const QVariantMap portable = AppPrefs::readPortable();
    expect("pinned: a backup reads the text",
           portable.value(QStringLiteral("listen/pinned")).toString() == pins_json(pins));
    clear_prefs_file();
    expect("pinned: a restore writes it back", AppPrefs::replacePortable(portable));
    {
        AppPrefs prefs;
        expect("pinned: a restore reads the same pins", prefs.pinned() == pins);
        prefs.setPinned({});
    }
    expect("pinned: none removes the key", !prefs_file().contains(QStringLiteral("listen/pinned")));
}

/* The pins as they are stored: in the window's own file, or in the library, which is read for it. */
QVariantList
stored_pins() {
    if (dsd_qt::SharedLists* const lists = dsd_qt::SharedLists::instance()) {
        lists->readAgain();
    }
    return AppPrefs().pinned();
}

/* A pins fixture: the live prefs and both models emptied, then a ListenPins over them. */
struct PinsWorld {
    AppPrefs prefs;
    SavedSystemsModel systems;
    ScanListsModel lists;

    PinsWorld() {
        clear_prefs_file();
        empty_systems(systems);
        while (lists.count() && lists.remove(0)) {}
        expect("pins: the lists empty", lists.count() == 0);
        prefs.setPinned({}); // those of the library are not in the file
        expect("pins: none are left", prefs.pinned().isEmpty());
    }

    QString
    system(const QString& name, int sid = 0, int siteId = 0, const QString& siteName = QString(),
           const QString& groupCsv = QString()) {
        expect("pins: add system", systems.add({{"name", name},
                                                {"freqMhz", QStringLiteral("851.%1").arg(systems.count())},
                                                {"rrSid", sid},
                                                {"rrSiteId", siteId},
                                                {"siteName", siteName},
                                                {"groupCsvPath", groupCsv}}));
        return systems.get(systems.count() - 1).value("uid").toString();
    }

    /* A RadioReference site saved for @p receiver (its sourceType and the fields naming the device). */
    QString
    site(const QString& name, int sid, int siteId, const QString& siteName, const QVariantMap& receiver) {
        QVariantMap row{{"name", name},
                        {"freqMhz", QStringLiteral("851.%1").arg(systems.count())},
                        {"rrSid", sid},
                        {"rrSiteId", siteId},
                        {"siteName", siteName}};
        for (auto it = receiver.cbegin(); it != receiver.cend(); ++it) {
            row.insert(it.key(), it.value());
        }
        expect("pins: add site", systems.add(row));
        return systems.get(systems.count() - 1).value("uid").toString();
    }

    QString
    list(const QString& name) {
        expect("pins: add list", lists.add({{"name", name}}));
        return lists.get(lists.count() - 1).value("uid").toString();
    }
};

QVariantMap
entry_for(const ListenPins& pins, const QString& key) {
    for (const QVariant& entry : pins.entries()) {
        if (entry.toMap().value("key").toString() == key) {
            return entry.toMap();
        }
    }
    return {};
}

/* Notes whether @p pins changes its entries while @p saved() says the departing row is still in its model, or names
 * @p gone: a removal's prune must land once the row is gone, outside the model's removal. */
struct EntriesWatch {
    bool early = false;
    QMetaObject::Connection connection;

    EntriesWatch(ListenPins& pins, const std::function<bool()>& saved, const QString& gone) {
        connection = QObject::connect(&pins, &ListenPins::entriesChanged, &pins, [this, &pins, saved, gone]() {
            for (const QVariant& entry : pins.entries()) {
                early = early || entry.toMap().value("label").toString() == gone;
            }
            early = early || saved();
        });
    }

    ~EntriesWatch() { QObject::disconnect(connection); }

    EntriesWatch(const EntriesWatch&) = delete;
    EntriesWatch& operator=(const EntriesWatch&) = delete;
};

QStringList
pin_keys(const ListenPins& pins) {
    QStringList keys;
    for (const QVariant& entry : pins.entries()) {
        keys.append(entry.toMap().value("key").toString());
    }
    return keys;
}

/* A system pin stands for its card: a group's card is pinned through any of its sites, and a site in no group is its
 * own card, so a site pin of it pins that card too. Pinning is idempotent and never touches what Listen last
 * started. */
void
test_pin_unpin_is_pinned() {
    PinsWorld w;
    const QString solo = w.system("Solo");
    const QString lead = w.system("County", 7, 1, "North");
    const QString second = w.system("County", 7, 2, "South");
    const QString third = w.system("County", 7, 3, "East");
    const QString list = w.list("Patrol");
    w.prefs.setLastStartedKind(QStringLiteral("scan"));
    w.prefs.setLastStartedUid(QStringLiteral("last-uid"));
    ListenPins pins(&w.prefs, &w.systems, &w.lists);

    expect("pins: a system pins", pins.pin("system", solo).isEmpty() && pins.isPinned("system", solo));
    expect("pins: a system pin is no site pin", !pins.isPinned("site", solo));
    expect("pins: pinning again changes nothing", pins.pin("system", solo).isEmpty() && pins.count() == 1);

    expect("pins: a group pins through one of its sites", pins.pin("system", second).isEmpty());
    expect("pins: the group's card is pinned through its lead",
           pins.isPinned("system", lead) && pins.isPinned("system", third));
    expect("pins: pinning the card through another site is a repeat",
           pins.pin("system", lead).isEmpty() && pins.count() == 2);
    expect("pins: a group's system pin is no site pin", !pins.isPinned("site", second));
    pins.unpin("system", lead);
    expect("pins: unpinning the card through its lead removes the pin",
           !pins.isPinned("system", second) && pins.count() == 1);

    expect("pins: one site of a group pins", pins.pin("site", third).isEmpty() && pins.isPinned("site", third));
    expect("pins: a grouped site's pin does not pin its card",
           !pins.isPinned("system", lead) && !pins.isPinned("system", third));

    pins.unpin("system", solo);
    expect("pins: a standalone site pins", pins.pin("site", solo).isEmpty());
    expect("pins: a standalone site's pin pins its card", pins.isPinned("system", solo));
    pins.unpin("system", solo);
    expect("pins: unpinning the card removes its site pin", !pins.isPinned("site", solo) && pins.count() == 1);

    expect("pins: a scan list pins", pins.pin("scan", list).isEmpty() && pins.isPinned("scan", list));
    expect("pins: Signal search pins without a UID",
           pins.pin("search", QStringLiteral("any")).isEmpty() && pins.isPinned("search", QString()));
    expect("pins: Explore pins", pins.pin("explore", QString()).isEmpty() && pins.isPinned("explore", QString()));
    expect("pins: entries in pinned order, keyed kind:uid",
           pin_keys(pins)
               == QStringList{"site:" + third, "scan:" + list, QStringLiteral("search:"), QStringLiteral("explore:")});
    pins.unpinKey(QStringLiteral("search:"));
    pins.unpin("scan", list);
    expect("pins: unpinKey and unpin remove one each",
           pin_keys(pins) == QStringList{"site:" + third, QStringLiteral("explore:")});

    expect("pins: an unsaved system is not found",
           pins.pin("system", new_uid()) == ListenPins::text(ListenPins::Text::NotFoundRefusal));
    expect("pins: an unsaved list is not found",
           pins.pin("scan", QStringLiteral("gone")) == ListenPins::text(ListenPins::Text::NotFoundRefusal));
    expect("pins: an unknown kind is not found",
           pins.pin("tool", QString()) == ListenPins::text(ListenPins::Text::NotFoundRefusal));
    expect("pins: a refusal stores nothing", pins.count() == 2);
    expect("pins: pinning leaves what Listen last started",
           w.prefs.lastStartedKind() == "scan" && w.prefs.lastStartedUid() == "last-uid");
    expect("pins: pins persist", stored_pins().size() == 2);
}

/* Six is the cap, and pins whose targets are missing count toward it: they are never dropped to make room. */
void
test_pin_full_refuses() {
    PinsWorld w;
    QStringList uids;
    for (int i = 0; i < 4; ++i) {
        uids.append(w.system(QStringLiteral("System %1").arg(i)));
    }
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    int fullChanges = 0;
    QObject::connect(&pins, &ListenPins::fullChanged, &pins, [&fullChanges]() { fullChanges++; });
    for (const QString& uid : uids) {
        expect("full: pin a system", pins.pin("system", uid).isEmpty());
    }
    expect("full: pin search", pins.pin("search", QString()).isEmpty());
    expect("full: not full at five", !pins.full() && fullChanges == 0);
    expect("full: pin explore", pins.pin("explore", QString()).isEmpty());
    expect("full: full at six", pins.full() && pins.count() == ListenPins::kCap && fullChanges == 1);
    const QString extra = w.list("Patrol");
    expect("full: a seventh is refused",
           pins.pin("scan", extra) == ListenPins::text(ListenPins::Text::FullRefusal) && pins.count() == 6);
    expect("full: the refusal names the cap",
           ListenPins::text(ListenPins::Text::FullRefusal) == QStringLiteral("Pinned is full (6). Unpin one first."));
    expect("full: the views read the same cap", pins.property("cap").toInt() == 6 && ListenPins::cap() == 6);
    expect("full: pinning what is pinned still succeeds", pins.pin("system", uids.first()).isEmpty());

    QVariantList missing;
    for (int i = 0; i < 5; ++i) {
        missing.append(pin_of("system", new_uid()));
    }
    missing.append(pin_of("search"));
    w.prefs.setPinned(missing);
    expect("full: missing targets count", pins.full() && pins.count() == 6);
    expect("full: missing targets are not made room from",
           pins.pin("scan", extra) == ListenPins::text(ListenPins::Text::FullRefusal) && pins.count() == 6);
    pins.unpinKey(QStringLiteral("system:") + missing.first().toMap().value("uid").toString());
    expect("full: a missing pin unpins by key", !pins.full() && pins.count() == 5 && fullChanges == 2);
    expect("full: then the list pins", pins.pin("scan", extra).isEmpty() && pins.full());
}

/* Every source offers the same Pin to Listen: named for what it pins, Unpin once pinned (a group's card through any of
 * its sites), and disabled with the full reason while six are stored, except as Unpin. */
void
test_pin_action() {
    PinsWorld w;
    const QString lead = w.system("County", 7, 1, "North");
    const QString second = w.system("County", 7, 2, "South");
    const QString list = w.list("Patrol");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    using T = ListenPins::Text;
    const auto offers = [&pins](const QString& kind, const QString& uid, const QString& text, const QString& name,
                                bool pinned) {
        const QVariantMap action = pins.action(kind, uid);
        return action.value("text").toString() == text && action.value("accessibleName").toString() == name
               && action.value("pinned").toBool() == pinned && action.value("enabled").toBool()
               && action.value("description").toString().isEmpty();
    };

    expect("action: the copy",
           ListenPins::actionText(false) == QStringLiteral("Pin to Listen")
               && ListenPins::actionText(true) == QStringLiteral("Unpin from Listen")
               && ListenPins::actionName(false, "Patrol") == QStringLiteral("Pin Patrol to Listen")
               && ListenPins::actionName(true, "Patrol") == QStringLiteral("Unpin Patrol from Listen"));
    expect("action: a system card names its system",
           offers("system", lead, ListenPins::actionText(false), ListenPins::actionName(false, "County"), false));
    expect("action: a site names its system and itself",
           offers("site", second, ListenPins::actionText(false),
                  ListenPins::actionName(false, ListenPins::text(T::SiteLabel, "County", "South")), false));
    expect("action: Signal search and Explore",
           offers("search", QString(), ListenPins::actionText(false), "Pin Signal search to Listen", false)
               && offers("explore", QString(), ListenPins::actionText(false), "Pin Explore to Listen", false));

    expect("action: pin the card through a site", pins.pin("system", second).isEmpty() && pins.count() == 1);
    expect("action: the card is Unpin through its lead",
           offers("system", lead, ListenPins::actionText(true), ListenPins::actionName(true, "County"), true));
    expect(
        "action: the card's sites are not pinned by it",
        offers("site", second, ListenPins::actionText(false), ListenPins::actionName(false, "County · South"), false));
    pins.unpin("system", lead);
    expect(
        "action: the card unpinned through its lead is Pin again",
        pins.count() == 0
            && offers("system", second, ListenPins::actionText(false), ListenPins::actionName(false, "County"), false));

    QVariantList six;
    for (int i = 0; i < 5; ++i) {
        six.append(pin_of("system", new_uid()));
    }
    six.append(pin_of("scan", list));
    w.prefs.setPinned(six);
    expect("full: six stored", pins.full());
    const QVariantMap refused = pins.action("explore", QString());
    expect("action: full, Pin is disabled with the reason",
           refused.value("text").toString() == ListenPins::actionText(false) && !refused.value("enabled").toBool()
               && refused.value("description").toString() == ListenPins::text(T::FullRefusal));
    expect("action: full, Unpin stays offered",
           offers("scan", list, ListenPins::actionText(true), "Unpin Patrol from Listen", true));
    pins.unpin("scan", list);
    expect("action: an unpin makes room", pins.count() == 5);
    expect("action: room again, Pin is offered",
           offers("explore", QString(), ListenPins::actionText(false), "Pin Explore to Listen", false));
}

/* A store that cannot be read loads as empty: pins stay stored, marked not found, through pinning something else, and
 * resolve again once the store loads. */
void
test_pins_survive_unreadable_store() {
    QString system;
    QString list;
    {
        PinsWorld w;
        system = w.system("Metro");
        list = w.list("Patrol");
        ListenPins pins(&w.prefs, &w.systems, &w.lists);
        expect("unreadable: pin system", pins.pin("system", system).isEmpty());
        expect("unreadable: pin list", pins.pin("scan", list).isEmpty());
    }
    const QStringList stores{QStringLiteral("saved_systems.json"), QStringLiteral("scan_lists.json")};
    for (const QString& store : stores) {
        const QString path = json_store_path(store);
        expect("unreadable: store set aside", QFile::copy(path, path + ".kept"));
        QFile broken(path);
        expect("unreadable: store broken", broken.open(QIODevice::WriteOnly | QIODevice::Truncate));
        broken.write("{not json");
    }
    {
        AppPrefs prefs;
        SavedSystemsModel systems;
        ScanListsModel lists;
        ListenPins pins(&prefs, &systems, &lists);
        expect("unreadable: the stores load empty", systems.count() == 0 && lists.count() == 0);
        expect("unreadable: both pins kept", pins.count() == 2);
        expect("unreadable: neither is found", !entry_for(pins, "system:" + system).value("found").toBool()
                                                   && !entry_for(pins, "scan:" + list).value("found").toBool());
        expect("unreadable: Signal search still pins", pins.pin("search", QString()).isEmpty());
        expect("unreadable: and the others stay",
               pin_keys(pins) == QStringList{"system:" + system, "scan:" + list, QStringLiteral("search:")});
    }
    for (const QString& store : stores) {
        const QString path = json_store_path(store);
        expect("unreadable: store restored", QFile::remove(path) && QFile::rename(path + ".kept", path));
    }
    AppPrefs prefs;
    SavedSystemsModel systems;
    ScanListsModel lists;
    ListenPins pins(&prefs, &systems, &lists);
    expect("unreadable: found again once the stores load",
           entry_for(pins, "system:" + system).value("found").toBool()
               && entry_for(pins, "scan:" + list).value("found").toBool() && pins.count() == 3);
}

/* A removal the model saved drops the pins of what it removed, and nothing else. */
void
test_prune_on_remove() {
    PinsWorld w;
    const QString solo = w.system("Solo");
    const QString lead = w.system("County", 7, 1, "North");
    const QString site = w.system("County", 7, 2, "South");
    const QString list = w.list("Patrol");
    const QString other = w.list("Harbor");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    for (const auto& pin : {std::make_pair("system", solo), std::make_pair("site", site), std::make_pair("scan", list),
                            std::make_pair("scan", other), std::make_pair("search", QString())}) {
        expect("prune: pin", pins.pin(pin.first, pin.second).isEmpty());
    }
    {
        EntriesWatch watch(pins, [&w, &solo]() { return w.systems.rowForUid(solo) >= 0; }, QStringLiteral("Solo"));
        expect("prune: remove the system", w.systems.remove(w.systems.rowForUid(solo)));
        expect("prune: the pins change only once the system is gone", !watch.early);
    }
    expect("prune: its pin goes", !pins.isPinned("system", solo) && pins.count() == 4);
    expect("prune: remove the site", w.systems.remove(w.systems.rowForUid(site)));
    expect("prune: its pin goes", !pins.isPinned("site", site) && pins.count() == 3);
    {
        EntriesWatch watch(pins, [&w, &list]() { return w.lists.rowForUid(list) >= 0; }, QStringLiteral("Patrol"));
        expect("prune: remove a list", w.lists.remove(w.lists.rowForUid(list)));
        expect("prune: the pins change only once the list is gone", !watch.early);
    }
    expect("prune: its pin goes, and only its",
           pin_keys(pins) == QStringList{"scan:" + other, QStringLiteral("search:")});
    expect("prune: the prune is stored", stored_pins().size() == 2);
    expect("prune: the rest of the group stays", w.systems.rowForUid(lead) >= 0);
}

/* A grouped system's pin names one of its sites; when that site goes the pin moves to one that stays, so the card is
 * still pinned, and goes with the group's last site. */
void
test_system_pin_rehomes_to_sibling() {
    PinsWorld w;
    // Named apart from its group, so a label taken from the departing lead would show.
    const QString lead = w.system("Old County", 7, 1, "North");
    w.system("Elsewhere");
    const QString second = w.system("County", 7, 2, "South");
    const QString third = w.system("County", 7, 3, "East");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("rehome: pin the card", pins.pin("system", lead).isEmpty());
    {
        EntriesWatch watch(
            pins, [&w, &lead]() { return w.systems.rowForUid(lead) >= 0; }, QStringLiteral("Old County"));
        expect("rehome: remove the pinned site", w.systems.remove(w.systems.rowForUid(lead)));
        expect("rehome: the pin moves only once the site is gone, never named after it", !watch.early);
    }
    expect("rehome: the pin moves to a remaining site",
           pin_keys(pins) == QStringList{"system:" + second} && pins.isPinned("system", third));
    expect("rehome: named by the new lead", entry_for(pins, "system:" + second).value("label") == "County");
    expect("rehome: remove the next", w.systems.remove(w.systems.rowForUid(second)));
    expect("rehome: the pin moves again", pin_keys(pins) == QStringList{"system:" + third});
    expect("rehome: remove the last", w.systems.remove(w.systems.rowForUid(third)));
    expect("rehome: the pin goes with the group", pins.count() == 0);
}

/* A system pin is the system, not the row it names: when that row is edited out of its group, or a library file it
 * names is removed, the pin moves to the group's lead while the group has sites, and stays with the row once it is the
 * group's last. */
void
test_system_pin_follows_group_when_row_leaves() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    PinsWorld w;
    const QString lead = w.system("County", 7, 1, "North");
    const QString second = w.system("County", 7, 2, "South", path);
    const QString third = w.system("County", 7, 3, "East");
    const QString lone = w.system("Lone", 9, 1, "Only");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("follow: pin the card through its lead", pins.pin("system", lead).isEmpty());
    expect("follow: pin a one-site group", pins.pin("system", lone).isEmpty());

    expect("follow: edit the lead's frequency", w.systems.update(w.systems.rowForUid(lead), {{"freqMhz", "852.5"}}));
    expect("follow: the lead left its group", w.systems.siblingRows(w.systems.rowForUid(lead)).isEmpty());
    expect("follow: the pin names a remaining site",
           pin_keys(pins) == QStringList{"system:" + second, "system:" + lone});
    expect("follow: the group's card is pinned", pins.isPinned("system", second) && pins.isPinned("system", third));
    expect("follow: named as the system", entry_for(pins, "system:" + second).value("label") == "County");
    expect("follow: the edited row's own card is not pinned", !pins.isPinned("system", lead));
    { expect("follow: the move is stored", stored_pins().first().toMap().value("uid").toString() == second); }

    expect("follow: the library file goes", w.systems.clearCsvPath(path));
    expect("follow: a removed file moves it again",
           pin_keys(pins) == QStringList{"system:" + third, "system:" + lone} && !pins.isPinned("system", second));

    expect("follow: edit the one-site group's frequency",
           w.systems.update(w.systems.rowForUid(lone), {{"freqMhz", "853.5"}}));
    expect("follow: a group's last site keeps its pin",
           entry_for(pins, "system:" + lone).value("label") == "Lone" && pins.isPinned("system", lone));
}

/* A system's sites on two receivers are one card, so a system pin stands for all of them: pinning the card through a
 * site on the other receiver is a repeat, and when the pinned site leaves or is removed the pin moves to a site of the
 * system on either receiver. */
void
test_system_pin_spans_receivers() {
    PinsWorld w;
    const QVariantMap usb{{"sourceType", "usb"}};
    // The rtl_tcp copy comes first, so the group leads with it.
    const QString tcp =
        w.site("County", 7, 1, "North", {{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}});
    const QString north = w.site("County", 7, 1, "North", usb);
    const QString south = w.site("County", 7, 2, "South", usb);
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("receivers: pin the card through a USB site", pins.pin("system", north).isEmpty());
    expect("receivers: every receiver's sites are the card",
           pins.isPinned("system", south) && pins.isPinned("system", tcp));
    expect("receivers: pinning it through the rtl_tcp site is a repeat",
           pins.pin("system", tcp).isEmpty() && pins.count() == 1);
    expect("receivers: the pinned site leaves its group",
           w.systems.update(w.systems.rowForUid(north), {{"freqMhz", "852.5"}}));
    expect("receivers: the pin moves to the group's lead, on rtl_tcp", pin_keys(pins) == QStringList{"system:" + tcp});
    expect("receivers: remove the lead", w.systems.remove(w.systems.rowForUid(tcp)));
    expect("receivers: the pin moves to a site that stays", pin_keys(pins) == QStringList{"system:" + south});
}

/* The sites of one card on two receivers (two cards before a system's sites were one group) and the pins stored for
 * them. */
struct MergedCardPins {
    PinsWorld w;
    QString usb;
    QString tcp;

    MergedCardPins() {
        usb = w.site("County", 7, 1, "North", {{"sourceType", "usb"}});
        tcp = w.site("County", 7, 2, "South", {{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}});
    }

    /* Whether @p pins shows two system pins of one card. */
    bool
    repeated(const ListenPins& pins) const {
        QSet<QString> cards;
        for (const QVariant& value : pins.entries()) {
            const QVariantMap entry = value.toMap();
            const int row = w.systems.rowForUid(entry.value("uid").toString());
            const QString card = entry.value("kind") == "system" && row >= 0 ? w.systems.groupKey(row) : QString();
            if (!card.isEmpty() && cards.contains(card)) {
                return true;
            }
            cards.insert(card);
        }
        return false;
    }

    static QStringList
    stored_keys() {
        QStringList keys;
        for (const QVariant& value : stored_pins()) {
            keys.append(value.toMap().value("kind").toString() + ":" + value.toMap().value("uid").toString());
        }
        return keys;
    }
};

/* A card has one system pin. Two stored for the sites of one card (the USB card and the rtl_tcp card of a system,
 * one card now) are one: the later one is removed from the store, the first position kept, at startup and when the
 * pins are restored, and no intermediate entries show both. Site pins and missing targets stay. In the library the
 * later one stays stored until the user pins or unpins. */
void
test_one_system_pin_per_card() {
    MergedCardPins m;
    const QString solo = m.w.system("Solo");
    const QString gone = new_uid();
    m.w.prefs.setPinned(
        {pin_of("system", m.usb), pin_of("system", solo), pin_of("system", m.tcp), pin_of("system", gone)});
    ListenPins pins(&m.w.prefs, &m.w.systems, &m.w.lists);
    const QStringList atStart{"system:" + m.usb, "system:" + solo, "system:" + gone};
    expect("one pin: a repeat is dropped at startup", pin_keys(pins) == atStart && pins.count() == 3);
    const bool on_library = m.w.prefs.sharesLists();
    expect("one pin: and from the store",
           MergedCardPins::stored_keys()
               == (on_library ? QStringList{"system:" + m.usb, "system:" + solo, "system:" + m.tcp, "system:" + gone}
                              : atStart));

    bool published = false;
    QObject::connect(&pins, &ListenPins::entriesChanged, &pins,
                     [&m, &pins, &published]() { published = published || m.repeated(pins); });
    m.w.prefs.setPinned({pin_of("system", m.tcp), pin_of("site", m.usb), pin_of("system", m.usb)});
    const QStringList restored{"system:" + m.tcp, "site:" + m.usb};
    expect("one pin: a restored repeat is dropped, the first kept, a site pin too",
           pin_keys(pins) == restored
               && MergedCardPins::stored_keys()
                      == (on_library ? QStringList{"system:" + m.tcp, "site:" + m.usb, "system:" + m.usb} : restored));
    expect("one pin: never published with both", !published);
}

/* Two cards that become one (a site re-identified as another system's) keep the first of their system pins, and no
 * entries are published with both. */
void
test_merged_cards_keep_one_pin() {
    PinsWorld w;
    const QString a = w.system("County", 7, 1, "North");
    const QString b = w.system("Metro", 8, 1, "Hill");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("merge: pin both cards", pins.pin("system", a).isEmpty() && pins.pin("system", b).isEmpty());
    int publishedTwo = 0;
    QObject::connect(&pins, &ListenPins::entriesChanged, &pins, [&w, &pins, &publishedTwo]() {
        int system = 0;
        for (const QVariant& entry : pins.entries()) {
            system += entry.toMap().value("kind") == "system" ? 1 : 0;
        }
        publishedTwo += system > 1 && w.systems.groupKey(0) == w.systems.groupKey(1) ? 1 : 0;
    });
    expect("merge: the second becomes a site of the first's system",
           w.systems.update(w.systems.rowForUid(b), {{"rrSid", 7}, {"rrSiteId", 2}}));
    expect("merge: one card", w.systems.siblingRows(0) == QVariantList({0, 1}));
    expect("merge: its first pin stays", pin_keys(pins) == QStringList{"system:" + a} && publishedTwo == 0);
}

/* The cap counts the pins a card keeps: a repeat removed makes room, and both unpin paths and a removal see the one
 * pin. */
void
test_one_system_pin_capacity_and_unpin() {
    MergedCardPins m;
    QVariantList six{pin_of("system", m.usb), pin_of("system", m.tcp)};
    for (int i = 0; i < 3; ++i) {
        six.append(pin_of("system", m.w.system(QStringLiteral("System %1").arg(i))));
    }
    six.append(pin_of("search"));
    m.w.prefs.setPinned(six);
    ListenPins pins(&m.w.prefs, &m.w.systems, &m.w.lists);
    expect("capacity: six stored with a repeat are five", pins.count() == 5 && !pins.full());
    expect("capacity: a sixth pins", pins.pin("explore", QString()).isEmpty() && pins.full());
    expect("capacity: then a seventh is refused",
           pins.pin("scan", m.w.list("Patrol")) == ListenPins::text(ListenPins::Text::FullRefusal));

    m.w.prefs.setPinned({pin_of("system", m.usb), pin_of("system", m.tcp)});
    expect("unpin: one pin", pin_keys(pins) == QStringList{"system:" + m.usb});
    pins.unpin("system", m.tcp);
    expect("unpin: the card unpins through any site", pins.count() == 0 && !pins.isPinned("system", m.usb));

    m.w.prefs.setPinned({pin_of("system", m.tcp), pin_of("system", m.usb)});
    pins.unpinKey("system:" + m.usb);
    expect("unpinKey: the removed repeat's key is no pin", pin_keys(pins) == QStringList{"system:" + m.tcp});
    pins.unpinKey("system:" + m.tcp);
    expect("unpinKey: the kept one's key unpins the card", pins.count() == 0);

    m.w.prefs.setPinned({pin_of("system", m.usb), pin_of("system", m.tcp)});
    expect("removal: remove the pinned site", m.w.systems.remove(m.w.systems.rowForUid(m.usb)));
    expect("removal: one pin moves to the site that stays", pin_keys(pins) == QStringList{"system:" + m.tcp});
}

/* Startup's missing-file clear and a provenance edit split a card after its repeat was removed: the pin follows the
 * card's sites as it does for any pin, and the removed repeat does not come back on the site that left. */
void
test_one_system_pin_through_splits() {
    const QString path = QStringLiteral("/data/imports/county.csv");
    PinsWorld w;
    const QString a = w.site("County", 7, 1, "North", {{"sourceType", "usb"}, {"groupCsvPath", path}});
    const QString b =
        w.site("County", 7, 2, "South", {{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}});
    const QString c = w.site("County", 7, 3, "East", {{"sourceType", "usb"}});
    w.prefs.setPinned({pin_of("system", a), pin_of("system", b)});
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("splits: one pin at startup", pin_keys(pins) == QStringList{"system:" + a});
    expect("splits: startup clears the missing file", w.systems.clearCsvPath(path));
    expect("splits: the pin follows the card", pin_keys(pins) == QStringList{"system:" + b});
    expect("splits: the site that left is not pinned", !pins.isPinned("system", a));
    expect("splits: a provenance edit splits another site",
           w.systems.update(w.systems.rowForUid(c), {{"freqMhz", "853.5"}}));
    expect("splits: no pin comes back on it",
           pin_keys(pins) == QStringList{"system:" + b} && !pins.isPinned("system", c));
    expect("splits: stored once", stored_pins().size() == 1);
}

/* Startup clears every missing library file in one turn, one after another (prune_missing_csv_paths()). Each clear
 * moves a pin as it lands: A leaves and the pin goes to B, then B leaves too and, the group's last site, keeps it. */
void
test_system_pin_through_sequential_invalidations() {
    const QString fileA = QStringLiteral("/data/imports/a.csv");
    const QString fileB = QStringLiteral("/data/imports/b.csv");
    PinsWorld w;
    const QString a = w.system("County", 7, 1, "A", fileA);
    const QString b = w.system("County", 7, 2, "B", fileB);
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("sequential: pin the card through A", pins.pin("system", a).isEmpty());
    expect("sequential: clear A", w.systems.clearCsvPath(fileA));
    expect("sequential: clear B", w.systems.clearCsvPath(fileB));
    expect("sequential: the pin ends on B", pin_keys(pins) == QStringList{"system:" + b});
    expect("sequential: stored on B",
           stored_pins().size() == 1 && stored_pins().first().toMap().value("uid").toString() == b);
}

/* A group is named once, as its card is: the lead's name without the " — site" an import generated, and a removal
 * of the lead keeps that name. A site pin is that same group name, then the site. A custom name stays. */
void
test_group_title_labels() {
    PinsWorld w;
    const QVariantMap usb{{"sourceType", "usb"}};
    const QString lead = w.site("SARA — Johnson Simulcast", 9, 1, "Johnson Simulcast", usb);
    const QString polk = w.site("SARA — Polk", 9, 2, "Polk", usb);
    const QString custom = w.site("My SARA", 11, 1, "Johnson Simulcast", usb);
    const QString customPolk = w.site("SARA — Polk", 11, 2, "Polk", usb);
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    for (const auto& pin : {std::make_pair("system", polk), std::make_pair("site", polk),
                            std::make_pair("system", custom), std::make_pair("site", customPolk)}) {
        expect("titles: pin", pins.pin(pin.first, pin.second).isEmpty());
    }
    const auto label = [&pins](const QString& key) { return entry_for(pins, key).value("label").toString(); };
    expect("titles: a generated name loses its site", label("system:" + polk) == QStringLiteral("SARA"));
    // What Listen's card shows for the group: the title of its lead.
    const auto cardTitle = [&w](const QString& uid) {
        const QVariantList group = w.systems.siblingRows(w.systems.rowForUid(uid));
        return dsd_qt::site_group_title(w.systems.get(group.first().toInt()));
    };
    expect("titles: the pin reads as its card", label("system:" + polk) == cardTitle(polk));
    expect("titles: the accessible name too", entry_for(pins, "system:" + polk).value("accessibleName")
                                                  == ListenPins::text(ListenPins::Text::ChooseSiteName, "SARA"));
    expect("titles: a site once", label("site:" + polk) == QStringLiteral("SARA · Polk"));
    expect("titles: a custom name stays", label("system:" + custom) == QStringLiteral("My SARA"));
    expect("titles: a site is named by its group, as its card",
           label("site:" + customPolk) == QStringLiteral("My SARA · Polk"));
    expect("titles: Pin to Listen names the group",
           pins.action("system", polk).value("accessibleName").toString() == ListenPins::actionName(true, "SARA"));
    // The same site saved again on another receiver: each pin of it names its receiver, on that card only.
    const QString polkTcp =
        w.site("SARA — Polk", 9, 2, "Polk", {{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}});
    expect("titles: pin the copy", pins.pin("site", polkTcp).isEmpty());
    expect("titles: a site the card holds twice names its receiver",
           label("site:" + polk) == QStringLiteral("SARA · Polk · USB")
               && label("site:" + polkTcp) == QStringLiteral("SARA · Polk · RTL-TCP 192.0.2.10:1234"));
    expect("titles: another card's site stays plain", label("site:" + customPolk) == QStringLiteral("My SARA · Polk"));
    expect("titles: remove the copy", w.systems.remove(w.systems.rowForUid(polkTcp)));
    expect("titles: named plainly again", label("site:" + polk) == QStringLiteral("SARA · Polk"));
    expect("titles: remove the lead", w.systems.remove(w.systems.rowForUid(lead)));
    expect("titles: the group keeps its name",
           label("system:" + polk) == QStringLiteral("SARA") && label("system:" + polk) == cardTitle(polk));
}

/* A site pin of a row with no site name (a RadioReference site imported without a description) is named apart like
 * any other: by the row's own name and, where the card holds that name twice, its receiver. Its name is said once when
 * it is the group's title and the only row of that name on the card; a copy's pin is the full label, so it never reads
 * as another site's ("Valley · USB" for a site named "USB"). */
void
test_site_pin_without_site_name() {
    PinsWorld w;
    const QVariantMap usb{{"sourceType", "usb"}};
    const QVariantMap tcp{{"sourceType", "rtltcp"}, {"host", "192.0.2.10"}, {"port", 1234}};
    const QString lead = w.site("Valley", 9, 1, QString(), usb);
    const QString again = w.site("Valley", 9, 2, QString(), tcp);
    const QString other = w.site("Ridge", 9, 3, QString(), usb);
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    for (const QString& uid : {lead, again, other}) {
        expect("no site name: pin", pins.pin("site", uid).isEmpty());
    }
    const auto label = [&pins](const QString& key) { return entry_for(pins, key).value("label").toString(); };
    const auto spoken = [&pins](const QString& key) { return entry_for(pins, key).value("accessibleName").toString(); };
    expect("no site name: each copy names its receiver, in full",
           label("site:" + lead) == QStringLiteral("Valley · Valley · USB")
               && label("site:" + again) == QStringLiteral("Valley · Valley · RTL-TCP 192.0.2.10:1234"));
    expect("no site name: the start names differ too", spoken("site:" + lead) != spoken("site:" + again));
    expect("no site name: another name follows the title", label("site:" + other) == QStringLiteral("Valley · Ridge"));
    // A site named like a copy's receiver: every pin still reads apart, and so does what a screen reader says.
    const QString named = w.site("Valley — USB", 9, 4, QStringLiteral("USB"), usb);
    expect("no site name: pin the site named USB", pins.pin("site", named).isEmpty());
    expect("no site name: it reads apart from the USB copy", label("site:" + named) == QStringLiteral("Valley · USB")
                                                                 && label("site:" + lead) != label("site:" + named)
                                                                 && spoken("site:" + lead) != spoken("site:" + named));
    expect("no site name: remove the copy", w.systems.remove(w.systems.rowForUid(again)));
    expect("no site name: the title alone again", label("site:" + lead) == QStringLiteral("Valley"));
}

/* The site labels of a card are worked out once for all its rows and kept until the rows change: asking for every row's
 * label (as the site chooser's rows and the pins do) builds the card once, and an edit, an insertion or a removal is
 * seen at once. */
void
test_site_labels_built_once_per_card() {
    PinsWorld w;
    const QVariantMap usb{{"sourceType", "usb"}};
    QStringList uids;
    for (int i = 0; i < 40; ++i) {
        uids.append(w.site(QStringLiteral("Metro — Site %1").arg(i % 20), 5, i + 1,
                           QStringLiteral("Site %1").arg(i % 20),
                           i < 20 ? usb : QVariantMap{{"sourceType", "airspy"}}));
    }
    const auto labels = [&w, &uids]() {
        QStringList out;
        for (const QString& uid : uids) {
            out.append(w.systems.siteLabel(uid));
            (void)w.systems.siteDisambiguation(uid);
        }
        return out;
    };
    const int before = w.systems.siteLabelBuildsForTest();
    QStringList first = labels();
    (void)labels();
    expect("label cache: one build for the card", w.systems.siteLabelBuildsForTest() == before + 1);
    expect("label cache: the labels", first.at(0) == QStringLiteral("Site 0 · USB")
                                          && first.at(20) == QStringLiteral("Site 0 · Airspy")
                                          && QSet<QString>(first.cbegin(), first.cend()).size() == uids.size());
    expect("label cache: rename a site", w.systems.update(w.systems.rowForUid(uids.at(20)), {{"siteName", "Harbor"}}));
    first = labels();
    expect("label cache: an edit is seen", first.at(20) == QStringLiteral("Harbor")
                                               && first.at(0) == QStringLiteral("Site 0")
                                               && w.systems.siteLabelBuildsForTest() == before + 2);
    const QString added = w.site("Metro — Harbor", 5, 99, "Harbor", usb);
    expect("label cache: an insertion is seen", w.systems.siteLabel(uids.at(20)) == QStringLiteral("Harbor · Airspy")
                                                    && w.systems.siteLabel(added) == QStringLiteral("Harbor · USB"));
    expect("label cache: a removal is seen", w.systems.remove(w.systems.rowForUid(added))
                                                 && w.systems.siteLabel(uids.at(20)) == QStringLiteral("Harbor"));
    expect("label cache: a removed site names nothing", w.systems.siteLabel(added).isEmpty());
}

/* A site edited out of its group keeps its pin, and its new standalone card shows it pinned: the revision moves so a
 * binding that asks again sees it, though no entry changed. */
void
test_site_pin_after_leaving_group() {
    PinsWorld w;
    w.system("County", 7, 1, "North");
    const QString site = w.system("County", 7, 2, "South");
    const QString loose = w.system("Loose");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("leave: pin the site", pins.pin("site", site).isEmpty());
    expect("leave: the grouped site's card is the group's", !pins.isPinned("system", site));
    const QVariantList entries = pins.entries();
    int revision = pins.revision();
    expect("leave: a rename of an unpinned row", w.systems.update(w.systems.rowForUid(loose), {{"name", "Renamed"}}));
    expect("leave: moves the revision, not the entries", pins.revision() > revision && pins.entries() == entries);
    revision = pins.revision();
    expect("leave: edit its frequency", w.systems.update(w.systems.rowForUid(site), {{"freqMhz", "852.5"}}));
    expect("leave: the site left its group", w.systems.siblingRows(w.systems.rowForUid(site)).isEmpty());
    expect("leave: the revision moved", pins.revision() > revision);
    expect("leave: the pin is kept", pins.isPinned("site", site) && pins.count() == 1);
    expect("leave: its standalone card shows it pinned", pins.isPinned("system", site));
    pins.unpin("system", site);
    expect("leave: the card unpins it", pins.count() == 0);
}

/* Names follow what is saved: a rename, a site's name, a list's rename, and how a grouped system starts. */
void
test_labels_follow_rename_and_site() {
    PinsWorld w;
    const QString lead = w.system("County", 7, 1, "North");
    const QString second = w.system("County", 7, 2, "South");
    w.system("County", 7, 3, QString());
    const QString solo = w.system("Solo");
    const QString list = w.list("Patrol");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    for (const auto& pin :
         {std::make_pair("system", second), std::make_pair("site", second), std::make_pair("system", solo),
          std::make_pair("scan", list), std::make_pair("search", QString())}) {
        expect("labels: pin", pins.pin(pin.first, pin.second).isEmpty());
    }
    const auto label = [&pins](const QString& key) { return entry_for(pins, key).value("label").toString(); };
    const auto name = [&pins](const QString& key) { return entry_for(pins, key).value("accessibleName").toString(); };
    using T = ListenPins::Text;
    expect("labels: a system by its lead", label("system:" + second) == "County");
    expect("labels: a group with several sites chooses",
           name("system:" + second) == ListenPins::text(T::ChooseSiteName, "County")
               && name("system:" + second) == QStringLiteral("Choose a site of County"));
    expect("labels: a site by system and site",
           label("site:" + second) == QStringLiteral("County · South")
               && name("site:" + second) == ListenPins::text(T::StartName, "County · South"));
    expect("labels: a standalone system starts",
           label("system:" + solo) == "Solo" && name("system:" + solo) == ListenPins::text(T::StartName, "Solo"));
    expect("labels: a scan list", label("scan:" + list) == "Patrol"
                                      && name("scan:" + list) == ListenPins::text(T::StartScanListName, "Patrol"));
    expect("labels: Signal search", label("search:") == ListenPins::text(T::SearchLabel)
                                        && name("search:") == ListenPins::text(T::OpenSearchName));
    expect("labels: every pin found", entry_for(pins, "system:" + second).value("found").toBool()
                                          && entry_for(pins, "scan:" + list).value("found").toBool());

    int changes = 0;
    QObject::connect(&pins, &ListenPins::entriesChanged, &pins, [&changes]() { changes++; });
    expect("labels: rename the lead", w.systems.update(w.systems.rowForUid(lead), {{"name", "Metro"}}));
    expect("labels: the system follows its lead", label("system:" + second) == "Metro" && changes == 1);
    expect("labels: rename the site's system",
           w.systems.update(w.systems.rowForUid(second), {{"name", "Metro"}, {"siteName", "Harbor"}}));
    expect("labels: the site follows", label("site:" + second) == QStringLiteral("Metro · Harbor"));
    expect("labels: rename the list", w.lists.update(w.lists.rowForUid(list), {{"name", "Night"}}));
    expect("labels: the list follows", label("scan:" + list) == "Night");

    expect("labels: avoid two of three sites", w.systems.setAvoidSite(0, true) && w.systems.setAvoidSite(2, true));
    expect("labels: one site to play starts it", name("system:" + second) == ListenPins::text(T::StartName, "Metro"));
    expect("labels: avoid the last", w.systems.setAvoidSite(w.systems.rowForUid(second), true));
    expect("labels: no site to play chooses", name("system:" + second) == ListenPins::text(T::ChooseSiteName, "Metro"));
    expect("labels: a site with no name of its own", w.systems.update(w.systems.rowForUid(second), {{"siteName", ""}}));
    expect("labels: is named by its system", label("site:" + second) == "Metro");

    expect("labels: remove the list", w.lists.remove(w.lists.rowForUid(list)));
    expect("labels: refreshed after a removal", entry_for(pins, "scan:" + list).isEmpty());
}

/* A removal whose save fails keeps the system, so it keeps its pin. */
void
test_failed_remove_keeps_pin() {
    PinsWorld w;
    const QString solo = w.system("Solo");
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("failed remove: pin", pins.pin("system", solo).isEmpty());
    expect("failed remove: store blocked", block_systems_store());
    expect("failed remove: the removal fails", !w.systems.remove(0));
    expect("failed remove: the pin stays, found",
           pins.isPinned("system", solo) && entry_for(pins, "system:" + solo).value("found").toBool());
    expect("failed remove: store unblocked", unblock_systems_store());
    expect("failed remove: the pin is still stored", stored_pins().size() == 1);
}

/* Explore's pin says what a tap does: start, once its radio is chosen, else open its setup. */
void
test_explore_label_follows_configuration() {
    PinsWorld w;
    ListenPins pins(&w.prefs, &w.systems, &w.lists);
    expect("explore: pin", pins.pin("explore", QString()).isEmpty());
    const auto name = [&pins]() { return entry_for(pins, QStringLiteral("explore:")).value("accessibleName"); };
    expect("explore: labelled Explore", entry_for(pins, QStringLiteral("explore:")).value("label")
                                            == ListenPins::text(ListenPins::Text::ExploreLabel));
    expect("explore: unset asks for setup", name() == ListenPins::text(ListenPins::Text::SetUpExploreName));
    w.prefs.setExploreSourceType(QStringLiteral("rtltcp"));
    expect("explore: chosen starts", name() == ListenPins::text(ListenPins::Text::StartExploreName));
    w.prefs.setExploreSourceType(QString());
    expect("explore: cleared asks again", name() == ListenPins::text(ListenPins::Text::SetUpExploreName));
    // Issue #924 (R4#8): while an app receiver is set, Explore starts on it, so a remembered frequency is the answer
    // its tap needs, as Home's card and Main's start decide; the radio Explore remembers is As saved's.
    expect("explore: an app receiver", w.prefs.setAppReceiver({{"kind", QStringLiteral("airspy")}}));
    expect("explore: no frequency asks", name() == ListenPins::text(ListenPins::Text::SetUpExploreName));
    w.prefs.setExploreFreqMhz(QStringLiteral("851.0125"));
    expect("explore: a frequency starts", name() == ListenPins::text(ListenPins::Text::StartExploreName));
    expect("explore: As saved", w.prefs.setAppReceiver({{"kind", QString()}}));
    expect("explore: As saved asks for its radio", name() == ListenPins::text(ListenPins::Text::SetUpExploreName));
    w.prefs.setExploreSourceType(QStringLiteral("usb"));
    expect("explore: its radio starts", name() == ListenPins::text(ListenPins::Text::StartExploreName));
}
} // namespace

static void
test_radio_settings() {
    SavedSystemsModel model;
    while (model.count()) {
        model.remove(0);
    }
    expect("first system", model.add({{"name", "First"}, {"decodeFlag", "-f1"}}));
    expect(
        "radio system",
        model.add(
            {{"name", "Radio"}, {"decodeFlag", "-f1"}, {"gainDb", 36}, {"ppm", "-2"}, {"extraArgs", "--squelch -80"}}));
    const auto uid = model.get(1).value("uid").toString();
    model.remove(0);
    expect("live settings follow UID after row deletion",
           model.updateRadioSettings(uid, {{"squelch", "-65"}, {"modulation", 1}}));
    expect("decoder preset merges with the existing squelch", model.updateRadioSettings(uid, {{"decodeFlag", "-fA"}}));
    const QVariantMap expected{{"squelch", "-65"}, {"decodeFlag", "-fA"}};
    {
        SavedSystemsModel fresh;
        const auto saved = fresh.getByUid(uid);
        expect("Radio controls survive model/application reload", saved.value("radioSettings").toMap() == expected);
        expect("Listening for also updates wizard and list metadata", saved.value("decodeFlag") == "-fA");
        expect("unrelated saved controls and advanced options survive",
               saved.value("gainDb") == 36 && saved.value("ppm") == "-2"
                   && saved.value("extraArgs") == "--squelch -80");
    }
    for (const auto& invalid : QList<QVariantMap>{{{"squelch", "noise+31"}},
                                                  {{"modulation", 4}},
                                                  {{"modulation", 1.5}},
                                                  {{"decodeFlag", "-fA --show-keys"}},
                                                  {{"squelch", "-65,--show-keys"}},
                                                  {{"unknown", true}}}) {
        expect("invalid radio update rejected atomically", !model.updateRadioSettings(uid, invalid));
        expect("invalid update keeps stored controls", model.getByUid(uid).value("radioSettings").toMap() == expected);
    }
    const QString path = systems_store_path();
    expect("move store aside for failure test", QFile::rename(path, path + ".saved"));
    expect("block store with a directory", QDir().mkpath(path));
    expect("disk failure does not report success", !model.updateRadioSettings(uid, {{"squelch", "off"}}));
    expect("disk failure preserves model", model.getByUid(uid).value("radioSettings").toMap() == expected);
    expect("unblock store", QDir().rmdir(path) && QFile::rename(path + ".saved", path));
    expect("ordinary wizard edit", model.update(0, {{"name", "Renamed"}}));
    expect("ordinary edit preserves live controls", model.get(0).value("radioSettings").toMap() == expected);
    expect("wizard decoder edit", model.update(0, {{"decodeFlag", "-fs"}}));
    expect("wizard preset replaces live decoder and modulation, preserves squelch",
           model.get(0).value("radioSettings").toMap() == QVariantMap{{"squelch", "-65"}});
    // Issue #899 (B11): "Clear saved squelch" takes out only that key, and the next start runs without it.
    expect("restore controls to clear", model.updateRadioSettings(uid, {{"modulation", 1}, {"squelch", "noise+17"}}));
    expect("a key that is no Radio control is refused", !model.clearRadioSetting(uid, QStringLiteral("gainDb")));
    expect("an unknown system is refused", !model.clearRadioSetting(QStringLiteral("nope"), QStringLiteral("squelch")));
    expect("clear the saved squelch", model.clearRadioSetting(uid, QStringLiteral("squelch")));
    {
        SavedSystemsModel fresh;
        const auto saved = fresh.getByUid(uid);
        expect("only the squelch is gone, on disk",
               saved.value("radioSettings").toMap() == QVariantMap{{"modulation", 1}} && saved.value("gainDb") == 36
                   && saved.value("extraArgs") == "--squelch -80");
    }
    expect("clearing what is not saved is no failure", model.clearRadioSetting(uid, QStringLiteral("squelch")));
    expect("clearing leaves the rest",
           model.getByUid(uid).value("radioSettings").toMap() == QVariantMap{{"modulation", 1}});
    expect("move store aside for the clear failure test", QFile::rename(path, path + ".saved"));
    expect("block store with a directory again", QDir().mkpath(path));
    expect("a clear that cannot be saved fails", !model.clearRadioSetting(uid, QStringLiteral("modulation")));
    expect("and keeps the row", model.getByUid(uid).value("radioSettings").toMap() == QVariantMap{{"modulation", 1}});
    expect("unblock store again", QDir().rmdir(path) && QFile::rename(path + ".saved", path));
    model.remove(0);
    expect("removed system is never recreated", !model.updateRadioSettings(uid, {{"squelch", "off"}}));
    expect("nor cleared", !model.clearRadioSetting(uid, QStringLiteral("squelch")));
}

/* Issue #899 (D1): the squelch analog sessions start with. Noise +10 unless chosen; only off, auto+N and noise+N (N
 * 3..30) are taken; a damaged stored value reads as the default and is replaced by the next write; portable, and a
 * backup without it restores the default. */
static void
test_squelch_pref() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, "dsd-neo", "dsd-neo-app");
    const QString key = QStringLiteral("radio/squelch");
    stored.remove(key);
    {
        AppPrefs prefs;
        int changes = 0;
        QObject::connect(&prefs, &AppPrefs::squelchChanged, &prefs, [&changes] { ++changes; });
        expect("the squelch is Noise +10 by default",
               prefs.squelch() == QStringLiteral("noise+10") && !stored.contains(key));
        for (const QString& choice : {QStringLiteral("auto+3"), QStringLiteral("noise+30"), QStringLiteral("off"),
                                      QStringLiteral("noise+10")}) {
            prefs.setSquelch(choice);
            expect("a choice is saved", prefs.squelch() == choice && stored.value(key).toString() == choice);
        }
        expect("each choice notified once", changes == 4);
        prefs.setSquelch(QStringLiteral("noise+10"));
        expect("a repeated choice does not notify", changes == 4);
        for (const QString& bad :
             {QStringLiteral("noise+2"), QStringLiteral("auto+31"), QStringLiteral("-60"), QStringLiteral("noise"),
              QStringLiteral("auto+010"), QStringLiteral("Noise+10"), QStringLiteral(" off"),
              QStringLiteral("noise+10 "), QStringLiteral("auto+12\n"), QStringLiteral("off\n"), QString()}) {
            prefs.setSquelch(bad);
            expect("anything else is refused and writes nothing", prefs.squelch() == QStringLiteral("noise+10")
                                                                      && stored.value(key).toString() == "noise+10"
                                                                      && changes == 4);
        }
        prefs.setSquelch(QStringLiteral("auto+12"));
    }
    {
        AppPrefs reloaded;
        expect("the squelch persists", reloaded.squelch() == QStringLiteral("auto+12"));
        for (const QVariant& damaged :
             {QVariant(QStringLiteral("-65")), QVariant(QStringLiteral("auto+99")),
              QVariant(QStringLiteral("auto+30\n")), QVariant(7), QVariant(QStringList{"noise+10", "x"})}) {
            stored.setValue(key, damaged);
            expect("a damaged stored squelch reads as the default", reloaded.squelch() == QStringLiteral("noise+10"));
        }
        int changes = 0;
        QObject::connect(&reloaded, &AppPrefs::squelchChanged, &reloaded, [&changes] { ++changes; });
        reloaded.setSquelch(QStringLiteral("noise+10"));
        expect("a write of the default over damage repairs it",
               stored.value(key).toString() == QStringLiteral("noise+10") && changes == 1);
    }
    expect("the squelch is portable", AppPrefs::portableKeys().contains(key));
    {
        AppPrefs prefs;
        prefs.setSquelch(QStringLiteral("auto+20"));
        const QVariantMap portable = AppPrefs::readPortable();
        expect("a backup carries it", portable.value(key).toString() == QStringLiteral("auto+20"));
        QVariantMap older = portable;
        older.remove(key);
        expect("restore an older backup without it", AppPrefs::replacePortable(older));
        stored.sync();
        expect("which restores the default",
               AppPrefs().squelch() == QStringLiteral("noise+10") && !stored.contains(key));
        expect("restore it again", AppPrefs::replacePortable(portable));
        expect("a backup's squelch comes back", AppPrefs().squelch() == QStringLiteral("auto+20"));
    }
    stored.remove(key);
}

/* What the saved systems do on the window's own lists they do on the library too, with the same answers and signals. Not
 * here are the cases about that store itself, and the one change that the library has no use for (clearCsvPath()). */
static void
run_on_library() {
    test_saved_systems_local_day();
    test_key_persistence();
    test_site_provenance_edits();
    test_remove_failure_keeps_row();
    test_touch_failure_keeps_memory();
    test_set_avoid_failure_reports();
    test_place_round_trip();
    test_update_clears_geography();
    test_update_keeps_fresh_import();
    test_update_keeps_fresh_conventional_place();
    test_update_renames_generated_name();
    test_file_paths_answer();
    test_attach_group_list_keeps_site();
    test_attach_group_list_by_receiver();
    test_dmr_channels_round_trip();
    test_dmr_channels_whole_numbers();
    test_dmr_channel_edit();
    test_apply_place_names();
    test_place_name_cache();
    test_reimport_keeps_place_names();
    test_reimport_empty_place_clears();
    test_tuning_change_ends_site();
    test_update_keeps_site_on_listed_freq();
    test_site_freqs_disjoint_sites();
    test_reimport_intent();
    test_reimport_rejected_back_to_old_frequency();
    test_add_all_import_intent();
    test_refresh_replaces_site_freqs();
    test_add_sites_carries_site_freqs();
    test_attach_group_list_site_identity();
    test_update_receiver_round_trip();
    test_update_receiver_refusals();
    test_add_with_retained_key();
    test_add_all_atomic_on_save_failure();
    test_add_all_invalid_later_row();
    test_add_all_retained_key();
    test_add_all_one_insert_range();
    test_radio_settings();
    test_prune_on_remove();
    test_system_pin_rehomes_to_sibling();
    test_system_pin_spans_receivers();
    test_one_system_pin_per_card();
    test_merged_cards_keep_one_pin();
    test_group_title_labels();
    test_site_pin_without_site_name();
    test_site_labels_built_once_per_card();
    test_site_pin_after_leaving_group();
    test_labels_follow_rename_and_site();
    test_failed_remove_keeps_pin();
}

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    /* Isolated, disposable storage: test mode points QStandardPaths at the
     * qttest tree, and QSettings is redirected into a QTemporaryDir. Nothing
     * this test writes may touch (or depend on) a real profile. */
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-persistence-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dataDir).removeRecursively();
    QTemporaryDir settingsDir;
    if (!settingsDir.isValid()) {
        DSD_FPRINTF(stderr, "FAIL: could not create settings dir\n");
        return 1;
    }
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());

    if (argc == 2) {
        const QString config = settingsDir.filePath(QStringLiteral("config"));
        const int end = dsd_test_library_or_end(settingsDir.path(), config);
        if (end < 0) {
            run_on_library();
            dsd_test_leave_library(config);
        }
        return g_failures != 0 ? 1 : end < 0 ? 0 : end;
    }

    test_json_store();
    test_json_store_read();
    test_json_store_keep_aside();
    test_json_store_keep_aside_link();
    test_json_store_saves_beside_a_reader();
    test_json_store_remove_tree();
#ifndef _WIN32
    test_json_store_keep_aside_posix();
#endif
    test_json_store_marks_across_threads();
    test_models_keep_unreadable_stores();
    test_json_store_status();
    test_private_key_store();
    test_saved_systems();
    test_saved_systems_past_int_range();
    test_saved_systems_local_day();
    test_saved_systems_gain_range();
    test_saved_systems_remember_talkgroups();
    test_heard_talkgroups_follow_systems();
    test_saved_systems_csv_fields();
    test_app_prefs();
    test_gain_pref_range();
    test_receiver_prefs();
    test_screen_policy_prefs();
    test_listen_section_pref();
    test_systems_sort_pref();
    test_compact_view_pref();
    test_app_receiver_pref();
    test_app_receiver_write_failure();
    test_roaming_prefs();
    test_map_prefs();
    test_hangtime_unreadable_value();
    test_recording_prefs();
    test_saved_together();
    test_search_history_prefs();
    test_iq_capture_limit_pref();
    test_analog_max_gap_pref();
    test_analog_preroll_pref();
    test_squelch_pref();
    test_prefs_past_int_range();
    test_units_preference();
    test_migration_write_failure();
    test_foundation_persistence();
    test_location_future_stamp_is_kept();
    test_location_lazy_expiry_notifies();
    // WP-S2: opting out preserves the last successful target, including scan lists.
    {
        AppPrefs prefs;
        prefs.setLastStartedKind("scan");
        prefs.setLastStartedUid("stable-scan-uid");
        prefs.setAutoStartOnAttach(false);
    }
    {
        AppPrefs restored;
        expect("attach opt-out persists", !restored.autoStartOnAttach());
        expect("opt-out retains scan target",
               restored.lastStartedKind() == "scan" && restored.lastStartedUid() == "stable-scan-uid");
    }
    test_prefs_key_table();
    test_key_persistence();
    test_foundation_key_type_migration();
    test_site_provenance_edits();
    test_remove_failure_keeps_row();
    test_touch_failure_keeps_memory();
    test_clear_csv_failure_keeps_memory();
    test_set_avoid_failure_reports();
    test_avoid_cleared_when_site_leaves_group();
    test_load_migrates_orphaned_avoid();
    test_place_round_trip();
    test_place_malformed_dropped();
    test_update_clears_geography();
    test_update_keeps_fresh_import();
    test_update_keeps_fresh_conventional_place();
    test_update_renames_generated_name();
    test_clear_csv_path_one_signal();
    test_clear_csv_path_clears_geography();
    test_load_drops_orphan_position();
    test_invalidate_path_provenance();
    test_file_paths_answer();
    test_attach_group_list_keeps_site();
    test_attach_group_list_by_receiver();
    test_clear_user_group_csv_keeps_site();
    test_dmr_channels_round_trip();
    test_dmr_channels_whole_numbers();
    test_dmr_channel_edit();
    test_apply_place_names();
    test_place_name_cache();
    test_reimport_keeps_place_names();
    test_reimport_empty_place_clears();
    test_site_freqs_round_trip();
    test_tuning_change_ends_site();
    test_update_keeps_site_on_listed_freq();
    test_site_freqs_disjoint_sites();
    test_reimport_intent();
    test_reimport_rejected_back_to_old_frequency();
    test_add_all_import_intent();
    test_site_freqs_cleared_with_provenance();
    test_refresh_replaces_site_freqs();
    test_add_sites_carries_site_freqs();
    test_attach_group_list_site_identity();
    test_update_receiver_round_trip();
    test_update_receiver_refusals();
    test_add_with_retained_key();
    test_add_all_atomic_on_save_failure();
    test_add_all_invalid_later_row();
    test_add_all_retained_key();
    test_add_all_one_insert_range();
    test_radio_settings();
    test_pinned_pref_sanitizes();
    test_pinned_pref_round_trip();
    test_pin_unpin_is_pinned();
    test_pin_full_refuses();
    test_pin_action();
    test_pins_survive_unreadable_store();
    test_prune_on_remove();
    test_system_pin_rehomes_to_sibling();
    test_system_pin_follows_group_when_row_leaves();
    test_system_pin_spans_receivers();
    test_one_system_pin_per_card();
    test_merged_cards_keep_one_pin();
    test_one_system_pin_capacity_and_unpin();
    test_one_system_pin_through_splits();
    test_system_pin_through_sequential_invalidations();
    test_group_title_labels();
    test_site_pin_without_site_name();
    test_site_labels_built_once_per_card();
    test_site_pin_after_leaving_group();
    test_labels_follow_rename_and_site();
    test_failed_remove_keeps_pin();
    test_explore_label_follows_configuration();

    QDir(dataDir).removeRecursively();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
