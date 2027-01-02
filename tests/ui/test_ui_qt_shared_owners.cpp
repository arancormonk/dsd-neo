// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the window removes by itself from its data folder: recordings over the storage limit, replay copies and heard
 * talkgroups without a system. The same made-up folder twice, on the window's own lists and, with an argument, on the
 * library that the programs share: the same is left. A process works on one of them until it ends. */

#include <QAbstractItemModel>
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtGlobal>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <functional>
#include <memory>
#include <qflags.h>
#include <string>
#include <utility>
#include <vector>

#include "app_prefs.h"
#include "backup_apply.h"
#include "heard_talkgroup_owners.h"
#include "heard_talkgroup_store.h"
#include "json_store.h"
#include "library_files.h"
#include "qt_library_start.h"
#include "qt_test_paths.h"
#include "recording_owners.h"
#include "recording_store.h"
#include "replay_store.h"
#include "saved_systems_model.h"
#include "session_input_qt.h"
#include "shared_lists.h"
#include "shared_owners.h"
#include "test_support.h"

using dsd_library::Library;
using dsd_library::Status;
using dsd_library::Store;
using dsd_qt::json_store_path;
using dsd_qt::RecordingStore;
using dsd_qt::SavedSystemsModel;
using dsd_qt::SharedLists;
using dsd_qt::SharedOwners;
using dsd_qt::to_text;

namespace {

int g_failures = 0;
bool g_shared = false;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

constexpr QLatin1String kSystem("0a0b0c0d-0000-4000-8000-000000000001");
constexpr QLatin1String kOther("0a0b0c0d-0000-4000-8000-000000000002");
constexpr QLatin1String kGone("0a0b0c0d-0000-4000-8000-000000000003");

bool
write_file(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return QDir().mkpath(QFileInfo(path).path()) && file.open(QIODevice::WriteOnly)
           && file.write(bytes) == bytes.size();
}

QByteArray
json(const QJsonArray& array) {
    return QJsonDocument(array).toJson(QJsonDocument::Compact);
}

QString
recordings() {
    return json_store_path(QStringLiteral("recordings"));
}

QString
recording(int number) {
    return recordings() + QStringLiteral("/County (0a0b0c0d)/%1.wav").arg(number);
}

QString
copy_of(const char* name) {
    return dsd_qt::ReplayStore::replaysRoot() + QLatin1Char('/') + QLatin1String(name);
}

/* What the other program does with the library. */
Status
other_sets_limit(const char* mb) {
    Library other;
    expect("it reads the settings", other.load() == Status::Ok);
    const QByteArray text = QByteArray("\"") + mb + '"';
    const dsd_library::Row settings = other.rows(Store::Settings).front();
    return other
        .save(Store::Settings, settings, {{u"recording/limitMb", dsd_library::Json(text.cbegin(), text.cend())}})
        .status;
}

Status
other_saves(Store store, const QString& uid, const QJsonObject& fields) {
    Library other;
    dsd_library::Row draft;
    expect("its fields", other.load() == Status::Ok && dsd_qt::shared_fields(store, fields, &draft.fields));
    const dsd_library::Row* const row = other.find(store, to_text(uid));
    if (row != nullptr) {
        return other.save(store, dsd_library::Row(*row), draft.fields).status;
    }
    draft.mark = other.mark();
    draft.uid = to_text(uid);
    return other.add(store, draft).status;
}

void
other_removes(const QString& uid) {
    Library other;
    expect("it reads", other.load() == Status::Ok);
    const dsd_library::Row* const row = other.find(Store::Systems, to_text(uid));
    expect("it removes", row == nullptr || other.remove(Store::Systems, dsd_library::Row(*row)).status == Status::Ok);
}

QJsonObject
plays(const QString& uid, const QString& path) {
    return {{QStringLiteral("uid"), uid},
            {QStringLiteral("name"), QStringLiteral("Replay")},
            {QStringLiteral("sourceType"), QStringLiteral("file")},
            {QStringLiteral("filePath"), path}};
}

/* Six recordings of 60 MB, the first one the oldest and played by a system; three replay copies, of which a system plays
 * one and one was never let go; what two systems heard, and one that is gone. */
void
make_folder() {
    QByteArray journal;
    for (int number = 1; number <= 6; ++number) {
        const qint64 start = 1754700000 + number;
        expect("a recording", write_file(recording(number), QByteArray()));
        QFile file(recording(number));
        expect("its size",
               file.open(QIODevice::ReadWrite) && file.resize(60000000)
                   && file.setFileTime(QDateTime::fromSecsSinceEpoch(start), QFileDevice::FileModificationTime));
        journal += QJsonDocument(QJsonObject{{QStringLiteral("v"), 1},
                                             {QStringLiteral("type"), QStringLiteral("publish")},
                                             {QStringLiteral("t"), start},
                                             {QStringLiteral("id"), QString::number(number)},
                                             {QStringLiteral("file"), QFileInfo(recording(number)).fileName()},
                                             {QStringLiteral("start"), start}})
                       .toJson(QJsonDocument::Compact)
                   + '\n';
    }
    expect("the journal", write_file(QFileInfo(recording(1)).path() + QStringLiteral("/recordings.jsonl"), journal));
    expect("whose it is",
           write_file(QFileInfo(recording(1)).path() + QStringLiteral("/folder.json"),
                      R"({"uid":"0a0b0c0d-0000-4000-8000-000000000001","kind":"saved","name":"County"})"));
    QJsonArray copies;
    for (const char* const name : {"kept.wav", "played.wav", "unused.wav"}) {
        expect("a copy", write_file(copy_of(name), name));
        copies.append(QJsonObject{{QStringLiteral("path"), copy_of(name)},
                                  {QStringLiteral("state"), QLatin1String(*name == 'k' ? "kept" : "pending")}});
    }
    expect("the copies' list", write_file(dsd_qt::ReplayStore::manifestPath(), json(copies)));
    QJsonArray heard;
    for (const QLatin1String owner : {kSystem, kOther, kGone}) {
        heard.append(QJsonObject{{QStringLiteral("v"), 1},
                                 {QStringLiteral("owner"), owner},
                                 {QStringLiteral("variant"), 1},
                                 {QStringLiteral("id"), 7},
                                 {QStringLiteral("first"), 1754700000},
                                 {QStringLiteral("last"), 1754700000}});
    }
    expect("what was heard", write_file(json_store_path(QStringLiteral("heard_talkgroups.json")), json(heard)));
    const QJsonObject first = plays(kSystem, recording(1));
    const QJsonObject second = plays(kOther, copy_of("played.wav"));
    if (!g_shared) {
        expect("its systems", write_file(json_store_path(QStringLiteral("saved_systems.json")), json({first, second})));
        return;
    }
    expect("the library's systems", other_saves(Store::Systems, kSystem, first) == Status::Ok
                                        && other_saves(Store::Systems, kOther, second) == Status::Ok
                                        && other_sets_limit("250") == Status::Ok);
    SharedLists::instance()->readAgain();
}

/* The files in the data folder with what is in them, or their size; the lock files are left out. */
QMap<QString, QByteArray>
all_files() {
    QMap<QString, QByteArray> out;
    const QString root = dsd_qt::json_store_root();
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QFile file(it.next());
        if (!file.fileName().endsWith(QLatin1String(".lock"))) {
            expect("a file to read", file.open(QIODevice::ReadOnly));
            out.insert(file.fileName().mid(root.size() + 1),
                       file.size() > 1000000 ? QByteArray::number(file.size()) : file.readAll());
        }
    }
    return out;
}

/* The window's store over the recordings, with @p limit as AppPrefs has it. */
std::unique_ptr<RecordingStore>
start_store(const SavedSystemsModel& systems, int limit, std::function<bool(const QString&, QString*)> remove = {}) {
    auto store = std::make_unique<RecordingStore>();
    store->setRoots({recordings()});
    store->hostSessionReport(true, false, false);
    store->setTimingForTest(3600000, 3600000);
    store->setReadRetryForTest(0);
    dsd_qt::recording_store_follow_systems(store.get(), &systems);
    if (remove) {
        store->setRemoveForTest(std::move(remove));
    }
    store->setLimitMb(limit);
    store->start();
    store->waitForPassCountForTest(2U); // what was set above asks for a second one, and the limit waits for that
    QCoreApplication::processEvents();
    return store;
}

/* Another pass of @p store, which begins anew. */
void
pass_again(RecordingStore* store) {
    const quint64 before = store->passCountForTest();
    store->setLimitMb(store->limitMb() == 1000 ? 500 : 1000);
    store->waitForPassCountForTest(before + 1U);
}

QStringList
left_recordings() {
    QStringList names = QDir(QFileInfo(recording(1)).path()).entryList({QStringLiteral("*.wav")}, QDir::Files);
    names.sort();
    return names;
}

void
clean_up(SavedSystemsModel* systems) {
    dsd_qt::ReplayStore replays(nullptr, nullptr);
    replays.reclaim(*systems, systems->storeLoaded());
    dsd_qt::HeardTalkgroupStore heard(QStringLiteral("heard_talkgroups.json"));
    dsd_qt::heard_talkgroups_follow_systems(&heard, systems, dsd_qt::backup::ApplyOutcome::None);
    heard.waitForWrites();
}

bool
remembers(const QString& owner) {
    QFile file(json_store_path(QStringLiteral("heard_talkgroups.json")));
    return file.open(QIODevice::ReadOnly) && file.readAll().contains(owner.toUtf8());
}

/* What goes is the same on both, and nothing else in the folder becomes another byte. */
void
test_the_same_is_left() {
    make_folder();
    const QMap<QString, QByteArray> before = all_files();
    SavedSystemsModel systems;
    clean_up(&systems);
    {
        const auto store = start_store(systems, g_shared ? 1000 : 250);
        expect("three go", store->removedByLimit() == 3);
    }
    expect("the oldest that no system plays",
           left_recordings()
               == QStringList({QStringLiteral("1.wav"), QStringLiteral("5.wav"), QStringLiteral("6.wav")}));
    expect("what was heard", remembers(kSystem) && remembers(kOther) && !remembers(kGone));
    QMap<QString, QByteArray> now = all_files();
    QStringList changed;
    for (auto it = before.cbegin(); it != before.cend(); ++it) {
        if (now.take(it.key()) != it.value()) {
            changed.append(it.key());
        }
    }
    const QString folder = QStringLiteral("recordings/County (0a0b0c0d)/");
    expect("nothing else changed",
           changed
               == QStringList({QStringLiteral("heard_talkgroups.json"), folder + QStringLiteral("2.wav"),
                               folder + QStringLiteral("3.wav"), folder + QStringLiteral("4.wav"),
                               QFileInfo(dsd_qt::ReplayStore::manifestPath()).fileName(),
                               QStringLiteral("replays/unused.wav")}));
    expect("and nothing came, but for the library's note of whose the folder is",
           now.keys() == (g_shared ? QStringList{QStringLiteral("shared-with")} : QStringList()));
}

/* Another program has the lock, so nobody can tell that what was read stays so. */
class HeldLock {
  public:
    HeldLock() { expect("the lock", dsd_managed_lock(0, UINT64_MAX, &m_lock) == DSD_MANAGED_OK); }

    ~HeldLock() { dsd_file_lock_release(m_lock); }

    HeldLock(const HeldLock&) = delete;
    HeldLock& operator=(const HeldLock&) = delete;

  private:
    dsd_file_lock* m_lock = nullptr;
};

/* The other program changed the lists, and the window still shows what was there: nothing goes by that. */
void
test_cleaners_on_old_rows() {
    make_folder();
    SavedSystemsModel systems;
    expect("a system of the other program",
           other_saves(Store::Systems, kGone, plays(kGone, copy_of("unused.wav"))) == Status::Ok);
    const SharedOwners owners;
    bool ran = false;
    expect("one removal is refused", owners.certain() && !owners.remove(kGone, [&ran] { ran = true; }) && !ran);
    clean_up(&systems);
    expect("its copy and what it heard stay", QFile::exists(copy_of("unused.wav")) && remembers(kGone));
    other_removes(kGone);
    SharedLists::instance()->readAgain();
    {
        const HeldLock lock;
        clean_up(&systems);
        expect("not without the lock", QFile::exists(copy_of("unused.wav")) && remembers(kGone));
    }
    clean_up(&systems);
    expect("then they go", !QFile::exists(copy_of("unused.wav")) && !remembers(kGone));
}

/* A store that cannot be read has nobody's name in it. */
void
test_unread_lists() {
    make_folder();
    SavedSystemsModel systems;
    dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* path) {
        errno = EIO;
        return step == dsd_library::FileStep::Read && QByteArray(path).endsWith("scan_lists.json")
                   ? dsd_library::StepFate::Fail
                   : dsd_library::StepFate::Go;
    });
    SharedLists::instance()->readAgain();
    expect("the systems are there", systems.count() == 2 && systems.storeLoaded());
    expect("but not who else can own something", !SharedOwners().certain());
    clean_up(&systems);
    {
        const auto store = start_store(systems, 1000);
        expect("no recording goes", store->removedByLimit() == 0);
    }
    dsd_library::step_hook_for_test(nullptr);
    expect("nor anything else", QFile::exists(copy_of("unused.wav")) && remembers(kGone));
    SharedLists::instance()->readAgain();
}

/* Another config folder's library notes itself in the data folder while the window runs: from then on nobody cleans up
 * there, nor with what was asked before. */
void
test_another_library_in_the_folder() {
    make_folder();
    SavedSystemsModel systems;
    const QString note = json_store_path(QStringLiteral("shared-with"));
    const SharedOwners before;
    const auto limit = dsd_qt::shared_recording_limit();
    expect("the folder is ours", before.certain() && limit->read());
    QFile file(note);
    expect("the note", file.open(QIODevice::ReadOnly));
    const QByteArray ours = file.readAll();
    file.close();
    QByteArray both = ours;
    both.replace("]", ",\"/elsewhere/config\"]");
    expect("it notes itself", both != ours && write_file(note, both));
    expect("nobody's alone", !SharedOwners().certain() && !limit->read());
    clean_up(&systems);
    {
        const auto store = start_store(systems, 1000);
        expect("no recording goes", left_recordings().size() == 6);
    }
    expect("nor anything else", QFile::exists(copy_of("unused.wav")) && remembers(kGone));
    expect("the note as it was", write_file(note, ours));
}

/* The library is asked in each pass, and not what the window shows: a system that plays a recording from now on, and a
 * limit that is none any more. */
void
test_limit_asks_the_library() {
    make_folder();
    SavedSystemsModel systems;
    expect("a recording of a remote system",
           other_saves(Store::Systems, kGone, plays(kGone, recording(2))) == Status::Ok);
    expect("the window does not show it", systems.count() == 2);
    expect("no limit", other_sets_limit("0") == Status::Ok);
    const auto store = start_store(systems, 250);
    expect("nothing goes", left_recordings().size() == 6);
    expect("the limit again", other_sets_limit("250") == Status::Ok);
    store->waitForPassForTest(); // for no reason of the window's own
    expect("both that systems play stay",
           left_recordings()
               == QStringList({QStringLiteral("1.wav"), QStringLiteral("2.wav"), QStringLiteral("6.wav")}));
    other_removes(kGone);
    SharedLists::instance()->readAgain();
}

/* What another program took from the lists protects nothing any more, though the window still shows it. */
void
test_limit_and_old_rows() {
    make_folder();
    other_saves(Store::Systems, kGone, plays(kGone, recording(2)));
    SharedLists::instance()->readAgain();
    SavedSystemsModel systems;
    other_removes(kGone);
    expect("the window shows it", systems.count() == 3);
    {
        const auto store = start_store(systems, 1000);
        expect("it goes", !left_recordings().contains(QStringLiteral("2.wav")) && store->removedByLimit() == 3);
    }
    SharedLists::instance()->readAgain();
}

/* A copy that a system plays by its typed options stays, and so does one that is named from another folder. */
void
test_typed_replays() {
    SavedSystemsModel systems;
    // A typed path ends at a blank, and the folder of an app can have one in its name.
    const QTemporaryDir plain;
    const QString link = plain.filePath(QStringLiteral("played.wav"));
    for (const QString& file : {QDir::separator() == QLatin1Char('/') ? link : copy_of("unused.wav"),
                                QStringLiteral("somewhere/Unused.wav")}) {
        make_folder();
        expect("the other name of it", QFile::remove(link) || !QFileInfo(link).isSymLink());
        expect("and it is one", QFile::link(copy_of("unused.wav"), link) && !file.contains(QLatin1Char(' ')));
        expect("saved", other_saves(Store::Systems, kGone,
                                    {{"name", "Typed"}, {"sourceType", "usb"}, {"extraArgs", "-i " + file}})
                            == Status::Ok);
        clean_up(&systems);
        expect("it stays", QFile::exists(copy_of("unused.wav")));
        other_removes(kGone);
    }
    clean_up(&systems);
    expect("and goes with it", !QFile::exists(copy_of("unused.wav")));
    SharedLists::instance()->readAgain();
}

/* What a system heard goes with it, unless another library can have the same one. */
void
test_heard_of_a_removed_system() {
    const QString note = json_store_path(QStringLiteral("shared-with"));
    for (const bool alone : {false, true}) {
        make_folder();
        other_saves(Store::Systems, kGone, plays(kGone, recording(2)));
        SharedLists::instance()->readAgain();
        SavedSystemsModel systems;
        expect("the note is there", SharedOwners().certain());
        QFile file(note);
        expect("and is read", file.open(QIODevice::ReadOnly));
        const QByteArray ours = file.readAll();
        file.close();
        QByteArray both = ours;
        both.replace("]", ",\"/elsewhere/config\"]");
        {
            dsd_qt::HeardTalkgroupStore heard(QStringLiteral("heard_talkgroups.json"));
            dsd_qt::heard_talkgroups_follow_systems(&heard, &systems, dsd_qt::backup::ApplyOutcome::None);
            expect("another library", alone || write_file(note, both));
            expect("removed", systems.remove(systems.rowForUid(kGone)));
            heard.waitForWrites();
        }
        expect(alone ? "what it heard goes" : "what it heard stays", remembers(kGone) == !alone);
        expect("the note as it was", write_file(note, ours));
    }
}

/* It is back before what it heard goes: another program saved it again, and the window has read that meanwhile, as with
 * a save of something else. */
void
test_heard_of_a_system_that_came_back() {
    make_folder();
    other_saves(Store::Systems, kGone, plays(kGone, recording(2)));
    SharedLists::instance()->readAgain();
    SavedSystemsModel systems;
    dsd_qt::AppPrefs prefs;
    {
        dsd_qt::HeardTalkgroupStore heard(QStringLiteral("heard_talkgroups.json"));
        dsd_qt::heard_talkgroups_follow_systems(&heard, &systems, dsd_qt::backup::ApplyOutcome::None);
        QObject::connect(&systems, &QAbstractItemModel::rowsRemoved, &systems, [&prefs] {
            other_saves(Store::Systems, kGone, plays(kGone, recording(2)));
            prefs.setMetricUnits(!prefs.metricUnits());
            prefs.setRecordingLimitMb(prefs.recordingLimitMb() == 1000 ? 500 : 1000);
        });
        expect("removed", systems.remove(systems.rowForUid(kGone)));
        heard.waitForWrites();
    }
    expect("what it heard stays", remembers(kGone));
    other_removes(kGone);
    SharedLists::instance()->readAgain();
}

/* A file that is played and cannot be looked at keeps everything from going, which is said once in a run. */
void
test_a_played_file_that_cannot_be_looked_at() {
#ifndef Q_OS_WIN
    make_folder();
    const QTemporaryDir folder;
    const QString loop = folder.filePath(QStringLiteral("loop.wav"));
    expect("it leads to itself", QFile::link(loop, loop));
    expect("saved", other_saves(Store::Systems, kGone, plays(kGone, loop)) == Status::Ok);
    SavedSystemsModel systems;
    dsd_test_capture_stderr capture;
    expect("captured", dsd_test_capture_stderr_begin(&capture, "played_file_log") == 0);
    clean_up(&systems);
    {
        const auto store = start_store(systems, 250);
        pass_again(store.get());
    }
    (void)dsd_test_capture_stderr_end(&capture);
    std::array<char, 16384> text = {};
    expect("read", dsd_test_capture_stderr_read(&capture, text.data(), text.size()) == 0);
    expect("nothing goes", left_recordings().size() == 6 && QFile::exists(copy_of("unused.wav")));
    expect("said once, with the file", QByteArray(text.data()).count(loop.toUtf8()) == 1);
    other_removes(kGone);
    SharedLists::instance()->readAgain();
#endif
}

/* The library as a store of recordings asks it, which says no to one removal. */
class OneRefusal : public dsd_qt::RecordingLimitOwner {
  public:
    std::function<void()> meanwhile;
    int refuses = 2;

    bool
    read() override {
        return true;
    }

    bool
    changed() const override {
        return false;
    }

    qint64
    bytes() const override {
        return 250000000;
    }

    bool
    look(QList<dsd_file_object_t>* /*files*/) const override {
        return true;
    }

    bool
    keepsName(const QString& /*path*/) const override {
        return false;
    }

    std::shared_ptr<void>
    hold() const override {
        if (++m_asked != refuses) {
            return std::make_shared<int>(0);
        }
        meanwhile();
        return {};
    }

  private:
    mutable int m_asked = 0;
};

/* A recording that was held is free again just as the library says no: nothing more goes in this pass all the same. */
void
test_a_refusal_has_the_last_word() {
    make_folder();
    RecordingStore store;
    store.setRoots({recordings()});
    store.hostSessionReport(true, false, false);
    store.setTimingForTest(3600000, 3600000);
    store.setReadRetryForTest(0);
    store.start();
    store.waitForPassForTest();
    QCoreApplication::processEvents();
    const int held = store.selectPath(recording(1));
    expect("held", held != 0);
    auto owner = std::make_unique<OneRefusal>();
    owner->meanwhile = [&store, held] { store.releaseSelection(held); };
    qsizetype gone = -1;
    store.setPassEndHookForTest([&gone] {
        const qsizetype now = 6 - left_recordings().size();
        gone = gone < 1 ? now : gone;
    });
    store.setLimitOwner(std::move(owner));
    store.setLimitMb(250);
    store.waitForPassForTest();
    store.setPassEndHookForTest({});
    expect("one went in the pass that was refused", gone == 1);
}

/* A path from the folder that a program is started in: each recording of that name stays. */
void
test_limit_and_a_name() {
    make_folder();
    SavedSystemsModel systems;
    expect("saved", other_saves(Store::Systems, kGone, plays(kGone, QStringLiteral("somewhere/3.WAV"))) == Status::Ok);
    {
        const auto store = start_store(systems, 1000);
        expect("it stays",
               left_recordings()
                   == QStringList({QStringLiteral("1.wav"), QStringLiteral("3.wav"), QStringLiteral("6.wav")}));
    }
    // A letter with its mark as one sign and as two: on macOS that is one name.
    const QString composed = QStringLiteral("somewhere/Caf\u00e9.wav");
    expect("saved", other_saves(Store::Systems, kGone, plays(kGone, composed)) == Status::Ok);
    const auto limit = dsd_qt::shared_recording_limit();
    expect("its name stays", limit->read() && limit->keepsName(QStringLiteral("/r/CAF\u00e9.wav")));
#ifdef Q_OS_MACOS
    expect("and in its other form", limit->keepsName(QStringLiteral("/r/Cafe\u0301.wav")));
    expect("saved in that",
           other_saves(Store::Systems, kGone, plays(kGone, QStringLiteral("somewhere/Cafe\u0301.wav"))) == Status::Ok);
    expect("the first one stays too", limit->read() && limit->keepsName(QStringLiteral("/r/Caf\u00e9.wav")));
#endif
    other_removes(kGone);
    SharedLists::instance()->readAgain();
}

/* Somebody saves while one is removed: the next removal is refused, and with it the pass is over. The next pass knows of
 * what was saved. */
void
test_refused_removal_ends_the_pass() {
    make_folder();
    SavedSystemsModel systems;
    QStringList asked;
    bool saved = false;
    const auto remove = [&](const QString& path, QString*) {
        dsd_file_lock* lock = nullptr;
        expect("no program saves meanwhile", dsd_managed_lock(0, 0, &lock) == DSD_MANAGED_BUSY);
        dsd_file_lock_release(lock);
        asked.append(QFileInfo(path).fileName());
        return QFile::remove(path);
    };
    const auto store = start_store(systems, 1000, [&](const QString& path, QString* error) {
        const bool gone = remove(path, error);
        QFile systems_file(dsd_test_library_store(QStringLiteral("saved_systems.json")));
        saved = systems_file.open(QIODevice::Append) && systems_file.write(" ") == 1;
        return gone;
    });
    expect("one went, and no other was asked for",
           saved && asked == QStringList({QStringLiteral("2.wav")}) && store->removedByLimit() == 1);
    expect("played from now on", other_saves(Store::Systems, kGone, plays(kGone, recording(3))) == Status::Ok);
    store->setRemoveForTest([](const QString& path, QString*) { return QFile::remove(path); });
    pass_again(store.get());
    expect("the next pass leaves it",
           left_recordings()
               == QStringList({QStringLiteral("1.wav"), QStringLiteral("3.wav"), QStringLiteral("6.wav")}));
    other_removes(kGone);
    SharedLists::instance()->readAgain();
}

/* A copy of the saved systems is kept that could not be read whole: nothing goes that could belong to one of it, in a
   program that asks for the library. Its own lists are what it gets here. */
void
test_an_unreadable_copy_of_its_own(const QString& config) {
    dsd_library::StartRequest request;
    request.config_dir = QDir::toNativeSeparators(config).toStdString();
    request.only_joins = true;
    const QString kept = json_store_path(QStringLiteral("saved_systems.json.unreadable-3"));
    const auto left = [] { /* of the heard talkgroups, and of the replay copies: a cleaner each */
                           make_folder();
                           SavedSystemsModel systems;
                           clean_up(&systems);
                           return std::pair<bool, bool>(remembers(kGone), QFileInfo::exists(copy_of("unused.wav")));
    };
    const std::pair<bool, bool> none(false, false);
    const std::pair<bool, bool> both(true, true);
    expect("a copy", write_file(kept, "["));
    expect("one that knows nothing of libraries goes on as before", !dsd_library::has_asked() && left() == none);
    expect("its own lists", dsd_library::start(request, nullptr).source == DSD_APP_LISTS_OLD);
    expect("nothing goes", write_file(kept, "[") && left() == both);
    expect("the copy goes", QFile::remove(kept));
    expect("they are all there is", left() == none);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("shared-owners-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    g_shared = argc == 2;
    const QTemporaryDir folder;
    const QString config = folder.filePath(QStringLiteral("config"));
    if (g_shared) {
        const int end = dsd_test_library_or_end(folder.path(), config);
        if (end >= 0) {
            return end;
        }
    }
    test_the_same_is_left();
    test_a_refusal_has_the_last_word();
    if (g_shared) {
        test_cleaners_on_old_rows();
        test_unread_lists();
        test_limit_asks_the_library();
        test_limit_and_a_name();
        test_limit_and_old_rows();
        test_typed_replays();
        test_heard_of_a_removed_system();
        test_heard_of_a_system_that_came_back();
        test_a_played_file_that_cannot_be_looked_at();
        test_refused_removal_ends_the_pass();
        test_another_library_in_the_folder();
        dsd_test_leave_library(config);
    } else {
        test_an_unreadable_copy_of_its_own(config);
    }
    QDir(dsd_qt::json_store_root()).removeRecursively();
    return g_failures == 0 ? 0 : 1;
}
