// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the window opens on where the programs share their lists, through its real start (ui_load()): the welcome
 * pages, or Listen. One case for each argument.
 */

#include <QByteArray>
#include <QByteArrayView>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QSettings>
#include <QString>
#include <QTemporaryDir>
#include <QVariant>
#include <QtLogging>
#include <cstring>
#include <memory>
#include <qtenvironmentvariables.h>

#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "decoder_host_desktop.h"
#include "diagnostics_log.h"
#include "qml_gc_policy.h"
#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "qt_ui.h"
#include "settings_path.h"
#include "settings_recovery.h"

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

struct Case {
    const char* name;
    /* A store of the library and what is in it; null for none. */
    const char* store;
    const char* rows;
    bool welcomes;
    const char* section;
};

constexpr Case kCases[] = {
    {"nothing", nullptr, nullptr, true, "systems"},
    {"systems", "saved_systems.json", R"([{"uid":"0a0b0c0d-0000-4000-8000-000000000001","name":"Here"}])", false,
     "systems"},
    {"scan_lists", "scan_lists.json", R"([{"uid":"0a0b0c0d-0000-4000-8000-000000000002","name":"Two"}])", false,
     "scanLists"},
    {"damaged", "saved_systems.json", "[7", false, "systems"},
};

void
run(const Case& one) {
    if (one.store != nullptr) {
        QFile file(dsd_test_library_store(QString::fromLatin1(one.store)));
        check("a store", file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(one.rows) > 0);
    }
    dsd_gui::DecoderHostDesktop host;
    const auto engine = std::make_unique<QQmlApplicationEngine>();
    check("the UI loads", dsd_qt::ui_load(*engine, &host));
    const auto* prefs = engine->findChild<dsd_qt::AppPrefs*>();
    const QObject* const window = engine->rootObjects().value(0);
    const QObject* const home = window != nullptr ? window->findChild<QObject*>(QStringLiteral("homeScreen")) : nullptr;
    const QObject* const welcome =
        window != nullptr ? window->findChild<QObject*>(QStringLiteral("onboardingScreen")) : nullptr;
    if (prefs == nullptr || home == nullptr || welcome == nullptr) {
        check("the screens are there", false);
        return;
    }
    check("the welcome pages", welcome->property("visible").toBool() == one.welcomes);
    check("or Listen", home->property("visible").toBool() != one.welcomes);
    check("on its section", home->property("section").toString() == QLatin1String(one.section));
    check("nothing of it is stored", !prefs->onboardingDone() && dsd_qt::AppPrefs().listenSection() == "systems");
}

/* A start that has recovered the settings and settled the restore hands that on: ui_load() does neither once more. */
void
run_settled() {
    const QString file = dsd_qt::settings_file_path(QSettings::IniFormat, dsd_qt::AppPrefs::settingsOrganization(),
                                                    dsd_qt::AppPrefs::settingsApplication());
    const auto damage = [&file] {
        QFile settings(file);
        return QDir().mkpath(QFileInfo(file).path()) && settings.open(QIODevice::WriteOnly)
               && settings.write(QByteArray("[tuner]\nppm=3\n\0\0[", 18)) > 0;
    };
    check("damaged settings", damage() && dsd_qt::recover_settings_files());
    check("they are kept", QFileInfo::exists(file + QStringLiteral(".unreadable-1")) && damage());
    dsd_qt::backup::ApplyResult restore;
    restore.outcome = dsd_qt::backup::ApplyOutcome::Applied;
    dsd_gui::DecoderHostDesktop host;
    const auto engine = std::make_unique<QQmlApplicationEngine>();
    check("the UI loads", dsd_qt::ui_load(*engine, &host, &restore));
    check("nothing is recovered again", !QFileInfo::exists(file + QStringLiteral(".unreadable-2")));
    const auto* backup = engine->findChild<dsd_qt::BackupModel*>();
    check("the restore is told",
          backup != nullptr
              && backup->property("startupOutcome").toMap().value("kind").toString() == QLatin1String("applied"));
}

} // namespace

int
main(int argc, char** argv) {
    (void)dsd_qt::applyQmlGcPolicy(); // as the program does, before any thread
    const QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("gui-welcome-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString home = QFileInfo(folder.path()).canonicalFilePath();
    const QString config = home + QStringLiteral("/config");
    qputenv("DSD_NEO_CONFIG", QFile::encodeName(home + QStringLiteral("/none.ini")));
    if (!folder.isValid() || !QDir().mkpath(config)) {
        return 1;
    }
    const int ended = dsd_test_library_or_end(home, config);
    if (ended >= 0) {
        return ended;
    }
    dsd_qt::ui_apply_style();
    bool known = argc == 2 && std::strcmp(argv[1], "settled") == 0;
    if (known) {
        run_settled();
    }
    for (const Case& one : kCases) {
        if (argc == 2 && std::strcmp(argv[1], one.name) == 0) {
            known = true;
            run(one);
        }
    }
    check("such a case", known);
    dsd_qt::DiagnosticsLog::closeFiles(); // Windows removes no file that is open
    dsd_test_leave_library(config);
    return g_failures == 0 ? 0 : 1;
}
