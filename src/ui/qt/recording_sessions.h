// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the session starters tell the call recording store (issue #708).
 *
 * A session records into its owner's folder (a saved system's, a scan list's, or the one Explore folder) and writes
 * that folder's journal. The store rewrites a journal only when no decoder can be writing it, so whoever starts a
 * session asks the store for the folder first, which marks it in use, and says when a start it asked for did not
 * happen. The end of a session that did start comes from the host (qt_ui.cpp wires it).
 */

#ifndef DSD_NEO_SRC_UI_QT_RECORDING_SESSIONS_H_
#define DSD_NEO_SRC_UI_QT_RECORDING_SESSIONS_H_

#include <QString>
#include <memory>

namespace dsd_qt {

/** @brief The journal a session writes in its recording folder (--wav-journal <folder>/recordings.jsonl). */
constexpr char kRecordingJournalFileName[] = "recordings.jsonl";

/** @brief A session's recording folder, which no other session gets meanwhile: none of any program, or, where the file
 * system has no working locks, none of this one (recording_locks.h). The last copy that goes gives it back, on any
 * thread, and does not wait for the disk while the recording store is there; after that it does so itself and can wait.
 * Null while nothing is shared. */
using RecordingHold = std::shared_ptr<void>;

class RecordingSessions {
  public:
    virtual ~RecordingSessions() = default;

    /**
     * @brief The folder a session of @p kind ("saved", "scan" or "explore") owned by @p uid records into, created
     * (with its folder.json) on first use and marked in use until endSession().
     *
     * Looked up by @p uid, so a renamed owner keeps its folder (@p name is only its label). Every "explore" session
     * shares one folder. Empty when no recording root is available.
     */
    virtual QString beginSession(const QString& kind, const QString& uid, const QString& name) = 0;

    /**
     * @brief The hold of the folder that the last beginSession() gave, once: the start's from then on. It goes to the
     * host with the start (DecoderHost::offerSessionHold()), whose session keeps it until its thread has ended.
     */
    virtual RecordingHold
    takeSessionHold() {
        return {};
    }

    /**
     * @brief The session about to start plays the file at @p path. Said before beginSession(); the storage limit then
     * leaves that file until the session ended, or endSession() says that it did not start, whatever becomes of the
     * saved system it came from.
     */
    virtual void
    holdInput(const QString& path) {
        (void)path;
    }

    /** @brief No session is running any more: every folder beginSession() marked is free again. */
    virtual void endSession() = 0;

  protected:
    RecordingSessions() = default;
    RecordingSessions(const RecordingSessions&) = default;
    RecordingSessions& operator=(const RecordingSessions&) = default;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RECORDING_SESSIONS_H_ */
