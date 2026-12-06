// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests (issue #962): the start check a row about to be saved is held to, SessionArgsBuilder::savedRowError(), on
 * the row's own receiver, never the app receiver. Called from test_ui_qt_session_args.cpp's main. */

#include <QSettings>
#include <QString>
#include <QVariantMap>
#include <stdio.h>
#include "app_prefs.h"
#include "session_args.h"
#include "test_ui_qt_session_args_add_sites.h"

#include "dsd-neo/core/safe_api.h"

using dsd_qt::SessionArgsBuilder;
using dsd_qt::SessionArgsError;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* The start check, as saved: an audio TETRA row, a symbol file, and a row on another receiver than the app's. */
void
test_saved_row_error() {
    dsd_qt::AppPrefs prefs;
    SessionArgsBuilder builder(&prefs);
    const QVariantMap audio{{"sourceType", "udp"}, {"port", 7355}, {"decodeFlag", "-fT"}};
    expect("check: TETRA on audio is refused",
           builder.savedRowError(audio) == dsd_qt::session_args_error_text(SessionArgsError::TetraNeedsIq));
    const QVariantMap symbols{{"sourceType", "file"}, {"filePath", "/captures/site-a.bin"}, {"decodeFlag", "-fT"}};
    expect("check: TETRA on a symbol file starts", builder.savedRowError(symbols).isEmpty());

    const QVariantMap high{{"sourceType", "airspy"}, {"freqMhz", "1800"}, {"decodeFlag", "-ft"}};
    const QVariantMap low{{"sourceType", "usb"}, {"freqMhz", "10.0"}, {"decodeFlag", "-ft"}};
    expect("check: an Airspy row past its range is refused", !builder.savedRowError(high).isEmpty());
    expect("check: a USB row at 10 MHz starts", builder.savedRowError(low).isEmpty());
    expect("check: an RTL-SDR app receiver", prefs.setAppReceiver({{"kind", "usb"}}));
    expect("check: a start on it would pass the Airspy row", builder.build(high).value("ok").toBool());
    expect("check: as saved, the row is still refused", !builder.savedRowError(high).isEmpty());
    expect("check: an Airspy app receiver", prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    expect("check: a start on it would refuse the USB row", !builder.build(low).value("ok").toBool());
    expect("check: as saved, the USB row starts", builder.savedRowError(low).isEmpty());
    QVariantMap marked = builder.withAppReceiver(low);
    expect("check: a map the app receiver replaced", marked.value("appReceiver").toBool());
    marked.insert("sourceType", "usb");
    marked.remove("airspy");
    expect("check: is read as its own fields", builder.savedRowError(marked).isEmpty());
    QSettings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
              dsd_qt::AppPrefs::settingsApplication())
        .remove(QStringLiteral("receiver/choice"));
}

} // namespace

int
session_args_add_sites_tests(void) {
    test_saved_row_error();
    return g_failures;
}
