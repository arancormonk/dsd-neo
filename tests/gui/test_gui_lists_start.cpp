// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which lists the window works on (apps/dsd-gui/lists_start.h). One case for each argument.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtLogging>
#include <cerrno>
#include <cstring>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/private_dir.h>
#include <dsd-neo/runtime/config.h>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "../test_support/file_system_probe.h"
#include "../test_support/qt_library_start.h"
#include "../test_support/qt_test_paths.h"
#include "../test_support/test_env.h"
#include "backup_apply.h"
#include "json_store.h"
#include "library_notices.h"
#include "library_start_steps.h"
#include "lists_start.h"

/* What library_start.cpp asks for the system's own (tests/CMakeLists.txt). */
extern "C" {
int test_path_exists(const char* path);
int test_path_type(const char* path, dsd_path_type* out_type);
int test_path_is_own(const char* path);
}

using dsd_qt::backup::ApplyOutcome;
using dsd_qt::backup::ApplyResult;

namespace {

int g_failures = 0;
/* Whose the folders are: 1 this user's, 0 another one's, -1 nobody can tell. */
int g_own = 1;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

} // namespace

int
test_path_exists(const char* path) {
    return dsd_path_exists_nofollow(path);
}

int
test_path_type(const char* path, dsd_path_type* out_type) {
    return dsd_path_type_nofollow(path, out_type);
}

int
test_path_is_own(const char* path) {
    const int own = dsd_path_is_own(path);
    if (own >= 0 && g_own < 0) {
        errno = EIO;
        return -1;
    }
    return own == 1 ? g_own : own;
}

namespace {

QString
config(const char* name = "") {
    return QFileInfo(QString::fromUtf8(dsd_user_config_default_path())).path() + QLatin1Char('/') + QLatin1String(name);
}

void
write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    check("fixture", QDir().mkpath(QFileInfo(path).path()) && file.open(QIODevice::WriteOnly)
                         && file.write(bytes) == bytes.size());
}

/* The window's own lists: one system, and @p files imported files. */
void
own_lists(int files) {
    QJsonArray list;
    for (int i = 0; i < files; i++) {
        const QString path = dsd_qt::json_store_path(QStringLiteral("imports/groups%1.csv").arg(i));
        write(path, "DEC,Mode,Name,Tag\n1,A,x,y\n");
        list.append(QJsonObject{{"path", path}, {"name", QStringLiteral("groups%1.csv").arg(i)}, {"type", "group"}});
    }
    write(dsd_qt::json_store_path(QStringLiteral("imported_files.json")), QJsonDocument(list).toJson());
    write(dsd_qt::json_store_path(QStringLiteral("saved_systems.json")),
          QJsonDocument(QJsonArray{QJsonObject{{"name", "Here"}, {"uid", "0a0b0c0d-0000-4000-8000-000000000001"}}})
              .toJson());
}

bool
has_library() {
    return QFileInfo::exists(config("library"));
}

/* What was shown, and the user's answers. */
struct Shown {
    int still = 0;
    int asked = 0;
    dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON;
    bool upright = true; /* shown once before there is a library, and taken away when there is one */
    std::function<bool()> answer = [] { return false; };
    dsd_gui::ListsStartWindows windows;

    Shown() {
        windows.showStill = [this] {
            upright = upright && still == 0 && !has_library();
            still = 1;
        };
        windows.hideStill = [this] {
            upright = upright && still == 1 && has_library();
            still = 2;
        };
        windows.askAgain = [this](const dsd_library::Obstacle& obstacle) {
            asked++;
            why = obstacle.reason;
            return asked < 10 && answer();
        };
    }

    Shown(const Shown&) = delete;
    Shown& operator=(const Shown&) = delete;
};

int
case_made() {
    own_lists(50);
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    check("nothing is made before the folders are the process's", !QFileInfo::exists(config()));
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("the first library", lists.started().source == DSD_APP_LISTS_LIBRARY
                                   && lists.started().made == DSD_APP_LISTS_MADE && has_library());
    check("of the window's own", lists.brought().systems == 1 && lists.brought().files == 50);
    check("fifty files are no reason to say anything", shown.still == 0 && shown.asked == 0);
    return 0;
}

int
case_many_files() {
    own_lists(51);
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("made", lists.started().made == DSD_APP_LISTS_MADE && lists.brought().files == 51);
    check("the still window, until it is done", shown.still == 2 && shown.upright && shown.asked == 0);
    return 0;
}

/* A library that is there is no reason for the still window, whatever the window has besides. */
int
case_there() {
    check("folder", QDir().mkpath(config()));
    check("library", dsd_library::make_empty(config().chopped(1).toStdString()).reason == DSD_APP_LISTS_NO_REASON);
    own_lists(60);
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("the one that is there",
          lists.started().source == DSD_APP_LISTS_LIBRARY && lists.started().made == DSD_APP_LISTS_NOT_MADE);
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    return 0;
}

/* What applies a restore that waits, for a test that says what comes of it. */
struct Restore {
    ApplyOutcome outcome = ApplyOutcome::None;
    int times = 0;
    bool first = false;              /* there was no library yet */
    std::function<void()> meanwhile; /* what another program does then */

    std::function<ApplyResult()>
    apply() {
        return [this] {
            times++;
            first = !has_library();
            ApplyResult result;
            result.outcome = times == 1 ? outcome : ApplyOutcome::None;
            if (result.outcome == ApplyOutcome::Applied) {
                own_lists(3);
                write(dsd_qt::json_store_path(QStringLiteral("saved_systems.json")),
                      R"([{"name":"Restored"},{"name":"Restored too"}])");
            }
            if (meanwhile) {
                meanwhile();
            }
            return result;
        };
    }
};

/* A restore that the user confirmed goes into the lists before a library is made of them; one that has to wait keeps
   it from being made. */
int
restore_first(ApplyOutcome outcome, bool makes) {
    own_lists(60);
    Restore restore;
    restore.outcome = outcome;
    dsd_gui::ListsStart lists(true, restore.apply());
    lists.askOwner();
    Shown shown;
    check("nothing is applied before", restore.times == 0 && !lists.restored());
    check("goes on", lists.decide(false, shown.windows));
    check("applied once, and first", restore.times == 1 && restore.first);
    check("what came of it", lists.restored() && lists.restored()->outcome == outcome);
    check("the library, or its own lists",
          lists.started().source == (makes ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_OLD) && has_library() == makes);
    check("why", makes || lists.started().obstacle.reason == DSD_APP_LISTS_RESTORE_WAITS);
    check("made of what is there then", lists.brought().systems
                                            == (!makes                             ? 0U
                                                : outcome == ApplyOutcome::Applied ? 2U
                                                                                   : 1U));
    check("the still window is for a library that is made", shown.still == (makes ? 2 : 0) && shown.asked == 0);
    return 0;
}

int
case_restore_applied() {
    return restore_first(ApplyOutcome::Applied, true);
}

int
case_restore_failed() {
    return restore_first(ApplyOutcome::Failed, true);
}

int
case_restore_waits() {
    return restore_first(ApplyOutcome::Deferred, false);
}

int
case_restore_stuck() {
    return restore_first(ApplyOutcome::Stuck, false);
}

/* It fails, and its marker cannot be removed: the next start can apply it still. */
int
case_restore_stays_confirmed() {
    own_lists(3);
    const QString pending = dsd_qt::json_store_path(QStringLiteral("restore-pending"));
    write(pending + QStringLiteral("/manifest.json"), "{}");
    write(pending + QStringLiteral("/COMMITTED"), "0");
    const QFileDevice::Permissions was = QFile::permissions(pending);
    (void)QFile::setPermissions(pending, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    if (QFile::remove(pending + QStringLiteral("/manifest.json"))) { // on Windows, or by who may do everything
        (void)QFile::setPermissions(pending, was);
        return dsd_test_not_checked("a folder that keeps its files: this user can remove them");
    }
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("open again", QFile::setPermissions(pending, was));
    check("its own lists", lists.started().source == DSD_APP_LISTS_OLD
                               && lists.started().obstacle.reason == DSD_APP_LISTS_RESTORE_WAITS && !has_library());
    check("it waits", lists.restored() && lists.restored()->outcome == ApplyOutcome::Deferred);
    return 0;
}

/* Another library comes to have the data folder once it was applied: none is made without the lists that it is in. */
int
case_restore_and_another() {
    own_lists(3);
    Restore restore;
    restore.outcome = ApplyOutcome::Applied;
    restore.meanwhile = [] { write(dsd_qt::json_store_path(QStringLiteral("shared-with")), R"({"notBrought":true})"); };
    dsd_gui::ListsStart lists(true, restore.apply());
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("its own lists", lists.started().source == DSD_APP_LISTS_OLD && !has_library());
    check("why", lists.started().obstacle.reason == DSD_APP_LISTS_OTHERS_RUN);
    check("applied", restore.times == 1 && lists.restored() && lists.restored()->outcome == ApplyOutcome::Applied);
    return 0;
}

/* Another program has the lock between them, and the user tries again once it is free. By then nothing of the restore is
   left: what came of it stays when it was settled, and is forgotten when it only waited. */
int
restore_and_again(ApplyOutcome first, ApplyOutcome last) {
    own_lists(3);
    check("folder", QDir().mkpath(config()));
    dsd_file_lock* lock = nullptr;
    const QByteArray path = QFile::encodeName(config("library.takeover.lock"));
    check("locked", dsd_file_lock_take(path.constData(), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
    Restore restore;
    restore.outcome = first;
    dsd_gui::ListsStart lists(true, restore.apply());
    lists.askOwner();
    Shown shown;
    shown.answer = [&lock] {
        dsd_file_lock_release(lock);
        lock = nullptr;
        return true;
    };
    check("goes on", lists.decide(false, shown.windows));
    check("asked once", shown.asked == 1 && shown.why == DSD_APP_LISTS_OTHERS_RUN && restore.times == 2);
    check("made then", lists.started().source == DSD_APP_LISTS_LIBRARY && has_library());
    check("what came of it", lists.restored() && lists.restored()->outcome == last);
    return 0;
}

int
case_restore_applied_again() {
    return restore_and_again(ApplyOutcome::Applied, ApplyOutcome::Applied);
}

int
case_restore_waits_again() {
    return restore_and_again(ApplyOutcome::Deferred, ApplyOutcome::None);
}

/* Nobody can tell whether one was confirmed: these may not be the lists that the user wants, and nothing of it goes. */
int
case_restore_marker() {
    own_lists(3);
    const QString pending = dsd_qt::json_store_path(QStringLiteral("restore-pending"));
    write(pending + QStringLiteral("/manifest.json"), "{}");
    write(pending + QStringLiteral("/COMMITTED"), "0");
    const QFileDevice::Permissions was = QFile::permissions(pending);
    (void)QFile::setPermissions(pending,
                                QFileDevice::Permissions()); // no use on Windows, nor for who may do everything
    if (QFileInfo::exists(pending + QStringLiteral("/COMMITTED"))) {
        (void)QFile::setPermissions(pending, was);
        return dsd_test_not_checked("a folder that cannot be looked into: this user can look into each");
    }
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("its own lists", lists.started().source == DSD_APP_LISTS_OLD
                               && lists.started().obstacle.reason == DSD_APP_LISTS_RESTORE_WAITS && !has_library());
    check("it waits", lists.restored() && lists.restored()->outcome == ApplyOutcome::Deferred);
    check("open again", QFile::setPermissions(pending, was));
    check("all of it is there", QFileInfo::exists(pending + QStringLiteral("/COMMITTED")));
    return 0;
}

/* It has no part in lists that stay where they are: this data folder is another library's, and one is made without
   them. Nobody knows what they would be where that cannot be told. */
int
restore_beside_a_note(const char* note, bool makes) {
    own_lists(60);
    write(dsd_qt::json_store_path(QStringLiteral("shared-with")), note);
    check("folder", QDir().mkpath(config()));
    Restore restore;
    restore.outcome = ApplyOutcome::Applied;
    dsd_gui::ListsStart lists(true, restore.apply());
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("made without them, or not at all",
          has_library() == makes && lists.started().source == (makes ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_OLD));
    check("none of them came along", lists.brought().systems == 0);
    check("the restore is left for later", restore.times == 0 && !lists.restored());
    const bool waits = QFileInfo::exists(dsd_qt::json_store_path(QStringLiteral("restore-pending/COMMITTED")));
    const dsd_library::Obstacle& why = lists.started().obstacle;
    check("which is why, or the note when there is none",
          makes
              || (waits ? why.reason == DSD_APP_LISTS_RESTORE_WAITS
                        : why.reason == DSD_APP_LISTS_UNREADABLE
                              && QString::fromStdString(why.name).endsWith("/shared-with")));
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    return 0;
}

int
case_restore_not_brought() {
    return restore_beside_a_note(R"({"notBrought":true})", true);
}

int
case_restore_untold() {
    write(dsd_qt::json_store_path(QStringLiteral("restore-pending/COMMITTED")), "0");
    return restore_beside_a_note("[", false);
}

int
case_note_untold() {
    return restore_beside_a_note("[", false);
}

/* Told to make no first one, it makes none, and nobody else makes one while it works on its own lists. */
int
case_makes_none() {
    own_lists(60);
    dsd_gui::ListsStart lists(false);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("its own lists", lists.started().source == DSD_APP_LISTS_OLD && !has_library());
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    dsd_file_lock* lock = nullptr;
    const QByteArray path = QFile::encodeName(config("library.takeover.lock"));
    check("nobody else can make one", dsd_file_lock_take(path.constData(), 0, 0U, &lock) == DSD_FILE_LOCK_BUSY);
    dsd_file_lock_release(lock);
    return 0;
}

/* One that was removed is begun anew all the same: whoever was on a library does not get the old lists again. */
int
case_makes_none_removed() {
    own_lists(3);
    write(config("library.made"), "");
    dsd_gui::ListsStart lists(false);
    lists.askOwner();
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("begun anew", lists.started().source == DSD_APP_LISTS_LIBRARY && lists.started().made == DSD_APP_LISTS_EMPTIED
                            && has_library());
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    return 0;
}

/* On its own lists the window says why, at each start as long as it is so, and Settings has it also once it was
   dismissed. What nobody can do anything about is in Settings alone, and without a reason nothing is said. */
int
case_says_why() {
    own_lists(3);
    Restore restore;
    restore.outcome = ApplyOutcome::Deferred;
    const QString why = QStringLiteral("A restore was still waiting when this window opened. Close DSD-neo and open it "
                                       "again to share your lists with the terminal program. Until then each program "
                                       "keeps its own lists.");
    Shown shown;
    check("nothing before the library was asked for", dsd_qt::LibraryNotices(false).whyOwn().isEmpty());
    for (int start = 0; start < 2; start++) {
        restore.times = 0;
        dsd_gui::ListsStart lists(true, restore.apply());
        lists.askOwner();
        check("goes on", lists.decide(false, shown.windows));
        dsd_qt::LibraryNotices notices(false);
        check("the card says it", !notices.shared() && notices.notices() == QStringList{why});
        check("and leads nowhere", !notices.leadsToLeftOut() && notices.question().isEmpty());
        notices.seen();
        check("it stays", notices.notices().size() == 1);
        notices.dismiss();
        check("until it is dismissed", notices.notices().isEmpty());
        check("Settings keeps it", notices.whyOwn() == why);
        dsd_library::start_forget_for_test();
    }
    g_own = 0;
    dsd_gui::ListsStart others(true);
    others.askOwner();
    g_own = 1;
    check("goes on", others.decide(false, shown.windows));
    const dsd_qt::LibraryNotices of_others(false);
    check("for who looks for it", of_others.notices().isEmpty() && of_others.whyOwn().contains("another user"));
    dsd_library::start_forget_for_test();
    dsd_gui::ListsStart none(false);
    none.askOwner();
    check("goes on", none.decide(false, shown.windows));
    const dsd_qt::LibraryNotices of_none(false);
    check("there is no reason", of_none.notices().isEmpty() && of_none.whyOwn().isEmpty());
    return 0;
}

/* Another user's folders, as with sudo: its own lists beside a library too, and for the whole run, whoever made a folder
   meanwhile. */
int
case_other_user() {
    check("folder", QDir().mkpath(config()));
    check("library", dsd_library::make_empty(config().chopped(1).toStdString()).reason == DSD_APP_LISTS_NO_REASON);
    g_own = 0;
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    g_own = 1;
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("its own lists",
          lists.started().source == DSD_APP_LISTS_OLD && lists.started().obstacle.reason == DSD_APP_LISTS_OTHER_OWNER);
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    return 0;
}

/* Nobody can tell whose the folders are. Without a library its own lists do; none is made, also when it can be told
   later. */
int
case_untold_alone() {
    own_lists(60);
    g_own = -1;
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    g_own = 1;
    Shown shown;
    check("goes on", lists.decide(false, shown.windows));
    check("its own lists", lists.started().source == DSD_APP_LISTS_OLD && !has_library());
    check("nothing is shown", shown.still == 0 && shown.asked == 0);
    return 0;
}

/* Nothing is written while only the owner is asked. Beside a library they would be the wrong ones: there are none, until the user gives up or it can be told. */
int
untold_beside_a_library(bool clears) {
    check("folder", QDir().mkpath(config()));
    check("library", dsd_library::make_empty(config().chopped(1).toStdString()).reason == DSD_APP_LISTS_NO_REASON);
    const auto there = [] { return QDir(config()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot); };
    const QStringList before = there();
    g_own = -1;
    dsd_gui::ListsStart lists(true);
    lists.askOwner();
    check("only looked", there() == before);
    Shown shown;
    shown.answer = [&shown, clears] {
        if (shown.asked == 2) {
            g_own = 1;
            return clears;
        }
        return true;
    };
    check("goes on only with lists", lists.decide(false, shown.windows) == clears);
    check("asked each time, with the reason", shown.asked == 2 && shown.why == DSD_APP_LISTS_UNREADABLE);
    check("the library, or none", lists.started().source == (clears ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_NONE));
    return 0;
}

int
case_untold_clears() {
    return untold_beside_a_library(true);
}

int
case_untold_given_up() {
    return untold_beside_a_library(false);
}

struct Case {
    const char* name;
    int (*run)();
};

constexpr Case kCases[] = {
    {"made", case_made},
    {"many_files", case_many_files},
    {"there", case_there},
    {"restore_applied", case_restore_applied},
    {"restore_failed", case_restore_failed},
    {"restore_waits", case_restore_waits},
    {"restore_stuck", case_restore_stuck},
    {"restore_stays_confirmed", case_restore_stays_confirmed},
    {"restore_and_another", case_restore_and_another},
    {"restore_applied_again", case_restore_applied_again},
    {"restore_waits_again", case_restore_waits_again},
    {"restore_marker", case_restore_marker},
    {"restore_not_brought", case_restore_not_brought},
    {"restore_untold", case_restore_untold},
    {"note_untold", case_note_untold},
    {"makes_none", case_makes_none},
    {"makes_none_removed", case_makes_none_removed},
    {"says_why", case_says_why},
    {"other_user", case_other_user},
    {"untold_alone", case_untold_alone},
    {"untold_clears", case_untold_clears},
    {"untold_given_up", case_untold_given_up},
};

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));
    QCoreApplication::setApplicationName(QStringLiteral("DSD-neo"));
    const QTemporaryDir home;
#ifdef Q_OS_MACOS
    const QByteArray user = qgetenv("HOME");
#endif
    if (!home.isValid() || dsd_test_isolate_env(QFile::encodeName(home.path()).constData()) != 0) {
        return 1;
    }
#ifdef Q_OS_MACOS
    // Qt's test mode moves the folders that are in this one, and the system tells them without it.
    qputenv("HOME", user);
#endif
    dsd_test_qt_isolate_paths();
    // Beside the data folder, not around it.
    if (dsd_test_setenv("XDG_CONFIG_HOME", QFile::encodeName(home.filePath("config")).constData(), 1) != 0) {
        return 1;
    }
    for (const Case& one : kCases) {
        if (argc == 2 && std::strcmp(argv[1], one.name) == 0) {
            const int rc = one.run();
            // Windows removes no file that is open: the slot in the library, and the lock of a run on old lists.
            dsd_test_leave_library(QFileInfo(config("library")).path());
            dsd_library::start_forget_for_test();
            return g_failures == 0 ? rc : 1;
        }
    }
    qWarning("FAIL: no such case");
    return 1;
}
