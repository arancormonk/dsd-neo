// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the window says once about the lists that the programs share, going on without what was lost of them, and whether
   there is something to start, which passes over the welcome pages. In a library that the window made of two systems of
   the terminal and its own lists. */

#include <QByteArray>
#include <QByteArrayView>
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
#include <QList>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtGlobal>
#include <cstdio>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <qtenvironmentvariables.h>
#include <string>
#include <utility>
#include <vector>

#include "app_prefs.h"
#include "json_store.h"
#include "library_made.h"
#include "library_notices.h"
#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "welcome.h"

using dsd_qt::LibraryNotices;
using dsd_qt::SharedLists;

namespace {

int g_failures = 0;

const char kOther[] = "Your lists have changed meanwhile. Nothing was changed here. Look again, then repeat it.";
const char kFolder[] = "Your lists are settled. Press it again for the recordings' folder.";

void
expect(const char* label, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

bool
write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).path()) && file.open(QIODevice::WriteOnly)
           && file.write(bytes) == bytes.size();
}

/* @p bytes in a store of the library, as another program leaves them, and the window has read it. */
void
put(const char* store, const QByteArray& bytes) {
    expect("a store is written", write(dsd_test_library_store(QString::fromLatin1(store)), bytes));
    SharedLists::instance()->readAgain();
}

QByteArray
settings_of_making() {
    dsd_library::Made made;
    made.by = dsd_library::Program::Window;
    made.of_terminal = 2;
    made.of_window = 1;
    made.left.imports = {{"Metro", dsd_library::StaysFile::ReceiverNumber}};
    dsd_library::Fields fields;
    dsd_library::note_made(made, &fields);
    QByteArray out;
    for (const auto& field : fields) {
        out += (out.isEmpty() ? "{\"" : ",\"") + dsd_qt::to_qstring(field.first).toUtf8()
               + "\":" + QByteArray(field.second.data(), static_cast<qsizetype>(field.second.size()));
    }
    return out + '}';
}

void
check_something_to_start(const QString& config) {
    expect("an empty library has nothing", !dsd_qt::has_something_to_start());
    expect("a config is written", write(config, "[input]\nsource = \"pulse\"\n"));
    expect("an entry of the config is something", dsd_qt::has_something_to_start());
    expect("it is removed", QFile::remove(config));
    put("saved_systems.json", "[{\"uid\":\"0a0b0c0d-0000-4000-8000-000000000001\",\"name\":\"Here\"}]");
    expect("a draft is something", dsd_qt::has_something_to_start() && !dsd_qt::has_scan_lists_alone());
    put("saved_systems.json", "[]");
    put("scan_lists.json", "[{\"uid\":\"0a0b0c0d-0000-4000-8000-000000000002\",\"name\":\"Two\"}]");
    expect("a scan list is something", dsd_qt::has_something_to_start());
    expect("they are all there is", dsd_qt::has_scan_lists_alone());
    put("scan_lists.json", "[7]");
    expect("nobody can tell what was in a damaged one", dsd_qt::has_something_to_start());
    put("scan_lists.json", "[]");
    dsd_qt::AppPrefs prefs;
    QSignalSpy told(&prefs, &dsd_qt::AppPrefs::onboardingDoneChanged);
    expect("the welcome pages come first", !prefs.welcomeDone());
    prefs.passWelcome();
    expect("Listen opens on the systems", prefs.listenSection() == "systems");
    prefs.openListenOn("scanLists");
    expect("or on the scan lists, unless one was chosen",
           prefs.listenSection() == "scanLists" && dsd_qt::AppPrefs().listenSection() == "systems");
    prefs.setListenSection("systems");
    expect("which counts", prefs.listenSection() == "systems");
    expect("passed over in this run alone", prefs.welcomeDone() && !prefs.onboardingDone() && told.size() == 1);
}

/* Another program has the lists as the window starts: nothing is known of them yet. */
void
check_unread() {
    dsd_file_lock* theirs = nullptr;
    const QByteArray lock = QFile::encodeName(QString::fromUtf8(dsd_managed_config_dir()) + "/library.lock");
    expect("the lock is taken", dsd_file_lock_take(lock.constData(), 0, 0U, &theirs) == DSD_FILE_LOCK_OK);
    LibraryNotices notices(true);
    expect("it is on the library all the same", notices.shared());
    expect("nothing is said", notices.notices().isEmpty() && notices.leftOut().isEmpty() && notices.paused().isEmpty());
    expect("nor asked", notices.question().isEmpty() && !notices.goOn(notices.asked()));
    expect("there may be something to start", dsd_qt::has_something_to_start());
    dsd_file_lock_release(theirs);
    put("settings.json", settings_of_making());
    expect("then it is known", notices.notices().size() == 4);
}

void
check_notices() {
    LibraryNotices notices(true);
    const QStringList all{
        "2 saved systems came from the terminal.", "Both programs use the same lists and settings now.",
        "1 import could not become a saved system: config.ini names the receiver by its number.",
        "Saved systems use the settings shown here now. Check recording and upload before listening."};
    expect("it is on the library", notices.shared() && QDir(notices.folder()).exists() && notices.whyOwn().isEmpty());
    expect("what there is to say", notices.notices() == all);
    expect("one leads to what was left out", notices.leadsToLeftOut());
    expect("what was left out", notices.leftOut() == QStringList{"Metro: config.ini names the receiver by its number"});
    expect("nothing was lost", notices.question().isEmpty() && notices.paused().isEmpty());
    notices.seen();
    SharedLists::instance()->readAgain();
    expect("what was seen stays", notices.notices() == all);
    LibraryNotices next(true);
    expect("and does not come again", next.notices().isEmpty() && !next.leadsToLeftOut());
    expect("what was left out is still told", next.leftOut() == notices.leftOut());
    notices.dismiss();
    expect("until it is put away", notices.notices().isEmpty());
    SharedLists::instance()->readAgain();
    expect("for good", notices.notices().isEmpty());
}

/* What stands on the card stays only as long as it is so. */
void
check_what_is_not_so_any_more() {
    LibraryNotices notices(false);
    put("scan_lists.json", "[7]");
    put("decryption_profiles.json", "[7]");
    notices.seen();
    const QStringList both{"Some of your lists were lost or repaired. Look at what was left out."};
    SharedLists::instance()->readAgain();
    expect("two losses are on the card", notices.notices() == both);
    put("decryption_profiles.json", "[]");
    expect("one is no more",
           notices.notices() == QStringList{"Some of your scan lists could not be read. The file is kept."});
    put("scan_lists.json", "[]");
    expect("nor the other", notices.notices().isEmpty() && notices.lost().isEmpty());
}

/* The library goes, and comes back: of one that is not there nothing is so, and nothing is asked. */
void
check_gone() {
    LibraryNotices notices(true);
    put("scan_lists.json", "[8]");
    const int asked = notices.asked();
    const QString folder = QFileInfo(dsd_test_library_store(QStringLiteral("scan_lists.json"))).path();
    expect("there is a card, and a question", !notices.notices().isEmpty() && !notices.question().isEmpty());
    expect("it goes", QDir().rename(folder, folder + QStringLiteral(".away")));
    expect("there is nothing to go on from",
           !notices.goOn(asked) && notices.refusal() == "The lists that the programs share are not there.");
    expect("the card is gone", notices.notices().isEmpty() && !notices.leadsToLeftOut());
    expect("and the question", notices.question().isEmpty() && notices.lost().isEmpty() && notices.leftOut().isEmpty()
                                   && notices.paused().isEmpty() && notices.asked() != asked);
    expect("it comes back", QDir().rename(folder + QStringLiteral(".away"), folder));
    SharedLists::instance()->readAgain();
    expect("so do they", notices.question().size() == 1 && notices.lost().size() == 1 && notices.refusal().isEmpty());
    expect("with another number", notices.asked() != asked);
    put("scan_lists.json", "[]");
}

void
check_going_on() {
    LibraryNotices notices(true);
    put("scan_lists.json", "[8]"); // another loss than before
    expect("a loss is told",
           notices.notices() == QStringList{"Some of your scan lists could not be read. The file is kept."});
    expect("with what it is",
           notices.leftOut().size() == 1 && notices.lost() == QStringList{"Scan lists: could not be read"});
    expect("nothing is cleaned up", notices.paused() == "Nothing is cleaned up until you have seen what was lost.");
    expect("going on is asked", notices.question().size() == 1);
    // Something else is lost while the user reads.
    expect("another loss",
           write(dsd_test_library_store(QStringLiteral("decryption_profiles.json")), QByteArrayLiteral("[7]")));
    const int first = notices.asked();
    expect("what was not shown is not agreed to", !notices.goOn(first) && notices.refusal() == kOther);
    expect("it is shown now", notices.lost().size() == 2 && notices.asked() != first);
    // And something else again, which the window has read by itself by the time of the press.
    const int second = notices.asked();
    const QStringList rows = notices.lost();
    notices.forgetRefusal();
    SharedLists::instance()->readAgain();
    expect("the same is the same question", notices.asked() == second && notices.refusal().isEmpty());
    put("scan_lists.json", "[9]");
    expect("it says that it is another one",
           notices.lost() == rows && notices.asked() != second && notices.refusal() == kOther);
    expect("which nobody agreed to", !notices.goOn(second) && notices.lost() == rows && notices.refusal() == kOther);
    expect("it goes on", notices.goOn(notices.asked()) && notices.refusal().isEmpty());
    expect("nothing is lost any more", notices.leftOut().size() == 1 && notices.lost().isEmpty()
                                           && notices.question().isEmpty() && notices.paused().isEmpty());
    expect("nor said to be", notices.notices().isEmpty());
}

/* Profiles alone: nothing waits for them, and they can be gone on without all the same. */
void
check_profiles_alone() {
    LibraryNotices notices(false);
    put("decryption_profiles.json", "[7]");
    expect("profiles are lost", notices.lost() == QStringList{"Decryption profiles: could not be read"});
    expect("nothing is paused for them", notices.paused().isEmpty() && notices.question().size() == 1);
    expect("it goes on without them", notices.goOn(notices.asked()) && notices.lost().isEmpty());
}

/* The folder of the recordings is used with other lists, and with more of them by the time the user agrees. */
void
check_other_lists(const QString& shared) {
    const QString note = dsd_qt::json_store_path(QStringLiteral("shared-with"));
    const auto with = [&note, &shared](const QStringList& others) {
        const QJsonObject all{{"folders", QJsonArray::fromStringList(QStringList{shared} + others)}};
        return write(note, QJsonDocument(all).toJson(QJsonDocument::Compact));
    };
    put("settings.json", settings_of_making()); // nothing was told yet
    LibraryNotices notices(false);
    const QString together = QStringLiteral("Both programs use the same lists and settings now.");
    expect("the lists are of both programs", notices.notices().contains(together));
    notices.seen();
    expect("another library comes", with({"/b"}));
    SharedLists::instance()->readAgain();
    expect("that they are alone is no more said", !notices.notices().contains(together));
    expect("it names the other one",
           notices.otherFolders().size() == 1 && notices.question().join(' ').contains("those in /b."));
    expect("a third one comes", with({"/b", "/c"}));
    expect("who was not shown is not put out", !notices.goOn(notices.asked()) && notices.refusal() == kFolder);
    expect("both are named now", notices.question().join(' ').contains("/b, /c"));
    SharedLists::instance()->readAgain();
    expect("and stay so", notices.question().join(' ').contains("/b, /c"));
    expect("its words as well", notices.refusal() == kFolder);
    expect("the folder is taken",
           notices.goOn(notices.asked()) && notices.question().isEmpty() && notices.otherFolders().isEmpty());

    // Both at once: the losses are settled by the first press, and what is asked then is the folder alone.
    expect("a fourth one comes", with({"/d"}));
    put("scan_lists.json", "[10]");
    expect("and a fifth one", with({"/d", "/e"}));
    const int both = notices.asked();
    expect("the lists are settled", !notices.goOn(both) && notices.lost().isEmpty() && notices.refusal() == kFolder);
    expect("the folder is another question", notices.asked() != both && !notices.goOn(both));
    expect("it is taken too", notices.goOn(notices.asked()) && notices.question().isEmpty());
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("library-notices-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString home = QFileInfo(folder.path()).canonicalFilePath();
    const QString shared = home + QStringLiteral("/config");
    const QString config = home + QStringLiteral("/other.ini");
    qputenv("DSD_NEO_CONFIG", QFile::encodeName(config));
    expect("set up", folder.isValid() && QDir().mkpath(shared) && QDir().mkpath(dsd_qt::json_store_root()));
    const int ended = dsd_test_library_or_end(home, shared);
    if (ended >= 0) {
        return ended;
    }
    check_unread();
    check_something_to_start(config);
    check_notices();
    check_what_is_not_so_any_more();
    check_gone();
    check_going_on();
    check_profiles_alone();
    check_other_lists(QDir::toNativeSeparators(shared));
    dsd_test_leave_library(shared);
    return g_failures == 0 ? 0 : 1;
}
