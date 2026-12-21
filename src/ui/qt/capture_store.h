// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The I/Q captures Record I/Q makes (issue #940), listed, reserved and deleted off the Qt thread.
 *
 * Captures live in "I-Q captures" beside "Call recordings" in each of the host's recording roots (shared storage
 * first, the app's internal storage last). Each Record attempt reserves its own folder with an exclusive mkdir,
 * `<YYYYMMDD-HHMMSS>Z-<n>` in UTC, `<n>` from a device-local counter that never hands a number out twice, and the
 * session writes `dsdneo_<YYYYMMDD>_<HHMMSS>Z.iq` and its `.iq.json` sidecar in it. A capture's identity is its folder's
 * name.
 *
 * Nothing is ever deleted except by Delete, which removes the sidecar, then the data, then the folder, and is refused
 * while the capture is protected: the decoder's options snapshot names it (livePath), or a Record attempt reserved it
 * and has not released it. Reservations are written down, so a recreated Activity still protects them until the host
 * is known to be idle with none of them in use.
 *
 * A pair is listed as complete only when its files are exact siblings (regular, no link, inside a root) whose sidecar
 * names that data file once, and the replay reader's strict open takes it (dsd_app_iq_capture_inspect()).
 */

#ifndef DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_
#define DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <functional>

namespace dsd_qt {

class CaptureStore : public QObject {
    Q_OBJECT
    /** Every capture folder found, newest first: id, startedMs, centerHz, durationMs, bytes, state, ... (rowMap()). */
    Q_PROPERTY(QVariantList captures READ captures NOTIFY capturesChanged)
    /** A listing has finished since the store started. */
    Q_PROPERTY(bool listed READ listed NOTIFY capturesChanged)
    /** Bytes every listed capture's files hold. */
    Q_PROPERTY(qint64 usedBytes READ usedBytes NOTIFY capturesChanged)
    /** Free bytes where the next capture would go, -1 when unknown. */
    Q_PROPERTY(qint64 freeBytes READ freeBytes NOTIFY capturesChanged)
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
    /** How long the snapshot has named livePath, in ms of monotonic real time. */
    Q_PROPERTY(qint64 liveElapsedMs READ liveElapsedMs NOTIFY liveChanged)
    /** The live capture's limit in bytes when the attempt that reserved it is known, else 0. */
    Q_PROPERTY(qint64 liveLimitBytes READ liveLimitBytes NOTIFY liveChanged)

  public:
    /** The folder in each root. */
    static constexpr const char* kFolder = "I-Q captures";
    /** What a capture must leave free beyond its limit. */
    static constexpr qint64 kSpareBytes = 200LL * 1000 * 1000;
    static constexpr qint64 kBytesPerMib = 1024LL * 1024;
    static constexpr int kProgressIntervalMs = 1000;

    /** Free bytes on the volume holding a folder, or -1 when unknown; called on the worker and the Qt thread. */
    using FreeSpace = std::function<qint64(const QString& folder)>;
    /** Real UTC milliseconds since the epoch, for folder and file names. */
    using WallClock = std::function<qint64()>;
    /** Monotonic real-time milliseconds, for elapsed time. */
    using MonoClock = std::function<qint64()>;

    /**
     * @p recordingRoots: DecoderHost::recordingRoots(); each root's sibling "I-Q captures" is a capture root, in the
     * same order. @p stateDir holds the counter and the reservations (the app's own storage).
     */
    CaptureStore(const QStringList& recordingRoots, const QString& stateDir, QObject* parent = nullptr);
    ~CaptureStore() override;

    CaptureStore(const CaptureStore&) = delete;
    CaptureStore& operator=(const CaptureStore&) = delete;

    /** The capture roots for @p recordingRoots. */
    static QStringList captureRoots(const QStringList& recordingRoots);

    QVariantList captures() const;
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

    /** List again, on the worker; capturesChanged() when it lands. */
    Q_INVOKABLE void refresh();
    /**
     * @brief Reserve a folder for a capture of at most @p maxMb MiB; answered once by reserveFinished(id, result),
     * queued. ok, id (the folder's name), dir, path (the data file to pass), maxMb; else error: "space" (freeBytes,
     * neededBytes), "unknownSpace" (free space cannot be read: refused, never guessed) or "storage" (no folder could be
     * made). The folder stays protected until release().
     */
    Q_INVOKABLE int reserve(int maxMb);
    /** The attempt that reserved folder @p id is over (its session ended, or it never started): no longer protected. */
    Q_INVOKABLE void release(const QString& id);
    /**
     * @brief Delete capture @p id: its sidecar, its data, then its folder; answered by removeFinished(request, result),
     * queued: ok, else error "protected" (recording, or a Record attempt holds it), "missing", "other" (the folder holds
     * files that are not the capture's) or "failed".
     */
    Q_INVOKABLE int remove(const QString& id);
    /** Whether @p id is protected from Delete now. */
    Q_INVOKABLE bool isProtected(const QString& id) const;
    /**
     * @brief The check just before the host starts a capture into @p path with @p maxMb MiB, on the Qt thread: "" when it
     * may, else "gone" (no reserved, empty folder of a root holds it), "space" or "unknownSpace".
     */
    QString admit(const QString& path, int maxMb) const;
    /**
     * @brief What the host says of its session (DecoderHost::sessionStateKnown() and sessionActive()). Once it is known
     * to be idle, reservations only a recreated Activity's earlier attempt held are dropped.
     */
    void hostReport(bool known, bool active);

    /** Tests: replace how free space, the wall clock and the monotonic clock are read. */
    void setFreeSpace(FreeSpace freeSpace);
    void setClocks(WallClock wall, MonoClock mono);

  Q_SIGNALS:
    void capturesChanged();
    void watchingChanged();
    void liveChanged();
    void reserveFinished(int id, const QVariantMap& result);
    void removeFinished(int id, const QVariantMap& result);

  private:
    struct Listing {
        QVariantList rows;
        qint64 used = 0;
        qint64 free = -1;
        bool away = false;
        QString root;
    };

    void takeOrphans(const QSet<QString>& orphans);
    void startListing();
    void takeListing(quint64 generation, const Listing& listing);
    void takeReservation(int id, const QVariantMap& result);
    void pollLive();
    void writeReservations();
    QString liveId() const;
    QVariantMap overlaid(const QVariantMap& row) const;

    QStringList m_roots;
    QString m_stateDir;
    FreeSpace m_freeSpace;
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
    int m_nextRequest = 0;
    bool m_watching = false;
    QString m_livePath;
    qint64 m_liveBytes = -1;
    qint64 m_liveSince = 0;
    /* Folders a Record attempt of this run reserved, by id, with their limit in MiB. */
    QHash<QString, int> m_reserved;
    /* Folders an earlier run reserved and never released: protected until the host is known idle. */
    QSet<QString> m_orphans;
    /* The written-down reservations have been read. */
    bool m_loaded = false;
    /* The host last said it is known to be idle. */
    bool m_hostIdle = false;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_CAPTURE_STORE_H_ */
