// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The I/Q captures Record I/Q makes (issue #940), listed, reserved and deleted off the Qt thread.
 *
 * Captures live in "IQ-captures" (no whitespace: a path typed into extra arguments splits on it; an earlier build's
 * "I-Q captures" is still listed) beside "Call recordings" in each of the host's recording roots (shared storage
 * first, the app's internal storage last). Each Record attempt reserves its own folder with an exclusive mkdir,
 * `<YYYYMMDD-HHMMSS>Z-<n>` in UTC, `<n>` from a device-local counter that never hands a number out twice, and the
 * session writes `dsdneo_<YYYYMMDD>_<HHMMSS>Z.iq` and its `.iq.json` sidecar in it. A capture's identity is its folder's
 * name.
 *
 * Nothing is ever deleted except by Delete, which removes the sidecar, then the data, then the folder. A complete
 * capture (its sidecar final, and taken by the strict replay check) can always be deleted; any other capture folder
 * cannot while a session runs, starts or stops (the host's state is not known, or is neither Idle nor Failed), since it
 * may be the one that session writes into, whatever this window knows of it. Nothing is written down to protect a
 * folder: a recreated Activity protects what the running session may use by the same rule.
 *
 * A pair is listed as complete only when its files are exact siblings (regular, no link, inside a root) whose sidecar
 * names that data file once, and the replay reader's strict open takes it (dsd_app_iq_capture_inspect()).
 *
 * Save and Share take a complete pair through selectForTransfer(): both files as the listing found them (their
 * identities read before and after the replay reader's check, and again at the selection), never while the capture is
 * recording, pending or protected, and never one whose ZIP would need Zip64 (capture_zip.h). A selection holds the
 * capture from Delete until releaseTransfer().
 */

#ifndef DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_
#define DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QVariant> // IWYU pragma: keep -- the maps and lists hold QVariants; some includers instantiate it.
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include "decoder_host.h"

namespace dsd_qt {

class CaptureStore : public QObject {
    Q_OBJECT
    /** Every capture folder found, newest first: id, startedMs, centerHz, durationMs, bytes, state, ... (rowMap()). */
    Q_PROPERTY(QVariantList captures READ captures NOTIFY capturesChanged)
    /** How many capture folders are listed: cheaper than captures().length. */
    Q_PROPERTY(int captureCount READ captureCount NOTIFY capturesChanged)
    /** A listing has finished since the store started. */
    Q_PROPERTY(bool listed READ listed NOTIFY capturesChanged)
    /** Bytes every listed capture's files hold, the live capture's as last measured. */
    Q_PROPERTY(qint64 usedBytes READ usedBytes NOTIFY usageChanged)
    /** Free bytes where the next capture would go, -1 when unknown. */
    Q_PROPERTY(qint64 freeBytes READ freeBytes NOTIFY usageChanged)
    /** Shared storage, where captures go first, is not there now: what it holds is not listed. */
    Q_PROPERTY(bool storageAway READ storageAway NOTIFY capturesChanged)
    /** The folder the next capture would go in ("" when none can be used). */
    Q_PROPERTY(QString rootPath READ rootPath NOTIFY capturesChanged)
    /** While true (a screen shows the capture under way), the live data file is measured once a second. */
    Q_PROPERTY(bool watching READ watching WRITE setWatching NOTIFY watchingChanged)
    /** The data path the decoder's options snapshot names, "" for none. */
    Q_PROPERTY(QString livePath READ livePath WRITE setLivePath NOTIFY liveChanged)
    /** The live data file's size as last measured, -1 before a measure. */
    Q_PROPERTY(qint64 liveBytes READ liveBytes NOTIFY liveChanged)
    /** How long this window's capture at livePath has run, in ms of monotonic real time; -1 for one it did not start
        (an adopted capture: its writer's start is not read while it records). */
    Q_PROPERTY(qint64 liveElapsedMs READ liveElapsedMs NOTIFY liveChanged)
    /** The live capture's limit in bytes: the snapshot's, else the attempt's that reserved it, else 0. */
    Q_PROPERTY(qint64 liveLimitBytes READ liveLimitBytes NOTIFY liveChanged)
    /** The decoder's capture limit in bytes as its options snapshot says (dsd_opts::iq_capture_max_bytes), 0 unknown. */
    Q_PROPERTY(qint64 snapshotLimitBytes READ snapshotLimitBytes WRITE setSnapshotLimitBytes NOTIFY liveChanged)
    /** The live file has not grown for kStallMs while being measured, below its limit: no samples are being saved. */
    Q_PROPERTY(bool liveStalled READ liveStalled NOTIFY liveChanged)
    /** The live file holds its limit: the writer takes no more samples, though the snapshot still names it on. */
    Q_PROPERTY(bool liveLimitReached READ liveLimitReached NOTIFY liveChanged)
    /**
     * Whether the running session's options snapshot has been read (Main: no session, or metrics.optionsKnown). Until
     * then, and until the host's state is known (hostReport()), nothing is inspected: listings count serials only.
     */
    Q_PROPERTY(bool snapshotKnown READ snapshotKnown WRITE setSnapshotKnown NOTIFY liveChanged)
    /**
     * The data path the running session's options snapshot names, on or already off, "" for none (no session). That
     * folder is never inspected while it is named: it lists as recording or ended until the session settles.
     */
    Q_PROPERTY(QString sessionCapturePath READ sessionCapturePath WRITE setSessionCapturePath NOTIFY liveChanged)

  public:
    /** The folder in each root. */
    static constexpr const char* kFolder = "IQ-captures";
    /** The folder an earlier build made: listed and deletable, never written. */
    static constexpr const char* kLegacyFolder = "I-Q captures";
    /** What a capture must leave free beyond its limit. */
    static constexpr qint64 kSpareBytes = 200LL * 1024 * 1024;
    static constexpr qint64 kBytesPerMib = 1024LL * 1024;
    static constexpr int kProgressIntervalMs = 1000;
    /** How long a live file may stay the same size before it is said to save nothing. */
    static constexpr qint64 kStallMs = 5000;

    /** Free bytes on the volume holding a folder, or -1 when unknown; called on the worker and the Qt thread. */
    using FreeSpace = std::function<qint64(const QString& folder)>;
    /** Real UTC milliseconds since the epoch, for folder and file names. */
    using WallClock = std::function<qint64()>;
    /** Monotonic real-time milliseconds, for elapsed time. */
    using MonoClock = std::function<qint64()>;
    /** Tests: called on the worker before each pair a listing would inspect. */
    using BeforeInspect = std::function<void()>;

    /**
     * A capture file as one read saw it: dsd_path_file_identity()'s size and modification time (never through a link),
     * and the device and inode stat() gives it, which tell a file replaced in place with the same size and time.
     */
    struct FileId {
        dsd_file_identity_t file{};
        qint64 device = 0;
        qint64 inode = 0;
    };

    /** How a capture file's FileId is read (readFileId()); called on the worker and the Qt thread. A test swaps it. */
    using FileIdentity = std::function<int(const QString& path, FileId* out)>;
    /** The FileId of the regular file at @p path: 0, or -1 when it is no regular file or cannot be read. */
    static int readFileId(const QString& path, FileId* out);

    /**
     * @p recordingRoots: DecoderHost::recordingRoots(); each root's sibling "IQ-captures" is a capture root, in the
     * same order. @p stateDir holds the counter and the reservations (the app's own storage).
     */
    CaptureStore(const QStringList& recordingRoots, const QString& stateDir, QObject* parent = nullptr);
    ~CaptureStore() override;

    CaptureStore(const CaptureStore&) = delete;
    CaptureStore& operator=(const CaptureStore&) = delete;

    /** The capture roots for @p recordingRoots. */
    static QStringList captureRoots(const QStringList& recordingRoots, const char* folder = kFolder);

    QVariantList captures() const;
    int captureCount() const;
    bool listed() const;
    qint64 usedBytes() const;
    qint64 freeBytes() const;
    bool storageAway() const;
    QString rootPath() const;
    bool watching() const;
    void setWatching(bool on);
    QString livePath() const;
    void setLivePath(const QString& path);
    qint64 liveBytes() const;
    qint64 liveElapsedMs() const;
    qint64 liveLimitBytes() const;
    qint64 snapshotLimitBytes() const;
    bool liveLimitReached() const;
    bool snapshotKnown() const;
    void setSnapshotKnown(bool known);
    /** The recorder's reason why the capture at @p path ended inside its session, kept for this process's lifetime and
        shown on its row (endedEarly, endNotice) when its sidecar records none; an empty @p reason marks the early end
        alone (the snapshot named it off, with no notice) and never replaces a reason. */
    Q_INVOKABLE void noteEndReason(const QString& path, const QString& reason);
    QString sessionCapturePath() const;
    void setSessionCapturePath(const QString& path);
    void setSnapshotLimitBytes(qint64 bytes);
    bool liveStalled() const;

    /** List again, on the worker; capturesChanged() when it lands. */
    Q_INVOKABLE void refresh();
    /**
     * @brief Reserve a folder for a capture of at most @p maxMb MiB, now, on the calling (Qt) thread: the serial
     * counter's read and write and one exclusive mkdir, nothing else (the free space is admit()'s, just before the
     * host). ok, id (the folder's name), dir, path (the data file to pass), maxMb; else error: "counter" (the serial
     * counter is there but cannot be read: a serial could be given twice), "exhausted" (no serial is left that a listing
     * reads) or "storage" (no folder could be made). The store keeps the attempt (its limit, whether the snapshot named
     * it) until release(); until it records, its folder is protected from Delete.
     */
    Q_INVOKABLE QVariantMap reserve(int maxMb);
    /** The attempt that reserved folder @p id is over (its session ended, or it never started). */
    Q_INVOKABLE void release(const QString& id);
    /** The snapshot named attempt @p id's capture, on or already off: it is no longer pending. */
    Q_INVOKABLE void markRecorded(const QString& id);
    /**
     * @brief Delete capture @p id in root @p root (the row's): its sidecar, its data, then its folder; answered by
     * removeFinished(request, result), queued: ok, else error "starting" (this window's reservation, not recorded yet),
     * "protected" (isProtected()), "busy" (being saved or shared), "missing" (that root's folder is gone, whatever another root holds), "other" (the
     * folder holds files that are not the capture's), "ambiguous" (more than one capture's files, or the name in more
     * than one storage root) or "failed".
     */
    Q_INVOKABLE int remove(const QString& id, const QString& root);
    /** Whether @p id is protected from Delete now: it is not complete, and a session runs, starts or stops. */
    Q_INVOKABLE bool isProtected(const QString& id) const;
    /**
     * @brief Select capture @p id of storage root @p root (its row's `root`) for Save (@p zip) or Share, on the Qt
     * thread: both files read again and compared with the listing. selection (held from Delete until
     * releaseTransfer()), id, root, paths and names (data, then sidecar), sizes, bytes and
     * zipBytes (capture_zip_bytes()); else error: "missing" (not listed in that root), "deleting" (a Delete of it is
     * on its way), "protected" (that row's own protection: ownership unknown, a reservation or the session's capture,
     * held, or unfinished while a session runs; never another root's row of that name), "state" (not
     * complete as the list shows it: recording, pending, ended, held, unchecked, interrupted, partial, malformed or
     * did not start), "changed" (either file differs from the listing; the store lists again) or, for Save only,
     * "tooLarge" (zipBytes reaches kCaptureZipLimitBytes). A share sends the files as they are, so no ZIP limit
     * applies to it.
     */
    Q_INVOKABLE QVariantMap selectForTransfer(const QString& root, const QString& id, bool zip);
    /** @brief Let go of @p selection (selectForTransfer()); one not held changes nothing. */
    Q_INVOKABLE void releaseTransfer(int selection);
    /**
     * @brief The transfer of @p selection ended with @p result (a DecoderHost::RecordingTransferResult): let it go,
     * list again when a file was found gone or changed, so the list stops offering what is not there, and read the free
     * space again after a save that ended well.
     */
    void transferEnded(int selection, int result);
    /** @brief Whether @p selection holds exactly the files @p paths, in that order. */
    bool transferHeld(int selection, const QStringList& paths) const;
    /** @brief The files @p selection holds, with their exact identities, as DecoderHost reads them; false for a
     * selection not held. */
    bool transferFiles(int selection, DecoderHost::CaptureTransferFiles* out) const;
    /**
     * @brief The check just before the host starts a capture into @p path with @p maxMb MiB, on the Qt thread: "" when it
     * may, else "gone" (no reserved, empty folder of a root holds it), "space" or "unknownSpace".
     */
    QString admit(const QString& path, int maxMb) const;
    /** @brief What the host says of its session: DecoderHost::sessionStateKnown() and sessionState(). */
    void hostReport(bool known, int state);

    /** Tests: replace how free space, the wall clock and the monotonic clock are read. */
    void setFreeSpace(FreeSpace freeSpace);
    void setClocks(WallClock wall, MonoClock mono);
    void setBeforeInspect(BeforeInspect before);
    /** Tests: called in reserve() after the listings are invalidated, before the folder is made; and in the
        destructor after the invalidation, before the worker is stopped. */
    void setReserveHooks(std::function<void()> beforeMkdir, std::function<void()> onTeardown);
    /** Whether the capture at @p path was seen to reach its limit in this run (kept until the process ends). */
    Q_INVOKABLE bool limitReachedFor(const QString& path) const;
    /** Tests: called on the worker for each folder entry a listing reads, inspecting or not. */
    void setBeforeEntry(std::function<void()> before);
    /** Tests: the latest listing generation asked for. */
    quint64 listingGeneration() const;
    /** Tests: how many listings have landed (inspecting or counting serials only), to wait on the worker. */
    quint64 listingsLanded() const;
    void setFileIdentity(FileIdentity identity);

    /** @brief Whether a remove() accepted has not been answered yet. */
    bool
    deleting() const {
        return !m_deleting.isEmpty();
    }

  Q_SIGNALS:
    void capturesChanged();
    void watchingChanged();
    void liveChanged();
    void usageChanged();
    void removeFinished(int id, const QVariantMap& result);
    /** A listing changed what the store read of capture @p id in @p root, or no longer lists it: a menu or confirmation
        showing it closes, so nothing acts on another pair than the one it showed. */
    void rowChanged(const QString& root, const QString& id);

  private:
    struct Listing {
        QVariantList rows;
        qint64 used = 0;
        qint64 free = -1;
        bool away = false;
        QString root;
        qint64 highest = -1;
        bool inspected = false;
    };

    struct Attempt {
        int maxMb = 0;
        bool recorded = false;
    };

    /* A capture a transfer holds: its folder's name and the files selected. */
    struct Held {
        QString root;
        QString id;
        QStringList paths;
        /* Both files' identities as selected: what Save and Share check against, kept native. */
        QList<FileId> files;
    };

    bool hostBusy() const;
    /* Whether a transfer holds capture @p id of @p root ("": of any root). */
    bool transferring(const QString& root, const QString& id) const;
    /* Whether a Delete of capture @p id of @p root (or one given no root) is queued. */
    bool deleting(const QString& root, const QString& id) const;
    /* The listed row of capture @p id in @p root; empty when none. */
    QVariantMap listedRow(const QString& root, const QString& id) const;
    /* Whether listed row @p row is protected, by its own state only (isProtected() takes the first row of its name). */
    bool rowProtected(const QVariantMap& row) const;
    /* The host's state is known, and while a session runs, its snapshot's capture path. */
    bool ownershipKnown() const;
    /* Whether @p id is this window's reservation that has not recorded yet. */
    bool reservationPending(const QString& id) const;
    void startListing();
    void takeListing(quint64 generation, const Listing& listing);
    void pollLive();
    QString liveId() const;
    QVariantMap overlaid(const QVariantMap& row, bool busy, bool known, const QStringList& heldNow,
                         const QString& live) const;
    void takeLiveSize(qint64 size, qint64 free);
    /* The capture at @p path left the snapshot: measure its data file once against @p limit (limitReachedFor()). */
    void measureEnded(const QString& path, qint64 limit);
    /* Read the free space where the next capture goes again, on the worker, and publish it. */
    void sampleFree();
    /* The capture folder @p path is in, when it is one of the roots' folders, else "". */
    QString folderIdOf(const QString& path) const;
    /* The folders no listing inspects now: this window's reservations and the session's capture. */
    QStringList heldIds() const;

    QStringList m_roots;
    /* Every root a capture can be in: m_roots, then the earlier build's folders. */
    QStringList m_listRoots;
    QString m_stateDir;
    FreeSpace m_freeSpace;
    FileIdentity m_identity;
    WallClock m_wall;
    MonoClock m_mono;
    QThread m_thread;
    QObject* m_worker = nullptr;
    QTimer m_liveTimer;
    QVariantList m_rows;
    bool m_listed = false;
    qint64 m_used = 0;
    qint64 m_free = -1;
    bool m_away = false;
    QString m_root;
    quint64 m_generation = 0;
    /* The latest listing asked for, read by the worker so a listing a later one replaced is never scanned. */
    std::shared_ptr<std::atomic<quint64>> m_latestListing;
    int m_nextRequest = 0;
    bool m_watching = false;
    QString m_livePath;
    qint64 m_liveBytes = -1;
    qint64 m_liveSince = 0;
    qint64 m_liveGrewAt = 0;
    bool m_snapshotKnown = false;
    /* A listing (inspecting or not) has counted the serials on disk. */
    bool m_serialsCounted = false;
    quint64 m_landed = 0;
    QHash<QString, QString> m_endNotices;
    BeforeInspect m_beforeInspect;
    std::function<void()> m_beforeMkdir;
    std::function<void()> m_beforeEntry;
    /* Captures this run saw at their limit, by id. */
    QSet<QString> m_limitsReached;
    std::function<void()> m_onTeardown;
    QString m_sessionCapturePath;
    /* The highest folder serial a listing (or a reservation) of this run saw, -1 for none. */
    qint64 m_highestSerial = -1;
    bool m_liveStalled = false;
    qint64 m_snapshotLimit = 0;
    /* Folders a Record attempt of this run reserved, by id: their limit in MiB, and whether the snapshot named one. */
    QHash<QString, Attempt> m_attempts;
    /* What Save and Share hold, by selection. */
    QHash<int, Held> m_transfers;
    /* Captures whose Delete is queued on the worker, until it answers, by markerKey(root, id). */
    QSet<QString> m_deleting;
    bool m_hostKnown = false;
    int m_hostState = 0;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_ */
