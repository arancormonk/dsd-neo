// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_QT_SIGNAL_SEARCH_MODEL_H
#define DSD_NEO_QT_SIGNAL_SEARCH_MODEL_H
#include <QByteArray>
#include <QJsonArray>
#include <QtGlobal>
// QVariantList's template instantiations need QList in some consumers.
#include <QList> // IWYU pragma: keep
#include <QMap>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <dsd-neo/runtime/signal_search.h>
#include <functional>
#include <memory>
#include <stdint.h>
#include <utility>

#include "shared_lists.h"
#include "shared_settings.h"

namespace dsd_library {
struct Row;
}

namespace dsd_qt {
class AppPrefs;
class DecoderHost;
class KnownFrequencyIndex;
class MetricsModel;
class PendingExport;
class SessionArgsBuilder;

/** What a form of a range saved last into the library: what it began with then, and the range. */
struct RangeForm {
    OpenedRecord settings;
    SharedRow base; // the record of settings then: another one once the save arrived
    QVariantMap range;
};

class SignalSearchModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList ranges READ ranges NOTIFY rangesChanged)
    /** The newest stored detections, newest first: at most historyWindow() of them, never the whole history. */
    Q_PROPERTY(QVariantList history READ history NOTIFY historyChanged)
    /** How many of the newest detections history() gives, 0 to historyWindowMax(); 0 unless set. A screen sets what it
     * shows, and 0 while hidden: QML keeps every list it was given until its engine's next collection (#1052). */
    Q_PROPERTY(int historyWindow READ historyWindow WRITE setHistoryWindow NOTIFY historyWindowChanged)
    Q_PROPERTY(int historyWindowMax READ historyWindowMax CONSTANT)
    /** How many detections the store holds, shown or not. */
    Q_PROPERTY(int historyCount READ historyCount NOTIFY historyCountChanged)
    /** Whether the stored detections are still being read at the start: the history then holds only what this run found,
     * so an empty one is not yet known to be empty, and it cannot be exported. */
    Q_PROPERTY(bool historyLoading READ historyLoading NOTIFY historyLoadingChanged)
    Q_PROPERTY(QVariantList avoids READ avoids NOTIFY avoidsChanged)
    Q_PROPERTY(QVariantList sessionAvoids READ sessionAvoids NOTIFY avoidsChanged)
    Q_PROPERTY(QVariantMap status READ status NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    /** The Signal search store's files that could not be read or saved, worded for the screen: one line each. */
    Q_PROPERTY(QString storeMessage READ storeMessage NOTIFY storeChanged)
    /** The Signal search store's files, {file, state, kept, writeFailed}: state "unreadable", "kept", "leftInPlace" (the
     * version 1 journal, never moved) or "" (read whole, or missing). Forwarded to StoreNotices for Home's card. */
    Q_PROPERTY(QVariantList storeFiles READ storeFiles NOTIFY storeChanged)
  public:
    explicit SignalSearchModel(DecoderHost* host, KnownFrequencyIndex* index, QObject* parent = nullptr);
    ~SignalSearchModel() override;

    QVariantList
    ranges() const {
        return m_ranges;
    }

    QVariantList
    history() const {
        return m_history;
    }

    int
    historyWindow() const {
        return m_historyWindow;
    }

    /** Takes effect at once: history() holds the new window's rows when this returns. */
    void setHistoryWindow(int rows);

    static int
    historyWindowMax() {
        return 1000;
    }

    int
    historyCount() const {
        return m_historyCount;
    }

    bool
    historyLoading() const {
        return m_historyLoading;
    }

    QVariantList
    avoids() const {
        return m_avoids;
    }

    QVariantList
    sessionAvoids() const {
        return m_sessionAvoids;
    }

    QVariantMap
    status() const {
        return m_status;
    }

    /** This model's own refusal or failure. What the store could not read or save is storeMessage(), never here. */
    QString
    error() const {
        return m_error;
    }

    QString
    storeMessage() const {
        return m_storeMessage;
    }

    QVariantList
    storeFiles() const {
        return m_storeFiles;
    }

    /**
     * @brief The range the model loads from a stored row, in the shape it stores ranges.
     * @return false when loading would drop the row.
     */
    static bool storedRangeRow(const QVariantMap& stored, QVariantMap* range);
    Q_INVOKABLE QVariantMap defaultRange() const;
    /**
     * @brief Adds the range @p value, or puts it in the place of @p row.
     * @param opened The range as the form showed it. In the library, where another program can have changed the ranges
     *        since, it says which one is meant.
     *        The form gives its openForm() in @p value as "form": when nobody could tell whether the range was saved, what
     *        it saves next is an edit of it if it was, and a new one or the same edit if not.
     * @return Why it was not saved, or empty.
     */
    Q_INVOKABLE QString saveRange(int row, const QVariantMap& value, const QVariantMap& opened = QVariantMap());

    /** @brief What a form of a range begins with, for saveRange(): each time it opens another one. */
    Q_INVOKABLE QVariant openForm() const;

    Q_INVOKABLE void removeRange(int row);
    Q_INVOKABLE void moveRange(int row, int direction);
    Q_INVOKABLE QString arm();
    /** @brief arm() for @p given, the ranges of a start that is tried again, and not for the ones of now. */
    Q_INVOKABLE QString arm(const QVariantList& given);

    /** @brief Issue #924 (gate r1 F10): what a Resume of the paused search over the running session checks the ranges
     *  with (the running session's receiver; session_args_search_resume_error()): its refusal, or empty. A Start is
     *  checked by the session's own start instead. */
    void
    setResumeCheck(std::function<QString(const QVariantList&)> check) {
        m_resumeCheck = std::move(check);
    }

    /** The DSP bandwidth a search of the stored ranges starts at, in kHz (issue #748): 72 while any enabled range
     * identifies TETRA (it runs only at a multiple of 18 kHz), else 48. Settings' default bandwidth never applies. */
    Q_INVOKABLE int searchBandwidthKhz() const;
    Q_INVOKABLE void cancelArm();
    Q_INVOKABLE bool control(int action, const QString& session, const QString& hit);
    /** Avoid a history row's frequency for the running session @p session (DSD_SEARCH_ACTION_AVOID_FREQUENCY). The
     * decoder's verdict, a full list included, arrives in the status message. */
    Q_INVOKABLE bool avoidFrequency(const QString& session, double frequency);
    /**
     * @brief Avoid a history row's frequency permanently.
     *
     * Only the store changes, here, with or without a search: a running search takes the permanent list at its next
     * tick and leaves the frequency if it is visiting it. A refusal (a full list, no frequency) is this model's error.
     */
    Q_INVOKABLE bool avoidPermanently(double frequency);
    /** Remove a permanent avoid from the store, here; a running search lifts it at its next tick. */
    Q_INVOKABLE void removeAvoid(double frequency);
    Q_INVOKABLE bool removeSessionAvoid(double frequency);
    /** The saved-system map detection @p hit starts (Save as system, Explore here): its recorded receiver's settings,
     * else @p source's, retuned to it with its mode, gain and DSP bandwidth (72 kHz for TETRA's -fT, else 48, never
     * the source's; issue #748). A detection whose recorded receiver the app cannot open (SoapySDR, or any input that
     * is no RTL-SDR, rtl_tcp or Airspy; B18), or whose confirmed protocol this build does not decode (B6), gives only
     * {handoffRefusal: why}, the reason its row carries too. */
    Q_INVOKABLE QVariantMap systemForHit(const QVariantMap& hit, const QVariantMap& source) const;

    /**
     * @brief Take the rows to export now (#826) and keep the file built from them as the one pending export.
     *
     * @p kind is "detections" (every stored detection, newest first) or "avoids" (the permanent avoids, then the shown
     * session's). Any call first drops the export pending before it. The rows, their count and the saved names they get
     * are those of this moment, so a change afterwards does not change the file; the detections file itself is built
     * when it is saved, on the writer's thread (issue #1052).
     *
     * @return {token, count}: the pending export's token (above 0) and its row count; {0, 0} when there are no rows,
     *         {0, -1} for an unknown kind, avoid lists that kept changing while read, or detections still loading
     *         (historyLoading()). A 0 token keeps nothing.
     */
    Q_INVOKABLE QVariantMap prepareExport(const QString& kind);
    /**
     * @brief Save the pending export @p token, in the background, into the document a picker chose (@p reference).
     *
     * Either way the export is no longer pending. exportFinished() tells the outcome of an accepted save.
     *
     * @return false, with the reference's Download-folder row let go of, when @p token is not the pending export or a
     *         save is still running.
     */
    Q_INVOKABLE bool saveExport(int token, const QString& reference);
    /** Drop the pending export @p token (its picker was cancelled); another token is left alone. */
    Q_INVOKABLE void discardExport(int token);
    /** Whether an accepted saveExport() is still being written. */
    bool exportBusy() const;
    void refresh();
  Q_SIGNALS:
    void rangesChanged();
    void changed();
    void historyChanged();
    void historyWindowChanged();
    void historyCountChanged();
    void historyLoadingChanged();
    void avoidsChanged();
    void storeChanged();
    /** An accepted saveExport()'s outcome, on this model's thread. */
    void exportFinished(int token, bool ok);

  private:
    DecoderHost* m_host;
    KnownFrequencyIndex* m_index;
    SharedSettings m_shared;
    /* The library's ranges, with those that this version cannot read, and where each of m_ranges is among them: nowhere
       for a default that is only shown. */
    QJsonArray m_stored;
    QList<qsizetype> m_storedAt;
    QVariantList m_ranges, m_history, m_avoids, m_sessionAvoids;
    QVariantMap m_status;
    QString m_error, m_rangesError, m_storeMessage;
    QVariantList m_storeFiles;
    QTimer m_timer;
    std::function<QString(const QVariantList&)> m_resumeCheck;
    dsd_signal_search_config m_pending{};
    /* A start waiting for the decoder to take it, and whether the session it waits for has been seen up. */
    bool m_armed = false, m_armSessionSeen = false;
    uint64_t m_revision = UINT64_MAX, m_session = 0;
    uint64_t m_historyRevision = UINT64_MAX, m_avoidsRevision = UINT64_MAX;
    int m_historyWindow = 0, m_historyCount = 0;
    bool m_owned = false, m_historyLoading = false;
    void followSession();
    /* Whether an arm now resumes the paused search @p live reports, which still holds the tuner in the running
       session. */
    bool resumesPaused(const dsd_signal_search_status& live) const;
    /* The resume check's refusal of the ranges (setResumeCheck()), or empty. */
    QString resumeRefusal() const;
    bool armSessionUp() const;
    void submitArm();
    void disarm();
    bool persistRanges(const QVariantList& list);
    void rangesDone(const QString& failure);
    /* The ranges of the library; @p suggest the default one when it has none. */
    void showShared(bool suggest);
    bool shareRanges(const QJsonArray& next, const OpenedRecord& form = nullptr);
    bool rangesShared(const QVariantMap& answer);
    QString shareRange(int row, const QVariantMap& range, const QVariantMap& opened, RangeForm* form);
    QString shareForm(int row, const QVariantMap& range, const QVariantMap& opened, RangeForm* form);
    QString shareFormRanges(const QJsonArray& next, const QVariantMap& range, RangeForm* form);
    bool settled();
    bool isStillAt(int row);
    bool isNew(const QVariantMap& range, const dsd_library::Row& before) const;
    bool refreshAvoids();
    void refreshHistory();
    void readHistory();
    bool refreshStoreFiles();
    bool unavoid(uint32_t frequency);
    QVariantMap hitMap(const dsd_signal_search_hit& h) const;
    /** The saved frequencies a detection at @p frequency matches at @p width (matchWidth()): hitMap()'s `matches`. */
    QVariantList knownMatches(uint32_t frequency, double width) const;
    QVariantMap prepareDetections();
    QByteArray avoidsExport(int* count) const;

    /* The pending export and the writer behind it. It lives as long as the model, which lives as long as the QML
       engine. */
    std::unique_ptr<PendingExport> m_export;
};

/**
 * @brief Issue #924: the app's Signal search model, child of @p parent, as the app wires it: a Start's ranges are
 * checked by the session builder (@p sessionArgs, SessionArgsBuilder::setSearchRanges()), a Resume's against the
 * receiver the running session opened, as @p metrics' engine snapshot names it (MetricsModel::radioSource(); gate r5
 * L1), not the receiver the app built for the start: an As saved start's Advanced arguments may open another. The
 * detection history keeps to @p prefs' limits (issue #1052, signal_search_follow_limits()); null keeps the defaults.
 */
SignalSearchModel* make_signal_search(QObject* parent, DecoderHost* host, KnownFrequencyIndex* knownFrequencies,
                                      SessionArgsBuilder* sessionArgs, const MetricsModel* metrics,
                                      const AppPrefs* prefs);

/** @brief Issue #1052: give the native store the user's detection history limits (AppPrefs::searchHistoryRows() and
 *         searchHistoryDays()) now and at every change, for @p context's life. Before the store opens, so it never loads
 *         or rewrites the history under another limit. */
void signal_search_follow_limits(QObject* context, const AppPrefs* prefs);

} // namespace dsd_qt
#endif
