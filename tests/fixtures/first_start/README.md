# Files of users of older versions

What a start on the shared library finds (`tests/cli/test_cli_first_start.py`, `tests/gui/test_gui_first_start.py`).
Each folder was written by the version that it is named after, not by hand, so that a change of today's writers cannot
change it. All names, ids and frequencies are made up, and the one key is no real one. The tests work on copies, with
the receiver's address replaced.

## v2.14.1

The config folder of somebody who uses the terminal program:

| Import | What it is |
|---|---|
| `Metro - North` | a DMR system (Capacity Plus) with its group list and its channel map, which are one import |
| `County - West` | a P25 simulcast system with both |
| `Harbor - 2 repeaters` | NXDN repeaters that are scanned |
| `Valley` | a P25 system with both, from before the record said how to receive it |

**config.ini** is what the program saved after `dsd-neo --config --interactive-setup` with these answers: `3` (rtl_tcp),
`192.0.2.10`, `1234`, `451.0125M`, gain `30`, ppm `2`, bandwidth `24`, squelch `0`, monitor gain `1`; `4` (DMR), not
trunked; no PulseAudio, muted, no terminal frontend. The address belongs to nobody. The session ends as no receiver
answers, and its end saves the file.

**imports/** was made by the version's own functions. Its wizard asks RadioReference, which has none of these systems.
The program below puts made-up answers in their place, and lets the version plan the import, make the text of each file
and write it. Only the name of a file is put together here, as `rr_import_compose_stem()` does it. It was compiled at
the tag with the include folders `include` and `src/core/file`, linked as `apps/dsd-cli` links `dsd-neo`, and run with
`HOME` and the XDG folders in an empty folder:

```c
// The imports of a terminal user, by the own code of v2.14.1: the plan of an import with its CSV texts, and the writers
// of the files. Only what RadioReference would have answered is made up. Usage: make_terminal <new folder>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int sid;
    const char *name, *type, *flavor, *voice;
    dsd_rr_site sites[2];
    size_t site_count;
    dsd_rr_talkgroup groups[2];
    size_t group_count;
    int is_old; /* from before a record said how to receive the system */
} Import;

/* One file and its record, as rr_import_emit() in rr_wizard_core.c. */
static int
emit(const char* dir, const Import* from, const dsd_rr_import_plan* plan, const char* kind, const char* text,
     size_t len) {
    char path[1024];
    dsd_rr_provenance p = {0};
    if (text == NULL) {
        return 0;
    }
    snprintf(path, sizeof path, "%s/%s%s%s %s.csv", dir, from->name, from->is_old ? "" : " - ",
             from->is_old ? "" : plan->site_label, kind);
    snprintf(p.kind, sizeof p.kind, "%s", kind);
    snprintf(p.site_ids, sizeof p.site_ids, "%s", plan->site_ids);
    snprintf(p.system_name, sizeof p.system_name, "%s", from->name);
    snprintf(p.site_label, sizeof p.site_label, "%s", from->is_old ? "" : plan->site_label);
    p.sid = from->sid;
    p.partial_enc_as_de = plan->partial_enc_as_de;
    p.imported_at = 1790000000;
    if (!from->is_old) {
        dsd_rr_recipe_from_plan(plan, &p.recipe);
    }
    return dsd_app_import_write(path, text, len) != 0 || dsd_app_import_provenance_write(path, &p) != 0;
}

static int
import(const char* dir, const Import* from) {
    const size_t all[] = {0, 1};
    const dsd_rr_import_options options = {-1, -1, 1, DSD_RR_TG_POLICY_LEGACY};
    dsd_rr_system_info info;
    dsd_rr_import_plan plan = {0};
    memset(&info, 0, sizeof info);
    snprintf(info.name, sizeof info.name, "%s", from->name);
    snprintf(info.type_descr, sizeof info.type_descr, "%s", from->type);
    snprintf(info.flavor_descr, sizeof info.flavor_descr, "%s", from->flavor);
    snprintf(info.voice_descr, sizeof info.voice_descr, "%s", from->voice);
    info.protocol = dsd_rr_protocol_classify(from->type, from->flavor, from->voice);
    info.supported = info.protocol != DSD_RR_PROTO_UNSUPPORTED;
    info.conventional = dsd_rr_protocol_is_conventional(info.protocol);
    info.trunked = dsd_rr_protocol_is_trunked(info.protocol);
    int failed = dsd_rr_import_plan_build(&info, from->sites, from->site_count, all, from->site_count, from->groups,
                                          from->group_count, &options, &plan)
                     != 0
                 || !plan.ok;
    if (failed) {
        fprintf(stderr, "%s: %s\n", from->name, plan.blocked_reason);
    }
    failed = failed || emit(dir, from, &plan, "group", plan.group_csv_text, plan.group_csv_len)
             || emit(dir, from, &plan, "chan", plan.chan_csv_text, plan.chan_csv_len);
    dsd_rr_import_plan_free(&plan);
    return failed;
}

int
main(int argc, char** argv) {
    dsd_rr_site_freq metro[] = {{.freq_hz = 451012500, .lcn = 1}, {.freq_hz = 451037500, .lcn = 2}};
    dsd_rr_site_freq county[] = {{.freq_hz = 851012500, .lcn = -1, .is_control = 1, .use = "d"},
                                 {.freq_hz = 851037500, .lcn = -1}};
    dsd_rr_site_freq east[] = {{.freq_hz = 453112500, .lcn = -1}};
    dsd_rr_site_freq west[] = {{.freq_hz = 453137500, .lcn = -1}};
    dsd_rr_site_freq valley[] = {{.freq_hz = 852012500, .lcn = -1, .is_control = 1, .use = "d"}};
    const Import imports[] = {
        {7,
         "Metro",
         "DMR",
         "Motorola Capacity Plus (MOTOTRBO)",
         "",
         {{.site_db_id = 41, .site_number = 1, .descr = "North", .freqs = metro, .freq_count = 2}},
         1,
         {{.tg_dec = 1, .tg_dec_valid = 1, .alpha_tag = "One"},
          {.tg_dec = 2, .tg_dec_valid = 1, .alpha_tag = "Two", .enc = 2}},
         2,
         0},
        {8,
         "County",
         "Project 25",
         "Phase II",
         "",
         {{.site_db_id = 52,
           .site_number = 1,
           .descr = "West",
           .modulation = "CQPSK",
           .freqs = county,
           .freq_count = 2}},
         1,
         {{.tg_dec = 1001, .tg_dec_valid = 1, .alpha_tag = "Dispatch", .category = "Fire"}},
         1,
         0},
        {9,
         "Harbor",
         "NXDN",
         "Conventional Networked 4800",
         "",
         {{.site_db_id = 61, .site_number = 1, .descr = "East", .freqs = east, .freq_count = 1},
          {.site_db_id = 62, .site_number = 2, .descr = "West", .freqs = west, .freq_count = 1}},
         2,
         {{0}},
         0,
         0},
        {10,
         "Valley",
         "Project 25",
         "Phase I",
         "",
         {{.site_db_id = 71, .descr = "Mill", .freqs = valley, .freq_count = 1}},
         1,
         {{.tg_dec = 5, .tg_dec_valid = 1, .alpha_tag = "Five"}},
         1,
         1},
    };
    int failed = argc != 2;
    for (size_t i = 0; !failed && i < sizeof imports / sizeof *imports; i++) {
        failed = import(argv[1], &imports[i]);
    }
    return failed;
}
```

## window

The data and settings of somebody who uses the desktop window, as it was at commit 0e74430c1, the last one before it
could work on the shared library:

- three systems: `Lakeside` on the receiver TEST0001 with an imported group list and the decryption profile `Keys`,
  `Depot` on an rtl_tcp server, and `Recording`, which plays a capture of `tests/fixtures/iq`
- two scan lists: `Patrol`, and the draft `Someday`
- what it recorded and noted as `Recording` was played once. The sound itself is not here: the test makes a silent file
  of its length
- `restore-pending`: a backup with one system more, `From the backup`, that was confirmed and not applied yet. Only the
  case that asks for it gets it

`@HOME@` stands for the home folder and `@CAPTURES@` for `tests/fixtures/iq`. The test puts its own folders there, and
the new sums into `restore-pending`. The ids are new ones each time the files are made. On Windows the path of the temp
folder has to be one that the system's code page can write: the programs read `APPDATA` in it.

The window's own models wrote it all, in the program below. At that commit it was built like `dsd-neo_test_gui_session`,
with its include folders and `dsd-neo_gui`, and run offscreen with `TZ=UTC`, and with `HOME` and the XDG folders in an
empty folder. Its logs, locks and cache were left out.

```cpp
// The data and settings of a window user, by the window's own models. Usage: make_window <capture.iq>, offscreen, with
// HOME and the XDG folders in an empty folder.
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QUrl>
#include <functional>

#include "app_prefs.h"
#include "backup_model.h"
#include "call_history_model.h"
#include "decoder_host_desktop.h"
#include "decryption_profiles_model.h"
#include "diagnostics_log.h"
#include "imported_files_model.h"
#include "qt_ui.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"

static int g_failed;

static void
expect(const char* what, bool ok) {
    if (!ok) {
        qWarning("FAIL: %s", what);
        g_failed = 1;
    }
}

static bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return done();
}

class SilentHost : public dsd_gui::DecoderHostDesktop {
  public:
    bool
    start(const QStringList& argv) override {
        QStringList silent = argv;
        silent[silent.indexOf(QStringLiteral("-o")) + 1] = QStringLiteral("null");
        return dsd_gui::DecoderHostDesktop::start(silent);
    }
};

static void
make(QQmlApplicationEngine& engine, const dsd_gui::DecoderHostDesktop& host, const QString& capture) {
    auto* systems = engine.findChild<dsd_qt::SavedSystemsModel*>();
    auto* lists = engine.findChild<dsd_qt::ScanListsModel*>();
    auto* files = engine.findChild<dsd_qt::ImportedFilesModel*>();
    auto* profiles = engine.findChild<dsd_qt::DecryptionProfilesModel*>();
    auto* prefs = engine.findChild<dsd_qt::AppPrefs*>();

    QFile source(QDir::homePath() + "/group.csv");
    expect("a list",
           source.open(QIODevice::WriteOnly) && source.write("DEC,Mode,Name\n1001,A,Dispatch\n1002,DE,Two\n") > 0);
    source.close();
    QVariantMap imported;
    QObject::connect(files, &dsd_qt::ImportedFilesModel::importFinished, files,
                     [&imported](int, const QVariantMap& result) { imported = result; });
    (void)files->beginImport(source.fileName(), "group.csv", "group", {}, {});
    expect("is imported", wait_until([&] { return !imported.isEmpty(); }) && imported.value("ok").toBool());

    const QVariantMap key{{"uid", "first-key"},
                          {"label", "Dispatch"},
                          {"keyId", 17},
                          {"kind", "aes128"},
                          {"material", "00112233445566778899aabbccddeeff"}};
    expect("a profile", profiles
                            ->saveProfile({{"uid", "keys"},
                                           {"label", "Keys"},
                                           {"protocol", "p25"},
                                           {"mode", "automatic"},
                                           {"keys", QVariantList{key}}})
                            .value("ok")
                            .toBool());
    expect("three systems", systems->add({{"name", "Lakeside"},
                                          {"sourceType", "usb"},
                                          {"rtlSerial", "TEST0001"},
                                          {"freqMhz", "851.0375"},
                                          {"decodeFlag", "-ft"},
                                          {"trunking", true},
                                          {"decryptionProfileUid", "keys"},
                                          {"groupCsvPath", imported.value("path")}})
                                && systems->add({{"name", "Depot"},
                                                 {"sourceType", "rtltcp"},
                                                 {"host", "192.0.2.10"},
                                                 {"port", 1234},
                                                 {"freqMhz", "452.0125"},
                                                 {"decodeFlag", "-fs"}})
                                && systems->add({{"name", "Recording"},
                                                 {"sourceType", "file"},
                                                 {"filePath", QString()},
                                                 {"decodeFlag", "-fs"},
                                                 {"extraArgs", "--iq-replay " + capture + " --iq-replay-rate fast"}}));
    const QVariantMap entry{
        {"uid", "one"}, {"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "154.43"}, {"enabled", true}};
    expect("a scan list and a draft",
           lists->add(
               {{"name", "Patrol"}, {"sourceType", "usb"}, {"rtlSerial", "TEST0001"}, {"entries", QVariantList{entry}}})
               && lists->add(
                   {{"name", "Someday"}, {"sourceType", "usb"}, {"entries", QVariantList()}, {"isDraft", true}}));
    prefs->setOnboardingDone(true);
    prefs->setMetricUnits(true);
    prefs->setRecordCalls(true);
    prefs->setRecordingLimitMb(250);

    QString uid;
    for (int row = 0; row < systems->count(); row++) {
        if (systems->get(row).value("name") == "Recording") {
            uid = systems->get(row).value("uid").toString();
        }
    }
    const auto* history = engine.findChild<dsd_qt::CallHistoryModel*>();
    expect("the UI plays it",
           QMetaObject::invokeMethod(engine.rootObjects().value(0), "startSavedByUid", Q_ARG(QVariant, uid),
                                     Q_ARG(QVariant, QVariant()), Q_ARG(QVariant, QVariant())));
    expect("to its end", wait_until([&] {
               return history->rowCount() > 0 && !host.isRunning() && host.sessionState() == dsd_qt::DecoderHost::Idle;
           }));
}

/* A backup with one system more, confirmed to be restored: the next start applies it. */
static void
leave_a_restore(const QQmlApplicationEngine& engine) {
    auto* systems = engine.findChild<dsd_qt::SavedSystemsModel*>();
    auto* backup = engine.findChild<dsd_qt::BackupModel*>();
    const QString passphrase = QStringLiteral("correct horse battery");
    const QString document = QUrl::fromLocalFile(QDir::homePath() + "/backup").toString();
    QVariantMap answer;
    for (const auto told : {&dsd_qt::BackupModel::exportPrepared, &dsd_qt::BackupModel::exportFinished,
                            &dsd_qt::BackupModel::inspectFinished}) {
        QObject::connect(backup, told, backup, [&answer](const QVariantMap& result) { answer = result; });
    }
    const auto goes = [&](const std::function<void()>& ask) {
        answer.clear();
        ask();
        return wait_until([&] { return !answer.isEmpty() && !backup->busy(); }) && answer.value("ok").toBool();
    };
    expect("a system for the backup",
           systems->add(
               {{"name", "From the backup"}, {"sourceType", "usb"}, {"freqMhz", "460.0125"}, {"decodeFlag", "-fs"}}));
    expect("the backup",
           goes([&] { backup->prepareExport(passphrase); }) && goes([&] { backup->saveExport(document); }));
    expect("the system goes again", systems->remove(systems->count() - 1));
    expect("the restore waits",
           goes([&] { backup->inspectRestore(document, passphrase); }) && backup->commitRestore().value("ok").toBool());
}

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName("DSD-neo"); // as apps/dsd-gui/main.cpp
    QCoreApplication::setOrganizationName("dsd-neo");
    dsd_qt::ui_apply_style();
    SilentHost host;
    {
        QQmlApplicationEngine engine;
        expect("the UI loads", argc == 2 && dsd_qt::ui_load(engine, &host));
        if (g_failed == 0) {
            make(engine, host, QString::fromLocal8Bit(argv[1]));
            leave_a_restore(engine);
        }
    }
    dsd_qt::DiagnosticsLog::closeFiles();
    return g_failed;
}
```
