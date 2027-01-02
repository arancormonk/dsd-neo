// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A backup that the window's own lists gave, put into the library that the programs share by the backup screens' model:
 * the question that an inspection ends with, adding it beside a session, putting it in the place of everything, what
 * another program does in between, and an answer that is only half done. */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/backup_seal.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../test_support/qt_library_start.h"
#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "document_import_transport.h"
#include "import_service.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "library_files.h"
#include "library_restore.h"
#include "qt_ui.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "settings_recovery.h"
#include "shared_lists.h"
#include "signal_search_model.h"

using dsd_library::Store;
using dsd_qt::BackupModel;
using dsd_qt::SharedLists;

namespace {

constexpr QLatin1String kPass("correct horse battery");

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

class Host : public dsd_qt::DecoderHost {
  public:
    bool
    isRunning() const override {
        return m_state == Running;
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

    SessionState
    sessionState() const override {
        return m_state;
    }

    void
    setState(SessionState state) {
        m_state = state;
        Q_EMIT sessionStateChanged();
    }

  private:
    SessionState m_state = Idle;
};

/* Runs the event loop until @p done. */
bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return done();
}

/* The lists that all windows of this program show: what another one made ready is known to the next. */
bool
read_anew() {
    if (SharedLists* const lists = SharedLists::instance()) {
        lists->readAgain();
    }
    return true;
}

/* The window on the library, with what takes a restore over. */
struct Window {
    const bool fresh = read_anew();
    Host host;
    std::shared_ptr<dsd_qt::DocumentImportTransport> transport = std::make_shared<dsd_qt::DocumentImportTransport>();
    dsd_qt::ImportService imports{transport};
    dsd_qt::AppPrefs prefs;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::ImportedFilesModel files{&host};
    dsd_qt::DecryptionProfilesModel profiles;
    dsd_qt::SignalSearchModel search{&host, nullptr};
    dsd_qt::SessionArgsBuilder builder{&prefs};
    std::unique_ptr<BackupModel> model =
        std::make_unique<BackupModel>(&host, &imports, transport, dsd_qt::backup::ApplyResult());
    QVariantMap answer;

    Window() {
        dsd_backup_kdf_params kdf = {};
        kdf.log2_n = 14;
        kdf.r = 8;
        kdf.p = 1;
        model->setKdfParams(kdf);
        profiles.setReferences(&systems, &lists);
        builder.setSavedSystems(&systems);
        builder.setDecryptionProfiles(&profiles);
        model->setTakeOver([this](const QVariantMap* own) { return dsd_qt::take_over_restore(own, &prefs, &files); });
        for (const auto told : {&BackupModel::exportPrepared, &BackupModel::exportFinished,
                                &BackupModel::inspectFinished, &BackupModel::restoreFinished}) {
            QObject::connect(model.get(), told, model.get(), [this](const QVariantMap& result) { answer = result; });
        }
    }

    /* What the model answers to @p ask. */
    QVariantMap
    after(const std::function<void()>& ask) {
        answer.clear();
        ask();
        expect("an answer comes", wait_until([this] { return !answer.isEmpty() && !model->busy(); }));
        return answer;
    }

    QVariantMap
    inspect(const QString& document) {
        return after([&] { model->inspectRestore(QUrl::fromLocalFile(document).toString(), kPass); });
    }

    QVariantMap
    add() {
        return after([this] { model->addRestore(); });
    }

    QVariantMap
    replace() {
        return after([this] { model->replaceRestore(); });
    }

    /* Whether the system with the decryption profile can start with it. */
    bool
    startsWithItsKeys() const {
        for (int row = 0; row < systems.count(); ++row) {
            const QVariantMap system = systems.get(row);
            if (!system.value("decryptionProfileUid").toString().isEmpty()) {
                return builder.build(system, QStringLiteral("saved")).value("ok").toBool();
            }
        }
        return false;
    }
};

bool
export_to(const QString& document) {
    Window window;
    return window.after([&] { window.model->prepareExport(kPass); }).value("ok").toBool()
           && window.after([&] { window.model->saveExport(QUrl::fromLocalFile(document).toString()); })
                  .value("ok")
                  .toBool();
}

/* What the window's own lists have: two systems with a file, a scan list, settings of both kinds and a frequency to pass
 * over. */
void
make_own_lists() {
    Window window;
    QTemporaryDir folder;
    QFile source(folder.filePath(QStringLiteral("group.csv")));
    expect("a list", source.open(QIODevice::WriteOnly) && source.write("id,mode,name\n1001,A,Dispatch\n") > 0);
    source.close();
    QVariantMap imported;
    QObject::connect(&window.files, &dsd_qt::ImportedFilesModel::importFinished, &window.files,
                     [&imported](int /*id*/, const QVariantMap& result) { imported = result; });
    (void)window.files.beginImport(source.fileName(), QStringLiteral("group.csv"), QStringLiteral("group"),
                                   QVariantMap(), QString());
    expect("is imported", wait_until([&] { return !imported.isEmpty(); }) && imported.value("ok").toBool());
    const QVariantMap key{{"uid", "first-key"},
                          {"label", "Dispatch"},
                          {"keyId", 17},
                          {"kind", "aes128"},
                          {"material", "00112233445566778899aabbccddeeff"}};
    expect("a profile", window.profiles
                            .saveProfile({{"uid", "managed"},
                                          {"label", "Keys"},
                                          {"protocol", "p25"},
                                          {"mode", "automatic"},
                                          {"keys", QVariantList{key}}})
                            .value("ok")
                            .toBool());
    expect("a system", window.systems.add({{"name", "Metro"},
                                           {"sourceType", "usb"},
                                           {"freqMhz", "851.0125"},
                                           {"decodeFlag", "-ft"},
                                           {"decryptionProfileUid", "managed"},
                                           {"groupCsvPath", imported.value("path")}}));
    expect("one that plays a recording",
           window.systems.add({{"name", "County"}, {"sourceType", "file"}, {"filePath", "/elsewhere/a.wav"}}));
    QVariantMap range = window.search.defaultRange();
    range.insert("name", "Marine");
    expect("a range", window.search.saveRange(-1, range).isEmpty());
    expect("a receiver", window.prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "192.0.2.9"}, {"port", 1234}}));
    expect(
        "a scan list",
        window.lists.add({{"name", "Patrol"}, {"sourceType", "usb"}, {"entries", QVariantList()}, {"isDraft", true}}));
    window.prefs.setMetricUnits(true);
    window.prefs.setExtraArgs(QStringLiteral("-Z"));
    (void)dsd_app_signal_search_permanent_avoid(156800000U);
}

QVariantMap
counts(const QVariantMap& answer, const char* which) {
    return answer.value("question").toMap().value(QLatin1String(which)).toMap();
}

bool
are(const QVariantMap& counted, int systems, int lists, int profiles) {
    return !counted.isEmpty() && counted.value("systems").toInt() == systems
           && counted.value("scanLists").toInt() == lists && counted.value("profiles").toInt() == profiles;
}

/* The other program has one more system. */
void
other_adds(const char* name) {
    dsd_library::Library other;
    dsd_library::Row draft;
    expect("the other reads",
           other.load() == dsd_library::Status::Ok
               && dsd_qt::shared_fields(Store::Systems, {{"name", QLatin1String(name)}, {"sourceType", "usb"}},
                                        &draft.fields));
    draft.mark = other.mark();
    expect("and adds", other.add(Store::Systems, draft).status == dsd_library::Status::Ok);
}

QStringList
staged() {
    return QDir(dsd_qt::json_store_root()).entryList({QStringLiteral("restore-*")}, QDir::Dirs | QDir::Hidden);
}

/* A system of the library for each name. */
QStringList
names(const Window& window) {
    QStringList out;
    for (int row = 0; row < window.systems.count(); ++row) {
        out.append(window.systems.get(row).value("name").toString());
    }
    out.sort();
    return out;
}

/* A confirmed restore that waits for the next start, as a window on its own lists leaves it. */
void
leave_a_restore(const QString& document) {
    Window window;
    expect("confirmed", window.inspect(document).value("ok").toBool()
                            && window.model->commitRestore().value("ok").toBool() && window.model->restorePending());
}

bool
waits() {
    return QFile::exists(dsd_qt::json_store_path(QStringLiteral("restore-pending/COMMITTED")));
}

/* A restore of the time before the library, confirmed and begun. The start leaves it, and the window's own settings, as
 * they are; it is in nobody's way, and is discarded whole. While nobody can tell which lists there are, what was begun
 * can be all that puts the old ones right: nothing is said of it then, and it cannot be discarded. */
void
test_an_old_restore(const QString& document, bool known) {
    Host host;
    const dsd_qt::backup::ApplyResult start = dsd_qt::recover_settings_and_apply_restore(&host);
    expect("the start does not apply it",
           waits() && !dsd_qt::AppPrefs().metricUnits()
               && start.outcome
                      == (known ? dsd_qt::backup::ApplyOutcome::None : dsd_qt::backup::ApplyOutcome::Deferred));
    {
        const Window window;
        expect("nor does a window drop it", waits());
    }
    const QString journal = dsd_qt::json_store_path(QStringLiteral("restore-pending/journal"));
    expect("begun", QDir().mkpath(journal));
    QFile complete(journal + QStringLiteral("/COMPLETE"));
    expect("whole", complete.open(QIODevice::WriteOnly));
    complete.close();
    /* Also when it was stopped once its end was written down: it is still there, and not told as done. */
    for (const char* const outcome : {R"({"outcome":"applied"})", R"({"outcome":"deferred"})"}) {
        QFile result(dsd_qt::json_store_path(QStringLiteral("backup-restore-result.json")));
        expect("as it was told", result.open(QIODevice::WriteOnly) && result.write(outcome) > 0);
        result.close();
        const Window told;
        expect("no start goes on with it", told.model->startupOutcome().value("kind").toString().isEmpty());
    }
    Window window;
    expect("it is told of with its day, if anybody can tell",
           window.model->restorePending() == known && (window.model->restorePendingSince() > 0) == known);
    expect("it refuses nothing",
           window.model->restoreAllowed() && window.inspect(document).value("ok").toBool() == known && waits());
    (void)window.model->discardRestore();
    expect("discarded, or not", window.model->discardDeferredRestore().value("ok").toBool() == known
                                    && waits() == !known && !window.model->restorePending());
}

/* Nobody can tell which lists there are: another program is making a library, and does not get done. */
int
run_without_lists(const QString& document, const QString& config) {
    dsd_file_lock* lock = nullptr;
    const QByteArray takeover = QDir::toNativeSeparators(config + "/library.takeover.lock").toUtf8();
    expect("a library is being made",
           QDir().mkpath(config)
               && dsd_file_lock_take(takeover.constData(), 0, dsd_realtime_mono_ns() + 20000000000ULL, &lock)
                      == DSD_FILE_LOCK_OK);
    expect("no lists", !dsd_test_start_on_library(config) && dsd_library::source() == DSD_APP_LISTS_NONE);
    dsd_file_lock_release(lock);
    test_an_old_restore(document, false);
    return g_failures == 0 ? 0 : 1;
}

/* Beside a session, and with what another program adds in between. */
void
test_add(const QString& document) {
    Window window;
    other_adds("Terminal");
    window.host.setState(dsd_qt::DecoderHost::Running);
    expect("a session refuses no restore, but to replace",
           window.model->restoreAllowed() && !window.model->replaceAllowed());
    QVariantMap answer = window.inspect(document);
    expect("it was read", answer.value("ok").toBool() && answer.value("summary").toMap().value("systems") == 2);
    expect("what it adds", are(counts(answer, "adds"), 2, 1, 1) && counts(answer, "adds").value("files") == 1);
    expect("one plays a recording, which is chosen again", answer.value("question").toMap().value("recordings") == 1);
    expect("what would go", are(counts(answer, "goes"), 1, 0, 0) && are(counts(answer, "here"), 0, 0, 0));
    expect("it is not for the next start",
           staged().size() == 1 && !staged().contains("restore-pending") && !window.model->restorePending());
    expect("replacing waits for the end of the session", window.replace().value("error") == "SessionActive");

    other_adds("Metro");
    answer = window.add();
    /* The other's has nothing in common but the name, so both stay. */
    expect("something changed, and it is asked again", answer.value("error") == "Changed"
                                                           && answer.value("question").toMap().value("versions") == 1
                                                           && are(counts(answer, "adds"), 2, 1, 1));
    expect("nothing of it came in", names(window) == QStringList({"Metro", "Terminal"}) && staged().size() == 1);
    answer = window.add();
    expect("it is in", answer.value("ok").toBool() && are(answer.value("in").toMap(), 2, 1, 1));
    expect("and shown",
           names(window) == QStringList({"County", "Metro", "Metro", "Terminal"}) && window.lists.count() == 1);
    expect("with its file", wait_until([&] { return window.files.rowCount() == 1; }));
    expect("its profile is ready: the system can start", window.profiles.count() == 1 && window.startsWithItsKeys());
    expect("the settings stay", !window.prefs.metricUnits() && window.prefs.appReceiver().value("kind") != "rtltcp"
                                    && window.search.ranges().size() == 1);
    expect("nothing is staged any more", staged().isEmpty() && window.add().value("error") == "Io");

    answer = window.inspect(document);
    expect("all of it is here", are(counts(answer, "adds"), 0, 0, 0) && are(counts(answer, "here"), 2, 1, 1)
                                    && counts(answer, "adds").value("files") == 0);
    (void)window.model->discardRestore();
    expect("declined", staged().isEmpty());
}

/* A store that cannot be put in place: what is in is told, and the rest is asked for. */
void
test_half(const QString& document) {
    Window window;
    expect("there is something to add", window.inspect(document).value("ok").toBool());
    dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
        errno = ENOSPC;
        return step == dsd_library::FileStep::Replace && std::strstr(path, "scan_lists.json") != nullptr
                   ? dsd_library::StepFate::Fail
                   : dsd_library::StepFate::Go;
    });
    const QVariantMap answer = window.add();
    dsd_library::step_hook_for_test(nullptr);
    expect("partly", answer.value("error") == "Partly" && are(answer.value("in").toMap(), 2, 0, 1));
    expect("what came in is shown", window.systems.count() == 2);
    expect("the rest is the question now",
           are(counts(answer, "adds"), 0, 1, 0) && are(counts(answer, "here"), 2, 0, 1));
    expect("and comes in",
           window.add().value("ok").toBool() && window.lists.count() == 1 && window.systems.count() == 2);
}

/* Files go in first. When no record follows them they are told all the same. */
void
test_files_alone(const QString& document) {
    Window window;
    expect("there is something to add", window.inspect(document).value("ok").toBool());
    dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
        errno = ENOSPC;
        return step == dsd_library::FileStep::Replace && std::strstr(path, "library/") != nullptr
                   ? dsd_library::StepFate::Fail
                   : dsd_library::StepFate::Go;
    });
    const QVariantMap answer = window.add();
    dsd_library::step_hook_for_test(nullptr);
    expect("the file is in", answer.value("error") == "Partly" && are(answer.value("in").toMap(), 0, 0, 0)
                                 && answer.value("in").toMap().value("files") == 1);
    (void)window.model->discardRestore();
}

bool g_unread = false; /* the store below cannot be read from the moment that it was put in place */

/* The system puts the last store in place, says that it did not, and then it cannot be read: nobody can tell what came
 * in. With @p again it can be read right after, and the new question knows; else there is none, and no number holds. */
void
test_uncertain(const QString& document, bool again) {
    Window window;
    expect("there is something to add", window.inspect(document).value("ok").toBool());
    static bool reads_again = false;
    reads_again = again;
    g_unread = false;
    dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
        errno = EIO;
        if (std::strstr(path, "scan_lists.json") == nullptr) {
            return dsd_library::StepFate::Go;
        }
        if (step == dsd_library::FileStep::Replace) {
            g_unread = true;
            return dsd_library::StepFate::DoneButFails;
        }
        if (step == dsd_library::FileStep::Read && g_unread) {
            g_unread = !reads_again; /* once */
            return dsd_library::StepFate::Fail;
        }
        return dsd_library::StepFate::Go;
    });
    QVariantMap answer = window.add();
    expect("nobody can tell", answer.value("error") == "Uncertain");
    expect("a question only when a plan was made", answer.contains("question") == again);
    if (!again) {
        answer = window.after([&window] { window.model->askRestore(); });
        expect("nor after another look", !answer.value("ok").toBool() && !answer.contains("question"));
        dsd_library::step_hook_for_test(nullptr);
        expect("and nothing is added by what was asked before", window.add().value("error") == "Library");
    }
    dsd_library::step_hook_for_test(nullptr);
    answer = window.after([&window] { window.model->askRestore(); });
    expect("all of it is here",
           answer.value("ok").toBool() && are(counts(answer, "adds"), 0, 0, 0) && are(counts(answer, "here"), 2, 1, 1));
    expect("and needs no recording", answer.value("question").toMap().value("recordings") == 0);
    SharedLists::instance()->readAgain();
    expect("and shown", window.systems.count() == 2 && window.lists.count() == 1);
    (void)window.model->discardRestore();
}

QString g_systems; /* the store below, and what another program puts there */
QByteArray g_fewer;

/* Another program removes a system just after the lists were read for what is added: both numbers are of what is there. */
void
test_both_plans_are_of_one_reading(const QString& document, const QString& config) {
    Window window;
    expect("all of it is in", window.inspect(document).value("ok").toBool() && window.add().value("ok").toBool());
    g_systems = config + QStringLiteral("/library/saved_systems.json");
    QFile file(g_systems);
    expect("its systems", file.open(QIODevice::ReadOnly));
    QJsonArray systems = QJsonDocument::fromJson(file.readAll()).array();
    file.close();
    expect("two", systems.size() == 2);
    systems.removeLast();
    g_fewer = QJsonDocument(systems).toJson();
    dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
        if (step == dsd_library::FileStep::Read && !g_fewer.isEmpty() && std::strstr(path, "scan_lists.json") != nullptr
            && std::strstr(path, "stores") == nullptr) { /* that one is the backup's */
            QFile store(g_systems);                      /* read before this one */
            (void)(store.open(QIODevice::WriteOnly) && store.write(std::exchange(g_fewer, {})) > 0);
        }
        return dsd_library::StepFate::Go;
    });
    const QVariantMap answer = window.inspect(document);
    dsd_library::step_hook_for_test(nullptr);
    expect("it was removed meanwhile", g_fewer.isEmpty());
    expect("so it is to be added, and is not among what goes", counts(answer, "adds").value("systems") == 1
                                                                   && counts(answer, "here").value("systems") == 1
                                                                   && counts(answer, "goes").value("systems") == 1);
    (void)window.model->discardRestore();
    SharedLists::instance()->readAgain();
}

/* A failure to write the settings that is over says nothing of the next write. */
void
test_an_earlier_failure() {
#ifndef Q_OS_WIN
    Window window;
    const QSettings settings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                             dsd_qt::AppPrefs::settingsApplication());
    const QString folder = QFileInfo(settings.fileName()).path();
    const QVariantMap own{{"ui/metricUnits", window.prefs.metricUnits()}};
    const QFileDevice::Permissions was = QFile::permissions(folder);
    expect("no room", QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
    window.prefs.setMetricUnits(!window.prefs.metricUnits());
    QCoreApplication::processEvents();
    expect("room again", QFile::setPermissions(folder, was));
    expect("saved", dsd_qt::take_over_restore(&own, &window.prefs, &window.files));
#endif
}

/* A stage that nobody confirmed goes at the start, and only then: when its marker cannot be looked at it stays. */
void
test_an_unconfirmed_stage() {
    const QString pending = dsd_qt::json_store_path(QStringLiteral("restore-pending"));
    expect("a stage", QDir().mkpath(pending + QStringLiteral("/stores")));
#ifndef Q_OS_WIN
    const QFileDevice::Permissions was = QFile::permissions(pending);
    expect("closed", QFile::setPermissions(pending, QFileDevice::Permissions()));
    if (!QFileInfo(pending + QStringLiteral("/stores")).exists()) { /* not so for a user who may do everything */
        expect("nobody can tell", !dsd_qt::backup::discard_unconfirmed() && QDir(pending).exists());
        expect("nor whether it was confirmed", dsd_qt::backup::pending_confirmed() == dsd_qt::backup::Confirmed::Untold
                                                   && !dsd_qt::backup::pending_committed());
        expect("so a start takes nothing away",
               dsd_qt::backup::apply_pending_restore({}).outcome == dsd_qt::backup::ApplyOutcome::Deferred
                   && QDir(pending).exists());
    }
    expect("open again", QFile::setPermissions(pending, was));

    // Not even whether it is there: the same answer, and no start goes by lists that it may replace.
    const QString data = dsd_qt::json_store_root();
    const QFileDevice::Permissions was_data = QFile::permissions(data);
    expect("the folder is closed", QFile::setPermissions(data, QFileDevice::ReadOwner));
    if (!QFileInfo::exists(pending)) {
        expect("it may be there", dsd_qt::backup::pending_confirmed() == dsd_qt::backup::Confirmed::Untold
                                      && !dsd_qt::backup::discard_unconfirmed());
        expect("a start waits",
               dsd_qt::backup::apply_pending_restore({}).outcome == dsd_qt::backup::ApplyOutcome::Deferred);
    }
    expect("and open again", QFile::setPermissions(data, was_data) && QDir(pending).exists());
#endif
    expect("it was not", dsd_qt::backup::pending_confirmed() == dsd_qt::backup::Confirmed::No);
    {
        const Window window;
        expect("it goes", !QDir(pending).exists() && !window.model->restorePending());
    }
}

/* The window's part of a backup is read before anything is replaced: a file that cannot be read is not an empty one. */
void
test_unread_settings(const QString& document) {
    Window window;
    expect("asked", window.inspect(document).value("ok").toBool() && staged().size() == 1);
    const QString folder = dsd_qt::json_store_path(staged().value(0));
    for (const char* const name : {"/prefs.json", "/avoids.json"}) {
        const QString path = folder + QLatin1String(name);
        const QString aside = path + QStringLiteral(".aside");
        expect("it goes", QFile::rename(path, aside));
        dsd_qt::LibraryRestore restore(folder, dsd_qt::json_store_root());
        const QVariantMap answer = restore.ask();
        expect("it can be added, but not replace anything",
               answer.value("ok").toBool() && answer.value("question").toMap().value("settingsUnread").toBool());
        expect("nothing is replaced", restore.replace().value("error") == "StagingFailed");
        expect("it is back", QFile::rename(aside, path));
    }
    dsd_qt::LibraryRestore restore(folder, dsd_qt::json_store_root());
    const QVariantMap answer = restore.ask();
    expect("read", !answer.value("question").toMap().value("settingsUnread").toBool());
    expect("only the window's own are kept", restore.ownSettings().contains("ui/metricUnits")
                                                 && !restore.ownSettings().contains("rr/appKey")
                                                 && !restore.ownSettings().contains("decode/extraArgs"));
    (void)window.model->discardRestore();
}

/* Another program keeps the lists from being read right after a restore: the window's next look reads them. */
void
test_read_later() {
    Window window;
    const int before = window.systems.count();
    other_adds("Late");
    dsd_file_lock* lock = nullptr;
    expect("the other has the lock", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
    SharedLists::instance()->readAgain();
    SharedLists::instance()->readAgain();
    expect("what is shown stays", window.systems.count() == before);
    SharedLists::instance()->lookAgain(false);
    expect("nor does a look change it then", window.systems.count() == before);
    dsd_file_lock_release(lock);
    SharedLists::instance()->lookAgain(false);
    expect("then it is read", window.systems.count() == before + 1);
}

void
test_replace(const QString& document) {
    Window window;
    other_adds("Terminal");
    QVariantMap answer = window.inspect(document);
    const QVariantMap goes = counts(answer, "goes");
    other_adds("Another");
    expect("something changed", window.replace().value("error") == "Changed");
    expect("the number is another one",
           counts(window.answer, "goes").value("systems").toInt() == goes.value("systems").toInt() + 1);
    /* A session of any program that uses a file. */
    expect("a session", dsd_managed_session_begin() == 0);
    const int shown = counts(window.answer, "goes").value("systems").toInt();
    other_adds("Third");
    answer = window.replace();
    expect("it is in use", answer.value("error") == "InUse" && !answer.value("usedBy").toString().isEmpty());
    expect("with the numbers of now", counts(answer, "goes").value("systems").toInt() == shown + 1);
    dsd_managed_session_end();
    expect("another frequency is passed over by now", dsd_app_signal_search_avoid_remove(156800000U) == 0
                                                          && dsd_app_signal_search_permanent_avoid(162550000U) == 0);
    answer = window.replace();
    expect("replaced", answer.value("ok").toBool() && answer.value("settingsSaved").toBool());
    expect("no setting goes to the screen", answer.keys() == QStringList({"action", "ok", "settingsSaved"}));
    expect("the open window has the receiver, the range and the profile of the backup",
           window.prefs.appReceiver().value("host") == "192.0.2.9" && window.search.ranges().size() == 2
               && window.profiles.count() == 1 && window.startsWithItsKeys());
    expect("its lists are all there is",
           names(window) == QStringList({"County", "Metro"}) && window.lists.count() == 1);
    expect("with the window's own settings", window.prefs.metricUnits());
    std::vector<std::uint32_t> avoids(8);
    avoids.resize(dsd_app_signal_search_avoids_get(avoids.data(), avoids.size()));
    expect("and its frequencies to pass over", avoids == std::vector<std::uint32_t>({156800000U}));
    expect("and the shared ones of the library", window.prefs.extraArgs() == "-Z");
    expect("nothing is staged any more", staged().isEmpty());
}

/* The window closes over a question: the next start finds nothing of it. */
void
test_closed_over_a_question(const QString& document) {
    {
        Window window;
        expect("asked", window.inspect(document).value("ok").toBool() && staged().size() == 1);
    }
    expect("nothing is left", staged().isEmpty());
}

/* The settings file could not be repaired, and this run writes a copy of it: what was restored into that is gone at the
 * next start, so it is not told as saved. The last case, for the copy is what this program has from here on. */
void
test_a_scratch_copy() {
    const QVariantMap own{{"ui/metricUnits", true}};
    {
        Window window;
        expect("saved", dsd_qt::take_over_restore(&own, &window.prefs, &window.files));
    }
    const QSettings settings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                             dsd_qt::AppPrefs::settingsApplication());
    QFile file(settings.fileName());
    expect("damaged", QDir().mkpath(QFileInfo(file).path()) && file.open(QIODevice::WriteOnly)
                          && file.write("[zz]\nkeep=1\nthis line has no equals sign\nafter=2\n") > 0);
    file.close();
    dsd_qt::SettingsRecoveryEnv env;
    env.writeFails = [](const char* step, const QString& /*path*/) { return std::strcmp(step, "rewrite") == 0; };
    expect("on a copy", dsd_qt::recover_ini_settings(QSettings::IniFormat, dsd_qt::AppPrefs::settingsOrganization(),
                                                     dsd_qt::AppPrefs::settingsApplication(), env)
                            == dsd_qt::SettingsRecovery::Scratch);
    Window window;
    expect("not saved for good", !dsd_qt::take_over_restore(&own, &window.prefs, &window.files));
}

/* Empties the library, its files too. */
void
empty_library(const QString& config) {
    dsd_library::Library library;
    expect("it reads", library.load() == dsd_library::Status::Ok);
    for (const Store store : {Store::ScanLists, Store::Systems, Store::Profiles}) {
        while (!library.rows(store).empty()) {
            const dsd_library::Row row = library.rows(store).front();
            expect("gone", library.remove(store, row).status == dsd_library::Status::Ok);
        }
    }
    QDir imports(config + QStringLiteral("/imports"));
    expect("its files", imports.removeRecursively() && QDir().mkpath(imports.path()));
    SharedLists::instance()->readAgain();
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("library-restore-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString config = folder.filePath(QStringLiteral("config"));
    const QString document = folder.filePath(QStringLiteral("own.dsdbak"));
    const QString store = dsd_qt::json_store_path(QStringLiteral("signal-search-history.v1"));
    expect("the search's store", dsd_app_signal_search_store_open(store.toUtf8().constData()) == 0);
    make_own_lists();
    expect("the backup", export_to(document));
    {
        dsd_qt::AppPrefs prefs;
        prefs.setMetricUnits(false);
    }
    {
        Host host;
        leave_a_restore(document);
        expect("on the window's own lists the start applies it",
               dsd_qt::recover_settings_and_apply_restore(&host).outcome == dsd_qt::backup::ApplyOutcome::Applied
                   && !waits() && dsd_qt::AppPrefs().metricUnits());
        dsd_qt::AppPrefs().setMetricUnits(false);
    }
    leave_a_restore(document);
    if (argc == 2) { /* --no-lists */
        return run_without_lists(document, config);
    }
    const int end = dsd_test_library_or_end(folder.path(), config);
    if (end >= 0) {
        return end;
    }
    test_an_old_restore(document, true);
    test_add(document);
    empty_library(config);
    test_files_alone(document);
    empty_library(config);
    test_uncertain(document, true);
    empty_library(config);
    test_uncertain(document, false);
    empty_library(config);
    test_half(document);
    empty_library(config);
    test_both_plans_are_of_one_reading(document, config);
    test_an_unconfirmed_stage();
    test_unread_settings(document);
    test_replace(document);
    test_read_later();
    test_closed_over_a_question(document);
    test_an_earlier_failure();
    test_a_scratch_copy();
    dsd_app_signal_search_store_close();
    dsd_test_leave_library(config);
    QDir(dsd_qt::json_store_root()).removeRecursively();
    return g_failures == 0 ? 0 : 1;
}
