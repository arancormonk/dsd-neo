// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The window on its own lists while another program can make the library of them: nothing of them is changed then, and
   each form says so. Whether one can, shared_lists.cpp asks this test here (tests/CMakeLists.txt). */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QIODevice>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <cstdio>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/safe_api.h>
#include <functional>
#include <qflags.h>
#include <utility>

#include "app_prefs.h"
#include "backup_apply.h"
#include "decryption_profiles_model.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "listen_pins.h"
#include "qt_test_paths.h"
#include "qt_ui.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "signal_search_model.h"

namespace {

int g_failures = 0;
dsd_app_lists_reason g_why = DSD_APP_LISTS_NO_REASON;
QStringList g_imports;    /* the files among the imports before a change that is refused */
bool g_was_early = false; /* there were others by the time it was refused */

void
expect(const char* label, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

const char kRefused[] = "This was not saved. Start DSD-neo again: your lists may be shared now.";

bool
is_refused(const QVariantMap& said) {
    return !said.value("ok").toBool() && said.value("text") == kRefused;
}

/* Each file of the data folder with its bytes, and the settings that go into the library. */
QMap<QString, QByteArray>
everything() {
    QMap<QString, QByteArray> out;
    QDirIterator files(dsd_qt::json_store_root(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (files.hasNext()) {
        QFile file(files.next());
        if (file.fileName().contains(QStringLiteral("/import-staging/"))) {
            continue; // the worker clears it in its own time
        }
        expect("a file is read", file.open(QIODevice::ReadOnly));
        if (!file.fileName().endsWith(QStringLiteral(".ini"))) {
            out.insert(file.fileName(), file.readAll());
        }
    }
    const QSettings settings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                             dsd_qt::AppPrefs::settingsApplication());
    for (const QString& key : settings.allKeys()) {
        if (!key.startsWith(QStringLiteral("ui/"))) {
            out.insert(key, settings.value(key).toString().toUtf8());
        }
    }
    return out;
}

QStringList
imports_there() {
    QStringList out;
    QDirIterator all(dsd_qt::ImportedFilesModel::libraryRoot(), QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot,
                     QDirIterator::Subdirectories);
    while (all.hasNext()) {
        out.append(all.next());
    }
    out.sort();
    return out;
}

/* The window's models on their own stores. */
struct Window {
    dsd_qt::AppPrefs prefs;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scanLists;
    dsd_qt::ImportedFilesModel files{nullptr};
    dsd_qt::DecryptionProfilesModel profiles;
    dsd_qt::SignalSearchModel search{nullptr, nullptr};
    dsd_qt::ListenPins pins{&prefs, &systems, &scanLists};
};

QVariantMap
named(const char* name) {
    return {{"name", name}, {"sourceType", "rtltcp"}, {"host", "localhost"}, {"port", 1234}, {"freqMhz", "155.1"}};
}

QVariantMap
profile(const char* uid) {
    return {{"uid", uid},       {"label", "Numbers"},    {"protocol", "dmr"},
            {"mode", "direct"}, {"directType", "basic"}, {"directValue", "17"},
            {"force", 1}};
}

void
fill(Window& window, const QString& source) {
    expect("a system", window.systems.add(named("Here")) && window.systems.lastSave().isEmpty());
    expect("a scan list", window.scanLists.add({{"name", "Two"}}));
    expect("an import", window.files.importGeneratedFile(source, "Here.csv", "group", {}).value("ok").toBool());
    expect("a profile", window.profiles.saveProfile(profile("one")).value("ok").toBool());
    expect("a range", window.search.saveRange(-1, window.search.defaultRange()).isEmpty());
    window.prefs.setGainDb(20);
    window.prefs.rememberStarted("saved", window.systems.get(0).value("uid").toString(), {});
    expect("a setting", window.prefs.gainDb() == 20);
}

void
check_lists_refused(Window& window) {
    QVariantMap edit = window.systems.get(0);
    edit.insert("name", "Other");
    expect("a system is not added", !window.systems.add(named("New")) && is_refused(window.systems.lastSave()));
    expect("nor edited", !window.systems.update(0, edit) && is_refused(window.systems.lastSave()));
    expect("nor removed", !window.systems.remove(0) && is_refused(window.systems.lastSave()));
    window.systems.touch(0);
    expect("the systems are as they were",
           window.systems.count() == 1 && window.systems.get(0).value("name") == "Here");
    expect("a scan list is not added",
           !window.scanLists.add({{"name", "New"}}) && is_refused(window.scanLists.lastSave()));
    expect("nor edited", !window.scanLists.update(0, {{"name", "Other"}}) && is_refused(window.scanLists.lastSave()));
    expect("nor removed", !window.scanLists.remove(0) && is_refused(window.scanLists.lastSave()));
    expect("the scan lists are as they were", window.scanLists.count() == 1);
    expect("a profile is not saved", window.profiles.saveProfile(profile("two")).value("error") == kRefused);
    expect("nor removed", window.profiles.removeProfile("one").value("error") == kRefused);
    expect("a range is not added", window.search.saveRange(-1, window.search.defaultRange()) == kRefused);
}

void
check_files_refused(Window& window, const QString& source) {
    const QVariantMap answer = window.files.importGeneratedFile(source, "New.csv", "group", {});
    expect("a file is not imported",
           !answer.value("ok").toBool() && answer.value("error") == "save" && answer.value("detail") == kRefused);
    const QVariantMap refreshed = window.files.refreshGeneratedFile(0, source);
    expect("nor written over", !refreshed.value("ok").toBool() && refreshed.value("detail") == kRefused);
    const QString path = window.files.get(0).value("path").toString();
    expect("nor removed", window.files.changeRefusal() == kRefused && !window.files.remove(0));
    expect("nor taken back", !window.files.takeBackAdopted({path}));
    expect("it is still there", window.files.count() == 1 && QFile::exists(path));
}

void
check_settings_refused(Window& window) {
    QSignalSpy refused(&window.prefs, &dsd_qt::AppPrefs::settingRefused);
    window.prefs.setGainDb(30);
    expect("a setting is not stored", window.prefs.gainDb() == 20 && refused.size() == 1);
    expect("its page says so", refused.value(0).value(1) == QStringLiteral("Tuner gain: ") + kRefused);
    const QString uid = window.systems.get(0).value("uid").toString();
    window.prefs.rememberStarted("scan", "other", {"more"});
    expect("the last start is as it was",
           window.prefs.lastStartedUid() == uid && window.prefs.lastStartedCompanions().isEmpty());
    expect("nor the receiver", !window.prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "localhost"}, {"port", 1234}})
                                   && !window.prefs.appReceiverSet());
    expect("nor Explore", !window.prefs.saveExplore({}, "162.55") && !window.prefs.moveExplore("", "162.55"));
    expect("nor the receiver of Signal search", !window.prefs.saveSearch("rtltcp", "localhost", 1234));
    expect("nor a pin", !window.pins.pin("site", uid).isEmpty() && window.prefs.pinned().isEmpty());
    window.prefs.setCompactView(true);
    expect("the look is the window's own", window.prefs.compactView());
}

/* Each place where a change of the lists begins, with the sentence that its form or page shows; empty once it is done. */
struct Place {
    const char* name;
    QString (*attempt)(Window& window, const QString& source);
};

QString
said(bool ok, const QVariantMap& answer) {
    return ok ? QString() : answer.value("text").toString();
}

/* A file that the user picks, through the worker: a new one, or for the row with the path @p instead. */
QString
picked(Window& window, const QString& source, const QString& type, const QString& instead = QString()) {
    QSignalSpy finished(&window.files, &dsd_qt::ImportedFilesModel::importFinished);
    expect("an import begins",
           window.files.beginImport(QUrl::fromLocalFile(source).toString(), "Picked.csv", type, {}, instead) > 0);
    for (int i = 0; i < 400 && finished.isEmpty(); i++) {
        finished.wait(50);
    }
    return dsd_qt::ImportedFilesModel::sentenceOf(finished.value(0).value(1).toMap());
}

/* What its page shows after @p change of the setting @p name: a refusal until the setting is saved. */
QString
shown_after(Window& window, const QString& name, const std::function<void()>& change) {
    static QMap<QString, QString> shown;
    const QObject page;
    QObject::connect(&window.prefs, &dsd_qt::AppPrefs::settingRefused, &page,
                     [](const QString& key, const QString& text) { shown.insert(key, text); });
    QObject::connect(&window.prefs, &dsd_qt::AppPrefs::settingSaved, &page,
                     [](const QString& key) { shown.remove(key); });
    change();
    return shown.value(name);
}

constexpr Place kPlaces[] = {
    {"a system",
     [](Window& window, const QString&) {
         const bool ok = window.systems.add(named("New"));
         return said(ok, window.systems.lastSave());
     }},
    {"a scan list",
     [](Window& window, const QString&) {
         const bool ok = window.scanLists.add({{"name", "New"}});
         return said(ok, window.scanLists.lastSave());
     }},
    {"a profile", [](Window& window,
                     const QString&) { return window.profiles.saveProfile(profile("two")).value("error").toString(); }},
    {"a range",
     [](Window& window, const QString&) { return window.search.saveRange(-1, window.search.defaultRange()); }},
    {"a generated file",
     [](Window& window, const QString& source) {
         return dsd_qt::ImportedFilesModel::sentenceOf(
             window.files.importGeneratedFile(source, "New.csv", "group", {}));
     }},
    {"a picked group list",
     [](Window& window, const QString& source) { return picked(window, source, QStringLiteral("group")); }},
    {"a channel map with its keys",
     [](Window& window, const QString& source) { return picked(window, source + ".map", QStringLiteral("chan")); }},
    {"another version of it",
     [](Window& window, const QString& source) {
         const QVariantMap last = window.files.get(window.files.count() - 1);
         return picked(window, source + ".map", QStringLiteral("chan"), last.value("path").toString());
     }},
    {"a refresh",
     [](Window& window, const QString& source) {
         return dsd_qt::ImportedFilesModel::sentenceOf(window.files.refreshGeneratedFile(0, source + ".new"));
     }},
    {"a switch",
     [](Window& window, const QString&) {
         return shown_after(window, QStringLiteral("decode/skipEncrypted"),
                            [&window] { window.prefs.setSkipEncrypted(!window.prefs.skipEncrypted()); });
     }},
    {"Explore",
     [](Window& window, const QString&) {
         const bool ok = window.prefs.saveExplore({}, "162.5");
         return said(ok, window.prefs.lastSave());
     }},
    {"Signal search",
     [](Window& window, const QString&) {
         const bool ok = window.prefs.saveSearch("rtltcp", "127.0.0.1", 1235);
         return said(ok, window.prefs.lastSave());
     }},
    {"the receiver",
     [](Window& window, const QString&) {
         const bool ok = window.prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "localhost"}, {"port", 1234}});
         return said(ok, window.prefs.lastSave());
     }},
    {"a pin", [](Window& window,
                 const QString&) { return window.pins.pin("site", window.systems.get(0).value("uid").toString()); }},
};

/* Refused, before any file of it is among the imports, and then allowed: the same sentence everywhere, and nothing of it
   is left once it is done. */
void
check_each_place(Window& window, const QString& source) {
    for (const Place& place : kPlaces) {
        const QMap<QString, QByteArray> before = everything();
        g_imports = imports_there();
        g_was_early = false;
        g_why = DSD_APP_LISTS_THERE_NOW;
        const QString refused = place.attempt(window, source);
        if (!refused.endsWith(QLatin1String(kRefused)) || everything() != before || g_was_early) {
            DSD_FPRINTF(stderr, "FAIL: refused, %s: \"%s\"\n", place.name, qPrintable(refused));
            g_failures++;
        }
        g_why = DSD_APP_LISTS_NO_REASON;
        const QString allowed = place.attempt(window, source);
        if (!allowed.isEmpty() || everything() == before) {
            DSD_FPRINTF(stderr, "FAIL: allowed, %s: \"%s\"\n", place.name, qPrintable(allowed));
            g_failures++;
        }
    }
}

/* Two lists have one id, and the last scan was started with others. They are repaired for this run alone, and what goes
   into the library stays stored; but no start of this run takes up companions that may be other lists by now. */
void
check_repair_at_load() {
    dsd_qt::AppPrefs prefs;
    prefs.setLastStartedCompanions({"a", "b"});
    prefs.setAcceptedStartCompanions({"a", "b"});
    expect("two of one id", dsd_qt::json_store_save_array(QStringLiteral("scan_lists.json"),
                                                          {QJsonObject{{"uid", "a"}, {"name", "One"}},
                                                           QJsonObject{{"uid", "a"}, {"name", "Two"}}}));
    QMap<QString, QByteArray> before = everything();
    g_why = DSD_APP_LISTS_THERE_NOW;
    const dsd_qt::ScanListsModel lists;
    QMap<QString, QByteArray> after = everything();
    expect("repaired", lists.uidsRepaired() && lists.count() == 2);
    expect("the running session's are this window's own",
           before.remove("listen/acceptedStartCompanions") == 1 && after.remove("listen/acceptedStartCompanions") == 0);
    expect("nothing else changed", before == after && prefs.lastStartedCompanions() == QStringList({"a", "b"}));
    prefs.forgetCompanionsNow();
    expect("none in this run", prefs.lastStartedCompanions().isEmpty());
    g_why = DSD_APP_LISTS_NO_REASON;
    prefs.setLastStartedCompanions({});
    expect("nor in the next, once it may", dsd_qt::AppPrefs().lastStartedCompanions().isEmpty());
}

/* A restore that waits would change these lists too: it waits on, whole, until they may be changed. */
void
check_restore_waits() {
    const QString pending = dsd_qt::json_store_path(QStringLiteral("restore-pending"));
    QFile manifest(pending + QStringLiteral("/manifest.json"));
    QFile marker(pending + QStringLiteral("/COMMITTED"));
    expect("a restore", QDir().mkpath(pending) && manifest.open(QIODevice::WriteOnly) && manifest.write("{}") > 0
                            && marker.open(QIODevice::WriteOnly) && marker.write("0") > 0);
    manifest.close();
    marker.close();
    g_why = DSD_APP_LISTS_THERE_NOW;
    const dsd_qt::backup::ApplyResult waits = dsd_qt::settle_restore(nullptr);
    expect("it waits", waits.outcome == dsd_qt::backup::ApplyOutcome::Deferred && !waits.reason.isEmpty());
    expect("all of it", manifest.exists() && marker.exists());
    g_why = DSD_APP_LISTS_NO_REASON;
    expect("this one cannot be read, and goes",
           dsd_qt::settle_restore(nullptr).outcome == dsd_qt::backup::ApplyOutcome::Failed && !QDir(pending).exists());
    g_why = DSD_APP_LISTS_THERE_NOW;
    expect("without one there is nothing to say",
           dsd_qt::settle_restore(nullptr).outcome == dsd_qt::backup::ApplyOutcome::None);
    g_why = DSD_APP_LISTS_NO_REASON;
}

} // namespace

int
dsd_app_old_lists_may_change(dsd_app_lists_reason* why) {
    *why = g_why;
    g_was_early = g_was_early || (g_why != DSD_APP_LISTS_NO_REASON && imports_there() != g_imports);
    return g_why == DSD_APP_LISTS_NO_REASON ? 1 : 0;
}

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("own-lists-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString source = folder.filePath(QStringLiteral("source.csv"));
    QFile csv(source);
    expect("set up", folder.isValid() && csv.open(QIODevice::WriteOnly) && csv.write("DEC,Mode,Name\n101,A,One\n") > 0);
    csv.close();
    QFile newer(source + QStringLiteral(".new"));
    expect("a newer one", newer.open(QIODevice::WriteOnly) && newer.write("DEC,Mode,Name\n102,A,Two\n") > 0);
    newer.close();
    QFile map(source + QStringLiteral(".map"));
    QFile keys(folder.filePath(QStringLiteral("keys.csv")));
    expect("a channel map", map.open(QIODevice::WriteOnly)
                                && map.write("channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n") > 0
                                && keys.open(QIODevice::WriteOnly) && keys.write("key_id,key\n1,0000000011\n") > 0);
    map.close();
    keys.close();

    Window window;
    fill(window, source);
    const QMap<QString, QByteArray> before = everything();
    expect("there is something", before.size() > 8);
    g_why = DSD_APP_LISTS_THERE_NOW;
    check_lists_refused(window);
    check_files_refused(window, source);
    check_settings_refused(window);
    expect("everything is as it was", everything() == before);
    g_why = DSD_APP_LISTS_NO_ROOM;
    expect("there is no room",
           !window.scanLists.remove(0)
               && window.scanLists.lastSave().value("text") == "This was not saved. Free some space and try again.");
    g_why = DSD_APP_LISTS_NO_REASON;
    expect("it can be again", window.scanLists.remove(0) && window.scanLists.lastSave().isEmpty()
                                  && window.files.changeRefusal().isEmpty() && window.files.remove(0));
    check_each_place(window, source);
    check_repair_at_load();
    check_restore_waits();
    return g_failures == 0 ? 0 : 1;
}
