// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Platform-free decoder lifecycle interface consumed by the Qt Quick UI.
 *
 * The shared UI never owns the engine. It drives this interface, and each platform
 * host implements it: on Android by relaying to the foreground service that owns the
 * engine thread, on desktop by owning that thread directly.
 *
 * Implementations must be safe to call from the Qt main thread only.
 */

#ifndef DSD_NEO_SRC_UI_QT_DECODER_HOST_H_
#define DSD_NEO_SRC_UI_QT_DECODER_HOST_H_

#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <atomic>
#include <cstdio>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "recording_selection_token.h"
#include "recording_sessions.h"

class QRect;

namespace dsd_qt {

class DocumentImportTransport;
class DocumentSaveTransport;

class DecoderHost : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString localDeviceSerial READ localDeviceSerial NOTIFY localDeviceChanged)
    Q_PROPERTY(QString localDeviceSource READ localDeviceSource NOTIFY localDeviceChanged)
    Q_PROPERTY(QString attachedDeviceSource READ attachedDeviceSource NOTIFY localDeviceChanged)
    Q_PROPERTY(bool running READ isRunning NOTIFY runningChanged)
    Q_PROPERTY(bool signalsSessionInitialized READ signalsSessionInitialized CONSTANT)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusTextChanged)
    Q_PROPERTY(SessionState sessionState READ sessionState NOTIFY sessionStateChanged)
    Q_PROPERTY(bool sessionActive READ sessionActive NOTIFY sessionStateChanged)
    Q_PROPERTY(bool transitioning READ transitioning NOTIFY sessionStateChanged)
    Q_PROPERTY(bool sessionStateKnown READ sessionStateKnown NOTIFY sessionStateKnownChanged)
    Q_PROPERTY(QString failureText READ failureText NOTIFY sessionStateChanged)
    Q_PROPERTY(bool localDeviceBrokered READ localDeviceBrokered CONSTANT)
    Q_PROPERTY(bool localDeviceReady READ localDeviceReady NOTIFY localDeviceChanged)
    Q_PROPERTY(QString localDeviceStatus READ localDeviceStatus NOTIFY localDeviceChanged)
    Q_PROPERTY(bool screenPolicySupported READ screenPolicySupported CONSTANT)
    Q_PROPERTY(bool locationSupported READ locationSupported CONSTANT)
    Q_PROPERTY(bool shareSupported READ shareSupported CONSTANT)
    Q_PROPERTY(bool documentPickerSupported READ documentPickerSupported CONSTANT)
    Q_PROPERTY(bool documentRequestPending READ documentRequestPending NOTIFY documentRequestChanged)
    Q_PROPERTY(bool incomingDocumentPending READ incomingDocumentPending NOTIFY incomingDocumentChanged)
    Q_PROPERTY(bool fileBrowserSupported READ fileBrowserSupported CONSTANT)
    Q_PROPERTY(QVariantMap fileAccess READ fileAccess NOTIFY fileAccessChanged)
    Q_PROPERTY(int localDeviceFailureKind READ localDeviceFailureKind NOTIFY localDeviceChanged)
    Q_PROPERTY(bool localDeviceRequestPending READ localDeviceRequestPending NOTIFY localDeviceChanged)
    Q_PROPERTY(QString localDeviceRequestedSource READ localDeviceRequestedSource NOTIFY localDeviceChanged)
    Q_PROPERTY(bool usesPlatformFontScaling READ usesPlatformFontScaling CONSTANT)
    Q_PROPERTY(qreal keyboardTop READ keyboardTop NOTIFY keyboardChanged)
    Q_PROPERTY(bool reportsKeyboard READ reportsKeyboard NOTIFY keyboardChanged)
    Q_PROPERTY(int fontRevision READ fontRevision NOTIFY typographyChanged)
    /* Issue #800: the platform asks for no animation (Android's "Remove animations"); the map's camera then jumps. */
    Q_PROPERTY(bool reducedMotion READ reducedMotion NOTIFY reducedMotionChanged)
    Q_PROPERTY(int inputFailureKind READ inputFailureKind NOTIFY runResultChanged)
    Q_PROPERTY(int inputFailureCode READ inputFailureCode NOTIFY runResultChanged)
    Q_PROPERTY(int terminalReason READ terminalReason NOTIFY runResultChanged)
    Q_PROPERTY(QVariantMap receiverHealth READ receiverHealth NOTIFY runResultChanged)
    Q_PROPERTY(QString audioRoute READ audioRoute NOTIFY audioRouteChanged)
    Q_PROPERTY(bool notificationPermissionNeeded READ notificationPermissionNeeded NOTIFY notificationPermissionChanged)
    /* Call recordings (issue #708): playback, export and share. */
    Q_PROPERTY(bool playbackSupported READ playbackSupported CONSTANT)
    Q_PROPERTY(QString playbackPath READ playbackPath NOTIFY playbackChanged)
    Q_PROPERTY(int playbackState READ playbackState NOTIFY playbackChanged)
    Q_PROPERTY(qint64 playbackPositionMs READ playbackPositionMs NOTIFY playbackPositionChanged)
    Q_PROPERTY(qint64 playbackDurationMs READ playbackDurationMs NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackError READ playbackError NOTIFY playbackChanged)
    /* The play's queue (issue #909): every reading from one platform record, published together on playbackChanged. */
    Q_PROPERTY(int playbackGeneration READ playbackGeneration NOTIFY playbackChanged)
    Q_PROPERTY(int playbackMode READ playbackMode NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackOrigin READ playbackOrigin NOTIFY playbackChanged)
    Q_PROPERTY(qint64 playbackToken READ playbackToken NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackKey READ playbackKey NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackTitle READ playbackTitle NOTIFY playbackChanged)
    Q_PROPERTY(qint64 playbackSize READ playbackSize NOTIFY playbackChanged)
    Q_PROPERTY(qint64 playbackMtimeSec READ playbackMtimeSec NOTIFY playbackChanged)
    Q_PROPERTY(int playbackMtimeNanos READ playbackMtimeNanos NOTIFY playbackChanged)
    Q_PROPERTY(int playbackCallIndex READ playbackCallIndex NOTIFY playbackChanged)
    Q_PROPERTY(int playbackCallCount READ playbackCallCount NOTIFY playbackChanged)
    Q_PROPERTY(int playbackPartOrdinal READ playbackPartOrdinal NOTIFY playbackChanged)
    Q_PROPERTY(int playbackPartCount READ playbackPartCount NOTIFY playbackChanged)
    Q_PROPERTY(bool playbackGap READ playbackGap NOTIFY playbackChanged)
    Q_PROPERTY(bool playbackInterrupted READ playbackInterrupted NOTIFY playbackChanged)
    Q_PROPERTY(bool playbackCanSeek READ playbackCanSeek NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackPausedReason READ playbackPausedReason NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackEndedReason READ playbackEndedReason NOTIFY playbackChanged)
    Q_PROPERTY(int playbackSkipped READ playbackSkipped NOTIFY playbackChanged)
    Q_PROPERTY(int playbackRefusals READ playbackRefusals NOTIFY playbackChanged)
    Q_PROPERTY(int playbackSkipNoticeCall READ playbackSkipNoticeCall NOTIFY playbackChanged)
    Q_PROPERTY(int playbackSkipNoticeCount READ playbackSkipNoticeCount NOTIFY playbackChanged)
    Q_PROPERTY(int playbackSeeksLanded READ playbackSeeksLanded NOTIFY playbackChanged)
    Q_PROPERTY(bool playbackCanNext READ playbackCanNext NOTIFY playbackChanged)
    Q_PROPERTY(QString playbackHoldPath READ playbackHoldPath NOTIFY playbackChanged)
    Q_PROPERTY(bool recordingExportSupported READ recordingExportSupported CONSTANT)
    Q_PROPERTY(bool showInFolderSupported READ showInFolderSupported CONSTANT)
    Q_PROPERTY(bool recordingTransferActive READ recordingTransferActive NOTIFY recordingTransferChanged)
    Q_PROPERTY(qint64 recordingTransferBytes READ recordingTransferBytes NOTIFY recordingTransferChanged)
    Q_PROPERTY(qint64 recordingTransferTotalBytes READ recordingTransferTotalBytes NOTIFY recordingTransferChanged)
    /* GPS site roaming (#786): the latest start ended unrun: a user stop or leaving the foreground came after it. */
    Q_PROPERTY(bool startSuperseded READ startSuperseded NOTIFY startSupersededChanged)
    /* GPS site roaming (#786): the Stopping on screen is a roaming switch's, which a user stop() still ends for good. */
    Q_PROPERTY(bool switchStopping READ switchStopping NOTIFY sessionStateChanged)
    Q_PROPERTY(bool closeQuits READ closeQuits CONSTANT)
    Q_PROPERTY(QStringList receiverKinds READ receiverKinds CONSTANT)
    Q_PROPERTY(bool stopsWhileStarting READ stopsWhileStarting CONSTANT)
    Q_PROPERTY(bool closingSlowly READ closingSlowly NOTIFY closingSlowlyChanged)

  public:
    /**
     * @brief What the UI is showing, as opposed to what the engine is doing.
     *
     * @c running alone cannot drive the screen: it is false both before a start has
     * landed and after one has failed, and those are different pictures. The values
     * are pinned because the Android host static_asserts them against its own
     * Qt-free copy (android/session_state_map.h).
     */
    enum SessionState { Idle = 0, Starting = 1, Running = 2, Stopping = 3, Failed = 4 };
    Q_ENUM(SessionState)

    enum LocalDeviceFailureKind {
        NoDeviceFailure = 0,
        DeviceBusy = 1,
        DeviceOpenFailed = 2,
        DeviceDetached = 3,
        DevicePermission = 4
    };
    Q_ENUM(LocalDeviceFailureKind)

    /**
     * @brief Document copy results (DocumentImportTransport::copy()). DocumentFailed: the document could not be read
     * (or the copy was aborted); DocumentLocalFailed: it could, but this device could not write the copy (its
     * destination could not be cleared, opened, written or committed). DocumentCancelled: the request the copy belongs
     * to was cancelled.
     */
    enum DocumentCopy {
        DocumentCopied = 0,
        DocumentTooLarge = 1,
        DocumentFailed = 2,
        DocumentLocalFailed = 3,
        DocumentCancelled = 4
    };

    /**
     * @brief What the call recording player is doing (issue #708). Stopped: nothing open. Preparing: opening
     * playbackPath. Failed: it could not play; playbackError says why. Starting (issue #909, R49): a start asked of the
     * platform's player and not acknowledged yet, so its controls offer Pause, but the position holds until it plays.
     */
    enum PlaybackState {
        PlaybackStopped = 0,
        PlaybackPreparing = 1,
        PlaybackPlaying = 2,
        PlaybackPaused = 3,
        PlaybackFailed = 4,
        PlaybackStarting = 5
    };
    Q_ENUM(PlaybackState)

    /**
     * @brief What a playRecordings() call plays (issue #909). Single: one recording, as playRecording(). Parts: a
     * sheet's parts of one call, in order. Playlist: History's calls, oldest first, each call's parts in order.
     */
    enum PlaybackMode { PlaybackSingle = 0, PlaybackParts = 1, PlaybackPlaylist = 2 };
    Q_ENUM(PlaybackMode)

    /**
     * @brief Every playback reading at once (issue #909), as one platform status record gives them. publishPlayback()
     * takes a whole one, so QML never sees one record's state beside another's item. See the readings' getters.
     */
    struct PlaybackReading {
        int generation = 0;
        int state = PlaybackStopped;
        qint64 positionMs = 0;
        qint64 durationMs = 0;
        QString error;
        int mode = PlaybackSingle;
        QString origin;
        QString path;
        QString title;
        QString key;
        qint64 size = -1;
        qint64 mtimeSec = 0;
        int mtimeNanos = 0;
        qint64 token = 0;
        int callIndex = -1;
        int callCount = 0;
        int partOrdinal = 0;
        int partCount = 0;
        bool gap = false;
        bool interrupted = false;
        bool canSeek = false;
        QString pausedReason;
        QString endedReason;
        int skipped = 0;
        int refusals = 0;
        int skipNoticeCall = -1;
        int skipNoticeCount = 0;
        int seeksLanded = 0;
        bool canNext = false;
    };

    /**
     * @brief How a recording export or save ended (recordingTransferFinished()). Missing: every file it named was
     * gone. Busy: another transfer was running. Unsupported: this host cannot write it (the base host has no zip).
     * Changed: a file it named is not the one selected any more (another size or modification time, a link, no file),
     * or the store read its storage again since the selection was made; nothing was kept, and the user exports again.
     * TooLarge (an I/Q capture's ZIP, issue #940): it would reach kCaptureZipLimitBytes, so it would need Zip64.
     * Incomplete (an I/Q capture's ZIP): the save failed after the document was written to, and its removal could not
     * be confirmed (the provider would not delete it), so a partial file may be left where the user picked.
     */
    enum RecordingTransferResult {
        TransferDone = 0,
        TransferFailed = 1,
        TransferCancelled = 2,
        TransferMissing = 3,
        TransferBusy = 4,
        TransferUnsupported = 5,
        TransferChanged = 6,
        TransferTooLarge = 7,
        TransferIncomplete = 8
    };
    Q_ENUM(RecordingTransferResult)

    /**
     * @brief What a transfer may leave out (issue #940), carried to the platform's writer. Recordings: a file found gone
     * is left out of the ZIP. CapturePair: an I/Q capture's two files, both required; each checked before and after it
     * is copied and both together again before the document is kept or a Download-folder row is published, and any
     * file missing, changed or short fails the whole transfer.
     */
    enum RecordingTransferPolicy { TransferPolicyRecordings = 0, TransferPolicyCapturePair = 1 };

    /** @brief A transfer's selection as its worker checks it (recording_selection_token.h). */
    using RecordingSelectionToken = dsd_qt::RecordingSelectionToken;

    explicit DecoderHost(QObject* parent = nullptr);
    ~DecoderHost() override;

    /*
     * Backup primitives (#580). Unlike the rest of this interface they are thread-agnostic: they touch no QObject
     * state, so a worker thread may call them. A transfer is not cancellable once it starts.
     */

    /**
     * @brief Close the app: a staged restore applies on the next launch, and on a desktop so does the window's close.
     * @return true when the platform is closing the app; the base host cannot and answers false.
     */
    Q_INVOKABLE virtual bool
    quitApp() {
        return false;
    }

    /** @brief Whether closing the window closes the app, as on a desktop: the UI then asks quitApp() for it. */
    virtual bool
    closeQuits() const {
        return false;
    }

    /** @brief Whether a start can still reach the decoder once the host told that it came to nothing, as on Android. */
    virtual bool
    startsComeLate() const {
        return true;
    }

    /** @brief The kinds of receiver this build opens, of "usb" (RTL-SDR), "airspy" and "rtltcp". */
    virtual QStringList
    receiverKinds() const {
        return {QStringLiteral("usb"), QStringLiteral("airspy"), QStringLiteral("rtltcp")};
    }

    /** @brief Whether stop() is taken in Starting too, so a source that never answers can be given up. */
    virtual bool
    stopsWhileStarting() const {
        return false;
    }

    /** @brief Whether the close quitApp() began takes too long to say nothing: keepClosing() waits on, closeNow() does not. */
    virtual bool
    closingSlowly() const {
        return false;
    }

    Q_INVOKABLE virtual void
    keepClosing() {}

    Q_INVOKABLE virtual void
    closeNow() {}

    /**
     * @brief Whether a decoder engine outside this UI's view is starting or running.
     *
     * Asked right before a restore commits and before the startup apply changes anything. The base host owns no
     * out-of-process engine and answers false.
     */
    virtual bool
    engineBusy() const {
        return false;
    }

    /**
     * @brief Copy @p sourcePath into the document @p reference chose: the base host's recording save.
     *
     * The base host takes a file:// URL or a plain absolute path and writes it private, through QSaveFile, so a
     * failure leaves no partial document. Picked documents are read, and the backup saved, through the document
     * transport (importTransport()).
     */
    bool copyFileToDocument(const QString& sourcePath, const QString& reference) const;

    /**
     * @brief Stop every document copy in progress and refuse new ones, for the rest of the process.
     *
     * Only teardown calls it (BackupModel's destructor, and the Android host's closeRecordingWork() while a recording
     * transfer runs), so that a copy a slow document provider holds cannot keep the UI thread waiting while the app
     * closes. The export writer (#826) aborts its own save transport at teardown instead, which on Android raises the
     * same process-wide platform abort. Sticky: no document copy succeeds afterwards. A copy it stops fails
     * (DocumentFailed, or false). The base host's copies then leave no destination file. A host's save into a document
     * provider may leave the document partly written (Android skips the delete after an abort, because the delete is
     * one more provider call that could hold teardown); such a document never opens as a backup, since the envelope's
     * length and tag are checked. The base host raises a flag its copies check before every chunk and aborts every
     * import and save transport it handed out; a host that runs transfers of its own stops them too and calls this
     * base.
     */
    virtual void abortDocumentTransfers();

    /**
     * @brief A new transport for the import copies (#832), which may outlive this host.
     *
     * The base host's copies local files (file:// URLs and absolute paths). The transport never calls back into the
     * host, so the import worker may keep it, and finish a copy, after the host is gone. abortDocumentTransfers()
     * aborts every transport handed out, and one handed out after it starts aborted. A host with a transport of its
     * own returns it through keepImportTransport().
     */
    virtual std::shared_ptr<DocumentImportTransport> importTransport() const;

    /**
     * @brief A new transport for the export saves (#826), which may outlive this host.
     *
     * The base host's saves write local documents (file:// URLs and absolute paths), as copyFileToDocument() does. The
     * transport never calls back into the host, so the export writer may keep it, and finish a save, after the host is
     * gone. abortDocumentTransfers() aborts every transport handed out, and one handed out after it starts aborted. A
     * host with a transport of its own returns it through keepSaveTransport().
     */
    virtual std::shared_ptr<DocumentSaveTransport> saveTransport() const;

    virtual bool
    usesPlatformFontScaling() const {
        return false;
    }

    virtual qreal
    keyboardTop() const {
        return -1;
    }

    /**
     * @brief Whether keyboardTop() is the platform's own word on the on-screen keyboard (issue #909): -1 then means
     * hidden, and the UI does not ask Qt's input method. True only while the host can read the keyboard, so a host
     * that cannot (the base host, or Android without its reader) leaves Qt's as the fallback; changes on
     * keyboardChanged.
     */
    virtual bool
    reportsKeyboard() const {
        return false;
    }

    virtual int
    fontRevision() const {
        return 0;
    }

    /** @brief Whether the platform asks apps not to animate (issue #800). A desktop host has no such setting. */
    virtual bool
    reducedMotion() const {
        return false;
    }

    Q_INVOKABLE virtual qreal
    fontPixelSize(qreal sp) const {
        return sp;
    }

    Q_INVOKABLE virtual void
    setDarkAppearance(bool dark) {
        (void)dark;
    }

    Q_INVOKABLE virtual void
    requestNotificationPermission() {}

    virtual bool
    notificationPermissionNeeded() const {
        return false;
    }

    /**
     * @brief The licences screen's first section: where the source code of the Qt version built with is, and whether
     * the package carries Qt (licenseFiles()) or the computer has its own.
     */
    Q_INVOKABLE QString qtSourceNotice() const;
    /**
     * @brief The license and notice files the package carries, as the names noticeDirectory()'s index gives them
     * (notice-index.txt, one path under the folder per line), in its order; none without a folder or an index.
     *
     * The packaging writes the index from the files it staged, so the list is what the package carries.
     */
    Q_INVOKABLE QStringList licenseFiles() const;
    /**
     * @brief The text of @p name, one of licenseFiles(), read when asked. A name the index does not give, a path out
     * of the folder or a file the package lacks reads as a line saying the file is missing.
     */
    Q_INVOKABLE QString licenseFileText(const QString& name) const;
    Q_INVOKABLE bool copyText(const QString& text) const;

    virtual int
    inputFailureKind() const {
        return 0;
    }

    virtual int
    inputFailureCode() const {
        return 0;
    }

    virtual int
    terminalReason() const {
        return 0;
    }

    /**
     * @brief Why the current or last session's receiver ended, scoped to that session (#647).
     *
     * {state, source, session}: @c state is "ok", "lost" (the receiver was unplugged) or "failed" (it stopped
     * delivering samples); @c source names the session's receiver ("usb" for an RTL-SDR, "airspy") and @c session
     * the service run, both empty (and 0) while the state is "ok". A host that reports it clears it to "ok" on a new
     * start and on a new access request. Hosts with no brokered receiver always answer healthyReceiver().
     */
    virtual QVariantMap
    receiverHealth() const {
        return healthyReceiver();
    }

    /** @brief The receiverHealth() of a session whose receiver did not end. */
    static QVariantMap
    healthyReceiver() {
        return {{QStringLiteral("state"), QStringLiteral("ok")},
                {QStringLiteral("source"), QString()},
                {QStringLiteral("session"), qlonglong(0)}};
    }

    /**
     * @brief The folders call recordings live in, preferred first (issue #708): new recording folders go to the first
     * one available.
     *
     * Every root the host knows, a root whose storage is not mounted right now included, so the recording store can
     * tell storage that is away from recordings that were deleted; the last is the fallback in the app's own storage.
     * The base host keeps them in one root, "Call recordings" in the app data folder.
     */
    virtual QStringList recordingRoots() const;

    /*
     * Call recording playback (issue #708, D6/D7/D10; queues #909). One play at a time, beside the live audio: one
     * recording (PlaybackSingle), a sheet's parts of one call (PlaybackParts) or History's playlist (PlaybackPlaylist).
     * The platform's player runs it and publishes what it does through publishPlayback(); a host without one answers
     * playbackSupported() false and every play fails with "unsupported".
     *
     * playbackError is empty, or why the play failed, for the UI to word: "missing" (the file is gone; the recording
     * store is told), "unavailable" (the platform would not give the app audio now, e.g. during a phone call),
     * "unsupported", or "failed" (it could not be read, or a playlist could not start or play anything).
     *
     * The other readings come from the same platform record and change together on playbackChanged; only the position
     * moves alone (playbackPositionChanged). playbackGeneration names the play they describe (0: none): it stays on an
     * ended play's last reading (playbackEndedReason says how it ended) until the next play or a stop. Generation 0
     * with Preparing is a sheet's single play starting, published before the platform is asked (so the store holds its
     * file first); the platform's generation follows once it takes it. playbackToken names the recording open now (0:
     * none); every open is under a new token, a Previous that starts the same file again included (a platform player
     * is never reused), so a command carrying the token of a gesture begun on another open is dropped
     * (seekPlaybackFor() and its kin).
     * playbackPath, playbackTitle and playbackKey are the open item's path, call name and History row uid, as the play
     * listed them, and playbackSize, playbackMtimeSec and playbackMtimeNanos the file's identity as the play listed it
     * (the recording store's indexed identity; size -1 for a single recording's play, which names its file by path
     * alone). playbackCallIndex and playbackCallCount place its call in the play (-1 and 0: none);
     * playbackPartOrdinal and playbackPartCount place the part among all its call's recordings (0: none).
     * playbackGap: the one-second pause after a call's last part. playbackInterrupted: halted for another app's audio
     * (a phone call, a navigation prompt), carrying on by itself after. playbackCanSeek: a seek would move it now.
     * playbackPausedReason: "", or why nothing is wanted ("user", "noisy" for headphones unplugged, "background",
     * "focus", or "unavailable": a resume the platform refused the audio, in any mode, which stays paused with no
     * error). playbackEndedReason: "" while open, else "finished", "stopped" (from the notification or
     * another surface), "focus" (another app started playing), "timeout" (ten minutes paused), "unplayable" (no
     * recording could be played), "start" (the playlist could not start) or "failed". playbackSkipped: the recordings
     * this play found unplayable and skipped. playbackRefusals: the audio requests the platform refused this play, so
     * a refusal read again (the same paused reading) is still news. playbackSkipNoticeCall and
     * playbackSkipNoticeCount: the call (an index as playbackCallIndex) that played after recordings were skipped and
     * how many, while that call is the one playing (-1 and 0: none); the player keeps it, so it names the right call
     * whatever was seen in between. playbackSeeksLanded: the seeks this play's player has confirmed landing (#909
     * R56), which moves only when the latest seek lands, so a position read before a seek reached the player is never
     * taken for its landing (0 on a host whose seeks have no confirmation). playbackCanNext: whether Next would act,
     * by the player's own rule (a later call not already known failed, #909); false with no queue.
     * playbackHoldPath: the file the recording store holds from deletes while it plays; only a single recording's play
     * holds one (empty for parts and playlists, which hold no files).
     */
    virtual bool
    playbackSupported() const {
        return false;
    }

    QString
    playbackPath() const {
        return m_playback.path;
    }

    int
    playbackState() const {
        return m_playback.state;
    }

    qint64
    playbackPositionMs() const {
        return m_playback.positionMs;
    }

    qint64
    playbackDurationMs() const {
        return m_playback.durationMs;
    }

    QString
    playbackError() const {
        return m_playback.error;
    }

    int
    playbackGeneration() const {
        return m_playback.generation;
    }

    int
    playbackMode() const {
        return m_playback.mode;
    }

    QString
    playbackOrigin() const {
        return m_playback.origin;
    }

    qint64
    playbackToken() const {
        return m_playback.token;
    }

    QString
    playbackKey() const {
        return m_playback.key;
    }

    QString
    playbackTitle() const {
        return m_playback.title;
    }

    qint64
    playbackSize() const {
        return m_playback.size;
    }

    qint64
    playbackMtimeSec() const {
        return m_playback.mtimeSec;
    }

    int
    playbackMtimeNanos() const {
        return m_playback.mtimeNanos;
    }

    int
    playbackCallIndex() const {
        return m_playback.callIndex;
    }

    int
    playbackCallCount() const {
        return m_playback.callCount;
    }

    int
    playbackPartOrdinal() const {
        return m_playback.partOrdinal;
    }

    int
    playbackPartCount() const {
        return m_playback.partCount;
    }

    bool
    playbackGap() const {
        return m_playback.gap;
    }

    bool
    playbackInterrupted() const {
        return m_playback.interrupted;
    }

    bool
    playbackCanSeek() const {
        return m_playback.canSeek;
    }

    QString
    playbackPausedReason() const {
        return m_playback.pausedReason;
    }

    QString
    playbackEndedReason() const {
        return m_playback.endedReason;
    }

    int
    playbackSkipped() const {
        return m_playback.skipped;
    }

    int
    playbackRefusals() const {
        return m_playback.refusals;
    }

    int
    playbackSeeksLanded() const {
        return m_playback.seeksLanded;
    }

    bool
    playbackCanNext() const {
        return m_playback.canNext;
    }

    int
    playbackSkipNoticeCall() const {
        return m_playback.skipNoticeCall;
    }

    int
    playbackSkipNoticeCount() const {
        return m_playback.skipNoticeCount;
    }

    /**
     * @brief The path of a single recording's play while it is open (Preparing, Starting, Playing or Paused), else
     * empty.
     */
    QString playbackHoldPath() const;

    /** @brief The whole reading published last. */
    const PlaybackReading&
    playback() const {
        return m_playback;
    }

    /**
     * @brief Play the call recording at @p path from its start, replacing the one playing.
     *
     * Not virtual: it routes through the virtuals a platform overrides. A file that is gone, or a host with no player,
     * first stops what plays (stopPlayback()) and then fails; a file that is there is published Preparing and handed
     * to beginPlayback(), which replaces what plays.
     */
    Q_INVOKABLE void playRecording(const QString& path);

    /**
     * @brief playRecording() for a sheet that owns the play it starts (issue #909): the same play, and its generation,
     *        above 0, once the platform took it; 0 when it failed at once (unsupported, refused).
     *
     * A file that is gone is refused before the play is taken: what plays plays on, nothing is published, the store is
     * asked to look again (recordingFilesMissing()) and the answer is 0.
     */
    Q_INVOKABLE int playRecordingOwned(const QString& path);

    /**
     * @brief Play @p items in order as @p mode (a PlaybackMode), started from @p origin ("history" for History's
     *        playlist), replacing what plays.
     *
     * Each item is a map: `path`, `size`, `mtimeSec` and `mtimeNanos` (the file as the recording store indexed it;
     * one found another file at its turn is not played), `call` (the call's index in @p items, from 0), `partOrdinal`
     * and `partCount` (its part's place among all the call's recordings, from 1, and their number), `title` and `line`
     * (the call's name, and its start in local time, "yyyy-MM-dd hh:mm", empty when not known) and `key` (its History
     * row uid).
     *
     * Refused, changing nothing (what plays plays on), unless @p items is not empty, every item names a path, the
     * calls run from 0 up without a hole (each item's call the one before's or the next), @p mode is a PlaybackMode, a
     * Parts play is one call and a Single play one item, every item's part numbering is within its count (`partOrdinal`
     * from 1 up to `partCount`, each 1 when absent or holding no value), and every item of a Parts or Playlist play
     * names its identity (`size` a number from 0, `mtimeSec` a number, `mtimeNanos` one from 0 to 999,999,999, as the
     * store lists them) (playbackItemsValid()). Each of those numbers, and `call`, is a whole number (an integer, a
     * double with no fraction, or decimal text and nothing else), read in 64 bits before it is narrowed (R80).
     * The play is accepted once the platform takes it: from then on it has replaced what played, and every later
     * failure, even one at its start, is its own (published under its generation).
     *
     * @return The play's generation, above 0, once accepted; 0 when refused, with what played left playing. The base
     *         host has no player: it publishes the first item's path Failed "unsupported" and returns 0.
     */
    Q_INVOKABLE virtual int playRecordings(const QVariantList& items, int mode, const QString& origin);

    /** @brief Whether playRecordings() would take @p items as @p mode (see there). */
    static bool playbackItemsValid(const QVariantList& items, int mode);

    /* Queue-wide: whatever plays now, from the bar or a sheet that owns the play. */
    Q_INVOKABLE virtual void
    pausePlayback() {}

    Q_INVOKABLE virtual void
    resumePlayback() {}

    /** @brief The next call's first part, at once (also from the gap); parts and playlists only. */
    Q_INVOKABLE virtual void
    nextPlayback() {}

    /** @brief Restart the call, or go to the one before (the player's Previous rule); parts and playlists only. */
    Q_INVOKABLE virtual void
    previousPlayback() {}

    /** @brief Seek the recording open now; seekPlaybackFor() with the token of the reading published last. */
    Q_INVOKABLE virtual void
    seekPlayback(qint64 positionMs) {
        (void)positionMs;
    }

    /*
     * Item commands (issue #909): each carries the playbackToken read when its gesture began. A host with a player
     * forwards one only while that token is the one open, and otherwise drops it with no change shown (the overrides'
     * contract); the base host has no player and ignores them.
     */
    Q_INVOKABLE virtual void
    seekPlaybackFor(qint64 token, qint64 positionMs) {
        (void)token;
        (void)positionMs;
    }

    Q_INVOKABLE virtual void
    pausePlaybackFor(qint64 token) {
        (void)token;
    }

    Q_INVOKABLE virtual void
    resumePlaybackFor(qint64 token) {
        (void)token;
    }

    /**
     * @brief Stop play @p generation, and only it: one already ended, or replaced by a newer play, is left alone. The
     * base host stops what plays when @p generation is the one its readings name and it is still open.
     */
    Q_INVOKABLE virtual void stopPlaybackGeneration(int generation);

    /** @brief Close what plays. A host with a player stops it and calls this base, which publishes it. */
    Q_INVOKABLE virtual void stopPlayback();

    /*
     * Call recording export, save and share (issue #708, D9). The recording store resolves what to send and holds
     * those files (RecordingStore::selectForExport() / selectRecordings()); the host writes them into the document the
     * user picked (@p reference, a file:// URL or a platform document URI) and then emits recordingTransferFinished()
     * with that selection, exactly once for every call, a refused one included, so the store can let the files go.
     * One transfer runs at a time.
     */
    virtual bool
    recordingExportSupported() const {
        return false;
    }

    bool
    recordingTransferActive() const {
        return m_transferSelection >= 0;
    }

    qint64
    recordingTransferBytes() const {
        return m_transferBytes;
    }

    qint64
    recordingTransferTotalBytes() const {
        return m_transferTotalBytes;
    }

    /**
     * @brief Write the recordings of @p selection into one zip, @p reference.
     * @return Whether the export began; recordingTransferFinished() follows either way.
     */
    Q_INVOKABLE bool exportRecordings(const QVariantMap& selection, const QString& reference);
    /**
     * @brief Copy the one recording of @p selection, as it is, into @p reference.
     * @return Whether the save began; recordingTransferFinished() follows either way.
     */
    Q_INVOKABLE bool saveRecording(const QVariantMap& selection, const QString& reference);

    /** @brief Whether the window offers showInFolder(): on a computer, which has a file manager and exports nothing. */
    virtual bool
    showInFolderSupported() const {
        return false;
    }

    /**
     * @brief Have the system's file manager come up with the folder of the file @p path, and with the file picked out
     * where the system can do that. showInFolderFailed() follows, at once or later, when the folder is not there or the
     * system says that nothing was started. A program that starts and then shows nothing is not noticed.
     *
     * The file is looked at on the calling thread, as for a play: storage that does not answer holds the window up.
     */
    Q_INVOKABLE virtual void
    showInFolder(const QString& path) {
        (void)path;
    }

    /** @brief Stop the running export or save; it finishes as TransferCancelled. Hosts that run one override it. */
    Q_INVOKABLE virtual void
    cancelRecordingTransfer() {}

    /**
     * @brief Save the I/Q capture pair of @p selection (CaptureStore::selectForTransfer()) as one ZIP into
     * @p reference, issue #940: its two entries under their own names, as TransferPolicyCapturePair. It runs as the
     * one transfer call recordings use too (recordingTransferActive(), the progress, cancelRecordingTransfer()), and
     * ends with captureTransferFinished(), exactly once, a refused one included: Busy behind another transfer,
     * Unsupported without a ZIP writer, TooLarge for a ZIP that would need Zip64, Failed for a selection the capture
     * store does not hold (setCaptureSelectionLookup()). Only @p selection's `selection` id is read: the files and their
     * exact identities come from the store, never through QML.
     * @return Whether the save began.
     */
    Q_INVOKABLE bool saveCapture(const QVariantMap& selection, const QString& reference);
    /**
     * @brief Hand both files of the I/Q capture of @p selection to another app (shareSupported()), titled @p title,
     * read-only and without a copy; the platform checks the pair just before. Ends with captureShareFinished(),
     * exactly once.
     * @return Whether the platform was asked.
     */
    Q_INVOKABLE bool shareCapture(const QVariantMap& selection, const QString& title);

    /**
     * @brief An I/Q capture selection's files as the capture store holds them, by selection id: the data file and its
     * sidecar, their entry names, their size and time, and their device and inode (two numbers a file, 0 where the
     * platform reports no file index), kept native so no 64-bit value goes through JavaScript.
     */
    struct CaptureTransferFiles {
        QStringList paths;
        QStringList names;
        QList<dsd_file_identity_t> expected;
        QList<qint64> fileIds;
    };

    /** @brief How the host reads a selection's files from the capture store (CaptureStore::transferFiles()): false for
     * a selection it does not hold. None set: no capture is saved or shared. */
    void setCaptureSelectionLookup(std::function<bool(int, CaptureTransferFiles*)> lookup);

    /**
     * @brief Hand the call recording at @p path to another app (shareSupported()), titled @p title.
     *
     * Only a finished recording the store manages (setRecordingIndex()) is shared; a missing one is reported.
     * @return Whether the platform took it.
     */
    Q_INVOKABLE bool shareRecording(const QString& path, const QString& title);

    /** @brief Which paths are call recordings the store manages (shareRecording() shares nothing else). */
    void setRecordingIndex(std::function<bool(const QString&)> indexed);
    /** @brief Whether a selection may still be transferred (RecordingStore::selectionToken()): false refuses its export
     * or save as TransferChanged; true fills the token its transfer checks again on its own thread. None set: every
     * selection may, with a token that always stands. */
    void setRecordingSelectionCheck(std::function<bool(int, RecordingSelectionToken*)> current);
    /**
     * @brief How the host holds a recording the store manages while it works on it outside a selection (a share's
     * copy, queued behind an export): @p hold returns the store's selection for a path (0: not held), @p release lets
     * it go (RecordingStore::selectPath(), releaseSelection()).
     */
    void setRecordingHold(std::function<int(const QString&)> hold, std::function<void(int)> release);

    /*
     * The app's own document picker (issue #829). The QML picker uses it where documentPickerSupported() is true and
     * Qt's FileDialog elsewhere. A request returns a new id, and the host answers it later with exactly one of
     * documentPicked(), documentPickCancelled() or documentPickUnavailable(), never before the request returns, so a
     * caller that stores the id first always sees its answer. A newer request supersedes a pending one, which is
     * answered documentPickCancelled(). @c reference is a plain string (a file:// URL or a platform document URI)
     * that callers pass on as it is, never through QUrl. Call these on the Qt thread, except
     * discardPendingDownload().
     */
    virtual bool
    documentPickerSupported() const {
        return false;
    }

    /**
     * @brief Ask the user for a document to read.
     *
     * The base host has no picker: it answers documentPickUnavailable(id, "unsupported"), queued.
     * @return The request's id, larger than every id this host returned before.
     */
    Q_INVOKABLE virtual qint64 requestOpenDocument();

    /**
     * @brief Ask the user where to write a new document, offering @p suggestedName of type @p mimeType.
     *
     * The base host answers as requestOpenDocument() does.
     * @return The request's id.
     */
    Q_INVOKABLE virtual qint64 requestSaveDocument(const QString& suggestedName, const QString& mimeType);

    /**
     * @brief Forget request @p requestId: no answer for it follows. Unknown and answered ids are ignored.
     *
     * The base host drops the "unsupported" answer it has queued for the id.
     */
    Q_INVOKABLE virtual void cancelDocumentRequest(qint64 requestId);

    /**
     * @brief The name a finished write into @p reference got in the Download folder, empty when the host has none.
     *
     * Only a save the host answered with inDownloads, and then wrote, has one; the lookup does no I/O. The base host
     * has none.
     */
    Q_INVOKABLE virtual QString
    savedDocumentName(const QString& reference) const {
        (void)reference;
        return QString();
    }

    /**
     * @brief Drop @p reference, a save answered with inDownloads that will never be written.
     *
     * Safe from any thread, and never blocks. The base host writes nothing to the Download folder, so it has nothing
     * to drop.
     */
    Q_INVOKABLE virtual void
    discardPendingDownload(const QString& reference) {
        (void)reference;
    }

    /** @brief Whether a request of this host waits for its answer (documentRequestChanged()); the base host: false. */
    virtual bool
    documentRequestPending() const {
        return false;
    }

    /*
     * A document another app opened with this one, or shared to it (issue #831): the platform offers its reference, a
     * plain string as documentPicked()'s, and the UI takes it when it is free to. One waits at a time; a newer one
     * replaces one not yet taken. The base host never offers one. Call these on the Qt thread.
     */
    bool
    incomingDocumentPending() const {
        return !m_incomingDocument.isEmpty();
    }

    /**
     * @brief The newest reference waiting, once, which leaves none waiting; empty, with no signal, when none waits.
     * One the platform received since its last offer (newerIncomingDocument()) replaces the slot's first.
     */
    Q_INVOKABLE QString takeIncomingDocument();

    /*
     * The app's own file browser (issue #830). Call every member on the Qt thread. The browser opens a session first
     * and names it in each request; a request returns a new id (from the picker's sequence) and is answered later,
     * never inside the call, exactly once, on its kind's signal: fileRootsListed(), folderListed() (listings and
     * pages), fileHandoffChecked() or fileAccessRequestDone(). cancelFileRequest(), closeFileBrowserSession() and a
     * superseding request retire a request at once and answer it "cancelled", queued, also when another answer was
     * already queued for it; a platform answer that comes for a retired id is dropped. A session has one listing or
     * page at a time (a new one supersedes it), the app one access request (a second call in an open session returns
     * the one pending), and a request naming a session that is closed or unknown is answered "cancelled". The base
     * host has no browser: sessions open, and every request is answered "unsupported", queued.
     */
    /** @brief Whether this host has the file browser; also the capability for same-tree companions and local replay
     * copies. The base host has none. */
    virtual bool
    fileBrowserSupported() const {
        return false;
    }

    /**
     * @brief What storage the browser may read: {declared, granted, route ("settings", "permission" or "none"),
     * apiLevel, rootsGeneration}. fileAccessChanged() follows a change. The base host: {false, false, "none", 0, 0}.
     */
    virtual QVariantMap fileAccess() const;

    /** @brief Read fileAccess() again now (the browser opens, Refresh); the base host has nothing to read. */
    Q_INVOKABLE virtual void
    refreshFileAccess() {}

    /** @brief Open a browser session: the token every request names; larger than every id returned before. */
    Q_INVOKABLE virtual qint64 openFileBrowserSession();

    /** @brief Close session @p sessionId: each of its pending requests is answered "cancelled", later ones too. */
    Q_INVOKABLE virtual void closeFileBrowserSession(qint64 sessionId);

    /** @brief List the roots: fileRootsListed(id, {status, generation, roots}). */
    Q_INVOKABLE virtual qint64 requestFileRoots(qint64 sessionId);

    /**
     * @brief List @p path in root @p rootKey as of roots @p generation, filtered by @p filter ({kind: "csv", "backup"
     * or "replay", showAll}): folderListed(id, {status, snapshot, offset, entries, more, hiddenByFilter,
     * hiddenByName}), hiddenByName counting the items left out because their names are not valid UTF-8.
     */
    Q_INVOKABLE virtual qint64 requestFolderListing(qint64 sessionId, const QString& rootKey, qint64 generation,
                                                    const QString& path, const QVariantMap& filter);

    /** @brief The page of listing @p snapshot from @p offset: folderListed(), as a listing is answered. */
    Q_INVOKABLE virtual qint64 requestMorePage(qint64 sessionId, qint64 snapshot, int offset);

    /**
     * @brief Check that @p reference, a file listed in root @p rootKey as of @p generation, may be opened:
     * fileHandoffChecked(id, {ok, reference, name, reason}).
     */
    Q_INVOKABLE virtual qint64 requestFileHandoff(qint64 sessionId, const QString& rootKey, qint64 generation,
                                                  const QString& reference);

    /** @brief Ask the platform for storage access: fileAccessRequestDone(id, outcome). */
    Q_INVOKABLE virtual qint64 requestFileAccess(qint64 sessionId);

    /** @brief Retire request @p requestId: answered "cancelled", queued. Answered and unknown ids are ignored. */
    Q_INVOKABLE virtual void cancelFileRequest(qint64 requestId);

    virtual QString
    audioRoute() const {
        return QStringLiteral("System default");
    }

    Q_INVOKABLE QVariantMap documentInfo(const QString& path) const;

    /** @brief Whether the engine is running; initialization may still be pending. */
    virtual bool isRunning() const = 0;

    /**
     * @brief Whether sessionInitialized() reports successful engine initialization.
     *
     * Running can precede tuner/file initialization on these hosts, so recency
     * bookkeeping must wait for the signal. Running can also precede the decoder's
     * command admission there, so a command submitted on that edge can be refused;
     * the signal follows admission. Other hosts use Running as their readiness
     * edge. This capability is constant for the lifetime of a host.
     */
    virtual bool
    signalsSessionInitialized() const {
        return false;
    }

    /** @brief Short human-readable host state (also used for platform notifications). */
    virtual QString statusText() const = 0;

    /**
     * @brief Lifecycle phase the UI branches on.
     *
     * The default collapses to the two states a host with no transition reporting can
     * distinguish; hosts that own a real state machine override it.
     */
    virtual SessionState
    sessionState() const {
        return isRunning() ? Running : Idle;
    }

    /**
     * @brief Whether a session is on screen — starting, decoding or winding down.
     *
     * This is the monitoring-view predicate: the status and event panes exist exactly
     * while it is true, so a start that is still coming up already has somewhere to
     * report progress.
     */
    bool
    sessionActive() const {
        const SessionState state = sessionState();
        return state == Starting || state == Running || state == Stopping;
    }

    /**
     * @brief Whether sessionState() reflects the decoder yet (issue #708).
     *
     * A host that learns its session state by polling (Android asks the decoder service) does not know it until its
     * first poll, so a session already running when the UI loads first reads as Idle. sessionStateKnownChanged()
     * fires when it turns true. Hosts that always know answer true.
     */
    virtual bool
    sessionStateKnown() const {
        return true;
    }

    /** @brief Whether the session is mid-transition, so the primary action must wait. */
    bool
    transitioning() const {
        const SessionState state = sessionState();
        return state == Starting || state == Stopping;
    }

    /**
     * @brief Why the last start failed, or empty when it did not.
     *
     * A start that dies inside the platform layer otherwise leaves nothing on screen
     * but a return to idle, which reads as "nothing happened".
     */
    virtual QString
    failureText() const {
        return QString();
    }

    /**
     * @brief Whether this platform has to broker access to a directly attached SDR.
     *
     * An Android app cannot open a USB device itself: the host obtains a descriptor,
     * with a permission prompt in between, and hands it to the engine. Hosts that let
     * the engine open the device directly answer false, and the UI then offers the
     * local-device input with no extra gesture.
     */
    virtual bool
    localDeviceBrokered() const {
        return false;
    }

    /** @brief Whether a directly attached SDR can be used right now. */
    virtual bool
    localDeviceReady() const {
        return true;
    }

    /** @brief Short human-readable state of the directly attached SDR. */
    virtual QString
    localDeviceStatus() const {
        return QString();
    }

    /**
     * @brief Whether setScreenPolicy() does anything on this platform.
     *
     * The Settings screen hides the Screen rows when it does not: a setting that
     * persists but changes nothing is worse than no setting.
     */
    virtual bool
    screenPolicySupported() const {
        return false;
    }

    virtual bool
    locationSupported() const {
        return false;
    }

    /**
     * @brief The location access this app has now: "none" (no permission), "off" (permission, but the device's location
     * switched off), "approximate" or "precise". Read when it is needed, since the user can change it in the platform's
     * settings while the app runs. The default host has none.
     */
    Q_INVOKABLE virtual QString
    locationAccess() const {
        return QStringLiteral("none");
    }

    virtual bool
    shareSupported() const {
        return false;
    }

    virtual int
    localDeviceFailureKind() const {
        return NoDeviceFailure;
    }

    /** @brief Whether an access request for a brokered receiver is waiting for its answer (#647). */
    virtual bool
    localDeviceRequestPending() const {
        return false;
    }

    /** @brief The source ("usb", "airspy") the last access request asked for; empty before any request. */
    virtual QString
    localDeviceRequestedSource() const {
        return {};
    }

    /**
     * @name Sign-in autofill
     *
     * Describes the RadioReference sign-in form to the platform's password manager support, from SignInAutofill.
     * A form session runs from begin to end under a token, positive and only growing, that every call carries.
     * Field 1 is the username, field 2 the password; rects are in window pixels. Hosts with no such support (the
     * desktop) do nothing. Kept out of the slots section below, and no signal carries a credential: QML reaches every
     * slot and signal here.
     * @{
     */

    /**
     * @brief Whether this host can offer the form to a password manager. Only then does SignInAutofill sample the
     *        fields' rects and wait for a focused field to settle; the calls below still come, and do nothing here.
     */
    virtual bool
    signInAutofillSupported() const {
        return false;
    }

    /** @brief A sign-in form was shown: session @p token starts, and any older one is over. */
    virtual void
    signInAutofillBegin(int token) {
        (void)token;
    }

    /**
     * @brief Field @p field as it is now: its rect, whether any of it is on screen, whether it has focus, and
     *        @p structureValue, the username's text for field 1 and always empty for field 2.
     */
    virtual void
    signInAutofillField(int token, int field, const QRect& windowPixels, bool visible, bool focused,
                        const QString& structureValue) {
        (void)token;
        (void)field;
        (void)windowPixels;
        (void)visible;
        (void)focused;
        (void)structureValue;
    }

    /** @brief Field @p field gained focus and has been still since: ask the password manager to fill it. */
    virtual void
    signInAutofillRequest(int token, int field, const QRect& windowPixels) {
        (void)token;
        (void)field;
        (void)windowPixels;
    }

    /**
     * @brief RadioReference accepted @p username and @p password, the credentials the check itself sent: the password
     *        manager may offer to save them. Scrubbed by the caller once this returns, so an override copies what it
     *        keeps.
     */
    virtual void
    signInAutofillCommit(int token, const QString& username, const QString& password) {
        (void)token;
        (void)username;
        (void)password;
    }

    /** @brief The form of session @p token left the screen. */
    virtual void
    signInAutofillEnd(int token) {
        (void)token;
    }

    /** @brief Receives a password manager's fill: the token it was made for, and each field it filled. */
    using SignInFillSink = std::function<void(int token, bool hasUsername, const QString& username, bool hasPassword,
                                              const QString& password)>;

    /** @brief Where deliverSignInFill() hands a fill (SignInAutofill). A plain C++ callback, never a signal. */
    void setSignInFillSink(SignInFillSink sink);

    /** @} */

    /**
     * @name Saved RadioReference password (#1160)
     *
     * One password, kept by the platform encrypted under a key of the device's own and bound to a username, for
     * RrSavedPassword. The base host keeps none and answers nothing. Out of the slots section, and no signal carries
     * it: QML reaches every slot and signal here.
     * @{
     */

    /** @brief What became of a load or a save; SavedPasswordVault.kt has the same values. */
    enum SavedPasswordOutcome {
        SavedPasswordSaved = 1,
        SavedPasswordNotSaved = 2,
        SavedPasswordLoaded = 3,
        SavedPasswordNone = 4,        /**< No record. */
        SavedPasswordUnreadable = 5,  /**< Damaged, or another account's: removed. */
        SavedPasswordUnavailable = 6, /**< Could not be opened now; the record is still there. */
        SavedPasswordNotRemoved = 7   /**< As Unreadable, but it could not be removed. */
    };

    /** @brief Whether this host can keep a password safely. */
    virtual bool
    savedPasswordSupported() const {
        return false;
    }

    /** @brief Whether a record is there, or could not be told to be absent. */
    virtual bool
    savedPasswordExists() const {
        return false;
    }

    /** @brief Open the record for @p username; the answer comes to the sink under @p request, unless forgotten first. */
    virtual void
    loadSavedPassword(int request, const QString& username) {
        (void)request;
        (void)username;
    }

    /** @brief Keep @p password for @p username, replacing the record; answered as loadSavedPassword() is. */
    virtual void
    savePassword(int request, const QString& username, const QString& password) {
        (void)request;
        (void)username;
        (void)password;
    }

    /**
     * @brief Remove the record at once; a load or save asked for before does nothing more.
     * @return Whether nothing readable is left for certain.
     */
    virtual bool
    forgetSavedPassword() {
        return true;
    }

    /** @brief Receives an answer: its request, a SavedPasswordOutcome, and the password of a loaded record. */
    using SavedPasswordSink = std::function<void(int request, int outcome, const QString& password)>;

    /** @brief Where deliverSavedPassword() hands an answer (RrSavedPassword). A plain C++ callback, never a signal. */
    void setSavedPasswordSink(SavedPasswordSink sink);

    /** @} */

  public Q_SLOTS:

    /** Unsupported hosts still answer, so a caller cannot wait forever for a fix. */
    virtual void
    requestCurrentLocation(qint64 requestId) {
        Q_EMIT locationResult(requestId, false, 0, 0, 0, 0, false, QString(), QString(),
                              QStringLiteral("Location is not supported on this platform"));
    }

    /** Fresh coordinates for distance ranking; no postal-code lookup is needed. */
    virtual void
    requestSiteLocation(qint64 requestId) {
        requestCurrentLocation(requestId);
    }

    /**
     * The map's Locate me: fresh coordinates as requestSiteLocation(), but where only approximate location is allowed,
     * the platform first offers precise location. Hosts without that difference ask for a site fix.
     */
    virtual void
    requestPreciseLocation(qint64 requestId) {
        requestSiteLocation(requestId);
    }

    /**
     * The map's opening fix: fresh coordinates as requestSiteLocation(), but never a permission prompt; without
     * location access it is answered at once with an error. Hosts without prompts ask for a site fix.
     */
    virtual void
    requestQuietLocation(qint64 requestId) {
        requestSiteLocation(requestId);
    }

    virtual void
    cancelLocationRequest(qint64 requestId) {
        (void)requestId;
    }

    /** Content, never an arbitrary path. Platform hosts own their narrow share cache. */
    virtual void
    shareDiagnostics(const QString& text, const QString& title) {
        (void)text;
        (void)title;
    }

    /** Platform lifecycle/USB diagnostics enter through the host, not a UI platform include. */
    virtual void
    hostDiagnostic(const QString& line) {
        (void)line;
    }

    /**
     * @brief Configure the engine with a CLI-shaped argv and start decoding.
     * @param argv Options without the program name; the host prepends it.
     * @return true when the engine accepted the configuration and started.
     */
    virtual bool start(const QStringList& argv) = 0;

    /** @brief Whether start() would begin a session now: none of this process has to end first. As start() does, it
     * tells of one that has just ended, which may start another or delete this. */
    virtual bool
    takesStart() {
        return !sessionActive() && !engineBusy();
    }

    /**
     * @brief The hold of the recording folder that the next start's argv names, right before that start; and nothing
     * right after it, which gives back what the start did not take.
     *
     * A host whose sessions run in this process takes it first of all in start() (takeSessionHold()): a refused start
     * drops it, an accepted one keeps it with its session until that session's thread has ended.
     */
    void
    offerSessionHold(RecordingHold hold) {
        m_sessionHold = std::move(hold);
    }

    /** @brief start() with @p hold offered for it. False also when what heard of the start deleted this host: the
     * caller asks it for nothing more unless this is true, or it knows that the host is there. */
    bool startHolding(const QStringList& argv, RecordingHold hold);

    /** @brief Request a graceful stop. Returns immediately; watch @c running. */
    virtual void stop() = 0;

    /** @brief start() for the config file @p path with its @p profile, empty for none (config_entries.h). The file says all
     * but the front end, and nothing is saved into it. Only a desktop's decoder has such files. */
    virtual bool
    startConfig(const std::string& path, const std::string& profile) {
        (void)path;
        (void)profile;
        return false;
    }

    /*
     * GPS site roaming (#786). A roam ends the session it leaves with stopForSwitch() and starts the destination with
     * startWithStopExpectation(), carrying the userStopGeneration() it read when the destination began to qualify and
     * the foregroundEpoch() its switch was decided in. Every default here is a host with no roaming support: no
     * location stream, no settings screens, a start with no expectation and reads of 0.
     */

    /**
     * @brief Start as start() does, unless the user stopped listening since @p expectedStopGeneration was read, or
     * the app left the foreground since @p expectedForegroundEpoch.
     *
     * A host that tracks them compares both with its userStopGeneration() and foregroundEpoch() before it hands the
     * start over and again where the platform decides the start. A start either superseded never runs and is no
     * failure: startSuperseded() turns true, at once (the call returns false) or later (the session goes back to Idle
     * without running); the caller tells the two apart by reading them again. A negative expectation is a read that
     * failed, never "no expectation": the start is refused (a host that shows failures shows
     * stopGenerationUnreadableText()). A manual start calls start(), which carries no expectation. The default refuses
     * a negative one and otherwise calls start().
     */
    virtual bool
    startWithStopExpectation(const QStringList& argv, qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) {
        return expectedStopGeneration >= 0 && expectedForegroundEpoch >= 0 && start(argv);
    }

    /** @brief Why a start with an expectation was refused for a stop generation that could not be read. */
    static QString
    stopGenerationUnreadableText() {
        return tr("DSD-neo could not tell whether listening had been stopped, so it did not start. Try again.");
    }

    /**
     * @brief Whether the latest start ended unrun because a user stop or leaving the foreground superseded it; the next
     * start clears it.
     */
    virtual bool
    startSuperseded() const {
        return false;
    }

    /**
     * @brief End the session for a roaming switch: a stop the user did not ask for, so it moves no userStopGeneration()
     * and lets pending uploads finish, as Android's other automatic stops do. A user stop during it still wins. The
     * default is stop().
     */
    virtual void
    stopForSwitch() {
        stop();
    }

    /**
     * @brief Whether the Stopping shown is a roaming switch's stopForSwitch() that no user stop() has followed yet.
     *
     * Such a stop can wait minutes on uploads, and a session left by a switch is started again elsewhere, so the user's
     * Stop stays offered through it: stop() then is the user's, which drops the uploads still waiting and stops the
     * session for good (the roam sees the userStopGeneration() move). False once the user stopped too, and through
     * every other Stopping. Changes with sessionStateChanged(). The default host stops a switch as it stops anything:
     * false.
     */
    virtual bool
    switchStopping() const {
        return false;
    }

    /**
     * @brief Give up the latest start, handed over for a roam the user cancelled.
     *
     * @return true when the start never runs: the host had none on its way, or this retirement reached it before it
     * could (not delivered yet, or still configuring). false when it had already gone past that point: it runs, or it
     * ended on its own (startSuperseded(), a failure, an exit), and its session shows how. The default host starts
     * synchronously, so a start it accepted runs: false.
     */
    virtual bool
    retireRoamAttempt() {
        return false;
    }

    /**
     * @brief How many times the user asked to stop listening, from any place (the app, the notification, Recents),
     * read now, never from the last poll. Negative when it could not be read. The default host has no other place: 0.
     */
    virtual qint64
    userStopGeneration() const {
        return 0;
    }

    /**
     * @brief How many times the app left the foreground, read now, never from the last poll. Negative when it could not
     * be read. The default host never leaves it: 0.
     */
    virtual qint64
    foregroundEpoch() const {
        return 0;
    }

    /**
     * @brief Start the continuous location feed for roaming: locationStreamUpdate() reports it from then on.
     *
     * Call it once when roaming needs location and again after each foregroundEpoch() move seen (the platform stops the
     * feed itself when the app leaves it), never on every tick. A start called while the app is not visible takes
     * effect when it is visible again. The default host has no feed.
     */
    virtual void
    startLocationStream() {}

    /** @brief Stop the location feed; no locationStreamUpdate() follows. The default host has no feed. */
    virtual void
    stopLocationStream() {}

    /**
     * @brief Ask for precise location for roaming, once per @p requestId: pass a new id for each thing the user does.
     * The answer is not reported here; the feed's state shows it. The default host has nothing to ask.
     */
    virtual void
    requestRoamingPermission(qint64 requestId) {
        (void)requestId;
    }

    /** @brief Open the platform's settings page for this app's permissions. The default host has none. */
    virtual void
    openAppLocationSettings() {}

    /** @brief Open the platform's location settings (location on or off). The default host has none. */
    virtual void
    openLocationSourceSettings() {}

    /**
     * @brief The user dismissed the failure on screen (#782).
     *
     * A host that tracks its start attempts gives up on the one that failed, so it can never start later, and drops
     * a failure scoped to it. The default has nothing to give up.
     */
    virtual void
    dismissFailure() {}

    /**
     * @brief Send the UI to the background instead of destroying it.
     *
     * Closing the window is not a neutral act: on Android it finishes the Activity,
     * and Qt then terminates the process — which would take the decoder with it.
     * Hosts that can background themselves do so here and answer true; the default
     * answers false, and the caller must then let the close proceed.
     *
     * @return true when the host backgrounded itself and the close must be refused.
     */
    virtual bool
    moveToBackground() {
        return false;
    }

    /**
     * @brief Re-read platform state; called from the UI's single poll tick.
     *
     * The shared UI owns exactly one polling thread, so hosts must not start their
     * own timers to keep @c running and @c statusText fresh.
     */
    virtual void
    refresh() {}

    /**
     * @brief The USB serial of the device access was granted for, as the
     * platform reads it; empty when it cannot, or with no device.
     */
    virtual QString
    localDeviceSerial() const {
        return {};
    }

    virtual QString
    localDeviceSource() const {
        return QStringLiteral("usb");
    }

    /**
     * @brief The kind of receiver plugged in, before any permission is asked.
     *
     * "usb" (RTL-SDR dongles only), "airspy" (Airspys only), "both", or empty when
     * no supported receiver is attached or the host cannot tell. Unlike
     * localDeviceSource(), which names the device access was granted for, this
     * reads the bus, so the UI can start on the receiver actually attached.
     * Hosts that do not broker USB devices answer empty.
     */
    virtual QString
    attachedDeviceSource() const {
        return {};
    }

    /**
     * @brief The USB serial of the receiver the last localDeviceAttached() named, or empty when it is unknown (#924).
     *
     * Set before that signal is emitted, so its handlers read the edge they handle. Known only when the platform
     * could read it at the attach (on Android, with permission for the device); an Airspy's is its last 16
     * characters, the part `--airspy-serial` names. Hosts that do not broker USB devices answer empty.
     */
    virtual QString
    attachedDeviceSerial() const {
        return {};
    }

    /**
     * @brief Ask the platform for access to a directly attached SDR of kind
     * @p source ("usb" or "airspy"), the one with USB serial @p serial when it
     * is not empty.
     *
     * May show a permission prompt, so the answer arrives later: watch
     * @c localDeviceReady and @c localDeviceStatus rather than a return value.
     * Hosts that do not broker access do nothing.
     */
    Q_INVOKABLE virtual void
    requestLocalDeviceAccessForSource(const QString& source, const QString& serial = QString()) {
        (void)source;
        (void)serial;
        requestLocalDeviceAccess();
    }

    virtual void
    requestLocalDeviceAccess() {}

    /**
     * @brief A start is about to touch the device: record it durably (issue #745).
     *
     * Called before a USB access request and before start(), so a phone that falls over seconds
     * after Play keeps the attempt and its start sequence in the persistent diagnostics. Hosts
     * with no persistent diagnostics do nothing.
     */
    virtual void
    noteStartAttempt(const QString& sourceType) {
        (void)sourceType;
    }

    /**
     * @brief Hand the platform the screen policy the user chose (#574).
     *
     * @param mode An AppPrefs::ScreenMode code.
     * @param delaySeconds One of AppPrefs::screenDelayChoices().
     *
     * A platform concern, not a UI one: on Android the policy has to act while
     * Qt's event loop is stopped (a call wakes a screen that is off), so it lives
     * in the platform layer. The shared UI wires the persisted preferences to this
     * at startup and on every change; hosts with no such concept ignore it (see
     * screenPolicySupported()).
     */
    virtual void
    setScreenPolicy(int mode, int delaySeconds) {
        (void)mode;
        (void)delaySeconds;
    }

  Q_SIGNALS:
    void backRequested();
    void typographyChanged();
    void reducedMotionChanged();
    void keyboardChanged();
    void runResultChanged();
    void audioRouteChanged();
    void notificationPermissionChanged();
    void sessionInitialized();
    void locationResult(qint64 requestId, bool fixOk, double lat, double lon, double accuracyM, qint64 fixAtMs,
                        bool geocodeOk, const QString& postalCode, const QString& countryCode, const QString& error);
    /**
     * @brief The request ended with nothing to report, in place of a locationResult: the platform cancelled it, as
     *        Android does with a permission prompt it closes unanswered (#782). Not an error; callers settle quietly.
     */
    void locationCancelled(qint64 requestId);
    /**
     * @brief The roaming location feed changed (#786): {generation, state, hasFix}, and with a fix {provider,
     * measurementNs, lat, lon, accuracyM, fixAtMs}.
     *
     * @c state is "ok", "noPermission", "approximateOnly", "locationOff" or "providerUnavailable"; @c generation names
     * the feed's subscription. @c provider with @c measurementNs (the platform's own stamp of the fix, never a time on
     * this clock) identifies a measurement: a fix seen again keeps both. @c fixAtMs is when the fix was taken, in
     * dsd_realtime_mono_ms() milliseconds, the frontend's monotonic clock, so compare it only with that clock.
     * Only a host whose feed was started emits it, and only when the feed's record changed.
     */
    void locationStreamUpdate(const QVariantMap& record);
    /** @brief startSuperseded() changed. */
    void startSupersededChanged();
    void closingSlowlyChanged();
    /**
     * @brief A supported receiver was plugged in; each attachment is delivered once.
     *
     * @p attachment is "<kind>:<device name>": the kind is "usb" for an RTL-SDR or "airspy", and decides which
     * saved system or scan list may start on it (#647 D3a); the name is the device's own, for display only.
     */
    void localDeviceAttached(const QString& attachment);
    void runningChanged();
    void statusTextChanged();
    void sessionStateChanged();
    void sessionStateKnownChanged();
    void localDeviceChanged();
    void playbackChanged();
    void playbackPositionChanged();
    void recordingTransferChanged();
    /** @brief The folder of the last showInFolder() could not be opened. */
    void showInFolderFailed();
    /** @brief The export or save of @p selection ended (a RecordingTransferResult); @p missing files were gone. */
    void recordingTransferFinished(int selection, int result, int missing);
    /** @brief The save of I/Q capture @p selection ended (a RecordingTransferResult), issue #940. */
    void captureTransferFinished(int selection, int result);
    /** @brief The share of I/Q capture @p selection ended: offered to another app (@p shared), or not. */
    void captureShareFinished(int selection, bool shared);
    /** @brief Playback, an export or a share found these call recordings gone: the store looks at them again. */
    void recordingFilesMissing(const QStringList& paths);
    /**
     * @brief A share the platform took (shareRecording() answered true) could not be handed to another app after all:
     * the recording went, or nothing could take it. The platform hands a share over without waiting, so this comes
     * later.
     */
    void recordingShareFailed(const QString& path);
    /**
     * @brief Request @p requestId got a document: @p reference to pass on, @p displayName to show. @p inDownloads: a
     * save the host will write into its Download folder, as no save picker was there to ask.
     */
    void documentPicked(qint64 requestId, const QString& reference, const QString& displayName, bool inDownloads);
    /** @brief Request @p requestId ended without a document: the user backed out, or a newer request replaced it. */
    void documentPickCancelled(qint64 requestId);
    /**
     * @brief Request @p requestId could not ask the user: @p reason is "noPicker", "noSavePicker", "unreadable",
     * "noResult", "failed" or "unsupported" (the host has no picker).
     */
    void documentPickUnavailable(qint64 requestId, const QString& reason);
    /** @brief documentRequestPending() changed; it comes after the answer that ended a request. */
    void documentRequestChanged();
    /** @brief A document was offered, replacing any not taken, or the one waiting was taken. */
    void incomingDocumentChanged();
    /** @brief fileAccess() changed. */
    void fileAccessChanged();
    /** @brief Roots request @p requestId ended: {status, generation, roots}. */
    void fileRootsListed(qint64 requestId, const QVariantMap& result);
    /**
     * @brief Listing or page request @p requestId ended: {status, snapshot, offset, entries, more, hiddenByFilter,
     * hiddenByName}.
     */
    void folderListed(qint64 requestId, const QVariantMap& result);
    /** @brief Hand-off request @p requestId ended: {ok, reference, name, reason}. */
    void fileHandoffChecked(qint64 requestId, const QVariantMap& result);
    /** @brief Access request @p requestId ended with @p outcome. */
    void fileAccessRequestDone(qint64 requestId, const QString& outcome);

  protected:
    /** @brief What offerSessionHold() has for the start that runs now, once. */
    RecordingHold
    takeSessionHold() {
        return std::exchange(m_sessionHold, {});
    }

    /**
     * @brief The folder that holds the package's licence and notice files and their index (licenseFiles()); empty
     * when the package carries none. The base host: none.
     */
    virtual QString
    noticeDirectory() const {
        return QString();
    }

    /** @brief Leave @p reference for takeIncomingDocument(), in place of any not taken; empty is no document. */
    void offerIncomingDocument(const QString& reference);

    /**
     * @brief A document the platform received since its last offer, taken from it; empty with none. The base host:
     * none. takeIncomingDocument() asks first, so a take between two polls returns the newer document, not the one
     * the slot held, and the newer one is never offered after it. It must not emit or call back into the host.
     */
    virtual QString
    newerIncomingDocument() {
        return QString();
    }

    /** @brief What a file browser request asks; decides the signal that answers it. */
    enum class FileRequestKind { Roots, Listing, Page, Handoff, Access };

    /**
     * @brief Begin a file request of @p kind in session @p sessionId and return its new id, live.
     *
     * A listing or page retires the session's pending one first ("cancelled"). Access is one request app-wide: while
     * one is pending (liveFileAccessRequest()), an access request in an open session returns that id and begins
     * nothing, so a caller starts the platform only for an id other than the one liveFileAccessRequest() named
     * before the call; otherwise the new request becomes the one it names. A closed or unknown session comes first:
     * the request gets a new id answered "cancelled" at once, queued, and not live, so the caller starts nothing on
     * the platform, and a pending access request is left as it is.
     */
    qint64 beginFileRequest(qint64 sessionId, FileRequestKind kind);

    /** @brief Whether request @p id may still be answered by the platform (begun, neither answered nor retired). */
    bool fileRequestLive(qint64 id) const;

    /**
     * @brief Answer live request @p id with @p result now: retire it, then emit its kind's signal (an access request's
     * outcome is @p result's "outcome"). False, with nothing emitted, when the id is not live.
     */
    bool settleFileRequest(qint64 id, const QVariantMap& result);

    /** @brief As settleFileRequest(), but the signal is queued; a cancel before it runs makes it "cancelled". */
    void settleFileRequestLater(qint64 id, const QVariantMap& result);

    /**
     * @brief The answer of a request of @p kind that ends without a result, with status @p code: roots {status,
     * generation: 0, roots: []}, a listing or page {status}, a hand-off {ok: false, reason}, an access {outcome}.
     */
    static QVariantMap fileFailure(FileRequestKind kind, const QString& code);

    /** @brief The access request a new requestFileAccess() returns instead of beginning one; 0 when none. */
    qint64
    liveFileAccessRequest() const {
        return m_fileAccessRequest;
    }

    /**
     * @brief Live request @p requestId was retired by a cancel, a session close or a superseding request: the
     * platform may stop its work. Called after its "cancelled" answer is queued. The base host has no platform work.
     */
    virtual void
    fileRequestRetired(qint64 requestId) {
        (void)requestId;
    }

    /** @brief Start playing @p path, a file that exists, published Preparing. The base host has no player. */
    virtual void beginPlayback(const QString& path);

    /**
     * @brief Begin writing @p paths into @p reference: one zip with entries named @p names when @p zip, else the one
     * file as it is. Nothing has looked at the files yet: it opens each one once, never through a link at its name, and
     * checks what it opened against @p expected (openRecordingInput(), the file as the store selected it) before it
     * reads it, skips one gone (all gone: TransferMissing) and abandons the whole transfer, writing nothing, at any
     * other (TransferChanged, the file reported with the ones gone so the store looks at it again). @p token is checked
     * before the first file is read and before the document is kept: stale, the transfer ends TransferChanged with
     * nothing kept. It publishes
     * the total of the ones it writes through publishRecordingTransferProgress() (it starts as the selection's), and
     * reports its end once, with the files it found gone, through finishRecordingTransfer(), on the GUI thread.
     *
     * The base host saves a single file synchronously through copyFileToDocument(), and has no zip. @p policy (a
     * RecordingTransferPolicy) says whether a file may be left out. @p fileIds, for an I/Q capture pair, holds each
     * file's device and inode as the capture store inspected it (two numbers a file; empty otherwise): a file replaced
     * since, with the same size and time, is refused.
     * @return false when it could not begin (finished as TransferFailed).
     */
    virtual bool beginRecordingTransfer(const QStringList& paths, const QStringList& names,
                                        const QList<dsd_file_identity_t>& expected, const QString& reference, bool zip,
                                        const RecordingSelectionToken& token, int policy, const QList<qint64>& fileIds);

    /** @brief What is at a selected recording's path now: the file selected (a regular file, never a link, with the
     * size and modification time it had), nothing (missing), or anything else, an unreadable name included. */
    enum class RecordingInput { Selected, Missing, Changed };
    static RecordingInput recordingInputCheck(const QString& path, const dsd_file_identity_t& expected);
    /** @brief recordingInputCheck() on the file itself: @p path opened once to read, never through a link at its
     * final name (dsd_fopen_existing_regular_file()), and what was opened checked (dsd_file_stream_identity()), so the
     * file checked is the file read. Selected leaves it open in @p out (the caller closes it); otherwise @p out is
     * NULL. */
    static RecordingInput openRecordingInput(const QString& path, const dsd_file_identity_t& expected, FILE** out);
    /** @brief The base host's save of one recording into the local document @p reference: opened and checked once
     * (openRecordingInput()), copied, and kept only with @p token still standing, stopped before any chunk once
     * @p aborted is set. Each gone or changed file is added to @p missing. A RecordingTransferResult. */
    static int saveRecordingToLocalDocument(const QString& path, const dsd_file_identity_t& expected,
                                            const QString& reference, const RecordingSelectionToken& token,
                                            const std::atomic<bool>* aborted, QStringList& missing);

    /** @brief Share @p path, a recording the store manages, through the platform; the base host cannot. */
    virtual bool
    shareRecordingFile(const QString& path, const QString& title) {
        (void)path;
        (void)title;
        return false;
    }

    /**
     * @brief Offer capture @p selection's files @p paths, as selected (@p expected, and @p fileIds: each file's device
     * and inode as inspected), to another app, and later call
     * finishCaptureShare() for it once. False when the platform could not be asked (nothing follows); the base host
     * cannot.
     */
    virtual bool
    shareCaptureFiles(int selection, const QStringList& paths, const QList<dsd_file_identity_t>& expected,
                      const QList<qint64>& fileIds, const QString& title) {
        (void)selection;
        (void)paths;
        (void)expected;
        (void)fileIds;
        (void)title;
        return false;
    }

    /** @brief The share of capture @p selection was offered to another app (@p shared) or not. */
    void finishCaptureShare(int selection, bool shared);

    /**
     * @brief What the player is doing now (issue #909): every reading of @p reading at once. playbackChanged when any
     * but the position changed, playbackPositionChanged when the position moved; each once.
     */
    void publishPlayback(const PlaybackReading& reading);
    /**
     * @brief A single recording's reading (#708): @p path in @p state, with no generation, token or queue, seekable
     * while Starting, Playing or Paused with a length.
     */
    void publishPlayback(const QString& path, int state, qint64 positionMs, qint64 durationMs, const QString& error);
    void publishRecordingTransferProgress(qint64 bytes, qint64 totalBytes);
    /** @brief The running transfer ended with @p result (a RecordingTransferResult); @p missing of its files were
     * gone, or for TransferChanged not the file selected (reported to the store, which looks at each again, and
     * counted in recordingTransferFinished()). */
    void finishRecordingTransfer(int result, const QStringList& missing);
    /** @brief Tell the recording store these call recordings were found gone. */
    void reportRecordingsMissing(const QStringList& paths);
    /** @brief Hold the recording at @p path in the store (setRecordingHold()); 0 when it is not held. */
    int holdRecording(const QString& path) const;
    /** @brief Let go of what holdRecording() returned; 0 is nothing. */
    void releaseRecordingHold(int hold) const;

    /**
     * @brief Hand a password manager's fill for session @p token to the fill sink, on the GUI thread.
     *
     * Both strings are scrubbed once the sink returns, and dropped scrubbed when no sink is set, so a platform passes
     * the copies it made and keeps none.
     */
    void deliverSignInFill(int token, bool hasUsername, QString& username, bool hasPassword, QString& password) const;

    /** @brief Hand an answer about the saved password to its sink, on the GUI thread; scrubbed as a fill is. */
    void deliverSavedPassword(int request, int outcome, QString& password) const;

    /**
     * @brief The base host's copyFileToDocument() (copy_file_to_local_document()), stopped before any chunk once
     * @p aborted is set; it touches no host state, so a platform's worker job may run it on its own flag.
     */
    static bool copyFileToLocalDocument(const QString& sourcePath, const QString& reference,
                                        const std::atomic<bool>* aborted);

    /** @brief Hand out @p transport: abortDocumentTransfers() aborts it, and it starts aborted after one. */
    std::shared_ptr<DocumentImportTransport>
    keepImportTransport(std::shared_ptr<DocumentImportTransport> transport) const;
    /** @brief Hand out @p transport: abortDocumentTransfers() aborts it, and it starts aborted after one. */
    std::shared_ptr<DocumentSaveTransport> keepSaveTransport(std::shared_ptr<DocumentSaveTransport> transport) const;

    /** @brief A new document request id, one more than the last; the base requests take theirs here too. */
    qint64
    nextDocumentRequestId() {
        return ++m_documentRequestId;
    }

    /** Whether abortDocumentTransfers() was called; document copies check it before every chunk. */
    bool
    documentTransfersAborted() const {
        return m_documentTransfersAborted.load();
    }

  private:
    /* A recording's play past its file check: refused "unsupported" with no player, else published Preparing and
     * handed to beginPlayback(). */
    void startRecordingPlayback(const QString& path);
    bool beginTransfer(const QVariantMap& selection, const QString& reference, bool zip);
    /* recordingTransferFinished() for @p selection, queued: a caller sees its call return first. */
    void announceTransferEnd(int selection, int result, int missing);
    /* captureTransferFinished() and captureShareFinished(), queued alike. */
    void announceCaptureEnd(int selection, int result);
    void announceCaptureShareEnd(int selection, bool shared);
    /* The capture pair @p selection names, checked and held by the capture store; false when it is not. */
    bool capturePair(const QVariantMap& selection, QStringList* paths, QStringList* names,
                     QList<dsd_file_identity_t>* expected, QList<qint64>* fileIds) const;
    /* A new request id, answered documentPickUnavailable(id, "unsupported"), queued. */
    qint64 refuseDocumentRequest();

    /* A file request: live until answered is set; then answer waits for its queued delivery. */
    struct FileRequestState {
        FileRequestKind kind = FileRequestKind::Roots;
        qint64 session = 0;
        bool answered = false;
        QVariantMap answer;
    };

    /* A new request of @p kind answered "unsupported", queued ("cancelled" for a session not open); an access request
       in an open session joins the pending one. */
    qint64 refuseFileRequest(qint64 sessionId, FileRequestKind kind);
    /* Retire request @p id, live or answered but not delivered, with a "cancelled" answer. */
    void cancelFileAnswer(qint64 id);
    /* Cancel session @p sessionId's pending listing or page. */
    void supersedeFolderRequests(qint64 sessionId);
    /* Deliver request @p id's queued answer, unless it was delivered already. */
    void deliverFileAnswer(qint64 id);
    void emitFileAnswer(qint64 id, FileRequestKind kind, const QVariantMap& result);

    std::atomic<bool> m_documentTransfersAborted{false};
    /* The import and save transports handed out, for abortDocumentTransfers(); handed out from a const host. */
    mutable std::mutex m_transportsLock;
    mutable std::vector<std::weak_ptr<DocumentImportTransport>> m_importTransports; // guarded by the lock
    mutable std::vector<std::weak_ptr<DocumentSaveTransport>> m_saveTransports;     // guarded by the lock
    PlaybackReading m_playback;
    RecordingHold m_sessionHold; // offerSessionHold()
    /* The running transfer's selection, -1 with none, and whether it is an I/Q capture's (issue #940). */
    int m_transferSelection = -1;
    bool m_transferCapture = false;
    qint64 m_transferBytes = 0;
    qint64 m_transferTotalBytes = 0;
    qint64 m_documentRequestId = 0;
    /* The base host's requests whose queued "unsupported" answer has not run yet and was not cancelled. */
    QSet<qint64> m_refusedDocumentRequests;
    /* The incoming document waiting for takeIncomingDocument(); empty with none. */
    QString m_incomingDocument;
    /* The file requests not yet delivered; the open sessions; the access request a new one joins (0: none). */
    QHash<qint64, FileRequestState> m_fileRequests;
    QSet<qint64> m_fileSessions;
    qint64 m_fileAccessRequest = 0;
    std::function<bool(const QString&)> m_recordingIndexed;
    std::function<bool(int, RecordingSelectionToken*)> m_recordingSelectionCurrent;
    std::function<int(const QString&)> m_recordingHold;
    std::function<void(int)> m_recordingRelease;
    std::function<bool(int, CaptureTransferFiles*)> m_captureLookup;
    SignInFillSink m_signInFill;
    SavedPasswordSink m_savedPasswordSink;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_DECODER_HOST_H_ */
