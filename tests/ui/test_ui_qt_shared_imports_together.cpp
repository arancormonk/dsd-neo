// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* UI_QT_SHARED_TOGETHER: the window's part. The terminal's real wizard and browser (test_ui_shared_wizard.c) are another
 * program on the same folder, both at once, and each does its next part when the other one is through with its own
 * (both_programs_check.py): what one imports the other one lists, takes for its session,
 * refreshes and removes. */

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/import_record.h>

#include <utility>
#include "imported_files_model.h"
#include "second_process.h"
#include "shared_imports_checks.h"
#include "shared_imports_radioreference.h"

namespace shared_imports_checks {

namespace {

using dsd_qt::ImportedFilesModel;

constexpr const char* kGroup = "SARA — Johnson group.csv";
constexpr const char* kTheirGroup = "SARA Network - Johnson Co Simulcast group.csv";
constexpr const char* kTheirChan = "SARA Network - Johnson Co Simulcast chan.csv";
constexpr const char* kInUse = "The file is in use by the terminal program.";

/* The other program does its part @p number, and this one waits. */
void
their_turn(int number) {
    const QByteArray folder = temp_folder().toUtf8();
    expect("the other program is told",
           dsd_test_mark_set(folder.constData(), QByteArray("terminal-" + QByteArray::number(number)).constData())
               == 0);
    if (dsd_test_mark_await(folder.constData(), QByteArray("window-" + QByteArray::number(number)).constData()) != 0) {
        qFatal("the terminal program does not come to an end with part %d", number);
    }
}

dsd_import_record
record_of(const QString& name) {
    dsd_app_import_entry entry = {};
    expect("an import with its record",
           dsd_app_import_read(QDir::toNativeSeparators(import_path(name)).toUtf8().constData(), &entry)
               == DSD_APP_IMPORT_VALID);
    return entry.record;
}

/* Whether this program's session can take hold of the import @p name, as it does before a command names it. That the
 * decoder loads it then is not shown here. */
bool
can_be_held(ImportedFilesModel& files, const QString& name) {
    QString said = "nothing";
    dsd_managed_session_begin();
    (void)dsd_managed_session_narrow();
    const QMetaObject::Connection told =
        QObject::connect(&files, &ImportedFilesModel::sessionFileHeld, &files,
                         [&said](int /*id*/, const QString& refusal) { said = refusal; });
    const QVariantMap row = row_of(files, name);
    (void)files.holdForSession(row.value("path").toString(), row.value("mark").toString());
    expect("the session is answered", wait_for(files, [&said]() { return said != "nothing"; }));
    QObject::disconnect(told);
    settle(files);
    dsd_managed_session_end();
    return said.isEmpty();
}

/* What the terminal refreshed keeps the window's answers. */
void
expect_refreshed_by_terminal() {
    const dsd_import_record refreshed = record_of(kGroup);
    expect("the terminal's refresh is in", file_at(import_path(kGroup)).contains("52 FIRE RENAMED"));
    expect("it kept the window's answer and how to start", refreshed.policy == 1 && refreshed.rr.recipe.present == 1);
}

/* The window lists what the terminal imported, takes hold of it, refreshes and removes it. */
void
expect_terminals_import(Window& window) {
    ImportedFilesModel& files = window.files;
    expect("the window lists what the terminal imported",
           shown_names(files).contains(kTheirGroup) && row_of(files, kTheirChan).value("type") == "chan"
               && files.fromRadioReference(files.rowForPath(import_path(kTheirGroup)))
               && files.countedRows(import_path(kTheirGroup)) > 1);
    expect("and its session can take hold of it", can_be_held(files, kTheirGroup) && can_be_held(files, kTheirChan));
    window.recorded.edits = {{"52 FIRE DISPATCH", "52 FIRE AGAIN"}};
    const dsd_import_record before = record_of(kTheirGroup);
    expect("and refresh it", window.refresh(kTheirGroup).value("ok").toBool()
                                 && window.refresh(kTheirChan).value("ok").toBool()
                                 && file_at(import_path(kTheirGroup)).contains("52 FIRE AGAIN"));
    const dsd_import_record after = record_of(kTheirGroup);
    expect("by the terminal's answer",
           after.policy == before.policy && before.policy == 3 && after.rr.recipe.tune_hz == before.rr.recipe.tune_hz);
    expect("and remove it", remove_import(files, row_of(files, kTheirGroup)).value("state") == "removed"
                                && remove_import(files, row_of(files, kTheirChan)).value("state") == "removed");
}

} // namespace

void
check_together() {
    Window window;
    ImportedFilesModel& files = window.files;
    window.load(kP25);
    expect("the window imports a system", window.import({0}, {{"encryptionPolicy", 1}}).value("ok").toBool());
    (void)source_file("keys.csv", "id,value\n01,0A0A0B0B0C\n");
    const QVariantMap bundle =
        import_file(files, source_file("with.csv", "channel,frequency,keys_hex_csv\n1,450000000,keys.csv\n"), "chan");
    expect("and a map with its keys", bundle.value("ok").toBool());

    // It lists both, starts from the system, and takes the map.
    their_turn(1);
    const QByteArray list = file_at(import_path(kGroup));
    const QVariantMap refused = window.refresh(kGroup);
    expect("what the terminal uses is not replaced",
           !refused.value("ok").toBool() && refused.value("detail") == kInUse && file_at(import_path(kGroup)) == list);
    const QVariantMap stays = remove_import(files, row_of(files, kGroup));
    expect("nor removed",
           stays.value("state") == "refused" && stays.value("message") == kInUse && QFile::exists(import_path(kGroup)));

    // It refreshes the system, imports the same site and ends.
    their_turn(2);
    settle(files);
    expect_refreshed_by_terminal();
    expect_terminals_import(window);

    // A new start of it lists the window's system alone and deletes that.
    their_turn(3);
    settle(files);
    expect("the map is left", shown_names(files) == QStringList("with.csv") && names_there().isEmpty());
    expect("and goes with its keys",
           remove_import(files, files.get(0)).value("state") == "removed" && QDir(import_path("bundles")).isEmpty());
}

} // namespace shared_imports_checks
