// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The Signal search export files (#826): the detections and avoids CSV files, built from snapshots.
 *
 * Pure builders: they read only what they are given, on any thread, so SignalSearchModel feeds them the store's
 * snapshots and the tests feed them records of their own. Both files start with a UTF-8 byte order mark, end every record with CRLF and
 * format every number with a `.` decimal point whatever the locale (csv_text).
 */

#ifndef DSD_NEO_SRC_UI_QT_SIGNAL_SEARCH_EXPORT_H_
#define DSD_NEO_SRC_UI_QT_SIGNAL_SEARCH_EXPORT_H_

#include <QByteArray>
#include <QString>
#include <QtGlobal>
#include <dsd-neo/app_control/signal_search_rows.h>
#include <dsd-neo/runtime/signal_search.h>
#include <functional>
#include <map>
#include <stddef.h>
#include <stdint.h>
#include <utility>
#include <vector>

class QIODevice;

namespace dsd_qt {
namespace signal_search_export {

/** A detection's saved names, joined with " / " (empty when none): the `saved_names` column. */
using SavedNames = std::function<QString(const dsd_signal_search_hit&)>;

/**
 * @brief The saved names of the frequencies and widths looked up before, within a small budget.
 *
 * Detections repeat frequencies, so most rows find their names here. A channel tied to thousands of saved names has a text
 * of its own at every match width: one longer than kLongest is never kept, and past kBudget no more are.
 */
class SavedNameCache {
  public:
    static constexpr qsizetype kLongest = 1024;  /**< characters */
    static constexpr qsizetype kBudget = 262144; /**< characters, all together */

    /** What @p look finds for @p frequency at @p width, or found before. */
    QString names(uint32_t frequency, double width, const std::function<QString()>& look);

    /** The characters held. */
    qsizetype
    held() const {
        return m_held;
    }

  private:
    std::map<std::pair<uint32_t, double>, QString> m_names;
    qsizetype m_held = 0;
};

/**
 * @brief The detections file: a header, then one record per row, in the order given (the store's newest first).
 *
 * Written to @p out record by record: a long history whose rows carry many saved names makes a file too large to hold
 * (issue #1052). The receiver settings a hit carries (input spec, PPM, bias tee, gain, Airspy settings) and its ids are
 * left out.
 *
 * @return false as soon as a write fails; @p out then holds part of the file.
 */
bool detections(QIODevice& out, const std::vector<dsd_app_signal_search_row>& rows, const SavedNames& names);

/** Test builds only: @p fn runs at each start of detections(), on its thread; an empty one ends that. */
void detectionsStartedForTest(const std::function<void()>& fn);

/** Where the avoid lists are read from: the store's calls, or a test's. */
struct AvoidSource {
    std::function<uint64_t()> revision;
    std::function<size_t(uint32_t*, size_t)> permanent;
    std::function<size_t(uint32_t*, size_t)> session;
};

/** The store's avoid calls (dsd_app_signal_search_avoids_revision(), _avoids_get(), _session_avoids_get()). */
AvoidSource storeAvoids();

/** How many times readAvoids() reads both lists before it gives up on them changing. */
constexpr int kAvoidReadTries = 32;

/**
 * @brief Both avoid lists as one consistent pair: revision, permanent list, session list, revision, again until the
 *        two revisions are equal.
 * @return false when they still differed after kAvoidReadTries reads (the lists kept changing).
 */
bool readAvoids(const AvoidSource& source, std::vector<uint32_t>* permanent, std::vector<uint32_t>* session);

/**
 * @brief The avoids file: a header, the permanent list in its saved order (`permanent`), then the session list
 *        (`session`) without the frequencies the permanent list holds.
 * @param rows Set to the number of records under the header.
 */
QByteArray avoids(const std::vector<uint32_t>& permanent, const std::vector<uint32_t>& session, int* rows);

} // namespace signal_search_export
} // namespace dsd_qt

#endif // DSD_NEO_SRC_UI_QT_SIGNAL_SEARCH_EXPORT_H_
