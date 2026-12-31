// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The window's RadioReference import over the shared folder, with RadioReference's recorded answers
 * (tests/fixtures/radioreference) and an account that is there. */
#ifndef DSD_NEO_TESTS_UI_SHARED_IMPORTS_RADIOREFERENCE_H
#define DSD_NEO_TESTS_UI_SHARED_IMPORTS_RADIOREFERENCE_H

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <atomic>
#include <dsd-neo/runtime/radioreference.h>
#include <functional>

#include "app_prefs.h"
#include "imported_files_model.h"
#include "radio_reference_model.h"
#include "shared_imports_checks.h"

namespace shared_imports_checks {

/** The P25 system of the recorded answers, and two of its sites by their place in the list. */
constexpr int kP25 = 6673;

/** What RadioReference answers: read on the client's thread, changed only while nothing is asked. */
struct Recorded {
    std::atomic<int> calls{0};
    /** Rewrites what is answered, one after the other. */
    QList<QPair<QByteArray, QByteArray>> edits;
    /** Every answer waits here until it is opened; null for none. */
    std::atomic<Gate*> gate{nullptr};
};

/** The window with its two models. The client's thread ends before what it asks goes. */
class Window {
  public:
    Window();
    ~Window() = default;
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    /** @brief Loads the system @p sid. */
    void load(int sid);
    /** @brief performImport() of the sites @p sites with @p options, begun. @return The answer to the call. */
    QVariantMap begin(const QList<int>& sites, const QVariantMap& options = QVariantMap());
    /** @brief The same with its answer. */
    QVariantMap import(const QList<int>& sites, const QVariantMap& options = QVariantMap());
    /** @brief Waits for the answer to @p id. */
    QVariantMap answer_to(int id);
    /** @brief Refreshes the import @p name with what comes of it. */
    QVariantMap refresh(const QString& name);
    /** @brief Waits for @p done, which @p model or the import says. */
    bool until(const std::function<bool()>& done);

    Host host;
    dsd_qt::AppPrefs prefs;
    dsd_qt::ImportedFilesModel files{&host};
    Recorded recorded;
    /** Every answer there was, by its request, and the refreshes that ended. */
    QList<QPair<int, QVariantMap>> answers;
    QList<QVariantMap> refreshed;
    /** The row each of them was answered for. */
    QList<int> rows;

  private:
    dsd_rr_transport m_transport;

  public:
    dsd_qt::RadioReferenceModel model{&prefs, &files, &host};
};

} // namespace shared_imports_checks

#endif /* DSD_NEO_TESTS_UI_SHARED_IMPORTS_RADIOREFERENCE_H */
