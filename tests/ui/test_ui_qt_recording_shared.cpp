// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's recording store beside another program that records into the same root, removes by the storage
 * limit, or is a window itself (src/ui/qt/recording_store.h, recording_locks.h). One case per run, named by the first
 * argument; "--second <part> <folder> <word>" is how a case starts this program again.
 *
 * Every pass of the store is asked for, and what another program does is waited for by marks, so nothing depends on how
 * long anything takes. Locks go through the test, which can have them fail or let something happen just before.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <string>
#include <utility>

#include "call_recording_provider.h"
#include "platform_path.h"
#include "realtime_clock.h"
#include "recording_folder_host.h"
#include "recording_locks.h"
#include "recording_sessions.h"
#include "recording_store.h"
#include "recording_tidy_host.h"
#include "second_process.h"

using dsd_qt::platform_path;
using dsd_qt::RecordingHold;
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

constexpr const char* kUid = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr quint64 kRing = 0x00C0FFEE12345678ULL;
constexpr qint64 kMb = RecordingStore::kBytesPerMb;
constexpr qint64 kOld = 7200;
constexpr qint64 kYoung = 600;

int run(int argc, char** argv);
std::string g_word; /* the second program's last argument */

/* ---- The folders ---- */

QString
place(const QString& name = QString()) {
    return QDir::fromNativeSeparators(QFile::decodeName(host_dir())) + QLatin1Char('/') + name;
}

QString
root() {
    return place(QStringLiteral("Call recordings"));
}

QString
first() {
    return root() + QStringLiteral("/Site A (0a0b0c0d)");
}

QString
second_folder() {
    return first() + QStringLiteral(" 2");
}

QString
in(const QString& folder, const char* name) {
    return folder + QLatin1Char('/') + QLatin1String(name);
}

QString
journal_of(const QString& folder) {
    return in(folder, "recordings.jsonl");
}

void
write(const QString& path, const QByteArray& bytes, QIODevice::OpenMode mode = QIODevice::WriteOnly) {
    QFile file(path);
    CHECK(file.open(mode) && file.write(bytes) == bytes.size());
}

QByteArray
bytes_of(const QString& path) {
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

/* A file of @p bytes, last written @p age seconds ago. */
void
put(const QString& path, qint64 bytes, qint64 age) {
    {
        QFile file(path);
        CHECK(file.open(QIODevice::WriteOnly) && file.resize(bytes));
    }
    tidy_host_set_time(platform_path(path).constData(), dsd_qt::realtimeSecsSinceEpoch() - age);
}

QByteArray
line_of(const QString& id, const QString& file, qint64 start, bool upload = false, int row = 0) {
    const QJsonObject line{
        {QStringLiteral("v"), 1},
        {QStringLiteral("type"), QStringLiteral("publish")},
        {QStringLiteral("t"), start},
        {QStringLiteral("id"), id},
        {QStringLiteral("file"), file},
        {QStringLiteral("start"), start},
        {QStringLiteral("duration_ms"), 4000},
        {QStringLiteral("rate"), 8000},
        {QStringLiteral("instance"), QStringLiteral("%1").arg(kRing, 16, 16, QLatin1Char('0')).toUpper()},
        {QStringLiteral("slot"), 0},
        {QStringLiteral("row"), row},
        {QStringLiteral("rdio"), upload},
    };
    return QJsonDocument(line).toJson(QJsonDocument::Compact) + '\n';
}

/* The recording @p name of @p bytes in @p folder, whole before its line can be read. The journal has it begin at @p
 * start, by default when its file was written; that can be long before, when an old capture is played. */
void
record(const QString& folder, const char* name, qint64 bytes, qint64 age, bool upload = false, qint64 start = 0,
       int row = 0) {
    const QString file = QLatin1String(name) + QStringLiteral(".wav");
    put(folder + QLatin1Char('/') + file, bytes, age);
    const qint64 began = start != 0 ? start : dsd_qt::realtimeSecsSinceEpoch() - age;
    write(journal_of(folder), line_of(QFileInfo(folder).fileName() + QLatin1String(name), file, began, upload, row),
          QIODevice::Append);
}

/* Enough lines of recordings that are gone to have the journal rewritten. */
void
add_dead_lines(const QString& folder) {
    QByteArray lines;
    for (int i = 0; i < 20; ++i) {
        lines += line_of(QStringLiteral("gone-%1").arg(i), QStringLiteral("gone%1.wav").arg(i), 1);
    }
    write(journal_of(folder), lines, QIODevice::Append);
}

/* A folder of the owner that nobody has. */
void
make(const QString& folder) {
    CHECK(QDir().mkpath(folder));
    write(in(folder, "folder.json"), QByteArray(R"({"kind":"saved","name":"Site A","uid":")") + kUid + "\"}\n");
}

bool
there(const QString& folder, const char* name) {
    return QFileInfo::exists(in(folder, name));
}

constexpr const char* kTemp = "TEMP_20260921_010203_00000000000000AA_1.wav";

/* ---- This program ---- */

void
share() {
    const QString config = place(QStringLiteral("config"));
    CHECK(dsd_mkdir(platform_path(config).constData(), 0700) == 0);
    CHECK(dsd_mkdir(platform_path(in(config, "library")).constData(), 0700) == 0);
    write(in(config, "library/mark"), "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
    write(in(config, "library/saved_systems.json"), "[]");
    write(in(config, "library/scan_lists.json"), "[]");
    write(in(config, "library/decryption_profiles.json"), "[]");
    write(in(config, "library/settings.json"), "{}");
    tidy_host_share(platform_path(config).constData());
}

/* The answer to who has @p folder, for a moment. */
dsd_app_recording_answer
who_has(const QString& folder) {
    dsd_app_recording_hold* hold = nullptr;
    const dsd_app_recording_answer answer = dsd_app_recording_folder_hold(platform_path(folder).constData(), &hold);
    dsd_app_recording_hold_release(&hold);
    return answer;
}

/* Whether another program could have the lock file @p path now. */
bool
is_free(const QString& path) {
    dsd_file_lock* lock = nullptr;
    const dsd_file_lock_status status = dsd_file_lock_take(platform_path(path).constData(), 0, 0U, &lock);
    dsd_file_lock_release(lock);
    CHECK(status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY);
    return status == DSD_FILE_LOCK_OK;
}

/* Waits for what another thread or program does, up to the limit of a turn. */
void
await(const std::function<bool()>& done) {
    const uint64_t began = dsd_realtime_mono_ms();
    while (!done()) {
        CHECK(dsd_realtime_mono_ms() - began < DSD_TEST_TURN_LIMIT_MS);
        dsd_sleep_ms(2);
    }
}

/* The window's store. It passes when it is asked to, and each of these passes looks at the root and at its folders. */
class Window {
  public:
    explicit Window(int limit_mb = 0, bool starts = true) : store(std::make_unique<RecordingStore>()) {
        /* Not before the other programs were started: fork() would hand it on. */
        static int argc = 1;
        static char name[] = "recording-shared";
        static char* argv[] = {name, nullptr};
        static const std::unique_ptr<QCoreApplication> app = std::make_unique<QCoreApplication>(argc, argv);
        store->setRoots({root()});
        store->hostSessionReport(true, false, false);
        store->setTimingForTest(3600000, 3600000);
        store->setReadRetryForTest(0);
        store->setFolderLookForTest(0);
        store->setLastPassForTest(DSD_TEST_TURN_LIMIT_MS);
        store->setLimitMb(limit_mb);
        if (starts) {
            start();
        }
    }

    void
    start() {
        store->start();
        pass();
    }

    void
    pass() {
        store->waitForPassForTest();
        QCoreApplication::processEvents();
    }

    void
    pass_until(const std::function<bool()>& done) {
        await([&]() {
            pass();
            return done();
        });
    }

    QString
    begin() {
        return store->beginSession(QStringLiteral("saved"), QLatin1String(kUid), QStringLiteral("Site A"));
    }

    std::unique_ptr<RecordingStore> store;
};

/* ---- The other program ---- */

bool
await_mark(const std::string& name) {
    return dsd_test_mark_await(host_dir(), name.c_str()) == 0;
}

void
set_mark(const std::string& name) {
    CHECK(dsd_test_mark_set(host_dir(), name.c_str()) == 0);
}

/* Another program, which waits for @p word to be marked before it does anything. Started before this one has threads
 * and before it shares its files: fork() would hand both on. */
class Second {
  public:
    Second(const char* part, std::string word) : m_word(std::move(word)) {
        const char* const args[] = {"--second", part, host_dir(), m_word.c_str(), nullptr};
        m_process = dsd_test_process_start(run, args);
        CHECK(m_process != nullptr);
    }

    /* Lets it begin, and waits until it did its part and holds what it holds. */
    void
    acts() const {
        set_mark(m_word);
        CHECK(await_mark(m_word + "-acted"));
    }

    /* Lets go of what it holds, and waits until it has ended. Its result. */
    int
    ends() {
        set_mark(m_word + "-end");
        return dsd_test_process_wait(std::exchange(m_process, nullptr));
    }

    void
    is_killed() {
        CHECK(dsd_test_process_kill(std::exchange(m_process, nullptr)) == 0);
    }

  private:
    std::string m_word;
    dsd_test_process* m_process = nullptr;
};

/* Another window. Qt does not live on everywhere in a process made by fork() alone, so tests/ui/second_window_check.py
 * starts this one: the case runs under it. */
class SecondWindow {
  public:
    SecondWindow(const char* part, std::string word) : m_word(std::move(word)) {
        DSD_FPRINTF(stdout, "second\t%s\t%s\t%s\n", part, m_word.c_str(), host_dir());
        CHECK(std::fflush(stdout) == 0);
    }

    /* Lets it begin, and waits until it did its part. */
    void
    acts() const {
        set_mark(m_word);
        CHECK(await_mark(m_word + "-acted"));
    }

    /* Waits until it has ended. Its result. */
    int
    ends() const {
        set_mark(m_word + "-end");
        CHECK(await_mark(m_word + "-result"));
        bool is_number = false;
        const int result = bytes_of(place(QString::fromStdString(m_word + "-result"))).toInt(&is_number);
        CHECK(is_number);
        return result;
    }

  private:
    std::string m_word;
};

void
acted_until_the_end() {
    set_mark(g_word + "-acted");
    CHECK(await_mark(g_word + "-end"));
}

/* Records in the owner's first free folder: an unfinished call, which is published as the session ends. */
int
part_record() {
    CHECK(await_mark(g_word));
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder(platform_path(root()).constData(), "saved", kUid, "Site A", &hold)
          == DSD_APP_RECORDING_LOCKED);
#ifdef Q_OS_WIN
    const QString folder = QString::fromUtf8(dsd_app_recording_hold_path(hold));
#else
    const QString folder = QFile::decodeName(dsd_app_recording_hold_path(hold));
#endif
    const QString writing = in(folder, "TEMP_20260921_010203_00000000000000BB_1.wav");
    put(writing, kMb, 0);
    acted_until_the_end();
    CHECK(QFile::rename(writing, in(folder, "late.wav")));
    write(journal_of(folder), line_of(QStringLiteral("late"), QStringLiteral("late.wav"), 1), QIODevice::Append);
    dsd_app_recording_hold_release(&hold);
    return 0;
}

int
part_hold_tidy_lock() {
    CHECK(await_mark(g_word));
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_app_recording_tidy_lock(platform_path(root()).constData(), &lock) == DSD_FILE_LOCK_OK);
    acted_until_the_end();
    dsd_file_lock_release(lock);
    return 0;
}

/* One pass of a program without the window, for a limit of 1 MB. The answer, and how many it removed. */
int
part_tidy() {
    CHECK(await_mark(g_word));
    tidy_host_share(platform_path(place(QStringLiteral("config"))).constData());
    const QByteArray path = platform_path(root());
    dsd_app_tidy_request request = {};
    const QByteArray data = platform_path(QFileInfo(root()).path());
    request.root = path.constData();
    request.data_dir = data.constData();
    request.limit = kMb;
    std::size_t removed = 0;
    const dsd_app_tidy_answer answer = dsd_app_recording_tidy(&request, &removed);
    acted_until_the_end();
    return static_cast<int>(answer) * 10 + static_cast<int>(removed);
}

/* Another window, which shares its files or is of a version that does not. How many recordings it lists. */
int
window_lists(bool shares) {
    CHECK(await_mark(g_word));
    if (shares) {
        tidy_host_share(platform_path(place(QStringLiteral("config"))).constData());
    }
    Window window;
    /* Asked of the index itself: what the store tells later comes with an event loop. */
    const int listed =
        window.store->selectForExport(QString(), QStringLiteral("all")).value(QStringLiteral("count")).toInt();
    acted_until_the_end();
    return listed;
}

int
part_window() {
    return window_lists(true);
}

int
part_old_window() {
    return window_lists(false);
}

/* ---- Two programs that record ---- */

/* Another program records for the same system. Its call is no recording yet, its journal is left alone, and what it has
 * finished is listed, counted and can be deleted. A session of this window gets a folder of its own. */
void
case_two_sessions() {
    make(first());
    record(first(), "1", 1000, kYoung);
    record(first(), "2", 2000, kYoung);
    add_dead_lines(first());
    Second other("record", "other");
    share();
    other.acts();
    Window window(0, false);
    const RecordingStore& store = *window.store;
    window.store->setFolderLookForTest(3600000);
    window.start(); /* the first read tells who has it, not only a look later on */
    CHECK(store.recordingCount() == 2 && store.usedBytes() == 3000);
    CHECK(store.unfinishedCount() == 0 && store.unfinishedBytes() == 0);
    window.store->setFolderLookForTest(0);

    CHECK(window.begin() == second_folder());
    const RecordingHold hold = window.store->takeSessionHold();
    CHECK(hold != nullptr && who_has(second_folder()) == DSD_APP_RECORDING_BUSY);
    CHECK(!is_free(in(second_folder(), "recordings.lock")));
    record(second_folder(), "3", 4000, 0);
    const QByteArray journal = bytes_of(journal_of(first()));
    window.pass();
    CHECK(store.recordingCount() == 3 && store.folders().size() == 1);
    CHECK(store.folders().first().toMap().value(QStringLiteral("count")).toInt() == 3);

    CHECK(window.store->deleteAll());
    window.pass();
    CHECK(store.recordingCount() == 0 && store.deletesWaiting() == 0 && store.deleteFailures() == 0);
    CHECK(!there(first(), "1.wav") && !there(first(), "2.wav") && !there(second_folder(), "3.wav"));
    CHECK(there(first(), "TEMP_20260921_010203_00000000000000BB_1.wav"));
    CHECK(bytes_of(journal_of(first())) == journal && store.compactionsForTest() == 0);

    CHECK(other.ends() == 0);
    window.pass_until([&]() { return store.recordingCount() == 1 && store.compactionsForTest() == 1; });
    CHECK(there(first(), "late.wav") && bytes_of(journal_of(first())).count('\n') == 1);
}

/* A program that is killed while it records leaves an unfinished recording and a free folder. */
void
case_killed() {
    make(first());
    record(first(), "1", 1000, kYoung);
    Second other("record", "other");
    share();
    other.acts();
    Window window;
    const RecordingStore& store = *window.store;
    CHECK(store.recordingCount() == 1 && store.unfinishedCount() == 0);
    other.is_killed();
    window.pass_until([&]() { return store.unfinishedCount() == 1; });
    CHECK(store.unfinishedBytes() == kMb && store.recordingCount() == 1);
    CHECK(window.begin() == first());
    window.pass();
    CHECK(store.unfinishedCount() == 1);
    CHECK(window.store->deleteUnfinished());
    window.pass();
    CHECK(store.unfinishedCount() == 0 && !there(first(), "TEMP_20260921_010203_00000000000000BB_1.wav"));
}

/* One that came and was killed between two looks at a folder that had been free: nothing told of it. */
void
case_killed_between_looks() {
    make(first());
    Second other("record", "other");
    share();
    Window window;
    other.acts();
    other.is_killed();
    window.pass_until([&]() { return window.store->unfinishedCount() == 1; });
}

/* A folder made after the store was opened is found by the next look, and right after a session of this window. */
void
case_new_folders() {
    CHECK(QDir().mkpath(root()));
    share();
    Window window;
    const RecordingStore& store = *window.store;
    make(second_folder());
    record(second_folder(), "1", 1000, kYoung);
    window.pass();
    CHECK(store.recordingCount() == 1 && store.folders().size() == 1);

    window.store->setFolderLookForTest(3600000);
    make(first());
    record(first(), "1", 1000, kYoung);
    window.pass();
    CHECK(store.recordingCount() == 1);
    CHECK(window.store->beginSession(QStringLiteral("explore"), QString(), QString())
          == root() + QStringLiteral("/Explore"));
    RecordingHold hold = window.store->takeSessionHold();
    window.pass();
    CHECK(store.recordingCount() == 1);
    hold.reset();
    window.pass_until([&]() { return store.recordingCount() == 2; });
}

/* ---- The limit ---- */

/* From a folder of another program goes what is an hour old by its file, whatever its journal says of its start, and is
 * not to be uploaded. The rest goes once the folder is free. */
void
case_limit_elsewhere() {
    make(first());
    record(first(), "old", 2 * kMb, kOld);
    record(first(), "upload", kMb, kOld + 100, true);
    record(first(), "replayed", kMb, kYoung, false, 1000000);
    Second other("record", "other");
    share();
    other.acts();
    Window window(1);
    const RecordingStore& store = *window.store;
    CHECK(store.removedByLimit() == 1 && !there(first(), "old.wav"));
    CHECK(there(first(), "upload.wav") && there(first(), "replayed.wav"));
    window.pass();
    CHECK(store.removedByLimit() == 1 && store.recordingCount() == 2);
    CHECK(other.ends() == 0); /* and leaves one more */
    window.pass_until([&]() { return store.removedByLimit() == 4; });
    CHECK(store.usedBytes() == 0);
}

/* Which time the store asks for the systems' files comes right before the first removal of a limit: it does before each
 * of three sums, whether there is too much, whether there still is, and what may go. */
constexpr int kBeforeARemoval = 4;

/* A folder that was free as the limit counted and is another program's right before the removal. */
void
case_taken_before_a_removal() {
    make(first());
    record(first(), "1", kMb, kYoung);
    record(first(), "2", kMb, kYoung);
    Second other("record", "other");
    share();
    std::atomic<int> asked{0}; /* longer than the window, whose last pass asks too */
    Window window(1, false);
    window.store->setNamedFiles([&](QStringList*) {
        if (++asked == kBeforeARemoval) {
            other.acts();
        }
        return true;
    });
    window.start();
    CHECK(asked > kBeforeARemoval && window.store->removedByLimit() == 0 && window.store->recordingCount() == 2);
    CHECK(there(first(), "1.wav") && there(first(), "2.wav"));
    CHECK(other.ends() == 0);
    window.pass_until([&]() { return window.store->removedByLimit() == 3; });
}

/* What is left unfinished is no recording any more once another program has the folder, nor for a delete on its way. */
void
case_taken_before_a_delete() {
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    Second other("record", "other");
    share();
    Window window;
    window.store->setFolderLookForTest(3600000);
    const RecordingStore& store = *window.store;
    CHECK(store.unfinishedCount() == 1);
    other.acts();
    window.pass();
    CHECK(store.unfinishedCount() == 1); /* nobody looked */
    CHECK(window.store->deleteUnfinished());
    window.pass();
    CHECK(there(first(), kTemp) && store.unfinishedCount() == 0);
    CHECK(store.deletesSkipped() == 1 && store.deletesWaiting() == 0);
    window.store->setFolderLookForTest(0);
    CHECK(other.ends() == 0);
    window.pass_until([&]() { return store.unfinishedCount() == 1 && store.recordingCount() == 1; });
}

/* One program at a time applies the limit: this window not while another has the right to it, and no other while this
 * window is open. */
void
case_one_applies_the_limit() {
    make(first());
    record(first(), "1", kMb, kOld);
    record(first(), "2", kMb, kOld - 1);
    record(first(), "3", kMb, kOld - 2);
    Second holder("hold-tidy-lock", "holder");
    Second beside("tidy", "beside");
    Second after("tidy", "after");
    share();
    holder.acts();
    auto window = std::make_unique<Window>(2);
    window->pass();
    CHECK(window->store->removedByLimit() == 0 && there(first(), "1.wav"));
    CHECK(holder.ends() == 0);
    window->pass_until([&]() { return window->store->removedByLimit() == 2; });
    CHECK(there(first(), "3.wav") && !is_free(in(root(), "tidy.lock")));

    record(first(), "4", kMb, kOld);
    beside.acts();
    CHECK(beside.ends() == DSD_APP_TIDY_SKIPPED * 10);
    CHECK(there(first(), "3.wav") && there(first(), "4.wav"));
    window->store->setLimitMb(0);
    window.reset();
    after.acts();
    CHECK(after.ends() == DSD_APP_TIDY_DONE * 10 + 2);
}

/* A call that another program is still to send is not deleted under its hands: the user's delete waits, whatever else
 * is read meanwhile, until that program has given the folder back. */
void
case_delete_waits_for_an_upload() {
    make(first());
    record(first(), "1", 1000, kYoung, true);
    record(first(), "2", 1000, kYoung);
    Second other("record", "other");
    share();
    Window window;
    const RecordingStore& store = *window.store;
    other.acts();
    CHECK(window.store->deleteAll());
    window.pass();
    CHECK(there(first(), "1.wav") && !there(first(), "2.wav") && store.deletesWaiting() == 1);
    CHECK(!store.deleting()); /* closing the window waits for no other program */
    make(second_folder());
    record(second_folder(), "3", 1000, kYoung);
    window.pass();
    CHECK(store.recordingCount() == 2 && store.deletesWaiting() == 1 && store.deletesCancelled() == 0);
    CHECK(there(first(), "1.wav"));
    CHECK(other.ends() == 0);
    window.pass_until([]() { return !there(first(), "1.wav"); });
    CHECK(store.deletesWaiting() == 0 && store.deletesCancelled() == 0 && store.deletesSkipped() == 0);
    CHECK(there(first(), "late.wav") && there(second_folder(), "3.wav"));
}

/* A folder that another program took since the last look: what stays in it is known before the limit chooses, or what
 * is in other folders would go for its sake. */
void
case_asked_before_the_count() {
    make(first());
    record(first(), "young", kMb, kYoung);
    make(second_folder());
    record(second_folder(), "old", kMb / 2, kOld);
    Second other("record", "other");
    share();
    Window window;
    window.store->setFolderLookForTest(3600000);
    other.acts();
    window.store->setLimitMb(1);
    window.pass();
    CHECK(window.store->removedByLimit() == 0 && there(second_folder(), "old.wav") && there(first(), "young.wav"));
    CHECK(other.ends() == 0);
}

/* A folder that is given back right before a removal in it: the oldest there may go now, so another one would. */
void
case_given_back_before_a_removal() {
    make(first());
    record(first(), "upload", kMb / 10 * 8, kOld + 100, true);
    record(first(), "newer", kMb / 10 * 3, kOld);
    Second other("record", "other");
    share();
    other.acts();
    std::atomic<int> asked{0}; /* longer than the window, whose last pass asks too */
    Window window(1, false);
    window.store->setNamedFiles([&](QStringList*) {
        if (++asked == kBeforeARemoval) {
            CHECK(other.ends() == 0); /* and leaves 1 MB, the oldest of all */
        }
        return true;
    });
    window.start();
    window.pass_until([&]() { return window.store->removedByLimit() >= 2; });
    CHECK(!there(first(), "late.wav") && !there(first(), "upload.wav") && there(first(), "newer.wav"));
}

/* What a program that was killed in its first call leaves, in a folder that is new, is under the limit as well. */
void
case_limit_for_new_folders() {
    make(second_folder());
    record(second_folder(), "old", kMb / 2, kOld);
    Second other("record", "other");
    share();
    Window window(1);
    CHECK(window.store->removedByLimit() == 0);
    write(in(second_folder(), "folder.json"), R"({"kind":"saved","name":"Site B","uid":"other"})");
    other.acts();
    other.is_killed();
    CHECK(there(first(), "TEMP_20260921_010203_00000000000000BB_1.wav"));
    window.pass_until([&]() { return window.store->removedByLimit() == 2; });
}

/* The drive goes between the look at the root and the one at a folder: nothing is taken from the list for that. */
int
case_root_gone_before_a_look() {
#ifdef Q_OS_WIN
    return host_not_checked("a folder with an open file in it cannot be renamed");
#else
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    share();
    std::atomic<bool> goes{true}; /* longer than the window, whose last pass looks too */
    Window window;
    const RecordingStore& store = *window.store;
    CHECK(store.unfinishedCount() == 1);
    window.store->setRootLookHookForTest([&goes](const QString& path) {
        if (goes.exchange(false)) {
            CHECK(QFile::rename(path, place(QStringLiteral("away"))));
        }
    });
    CHECK(window.store->deleteUnfinished());
    window.pass();
    CHECK(!goes && store.unfinishedCount() == 1 && store.deletesSkipped() == 0 && store.deletesWaiting() == 1);
    CHECK(QFile::rename(place(QStringLiteral("away")), root()));
    window.pass_until([&]() { return store.available() && store.deletesWaiting() == 0; });
    CHECK(there(first(), kTemp) && store.unfinishedCount() == 1);
    return 0;
#endif
}

/* The journal's file cannot be told for now: it is read again, not read on, and never rewritten. */
void
case_untold_journal() {
    for (const bool compares : {false, true}) {
        host_remove(platform_path(root()).constData());
        make(first());
        add_dead_lines(first());
        record(first(), "1", 1000, kYoung);
        if (!dsd_managed_is_shared()) {
            share();
        }
        const auto untold = [compares](const char* end) {
            compares ? tidy_host_other_kind(end) : tidy_host_fail_object(end, EIO);
        };
        Window window(0, false);
        window.store->hostSessionReport(true, true, true); /* a session: nothing is rewritten yet */
        window.start();
        CHECK(window.store->recordingCount() == 1);
        /* As another window leaves it, and grown past what was read. */
        const qsizetype before = bytes_of(journal_of(first())).size();
        write(journal_of(first()), QByteArray());
        record(first(), "2", 1000, kYoung);
        record(first(), "1", 1000, kYoung);
        while (bytes_of(journal_of(first())).size() <= before) {
            write(journal_of(first()), line_of(QStringLiteral("gone"), QStringLiteral("gone.wav"), 1),
                  QIODevice::Append);
        }
        untold("recordings.jsonl");
        window.pass();
        CHECK(window.store->recordingCount() == 2);
        window.store->hostSessionReport(true, false, false);
        window.pass();
        CHECK(window.store->compactionsForTest() == 0 && bytes_of(journal_of(first())).contains("gone.wav"));
        untold(nullptr);
        window.store->hostSessionReport(true, true, true);
        window.store->hostSessionReport(true, false, false); /* the end of a session has the journals looked at */
        window.pass();
        CHECK(window.store->compactionsForTest() == 1 && window.store->recordingCount() == 2);
    }
}

/* A root that is not there gives no right to apply the limit in it; that comes with the root. */
void
case_right_to_a_missing_root() {
    share();
    {
        dsd_qt::RecordingTidyLock right;
        CHECK(!right.take(root()));
        CHECK(QDir().mkpath(root()) && right.take(root()) && right.take(root()));
        CHECK(!is_free(in(root(), "tidy.lock")));
    }
    host_remove(platform_path(root()).constData());
    Window window(1);
    make(second_folder());
    record(second_folder(), "1", 2 * kMb, kOld);
    window.pass_until([&]() { return window.store->removedByLimit() == 1; });
    window.store.reset();

    /* It keeps the limit from no other root: neither one that nothing was recorded in yet, nor one whose drive is away. */
    for (const QString& other : {place(QStringLiteral("not made")), place(QStringLiteral("no drive/recordings"))}) {
        record(second_folder(), "2", 2 * kMb, kOld);
        Window both(1, false);
        both.store->setRoots({other, root()});
        both.start();
        both.pass_until([&]() { return both.store->removedByLimit() == 1; });
        CHECK(!QFileInfo::exists(other));
    }
}

/* Nor does one that is another program's to tidy, when all it has cannot be read and is in no count. */
void
case_root_without_a_count() {
    const QString other = place(QStringLiteral("other root"));
    const QString theirs = other + QStringLiteral("/Site B (b)");
    make(theirs);
    /* A name that no file system takes. */
    write(journal_of(theirs), line_of(QStringLiteral("x"), QString(300, QLatin1Char('x')) + QStringLiteral(".wav"), 1));
    make(first());
    record(first(), "1", 2 * kMb, kOld);
    share();
    dsd_file_lock* tidy = nullptr;
    CHECK(dsd_file_lock_take(platform_path(in(other, "tidy.lock")).constData(), 0, 0U, &tidy) == DSD_FILE_LOCK_OK);
    {
        Window window(1, false);
        window.store->setRoots({other, root()});
        window.start();
        window.pass_until([&]() { return window.store->removedByLimit() == 1; });
        CHECK(window.store->recordingCount() == 0);
    }
    dsd_file_lock_release(tidy);
}

/* A journal with @p lines in the place of the one in @p folder: another file. */
void
replace_journal(const QString& folder, const QByteArray& lines) {
    write(in(folder, "new"), lines);
    CHECK(QFile::remove(journal_of(folder)) && QFile::rename(in(folder, "new"), journal_of(folder)));
}

/* Another program has the folder, and that comes out as the folder is read again, not by a look: a delete on its way is
 * told as not done all the same. */
void
case_delete_ended_by_a_read() {
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    record(first(), "1", 1000, kYoung);
    Second other("record", "other");
    share();
    Window window;
    const RecordingStore& store = *window.store;
    window.store->setFolderLookForTest(3600000);
    CHECK(store.unfinishedCount() == 1);
    other.acts();
    replace_journal(first(), bytes_of(journal_of(first())));
    CHECK(window.store->deleteUnfinished());
    window.pass();
    CHECK(there(first(), kTemp) && store.unfinishedCount() == 0 && store.recordingCount() == 1);
    CHECK(store.deletesSkipped() == 1 && store.deletesWaiting() == 0);
    CHECK(other.ends() == 0);
}

/* Unfinished files are under the limit whatever had their folder read. */
void
case_limit_for_a_read() {
    make(first());
    record(first(), "1", kMb / 2, kOld);
    share();
    Window window(1);
    window.store->setFolderLookForTest(3600000);
    put(in(first(), kTemp), 2 * kMb, kYoung);
    replace_journal(first(), bytes_of(journal_of(first())).replace("1.wav", "0.wav")); /* and publishes nothing */
    window.pass_until([&]() { return window.store->removedByLimit() == 1; });
    CHECK(!there(first(), kTemp));
}

/* A folder that another program has as often as it is read, and not when it is asked who has it: it is read again once
 * for that, and then waits for the next look, instead of one pass right after the other. */
void
case_restless_folder() {
    make(first());
    record(first(), "1", 2 * kMb, kYoung);
    share();
    dsd_file_lock* theirs = nullptr; /* a lock taken past this program's holds is another program's */
    std::atomic<int> reads{0};
    std::atomic<bool> restless{true};
    Window window(1, false);
    window.store->setFolderLookForTest(3600000);
    window.store->setFolderLoadHookForTest([&](const QString&) {
        reads++;
        if (restless) {
            const QByteArray path = platform_path(in(first(), "recordings.lock"));
            CHECK(dsd_file_lock_take(path.constData(), 0, 0U, &theirs) == DSD_FILE_LOCK_OK);
        }
    });
    window.store->setJournalReadHookForTest([&](const QString&) {
        dsd_file_lock_release(theirs);
        theirs = nullptr;
    });
    window.store->start();
    const uint64_t began = dsd_realtime_mono_ms();
    await([&]() { return reads > 10 || dsd_realtime_mono_ms() - began > 1000; });
    CHECK(reads == 2 && window.store->removedByLimit() == 0);
    restless = false;
    window.store->setFolderLookForTest(0);
    window.pass_until([&]() { return window.store->removedByLimit() == 1; });
}

/* The end of the store takes no longer than it may, also when it comes among many files. */
void
case_no_time_left() {
    make(first());
    for (int i = 0; i < 20; ++i) {
        record(first(), QByteArray::number(i).constData(), kMb / 10, kOld);
    }
    share();
    std::atomic<int> checked{0};
    Window window(0);
    RecordingStore* const store = window.store.get();
    store->setEntryCheckHookForTest([&checked, store](const QString&) {
        checked++;
        store->waitForPassCountForTest(std::numeric_limits<quint64>::max()); /* until the end has begun */
        store->endTimeForTest();
    });
    store->setLimitMb(1);
    window.store.reset();
    CHECK(checked == 1 && there(first(), "0.wav") && there(first(), "19.wav"));
}

/* As it closes the window applies the limit once more, to what the last session recorded, and only then lets go. */
void
case_last_pass() {
    make(first());
    share();
    for (const bool in_time : {true, false}) {
        Window window(1);
        CHECK(window.begin() == first());
        RecordingHold hold = window.store->takeSessionHold();
        window.pass();
        /* From here on nothing asks for a pass but the end. */
        record(first(), "1", kMb, kOld);
        record(first(), "2", kMb, kYoung, true);
        std::atomic<int> held{0};
        window.store->setRemoveForTest([&held](const QString& path, QString* error) {
            held += is_free(in(root(), "tidy.lock")) || is_free(in(first(), "recordings.lock")) ? 0 : 1;
            *error = QString();
            return QFile::remove(path);
        });
        window.store->setLastPassForTest(in_time ? DSD_TEST_TURN_LIMIT_MS : 0);
        window.store.reset();
        CHECK(there(first(), "1.wav") != in_time && there(first(), "2.wav") != in_time);
        CHECK(held == (in_time ? 2 : 0));
        CHECK(is_free(in(root(), "tidy.lock")) && !is_free(in(first(), "recordings.lock")));
        hold.reset();
        CHECK(is_free(in(first(), "recordings.lock")));
    }
    /* A session that ends just before gives its folder back in time for its journal. */
    Window window;
    CHECK(window.begin() == first());
    RecordingHold hold = window.store->takeSessionHold();
    add_dead_lines(first());
    hold.reset();
    window.store.reset();
    CHECK(bytes_of(journal_of(first())).count('\n') == 2 && is_free(in(first(), "recordings.lock")));
}

/* ---- The hold of a start ---- */

void
case_starts() {
    CHECK(QDir().mkpath(root()));
    share();
    auto window = std::make_unique<Window>();
    const auto freed = [](const QString& folder) { await([&]() { return is_free(in(folder, "recordings.lock")); }); };
    /* Not taken by the start: the store gives it back when that did not happen, and at the next one. */
    CHECK(window->begin() == first() && !is_free(in(first(), "recordings.lock")));
    window->store->endSession();
    freed(first());
    CHECK(window->begin() == first() && window->begin() == first());
    /* Taken: neither gives it back. Of two starts each gives back its own. */
    RecordingHold one = window->store->takeSessionHold();
    CHECK(window->store->takeSessionHold() == nullptr);
    window->store->endSession();
    CHECK(window->begin() == second_folder());
    RecordingHold two = window->store->takeSessionHold();
    one.reset();
    freed(first());
    CHECK(!is_free(in(second_folder(), "recordings.lock")));
    CHECK(window->begin() == first());
    one = window->store->takeSessionHold();
    two.reset();
    freed(second_folder());
    CHECK(!is_free(in(first(), "recordings.lock")));
    /* A session can outlive the store. */
    window.reset();
    CHECK(!is_free(in(first(), "recordings.lock")));
    one.reset();
    CHECK(is_free(in(first(), "recordings.lock")));
}

/* A disk that does not answer: the start goes on without a folder, nothing else waits, and the folder that came too
 * late is given back. */
std::mutex g_disk_mutex;
std::condition_variable g_disk_answers;
bool g_disk_waits = false;

void
wait_for_disk() {
    std::unique_lock<std::mutex> lock(g_disk_mutex);
    CHECK(g_disk_answers.wait_for(lock, std::chrono::milliseconds(DSD_TEST_TURN_LIMIT_MS),
                                  []() { return !g_disk_waits; }));
}

void
case_slow_disk() {
    make(first());
    record(first(), "1", 1000, kYoung);
    share();
    Window window;
    g_disk_waits = true;
    host_before_lock(wait_for_disk);
    CHECK(window.begin().isEmpty() && window.store->takeSessionHold() == nullptr);
    CHECK(window.store->recordingCount() == 1 && !window.store->deleting());
    CHECK(window.store->recordingsForFragments({dsd_qt::call_history_fragment_key(kRing, 0, 0)}).size() == 1);
    {
        const std::lock_guard<std::mutex> lock(g_disk_mutex);
        g_disk_waits = false;
    }
    g_disk_answers.notify_all();
    window.pass_until([]() { return who_has(first()) == DSD_APP_RECORDING_LOCKED; });
    CHECK(window.begin() == first());
}

/* An answer that came too late is given back before the next start is answered, which was asked for meanwhile. */
void
case_late_answer() {
    make(first());
    dsd_qt::RecordingLocks locks([](const QString&) {});
    const auto take = [&locks]() {
        return locks.take(root(), QStringLiteral("saved"), QLatin1String(kUid), QStringLiteral("Site A"));
    };
    g_disk_waits = true;
    CHECK(locks
              .ask(
                  [&take]() {
                      wait_for_disk();
                      return take();
                  },
                  0)
              .folder.isEmpty());
    QString second;
    std::atomic<bool> answered{false};
    CHECK(locks
              .ask(
                  [&]() {
                      dsd_qt::RecordingLocks::Start start = take();
                      second = start.folder;
                      answered = true;
                      return start;
                  },
                  0)
              .folder.isEmpty());
    {
        const std::lock_guard<std::mutex> lock(g_disk_mutex);
        g_disk_waits = false;
    }
    g_disk_answers.notify_all();
    await([&answered]() { return answered.load(); });
    locks.stop();
    CHECK(second == first() && is_free(in(first(), "recordings.lock")));
}

/* ---- Locks that do not work ---- */

/* Nobody can tell who records: journals and unfinished files are left alone, and only this window applies the limit. */
void
case_no_locks() {
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    record(first(), "old", kMb, kOld);
    record(first(), "upload", kMb, kOld, true);
    record(first(), "young", kMb, kYoung);
    add_dead_lines(first());
    share();
    host_fail_locks(ENOTSUP);
    const QByteArray journal = bytes_of(journal_of(first()));
    Window window(1);
    const RecordingStore& store = *window.store;
    CHECK(store.unfinishedCount() == 0 && store.recordingCount() == 1 && store.removedByLimit() == 2);
    CHECK(there(first(), kTemp) && there(first(), "young.wav"));
    CHECK(window.begin() == first());
    const RecordingHold hold = window.store->takeSessionHold();
    CHECK(window.begin() == second_folder());
    window.store->endSession();
    record(first(), "uploaded", 2 * kMb, kOld, true);
    window.pass_until([&]() { return store.removedByLimit() == 3; });
    CHECK(!there(first(), "uploaded.wav") && there(first(), "young.wav"));
    CHECK(store.compactionsForTest() == 0 && bytes_of(journal_of(first())).startsWith(journal));
}

/* A lock that fails: as if another program had what it stands for. */
void
case_broken_locks() {
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    record(first(), "old", kMb, kOld);
    record(first(), "old2", kMb, kOld);
    add_dead_lines(first());
    share();
    host_fail_locks(EIO);
    Window window(1);
    const RecordingStore& store = *window.store;
    CHECK(store.unfinishedCount() == 0 && store.recordingCount() == 2);
    CHECK(store.removedByLimit() == 0 && store.compactionsForTest() == 0);
    CHECK(window.begin().isEmpty());
    CHECK(window.store->deleteAll());
    window.pass();
    CHECK(store.recordingCount() == 0 && there(first(), kTemp));
}

/* ---- Two windows ---- */

/* A journal that another window has rewritten is read again, also when it has grown past what was read. */
void
case_two_windows() {
    make(first());
    add_dead_lines(first());
    record(first(), "1", 1000, kYoung);
    const SecondWindow other("window", "other");
    share();
    Window window(0, false);
    window.store->hostSessionReport(true, true, true); /* a session: this one rewrites nothing */
    window.start();
    CHECK(window.store->recordingCount() == 1);
    const qsizetype before = bytes_of(journal_of(first())).size();
    other.acts();
    CHECK(bytes_of(journal_of(first())).count('\n') == 1);
    record(first(), "2", 1000, kYoung);
    while (bytes_of(journal_of(first())).size() <= before) {
        write(journal_of(first()), line_of(QStringLiteral("gone"), QStringLiteral("gone.wav"), 1), QIODevice::Append);
    }
    window.pass();
    CHECK(window.store->recordingCount() == 2);
    CHECK(other.ends() == 1);
}

/* A window that knows no locks reads what this one has written. */
void
case_old_window() {
    make(first());
    record(first(), "1", 1000, kYoung);
    record(first(), "2", 1000, kYoung);
    add_dead_lines(first());
    const SecondWindow old("old-window", "old");
    share();
    {
        const Window window;
        CHECK(window.store->recordingCount() == 2 && window.store->compactionsForTest() == 1);
    }
    old.acts();
    CHECK(old.ends() == 2);
}

/* ---- Names ---- */

/* An owner's recordings go into an export under the name of the owner's first folder. */
void
case_export_names() {
    make(first());
    make(second_folder());
    record(first(), "1", 10, 50, false, 0, 1);
    record(second_folder(), "1", 20, 40, false, 0, 2);
    record(second_folder(), "1 (2)", 30, 30, false, 0, 3);
    record(second_folder(), "2", 40, 20, false, 0, 4);
    share();
    Window window;
    const QString before = QStringLiteral("Site A (0a0b0c0d)/");
    const QVariantMap all = window.store->selectForExport(QString(), QStringLiteral("all"));
    window.store->releaseSelection(all.value(QStringLiteral("selection")).toInt());
    /* Oldest first; "1 (2).wav" is taken by the time its own file comes to it. */
    const QStringList names = all.value(QStringLiteral("names")).toStringList();
    CHECK(names.size() == 4 && names.at(0) == before + QStringLiteral("1.wav"));
    CHECK(names.at(3) == before + QStringLiteral("2.wav"));
    const QStringList middle = names.mid(1, 2);
    CHECK(middle.contains(before + QStringLiteral("1 (2).wav")));
    CHECK(middle.contains(before + QStringLiteral("1 (3).wav"))
          || middle.contains(before + QStringLiteral("1 (2) (2).wav")));

    /* History lists them newest first, and by the same names. */
    QList<QStringList> rows;
    for (const int row : {4, 3, 2, 1}) {
        rows.append(QStringList(dsd_qt::call_history_fragment_key(kRing, 0, static_cast<qulonglong>(row))));
    }
    const QList<QStringList> listed = window.store->recordingEntryNames(rows);
    for (int i = 0; i < 4; ++i) {
        CHECK(listed.at(i) == QStringList(names.at(3 - i)));
    }
    /* One alone meets nobody. */
    CHECK(window.store->recordingEntryNames({rows.at(2)}).first() == QStringList(before + QStringLiteral("1.wav")));
}

/* Two names that differ in how an accent is written are one where the zip is unpacked on macOS. */
void
case_accented_names() {
    const QStringList files = {QStringLiteral("Zo\u00EB.wav"), QStringLiteral("Zoe\u0308.wav")};
    const QStringList folders = {first(), second_folder()};
    for (int i = 0; i < 2; ++i) {
        make(folders.at(i));
        put(folders.at(i) + QLatin1Char('/') + files.at(i), 10, kYoung);
        write(journal_of(folders.at(i)), line_of(QString::number(i), files.at(i), 100 + i));
    }
    share();
    Window window;
    const QVariantMap all = window.store->selectForExport(QString(), QStringLiteral("all"));
    window.store->releaseSelection(all.value(QStringLiteral("selection")).toInt());
    const QStringList names = all.value(QStringLiteral("names")).toStringList();
    CHECK(names.size() == 2 && !names.at(0).contains(QStringLiteral("(2)")));
    CHECK(names.at(1).endsWith(QStringLiteral(" (2).wav")));
}

/* A journal cannot have the store take the files that the programs keep for recordings, nor one being recorded. */
void
case_journal_names() {
    make(first());
    record(first(), "1", 10, kYoung);
    put(in(first(), "recordings.lock"), 0, kOld);
    put(in(first(), kTemp), 1000, kOld);
    QByteArray lines;
    for (const char* const name : {"recordings.lock", "folder.json", "recordings.jsonl", kTemp}) {
        lines += line_of(QLatin1String(name), QLatin1String(name), 1);
    }
    write(journal_of(first()), lines, QIODevice::Append);
    share();
    Window window;
    CHECK(window.store->recordingCount() == 1 && window.store->unfinishedCount() == 1);
    CHECK(window.store->deleteAll());
    window.pass();
    CHECK(there(first(), "recordings.lock") && there(first(), "folder.json") && there(first(), "recordings.jsonl"));
}

/* ---- The rest ---- */

/* The root goes with its drive, and another folder is at its place: the right to the limit was in the one that went. */
int
case_other_root() {
#ifdef Q_OS_WIN
    return host_not_checked("a folder with an open file in it cannot be renamed");
#else
    make(first());
    record(first(), "1", kMb, kOld);
    Second holder("hold-tidy-lock", "holder");
    share();
    Window window(1);
    CHECK(!is_free(in(root(), "tidy.lock")));
    CHECK(QFile::rename(root(), place(QStringLiteral("away"))));
    window.pass();
    CHECK(window.store->recordingCount() == 1); /* away, not gone */
    make(first());
    record(first(), "2", kMb, kOld);
    record(first(), "3", kMb, kOld);
    holder.acts();
    window.pass();
    window.pass();
    CHECK(window.store->removedByLimit() == 0 && window.store->recordingCount() == 2);
    CHECK(holder.ends() == 0);
    window.pass_until([&]() { return window.store->removedByLimit() == 2; });
    return 0;
#endif
}

/* A program that does not share its files makes no lock and asks for none. */
void
case_not_shared() {
    make(first());
    put(in(first(), kTemp), 1000, kOld);
    record(first(), "1", kMb, kYoung, true);
    record(first(), "2", kMb, kYoung);
    add_dead_lines(first());
    Second other("record", "other");
    other.acts();
    Window window;
    CHECK(window.store->unfinishedCount() == 2 && window.store->compactionsForTest() == 1);
    window.store->setLimitMb(2);
    window.pass();
    CHECK(window.store->removedByLimit() == 3 && window.store->unfinishedCount() == 1);
    CHECK(window.begin() == first() && window.store->takeSessionHold() == nullptr);
    CHECK(!there(root(), "tidy.lock"));
    CHECK(other.ends() == 0);
}

template <void (*Run)()>
int
passed() {
    Run();
    return 0;
}

struct Named {
    const char* name;
    int (*run)();
};

const Named kCases[] = {
    {"two_sessions", passed<case_two_sessions>},
    {"killed", passed<case_killed>},
    {"killed_between_looks", passed<case_killed_between_looks>},
    {"new_folders", passed<case_new_folders>},
    {"limit_elsewhere", passed<case_limit_elsewhere>},
    {"taken_before_a_removal", passed<case_taken_before_a_removal>},
    {"taken_before_a_delete", passed<case_taken_before_a_delete>},
    {"one_applies_the_limit", passed<case_one_applies_the_limit>},
    {"delete_waits_for_an_upload", passed<case_delete_waits_for_an_upload>},
    {"asked_before_the_count", passed<case_asked_before_the_count>},
    {"given_back_before_a_removal", passed<case_given_back_before_a_removal>},
    {"limit_for_new_folders", passed<case_limit_for_new_folders>},
    {"root_gone_before_a_look", case_root_gone_before_a_look},
    {"untold_journal", passed<case_untold_journal>},
    {"right_to_a_missing_root", passed<case_right_to_a_missing_root>},
    {"root_without_a_count", passed<case_root_without_a_count>},
    {"delete_ended_by_a_read", passed<case_delete_ended_by_a_read>},
    {"limit_for_a_read", passed<case_limit_for_a_read>},
    {"restless_folder", passed<case_restless_folder>},
    {"late_answer", passed<case_late_answer>},
    {"no_time_left", passed<case_no_time_left>},
    {"accented_names", passed<case_accented_names>},
    {"last_pass", passed<case_last_pass>},
    {"starts", passed<case_starts>},
    {"slow_disk", passed<case_slow_disk>},
    {"no_locks", passed<case_no_locks>},
    {"broken_locks", passed<case_broken_locks>},
    {"two_windows", passed<case_two_windows>},
    {"old_window", passed<case_old_window>},
    {"export_names", passed<case_export_names>},
    {"journal_names", passed<case_journal_names>},
    {"other_root", case_other_root},
    {"not_shared", passed<case_not_shared>},
};

const Named kParts[] = {
    {"record", part_record}, {"hold-tidy-lock", part_hold_tidy_lock}, {"tidy", part_tidy},
    {"window", part_window}, {"old-window", part_old_window},
};

int
run(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--second") == 0) {
        host_in(argv[3]);
        g_word = argv[4];
        for (const Named& part : kParts) {
            if (std::strcmp(argv[2], part.name) == 0) {
                return part.run();
            }
        }
        return 99;
    }
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            host_make();
            const int rc = host_has_locks() ? test.run() : host_not_checked("locks: this file system has none");
            host_fail_locks(0);
            tidy_host_leave(platform_path(place(QStringLiteral("config"))).constData());
            host_remove(host_dir());
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

} // namespace

int
main(int argc, char** argv) {
    return run(argc, argv);
}
