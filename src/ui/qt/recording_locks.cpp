// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "recording_locks.h"

#include <QByteArray>
#include <QFile>
#include <QSet>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <utility>

#include "platform_path.h"

namespace dsd_qt {

namespace {

/* A native path as text, as platform_path() took it there. */
QString
from_platform_path(const char* path) {
#ifdef Q_OS_WIN
    return QString::fromUtf8(path);
#else
    return QFile::decodeName(path);
#endif
}

} // namespace

/* What the thread, the holds and the looks share. The holds outlive the store: they go with their sessions. */
struct RecordingLocks::State {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    std::function<void(const QString&)> givenBack;
    /* The folders of sessions that have them without a lock. */
    QSet<QString> unlocked;
    /* Whose turn it is to ask for a folder or to give one back; nobody takes another mutex and then waits for it. */
    std::mutex turn;
    /* Of the thread, which goes first. */
    std::atomic<int> waiting{0};
    std::atomic<std::thread::id> runner{};
    bool stopped = false; // with the mutex

    std::unique_lock<std::mutex>
    takeTurn() {
        waiting++;
        std::unique_lock<std::mutex> mine(turn);
        waiting--;
        return mine;
    }

    /* False once the thread has been told to stop. */
    bool
    post(std::function<void()> job) {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            if (stopped) {
                return false;
            }
            jobs.push_back(std::move(job));
        }
        wake.notify_all();
        return true;
    }

    void
    run() {
        runner = std::this_thread::get_id();
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            wake.wait(lock, [this]() { return stopped || !jobs.empty(); });
            if (jobs.empty()) {
                runner = std::thread::id(); // another thread can get this one's
                return;
            }
            std::function<void()> job = std::move(jobs.front());
            jobs.pop_front();
            lock.unlock();
            job();
            job = nullptr; // what it held goes here, not with the mutex held
            lock.lock();
        }
    }

    void
    giveBack(dsd_app_recording_hold* hold, const QString& folder) {
        const std::unique_lock<std::mutex> mine = takeTurn();
        dsd_app_recording_hold_release(&hold);
        const std::lock_guard<std::mutex> lock(mutex);
        unlocked.remove(folder);
    }
};

/* A session's folder, given back when the last copy of its RecordingHold goes. */
class RecordingLocks::Hold {
  public:
    Hold(std::shared_ptr<State> state, dsd_app_recording_hold* hold, QString folder)
        : m_state(std::move(state)), m_hold(hold), m_folder(std::move(folder)) {}

    ~Hold() {
        // On the thread itself it is an answer that came too late: given back at once, before the next start is
        // answered.
        if (std::this_thread::get_id() == m_state->runner.load()) {
            m_state->giveBack(m_hold, m_folder);
            m_state->givenBack(m_folder);
            return;
        }
        const bool posted = m_state->post([state = m_state, hold = m_hold, folder = m_folder]() {
            state->giveBack(hold, folder);
            state->givenBack(folder);
        });
        if (!posted) {
            m_state->giveBack(m_hold, m_folder);
        }
    }

    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;

  private:
    const std::shared_ptr<State> m_state;
    dsd_app_recording_hold* const m_hold;
    const QString m_folder;
};

RecordingLocks::RecordingLocks(std::function<void(const QString& folder)> givenBack)
    : m_state(std::make_shared<State>()) {
    m_state->givenBack = std::move(givenBack);
    m_thread = std::thread([state = m_state]() { state->run(); });
}

RecordingLocks::~RecordingLocks() { stop(); }

void
RecordingLocks::stop() {
    {
        const std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->stopped = true;
    }
    m_state->wake.notify_all();
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

RecordingLocks::Start
RecordingLocks::ask(std::function<Start()> find, int waitMs) {
    struct Answer {
        std::mutex mutex;
        std::condition_variable given;
        Start start;
        bool done = false;
    };

    const auto answer = std::make_shared<Answer>();
    const bool posted = m_state->post([answer, find = std::move(find)]() {
        Start start = find();
        {
            const std::lock_guard<std::mutex> lock(answer->mutex);
            answer->start = std::move(start);
            answer->done = true;
        }
        answer->given.notify_all();
    });
    std::unique_lock<std::mutex> lock(answer->mutex);
    if (!posted || !answer->given.wait_for(lock, std::chrono::milliseconds(waitMs), [&]() { return answer->done; })) {
        return {}; // the job has the only answer left then, which goes with it, and the hold too
    }
    return std::move(answer->start);
}

RecordingLocks::Start
RecordingLocks::take(const QString& root, const QString& kind, const QString& uid, const QString& name) {
    dsd_app_recording_hold* hold = nullptr;
    Start start;
    {
        const std::unique_lock<std::mutex> mine = m_state->takeTurn();
        const dsd_app_recording_answer answer =
            dsd_app_recording_folder(platform_path(root).constData(), kind.toUtf8().constData(),
                                     uid.toUtf8().constData(), name.toUtf8().constData(), &hold);
        if (hold == nullptr) {
            return start;
        }
        start.folder = from_platform_path(dsd_app_recording_hold_path(hold));
        if (answer == DSD_APP_RECORDING_UNLOCKED) {
            // In the same turn: a look finds the folder busy from here on, and not why.
            start.use = RecordingUse::Unknown;
            const std::lock_guard<std::mutex> lock(m_state->mutex);
            m_state->unlocked.insert(start.folder);
        }
    }
    start.hold = std::make_shared<Hold>(m_state, hold, start.folder);
    return start;
}

RecordingLook::RecordingLook(const RecordingLocks& locks, const QString& folder) {
    RecordingLocks::State& state = *locks.m_state;
    while (state.waiting.load() > 0) {
        std::this_thread::yield(); // the mutex is not fair, and a start waits in the interface
    }
    m_turn = std::unique_lock<std::mutex>(state.turn);
    const QByteArray path = platform_path(folder);
    switch (dsd_app_recording_folder_hold(path.constData(), &m_hold)) {
        case DSD_APP_RECORDING_LOCKED: m_use = RecordingUse::Held; break;
        case DSD_APP_RECORDING_UNLOCKED: m_use = RecordingUse::Unknown; break;
        case DSD_APP_RECORDING_BUSY: {
            const std::lock_guard<std::mutex> lock(state.mutex);
            m_use = state.unlocked.contains(folder) ? RecordingUse::Unknown : RecordingUse::Theirs;
            break;
        }
        default: break; // the lock failed, or the folder cannot be looked at: as if somebody else had it
    }
    // One of our own sessions can have it: it is held beside that then, and stays held if the session ends meanwhile.
    if (m_use == RecordingUse::Theirs
        && dsd_app_recording_folder_share(path.constData(), &m_hold) == DSD_APP_RECORDING_LOCKED) {
        m_use = RecordingUse::Ours;
    }
}

RecordingLook::~RecordingLook() { dsd_app_recording_hold_release(&m_hold); }

RecordingTidyLock::~RecordingTidyLock() { release(); }

void
RecordingTidyLock::release() {
    dsd_file_lock_release(m_lock);
    m_lock = nullptr;
}

bool
RecordingTidyLock::take(const QString& root) {
    const QByteArray path = platform_path(root);
    dsd_file_object_t now{};
    if (dsd_path_object(path.constData(), &now) != 0) {
        release();
        return false;
    }
    if (m_lock != nullptr && dsd_file_object_same(&now, &m_root) == 1) {
        return true;
    }
    release();
    m_root = now;
    switch (dsd_app_recording_tidy_lock(path.constData(), &m_lock)) {
        case DSD_FILE_LOCK_OK: break;
        case DSD_FILE_LOCK_UNSUPPORTED: return true;
        case DSD_FILE_LOCK_BUSY:
        case DSD_FILE_LOCK_FAILED:
        default: return false;
    }
    // Taken in the folder that was looked at, or in another one that has come since: the next pass tries again then.
    if (dsd_path_object(path.constData(), &now) == 0 && dsd_file_object_same(&now, &m_root) == 1) {
        return true;
    }
    release();
    return false;
}

} // namespace dsd_qt
