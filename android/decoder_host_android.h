// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Android implementation of the shared UI's decoder lifecycle interface.
 *
 * Start/stop are relayed to the foreground service, which owns the engine thread;
 * the running state is read back in-process from the JNI lifecycle layer.
 */

#ifndef DSD_NEO_ANDROID_DECODER_HOST_ANDROID_H_
#define DSD_NEO_ANDROID_DECODER_HOST_ANDROID_H_

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <cstddef>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <stdint.h>
#include <vector>

#include "decoder_host.h"
#include "diagnostics_log.h"
#include "local_device_state.h"
#include "presentation_scale.h"
#include "run_status.h"
#include "session_state_map.h"

class QObject;
class QJsonObject;

namespace dsd_qt {
struct CaptureFileIds;
} // namespace dsd_qt

namespace dsd_android {

struct PlaybackStatusRecord;

class DecoderHostAndroid : public dsd_qt::DecoderHost {
  public:
    explicit DecoderHostAndroid(QObject* parent = nullptr);
    ~DecoderHostAndroid() override;

    bool
    usesPlatformFontScaling() const override {
        return true;
    }

    int
    fontRevision() const override {
        return m_scale.fontRevision();
    }

    qreal fontPixelSize(qreal sp) const override;

    bool
    reducedMotion() const override {
        return m_reduced_motion;
    }

    qreal
    keyboardTop() const override {
        return m_scale.keyboardTop();
    }

    /* AppSupport.updateKeyboardBounds() reports the IME's inset (Qt's own tracking is not trusted here), while its
       keyboardTopPixels() can be called: the same check each read makes. */
    bool
    reportsKeyboard() const override {
        return m_scale.reportsKeyboard();
    }

#ifdef DSD_NEO_TEST_HOOKS
    /** @brief Test seam (#909): how many items of a play the host still keeps for its readings. */
    std::size_t
    playbackItemsHeld() const {
        return m_playback_items.size();
    }
#endif

    void setDarkAppearance(bool dark) override;
    void requestNotificationPermission() override;

    bool
    notificationPermissionNeeded() const override {
        return m_notification_permission_needed;
    }

    /** @brief The current attempt's own failure (#782) while it stands, else the last session's input failure. */
    int
    inputFailureKind() const override {
        return m_attempt_failed ? m_attempt_failure_kind : m_input_failure;
    }

    int
    inputFailureCode() const override {
        return m_attempt_failed ? 0 : m_input_error;
    }

    int
    terminalReason() const override {
        return m_terminal_reason;
    }

    QVariantMap
    receiverHealth() const override {
        return m_receiver_health;
    }

    QString
    audioRoute() const override {
        return m_audio_route;
    }

    // WP-D3: foreground location broker.
    bool
    locationSupported() const override {
        return true;
    }

    void requestCurrentLocation(qint64 requestId) override;
    void requestSiteLocation(qint64 requestId) override;
    void requestPreciseLocation(qint64 requestId) override;
    void requestQuietLocation(qint64 requestId) override;
    /** @brief LocationPermission.access(): what the app's location permission allows now. */
    QString locationAccess() const override;
    void cancelLocationRequest(qint64 requestId) override;

    /*
     * The app's own document picker (#829): DocumentPicker.kt asks Android on its main thread, and refresh() polls its
     * records and answers the live request on the Qt thread, never inside the request call. A request made without an
     * activity context, or one the platform could not take, is answered "failed", queued.
     */
    bool
    documentPickerSupported() const override {
        return true;
    }

    qint64 requestOpenDocument() override;
    qint64 requestSaveDocument(const QString& suggestedName, const QString& mimeType) override;
    void cancelDocumentRequest(qint64 requestId) override;

    /** @brief Whether a request waits for its answer: one was made and not yet answered or cancelled. */
    bool
    documentRequestPending() const override {
        return m_document_request != 0;
    }

    /** @brief DownloadsSave's name for a Download-folder row it published, from memory only. */
    QString savedDocumentName(const QString& reference) const override;
    /** @brief DownloadsSave deletes the row on its own thread, if it is still pending and no write took it. */
    void discardPendingDownload(const QString& reference) override;

    /*
     * The app's own file browser (#830; decoder_host_android_files.cpp, less its JNI transport): each request the base
     * host begins live goes to FileBrowser.kt with the host's id, which reads on its own worker threads and launches on
     * the Android main thread, so no call here waits on a drive or a provider. refresh() polls its records and settles
     * the live request a record names, of the kind it asked, once; a record for a retired request is dropped. A
     * request FileBrowser could not take (not started, no activity context, a JNI call that failed) is answered
     * "failed", queued. fileAccess() is the last reading of FileBrowser.accessState(), read again when
     * takeAccessRefresh() says it may have changed (refresh()) or at once (refreshFileAccess()).
     */
    bool
    fileBrowserSupported() const override {
        return true;
    }

    QVariantMap
    fileAccess() const override {
        return m_file_access;
    }

    void refreshFileAccess() override;
    qint64 openFileBrowserSession() override;
    /** @brief Retire the session's requests, each cancelled in FileBrowser, then close the session there too. */
    void closeFileBrowserSession(qint64 sessionId) override;
    qint64 requestFileRoots(qint64 sessionId) override;
    qint64 requestFolderListing(qint64 sessionId, const QString& rootKey, qint64 generation, const QString& path,
                                const QVariantMap& filter) override;
    qint64 requestMorePage(qint64 sessionId, qint64 snapshot, int offset) override;
    qint64 requestFileHandoff(qint64 sessionId, const QString& rootKey, qint64 generation,
                              const QString& reference) override;
    /** @brief The live access request when there is one; otherwise a new one, handed to FileBrowser. */
    qint64 requestFileAccess(qint64 sessionId) override;

    bool isRunning() const override;
    QString statusText() const override;
    SessionState sessionState() const override;
    QString failureText() const override;

    /** @brief Known after the first poll of the decoder service (a session may already be running then). */
    bool
    sessionStateKnown() const override {
        return m_primed;
    }

    /** @brief Native Running can precede initialization; wait for its explicit success signal. */
    bool
    signalsSessionInitialized() const override {
        return true;
    }

    /** @brief True: an app has to obtain the USB descriptor from Java. */
    bool
    localDeviceBrokered() const override {
        return true;
    }

    bool localDeviceReady() const override;

    QString
    localDeviceSerial() const override {
        return m_usb.serial;
    }

    QString
    localDeviceSource() const override {
        return m_usb.source;
    }

    QString
    attachedDeviceSource() const override {
        return m_attached_source;
    }

    QString
    attachedDeviceSerial() const override {
        return m_attached_serial;
    }

    void requestLocalDeviceAccessForSource(const QString& source, const QString& serial = QString()) override;
    void noteStartAttempt(const QString& sourceType) override;
    QString localDeviceStatus() const override;
    int localDeviceFailureKind() const override;

    bool
    localDeviceRequestPending() const override {
        return m_usb.pending;
    }

    QString
    localDeviceRequestedSource() const override {
        return m_usb.requestedSource;
    }

    void hostDiagnostic(const QString& line) override;

    bool
    shareSupported() const override {
        return true;
    }

    void shareDiagnostics(const QString& text, const QString& title) override;

    /** @brief True: ScreenSupport applies the screen policy on Android. */
    bool
    screenPolicySupported() const override {
        return true;
    }

    bool start(const QStringList& argv) override;
    void stop() override;

    /*
     * GPS site roaming (#786; decoder_host_android_lifecycle.cpp, less its JNI). A start with a negative expectation
     * (a read that failed) is a start error. One with expectations is refused at once, superseded, when
     * DecoderService.userStopGeneration() or LocationStream.foregroundEpoch() moved since (or cannot be read);
     * otherwise both go with the START and the service checks them again where it decides the start, and its record's
     * "superseded" says it ended unrun. A START Android refused after either moved (it refuses a foreground service
     * start from the background), and one the service turned away unrecorded after either moved when its start grace
     * runs out, settle superseded too, never as a failure. The location feed is LocationStream: started and stopped
     * over JNI, polled at the end of refresh() while started. The reads are synchronous JNI calls; -1 when one failed.
     */
    bool startWithStopExpectation(const QStringList& argv, qint64 expectedStopGeneration,
                                  qint64 expectedForegroundEpoch) override;

    bool
    startSuperseded() const override {
        return m_start_superseded;
    }

    /** @brief DecoderService.stopDecoderForSwitch(), with the phase bookkeeping of stop(). */
    void stopForSwitch() override;

    /** @brief The Stopping on screen began with stopForSwitch(), and no stop() came since. */
    bool
    switchStopping() const override {
        return m_switch_stop && m_published_phase == kSessionStopping;
    }

    /**
     * @brief DecoderService.retireAttempts() for the attempt the latest start handed over, if it was a roam's (any
     * later start attempt forgets it). A retirement that wins leaves the attempt: the
     * host winds a start on screen down (Stopping until the service's next record says Idle) and follows no attempt.
     */
    bool retireRoamAttempt() override;
    qint64 userStopGeneration() const override;
    qint64 foregroundEpoch() const override;
    void startLocationStream() override;
    void stopLocationStream() override;

    /** @brief Whether a feed record (with the last fix's coordinates) is held; never once the feed is stopped. */
    bool
    holdsStreamRecord() const {
        return !m_location_stream_last.isEmpty();
    }

    /** @brief LocationPermission.requestRoamingPermission(), with the Activity; nothing without one. */
    void requestRoamingPermission(qint64 requestId) override;
    /** @brief LocationPermission.openAppLocationSettings(), with the Activity; nothing without one. */
    void openAppLocationSettings() override;
    /** @brief LocationPermission.openLocationSourceSettings(), with the Activity; nothing without one. */
    void openLocationSourceSettings() override;
    void dismissFailure() override;
    bool moveToBackground() override;
    void refresh() override;
    void requestLocalDeviceAccess() override;
    void setScreenPolicy(int mode, int delaySeconds) override;

    /**
     * @brief Finish the Activity so a committed restore applies at the next launch (#580).
     *
     * Dispatched to the Android main thread and not waited for. DsdNeoActivity.onDestroy then stops the engine and
     * the service and ends the process, as it does for any other finish.
     */
    bool quitApp() override;

    /**
     * @brief Whether the service is anything but IDLE or the engine atomic is set (engine_busy()).
     *
     * Reads both directly and never refreshes: ui_load asks before the first poll, and a refresh can deliver a USB
     * attachment that starts a session.
     */
    bool engineBusy() const override;

    /**
     * @brief The import copies' transport (#832; decoder_host_android_imports.cpp), on the import worker thread.
     *
     * A content:// reference goes over JNI to DocumentCopies' import copies, on the held ContentResolver: the
     * destination is cleared first (DocumentLocalFailed when it cannot be), and without a held ContentResolver the copy
     * is DocumentLocalFailed. The platform's codes pass through, DocumentCancelled included.
     * A copy reported without its file (a failed JNI call reads as 0) is DocumentLocalFailed; any other answer is
     * DocumentFailed. Any other reference takes the base transport's local copy. A content:// probe (#831) goes to
     * DocumentCopies.probeImportDocument() under the same request id, and its record (document_probe_record.h) gives
     * the result; a record that does not read, or no held ContentResolver, is DocumentFailed. cancel() and forget()
     * reach both sides; progress() reads the side the latest copy took. abortDocumentTransfers() stops the platform's
     * copies (DocumentCopies.abort()) and aborts the transport.
     */
    std::shared_ptr<dsd_qt::DocumentImportTransport> importTransport() const override;

    /**
     * @brief The export saves' transport (#826; decoder_host_android_documents.cpp), on the export writer's thread.
     *
     * A content:// reference saves as the import transport's writeFromFile() (the backup's save) does, in the same
     * order (saveContentDocument()): aborted or without a held ContentResolver the Download-folder row (#829) is
     * discarded and the save fails; otherwise DocumentCopies' copyFileToDocument() runs over JNI, and a failure discards
     * the row. Any other reference takes the base
     * transport's local copy. discardPendingDownload() is DownloadsSave's discard. Its abort() also raises the
     * platform's process-wide abort (DocumentCopies.abort()), so it is for teardown only.
     */
    std::shared_ptr<dsd_qt::DocumentSaveTransport> saveTransport() const override;

    /**
     * @brief Shared storage's "Call recordings" folder, then internal storage's (#708 D1; RecordingShare.roots()).
     *
     * Shared storage's root is named even while it is away, at the path Android gives the app there. The base host's
     * root when the platform names none.
     */
    QStringList recordingRoots() const override;

    /** @brief True: RecordingPlayback plays call recordings through MediaPlayer (#708 D6). */
    bool
    playbackSupported() const override {
        return true;
    }

    /*
     * The player's state reaches the host through refresh(): while a play is open, each poll reads RecordingPlayback's
     * status record (playback_status_record.h) and publishes all of it at once, the item's path, title and key looked
     * up in the play's own items by the record's item index. No play open, nothing is read. Leaving the foreground
     * pauses a single recording or a sheet's parts there (D10); a History playlist plays on under its own service
     * (#909). Qt is not running then: coming back (noteApplicationState(), from Hidden, Suspended or Inactive, the last
     * for an app still visible, as in split screen) reads the record at once. A play that ends
     * keeps its last reading (its generation, its ended reason) until the next play or a stop; a single recording that
     * ends at its end reads Stopped with its path kept and its position at its length, unlike a stop. The paths the
     * player found gone or changed (RecordingPlayback.takeRecheck()) go to recordingFilesMissing() when the record's
     * recheck serial moves, on every return to the foreground and with every play; with no play open, each poll reads
     * the list's own serial (RecordingPlayback.recheckSerial()), so a late recheck after a play ended is heard.
     */
    void pausePlayback() override;
    void resumePlayback() override;
    void nextPlayback() override;
    void previousPlayback() override;
    void seekPlayback(qint64 positionMs) override;
    void seekPlaybackFor(qint64 token, qint64 positionMs) override;
    void pausePlaybackFor(qint64 token) override;
    void resumePlaybackFor(qint64 token) override;
    void stopPlaybackGeneration(int generation) override;
    void stopPlayback() override;

    /** @brief A play's items as RecordingPlayback.play() takes them: one array per field, in the items' order. */
    struct PlaybackRequest {
        QStringList paths;
        QList<qint64> sizes; // -1: none, a single play's (named by path)
        QList<qint64> mtimeSecs;
        QList<int> mtimeNanos;
        QList<int> calls;
        QList<int> partOrdinals;
        QList<int> partCounts;
        QStringList titles;
        QStringList lines;
        QStringList keys;
        int start = 0;
        int mode = PlaybackSingle;
    };

    /**
     * @brief RecordingPlayback.play() with the items' arrays (#909): accepted (a generation above 0) replaces what
     * plays and publishes the first item Preparing; refused (0) changes nothing.
     */
    int playRecordings(const QVariantList& items, int mode, const QString& origin) override;

    /**
     * @brief The app's state is @p state now (QGuiApplication::applicationStateChanged, followed from construction).
     * Back to Active after Suspended or Hidden, the play's record is read at once and the recheck list taken, before
     * QML's own handlers of the same change (connected later) run.
     */
    void noteApplicationState(Qt::ApplicationState state);

    /** @brief True: RecordingExport writes a ZIP into a picked document (#708 D9). */
    bool
    recordingExportSupported() const override {
        return true;
    }

    /** @brief Cancel the running export or save (RecordingExport.cancel()); it finishes as TransferCancelled. */
    void cancelRecordingTransfer() override;

    /**
     * @brief Cancel the platform's document calls in flight and stop their copies, then the base host's.
     *
     * A copy into a file still leaves nothing at its destination. A save stopped partway through leaves its document
     * partly written: DocumentCopies skips the delete after an abort, because deleteDocument() takes no cancellation
     * and could hold teardown. Such a document never opens as a backup, since the envelope's length and tag are
     * checked.
     */
    void abortDocumentTransfers() override;

    /* Android has the Autofill Framework, so the relay samples the sign-in form here. */
    bool
    signInAutofillSupported() const override {
        return true;
    }

    /*
     * The RadioReference sign-in form for password managers: each call goes to SignInAutofill.kt, which posts it to
     * the Android main thread and describes the form to the Autofill Framework there. JNI only, in
     * decoder_host_android.cpp. A call that fails is dropped, its Java exception cleared.
     */
    void signInAutofillBegin(int token) override;
    void signInAutofillField(int token, int field, const QRect& windowPixels, bool visible, bool focused,
                             const QString& structureValue) override;
    void signInAutofillRequest(int token, int field, const QRect& windowPixels) override;
    void signInAutofillCommit(int token, const QString& username, const QString& password) override;
    void signInAutofillEnd(int token) override;

    /**
     * @brief A password manager's fill from the Android main thread (DsdNative.nativeSignInFilled()).
     *
     * Takes both strings, leaving the caller's empty, and queues them to the newest live host, which hands them to
     * deliverSignInFill() on the GUI thread; that drops a fill for any other token. With no host, or a host gone
     * before the call runs, they are scrubbed and dropped. Any thread.
     */
    static void postSignInFill(int token, bool hasUsername, QString& username, bool hasPassword, QString& password);

    /*
     * The saved RadioReference password (#1160): each call goes to SavedPassword.kt, JNI only, in
     * decoder_host_android.cpp. The password crosses as a byte array that the Kotlin side owns and overwrites once it
     * took it. A call it did not take is answered as one the store refused.
     */
    bool savedPasswordSupported() const override;
    bool savedPasswordExists() const override;
    void loadSavedPassword(int request, const QString& username) override;
    void savePassword(int request, const QString& username, const QString& password) override;
    bool forgetSavedPassword() override;

    /**
     * @brief SavedPassword.kt's answer, from its own thread (DsdNative.nativeSavedPassword()), queued to the newest
     *        live host's deliverSavedPassword(); taken and scrubbed as postSignInFill() does. Any thread.
     */
    static void postSavedPassword(int request, int outcome, QString& password);

    /** @brief Whether running transfer @p id's selection still stands (its token): RecordingExport asks over JNI
     * (DsdNative.nativeRecordingSelectionCurrent()) before it reads the first recording and before it keeps the
     * document. False for an id no transfer runs under. Any thread. */
    static bool recordingSelectionCurrent(qint64 id);

  protected:
    /**
     * @brief A cancel, a session close or a newer listing retired @p requestId: FileBrowser cancels it too, once, if it
     * took it. The only platform cancel: cancelFileRequest() is the base host's, which calls this.
     */
    void fileRequestRetired(qint64 requestId) override;

    /** @brief Hand @p path to RecordingPlayback; a play the platform refuses fails as "failed". */
    void beginPlayback(const QString& path) override;

    /**
     * @brief Export or save on the transfer worker thread, never the GUI thread (#708).
     *
     * The worker skips the files gone and counts the rest, then hands a content:// document to RecordingExport.
     * Another reference (a file URL) takes the base host's single-file copy there, and no ZIP; that copy cannot be
     * cancelled (cancelRecordingTransfer() reaches RecordingExport only), which is acceptable because the system
     * pickers hand out content:// documents. Progress is polled by refresh(); the end comes back to the GUI thread
     * queued.
     *
     * An I/Q capture pair (TransferPolicyCapturePair, issue #940) leaves nothing out: a file gone or changed before
     * RecordingExport is asked fails the whole transfer there, and RecordingExport carries the same policy.
     */
    bool beginRecordingTransfer(const QStringList& paths, const QStringList& names,
                                const QList<dsd_file_identity_t>& expected, const QString& reference, bool zip,
                                const RecordingSelectionToken& token, int policy,
                                const QList<qint64>& fileIds) override;

    /**
     * @brief RecordingShare: only a .wav inside a recording root is offered, read-only, through the app's chooser, as a
     * copy the transfer worker makes in the app's cache: retention or a delete may take the original while the app it
     * went to still opens it. A share waits behind a running export.
     */
    bool shareRecordingFile(const QString& path, const QString& title) override;

    /**
     * @brief CaptureShare (issue #940): both files of a capture, read-only, straight from its folder through the
     * captures' own provider, after CaptureShare checks the pair against @p expected on the Android main thread. Not
     * waited for; its answer comes back to the GUI thread as finishCaptureShare().
     */
    bool shareCaptureFiles(int selection, const QStringList& paths, const QList<dsd_file_identity_t>& expected,
                           const QList<qint64>& fileIds, const QString& title) override;

    /** @brief IncomingDocuments.take() (#831): a document that reached it since refresh() last polled. */
    QString newerIncomingDocument() override;

    /** @brief The APK's documentation assets, which cmake/stage_android_package.cmake stages with their index. */
    QString
    noticeDirectory() const override {
        return QStringLiteral("assets:/doc/dsd-neo");
    }

  private:
    /**
     * @brief Makes its host one postSignInFill() can reach, from construction until it goes
     * (decoder_host_android_sign_in.cpp).
     */
    class SignInFillLink {
      public:
        explicit SignInFillLink(DecoderHostAndroid* host);
        ~SignInFillLink();
        SignInFillLink(const SignInFillLink&) = delete;
        SignInFillLink& operator=(const SignInFillLink&) = delete;

      private:
        DecoderHostAndroid* m_host;
    };

    /** @brief Whether @p reference is a content URI, which only the platform's ContentResolver opens. */
    static bool isContentUri(const QString& reference);

    /** @brief One item of the play open now, as its readings show it (#909). */
    struct PlaybackItem {
        QString path;
        QString title;
        QString key;
        qint64 size = -1;
        qint64 mtimeSec = 0;
        int mtimeNanos = 0;
    };

    /** @brief @p item's path, title, key and identity in @p reading. */
    static void showPlaybackItem(const PlaybackItem& item, PlaybackReading* reading);

    /** @brief Publish the open play's status record (#708, #909); a play that ended is polled no more. True when it
     * took the recheck list. */
    bool refreshPlayback();
    /** @brief Publish @p record, the open play's, with its item's path, title, key and identity from the play's
     * items. */
    void applyPlaybackRecord(const PlaybackStatusRecord& record);
    /** @brief The platform took @p request as play @p generation: it is the play open now, published Preparing. */
    void openPlayback(int generation, const QString& origin, const PlaybackRequest& request);
    /** @brief Whether an item command carrying @p token reaches the recording open now. */
    bool playbackTokenCurrent(qint64 token) const;
    /** @brief RecordingPlayback.takeRecheck() to recordingFilesMissing(). */
    void drainRecordingRecheck();
    /** @brief The play is over (its terminal record, or a stop): it is polled no more, and its items are let go. */
    void closePlayback();
    /** @brief Connect noteApplicationState() to the application's state, where there is a GUI application. */
    void followApplicationState();
    /** @brief Publish the running transfer's progress (#708). */
    void refreshRecordingTransfer();
    /** @brief Emit recordingShareFailed() for each share RecordingShare could not hand over (#708). */
    void refreshRecordingShares();
    /** @brief Emit recordingShareFailed(@p path), and have the store look again if the recording is gone. */
    void noteRecordingShareFailed(const QString& path);
    /** @brief A share's copy step ended (@p staged: the platform took it): its store hold @p hold goes. */
    void endRecordingShare(const QString& path, int hold, bool staged);
    /** @brief At start, on the transfer worker: remove the share copies past their day (RecordingShare.clean()) and
     * the diagnostics share copies past their hour (DiagnosticsShare.clean(), issue #800). */
    void startRecordingShareClean();
    /** @brief How a transfer job reaches its host; defined in decoder_host_android_recordings.cpp. */
    struct TransferLink;
    static std::shared_ptr<TransferLink> newTransferLink(DecoderHostAndroid* host);

    /** @brief What a transfer's worker found at its files before the platform is asked: the ones there, as selected,
     * in order, the ones gone, their bytes, and whether one is not the file selected (the check stops there, unless
     * @p every file is to be looked at: a capture pair, where a file gone is Missing before one changed). */
    struct TransferInputs {
        QStringList present;
        QStringList presentNames;
        QList<dsd_file_identity_t> presentFiles;
        QStringList missing;
        qint64 total = 0;
        bool changed = false;
        QString changedPath; // the first file found changed
    };

    static TransferInputs checkTransferInputs(const QStringList& paths, const QStringList& names,
                                              const QList<dsd_file_identity_t>& expected, bool zip, bool every);
    /** @brief The result a transfer that never reaches its document ends with, or -1 when it goes on: a file changed,
     * nothing there, or under the capture pair @p policy any of the @p named files not there (both are required). */
    static int inputsRefusal(TransferInputs& inputs, qsizetype named, int policy, const QList<qint64>& fileIds);
    /** @brief The one-thread pool transfers run on. */
    static std::unique_ptr<QThreadPool> newTransferWorker();
    /**
     * @brief The transfer worker's job: count, write, and queue the end back to the GUI thread.
     *
     * Static, and through @p link only: a job the destructor stopped waiting for never touches the host.
     */
    static void runRecordingTransfer(const std::shared_ptr<TransferLink>& link, qint64 id, const QStringList& paths,
                                     const QStringList& names, const QList<dsd_file_identity_t>& expected,
                                     const QString& reference, bool zip, const RecordingSelectionToken& token,
                                     int policy, const QList<qint64>& fileIds);
    /**
     * @brief RecordingExport's transfer of @p paths into the platform document @p reference, each checked against
     * @p expected right before it is read, and @p token before the first is read and before the document is kept
     * (recordingSelectionCurrent() answers for it while the call runs): its result, with the paths it found gone added
     * to @p missing. A call that gave no answer discards a Download-folder row (#829).
     */
    static int transferToDocument(qint64 id, const QStringList& paths, const QStringList& names,
                                  const QList<dsd_file_identity_t>& expected, const QString& reference, bool zip,
                                  const RecordingSelectionToken& token, int policy, const QList<qint64>& fileIds,
                                  QStringList& missing);
    void noteRecordingTransferTotal(qint64 id, qint64 total);
    void endRecordingTransfer(qint64 id, int result, const QStringList& missing);
    /**
     * @brief At destruction: stop the running transfer (the teardown abort, then its cancel), wait for the worker a
     * bounded time, and stop the player.
     *
     * A write blocked on a provider's pipe ignores both; after the bound the worker is left to finish on its own
     * (logged), cut off from this host.
     */
    void closeRecordingWork();

    /** @brief Records a start attempt in the persistent diagnostics, with the platform's context. */
    void noteAttempt(const QString& sourceType, dsd_qt::DiagnosticsLog::AttemptStage stage);
    // JNI supplies one coherent record; desktop tests exercise the same publication path.
    void applyLifecycleStatus(const QJsonObject& status, bool running);
    /** @brief applyLifecycleStatus()'s step for the run's result and the receiver's health; emits runResultChanged(). */
    void foldRunResult(const QJsonObject& status, uint64_t session, RunReason reason);
    /** @brief The first record read: its session was initialized, and an idle one ended, before this host came. */
    void adoptFirstRecord(const QByteArray& service_state, uint64_t session);
    /** @brief The service's failure, or a user stop's superseding, of the attempt this host follows. */
    void foldAttemptOutcome(const QJsonObject& status);
    /** @brief The phase @p status leads to, once the start grace, the attempt's outcome and a receiver's end count. */
    SessionPhase foldPhase(const QJsonObject& status, const QByteArray& service_state, bool running, uint64_t session,
                           RunReason reason, uint64_t now_ms);
    /** @brief The session's claim error and the receiver it belongs to; emits localDeviceChanged(). */
    void foldDeviceError(const QJsonObject& status, uint64_t session, bool adopted_idle);
    /**
     * @brief Whether @p status is a record of another start attempt than m_attempt (gate r5 L1): one this host
     * retired or superseded, or the previous session's while the start waits. Such a record drives no phase, run
     * result, receiver health or device error. False while the host follows no attempt, and for a record that names
     * none.
     */
    bool recordOfOtherAttempt(const QJsonObject& status) const;
    /**
     * @brief The start grace's expiry, if the record just folded ran it out: log it, retire the attempt, and either
     * follow it (the service took it after all) or latch it undelivered. True when it expired.
     */
    bool noteStartExpiry(const QByteArray& service_state, uint64_t now_ms);
    /** @brief Publish @p phase with @p reason, or the current attempt's own failure while one stands. */
    void publishPhase(SessionPhase phase, const QString& reason);
    bool acknowledgeFailure(const QJsonObject& status);

    QJsonObject readLifecycleStatus() const;
    static bool readEngineRunning();
    /** @brief Real monotonic milliseconds (dsd_realtime_mono_ms()) for the stop request's grace. */
    static uint64_t readRealtimeMs();
    /** @brief DecoderService.stateName(); empty when the call failed. */
    static QByteArray readServiceState();
    /** @brief Whether the application's ContentResolver is held, without which no platform transfer can run. */
    static bool platformHoldsResolver();
    /** @brief DocumentCopies.copyFileToDocument() over JNI (the backup's save, #831); false when the call failed. */
    static bool platformCopyFileToDocument(const QString& sourcePath, const QString& reference);
    /**
     * @brief A save to the content URI @p reference, for the backup's save (ImportTransport::writeFromFile()) and the
     * export saves' transport: refused when @p aborted or without a held ContentResolver, and its Download-folder row
     * discarded whenever the platform did not write it.
     */
    static bool saveContentDocument(const QString& sourcePath, const QString& reference, bool aborted);
    /** @brief DocumentCopies.abort() over JNI: cancel every provider call in flight and refuse new ones, process-wide. */
    static void platformAbortDocumentCopies();
    /* The export saves' transport (#826), a nested class so it can reach the JNI calls without holding the host. */
    class SaveTransport;
    /*
     * DocumentCopies' import copies over JNI (#832), from the import worker. The transport that calls them is a nested
     * class so it can, without holding the host.
     */
    class ImportTransport;
    /**
     * @brief DocumentCopies.copyImportDocument(): a DocumentCopy value, 0 when the call failed, and DocumentLocalFailed
     * without a held ContentResolver.
     */
    static int platformCopyImportDocument(qint64 request, const QString& reference, const QString& destPath,
                                          qint64 maxBytes);
    static void platformCancelImport(qint64 request);
    /** @brief DocumentCopies.importProgress(): bytes copied and declared size; -1, -1 when none runs or it failed. */
    static void platformImportProgress(qint64 request, qint64& bytes, qint64& total);
    /** @brief DocumentCopies.importName(); empty when it has none or the call failed. */
    static QString platformImportName(qint64 request);
    static bool platformImportNoSpace(qint64 request);
    static void platformForgetImport(qint64 request);
    /**
     * @brief DocumentCopies.probeImportDocument() (#831): its record (document_probe_record.h); empty without a held
     * ContentResolver or when the call failed.
     */
    static QString platformProbeImportDocument(qint64 request, const QString& reference, qint64 maxCount);
    /** @brief DecoderService.stopDecoder(), or stopDecoderForSwitch() when @p forSwitch (#786). */
    void requestServiceStop(bool forSwitch);
    /* Call recordings (#708) over JNI: RecordingShare, RecordingPlayback and RecordingExport. */
    /** @brief RecordingShare.roots(); empty when the call failed. */
    static QStringList platformRecordingRoots();
    /** @brief RecordingPlayback.play(): the play's generation, 0 when the call failed. */
    static int platformPlayRecording(const QString& path);
    /** @brief RecordingPlayback.play() with arrays (#909): the generation, 0 when refused or the call failed. */
    static int platformPlayRecordings(const PlaybackRequest& request);
    static void platformPausePlayback();
    static void platformResumePlayback();
    static void platformNextPlayback();
    static void platformPreviousPlayback();
    static void platformSeekPlaybackFor(qint64 token, qint64 positionMs);
    static void platformPausePlaybackFor(qint64 token);
    static void platformResumePlaybackFor(qint64 token);
    static void platformStopPlaybackGeneration(int generation);
    static void platformStopPlayback();
    /** @brief RecordingPlayback.status(): the status record (playback_status_record.h); empty when the call failed. */
    static QString platformPlaybackStatus();
    /** @brief RecordingPlayback.recheckSerial(): the recheck list's serial, or -1 when it cannot be read (#909). */
    static qint64 platformRecordingRecheckSerial();
    /** @brief RecordingPlayback.takeRecheck(): the paths found gone or changed since the last take, each once. */
    static QStringList platformTakeRecordingRecheck();
    /**
     * @brief RecordingExport.transfer() on the calling (worker) thread, with each file's size and modification time
     * as selected (@p expected) and the transfer's @p policy (a RecordingTransferPolicy): the result code, then the
     * paths it found gone; empty when the call failed.
     */
    static QStringList platformTransferRecordings(qint64 id, const QStringList& paths, const QStringList& names,
                                                  const QList<dsd_file_identity_t>& expected, const QString& reference,
                                                  bool zip, int policy, const QList<qint64>& fileIds);
    /** @brief RecordingExport.progress(): the source bytes written, -1 when transfer @p id is not running. */
    static qint64 platformRecordingTransferProgress(qint64 id);
    static void platformCancelRecordingTransfer(qint64 id);
    /** @brief RecordingShare.canShare(); false when the call failed. */
    static bool platformCanShareRecording(const QString& path);
    /**
     * @brief RecordingShare.stage() on the calling (worker) thread, then RecordingShare.offer() of its copy on the
     * Android main thread, not waited for. A share that fails in either is queued in RecordingShare
     * (platformTakeRecordingShareFailure()).
     * @return false when RecordingShare could not be asked, so nothing queued the failure.
     */
    static bool platformShareRecording(const QString& path, const QString& title);
    /** @brief RecordingShare.clean() on the calling (worker) thread: the share copies past their day go. */
    static void platformCleanRecordingShares();
    /** @brief DiagnosticsShare.clean() on the calling (worker) thread: the diagnostics share copies past their hour go,
     * an older build's among them (issue #800, D10). */
    static void platformCleanDiagnosticsShares();
    /**
     * @brief CaptureShare.offer() of @p paths as selected (@p expected) on the Android main thread, not waited for;
     * @p done gets its answer on @p context's thread (false when it could not be asked). False when nothing was asked,
     * and then @p done is never called.
     */
    static bool platformShareCapture(const QStringList& paths, const QList<dsd_file_identity_t>& expected,
                                     const QList<qint64>& fileIds, const QString& title, QObject* context,
                                     std::function<void(bool)> done);
    /** @brief RecordingShare.takeFailure(): the oldest share that failed after canShare(), or empty. */
    static QString platformTakeRecordingShareFailure();
    /**
     * @brief DecoderService.startDecoder() with @p argv for start attempt @p attempt, expecting
     * @p expectedStopGeneration and @p expectedForegroundEpoch (-1: none); returns its status (android/start_status.h):
     * kStartHandedOver, the platform's refusal of the START (#786 B2), kStartCallFailed, or the host's own
     * kStartNoContext or kStartBadArguments.
     */
    static int platformStartDecoder(const QStringList& argv, uint64_t attempt, qint64 expectedStopGeneration,
                                    qint64 expectedForegroundEpoch);
    /** @brief What the UI shows for a start that was not handed over with @p status; plain English, translatable. */
    static QString startRefusalText(int status);

    /** @brief What a GPS roam's start expects to hold until it runs (#786); -1 each for a start with none. */
    struct RoamExpectation {
        qint64 stopGeneration = -1;
        qint64 foregroundEpoch = -1;
    };

    /** @brief start() and startWithStopExpectation(): @p expects says whether @p expectation applies. */
    bool startAttempt(const QStringList& argv, bool expects, RoamExpectation expectation);
    /**
     * @brief Refuse a start with expectations before it begins: one with a value that could not be read (negative: a
     * start error), or one a user stop or leaving the foreground superseded (startSuperseded()). True when it refused.
     */
    bool refuseUnexpectedStart(RoamExpectation expectation);
    /** @brief Whether a user stop or leaving the foreground came after @p expectation (a failed read counts), now. */
    static bool roamSuperseded(RoamExpectation expectation);
    /**
     * @brief A start that was not handed over with @p status: a failure, unless it is a roam's (@p roam) superseded
     * since its expectation, which settles back to @p before with startSuperseded(). Always returns false.
     */
    bool refuseHandover(uint64_t attempt, int status, bool roam, RoamExpectation expectation,
                        const SessionPhaseTracker& before);
    /** @brief stop() and stopForSwitch(): the request goes to the service as a switch when @p forSwitch. */
    void stopSession(bool forSwitch);
    void setStartSuperseded(bool superseded);
    /** @brief DecoderService.userStopGeneration(); -1 when the call failed. */
    static qint64 platformUserStopGeneration();
    /** @brief LocationStream.foregroundEpoch(); -1 when the call failed. */
    static qint64 platformForegroundEpoch();
    /** @brief LocationStream.startStream() with the app's context, and stopStream(). */
    static void platformStartLocationStream();
    static void platformStopLocationStream();
    /** @brief LocationStream.pollStream(): its record, empty while it is stopped or when the call failed. */
    static QString platformPollLocationStream();
    /** @brief Emit locationStreamUpdate() for the feed's record when it reads and differs from the last one emitted. */
    void refreshLocationStream();
    /**
     * @brief DecoderService.retireAttempts(): no attempt up to @p through may run any more (#782). Synchronous, from
     * the Qt thread. True when the service had already taken attempt @p through past the point a retirement cancels
     * (it runs, or it ended on its own and its record says how); false when it never will run, and when the call
     * failed.
     */
    static bool platformRetireAttempts(uint64_t through);
    /** @brief UsbSourceManager.requestAccess() / requestAccessForSource(); the answer arrives through refresh(). */
    static void platformRequestAccess();
    static void platformRequestAccessForSource(const QString& source, const QString& serial);
    /** @brief DecoderService.acknowledgeReceiverEnding(): endings up to @p session stay acknowledged past this host. */
    static void platformAcknowledgeReceiverEnding(uint64_t session);
    QString serviceFailureText() const;
    /**
     * @brief Refuse start attempt @p attempt because the service is @p service_state, not IDLE: logged, and published
     * as kAttemptPreviousStopping unless a run is on screen (Starting or Running), which stays as it is. Always
     * returns false.
     */
    bool refuseStart(uint64_t attempt, const QByteArray& service_state);
    /** @brief Record a start that never reached the service. Always returns false. */
    bool failStart(const QString& reason);
    /**
     * @brief Latch the current attempt's own failure (#782): published as Failed with @p text and as
     * inputFailureKind() @p kind (an AttemptFailureKind, or 0 for none the UI words), over whatever the service's
     * records say, until the next start or a dismissal.
     */
    void setAttemptFailure(int kind, const QString& text);
    /** @brief Drop the previous attempt's failure for a start that goes ahead or a refusal of its own. */
    void clearAttemptFailure();
    /** @brief Retire the current attempt and drop its failure, then publish the phase the records give. */
    void dismissAttemptFailure();

    void setStatus(const QString& text);
    void refreshLocation();
    /**
     * @brief Make @p id the live document request (#829). One it replaces is cancelled on the platform and answered
     * documentPickCancelled(), queued; a record of its own that still comes is dropped. The caller publishes the
     * change (publishDocumentRequest()) once its platform call returned.
     */
    void beginDocumentRequest(qint64 id);
    /** @brief Answer @p id documentPickUnavailable(@p reason), queued, unless it is no longer the live request then. */
    void refuseDocumentRequestLater(qint64 id, const QString& reason);
    /** @brief Deliver every DocumentPicker record waiting, oldest first (android/document_pick_record.h). */
    void refreshDocumentPicks();
    /*
     * DocumentPicker over JNI, from the Qt thread. open() and create() hand the activity over only when Qt's context
     * is one; each is false when it was not, or when the call failed, so nothing will answer the request.
     */
    static bool platformOpenDocument(qint64 id);
    static bool platformSaveDocument(qint64 id, const QString& suggestedName, const QString& mimeType);
    static void platformCancelDocument(qint64 id);
    /** @brief DocumentPicker.pollResult(): the oldest record not yet read, or empty. */
    static QString platformPollDocumentPick();
    /**
     * @brief Emit documentRequestChanged() when whether a request is live differs from @p wasPending. An answer calls
     * it after its signal, so a slot that asks again from inside the answer leaves nothing changed to tell.
     */
    void publishDocumentRequest(bool wasPending);
    /**
     * @brief Offer the document IncomingDocuments holds (#831), taken first: a slot of the signal may run refresh()
     * again, and then finds none.
     */
    void refreshIncomingDocuments();
    /** @brief IncomingDocuments.take(): the URI waiting, once; empty when none waits or the call failed. */
    static QString platformTakeIncomingDocument();
    /*
     * DownloadsSave over JNI (#829), from any thread; none waits on a provider. start() hands it the held
     * ContentResolver and releases the app's leftover persisted grants on its own thread.
     */
    static void platformStartDownloads();
    /** @brief DownloadsSave.publishedName(); empty when the call failed. */
    static QString platformSavedDocumentName(const QString& reference);
    static void platformDiscardPendingDownload(const QString& reference);
    /**
     * @brief Hand request @p id, live, to FileBrowser through @p handOver, which is false when FileBrowser could not
     * take it; that is answered "failed", queued. An id that is not live (a closed session's) is never handed over.
     */
    qint64 startFileRequest(qint64 id, FileRequestKind kind, const std::function<bool(qint64)>& handOver);
    /**
     * @brief From the constructor: FileBrowser.start(), discard the records a host before this one left (its ids are
     * this host's too), and the first access reading.
     */
    void startFileBrowser();
    /** @brief From the destructor: cancel each live request in FileBrowser and close each open session there. */
    void endFileBrowser();
    /** @brief Read FileBrowser.accessState(); a reading that differs is published with fileAccessChanged(). */
    void readFileAccess();
    /** @brief Read the access state if FileBrowser asks, then deliver every record waiting, oldest first. */
    void refreshFileBrowser();
    /**
     * @brief Settle the request FileBrowser record @p text answers. A record for a live request that is malformed or of
     * another kind settles it "failed"; one with no readable id, or for a request already answered, is ignored.
     */
    void deliverFileRecord(const QString& text);
    /*
     * FileBrowser over JNI, from the Qt thread (decoder_host_android.cpp). None waits: reads run on FileBrowser's
     * workers and launches are posted to the Android main thread. Each request call is false when FileBrowser could not
     * take it, so nothing will answer it; requestAccess() is asked only when Qt's context is an activity.
     */
    /** @brief FileBrowser.start(), from the constructor: its volume callback and the process's groups. */
    static void platformStartFileBrowser();
    /** @brief FileBrowser.accessState() (StorageManager and package-manager reads, no filesystem); empty on failure. */
    static QString platformFileAccessState();
    /** @brief FileBrowser.takeAccessRefresh(): true once after a resume, a volume change or a permission answer. */
    static bool platformTakeFileAccessRefresh();
    static bool platformListRoots(qint64 id, qint64 session);
    static bool platformListFolder(qint64 id, qint64 session, const QString& rootKey, qint64 generation,
                                   const QString& path, const QString& kind, bool showAll);
    static bool platformListMore(qint64 id, qint64 session, qint64 snapshot, int offset);
    static bool platformCheckHandoff(qint64 id, qint64 session, const QString& rootKey, qint64 generation,
                                     const QString& reference);
    static bool platformRequestFileAccess(qint64 id);
    static void platformCancelFileRequest(qint64 id);
    static void platformCloseFileSession(qint64 session);
    /** @brief FileBrowser.pollRecord(): the oldest record not yet read, or empty. */
    static QString platformPollFileBrowser();
    void refreshPresentation();
    /** @brief Hands Qt the Activity's display density on the Android main thread; PresentationScale's push. */
    void startDisplayDensityPush();
    void refreshNotificationPermission();
    void refreshLocalDevice();
    /**
     * @brief Delivers an attach edge UsbSourceManager.takeAttachment() took, "<kind>:<device name>[:<serial>]":
     * attachedDeviceSerial() is set to its serial ("" when none), then localDeviceAttached() is emitted with the kind
     * and the name. An empty edge delivers nothing.
     */
    void deliverAttachment(const QString& taken);
    /** @brief Publish a phase; @p reason overrides the failure text when non-empty. */
    void setSessionPhase(SessionPhase phase, const QString& reason = QString());
    /** @brief Recompute receiverHealth() from the last record; true when it changed (the caller emits). */
    bool updateReceiverHealth();
    /** @brief A new start acknowledges the endings of sessions up to @p session; emits runResultChanged(). */
    void clearReceiverHealth(uint64_t session);
    /** @brief A new access request acknowledges the ending on screen once its session ended, never one to come. */
    void acknowledgeReceiverEnding();
    /** @brief Whether the native claim error belongs to the receiver that is ready now (B11). */
    bool deviceErrorApplies() const;

    bool m_primed = false;
    // #782: the start attempt this host follows (0: none), and its own failure while it stands. Records of older
    // sessions never replace it; the next start or a dismissal does.
    uint64_t m_attempt = 0;
    bool m_attempt_failed = false;
    int m_attempt_failure_kind = 0;
    QString m_attempt_failure_text;
    // #786: the latest start ended unrun, superseded by a user stop; the location feed was started (refresh() polls it)
    // and the last update emitted from it, less its fixAtMs (empty: none since the start or a record-less poll).
    bool m_start_superseded = false;
    // #786: the attempt a start with an expectation handed over, which retireRoamAttempt() retires (0: none).
    uint64_t m_roam_attempt = 0;
    RoamExpectation m_roam_expectation;
    // #786: the Stopping a stop began is a roaming switch's (stopForSwitch()); a user stop() or any other phase ends it.
    bool m_switch_stop = false;
    bool m_location_stream = false;
    QVariantMap m_location_stream_last;
    uint64_t m_adopted_idle_session = 0;
    uint64_t m_initialized_session = 0;
    int m_device_error = 0;
    // WP-D5: Retry acknowledges only the retained error of this session.
    uint64_t m_device_error_session = 0;
    uint64_t m_retried_device_session = 0;
    // #647 B11: the receiver the claim error came from; it is shown only while that receiver is the ready one.
    // #782: identified by the connection the session took (attachment and connection generation, from the session's
    // record) when the record names one, else by source and serial as before.
    uint64_t m_device_error_owner = 0;
    QString m_device_error_source;
    QString m_device_error_serial;
    QString m_device_error_device;
    qint64 m_device_error_epoch = 0;
    qint64 m_device_error_connection = 0;
    LocalDeviceState m_usb;
    // UsbSourceManager.attachedSource(), polled with the USB record.
    QString m_attached_source;
    // The serial the last delivered attach edge carried; empty when it carried none (#924).
    QString m_attached_serial;
    bool m_running = false;
    QString m_status = QStringLiteral("Idle");
    SessionPhaseTracker m_phase;
    SessionPhase m_published_phase = kSessionIdle;
    QString m_failure;
    // Display size: the font table, the keyboard inset and the density follow (presentation_scale.h).
    PresentationScale m_scale;
    int m_input_failure = 0;
    int m_input_error = 0;
    int m_terminal_reason = 0;
    // #647: the last record's ending (RunEndCause) and receiver (ReceiverSource); endings of sessions up to
    // m_health_cleared_session were acknowledged by a start or an access request, here or by a host before this one
    // (the service keeps the mark, as endingAcknowledged, across Activity recreation).
    uint64_t m_health_session = 0;
    int m_end_cause = 0;
    int m_receiver_source = 0;
    uint64_t m_health_cleared_session = 0;
    QVariantMap m_receiver_health = DecoderHost::healthyReceiver();
    QString m_audio_route = QStringLiteral("System default");
    /* Issue #800: animator duration scale 0 ("Remove animations"), read with the rest of the presentation. */
    bool m_reduced_motion = false;
    bool m_notification_permission_needed = false;
    // #708, #909: the open play's generation (0: nothing to poll, none or it ended), its mode and origin, and its
    // items in the platform's order, let go once it ends: the reading published then keeps what its item named.
    int m_playback_generation = 0;
    int m_playback_mode = PlaybackSingle;
    QString m_playback_origin;
    std::vector<PlaybackItem> m_playback_items;
    /* The recheck serial of the last record read; -1 before the first. */
    qint64 m_recheck_serial = -1;
    /* The app left the foreground (Suspended or Hidden) and has not come back yet. */
    bool m_app_away = false;
    // #708: the running transfer (0: none) with its total (-1 until the worker counted it).
    qint64 m_transfer_id = 0;
    qint64 m_transfer_total = -1;
    // The store holds of the shares queued on the transfer worker, released as each copy is made or fails, and at the
    // latest when this host goes.
    QSet<int> m_share_holds;
    // #829: the document request a DocumentPicker record may answer (0: none).
    qint64 m_document_request = 0;
    // #830: the last FileBrowser.accessState() read (the base host's reading before one), and the live requests
    // FileBrowser took, with the kind a record for each must be.
    QVariantMap m_file_access = DecoderHost::fileAccess();
    QHash<qint64, FileRequestKind> m_file_requests;
    // The sessions open in FileBrowser, closed there when this host goes.
    QSet<qint64> m_file_sessions;
    // The transfer jobs' way back to this host; cleared before it goes.
    std::shared_ptr<TransferLink> m_transfer_link = newTransferLink(this);
    // One transfer at a time, off the GUI thread. After the link it reaches the host through, so it goes first.
    std::unique_ptr<QThreadPool> m_transfer_worker = newTransferWorker();
    // Last, so it goes first: from then on no fill is queued to this host.
    SignInFillLink m_sign_in_fill_link{this};
};

#ifdef DSD_NEO_TEST_HOOKS
/** @brief Tests: how the transfer worker reads a capture file's device and inode; empty for the file system's. */
void decoder_host_android_test_capture_file_ids(std::function<int(const QString&, dsd_qt::CaptureFileIds*)> hook);
#endif

} // namespace dsd_android

#endif /* DSD_NEO_ANDROID_DECODER_HOST_ANDROID_H_ */
