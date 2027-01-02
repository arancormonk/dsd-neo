// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A start of the window from the library that the programs share: the records are looked at before anything is made for it
 * and again right before the host gets it. One that is refused leaves nothing behind, and a session that runs goes on. */

#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app_prefs.h"
#include "decoder_host.h"
#include "json_store.h"
#include "library_files.h"
#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_start.h"

using dsd_library::Library;
using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::SharedLists;
using dsd_qt::to_text;

namespace {

int g_failures = 0;

void
expect(const QString& what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", qPrintable(what));
        g_failures++;
    }
}

constexpr QLatin1String kSystem("0a0b0c0d-0000-4000-8000-000000000001");
constexpr QLatin1String kList("0a0b0c0d-0000-4000-8000-00000000000a");
constexpr QLatin1String kSecond("0a0b0c0d-0000-4000-8000-00000000000b");

/* What the other program does with the library. */
void
other_saves(Store store, const QString& uid, const QJsonObject& fields) {
    Library other;
    dsd_library::Row draft;
    expect("its fields", other.load() == Status::Ok && dsd_qt::shared_fields(store, fields, &draft.fields));
    const dsd_library::Row* const row = other.find(store, to_text(uid));
    if (row != nullptr) {
        expect("it saves", other.save(store, dsd_library::Row(*row), draft.fields).status == Status::Ok);
        return;
    }
    draft.mark = other.mark();
    draft.uid = to_text(uid);
    expect("it adds", other.add(store, draft).status == Status::Ok);
}

void
other_removes(Store store, const QString& uid) {
    Library other;
    expect("it reads", other.load() == Status::Ok);
    const dsd_library::Row* const row = other.find(store, to_text(uid));
    expect("it removes",
           row != nullptr && other.remove(store, dsd_library::Row(*row), {to_text(kList)}).status == Status::Ok);
}

/* A session of this program uses a shared file, or a start may. */
bool
somebody_uses() {
    dsd_file_lock* lock = nullptr;
    expect("the lock", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
    const bool used = dsd_managed_anybody_uses() != 0;
    dsd_file_lock_release(lock);
    return used;
}

class Host : public dsd_qt::DecoderHost {
  public:
    SessionState state = Idle;
    bool accepts = true;
    bool looks = true; /* whether a start finds out the next: not while the lock is taken here */
    bool used = false; /* the shared files, as the last start came */
    int starts = 0;
    std::function<bool()> takes;      /* in place of takesStart(), which can do what it likes to this */
    std::function<void()> as_it_ends; /* what hears of a start that came to nothing */

    bool
    takesStart() override {
        return takes ? std::function<bool()>(takes)() : DecoderHost::takesStart();
    }

    bool
    isRunning() const override {
        return state == Running;
    }

    SessionState
    sessionState() const override {
        return state;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& /*argv*/) override {
        ++starts;
        used = looks && somebody_uses();
        if (!accepts || state != Idle) {
            if (as_it_ends) {
                std::exchange(as_it_ends, nullptr)();
            }
            return false;
        }
        state = Starting;
        return true;
    }

    void
    stop() override {}
};

class Recordings : public dsd_qt::RecordingSessions {
  public:
    bool active = false;
    int begun = 0;
    QStringList held;

    QString
    beginSession(const QString& /*kind*/, const QString& /*uid*/, const QString& /*name*/) override {
        active = true;
        ++begun;
        return dsd_qt::json_store_path(QStringLiteral("recordings/one"));
    }

    void
    holdInput(const QString& path) override {
        held.append(path);
    }

    void
    endSession() override {
        active = false;
    }
};

QJsonObject
entry(int number, const QJsonObject& more) {
    QJsonObject out{{"uid", QStringLiteral("0a0b0c0d-0000-4000-8000-0000000000f%1").arg(number)},
                    {"name", QStringLiteral("Entry %1").arg(number)},
                    {"enabled", true}};
    for (auto it = more.constBegin(); it != more.constEnd(); ++it) {
        out.insert(it.key(), it.value());
    }
    return out;
}

/* One way to start: a system, a scan list with that system in it, or two lists. */
struct Way {
    const char* name;
    int lists;
};

constexpr Way kWays[] = {{"system", 0}, {"list", 1}, {"two lists", 2}};

/* The library with one system and two lists, and the window on it. */
struct Window {
    dsd_qt::AppPrefs prefs;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::SessionArgsBuilder builder;
    dsd_qt::ScanListStarter starter;
    Host host;
    Recordings recordings;

    Window() : builder(&prefs), starter(&prefs, &systems) {
        builder.setSavedSystems(&systems);
        builder.setRecordingSessions(&recordings);
        starter.setRecordingSessions(&recordings);
    }

    QVariantMap
    start(const Way& way) {
        return start(way, &host);
    }

    QVariantMap
    start(const Way& way, Host* on) {
        return start(way, on, chosen(way));
    }

    /* What a start of @p way is made from, as it is shown now. */
    QVariantList
    chosen(const Way& way) const {
        if (way.lists == 0) {
            return {systems.getByUid(kSystem)};
        }
        QVariantList out{lists.getByUid(kList)};
        if (way.lists == 2) {
            out.append(lists.getByUid(kSecond));
        }
        return out;
    }

    QVariantMap
    start(const Way& way, Host* on, const QVariantList& from) {
        return way.lists == 0 ? builder.start(from.first().toMap(), on, QStringLiteral("saved"))
                              : starter.startLists(from, on);
    }
};

void
fill_library() {
    other_saves(Store::Systems, kSystem,
                {{"name", "County"},
                 {"sourceType", "usb"},
                 {"freqMhz", "460.5"},
                 {"decodeFlag", "-fs"},
                 {"dmrChannels", QJsonArray{QJsonObject{{"lpcn", 31}, {"hz", 451150000}}}}});
    other_saves(Store::ScanLists, kList,
                {{"name", "Evening"},
                 {"sourceType", "usb"},
                 {"entries", QJsonArray{entry(1, {{"kind", "freq"}, {"protocol", "dmr"}, {"freqMhz", "461.5"}}),
                                        entry(2, {{"kind", "system"}, {"systemUid", kSystem}})}}});
    other_saves(Store::ScanLists, kSecond,
                {{"name", "Night"},
                 {"sourceType", "usb"},
                 {"entries", QJsonArray{entry(3, {{"kind", "freq"}, {"protocol", "dmr"}, {"freqMhz", "462.5"}})}}});
    SharedLists::instance()->readAgain();
}

void
empty_library() {
    Library other;
    expect("it reads", other.load() == Status::Ok);
    for (const Store store : {Store::ScanLists, Store::Systems}) {
        while (!other.rows(store).empty()) {
            const dsd_library::Row row = other.rows(store).front();
            expect("gone", other.remove(store, row, {to_text(kList)}).status == Status::Ok);
        }
    }
    SharedLists::instance()->readAgain();
}

/* What starts generate. */
QStringList
made_files() {
    QStringList out;
    for (const char* const folder : {"dmr_channels", "scan_lists"}) {
        QDirIterator it(dsd_qt::json_store_path(QLatin1String(folder)), QDir::Files | QDir::Hidden,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            out.append(it.next());
        }
    }
    return out;
}

void
forget_files() {
    for (const char* const folder : {"dmr_channels", "scan_lists"}) {
        QDir(dsd_qt::json_store_path(QLatin1String(folder))).removeRecursively();
    }
}

/* Nothing is left of a start that was refused: no file made, none in use, no recording folder, and nobody asked. */
void
expect_nothing_left(const QString& what, const Window& window, const QVariantMap& result) {
    const QString error = result.value(result.contains("errorText") ? "errorText" : "error").toString();
    expect(what + ": refused", !result.value("ok").toBool() && !result.value("started").toBool() && !error.isEmpty());
    expect(what + ": the host was not asked", window.host.starts == 0);
    expect(what + ": nothing was made", made_files().isEmpty());
    expect(what + ": nothing is used", !somebody_uses() && !window.recordings.active);
}

void
test_goes() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        fill_library();
        Window window;
        const QVariantMap result = window.start(way);
        expect(what + ": started", result.value("ok").toBool() && result.value("started").toBool());
        expect(what + ": with its files in use, which its end gives back", window.host.used && somebody_uses());
        dsd_managed_session_end();
        expect(what + ": something was made for it", !made_files().isEmpty() && !somebody_uses());

        // The host can say no all the same, as while the app closes.
        window.host.state = dsd_qt::DecoderHost::Idle;
        window.host.accepts = false;
        expect(what + ": not taken", !window.start(way).value("started").toBool() && window.host.used);
        expect(what + ": then nothing is used", !somebody_uses() && !window.recordings.active);
        forget_files();
        empty_library();
    }
}

/* The other program was there first, and the window shows what was. */
void
test_refused_at_once() {
    struct Case {
        const char* what;
        std::function<void()> other;
        std::function<void()> after;
        int lists = 0; /* only for a start with so many */
    };

    const Case cases[] = {
        {"changed", [] { other_saves(Store::Systems, kSystem, {{"freqMhz", "463.5"}}); }, [] {}},
        {"removed", [] { other_removes(Store::Systems, kSystem); }, [] {}},
        {"list changed", [] { other_saves(Store::ScanLists, kList, {{"defaultDwellMs", 900}}); }, [] {}, 1},
        {"second list changed", [] { other_saves(Store::ScanLists, kSecond, {{"defaultDwellMs", 900}}); }, [] {}, 2},
        {"cannot be read",
         [] {
             dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* /*path*/) {
                 errno = EIO;
                 return step == dsd_library::FileStep::Read ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
             });
         },
         [] { dsd_library::step_hook_for_test(nullptr); }},
    };
    for (const Way& way : kWays) {
        for (const Case& one : cases) {
            if (way.lists < one.lists) {
                continue;
            }
            const QString what = QLatin1String(way.name) + QLatin1Char(' ') + QLatin1String(one.what);
            fill_library();
            Window window;
            one.other();
            const QVariantMap result = window.start(way);
            expect(what + ": what is shown goes only when it is known to",
                   window.systems.count() == (QLatin1String(one.what) == QLatin1String("removed") ? 0 : 1)
                       && window.lists.count() == 2);
            one.after();
            expect_nothing_left(what, window, result);
            expect(what + ": not even begun", window.recordings.begun == 0);
            SharedLists::instance()->readAgain();
            forget_files();
            empty_library();
        }
    }
}

/* A start of what was shown before, as a wait for the receiver keeps it: what is shown by now is no excuse. */
void
test_refused_of_what_was() {
    for (const Way& way : kWays) {
        fill_library();
        Window window;
        const QVariantList from = window.chosen(way);
        const Store store = way.lists == 0 ? Store::Systems : Store::ScanLists;
        other_saves(store, way.lists == 0 ? kSystem : kList, {{"name", "Theirs"}});
        SharedLists::instance()->readAgain();
        expect_nothing_left(QLatin1String(way.name) + QStringLiteral(" of before"), window,
                            window.start(way, &window.host, from));
        QVariantList unknown = window.chosen(way);
        QVariantMap first = unknown.first().toMap();
        first.remove("opened");
        unknown.first() = first;
        expect_nothing_left(QLatin1String(way.name) + QStringLiteral(" of nobody knows what"), window,
                            window.start(way, &window.host, unknown));
        forget_files();
        empty_library();
    }
}

/* Changed while the start was made. The lists are read again, and the next one is made from what is there now. */
void
test_refused_at_the_end() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        fill_library();
        Window window;
        dsd_qt::shared_start_before_last_look_for_test([&] {
            expect(what + ": something was made by then", !made_files().isEmpty() || way.lists == 1);
            other_saves(Store::Systems, kSystem, {{"name", "Theirs"}});
        });
        const QVariantMap result = window.start(way);
        dsd_qt::shared_start_before_last_look_for_test(nullptr);
        expect_nothing_left(what + " at the end", window, result);
        expect(what + ": no recording folder was made for it", window.recordings.begun == 0);
        expect(what + ": what is there now is shown", window.systems.getByUid(kSystem).value("name") == "Theirs");
        expect(what + ": once more", window.start(way).value("started").toBool());
        dsd_managed_session_end();
        forget_files();
        empty_library();
    }
}

/* Another program has the lock: neither can the files be protected nor the records be read. */
void
test_busy() {
    for (const Way& way : kWays) {
        fill_library();
        Window window;
        dsd_file_lock* lock = nullptr;
        expect("the other has it", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
        const QVariantMap result = window.start(way);
        dsd_file_lock_release(lock);
        expect_nothing_left(QLatin1String(way.name) + QStringLiteral(" busy"), window, result);
        expect("it can start then", window.start(way).value("started").toBool());
        dsd_managed_session_end();
        forget_files();
        empty_library();
    }
}

/* A session that has not ended keeps its files, whatever becomes of a start that comes meanwhile. */
void
test_the_session_goes_on() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        fill_library();
        Window window;
        expect(what + ": the first", window.start(way).value("started").toBool());
        for (const auto state : {dsd_qt::DecoderHost::Running, dsd_qt::DecoderHost::Stopping}) {
            window.host.state = state;
            const QVariantMap result = window.start(way);
            expect(what + ": busy, as ever", result.value("ok").toBool() && !result.value("started").toBool());
            expect(what + ": the host is not asked", window.host.starts == 1);
            expect(what + ": the session has its files and its folder", somebody_uses() && window.recordings.active);
        }
        other_saves(Store::Systems, kSystem, {{"name", "Theirs"}});
        expect(what + ": nor is it about the records then",
               window.start(way).value("ok").toBool() && somebody_uses() && window.recordings.active);
        // It is over, and the next one is refused: it stays over.
        dsd_managed_session_end();
        window.recordings.active = false;
        window.host.state = dsd_qt::DecoderHost::Idle;
        window.host.starts = 0;
        forget_files();
        expect_nothing_left(what + " after another", window, window.start(way));
        expect(what + ": over as before", window.host.state == dsd_qt::DecoderHost::Idle);
        empty_library();
    }
}

/* A host that takes no start has the last word: it can be gone with what it told of, or be free a moment later, when the
 * start is not protected. */
void
test_the_host_takes_none() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        fill_library();
        Window window;
        window.host.takes = [&window] {
            window.host.takes = nullptr;
            return false;
        };
        const QVariantMap result = window.start(way);
        expect(what + ": busy", result.value("ok").toBool() && !result.value("started").toBool());
        expect(what + ": and not asked", window.host.starts == 0 && window.recordings.begun == 0);
        expect(what + ": nothing was made for it", made_files().isEmpty() && !somebody_uses());

        auto* const gone = new Host;
        gone->takes = [gone] {
            delete gone;
            return false;
        };
        const QVariantMap after = window.start(way, gone);
        expect(what + ": nor is one that is gone", after.value("ok").toBool() && !after.value("started").toBool());
        expect(what + ": the next can start", window.start(way).value("started").toBool());
        dsd_managed_session_end();
        forget_files();
        empty_library();
    }
}

/* What hears that a start came to nothing tries again at once, with a record or without: it is refused as busy, and so
 * nobody has files that the first one gives back. */
void
test_one_at_a_time() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        fill_library();
        Window window;
        window.host.accepts = false;
        int tries = 0;
        window.host.as_it_ends = [&] {
            window.host.accepts = true;
            const QVariantMap explore{
                {"name", "Found"}, {"sourceType", "usb"}, {"freqMhz", "464.5"}, {"decodeFlag", "-fs"}};
            for (const QVariantMap& result :
                 {window.start(way), window.builder.start(explore, &window.host, QStringLiteral("explore"))}) {
                tries += result.value("ok").toBool() && !result.value("started").toBool() ? 1 : 0;
            }
        };
        expect(what + ": not taken", !window.start(way).value("started").toBool() && window.host.starts == 1);
        expect(what + ": nor what came in it", tries == 2 && !somebody_uses());
        expect(what + ": then it can start", window.start(way).value("started").toBool() && somebody_uses());
        dsd_managed_session_end();
        forget_files();
        empty_library();
    }
}

/* The files of several lists are protected before one of them is looked at: two that do not go together are refused for
 * the library first. */
void
test_protected_before_a_look() {
    fill_library();
    other_saves(Store::ScanLists, kSecond, {{"sourceType", "file"}});
    SharedLists::instance()->readAgain();
    Window window;
    const QString together = window.start(kWays[2]).value("error").toString();
    dsd_file_lock* lock = nullptr;
    expect("the other has it", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
    const QVariantMap result = window.start(kWays[2]);
    dsd_file_lock_release(lock);
    expect("they do not go together", !together.isEmpty() && result.value("error").toString() != together);
    expect_nothing_left(QStringLiteral("two that do not go together"), window, result);
    forget_files();
    empty_library();
}

/* The screens begin a start before they look at it. The start goes on from there, and nothing else begins meanwhile. */
void
test_begun_by_the_screen() {
    for (const Way& way : kWays) {
        const QString what = QLatin1String(way.name);
        const QString kind = way.lists == 0 ? QStringLiteral("saved") : QStringLiteral("scan");
        fill_library();
        Window window;
        const auto begin = [&] {
            const QVariantList from = window.chosen(way);
            return window.builder.beginStart(from.first().toMap(), kind, from.mid(1), &window.host);
        };
        expect(what + ": begun", begin().value("began").toBool() && somebody_uses() && window.host.starts == 0);
        expect(what + ": one at a time", begin().value("busy").toBool() && somebody_uses());
        dsd_qt::SessionArgsBuilder::endStart();
        expect(what + ": and over again", !somebody_uses());

        expect(what + ": begun again", begin().value("began").toBool());
        expect(what + ": the start goes on from it", window.start(way).value("started").toBool());
        dsd_qt::SessionArgsBuilder::endStart();
        expect(what + ": and has the files", somebody_uses());
        expect(what + ": another one is busy", begin().value("busy").toBool());
        dsd_managed_session_end();
        window.recordings.active = false;
        window.host.state = dsd_qt::DecoderHost::Idle;
        window.host.starts = 0;
        forget_files();

        other_saves(way.lists == 0 ? Store::Systems : Store::ScanLists, way.lists == 0 ? kSystem : kList,
                    {{"name", "Theirs"}});
        const QVariantMap running = window.builder.changedStart(window.chosen(way).first().toMap(), kind);
        expect(what + ": also asked without a start", !running.value("errorText").toString().isEmpty());
        other_saves(way.lists == 0 ? Store::Systems : Store::ScanLists, way.lists == 0 ? kSystem : kList,
                    {{"name", "Theirs again"}});
        const QVariantMap refusal = begin();
        expect(what + ": changed", !refusal.value("errorText").toString().isEmpty()
                                       && refusal.value("uid").toString() == (way.lists == 0 ? kSystem : kList));
        expect_nothing_left(what + " that was refused", window, {{"error", refusal.value("errorText")}});
        expect(what + ": then it can", begin().value("began").toBool());
        dsd_qt::SessionArgsBuilder::endStart();
        empty_library();
    }
}

/* A start goes on from what the screen began only when it is for the same; any other one is busy. And it goes by the
 * record as it was given, whatever was saved by the same form since. */
void
test_the_start_that_was_begun() {
    fill_library();
    Window window;
    const QVariantMap explore{{"name", "Found"}, {"sourceType", "usb"}, {"freqMhz", "464.5"}, {"decodeFlag", "-fs"}};
    expect("begun", window.builder.beginStart(explore, QString(), {}, &window.host).value("began").toBool());
    for (const Way& way : kWays) {
        const QVariantMap result = window.start(way);
        expect("another one is busy", result.value("ok").toBool() && !result.value("started").toBool());
    }
    expect("the one that was begun is not",
           window.builder.start(explore, &window.host, QStringLiteral("explore")).value("started").toBool());
    dsd_qt::SessionArgsBuilder::endStart();
    window.host.state = dsd_qt::DecoderHost::Idle;
    window.host.starts = 0;
    window.recordings.active = false;

    const QVariantMap given = window.systems.getByUid(kSystem);
    QVariantMap edit = given;
    edit.insert("freqMhz", "463.5");
    expect("saved", window.systems.update(window.systems.rowForUid(kSystem), edit));
    expect_nothing_left(QStringLiteral("what was given before the save"), window,
                        window.builder.start(given, &window.host, QStringLiteral("saved")));
    expect("what is there now", window.start(kWays[0]).value("started").toBool());
    dsd_managed_session_end();
    forget_files();
    empty_library();
}

/* The host is asked first of all, also for a start without a record: it can have a session to end yet. */
void
test_the_host_comes_first() {
    Window window;
    window.prefs.setExtraArgs(QStringLiteral("-i somewhere/typed.wav"));
    window.host.takes = [&window] {
        expect("before anything is held for it", window.recordings.held.isEmpty());
        window.host.takes = nullptr;
        return false;
    };
    const QVariantMap explore{{"name", "Found"}, {"sourceType", "usb"}, {"freqMhz", "464.5"}, {"decodeFlag", "-fs"}};
    const QVariantMap result = window.builder.start(explore, &window.host, QStringLiteral("explore"));
    window.prefs.setExtraArgs(QString());
    expect("busy", result.value("ok").toBool() && !result.value("started").toBool() && window.recordings.held.isEmpty()
                       && window.host.starts == 0 && !somebody_uses());
}

/* A row that stays since the lists could not be read is no reason to refuse a start for good. */
void
test_old_rows_are_read_again() {
    fill_library();
    Window window;
    other_saves(Store::Systems, kSystem, {{"name", "Theirs"}});
    const auto lose = [](bool on) {
        dsd_library::step_hook_for_test(!on ? nullptr : [](dsd_library::FileStep step, const char* /*path*/) {
            errno = EIO;
            return step == dsd_library::FileStep::Read ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
        });
    };
    lose(true);
    const QString unread = dsd_qt::SessionArgsBuilder::changedLists();
    expect("they cannot be read, and stay",
           !unread.isEmpty() && window.systems.count() == 1 && dsd_qt::SessionArgsBuilder::changedLists() == unread);
    lose(false);
    const QString changed = dsd_qt::SessionArgsBuilder::changedLists();
    expect("read again",
           !changed.isEmpty() && changed != unread && window.systems.getByUid(kSystem).value("name") == "Theirs");
    expect("then it is the row that says it", dsd_qt::SessionArgsBuilder::changedLists().isEmpty());
    empty_library();
}

/* A record that is found only once the start has begun counts from there on, and the refusal is for the one that led to
 * it. */
void
test_a_record_that_is_found_late() {
    fill_library();
    Window window;
    const auto start = dsd_qt::SharedStart::ofSystem(window.systems.getByUid(kSystem));
    dsd_qt::StartRefusal refusal;
    expect("begun", start->begin(&window.host, &refusal));
    const QVariantMap list = window.lists.getByUid(kList);
    start->use(Store::ScanLists, list, kSystem);
    expect("it is so", start->look().text.isEmpty() && start->holds().text.isEmpty());
    other_saves(Store::ScanLists, kList, {{"name", "Theirs"}});
    refusal = start->look();
    expect("it is not any more", !refusal.text.isEmpty() && refusal.uid == kSystem);
    start->end(false);
    empty_library();
}

/* Of two lists the refusal says which, also when it is for a system in it. */
void
test_which_list() {
    struct Case {
        Store store;
        QLatin1String uid;
        QLatin1String owner;
    };

    for (const Case& one : {Case{Store::ScanLists, kSecond, kSecond}, Case{Store::ScanLists, kList, kList},
                            Case{Store::Systems, kSystem, kList}}) {
        for (const bool early : {true, false}) {
            fill_library();
            Window window;
            const auto change = [&one] { other_saves(one.store, one.uid, {{"name", "Theirs"}}); };
            if (early) {
                change();
            } else {
                dsd_qt::shared_start_before_last_look_for_test(change);
            }
            const QString name = one.owner == kList ? QStringLiteral("Evening") : QStringLiteral("Night");
            const QVariantMap result = window.start(kWays[2]);
            dsd_qt::shared_start_before_last_look_for_test({});
            expect("the list, by its id and its name",
                   result.value("uid").toString() == one.owner
                       && result.value("error").toString().startsWith(QStringLiteral("\u201c%1\u201d: ").arg(name)));
            forget_files();
            empty_library();
        }
    }
}

/* A list names a system that the window could not read: that is no removed one. */
void
test_a_system_that_is_not_shown() {
    const auto lose_systems = [] {
        dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
            errno = EIO;
            return step == dsd_library::FileStep::Read && std::strstr(path, "saved_systems.json") != nullptr
                       ? dsd_library::StepFate::Fail
                       : dsd_library::StepFate::Go;
        });
    };
    fill_library();
    lose_systems();
    SharedLists::instance()->readAgain();
    Window window;
    expect("not shown", window.systems.count() == 0 && window.lists.count() == 2);
    const QString unread = window.start(kWays[1]).value("error").toString();
    dsd_library::step_hook_for_test(nullptr);
    const QString changed = window.start(kWays[1]).value("error").toString();
    expect("it cannot be read, and then it is there", !unread.isEmpty() && !changed.isEmpty() && unread != changed);
    expect("so the next one starts", window.start(kWays[1]).value("started").toBool());
    dsd_managed_session_end();
    window.host.state = dsd_qt::DecoderHost::Idle;
    forget_files();

    const QString nobody = QStringLiteral("0a0b0c0d-0000-4000-8000-0000000000aa");
    other_saves(Store::ScanLists, kList,
                {{"entries", QJsonArray{entry(2, {{"kind", "system"}, {"systemUid", nobody}})}}});
    SharedLists::instance()->readAgain();
    const QString removed = window.start(kWays[1]).value("error").toString();
    expect("one that is gone is told as ever", !removed.isEmpty() && removed != unread && removed != changed);
    forget_files();
    empty_library();
}

/* A system that was removed here, and is there again: the list has it, and the next start finds it. */
void
test_a_system_that_is_there_again() {
    fill_library();
    Window window;
    Library other;
    expect("it reads", other.load() == Status::Ok);
    const dsd_library::Row* const found = other.find(Store::Systems, to_text(kSystem));
    const dsd_library::Row was = found != nullptr ? *found : dsd_library::Row();
    expect("removed here",
           window.systems.remove(window.systems.rowForUid(kSystem), {kList}) && window.systems.rowForUid(kSystem) < 0);
    const QString gone = window.start(kWays[1]).value("error").toString();
    expect("it reads", other.load() == Status::Ok);
    expect("there again", other.add(Store::Systems, {other.mark(), was.uid, was.fields}).status == Status::Ok);
    const QString changed = window.start(kWays[1]).value("error").toString();
    expect("it is told otherwise", !gone.isEmpty() && !changed.isEmpty() && changed != gone);
    expect("then it starts", window.start(kWays[1]).value("started").toBool());
    dsd_managed_session_end();
    window.host.state = dsd_qt::DecoderHost::Idle;
    forget_files();
    empty_library();
}

/* A system without an id is no record: it starts as it is. */
void
test_without_an_id() {
    Window window;
    const QVariantMap result = window.builder.start(
        {{"sourceType", "usb"}, {"freqMhz", "460.5"}, {"decodeFlag", "-fs"}}, &window.host, QStringLiteral("saved"));
    expect("it starts", result.value("started").toBool() && !somebody_uses());
}

/* What a start plays stays for the session, whatever becomes of the record: the file of its receiver, and what an -i
 * among its options opens. */
void
test_what_it_plays_is_held() {
    fill_library();
    other_saves(Store::Systems, kSystem, {{"extraArgs", "-i somewhere/typed.wav"}});
    SharedLists::instance()->readAgain();
    Window window;
    expect("the typed one", window.start(kWays[0]).value("started").toBool()
                                && window.recordings.held.contains(QStringLiteral("somewhere/typed.wav")));
    dsd_managed_session_end();
    window.host.state = dsd_qt::DecoderHost::Idle;
    window.recordings.held.clear();
    window.prefs.setExtraArgs(QStringLiteral("-i ~/typed.wav"));
    const QVariantMap explore{{"name", "Found"}, {"sourceType", "usb"}, {"freqMhz", "464.5"}, {"decodeFlag", "-fs"}};
    const bool started =
        window.builder.start(explore, &window.host, QStringLiteral("explore")).value("started").toBool();
    window.prefs.setExtraArgs(QString());
    expect("the app's, as it is opened too", started && window.recordings.held.size() == 2
                                                 && window.recordings.held.contains(QStringLiteral("~/typed.wav")));
    forget_files();
    empty_library();
}

/* Explore starts from no record, and asks nothing of the library. */
void
test_without_a_record() {
    Window window;
    dsd_file_lock* lock = nullptr;
    expect("the other has it", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
    window.host.looks = false;
    window.host.accepts = false;
    const QVariantMap result =
        window.builder.start({{"sourceType", "usb"}, {"freqMhz", "460.5"}}, &window.host, QStringLiteral("explore"));
    expect("the host was asked", result.value("ok").toBool());
    dsd_file_lock_release(lock);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("shared-start-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir folder;
    const QString config = folder.filePath(QStringLiteral("config"));
    const int end = dsd_test_library_or_end(folder.path(), config);
    if (end >= 0) {
        return end;
    }
    test_goes();
    test_refused_at_once();
    test_refused_of_what_was();
    test_refused_at_the_end();
    test_busy();
    test_the_session_goes_on();
    test_the_host_takes_none();
    test_one_at_a_time();
    test_protected_before_a_look();
    test_begun_by_the_screen();
    test_which_list();
    test_a_record_that_is_found_late();
    test_the_start_that_was_begun();
    test_the_host_comes_first();
    test_old_rows_are_read_again();
    test_a_system_that_is_not_shown();
    test_a_system_that_is_there_again();
    test_without_an_id();
    test_what_it_plays_is_held();
    test_without_a_record();
    dsd_test_leave_library(config);
    return g_failures == 0 ? 0 : 1;
}
