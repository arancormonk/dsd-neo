// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The data folder and the recording folders of programs without Qt (dsd-neo/runtime/user_data_dir.h,
 * dsd-neo/app_control/recording_folder.h) against Qt's own answer and the window's recording store: one place, the same
 * names, the same folder.json either way, and a lock file that the store neither lists, counts nor removes. */

#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QList>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <initializer_list>
#include <qflags.h>
#include <qtenvironmentvariables.h>

#include "decoder_host.h"
#include "platform_path.h"
#include "recording_store.h"

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
#include <QSettings>

#include "app_prefs.h"
#include "settings_path.h"
#endif

using dsd_qt::platform_path;
using dsd_qt::RecordingStore;

namespace {

void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __FILE__, __LINE__, #condition)

constexpr QLatin1String kUid("0a0b0c0d-0000-4000-8000-000000000001");
constexpr QLatin1String kSaved("saved");

QByteArray
bytes_of(const QString& path) {
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

void
write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

/* A native path as text, as platform_path() took it there. */
QString
from_native(const char* path) {
#ifdef Q_OS_WIN
    return QString::fromUtf8(path);
#else
    return QFile::decodeName(path);
#endif
}

/* A folder of the program without Qt, held as long as this is there. */
struct Held {
    Held(const QString& root, const QString& kind, const QString& uid, const QString& name) {
        const dsd_app_recording_answer answer =
            dsd_app_recording_folder(platform_path(root).constData(), kind.toUtf8().constData(),
                                     uid.toUtf8().constData(), name.toUtf8().constData(), &hold);
        CHECK(answer == DSD_APP_RECORDING_LOCKED || answer == DSD_APP_RECORDING_UNLOCKED);
        path = from_native(dsd_app_recording_hold_path(hold));
    }

    ~Held() { dsd_app_recording_hold_release(&hold); }

    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;

    dsd_app_recording_hold* hold = nullptr;
    QString path;
};

/* The window's store, which passes only when it is asked to. */
struct Window {
    explicit Window(const QString& root) {
        store.setRoots({root});
        store.hostSessionReport(true, false, false);
        store.setTimingForTest(3600000, 3600000);
        store.start();
        pass();
    }

    void
    pass() {
        store.waitForPassForTest();
        QCoreApplication::processEvents();
    }

    RecordingStore store;
};

/* The window's host without a decoder: what is asked of it is where recordings lie. */
class Host : public dsd_qt::DecoderHost {
  public:
    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& /*argv*/) override {
        return false;
    }

    void
    stop() override {}
};

/* ---- The data folder ---- */

void
set_or_unset(const char* name, const char* value) {
    CHECK(value != nullptr ? qputenv(name, value) : qunsetenv(name));
}

void
expect_same_folder() {
    char got[DSD_ENV_PATH_MAX];
    const QString want = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    CHECK(!want.isEmpty() && dsd_user_data_dir(got, sizeof got) == 0);
    const bool same = QDir::cleanPath(from_native(got)) == QDir::cleanPath(want);
    if (!same) {
        DSD_FPRINTF(stderr, "\"%s\", but Qt has \"%s\"\n", got, qPrintable(want));
    }
    CHECK(same);
    CHECK(dsd_app_recording_root(got, sizeof got) == 0);
    const QStringList roots = Host().recordingRoots();
    CHECK(roots.size() == 1 && QDir::cleanPath(from_native(got)) == QDir::cleanPath(roots.first()));
}

void
test_data_folder(const QString& dir) {
    /* The names behind it are those the window's program gives itself. */
    const QString source = QString::fromUtf8(bytes_of(QStringLiteral(DSD_TEST_GUI_MAIN)));
    const auto name = [&source](const char* setter) {
        const QRegularExpression call(QLatin1String(setter) + QStringLiteral("\\(QStringLiteral\\(\"([^\"]+)\"\\)\\)"));
        const QString found = call.match(source).captured(1);
        CHECK(!found.isEmpty());
        return found;
    };
    QCoreApplication::setOrganizationName(name("setOrganizationName"));
    QCoreApplication::setApplicationName(name("setApplicationName"));
    expect_same_folder();
    const QByteArray missing = platform_path(dir + QStringLiteral("/not there"));
    for (const char* const data_home :
         {static_cast<const char*>(nullptr), "", "relative", "~/data", "/", "//data//share/", missing.constData()}) {
        for (const char* const home : {static_cast<const char*>(nullptr), "", "relative", "/", missing.constData()}) {
            set_or_unset("XDG_DATA_HOME", data_home);
            set_or_unset("HOME", home);
            set_or_unset("APPDATA", data_home);
            expect_same_folder();
        }
    }
    CHECK(!QFile::exists(dir + QStringLiteral("/not there")) && QDir(dir).isEmpty());
}

/* Where the system puts the window's settings when no variable says otherwise. Nothing of them is read. */
void
test_settings_folder() {
    char got[DSD_ENV_PATH_MAX];
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    CHECK(dsd_user_settings_dir(got, sizeof got) == 0);
    const QString file = dsd_qt::settings_file_path(QSettings::IniFormat, dsd_qt::AppPrefs::settingsOrganization(),
                                                    dsd_qt::AppPrefs::settingsApplication());
    const QString by_variable = QDir::homePath() + QStringLiteral("/.config/dsd-neo");
#if defined(Q_OS_MACOS)
    if (!qEnvironmentVariableIsEmpty("XDG_CONFIG_HOME") || from_native(got) != by_variable) {
        return; /* this test was started with another home folder */
    }
#endif
    CHECK(file.endsWith(QStringLiteral("/dsd-neo-app.ini")) && !by_variable.isEmpty());
    CHECK(QDir::cleanPath(from_native(got)) == QDir::cleanPath(QFileInfo(file).path()));
#else
    CHECK(dsd_user_settings_dir(got, sizeof got) != 0);
#endif
}

/* ---- The recording folders ---- */

void
test_names(const QString& dir) {
    const QString nines = QStringLiteral("123456789 123456789 123456789 123456789 1234567");
    const QStringList names = {
        QStringLiteral("Site A"),
        QString(),
        QStringLiteral("  . "),
        QStringLiteral(".hidden. "),
        QStringLiteral("a/b\\c:d*e?f\"g<h>i|j\tk\u007Fl\u0001m"),
        nines,
        nines + QStringLiteral("8"),
        nines + QStringLiteral(" .x"),
        nines + QStringLiteral("\U0001F4FB"),
        nines.chopped(1) + QStringLiteral("\U0001F4FB9"),
        nines.chopped(1) + QStringLiteral(" \U0001F4FB"),
        QStringLiteral("\u3000Zo\u00EB \U0001F4FB\u00A0"),
        QStringLiteral("Zoe\u0308 \u0416 \u4E2D"),
        QStringLiteral("\u0085\u2003.x.\u2028"),
    };
    int number = 0;
    const auto compare = [&dir, &number](const QString& kind, const QString& uid, const QString& name) {
        const QString root = dir + QStringLiteral("/names %1").arg(++number);
        const QString want = dsd_qt::recording_folder_base_name(kind, uid, name);
        const Held held(root, kind, uid, name);
        /* As Qt gives a name back that it gave the system: macOS joins a letter and its accent. */
        const QString read = from_native(platform_path(want).constData());
        CHECK(held.path == root + QLatin1Char('/') + read);
        CHECK(QDir(root).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot) == QStringList{read});
    };
    for (const QString& name : names) {
        compare(kSaved, kUid, name);
    }
    for (const QString& uid : {QStringLiteral("ab"), QStringLiteral("a/b.c.d.e"), QStringLiteral(" ..")}) {
        compare(kSaved, uid, names.first());
        compare(QStringLiteral("scan"), uid, QString());
    }
    compare(QStringLiteral("explore"), QStringLiteral("explore"), names.first());
}

/* Each program's folder is the other one's too, byte for byte. */
void
test_both_ways(const QString& dir) {
    const QString root = dir + QStringLiteral("/both");
    const QStringList names = {QStringLiteral("Site A"),
                               QStringLiteral("a \"b\" \\ / \u0001\t\n \u007F \u2028 Zo\u00EB \U0001F4FB")};
    int number = 0;
    for (const QString& name : names) {
        const QString theirs = kUid + QString::number(++number);
        const QString ours = kUid + QString::number(++number);
        QString path;
        {
            Window window(root);
            path = window.store.beginSession(kSaved, theirs, name);
            CHECK(!path.isEmpty());
        }
        const QByteArray json = bytes_of(path + QStringLiteral("/folder.json"));
        const Held held(root, kSaved, theirs, name);
        CHECK(held.path == path && bytes_of(path + QStringLiteral("/folder.json")) == json);
        const Held made(root, kSaved, ours, name);
        QByteArray renamed = json;
        CHECK(bytes_of(made.path + QStringLiteral("/folder.json")) == renamed.replace(theirs.toUtf8(), ours.toUtf8()));
        Window window(root);
        CHECK(window.store.beginSession(kSaved, ours, name) == made.path);
        CHECK(window.store.beginSession(kSaved, theirs, name) == path);
        CHECK(window.store.beginSession(kSaved, ours, QStringLiteral("Site B")) == made.path);
        const Held after(root, kSaved, ours, QStringLiteral("Site B"));
        CHECK(after.path != made.path); /* which is still held */
    }
}

QByteArray
published(const QString& id, const QString& file) {
    QJsonObject line;
    line.insert(QStringLiteral("v"), 1);
    line.insert(QStringLiteral("type"), QStringLiteral("publish"));
    line.insert(QStringLiteral("t"), 1754700000);
    line.insert(QStringLiteral("id"), id);
    line.insert(QStringLiteral("file"), file);
    line.insert(QStringLiteral("start"), 1754700000);
    line.insert(QStringLiteral("duration_ms"), 4000);
    line.insert(QStringLiteral("rate"), 8000);
    return QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n';
}

/* The lock file in a folder the store lists, counts, rewrites the journal of, and empties: held, and left behind. */
void
test_lock_file(const QString& dir) {
    for (const bool stays_held : {true, false}) {
        const QString root = dir + (stays_held ? QStringLiteral("/held") : QStringLiteral("/left"));
        Held held(root, kSaved, kUid, QStringLiteral("Site A"));
        if (!stays_held) {
            dsd_app_recording_hold_release(&held.hold);
        }
        const QString lock = held.path + QStringLiteral("/recordings.lock");
        const QString journal = held.path + QStringLiteral("/recordings.jsonl");
        write(held.path + QStringLiteral("/a.wav"), QByteArray(1000, 'w'));
        write(held.path + QStringLiteral("/TEMP_20250809_010203_00000000000000AA_1.wav"), QByteArray(10, 'w'));
        QByteArray lines = published(QStringLiteral("00000000000000AA-1"), QStringLiteral("a.wav"));
        for (int gone = 2; gone < 6; ++gone) {
            lines += published(QStringLiteral("00000000000000AA-%1").arg(gone), QStringLiteral("gone%1.wav").arg(gone));
        }
        write(journal, lines);
        Window window(root);
        window.pass();
        CHECK(window.store.recordingCount() == 1 && window.store.unfinishedCount() == 1);
        CHECK(window.store.usedBytes() == 1010 && window.store.unfinishedBytes() == 10);
        CHECK(!window.store.isIndexedPath(lock) && window.store.folders().size() == 1);
        CHECK(window.store.compactionsForTest() == 1 && bytes_of(journal).count('\n') == 1);
        CHECK(window.store.deleteAll());
        window.pass();
        CHECK(window.store.recordingCount() == 0 && window.store.deleteFailures() == 0);
        CHECK(!QFile::exists(held.path + QStringLiteral("/a.wav")));
        CHECK(QFile::exists(lock) && QFile(lock).size() == 0);
        CHECK(window.store.beginSession(kSaved, kUid, QStringLiteral("Site A")) == held.path);
    }
}

} // namespace

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    QTemporaryDir empty;
    QTemporaryDir dir;
    CHECK(empty.isValid() && dir.isValid());
    test_settings_folder(); /* first: Qt keeps the path that it finds then */
    test_names(dir.path());
    test_both_ways(dir.path());
    test_lock_file(dir.path());
    test_data_folder(empty.path()); /* last: it changes the environment */
    return 0;
}
