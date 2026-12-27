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

class QQmlApplicationEngine;

namespace dsd_gui {

/** What the command line asks of the self-test: `--self-test`, or `--self-test=<file.png>` to keep a picture. */
struct SelfTestRequest {
    bool asked = false;
    QString picture;
};

SelfTestRequest self_test_request(const QStringList& arguments);

/** How long the window has to be on screen and drawn. */
constexpr int kSelfTestLimitMs = 60000;

/**
 * @brief Quit with 0 once @p engine's window is on screen and has drawn a frame, or with 1 after kSelfTestLimitMs.
 *
 * Prints the platform plugin and the graphics API that drew it. Call it before the event loop runs.
 */
void self_test_start(const QQmlApplicationEngine& engine, const QString& picture);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_SELF_TEST_H_ */
