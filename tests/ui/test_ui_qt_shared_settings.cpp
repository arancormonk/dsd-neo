// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* AppPrefs on the library that the programs share: each shared setting is read there and saved there by itself, what
   goes
 * together goes in one save, and one that is refused says why and shows what is stored. */

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaProperty>
#include <QObject>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <memory>
#include <utility>

#include "app_prefs.h"
#include "library_files.h"
#include "listen_pins.h"
#include "recording_store.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "settings_path.h"
#include "shared_lists.h"
#include "shared_models_checks.h"
#include "shared_profiles_checks.h"
#include "shared_settings_checks.h"

using dsd_library::FileStep;
using dsd_library::Status;
using dsd_library::StepFate;
using dsd_qt::AppPrefs;
using dsd_qt::SharedLists;

namespace {

int g_saves = 0;

StepFate
count_saves(FileStep step, const char* /*path*/) {
    g_saves += step == FileStep::Replace ? 1 : 0;
    return StepFate::Go;
}

/* How often a store was put in place by @p change. */
template <typename Change>
int
saves_of(const Change& change) {
    g_saves = 0;
    dsd_library::step_hook_for_test(count_saves);
    change();
    dsd_library::step_hook_for_test(nullptr);
    return g_saves;
}

/* The other program, and the preferences as the window has them after it read the lists. */
struct Settings {
    OtherSettings other;
    AppPrefs prefs;
    QStringList refused;

    explicit Settings(const QJsonObject& stored = QJsonObject()) {
        if (!stored.isEmpty()) {
            change(stored);
            SharedLists::instance()->readAgain();
        }
        QObject::connect(&prefs, &AppPrefs::settingRefused, &prefs,
                         [this](const QString& /*name*/, const QString& text) { refused.append(text); });
    }

    void
    change(const QJsonObject& fields) {
        expect("the other program saves settings", other.change(fields) == Status::Ok);
    }

    QJsonValue
    stored(const char* name) {
        return other.stored().value(QLatin1String(name));
    }
};

struct Case {
    const char* name;     /* in the library */
    const char* property; /* of AppPrefs */
    QVariant mine;
    QJsonValue theirs;
};

QList<Case>
cases() {
    return {{"decode/skipEncrypted", "skipEncrypted", false, true},
            {"decode/persistTgLockouts", "persistTgLockouts", false, true},
            {"decode/hangtimeSec", "hangtimeSec", 3.5, 4.5},
            {"decode/autoPpm", "autoPpm", true, false},
            {"decode/relaxedCrc", "relaxedCrc", true, false},
            {"tuner/gainDb", "gainDb", 12, 20},
            {"tuner/ppm", "ppm", 3, -4},
            {"tuner/bandwidthKhz", "bandwidthKhz", 24, 12},
            {"tuner/biasTee", "biasTee", true, false},
            {"radio/squelch", "squelch", "noise+12", "auto+7"},
            {"decode/extraArgs", "extraArgs", "-Z", "-X"},
            {"rr/username", "rrUsername", "me", "them"},
            {"rr/appKey", "rrAppKey", "aa", "bb"},
            {"explore/sourceType", "exploreSourceType", "usb", "airspy"},
            {"explore/host", "exploreHost", "radio.example", "other.example"},
            {"explore/port", "explorePort", 1235, 1236},
            {"explore/freqMhz", "exploreFreqMhz", "851.5", "460.25"},
            {"search/sourceType", "searchSourceType", "usb", "airspy"},
            {"search/host", "searchHost", "radio.example", "other.example"},
            {"search/port", "searchPort", 1235, 1236},
            {"recording/recordCalls", "recordCalls", true, false},
            {"recording/recordUnknownOnly", "recordUnknownOnly", true, false},
            {"recording/limitMb", "recordingLimitMb", 5000, 2000},
            {"recording/analogMaxGapMs", "analogMaxGapMs", 5000, 1000},
            {"recording/analogPrerollMs", "analogPrerollMs", 500, 250},
            {"listen/lastStartedKind", "lastStartedKind", "saved", "explore"},
            {"listen/lastStartedUid", "lastStartedUid", "one", "two"}};
}

/* Each setting: saved by itself in the form the other program reads, told once, and the other's change is taken
   over. */
void
test_each_setting() {
    for (const Case& one : cases()) {
        Settings s;
        const QMetaObject& meta = AppPrefs::staticMetaObject;
        const QMetaProperty property = meta.property(meta.indexOfProperty(one.property));
        const auto check = [&one](const char* text, bool ok) { expect((QByteArray(one.name) + ": " + text), ok); };
        QSignalSpy told(&s.prefs, property.notifySignal());
        check("one save", saves_of([&] { property.write(&s.prefs, one.mine); }) == 1);
        check("it is shown", property.read(&s.prefs) == one.mine && told.size() == 1 && s.refused.isEmpty());
        check("it is stored", s.stored(one.name) == QJsonValue::fromVariant(one.mine));
        check("the same again is no save", saves_of([&] { property.write(&s.prefs, one.mine); }) == 0);
        s.change({{QLatin1String(one.name), one.theirs}});
        SharedLists::instance()->readAgain();
        check("the other's is taken over",
              property.read(&s.prefs) == one.theirs.toVariant() && told.size() == 2 && s.refused.isEmpty());
    }
    QFile file(dsd_qt::settings_file_path(QSettings::IniFormat, AppPrefs::settingsOrganization(),
                                          AppPrefs::settingsApplication()));
    expect("the window's own file has none of them",
           !file.open(QIODevice::ReadOnly) || !file.readAll().contains("extraArgs"));
}

/* What the other program changed besides comes along; the same one is refused, and shown as it is stored now. */
void
test_refusals() {
    Settings s({{"radio/squelch", "auto+9"}, {"tuner/gainDb", 30}, {"decode/autoPpm", false}, {"rr/username", "old"}});
    s.change({{"tuner/gainDb", 20}});
    QSignalSpy gain(&s.prefs, &AppPrefs::gainDbChanged);
    s.prefs.setSquelch("noise+5");
    expect("another one comes along", s.prefs.squelch() == "noise+5" && s.prefs.gainDb() == 20 && gain.size() == 1
                                          && s.prefs.lastSave().value("ok").toBool());

    s.change({{"tuner/gainDb", 21}, {"decode/autoPpm", true}, {"rr/username", "theirs"}, {"tuner/ppm", 7}});
    s.prefs.setGainDb(40);
    expect("the value is said where it may be",
           s.refused == QStringList("Tuner gain was not saved: another program changed it too (now 21)."));
    expect("what is stored is shown", s.prefs.gainDb() == 21 && s.stored("tuner/gainDb") == 21 && gain.size() == 2
                                          && s.prefs.lastSave().value("text") == s.refused.constLast());
    s.prefs.setGainDb(40);
    expect("trying again begins from there", s.prefs.gainDb() == 40 && s.refused.size() == 1);
    s.change({{"rr/username", "again"}});
    s.prefs.setRrUsername("mine");
    expect("no account is said",
           s.refused.constLast() == "RadioReference username was not saved: another program changed it too.");

    {
        const UncertainSaves uncertain(true);
        s.prefs.setSquelch("noise+6");
    }
    expect("one that is in after all is saved", s.prefs.squelch() == "noise+6" && s.refused.size() == 2);
    {
        const UncertainSaves uncertain(false);
        s.prefs.setSquelch("noise+7");
    }
    expect("one that is not is told",
           s.prefs.squelch() == "noise+6" && s.refused.size() == 3
               && s.refused.constLast() == "Squelch was not saved. It was not saved. The log says why."
               && !s.prefs.lastSave().value("uncertain").toBool());

    /* Nobody could tell, and nothing could be read again either: what went in is no other program's change then. */
    const auto try_and_lock = [&s](const QString& value) {
        const UnknownSave unknown(true);
        s.prefs.setSquelch(value);
        expect("nobody can tell", s.prefs.lastSave().value("uncertain").toBool()
                                      && s.refused.constLast().startsWith("Squelch: The system reported"));
        s.prefs.setPpm(1);
        expect("nothing else goes in before that is known", s.prefs.ppm() != 1
                                                                && !s.prefs.lastSave().value("uncertain").toBool()
                                                                && !s.prefs.lastSave().value("ok").toBool());
    };
    try_and_lock("auto+5");
    s.prefs.setSquelch("auto+6");
    expect("the next choice goes in", s.prefs.squelch() == "auto+6" && s.stored("radio/squelch") == "auto+6");
    try_and_lock("auto+7");
    s.prefs.setPpm(8);
    expect("another setting leaves it as it is",
           s.stored("tuner/ppm") == 8 && s.stored("radio/squelch") == "auto+7" && s.prefs.squelch() == "auto+7");
    try_and_lock("auto+8");
    s.change({{"radio/squelch", "auto+9"}});
    s.prefs.setSquelch("auto+10");
    expect("what the other chose since is not overwritten",
           s.prefs.squelch() == "auto+9" && s.stored("radio/squelch") == "auto+9");
    try_and_lock("auto+11");
    expect("the old value is shown", s.prefs.squelch() == "auto+9");
    s.prefs.setSquelch("auto+9");
    expect("and choosing it is a choice", s.stored("radio/squelch") == "auto+9"
                                              && s.prefs.lastSave().value("ok").toBool()
                                              && s.prefs.squelch() == "auto+9");

    /* What was started last: one of the three tells. */
    {
        const UncertainSaves uncertain(true);
        s.prefs.rememberStarted("explore", "", {});
    }
    expect("it is noted", s.prefs.lastSave().value("ok").toBool() && s.prefs.lastStartedKind() == "explore");
    {
        const UncertainSaves uncertain(false);
        s.prefs.rememberStarted("scan", "l1", {"l2"});
    }
    expect("it is not", !s.prefs.lastSave().value("ok").toBool() && s.prefs.lastStartedKind() == "explore");
}

/* A number that Qt cannot read is not shown, and not written over unseen; all others can be saved. */
void
test_a_number_beyond_qt() {
    const QString file = config_path("library/settings.json");
    expect("by hand", write_file(file, R"({"tuner/ppm":1e999,"radio/squelch":"auto+9"})"));
    SharedLists::instance()->readAgain();
    Settings s;
    expect("the rest is shown", s.prefs.squelch() == "auto+9" && s.prefs.ppm() == 0);
    s.prefs.setPpm(3);
    expect("it is refused", s.refused.size() == 1 && s.prefs.ppm() == 0);
    s.prefs.setSquelch("auto+10");
    expect("the rest can be saved", s.refused.size() == 1 && s.prefs.squelch() == "auto+10");
    expect("tidy", write_file(file, "{}"));
    SharedLists::instance()->readAgain();
}

/* The receiver never goes without the antenna power that was shown with it. */
void
test_receiver_and_bias_tee() {
    Settings s({{"tuner/biasTee", false}});
    const QVariantMap usb{{"kind", "usb"}, {"rtlSerial", "00000007"}};
    expect("one save", saves_of([&] { expect("saved", s.prefs.setAppReceiver(usb, true)); }) == 1);
    expect("both", s.prefs.appReceiver().value("rtlSerial") == "00000007" && s.prefs.biasTee()
                       && s.stored("tuner/biasTee") == true && s.stored("receiver/choice").isString());
    s.change({{"tuner/biasTee", false}});
    const QJsonValue before = s.stored("receiver/choice");
    expect("refused", !s.prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000008"}}, true));
    expect("neither", s.stored("receiver/choice") == before && s.stored("tuner/biasTee") == false
                          && s.prefs.appReceiver().value("rtlSerial") == "00000007" && !s.prefs.biasTee());
    /* The antenna power stays as it was shown, and the other one turns it on with the same receiver. */
    s.change({{"tuner/biasTee", true}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000009"})"}});
    expect("not with power that was shown as off",
           !s.prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000009"}}, false) && s.prefs.biasTee()
               && s.refused.constLast().startsWith("Receiver was not saved"));
    expect("shown, it is a choice", s.prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000009"}}, false)
                                        && s.stored("tuner/biasTee") == false);
    /* The other kinds keep what is stored of them, also what an uncertain save brought; the other program's choice stays. */
    for (const bool others : {false, true}) {
        {
            const UnknownSave unknown(true);
            expect("nobody can tell", !s.prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000010"}}));
        }
        if (others) {
            s.change({{"receiver/choice", R"({"kind":"usb","rtlSerial":"00000011"})"}});
        }
        const bool saved = s.prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "radio.example"}, {"port", 1234}});
        const QString text = s.stored("receiver/choice").toString();
        expect("the next choice",
               saved != others && text.contains("rtltcp") == saved && text.contains(others ? "00000011" : "00000010"));
    }
    /* Each way in says both, as they are shown. */
    s.change({{"tuner/biasTee", false}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000020"})"}});
    SharedLists::instance()->readAgain();
    s.change({{"tuner/biasTee", true}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000021"})"}});
    expect("a receiver chosen without a word of its power",
           !s.prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000021"}}) && s.prefs.biasTee());
    /* So it is where each has its own, which can be an RTL-SDR. */
    s.change({{"tuner/biasTee", false}});
    SharedLists::instance()->readAgain();
    s.change({{"tuner/biasTee", true}, {"receiver/choice", R"({"kind":""})"}});
    expect("As saved without a word of its power", !s.prefs.setAppReceiver({{"kind", ""}}) && s.prefs.biasTee());
    s.change({{"receiver/choice", R"({"kind":"usb","rtlSerial":"00000021"})"}});
    SharedLists::instance()->readAgain();
    /* The other program powers another receiver: that is not what was agreed to here, though the switch is the same. */
    const auto refused_power = [&s](bool on, const char* serial) {
        s.prefs.setBiasTee(on);
        expect("power that was for another receiver",
               !s.prefs.lastSave().value("ok").toBool() && s.prefs.appReceiver().value("rtlSerial") == serial
                   && s.refused.constLast().startsWith("Bias tee was not saved"));
    };
    s.change({{"tuner/biasTee", false}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000022"})"}});
    refused_power(false, "00000022");
    s.prefs.setBiasTee(true);
    expect("shown, it is a choice", s.stored("tuner/biasTee") == true);
    {
        const UnknownSave unknown(true);
        s.prefs.setSquelch("auto+4");
    }
    s.change({{"tuner/biasTee", false}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000023"})"}});
    refused_power(false, "00000023"); // which is read on the way
    expect("no old answer for what was never asked",
           !s.prefs.setAppReceiver({{"kind", "no such"}}) && s.prefs.lastSave().isEmpty());
}

/* None is stored yet: each system has its own, which is what the page shows. */
void
test_power_without_a_receiver() {
    for (const bool theirs : {true, false}) {
        Settings s({{"tuner/biasTee", false}});
        QJsonObject none = s.other.stored();
        none.remove("receiver/choice");
        expect("none is stored", write_file(config_path("library/settings.json"), QJsonDocument(none).toJson()));
        SharedLists::instance()->readAgain();
        const QVariantMap shown = s.prefs.appReceiver();
        expect("each has its own", !shown.value("damaged").toBool() && !s.prefs.appReceiverSet());
        if (theirs) {
            s.change({{"tuner/biasTee", true}, {"receiver/choice", R"({"kind":"usb","rtlSerial":"00000024"})"}});
        }
        s.prefs.setBiasTee(true);
        expect("power goes with what was shown", s.prefs.lastSave().value("ok").toBool() == !theirs
                                                     && s.stored("tuner/biasTee") == true
                                                     && (s.prefs.appReceiver() == shown) == !theirs);
    }
}

void
test_what_goes_together() {
    Settings s({{"explore/host", "old.example"}, {"explore/port", 1111}, {"listen/lastStartedKind", "saved"}});
    QSignalSpy explore(&s.prefs, &AppPrefs::exploreChanged);
    expect("Explore is one save",
           saves_of([&] { s.prefs.saveExplore({{"sourceType", "usb"}, {"host", ""}, {"port", 0}}, "851.25"); }) == 1);
    expect("all of it", s.stored("explore/sourceType") == "usb" && s.stored("explore/host") == ""
                            && s.stored("explore/freqMhz") == "851.25" && explore.size() == 1
                            && s.prefs.explorePort() == s.stored("explore/port").toInt());
    s.prefs.saveExplore({}, "852.5");
    expect("its radio stays", s.prefs.exploreFreqMhz() == "852.5" && s.prefs.exploreSourceType() == "usb");
    expect("so is Search", saves_of([&] { s.prefs.saveSearch("rtltcp", "radio.example", 1234); }) == 1
                               && s.stored("search/host") == "radio.example");
    expect("the same again is none", saves_of([&] { s.prefs.saveSearch("rtltcp", "radio.example", 1234); }) == 0);
    s.change({{"explore/freqMhz", "860.5"}, {"search/host", "other.example"}});
    expect("refused, Explore says so", !s.prefs.saveExplore({}, "853.5") && s.refused.size() == 1
                                           && s.refused.constLast().startsWith("Explore was not saved")
                                           && s.prefs.exploreFreqMhz() == "860.5");
    expect("and has it the next time", s.prefs.saveExplore({}, "853.5") && s.prefs.saveExplore({}, "853.5"));
    s.change({{"explore/freqMhz", "861.5"}});
    expect("nor is what is shown, when it is that no more", !s.prefs.saveExplore({}, "853.5"));
    expect("the frequency of then goes in", s.prefs.saveExplore({}, "853.5"));
    expect("Search as the other has it",
           s.prefs.saveSearch("rtltcp", "other.example", 1234) || s.prefs.saveSearch("rtltcp", "radio.example", 1234));
    expect("and as it is chosen", s.prefs.saveSearch("rtltcp", "radio.example", 1234));
    s.change({{"search/host", "fourth.example"}});
    expect("so it is with Search", !s.prefs.saveSearch("rtltcp", "radio.example", 1234)
                                       && s.prefs.searchHost() == "fourth.example"
                                       && s.prefs.saveSearch("rtltcp", "radio.example", 1234));
    s.refused.removeLast();
    s.refused.removeLast();
    s.change({{"search/host", "third.example"}});
    expect("Search too", !s.prefs.saveSearch("rtltcp", "radio.example", 1235) && s.refused.size() == 2
                             && s.refused.constLast().startsWith("The receiver of Signal search was not saved"));

    /* Where a session of Explore got to. */
    s.change({{"explore/freqMhz", "853.5"}});
    SharedLists::instance()->readAgain();
    expect("from where it started", s.prefs.moveExplore("853.5", "854") && s.stored("explore/freqMhz") == "854");
    s.change({{"explore/freqMhz", "860.5"}});
    expect("not over a later choice",
           !s.prefs.moveExplore("854", "855") && s.stored("explore/freqMhz") == "860.5" && s.refused.size() == 2);
    s.prefs.setPpm(s.prefs.ppm() + 1); // the window has the other one's by now
    expect("nor once that is shown", s.prefs.exploreFreqMhz() == "860.5" && !s.prefs.moveExplore("854", "855")
                                         && s.stored("explore/freqMhz") == "860.5");

    expect("so is what was started", saves_of([&] { s.prefs.rememberStarted("scan", "l1", {"l2", "l3"}); }) == 1);
    expect("with its lists", s.prefs.lastStartedKind() == "scan" && s.prefs.lastStartedUid() == "l1"
                                 && s.prefs.lastStartedCompanions() == QStringList({"l2", "l3"})
                                 && s.stored("listen/lastStartedCompanions") == QJsonArray({"l2", "l3"}));
    s.prefs.rememberStarted("saved", "u1", {});
    expect("which go with it", s.prefs.lastStartedUid() == "u1" && s.prefs.lastStartedCompanions().isEmpty());
}

/* What is gone, or is there twice, is no reason to write: the user's next change is. */
void
test_nothing_is_tidied() {
    Settings s;
    s.prefs.rememberStarted("scan", "l1", {"l2", "l3"});
    expect("no save for a list that is gone", saves_of([&] { s.prefs.setLastStartedCompanions({"l2"}); }) == 0);
    expect("they are as they were", s.prefs.lastStartedCompanions() == QStringList({"l2", "l3"}));

    OtherProgram sites(dsd_library::Store::Systems);
    const auto site = [&sites](int id) {
        return sites.add({{"name", "County"}, {"decodeFlag", "-ft"}, {"rrSid", 7}, {"rrSiteId", id}});
    };
    const QString a = site(1);
    const QString b = site(2);
    const auto pin_of = [](const QString& uid) {
        return QStringLiteral("{\"kind\":\"system\",\"uid\":\"%1\"}").arg(uid);
    };
    const QString two = QStringLiteral("[%1,%2]").arg(pin_of(a), pin_of(b));
    s.change({{"listen/pinned", two}});
    const int saves = saves_of([&] {
        SharedLists::instance()->readAgain();
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel lists;
        const dsd_qt::ListenPins pins(&s.prefs, &systems, &lists);
        expect("one card has one pin", systems.count() == 2 && pins.count() == 1);
        SharedLists::instance()->readAgain();
        expect("still", pins.count() == 1);
    });
    expect("no save for the other", saves == 0 && s.stored("listen/pinned") == two);
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::ListenPins pins(&s.prefs, &systems, &lists);
    const auto has_both = [&s, &a, &b] {
        const QString text = s.stored("listen/pinned").toString();
        return text.contains(a) && text.contains(b);
    };
    expect("a new pin leaves it", pins.pin("explore", QString()).isEmpty() && pins.count() == 2 && has_both());
    pins.unpin("explore", QString());
    expect("so does one that goes", pins.count() == 1 && has_both());
    expect("the other makes them two cards",
           sites.change(b, {{"rrSid", 8}}) == Status::Ok && pins.pin("search", QString()).isEmpty());
    SharedLists::instance()->readAgain();
    expect("then both are shown", pins.count() == 3);
    expect("and one again", sites.change(b, {{"rrSid", 7}}) == Status::Ok);
    SharedLists::instance()->readAgain();
    pins.unpinKey(pins.entries().at(0).toMap().value("key").toString());
    expect("a card that is unpinned is, with all of its pins",
           pins.count() == 1 && !s.stored("listen/pinned").toString().contains("system"));
    pins.unpin("search", QString());
    expect("none are left", pins.count() == 0 && sites.remove(a) == Status::Ok && sites.remove(b) == Status::Ok);
    SharedLists::instance()->readAgain();
}

/* While it lives, the settings cannot be read, whoever tries. */
class SettingsAway {
  public:
    SettingsAway() { expect("they cannot be read", QFile::rename(m_file, m_away) && QDir().mkdir(m_file)); }

    ~SettingsAway() { expect("they can be again", QDir().rmdir(m_file) && QFile::rename(m_away, m_file)); }

    SettingsAway(const SettingsAway&) = delete;
    SettingsAway& operator=(const SettingsAway&) = delete;

  private:
    QString m_file = config_path("library/settings.json");
    QString m_away = config_path("settings.away");
};

const char* const kUnreadable = "Your lists cannot be read now. Nothing was changed.";

/* Settings that were never read are shown as their defaults, which is said, and nothing is decided by them: what is chosen
 * over those is not saved blindly, no start goes by them, and none of them is stored. */
void
test_nothing_was_read() {
    OtherSettings other;
    expect("stored", other.change({{"radio/squelch", "auto+9"}, {"recording/limitMb", 2000}}) == Status::Ok);
    auto away = std::make_unique<SettingsAway>();
    SharedLists::instance()->readAgain();
    Settings s;
    QSignalSpy told(&s.prefs, &AppPrefs::settingsProblemChanged);
    expect("it is said", s.prefs.settingsProblem() == kUnreadable);
    dsd_qt::SessionArgsBuilder start(&s.prefs);
    const QVariantMap system{
        {"name", "County"}, {"sourceType", "rtltcp"}, {"host", "radio.example"}, {"port", 1234}, {"freqMhz", "851.5"}};
    const char* const refusal = "It cannot start: your lists cannot be read now. The log says why.";
    expect("no start goes by them", dsd_qt::session_args_prefs(&s.prefs).settingsUnread
                                        && start.preflightError(system).value("message") == refusal
                                        && !start.build(system).value("ok").toBool()
                                        && start.build(system).value("errorText") == refusal);
    dsd_qt::ScanListsModel lists;
    dsd_qt::SavedSystemsModel systems;
    const dsd_qt::ScanListStarter scans(&s.prefs, &systems);
    expect("nor that of a scan list", scans.validate(lists.newDraft()).value("error") == refusal);
    dsd_qt::RecordingStore recordings;
    const int before = recordings.limitMb();
    dsd_qt::recording_store_follow_limit(&recordings, &s.prefs);
    s.prefs.setSquelch("noise+5");
    expect("refused while they cannot be", s.refused.size() == 1 && s.prefs.squelch() == "noise+10");
    s.prefs.readSettings();
    expect("still not", !s.prefs.settingsProblem().isEmpty() && told.isEmpty());
    away.reset();
    expect("no save for it", saves_of([&] { s.prefs.readSettings(); }) == 0);
    expect("they are shown", s.prefs.settingsProblem().isEmpty() && told.size() == 1 && s.prefs.squelch() == "auto+9"
                                 && s.prefs.recordingLimitMb() == 2000 && before != 2000 && recordings.limitMb() == 2000
                                 && start.preflightError(system).isEmpty() && start.build(system).value("ok").toBool());
    expect("no default is stored", other.stored().size() == 2 || s.stored("tuner/gainDb").isUndefined());
    s.prefs.setSquelch("noise+5");
    expect("the next one is saved", s.refused.size() == 1 && s.stored("radio/squelch") == "noise+5");

    away = std::make_unique<SettingsAway>();
    SharedLists::instance()->readAgain();
    Settings late;
    away.reset();
    late.prefs.setSquelch("auto+12");
    expect("not over what was not seen",
           late.refused.size() == 1 && late.prefs.squelch() == "noise+5" && late.stored("radio/squelch") == "noise+5");
}

/* Settings that were read stay as they were read last while a later reading fails, as shown and for a start. */
void
test_a_later_reading_fails() {
    Settings s({{"radio/squelch", "auto+9"}, {"decode/skipEncrypted", false}, {"recording/limitMb", 2000}});
    QSignalSpy told(&s.prefs, &AppPrefs::settingsProblemChanged);
    const auto as_read = [&s] {
        const dsd_qt::SessionArgPrefs start = dsd_qt::session_args_prefs(&s.prefs);
        return s.prefs.squelch() == "auto+9" && !s.prefs.skipEncrypted() && s.prefs.recordingLimitMb() == 2000
               && s.prefs.settingsProblem().isEmpty() && !start.settingsUnread && !start.skipEncrypted;
    };
    {
        const SettingsAway away;
        SharedLists::instance()->readAgain();
        expect("as they were read", as_read());
        s.prefs.setSquelch("auto+10");
        expect("a save is refused, and says so",
               as_read() && s.refused.size() == 1 && s.refused.constLast().endsWith(kUnreadable));
    }
    const QString file = config_path("library/settings.json");
    const QJsonObject stored = s.other.stored();
    expect("damaged", write_file(file, "{"));
    SharedLists::instance()->readAgain();
    expect("so are damaged ones", as_read());
    expect("whole again", write_file(file, QJsonDocument(stored).toJson()));
    {
        const HeldLock held;
        SharedLists::instance()->readAgain();
        expect("and while another program has them", as_read());
    }
    SharedLists::instance()->readAgain();
    s.prefs.setSquelch("auto+10");
    expect("then it is saved", s.stored("radio/squelch") == "auto+10" && told.isEmpty());

    /* They were whole when they were read, and are damaged as the save goes in. */
    const auto content = [&file] {
        QFile now(file);
        return now.open(QIODevice::ReadOnly) ? now.readAll() : QByteArray();
    };
    for (const bool started : {false, true}) {
        const QJsonObject whole = s.other.stored();
        const qsizetype refusals = s.refused.size();
        expect("damaged since", write_file(file, "{\"tuner/ppm\":"));
        if (started) {
            s.prefs.rememberStarted("explore", "", {});
        } else {
            s.prefs.setPpm(s.prefs.ppm() + 1);
        }
        expect("nothing is written over them", content() == "{\"tuner/ppm\":" && s.refused.size() == refusals + 1
                                                   && s.refused.constLast().endsWith(kUnreadable)
                                                   && s.prefs.squelch() == "auto+10");
        expect("whole again", write_file(file, QJsonDocument(whole).toJson()));
        s.prefs.setPpm(s.prefs.ppm() + 1);
        expect("and saved", s.prefs.lastSave().value("ok").toBool() && s.stored("radio/squelch") == "auto+10");
    }
}

/* What is stored is changed by the one pin that it is about: one that is there twice stays twice, and takes a place twice. */
void
test_pins_that_are_not_shown() {
    OtherProgram lists(dsd_library::Store::ScanLists);
    OtherProgram sites(dsd_library::Store::Systems);
    const QString list = lists.add({{"name", "Evening"}});
    QStringList card;
    for (int id = 1; id <= 2; ++id) {
        card.append(sites.add({{"name", "County"}, {"decodeFlag", "-ft"}, {"rrSid", 7}, {"rrSiteId", id}}));
    }
    const QString explore = R"({"kind":"explore","uid":""})";
    const QString later = R"({"kind":"later","uid":"x"})";
    const auto pin_of = [](const char* kind, const QString& uid) {
        return QStringLiteral("{\"kind\":\"%1\",\"uid\":\"%2\"}").arg(QLatin1String(kind), uid);
    };
    Settings s({{"listen/pinned", "[" + QStringList({explore, pin_of("scan", list), explore, later}).join(",") + "]"}});
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scans;
    dsd_qt::ListenPins pins(&s.prefs, &systems, &scans);
    expect("two are shown", pins.count() == 2 && !pins.full());
    const auto stored = [&s] { return QJsonDocument::fromJson(s.stored("listen/pinned").toString().toUtf8()).array(); };
    expect("the list goes, and its pin", scans.remove(0) && pins.count() == 1);
    expect("nothing else does", stored().size() == 3 && stored().at(0) == stored().at(1)
                                    && stored().at(2).toObject().value("kind") == "later");

    QStringList six{pin_of("system", card.at(0)), pin_of("system", card.at(1))};
    for (int i = 0; i < 4; ++i) {
        six.append(pin_of("scan", QStringLiteral("gone%1").arg(i)));
    }
    s.change({{"listen/pinned", "[" + six.join(",") + "]"}});
    SharedLists::instance()->readAgain();
    QSignalSpy told(&pins, &dsd_qt::ListenPins::pinRefused);
    expect("full, though five are shown",
           pins.count() == 5 && pins.full() && !pins.action("explore", QString()).value("enabled").toBool());
    const QString why = pins.pin("explore", QString());
    expect("which is said", !why.isEmpty() && told.size() == 1 && told.at(0).at(0) == why && stored().size() == 6);
    expect("the site that its card stands for goes", systems.remove(systems.rowForUid(card.at(0))));
    expect("its pin is the other one's, beside that", stored().size() == 6 && stored().at(0) == stored().at(1));
    expect("none are left", sites.remove(card.at(1)) == Status::Ok && s.prefs.setPinned({}));
    SharedLists::instance()->readAgain();
}

/* An id can be stored in another spelling than the window reads it in. */
void
test_a_pin_in_another_spelling() {
    OtherProgram sites(dsd_library::Store::Systems);
    QStringList card;
    for (int id = 1; id <= 2; ++id) {
        card.append(sites.add({{"name", "County"}, {"decodeFlag", "-ft"}, {"rrSid", 8}, {"rrSiteId", id}}));
    }
    const auto pin_of = [](const char* kind, const QString& uid) {
        return QJsonObject{{"kind", kind}, {"uid", "{" + uid.toUpper() + "}"}};
    };
    const QJsonArray both{pin_of("system", card.at(0)), pin_of("site", card.at(1))};
    Settings s({{"listen/pinned", QString::fromUtf8(QJsonDocument(both).toJson(QJsonDocument::Compact))}});
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scans;
    dsd_qt::ListenPins pins(&s.prefs, &systems, &scans);
    const auto stored = [&s] { return QJsonDocument::fromJson(s.stored("listen/pinned").toString().toUtf8()).array(); };
    expect("the site of the card goes", systems.remove(systems.rowForUid(card.at(0))));
    expect("its pin follows, and the other one is as it was",
           stored() == QJsonArray({QJsonObject{{"kind", "system"}, {"uid", card.at(1)}}, both.at(1)}));
    pins.unpin("site", card.at(1));
    expect("it is found to be unpinned", stored().size() == 1 && pins.count() == 1);
    expect("none are left", sites.remove(card.at(1)) == Status::Ok && s.prefs.setPinned({}));
    SharedLists::instance()->readAgain();
}

/* The last place was taken by a save that nobody could tell the end of. */
void
test_a_pin_after_an_uncertain_one() {
    QJsonArray five;
    for (int i = 0; i < 5; ++i) {
        five.append(QJsonObject{{"kind", "scan"}, {"uid", QStringLiteral("gone%1").arg(i)}});
    }
    Settings s({{"listen/pinned", QString::fromUtf8(QJsonDocument(five).toJson(QJsonDocument::Compact))}});
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scans;
    dsd_qt::ListenPins pins(&s.prefs, &systems, &scans);
    {
        const UnknownSave unknown(true);
        expect("nobody can tell", !pins.pin("explore", QString()).isEmpty() && pins.count() == 5);
    }
    QSignalSpy told(&pins, &dsd_qt::ListenPins::pinRefused);
    const QString why = pins.pin("search", QString());
    expect("there is no room for the next one", !why.isEmpty() && told.size() == 1 && told.at(0).at(0) == why);
    expect("which is why", why == pins.action("search", QString()).value("description") && pins.full());
    expect("and it is not stored",
           QJsonDocument::fromJson(s.stored("listen/pinned").toString().toUtf8()).array().size() == 6);
    expect("none are left", s.prefs.setPinned({}));
}

void
test_pins() {
    Settings s;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel lists;
    dsd_qt::ListenPins pins(&s.prefs, &systems, &lists);
    expect("a pin", pins.pin("explore", QString()).isEmpty() && pins.isPinned("explore", QString())
                        && s.stored("listen/pinned").toString().contains("explore"));
    pins.unpin("explore", QString());
    expect("none is an empty list", s.stored("listen/pinned") == "[]" && pins.count() == 0);
    s.change({{"listen/pinned", R"([{"kind":"search","uid":""}])"}});
    expect("one that is refused says why",
           pins.pin("explore", QString()) == "Another program changed this too. Nothing was changed here.");
    expect("and the other's is shown", pins.isPinned("search", QString()) && !pins.isPinned("explore", QString()));
    expect("trying again adds it", pins.pin("explore", QString()).isEmpty() && pins.count() == 2);
    /* The other one takes the only setting there is away: that is shown too, and the next try begins from it. */
    const QString file = config_path("library/settings.json");
    expect("a pin alone", write_file(file, R"({"listen/pinned":"[{\"kind\":\"search\",\"uid\":\"\"}]"})"));
    SharedLists::instance()->readAgain();
    expect("nothing is set", write_file(file, "{}") && !pins.pin("explore", QString()).isEmpty());
    expect("none is shown", pins.count() == 0);
    expect("and one is added", pins.pin("explore", QString()).isEmpty() && pins.count() == 1);
    pins.unpin("explore", QString());
    pins.unpin("search", QString());
}

} // namespace

void
check_shared_settings() {
    test_each_setting();
    test_refusals();
    test_a_number_beyond_qt();
    test_receiver_and_bias_tee();
    test_power_without_a_receiver();
    test_what_goes_together();
    test_nothing_is_tidied();
    test_nothing_was_read();
    test_a_later_reading_fails();
    test_pins();
    test_pins_that_are_not_shown();
    test_a_pin_in_another_spelling();
    test_a_pin_after_an_uncertain_one();
}
