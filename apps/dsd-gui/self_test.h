// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief --self-test: does the window open here? Says what drew it, and quits.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_SELF_TEST_H_
#define DSD_NEO_APPS_DSD_GUI_SELF_TEST_H_

#include <QString>
#include <QStringList>
#include <QTemporaryDir>

class QQmlApplicationEngine;

namespace dsd_gui {

/** What the command line asks of the self-test: `--self-test`, or `--self-test=<file.png>` to keep a picture. */
struct SelfTestRequest {
    bool asked = false;
    QString picture;
};

SelfTestRequest self_test_request(const QStringList& arguments);

/**
 * @brief The stores of a self-test: its own, gone with this object, so it neither reads nor changes the user's, and runs
 * beside a window that is open.
 *
 * On Windows and macOS the environment does not say where the user's folders are. They are those of Qt's test mode
 * there, so that nothing comes into the folders of the app. On Windows an empty cache folder can stay in them: Qt has
 * compiled QML from it mapped until the process ends. Two limits: with a HOME that is not the account's, macOS keeps to
 * the folders of the app, where they have the name of their own alone; and a QML_DISK_CACHE_PATH is where Qt puts that
 * cache.
 *
 * Made once the app has its names, before anything reads a store; it takes a name of its own for the app.
 */
class SelfTestStores {
  public:
    SelfTestStores();
    ~SelfTestStores();
    /** @brief Whether its own folder could be made; without one the app must not go on. */
    bool ready() const;
    SelfTestStores(const SelfTestStores&) = delete;
    SelfTestStores& operator=(const SelfTestStores&) = delete;

  private:
    QTemporaryDir m_settings;
};

/** How long the window has to be on screen and drawn. */
constexpr int kSelfTestLimitMs = 60000;

/**
 * @brief Quit with 0 once @p engine's window is on screen and has drawn a frame, or with 1 after kSelfTestLimitMs.
 *
 * Prints the platform plugin and the graphics API that drew it. Call it before the event loop runs.
 */
void self_test_start(const QQmlApplicationEngine& engine, const QString& picture);

/** What a self-test ends with when its window did not close in time. */
constexpr int kSelfTestHungClosing = 3;

/** @brief End the process with kSelfTestHungClosing after @p ms and say so on stderr, unless it has ended by then. */
void self_test_closes_within(int ms);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_SELF_TEST_H_ */
