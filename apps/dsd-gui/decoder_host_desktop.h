// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The decoder behind the desktop window: sessions that run inside this process, one at a time.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_
#define DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_

#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QtGlobal>
#include <atomic>
#include <dsd-neo/platform/file_compat.h>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "decoder_host.h"
#include "engine_run.h"

class QDBusMessage;
class QThread;

namespace dsd_gui {

class QuitCoordinator;
class SessionThread;

/**
 * Runs each session on a thread of its own and tells the UI how it stands. A session's thread is joined before the next
 * one starts and before the host goes, never left behind.
 *
 * Running means the session's input is open and it takes commands, so the UI needs no later signal
 * (signalsSessionInitialized() stays false).
 */
class DecoderHostDesktop : public dsd_qt::DecoderHost {
    Q_OBJECT

  public:
    explicit DecoderHostDesktop(QObject* parent = nullptr);
    /** Ends the session, if one runs, and waits for it. */
    ~DecoderHostDesktop() override;

    bool isRunning() const override;
    bool engineBusy() const override;
    SessionState sessionState() const override;
    QString statusText() const override;
    QString failureText() const override;
    int inputFailureKind() const override;
    int inputFailureCode() const override;
    int terminalReason() const override;

    /** Refused while a session has not ended yet, and once the app is closing. */
    bool start(const QStringList& argv) override;
    bool startConfig(const std::string& path, const std::string& profile) override;
    bool takesStart() override;
    void stop() override;
    /** @brief stop(), but not at the user's word: calls still queued for upload are sent first. */
    void stopAfterUploads();
    void dismissFailure() override;
    void refresh() override;
    bool quitApp() override;

    bool
    closeQuits() const override {
        return true;
    }

    bool
    startsComeLate() const override {
        return false; // its thread has ended by then
    }

    /** @brief The ones this program was built with. */
    QStringList receiverKinds() const override;

    bool
    stopsWhileStarting() const override {
        return true;
    }

    bool closingSlowly() const override;
    void keepClosing() override;
    void closeNow() override;

    /** @brief What closes the app; outlives the host or is taken back with nullptr. */
    void setQuitCoordinator(QuitCoordinator* quit);

    /** @brief Wait up to @p ms for the session to end, without the event loop; whether none runs then. */
    bool waitForEnd(int ms);

    /** @brief How the session stands on its own thread, which the UI may not have been told yet. */
    RunStatus runForTest() const;

    /** @brief The app is closing: start nothing more. A session that runs is left to stop(). */
    void refuseStarts();

    /** @brief While the programs of the user share their files. */
    bool showInFolderSupported() const override;
    void showInFolder(const QString& path) override;

    void cancelRecordingTransfer() override;
    void abortDocumentTransfers() override;

  protected:
    /** @brief The notices of the package this program is in, when it carries Qt (notice_folder.h). */
    QString noticeDirectory() const override;

    /** One recording, on a thread of its own: the window goes on while a slow disk or a network folder takes it. */
    bool beginRecordingTransfer(const QStringList& paths, const QStringList& names,
                                const QList<dsd_file_identity_t>& expected, const QString& reference, bool zip,
                                const RecordingSelectionToken& token, int policy,
                                const QList<qint64>& fileIds) override;

    /* What the system is asked; a test answers in its place. */
    virtual bool openFolder(const QString& folder);
    /* False where nothing can pick @p file out. One that was asked and then did not calls notPickedOut(). */
    virtual bool pickOutFile(const QString& file, quint64 request);
    virtual bool startProgram(const QString& program, const QStringList& arguments);
    void notPickedOut(const QString& path, quint64 request);
    bool revealOnMac(const QString& path);
#ifdef DSD_NEO_GUI_DBUS
    static QDBusMessage pickOutMessage(const QString& file);
#endif

  private:
    /* start() and startConfig(): a session from @p source with @p args, which are wiped. */
    bool begin(std::vector<std::string> args, const RunSource& source);

    /* A change the UI is still to hear of. */
    struct Change {
        SessionState state = Idle;
        RunStatus run;
    };

    void openFolderOf(const QString& path);
    void readySave();
    void endSave(int result, const QStringList& missing, qint64 size);
    void endSession(bool abandonUploads);
    void settle();
    SessionState latest() const;
    void publish(SessionState state, const RunStatus& run);
    void apply(const Change& change);

    std::unique_ptr<SessionThread> m_session;
    quint64 m_sessionNumber = 0; // of the last one started
    QPointer<QuitCoordinator> m_quit;
    RunStatus m_result; // how the last session ended
    SessionState m_state = Idle;

    std::vector<Change> m_changes; // in order; the first is being told while m_telling
    bool m_telling = false;
    bool m_closing = false;

    quint64 m_showRequest = 0; // of the last showInFolder()

    std::atomic<bool> m_saveStop{false}; // read by the save, which is over before this object goes
    bool m_saveCancelled = false;        // the user asked for that stop
    std::unique_ptr<QThread> m_save;
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_ */
