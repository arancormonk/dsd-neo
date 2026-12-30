// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the quick receiver switch of a saved site (SavedSystemsModel::updateReceiver()) with the session builder's
 * checks wired as the app wires them: options typed for the row or in Settings that choose the input or replace the
 * chosen Airspy (session_args_receiver_option_conflict()), each named by its field, unrelated options left alone, and
 * the switched row held to the start check as saved, with its own private key and decryption profile. Called from
 * test_ui_qt_session_args.cpp's main. */

#include <QLatin1String>
#include <QMap>
#include <QMetaType>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <stdio.h>
#include <utility>
#include "app_prefs.h"
#include "decryption_profile_provider.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "test_ui_qt_session_args_receiver_edit.h"

#include "dsd-neo/core/safe_api.h"

using dsd_qt::SavedSystemsModel;
using dsd_qt::session_args_receiver_option_conflict;
using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsBuilder;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* A decryption profile for P25 only. */
class Profiles : public dsd_qt::DecryptionProfileProvider {
  public:
    QVariantMap
    configuration(const QString& uid, QString* error, dsd_library::LiveProfile* /*live*/) const override {
        if (error != nullptr) {
            error->clear();
        }
        if (uid == QLatin1String("profile-p25")) {
            return {{"decryptionProtocol", "p25"}};
        }
        if (error != nullptr) {
            *error = QStringLiteral("missing");
        }
        return {};
    }
};

void
empty(SavedSystemsModel& model) {
    while (model.count() > 0 && model.remove(0)) {}
}

/* The field session_args_receiver_option_conflict() names for @p system on @p kind with the app's @p appExtras; empty
   when it finds no conflict. */
QString
conflict_field(const QVariantMap& system, const QString& kind, const QString& appExtras = QString()) {
    SessionArgPrefs prefs;
    prefs.extraArgs = appExtras;
    const QVariantMap conflict = session_args_receiver_option_conflict(system, kind, prefs);
    if (!conflict.isEmpty() && conflict.value("message").toString().isEmpty()) {
        return QStringLiteral("(no message)");
    }
    return conflict.isEmpty() ? QString() : conflict.value("field").toString();
}

/* A2: the decode field, the row's extras and the Settings extras are read as an As saved start reads them. */
void
test_option_conflicts() {
    const QVariantMap plain{{"decodeFlag", "-ft"}, {"extraArgs", "-v 3 --squelch -50"}};
    expect("options: unrelated options are left alone",
           conflict_field(plain, "usb").isEmpty() && conflict_field(plain, "rtltcp", "-F -e").isEmpty());
    expect("options: an input in the decode field",
           conflict_field({{"decodeFlag", "-ft -i rtl:serial=OTHER:851M"}}, "rtltcp") == "decodeFlag");
    expect("options: an input in the extra options",
           conflict_field({{"extraArgs", "-i rtl:serial=OTHER:851M"}}, "usb") == "extraArgs"
               && conflict_field({{"extraArgs", "-irtltcp:192.0.2.5:1234"}}, "usb") == "extraArgs");
    expect("options: an I/Q replay", conflict_field({{"extraArgs", "--iq-replay capture.iq"}}, "usb") == "extraArgs");
    expect("options: MBE files", conflict_field({{"extraArgs", "-r capture.mbe"}}, "airspy") == "extraArgs");
    expect("options: M17 over UDP", conflict_field({{"decodeFlag", "-fU"}}, "usb") == "decodeFlag");
    expect("options: an input in Settings",
           conflict_field(plain, "usb", QStringLiteral("-i rtltcp:192.0.2.5:1234")) == "appExtraArgs");
    expect("options: the row's own field is named first",
           conflict_field({{"extraArgs", "-i rtl:0:851M"}}, "usb", QStringLiteral("-i rtl:1:851M")) == "extraArgs");
    expect("options: an Airspy serial replaces an Airspy's",
           conflict_field({{"extraArgs", "--airspy-serial=0123456789ABCDEF"}}, "airspy") == "extraArgs"
               && conflict_field({{"extraArgs", "--airspy-serial 0123456789ABCDEF"}}, "airspy") == "extraArgs"
               && conflict_field(plain, "airspy", QStringLiteral("--airspy-serial=0123456789ABCDEF"))
                      == "appExtraArgs");
    expect("options: an Airspy serial is no RTL's concern",
           conflict_field({{"extraArgs", "--airspy-serial=0123456789ABCDEF"}}, "usb").isEmpty());
    // The start writes generated options right after the decode field, so an -i it ends on would take one of them as
    // its value: the decode field is named, whatever follows it.
    expect("options: an input the decode field ends on",
           conflict_field({{"decodeFlag", "-ft -i"}}, "usb") == "decodeFlag"
               && conflict_field({{"decodeFlag", "-ft -i"}, {"extraArgs", "rtl:0:851M"}}, "usb") == "decodeFlag");
    expect("options: an input an extra field ends on",
           conflict_field({{"extraArgs", "-v 3 -i"}}, "rtltcp") == "extraArgs"
               && conflict_field(plain, "airspy", QStringLiteral("-i")) == "appExtraArgs");
    // The two extra fields are written one after the other: an option split across them is the extra options'.
    expect("options: a mode split across the extra fields",
           conflict_field({{"extraArgs", "-f"}}, "usb", QStringLiteral("U")) == "extraArgs");
}

/* A USB site of a P25 system, with a tuner of its own. */
QVariantMap
usb_site() {
    return {{"name", "Metro — North"},
            {"sourceType", "usb"},
            {"rtlSerial", "00000101"},
            {"freqMhz", "851.0125"},
            {"decodeFlag", "-ft"},
            {"trunking", true},
            {"gainDb", 28},
            {"ppm", "3"},
            {"biasTee", 1},
            {"rrSid", 4321},
            {"rrSiteId", 11},
            {"siteName", "North"},
            {"host", "192.0.2.10"},
            {"port", 1234}};
}

/* The model with the builder's checks wired as qt_ui.cpp wires them. */
void
wire(SavedSystemsModel& model, const SessionArgsBuilder& builder) {
    model.setSavedRowCheck([&builder](const QVariantMap& system) { return builder.savedRowError(system); });
    model.setReceiverOptionCheck([&builder](const QVariantMap& system, const QString& kind) {
        return builder.receiverOptionConflict(system, kind);
    });
}

/* D6 through the real checks: a harmless row switches; a row whose options choose the input, or Settings extras that
   do, is refused by field; the switched row must start as saved with its own key and profile. */
void
test_switch_with_builder_checks() {
    dsd_qt::AppPrefs prefs;
    Profiles profiles;
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(&prefs);
    builder.setSavedSystems(&model);
    builder.setDecryptionProfiles(&profiles);
    wire(model, builder);
    const QVariantMap tcp{{"kind", "rtltcp"}, {"host", "192.0.2.20"}, {"port", 1235}};

    expect("builder: a USB site", model.add(usb_site()));
    const QString uid = model.get(0).value("uid").toString();
    expect("builder: a harmless row switches",
           model.updateReceiver(uid, tcp).value("ok").toBool() && model.get(0).value("sourceType") == "rtltcp");

    QVariantMap typed = usb_site();
    typed.insert("extraArgs", "-i rtl:serial=OTHER:851M");
    typed.insert("rrSiteId", 12);
    expect("builder: a row whose options choose the input", model.add(typed));
    QVariantMap result = model.updateReceiver(model.get(1).value("uid").toString(), tcp);
    expect("builder: is refused by its field", !result.value("ok").toBool() && result.value("reason") == "options"
                                                   && result.value("field") == "extraArgs"
                                                   && model.get(1).value("sourceType") == "usb");

    prefs.setExtraArgs(QStringLiteral("--airspy-serial=0123456789ABCDEF"));
    result = model.updateReceiver(uid, {{"kind", "airspy"}, {"airspy", QVariantMap()}});
    expect("builder: Settings extras that replace the Airspy chosen",
           result.value("reason") == "options" && result.value("field") == "appExtraArgs");
    expect("builder: but not an RTL choice",
           model.updateReceiver(uid, {{"kind", "usb"}, {"rtlSerial", ""}}).value("ok").toBool());
    prefs.setExtraArgs(QString());

    QVariantMap low = usb_site();
    low.insert("freqMhz", "10.0");
    low.insert("rrSiteId", 13);
    expect("builder: a site below an Airspy's range", model.add(low));
    result =
        model.updateReceiver(model.get(2).value("uid").toString(), {{"kind", "airspy"}, {"airspy", QVariantMap()}});
    expect("builder: would not start on an Airspy as saved",
           result.value("reason") == "start-refused" && result.value("message").toString().contains("Airspy")
               && model.get(2).value("sourceType") == "usb");

    QVariantMap keyed = usb_site();
    keyed.insert("rrSiteId", 14);
    keyed.insert("encKeyType", "rc4");
    keyed.insert("encKeyValue", "0A1B2C3D4E");
    expect("builder: a site with its own key", model.add(keyed));
    expect("builder: switches with its key",
           model.updateReceiver(model.get(3).value("uid").toString(), tcp).value("ok").toBool()
               && model.keyValueForUid(model.get(3).value("uid").toString()) == QStringLiteral("0A1B2C3D4E"));

    QVariantMap profiled = usb_site();
    profiled.insert("rrSiteId", 15);
    profiled.insert("decodeFlag", "-fs");
    profiled.insert("decryptionProfileUid", "profile-p25");
    expect("builder: a DMR site with a P25 profile", model.add(profiled));
    result = model.updateReceiver(model.get(4).value("uid").toString(), tcp);
    expect("builder: is held to its profile",
           result.value("reason") == "start-refused" && model.get(4).value("sourceType") == "usb");
    empty(model);
}

/* A restored Airspy serial stored as a JSON number fails a start; the switch's controls hand back its string, and that
   repair is saved, though a number and the string of its digits compare equal as variants. */
void
test_numeric_airspy_serial_repair() {
    dsd_qt::AppPrefs prefs;
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(&prefs);
    builder.setSavedSystems(&model);
    wire(model, builder);
    QVariantMap row = usb_site();
    row.insert("sourceType", "airspy");
    row.remove("rtlSerial");
    row.insert("airspy", QVariantMap{{"serial", 1234567890123456.0}});
    expect("serial repair: an Airspy site", model.add(row));
    const auto serial = [](const SavedSystemsModel& from) {
        return from.get(0).value("airspy").toMap().value("serial");
    };
    expect("serial repair: stored as a number", serial(model).typeId() == QMetaType::Double);
    const QVariantMap result = model.updateReceiver(
        model.get(0).value("uid").toString(),
        {{"kind", "airspy"}, {"airspy", QVariantMap{{"serial", QStringLiteral("1234567890123456")}}}});
    expect("serial repair: the switch is taken", result.value("ok").toBool());
    expect("serial repair: the string is the row's", serial(model).typeId() == QMetaType::QString);
    const SavedSystemsModel reread;
    expect("serial repair: and the store's", reread.count() == 1 && serial(reread).typeId() == QMetaType::QString);
    empty(model);
}

} // namespace

int
session_args_receiver_edit_tests(void) {
    test_option_conflicts();
    test_switch_with_builder_checks();
    test_numeric_airspy_serial_repair();
    return g_failures;
}
