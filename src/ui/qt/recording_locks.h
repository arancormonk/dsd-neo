// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The locks of the call recording store (recording_store.h) while the programs share their files
 * (<dsd-neo/core/managed_share.h>): each session's folder, a look at a folder, and the right to apply the storage
 * limit.
 *
 * The folders and their locks are those of <dsd-neo/app_control/recording_folder.h>. A thread of its own asks for a
 * session's folder and gives it back, so that a disk that does not answer holds up neither the interface nor a session.
 * The store's worker looks at folders. One turn orders the two: a look of this program never makes a start of its take
 * another folder. A look at the folder of a session of this program holds it beside that session.
 */

#ifndef DSD_NEO_SRC_UI_QT_RECORDING_LOCKS_H_
#define DSD_NEO_SRC_UI_QT_RECORDING_LOCKS_H_

#include <QString>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include "recording_sessions.h"

namespace dsd_qt {

/** @brief Who records into a folder, as far as it is known. */
enum class RecordingUse {
    Held,    /**< nobody: it is held here, for as long as the look at it lasts */
    Ours,    /**< a session of this program has it */
    Theirs,  /**< another program has it, or may have it: its lock failed, or it cannot be looked at */
    Unknown, /**< nobody can tell: there are no locks */
};

/** @brief Whether no other program records there, for certain. */
constexpr bool
recording_use_ours(RecordingUse use) {
    return use == RecordingUse::Held || use == RecordingUse::Ours;
}

class RecordingLocks {
  public:
    /** @p givenBack is called on the thread of this object once a session's folder was given back. */
    explicit RecordingLocks(std::function<void(const QString& folder)> givenBack);
    ~RecordingLocks();

    RecordingLocks(const RecordingLocks&) = delete;
    RecordingLocks& operator=(const RecordingLocks&) = delete;

    /** What a start is given: a folder and the hold of it, or neither. */
    struct Start {
        QString folder;
        RecordingHold hold;
        RecordingUse use = RecordingUse::Ours;
    };

    /**
     * @brief Have @p find called on the thread of this object, and wait up to @p waitMs for its answer. One that comes
     * later is dropped, and its folder given back before the next question is answered. One that comes in the very
     * moment the time ends can still be taken.
     */
    Start ask(std::function<Start()> find, int waitMs);
    /** @brief dsd_app_recording_folder(), for @p find. */
    Start take(const QString& root, const QString& kind, const QString& uid, const QString& name);
    /** @brief End the thread once it has done what it was asked. A hold that goes later gives its folder back itself,
     * and nobody is told. */
    void stop();

  private:
    friend class RecordingLook;
    struct State;
    class Hold;

    const std::shared_ptr<State> m_state;
    std::thread m_thread;
};

/** @brief One folder looked at: held here for as long as this lasts, unless another program has it. On the store's
 * worker, which holds no mutex then, and not for long: another program's start that meets it takes the owner's next
 * folder. */
class RecordingLook {
  public:
    RecordingLook(const RecordingLocks& locks, const QString& folder);
    ~RecordingLook();

    RecordingLook(const RecordingLook&) = delete;
    RecordingLook& operator=(const RecordingLook&) = delete;

    RecordingUse
    use() const {
        return m_use;
    }

  private:
    std::unique_lock<std::mutex> m_turn;
    dsd_app_recording_hold* m_hold = nullptr;
    RecordingUse m_use = RecordingUse::Theirs;
};

/** @brief The right to apply the storage limit in one root (<dsd-neo/app_control/recording_tidy.h>), kept once it is
 * had. */
class RecordingTidyLock {
  public:
    RecordingTidyLock() = default;
    ~RecordingTidyLock();

    RecordingTidyLock(const RecordingTidyLock&) = delete;
    RecordingTidyLock& operator=(const RecordingTidyLock&) = delete;

    /** @brief Whether this window may apply the limit in @p root now, with one try for the lock unless it has that. It
     * may where there are no locks, and not in a root that is not there: another program can have the lock as it comes.
     * */
    bool take(const QString& root);

  private:
    void release();

    dsd_file_lock* m_lock = nullptr;
    /* The folder the lock is in: another one can come to its place, with a drive. */
    dsd_file_object_t m_root{};
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RECORDING_LOCKS_H_ */
