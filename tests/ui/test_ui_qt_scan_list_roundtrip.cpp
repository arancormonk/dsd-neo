// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <functional>
#include <iterator>
#include <qsystemdetection.h>
#include <qtenvironmentvariables.h>
#include <stdint.h>
#include <string>
#include <utility>
#include "../test_support/qt_fs_fixtures.h"
#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "decoder_host.h"
#include "json_store.h"
#include "platform_path.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_args.h"
using namespace dsd_qt;

/* How often scan_start.cpp has a file of targets inspected (dsd_app_scan_csv_inspect()), by path: it is compiled here
   with this in the place of that function. Other reads of the file are not counted: the check of a bundle has its own,
   and one inspection opens the file more than once. */
static QMap<QString, int>&
inspected() {
    static QMap<QString, int> counts;
    return counts;
}

static int
csv_inspections(const QString& path) {
    return inspected().value(path);
}

extern "C" int dsd_test_scan_csv_inspect(const char* path, const char* base_path, int channel_map,
                                         const dsd_app_scan_csv_callbacks* callbacks, char* err, size_t err_sz);

int
dsd_test_scan_csv_inspect(const char* path, const char* base_path, int channel_map,
                          const dsd_app_scan_csv_callbacks* callbacks, char* err, size_t err_sz) {
    ++inspected()[QString::fromUtf8(path)];
    return dsd_app_scan_csv_inspect(path, base_path, channel_map, callbacks, err, err_sz);
}

static int failures;

static void
check_at(bool ok, int line) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "scan-list roundtrip assertion failed at line %d\n", line);
    }
}

#define check(...) check_at((__VA_ARGS__), __LINE__)

/* A fixture at the fixed path @p path holding @p bytes, created private (dsd_fopen_private()). */
static bool
writePrivate(const QString& path, const QByteArray& bytes) {
    FILE* out = dsd_fopen_private(dsd_qt::platform_path(path).constData(), "wb");
    if (out == nullptr) {
        return false;
    }
    const bool written =
        std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), out) == static_cast<size_t>(bytes.size());
    return std::fclose(out) == 0 && written;
}

namespace {

struct InspectedTargets {
    QStringList types;
    QList<int> widths;
    QList<int> squelchDb;
    QList<int> toneFilters;
    QStringList toneLists;
};

} // namespace

static void
collectTarget(const dsd_app_scan_csv_target* target, void* context) {
    auto* seen = static_cast<InspectedTargets*>(context);
    seen->types << QString::fromUtf8(target->type);
    seen->widths << target->bandwidth_hz;
    seen->squelchDb << (target->squelch_db_set ? target->squelch_db : 1);
    seen->toneFilters << target->tone_filter;
    seen->toneLists << QString::fromUtf8(target->tone_list);
}

/* The targets the engine's own parser reads from @p path, as the target preview reads them. */
static InspectedTargets
inspectTargets(const QString& path) {
    InspectedTargets seen;
    char error[256] = {};
    const dsd_app_scan_csv_callbacks callbacks{collectTarget, nullptr, &seen, nullptr};
    check(dsd_app_scan_csv_inspect(path.toUtf8().constData(), nullptr, 0, &callbacks, error, sizeof error) == 0);
    return seen;
}

/* Issue #526: a manual list mixing a digital, an nfm and an am frequency entry with a saved AM system round-trips: the
 * entries keep their protocols through the saved lists, and the list builds into a target CSV the engine's own parser
 * accepts with the canonical analog types, and no tone policy of their own (the editor sets none, so the configured one
 * applies). A CSV-backed list mixing analog and digital targets reaches --trunk-scan as the file itself, its options --
 * each width spelled for its kind, the squelch, an nfm target's tone policy (issue #527) -- intact. */
static void
checkMixedAnalogRoundTrip(const QTemporaryDir& dir) {
    SavedSystemsModel systems;
    check(systems.add({{"name", "Tower"}, {"decodeFlag", "-fM"}, {"freqMhz", "118.3"}}));
    const QString towerUid = systems.get(systems.count() - 1).value("uid").toString();
    QVariantList entries;
    const QStringList protocols{"p25", "nfm", "am"};
    const QStringList freqs{"851.5", "154.43", "121.5"};
    for (int i = 0; i < protocols.size(); ++i) {
        entries << QVariantMap{{"kind", "freq"},
                               {"name", protocols[i]},
                               {"protocol", protocols[i]},
                               {"freqMhz", freqs[i]},
                               {"enabled", true}};
    }
    entries << QVariantMap{{"kind", "system"}, {"systemUid", towerUid}, {"enabled", true}};
    ScanListsModel model;
    check(model.add({{"name", "Mixed"}, {"sourceType", "usb"}, {"entries", entries}}));
    const QString uid = model.get(model.count() - 1).value("uid").toString();
    ScanListsModel reloaded;
    const int row = reloaded.rowForUid(uid);
    check(row >= 0);
    const auto saved = reloaded.get(row).value("entries").toList();
    check(saved.size() == 4 && saved.value(1).toMap().value("protocol") == "nfm"
          && saved.value(2).toMap().value("protocol") == "am");
    ScanListStarter starter(nullptr, &systems);
    const auto built = starter.build(reloaded.get(row));
    check(built.value("ok").toBool() && built.value("targetCount").toInt() == 4);
    const QString path = dsd_qt::scan_list_csv_path(uid, reloaded.get(row).value("name").toString(), 1);
    int count = 0;
    char error[256] = {};
    check(dsd_app_trunk_scan_validate_targets_csv(path.toUtf8().constData(), &count, error, sizeof error) == 0
          && count == 4);
    const auto generated = inspectTargets(path);
    check(generated.types == QStringList{"p25-conventional", "nfm-conventional", "am-conventional", "am-conventional"});
    check(generated.toneFilters == QList<int>{-1, -1, -1, -1});
    check(model.remove(model.rowForUid(uid)));

    const QString targetPath = dir.filePath("analog-targets.csv");
    const QByteArray body = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                            "tower,am-conventional,118300000,,1500,2000,,--am-bandwidth-hz 8333 --squelch-db -55\n"
                            "fire,nfm-conventional,154430000,,,,,--nfm-bandwidth-hz 12500 --tone-allow 100.0/D023N\n"
                            "site,p25-conventional,851500000,,,,,--squelch-db -60\n";
    QFile targets(targetPath);
    check(targets.open(QIODevice::WriteOnly) && targets.write(body) == body.size());
    targets.close();
    check(model.add(
        {{"name", "Analog CSV"}, {"sourceType", "usb"}, {"targetSource", "csv"}, {"targetsCsvPath", targetPath}}));
    ScanListStarter csvStarter(nullptr, nullptr);
    csvStarter.setTargetFileLookup([&targetPath](const QString& candidate) { return candidate == targetPath; });
    const auto builtCsv = csvStarter.build(model.get(model.count() - 1));
    const auto args = builtCsv.value("args").toStringList();
    // Issue #697: the list runs from its own copy, named after the list; the imported file is left as it was.
    const QVariantMap csvList = model.get(model.count() - 1);
    check(builtCsv.value("ok").toBool() && builtCsv.value("targetCount").toInt() == 3
          && args.value(args.indexOf("--trunk-scan") + 1)
                 == scan_list_csv_path(csvList.value("uid").toString(), "Analog CSV", 1));
    check(targets.open(QIODevice::ReadOnly) && targets.readAll() == body);
    targets.close();
    /* A copy that is not at its path once written (on Windows, one a code page wrote under another name, which the
       folder's cleanup then removes) leaves the list on the imported file: the starter never names a missing file. */
    scan_list_set_copy_written_hook_for_test([](const QString& copy) { QFile::remove(copy); });
    const auto missingCopy = csvStarter.build(csvList);
    scan_list_set_copy_written_hook_for_test({});
    const auto missingArgs = missingCopy.value("args").toStringList();
    check(missingCopy.value("ok").toBool() && missingCopy.value("csvPath").toString() == targetPath
          && missingArgs.value(missingArgs.indexOf("--trunk-scan") + 1) == targetPath && QFile::exists(targetPath));
    const auto preview = inspectTargets(targetPath);
    check(preview.types == QStringList{"am-conventional", "nfm-conventional", "p25-conventional"});
    check(preview.widths == QList<int>{8333, 12500, -1} && preview.squelchDb == QList<int>{-55, 1, -60});
    check(preview.toneFilters == QList<int>{-1, DSD_TONE_FILTER_ALLOW, -1}
          && preview.toneLists == QStringList{"", "100.0 Hz/D023N", ""});
    check(model.remove(model.count() - 1));
}

/* Issue #526: the editor hides decryption for analog entries and keeps what it held, so nothing it held can stop the
 * list: an am frequency entry left on "Use a profile" with no profile selected, and a saved AM system whose own
 * profile no provider can resolve, still build (this starter has no profile provider at all). The same choices on a
 * digital entry are still checked. */
static void
checkAnalogEntriesIgnoreHiddenDecryption() {
    SavedSystemsModel systems;
    check(systems.add({{"name", "Tower"}, {"decodeFlag", "-fM"}, {"freqMhz", "118.3"}}));
    const QString towerUid = systems.get(systems.count() - 1).value("uid").toString();
    check(systems.update(systems.count() - 1, {{"decryptionProfileUid", "missing-profile"}}));
    const QVariantList entries{
        QVariantMap{{"uid", "guard"},
                    {"kind", "freq"},
                    {"protocol", "am"},
                    {"freqMhz", "121.5"},
                    {"decryptionMode", "profile"},
                    {"decryptionProfileUid", ""},
                    {"enabled", true}},
        QVariantMap{{"uid", "tower"}, {"kind", "system"}, {"systemUid", towerUid}, {"enabled", true}}};
    const QVariantMap list{{"uid", "analog-decryption"}, {"name", "Air"}, {"sourceType", "usb"}, {"entries", entries}};
    ScanListStarter starter(nullptr, &systems);
    const auto validated = starter.validate(list);
    check(validated.value("ok").toBool() && validated.value("targetCount").toInt() == 2);
    if (!validated.value("ok").toBool()) {
        std::fprintf(stderr, "analog entries with hidden decryption: %s\n",
                     qPrintable(validated.value("error").toString()));
    }
    // A digital entry on the same choice is still held to it.
    QVariantList digital = entries;
    auto p25 = digital[0].toMap();
    p25["protocol"] = "p25";
    digital[0] = p25;
    check(
        !starter
             .validate(QVariantMap{
                 {"uid", "digital-decryption"}, {"name", "P25"}, {"sourceType", "usb"}, {"entries", QVariantList{p25}}})
             .value("ok")
             .toBool());
}

/* Issue #526: the editor's own DSP-rate row diagnostic. An RTL-SDR list at a DSP bandwidth that cannot filter the AM
 * default names the am entries it would skip at every visit, as a warning beside the targets ready (the rest of the
 * list still scans); a bandwidth that fits and an nfm entry at the unset NFM default say nothing. A CSV-backed list is
 * held the same way, each analog target at its own width. Issue #806: an Airspy list runs at its DSP bandwidth too
 * (its capture rate stepped to it), snapped as its session's spec snaps it, so it is held the same way, where it said
 * nothing before. */
static void
checkAnalogRateDiagnostic(const QTemporaryDir& dir) {
    const QVariantList entries{
        QVariantMap{{"uid", "ops"}, {"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "154.43"}, {"enabled", true}},
        QVariantMap{{"uid", "guard"},
                    {"kind", "freq"},
                    {"name", "Guard"},
                    {"protocol", "am"},
                    {"freqMhz", "121.5"},
                    {"enabled", true}}};
    QVariantMap list{
        {"uid", "analog-rate"}, {"name", "Air"}, {"sourceType", "usb"}, {"bandwidthKhz", 6}, {"entries", entries}};
    ScanListStarter starter(nullptr, nullptr);
    const auto narrow = starter.validate(list);
    const QString warning = narrow.value("warnings").toStringList().join("\n");
    check(narrow.value("ok").toBool() && narrow.value("targetCount").toInt() == 2);
    check(warning.contains("Skipped at every visit at this bandwidth: Guard: AM bandwidth 6 kHz does not fit the 6 kHz "
                           "DSP rate")
          && !warning.contains("more") && !warning.contains("NFM"));
    // A restored bandwidth past int's range is no bandwidth: its low 32 bits (6 kHz) name no rate.
    list["bandwidthKhz"] = (qlonglong(1) << 32) + 6;
    check(!starter.validate(list).value("warnings").toStringList().join("\n").contains("6 kHz DSP rate"));
    list["bandwidthKhz"] = 12;
    check(starter.validate(list).value("warnings").toStringList().isEmpty());
    // An entry without a width of its own runs the width of its kind the app's Extra arguments configure, in either
    // spelling, the last one winning as on the command line.
    AppPrefs prefs;
    prefs.setExtraArgs(QStringLiteral("--am-bandwidth-hz 20000"));
    ScanListStarter configured(&prefs, nullptr);
    const auto wideAm = configured.validate(list);
    const QString wideAmWarning = wideAm.value("warnings").toStringList().join("\n");
    check(wideAm.value("ok").toBool());
    check(wideAmWarning.contains("Guard: AM bandwidth 20 kHz does not fit the 12 kHz DSP rate")
          && !wideAmWarning.contains("more"));
    prefs.setExtraArgs(QStringLiteral("--am-bandwidth-hz=20000 --nfm-bandwidth-hz 25000"));
    const QString bothWarning = configured.validate(list).value("warnings").toStringList().join("\n");
    check(bothWarning.contains("154.43 MHz: NFM bandwidth 25 kHz does not fit the 12 kHz DSP rate")
          && bothWarning.contains("(and 1 more)"));
    if (!bothWarning.contains("(and 1 more)")) {
        std::fprintf(stderr, "configured-width rate diagnostic: '%s'\n", qPrintable(bothWarning));
    }
    prefs.setExtraArgs(QStringLiteral("--am-bandwidth-hz 20000 --am-bandwidth-hz=6000"));
    check(configured.validate(list).value("warnings").toStringList().isEmpty());
    prefs.setExtraArgs(QString());
    list["bandwidthKhz"] = 6;
    list["sourceType"] = "airspy";
    const QString airspyWarning = starter.validate(list).value("warnings").toStringList().join("\n");
    check(
        airspyWarning.contains("Skipped at every visit at this bandwidth: Guard: AM bandwidth 6 kHz does not fit the 6 "
                               "kHz DSP rate")
        && airspyWarning.contains("; set the DSP bandwidth to 8, 12, 16, 24, 48 or 72 kHz")
        && !airspyWarning.contains("RTL"));
    if (!airspyWarning.contains("Guard")) {
        std::fprintf(stderr, "Airspy rate diagnostic: '%s'\n", qPrintable(airspyWarning));
    }
    // The bandwidth the session's spec carries: 5 snaps to 4 on an Airspy, where a USB list runs it at 48 kHz.
    list["bandwidthKhz"] = 5;
    check(
        starter.validate(list).value("warnings").toStringList().join("\n").contains("does not fit the 4 kHz DSP rate"));
    list["sourceType"] = "usb";
    check(starter.validate(list).value("warnings").toStringList().isEmpty());
    // Above the widest, an Airspy runs at 48 kHz as a USB list does.
    list["sourceType"] = "airspy";
    list["bandwidthKhz"] = 100;
    check(starter.validate(list).value("warnings").toStringList().isEmpty());
    list["bandwidthKhz"] = 12;
    check(starter.validate(list).value("warnings").toStringList().isEmpty());

    const QString targetPath = dir.filePath("rate-targets.csv");
    QFile targets(targetPath);
    check(targets.open(QIODevice::WriteOnly));
    targets.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "fire,nfm-conventional,154430000,,,,,--nfm-bandwidth-hz 12500\n"
                  "inh,nfm-conventional,155100000,,,,,\n"
                  "tower,am-conventional,118300000,,,,,--am-bandwidth-hz 15000\n"
                  "site,p25-conventional,851500000,,,,,\n");
    targets.close();
    ScanListStarter csvStarter(nullptr, nullptr);
    csvStarter.setTargetFileLookup([&targetPath](const QString& candidate) { return candidate == targetPath; });
    QVariantMap csvList{{"uid", "analog-rate-csv"},
                        {"name", "CSV"},
                        {"sourceType", "rtltcp"},
                        {"host", "127.0.0.1"},
                        {"port", 1234},
                        {"bandwidthKhz", 12},
                        {"targetSource", "csv"},
                        {"targetsCsvPath", targetPath}};
    const auto csvNarrow = csvStarter.validate(csvList);
    const QString csvWarning = csvNarrow.value("warnings").toStringList().join("\n");
    check(csvNarrow.value("ok").toBool() && csvNarrow.value("targetCount").toInt() == 4);
    check(csvWarning.contains("Skipped at every visit at this bandwidth: Target fire: NFM bandwidth 12.5 kHz does not "
                              "fit the 12 kHz DSP rate")
          && csvWarning.contains("(and 1 more)"));
    if (!csvWarning.contains("Target fire")) {
        std::fprintf(stderr, "CSV rate diagnostic: '%s' (%s)\n", qPrintable(csvWarning),
                     qPrintable(csvNarrow.value("error").toString()));
    }
    csvList["bandwidthKhz"] = 24;
    check(csvStarter.validate(csvList).value("warnings").toStringList().isEmpty());

    // Issue #890: a saved analog system whose Extra arguments are exactly its kind's width option (a Signal search
    // save) is held at that width: a 12.5 kHz NFM and a 20 kHz AM channel do not fit the 12 kHz DSP rate, where the
    // unset NFM default and the 6 kHz AM default would.
    SavedSystemsModel systems;
    check(systems.add({{"name", "Found NFM"},
                       {"decodeFlag", "-fA"},
                       {"freqMhz", "154.43"},
                       {"extraArgs", "--nfm-bandwidth-hz 12500"}}));
    const QString foundNfm = systems.get(systems.count() - 1).value("uid").toString();
    check(systems.add(
        {{"name", "Found AM"}, {"decodeFlag", "-fM"}, {"freqMhz", "121.5"}, {"extraArgs", "--am-bandwidth-hz=20000"}}));
    const QString foundAm = systems.get(systems.count() - 1).value("uid").toString();
    QVariantMap savedList{
        {"uid", "analog-rate-saved"},
        {"name", "Saved"},
        {"sourceType", "usb"},
        {"bandwidthKhz", 12},
        {"entries",
         QVariantList{
             QVariantMap{{"uid", "nfm-found"}, {"kind", "system"}, {"systemUid", foundNfm}, {"enabled", true}},
             QVariantMap{{"uid", "am-found"}, {"kind", "system"}, {"systemUid", foundAm}, {"enabled", true}}}}};
    ScanListStarter savedStarter(nullptr, &systems);
    const auto savedNarrow = savedStarter.validate(savedList);
    const QString savedWarning = savedNarrow.value("warnings").toStringList().join("\n");
    check(savedNarrow.value("ok").toBool() && savedNarrow.value("targetCount").toInt() == 2);
    check(savedWarning.contains("Skipped at every visit at this bandwidth: Found NFM: NFM bandwidth 12.5 kHz does not "
                                "fit the 12 kHz DSP rate")
          && savedWarning.contains("(and 1 more)"));
    if (!savedWarning.contains("Found NFM")) {
        std::fprintf(stderr, "saved-system rate diagnostic: '%s' (%s)\n", qPrintable(savedWarning),
                     qPrintable(savedNarrow.value("error").toString()));
    }
    savedList["bandwidthKhz"] = 24;
    check(savedStarter.validate(savedList).value("warnings").toStringList().isEmpty());
}

/* Who mends a scan that the app's settings @p situation and @p changes to the list @p one keep from starting, and what
   is said, on each way there: the check of one list, a start of it and a start of two. The sentence tells whose fault it
   is, so it has to be the same one that the app's options are refused with on their own. */
static void
checkWhoMends(const ScanListStarter& starter, QVariantMap one, const QVariantMap& two, const char* situation,
              const QVariantMap& changes) {
    static const char* const kHides = "The app's Extra decoder arguments contain \"--\", a word that is no option, or "
                                      "an option without its value, so the "
                                      "app receiver can't apply. Fix them in Settings, or set Receiver to As saved.";
    static const char* const kInput = "The app's Extra decoder arguments choose another input (-r, --iq-replay, -fU, "
                                      "-fB or -fP), which can't run on the "
                                      "app receiver. Remove it in Settings, or set Receiver to As saved.";
    static const char* const kRecordings =
        "The app decides where call recordings are saved and when they are deleted. Remove -7, --wav-journal and "
        "--rdio-api-delete-after-upload from the extra decoder arguments.";
    static const char* const kUnknown = "The Extra decoder arguments in Settings were refused: Unrecognized option "
                                        "(argument 1). Edit them, then tap Retry.";
    static const char* const kTuner =
        "Enter whole-number tuner settings: gain -1..49, bandwidth -1 or nonnegative, bias tee -1..1.";

    static const struct {
        const char* situation;
        const char* category;
        const char* error;
        /* Whether a start of two names the list. The app receiver's refusals are the whole session's. */
        bool names_list;
    } kKnown[] = {
        {"receiver", "appExtras", kHides, false},
        {"receiver input", "appExtras", kInput, false},
        {"recordings", "appExtras", kRecordings, true},
        {"recordings and list", "appExtras", kRecordings, true},
        {"unknown option", "appExtras", kUnknown, true},
        {"unknown option and list", "item", kTuner, true},
        {"list", "item", kTuner, true},
        {"PPM the app receiver replaces", "", "", false},
        {"damaged", "receiver",
         "The receiver chosen in Settings can't be read. Choose it again in Settings, or set Receiver to As saved.",
         false},
    };

    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        one.insert(it.key(), *it);
    }
    const auto known = std::find_if(std::begin(kKnown), std::end(kKnown), [situation](const auto& row) {
        return std::strcmp(row.situation, situation) == 0;
    });
    check(known != std::end(kKnown));
    const QVariantMap validated = starter.validate(one);
    const QVariantMap started = starter.start(one, nullptr);
    const QVariantMap both = starter.startLists({one, two}, nullptr);
    const auto row = [](const QVariantMap& answer) {
        return answer.value("category").toString() + QLatin1Char('|') + answer.value("error").toString();
    };
    const QString expected = QString::fromUtf8(known->category) + QLatin1Char('|') + QString::fromUtf8(known->error);
    const QString expected_both = QString::fromUtf8(known->category) + QLatin1Char('|')
                                  + QString::fromUtf8(known->names_list ? "\u201CUSB list\u201D: " : "")
                                  + QString::fromUtf8(known->error);
    check(row(validated) == expected && row(started) == expected && row(both) == expected_both);
    for (const QVariantMap& answer : {validated, started, both}) {
        check(answer.value("ok").toBool() == expected.startsWith(QLatin1Char('|')));
        check(answer.value("ok").toBool() || answer.value("args").toStringList().isEmpty());
    }
}

/* Issue #924: every scan operation runs its lists on the app receiver while one is set, resolved once: lists saved on
   different tuners join, a gain or other session setting that differs still refuses, the rate checks and warnings judge
   the receiver the session runs on, the argv carries the receiver last and the RTL gain stays the list's (an Airspy's
   comes from the receiver), an Airspy refuses a target it cannot tune, and a damaged receiver or the app's extra
   options name who fixes them. */
static void
checkAppReceiver() {
    AppPrefs prefs;
    const auto freqEntry = [](const QString& uid, const QString& protocol, const QString& mhz) {
        return QVariantMap{{"uid", uid}, {"kind", "freq"}, {"protocol", protocol}, {"freqMhz", mhz}, {"enabled", true}};
    };
    QVariantMap usb{{"uid", "recv-usb"},
                    {"name", "USB list"},
                    {"sourceType", "usb"},
                    {"rtlSerial", "A1"},
                    {"entries", QVariantList{freqEntry("u1", "p25", "851.5")}}};
    QVariantMap tcp{{"uid", "recv-tcp"},      {"name", "TCP list"},
                    {"sourceType", "rtltcp"}, {"host", "10.0.2.2"},
                    {"port", 1234},           {"entries", QVariantList{freqEntry("t1", "p25", "852.5")}}};
    ScanListStarter starter(&prefs, nullptr);
    check(starter.joinConflict(usb, tcp) == "Different radio source");
    check(prefs.setAppReceiver({{"kind", "usb"}, {"rtlSerial", "00000102"}}));
    check(starter.joinConflict(usb, tcp).isEmpty());
    check(starter.validate(usb).value("ok").toBool());
    const QStringList built = starter.build(usb).value("args").toStringList();
    check(built.size() >= 2 && built.at(built.size() - 2) == "-i"
          && built.constLast() == "rtl:serial=00000102:851.5M:30:0:48:0:2");
    if (built.isEmpty() || !built.constLast().startsWith("rtl:serial=00000102")) {
        DSD_FPRINTF(stderr, "receiver scan argv: '%s'\n", qPrintable(built.join(' ')));
    }
    const QVariantMap started = starter.start(tcp, nullptr);
    check(started.value("ok").toBool() && started.value("receiver").toMap().value("kind") == "usb"
          && started.value("receiver").toMap().value("rtlSerial") == "00000102");
    const QVariantMap together = starter.startLists({usb, tcp}, nullptr);
    check(together.value("ok").toBool() && together.value("receiver").toMap().value("rtlSerial") == "00000102");
    QVariantMap louder = tcp;
    louder.insert("gainDb", 20);
    check(starter.joinConflict(usb, louder) == "Different gain");
    check(starter.startLists({usb, louder}, nullptr).value("error").toString().contains("different gain"));

    // The rate checks follow the receiver: a legacy 70 kHz runs at 48 on an RTL-SDR, at 72 on an Airspy.
    QVariantMap dmo{{"uid", "recv-dmo"},
                    {"name", "DMO"},
                    {"sourceType", "usb"},
                    {"bandwidthKhz", 70},
                    {"entries", QVariantList{freqEntry("d1", "tetra_dmo", "430.5")}}};
    check(!starter.rateError(dmo).isEmpty() && starter.bandwidthKhz(dmo) == 48);
    QVariantMap air{{"uid", "recv-air"}, {"name", "Air"}, {"sourceType", "usb"},
                    {"bandwidthKhz", 5}, {"gainDb", 33},  {"entries", QVariantList{freqEntry("a1", "am", "121.5")}}};
    check(starter.validate(air).value("warnings").toStringList().isEmpty());
    check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap{{"lna_gain", "7"}}}}));
    check(starter.rateError(dmo).isEmpty() && starter.bandwidthKhz(dmo) == 72);
    check(
        starter.validate(air).value("warnings").toStringList().join("\n").contains("does not fit the 4 kHz DSP rate"));
    const QStringList airspyArgs = starter.build(air).value("args").toStringList();
    const qsizetype airspyI = airspyArgs.lastIndexOf("-i");
    check(airspyI >= 0 && airspyArgs.at(airspyI + 1) == "airspy:121.5M:4:0:2"
          && airspyArgs.mid(airspyI).contains("--airspy-lna-gain") && airspyArgs.constLast() == "0");
    if (airspyI < 0 || airspyArgs.at(airspyI + 1) != "airspy:121.5M:4:0:2") {
        DSD_FPRINTF(stderr, "Airspy receiver scan argv: '%s'\n", qPrintable(airspyArgs.join(' ')));
    }
    QVariantMap low = air;
    low.insert("entries", QVariantList{freqEntry("l1", "p25", "10")});
    const QVariantMap refused = starter.validate(low);
    check(!refused.value("ok").toBool() && refused.value("error").toString().contains("10.000000 MHz")
          && refused.value("category") == "item");
    check(prefs.setAppReceiver({{"kind", "usb"}}));
    check(starter.validate(low).value("ok").toBool());
    const QStringList rtlArgs = starter.build(air).value("args").toStringList();
    check(!rtlArgs.isEmpty() && rtlArgs.constLast().startsWith("rtl:0:121.5M:33:"));

    prefs.setExtraArgs(QStringLiteral("stray"));
    const QVariantMap appExtras = starter.validate(usb);
    check(!appExtras.value("ok").toBool() && appExtras.value("category") == "appExtras");
    checkWhoMends(starter, usb, tcp, "receiver", {});
    prefs.setExtraArgs(QStringLiteral("-r a"));
    checkWhoMends(starter, usb, tcp, "receiver input", {});
    prefs.setExtraArgs(QStringLiteral("-7 a"));
    checkWhoMends(starter, usb, tcp, "recordings", {});
    /* The app's options come before what is wrong with the list, whose own faults are its own to mend. */
    checkWhoMends(starter, usb, tcp, "recordings and list", {{"gainDb", 50}});
    prefs.setExtraArgs(QStringLiteral("--bogus"));
    checkWhoMends(starter, usb, tcp, "unknown option", {});
    checkWhoMends(starter, usb, tcp, "unknown option and list", {{"gainDb", 50}});
    prefs.setExtraArgs(QString());
    checkWhoMends(starter, usb, tcp, "list", {{"gainDb", 50}});
    checkWhoMends(starter, usb, tcp, "PPM the app receiver replaces", {{"ppm", "x"}});
    QSettings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
              AppPrefs::settingsApplication())
        .setValue("receiver/choice", R"({"kind":"soapy"})");
    const QVariantMap damaged = starter.validate(usb);
    check(!damaged.value("ok").toBool() && damaged.value("category") == "receiver");
    check(starter.startLists({usb, tcp}, nullptr).value("category") == "receiver");
    checkWhoMends(starter, usb, tcp, "damaged", {});
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
                     AppPrefs::settingsApplication());
    stored.remove(QStringLiteral("receiver/choice"));
    check(prefs.appReceiver().value("kind").toString().isEmpty() && !prefs.appReceiver().value("damaged").toBool());
}

/* Remove every app receiver key, as a fresh install has none. */
static void
clearAppReceiver() {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
                     AppPrefs::settingsApplication());
    stored.remove(QStringLiteral("receiver/choice"));
}

/* Gate r1 F7, F8, F9: Save holds a list to its own tuner while the next start judges the app receiver; a bundle's
   preflight finds what startLists() would refuse, naming the list, before anything is written; a scan refused for the
   app's own extra options says Settings fixes it, on every path. */
static void
checkReceiverSaveBundleAndExtras(const QTemporaryDir& dir) {
    AppPrefs prefs;
    const auto freqEntry = [](const QString& uid, const QString& mhz) {
        return QVariantMap{{"uid", uid}, {"kind", "freq"}, {"protocol", "p25"}, {"freqMhz", mhz}, {"enabled", true}};
    };
    QVariantMap low{
        {"uid", "save-low"}, {"name", "Low"}, {"sourceType", "usb"}, {"entries", QVariantList{freqEntry("lo1", "10")}}};
    ScanListStarter starter(&prefs, nullptr);
    // F7: an RTL list with a 10 MHz target saves under an app Airspy; its next start is refused.
    check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    check(starter.validateSaved(low).value("ok").toBool());
    check(!starter.validate(low).value("ok").toBool());
    // ... and an Airspy list with it does not save under an app RTL-SDR, though its next start would run.
    QVariantMap airspyLow = low;
    airspyLow.insert("sourceType", "airspy");
    check(prefs.setAppReceiver({{"kind", "usb"}}));
    check(!starter.validateSaved(airspyLow).value("ok").toBool()
          && starter.validateSaved(airspyLow).value("error").toString().contains("10.000000 MHz"));
    check(starter.validate(airspyLow).value("ok").toBool());

    // F8: the bundle as startLists() judges it, by UID, writing no CSV.
    QVariantMap first{
        {"uid", "bundle-a"}, {"name", "A"}, {"sourceType", "usb"}, {"entries", QVariantList{freqEntry("a1", "851.5")}}};
    QVariantMap second{{"uid", "bundle-b"},  {"name", "B"},  {"sourceType", "rtltcp"},
                       {"host", "10.0.2.2"}, {"port", 1234}, {"entries", QVariantList{freqEntry("b1", "852.5")}}};
    QVariantMap lists{{"bundle-a", first}, {"bundle-b", second}};
    starter.setListLookup([&lists](const QString& uid) { return lists.value(uid).toMap(); });
    check(starter.preflightBundle("bundle-a", {"bundle-b"}).isEmpty());
    {
        // Gate r2 R20 (r3 H11): the preflight writes nothing. With a regular file where the cache folder must be, every
        // staging fails, whoever runs the test (a root container's CAP_DAC_OVERRIDE writes through permissions): a
        // validation, which stages a CSV, fails, the preflight still passes, and the file is left as it was.
        const QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        const QString aside = cache + QStringLiteral(".aside");
        const bool hadCache = QFileInfo(cache).isDir();
        check(!hadCache || QDir().rename(cache, aside));
        check(writePrivate(cache, "not a folder"));
        check(!starter.validate(first).value("ok").toBool());
        check(starter.preflightBundle("bundle-a", {"bundle-b"}).isEmpty());
        check(QFileInfo(cache).isFile() && QFileInfo(cache).size() == 12);
        check(QFile::remove(cache));
        check(!hadCache || QDir().rename(aside, cache));
    }
    second.insert("gainDb", 20);
    lists.insert("bundle-b", second);
    QVariantMap refused = starter.preflightBundle("bundle-a", {"bundle-b"});
    check(refused.value("uid") == "bundle-b" && refused.value("category") == "item"
          && refused.value("message").toString().contains("different gain"));
    // Gate r3 H5: the late refusal at start names the list too, which Edit opens.
    const QVariantMap late = starter.startLists({first, second}, nullptr);
    check(!late.value("ok").toBool() && late.value("uid") == "bundle-b" && late.value("category") == "item");
    {
        // Gate r4 K2: a list that fails only when its CSV is written (its folder is a regular file here) is named too.
        QVariantMap joinable = second;
        joinable.remove("gainDb");
        const QString folder = QFileInfo(dsd_qt::scan_list_csv_path("bundle-b", "B", 2)).absolutePath();
        QDir(folder).removeRecursively();
        check(QDir().mkpath(QFileInfo(folder).absolutePath()));
        check(writePrivate(folder, "x"));
        const QVariantMap unwritten = starter.startLists({first, joinable}, nullptr);
        check(!unwritten.value("ok").toBool() && unwritten.value("uid") == "bundle-b");
        check(QFile::remove(folder));
        // Gate r4 K8: a bundle of more lists than one session scans is refused before any of them is looked at.
        QStringList many;
        for (int i = 0; i < DSD_TRUNK_SCAN_MAX_LISTS; ++i) {
            many << QStringLiteral("bundle-b");
        }
        const QVariantMap tooMany = starter.preflightBundle("bundle-a", many);
        check(tooMany.value("uid") == "bundle-a"
              && tooMany.value("message").toString().contains(QString::number(DSD_TRUNK_SCAN_MAX_LISTS)));
    }
    const QString csvFolder = QFileInfo(dsd_qt::scan_list_csv_path("bundle-b", "B", 1)).absolutePath();
    check(!QDir(csvFolder).exists() || QDir(csvFolder).entryList(QDir::Files).isEmpty());
    refused = starter.preflightBundle("bundle-a", {"gone"});
    check(refused.value("uid") == "gone" && !refused.value("message").toString().isEmpty());
    clearAppReceiver();
    refused = starter.preflightBundle("bundle-a", {"bundle-b"});
    check(refused.value("uid") == "bundle-b" && refused.value("message").toString().contains("different radio source"));
    QSettings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
              AppPrefs::settingsApplication())
        .setValue("receiver/choice", R"({"kind":"soapy"})");
    refused = starter.preflightBundle("bundle-a", {});
    check(refused.value("uid") == "bundle-a" && refused.value("category") == "receiver");
    clearAppReceiver();

    // F8 (addendum): every list's own start checks on the receiver it runs on, the first refusal naming its list.
    {
        // Gate r3 H8: an entry whose saved system is gone tunes nothing, so the Airspy range names no 0 MHz target;
        // the check says that the system is missing, as the list's start does.
        check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
        QVariantMap orphan = first;
        orphan.insert("uid", "bundle-o");
        orphan.insert(
            "entries",
            QVariantList{freqEntry("o1", "851.5"),
                         QVariantMap{{"uid", "o2"}, {"kind", "system"}, {"systemUid", "gone"}, {"enabled", true}}});
        lists.insert("bundle-o", orphan);
        const QVariantMap orphaned = starter.preflightBundle("bundle-o", {});
        check(!orphaned.value("message").toString().contains("0.000000"));
        const SavedSystemsModel none;
        ScanListStarter withSystems(&prefs, &none);
        withSystems.setListLookup([&lists](const QString& uid) { return lists.value(uid).toMap(); });
        const QVariantMap missing = withSystems.preflightBundle("bundle-o", {});
        check(missing.value("message").toString().endsWith("A saved system in this list no longer exists.")
              && missing.value("uid") == "bundle-o");
        check(!starter.validate(orphan).value("ok").toBool());
        // So it says of a decryption profile that cannot be used: this starter has none to ask.
        QVariantMap keyed = first;
        keyed.insert("uid", "bundle-o");
        QVariantMap digital = freqEntry("o1", "851.5");
        digital.insert("decryptionMode", "profile");
        digital.insert("decryptionProfileUid", "gone");
        keyed.insert("entries", QVariantList{digital});
        lists.insert("bundle-o", keyed);
        const QString why = starter.validate(keyed).value("error").toString();
        check(!why.isEmpty() && starter.preflightBundle("bundle-o", {}).value("message").toString().endsWith(why));
        lists.remove("bundle-o");
        clearAppReceiver();
    }
    second.remove("gainDb");
    lists.insert("bundle-b", second);
    check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    check(starter.preflightBundle("bundle-a", {}).isEmpty());
    check(starter.preflightBundle("bundle-a", {"bundle-b"}).isEmpty());
    QVariantMap lowCompanion = second;
    lowCompanion.insert("entries", QVariantList{freqEntry("b2", "10")});
    lists.insert("bundle-b", lowCompanion);
    refused = starter.preflightBundle("bundle-a", {"bundle-b"});
    check(refused.value("uid") == "bundle-b" && refused.value("category") == "item"
          && refused.value("message").toString().contains("10.000000 MHz"));
    // Issue #1044: the decoder's check of the session's argv comes after every list's own checks: with the app's
    // arguments refused too, the companion's range is still what the preflight names first ...
    prefs.setExtraArgs(QStringLiteral("--bogus"));
    refused = starter.preflightBundle("bundle-a", {"bundle-b"});
    check(refused.value("uid") == "bundle-b" && refused.value("message").toString().contains("10.000000 MHz"));
    // ... and, the lists sound, the app's arguments are, on the primary, for Settings to mend, with a sentence for a
    // screen that has no Retry; a hold the start can carry changes nothing.
    lists.insert("bundle-b", second);
    refused = starter.preflightBundle("bundle-a", {"bundle-b"}, QStringLiteral("--print-config"));
    check(refused.value("uid") == "bundle-a" && refused.value("category") == "appExtras"
          && refused.value("field") == "appExtras"
          && refused.value("message").toString()
                 == QStringLiteral("\u201cA\u201d: The Extra decoder arguments in Settings were refused: Unrecognized "
                                   "option (argument 1). Edit them, then tap Retry.")
          && refused.value("shortText").toString()
                 == QStringLiteral("\u201cA\u201d: The Extra decoder arguments in Settings were refused: Unrecognized "
                                   "option (argument 1)."));
    check(starter.startStructureRefusal(first).value("category") == "appExtras");
    // Save judges the list as stored: the app's refused arguments do not block it; its next start refuses.
    check(starter.validateSaved(first).value("ok").toBool());
    check(!starter.validate(first).value("ok").toBool() && starter.validate(first).value("category") == "appExtras");
    // A hold the start could not carry (a control character) is refused before any request.
    prefs.setExtraArgs(QString());
    check(starter.preflightBundle("bundle-a", {"bundle-b"}, QStringLiteral("bad\nhold")).value("message").toString()
          == QStringLiteral("This scan list cannot start held on that channel."));
    // The start names what the preflight names first: with the app's arguments refused too, a join conflict still
    // comes first (the decoder's check of the session's argv is after the joins on the start path as well).
    prefs.setExtraArgs(QStringLiteral("--bogus"));
    QVariantMap voiceOnly = second;
    voiceOnly.insert("voiceOnly", true);
    const QVariantMap joinFirst = starter.startLists({first, voiceOnly}, nullptr);
    check(!joinFirst.value("ok").toBool() && joinFirst.value("uid") == "bundle-b"
          && joinFirst.value("category") == "item"
          && joinFirst.value("error").toString().contains("different voice-only setting"));
    const QVariantMap structureLast = starter.startLists({first, second}, nullptr);
    check(!structureLast.value("ok").toBool() && structureLast.value("category") == "appExtras"
          && structureLast.value("code") == "extra-structure"
          && structureLast.value("detail") == "Unrecognized option (argument 1)");
    prefs.setExtraArgs(QString());
    {
        // The candidate the preflight judges is the session the start builds: a list file for each list, the recording
        // folder where the start records, the hold after the last list, the receiver's options last; nothing written.
        struct Sessions : RecordingSessions {
            int begun = 0;

            QString
            beginSession(const QString&, const QString&, const QString&) override {
                ++begun;
                return QStringLiteral("/recordings");
            }

            void
            endSession() override {}
        } sessions;

        // The list files the start would write, in the test's own storage: none is written by the check.
        const QString fileA = dsd_qt::scan_list_csv_path("bundle-a", "A", 1);
        const QString fileB = dsd_qt::scan_list_csv_path("bundle-b", "B", 2);
        QFile::remove(fileA);
        QFile::remove(fileB);
        starter.setRecordingSessions(&sessions);
        const QStringList candidate =
            starter.sessionCandidate({first, second}, dsd_qt::session_args_prefs(&prefs), false, "desk-1");
        const qsizetype lastList = candidate.lastIndexOf(QStringLiteral("--trunk-scan"));
        check(candidate.count(QStringLiteral("--trunk-scan")) == 2);
        check(candidate.value(lastList + 2) == QStringLiteral("--trunk-scan-hold")
              && candidate.value(lastList + 3) == "desk-1");
        check(candidate.contains(QStringLiteral("-7")) && candidate.contains(QStringLiteral("--wav-journal")));
        check(candidate.lastIndexOf(QStringLiteral("-i")) > lastList);
        check(sessions.begun == 0 && !QFileInfo::exists(fileA) && !QFileInfo::exists(fileB));
        starter.setRecordingSessions(nullptr);
    }
    check(starter.preflightBundle("bundle-a", {"bundle-b"}, QStringLiteral("--print-config")).isEmpty());
    check(starter.startStructureRefusal(first).isEmpty());
    {
        // Issue #1044 (review r4): a relative side file is judged as the start resolves it: in a folder whose path the
        // start refuses (a comma), the preflight refuses the list as its start does, before any request or stop.
        const QString was = QDir::currentPath();
        const QString odd = dir.filePath(QStringLiteral("odd,folder"));
        check(QDir().mkpath(odd) && QDir::setCurrent(odd));
        QVariantMap relative = first;
        relative.insert("groupCsvPath", "groups.csv");
        lists.insert("bundle-a", relative);
        check(!starter.validate(relative).value("ok").toBool());
        check(!starter.preflightBundle("bundle-a", {}).isEmpty());
        lists.insert("bundle-a", first);
        check(QDir::setCurrent(was));
    }
    lists.insert("bundle-b", lowCompanion);
    QVariantMap lowPrimary = first;
    lowPrimary.insert("entries", QVariantList{freqEntry("a2", "10")});
    lists.insert("bundle-a", lowPrimary);
    refused = starter.preflightBundle("bundle-a", {});
    check(refused.value("uid") == "bundle-a" && refused.value("message").toString().contains("10.000000 MHz"));
    lists.insert("bundle-a", first);
    lists.insert("bundle-b", second);
    const QString lowCsv = dir.filePath("bundle-low-targets.csv");
    check(writePrivate(lowCsv, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                               "low,p25-conventional,10000000,,,,,\n"));
    starter.setTargetFileLookup([&lowCsv](const QString& candidate) { return candidate == lowCsv; });
    lists.insert("bundle-c", QVariantMap{{"uid", "bundle-c"},
                                         {"name", "C"},
                                         {"sourceType", "usb"},
                                         {"targetSource", "csv"},
                                         {"targetsCsvPath", lowCsv}});
    refused = starter.preflightBundle("bundle-a", {"bundle-c"});
    check(refused.value("uid") == "bundle-c" && refused.value("message").toString().contains("10.000000 MHz"));
    {
        // PR follow-up: a readable target CSV the library no longer has is refused before USB with the start's own
        // text, on the app Airspy and on the list's own tuner alike, and nothing inspects it: not the TETRA probe
        // either, its cache emptied first so a warm one cannot hide that.
        starter.setTargetFileLookup([](const QString&) { return false; });
        starter.forgetTargetFiles();
        const int inspected_before = csv_inspections(lowCsv);
        refused = starter.preflightBundle("bundle-a", {"bundle-c"});
        check(
            refused.value("uid") == "bundle-c" && refused.value("category") == "item"
            && refused.value("message").toString().contains(QStringLiteral("The selected target CSV is unavailable")));
        clearAppReceiver();
        refused = starter.preflightBundle("bundle-c", {});
        check(
            refused.value("uid") == "bundle-c"
            && refused.value("message").toString().contains(QStringLiteral("The selected target CSV is unavailable")));
        check(csv_inspections(lowCsv) == inspected_before);
        check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
        starter.setTargetFileLookup([&lowCsv](const QString& candidate) { return candidate == lowCsv; });
    }
    {
        // Gate r5 L7: a target CSV the Airspy pass cannot read is no list with nothing to tune: refused, named.
        QVariantMap missing = lists.value("bundle-c").toMap();
        missing.insert("uid", "bundle-m");
        missing.insert("name", "M");
        missing.insert("targetsCsvPath", dir.filePath("bundle-missing-targets.csv"));
        lists.insert("bundle-m", missing);
        refused = starter.preflightBundle("bundle-a", {"bundle-m"});
        check(refused.value("uid") == "bundle-m" && refused.value("category") == "item"
              && refused.value("message").toString().startsWith(QStringLiteral("“M”: ")));
        refused = starter.preflightBundle("bundle-m", {});
        check(refused.value("uid") == "bundle-m" && !refused.value("message").toString().isEmpty());
        check(!QFileInfo::exists(dir.filePath("bundle-missing-targets.csv")));
        lists.remove("bundle-m");
    }
    prefs.setExtraArgs(QStringLiteral("stray"));
    refused = starter.preflightBundle("bundle-a", {"bundle-b"});
    check(refused.value("uid") == "bundle-a" && refused.value("category") == "appExtras");
    prefs.setExtraArgs(QString());
    QVariantMap dmo{
        {"uid", "bundle-d"},
        {"name", "D"},
        {"sourceType", "usb"},
        {"bandwidthKhz", 48},
        {"entries",
         QVariantList{QVariantMap{
             {"uid", "d1"}, {"kind", "freq"}, {"protocol", "tetra_dmo"}, {"freqMhz", "430.5"}, {"enabled", true}}}}};
    lists.insert("bundle-d", dmo);
    refused = starter.preflightBundle("bundle-d", {});
    check(refused.value("uid") == "bundle-d" && refused.value("message").toString().contains("72 kHz"));
    refused = starter.preflightBundle("bundle-a", {"bundle-d"});
    check(refused.value("uid") == "bundle-d" && !refused.value("message").toString().isEmpty());
    clearAppReceiver();

    // F9: a scan-wide option among the app's extra options is Settings' to remove, on each path.
    prefs.setExtraArgs(QStringLiteral("-T"));
    check(starter.validate(first).value("category") == "appExtras");
    check(starter.preflightBundle("bundle-a", {}).value("category") == "appExtras");
    second.remove("gainDb");
    lists.insert("bundle-b", second);
    check(prefs.setAppReceiver({{"kind", "usb"}}));
    check(starter.startLists({first, second}, nullptr).value("category") == "appExtras");
    const QString targetPath = dir.filePath("extras-targets.csv");
    check(writePrivate(targetPath, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                                   "site,p25-conventional,851500000,,,,,\n"));
    starter.setTargetFileLookup([&targetPath](const QString& candidate) { return candidate == targetPath; });
    const QVariantMap csvList{{"uid", "extras-csv"},
                              {"name", "CSV"},
                              {"sourceType", "usb"},
                              {"targetSource", "csv"},
                              {"targetsCsvPath", targetPath}};
    check(starter.validate(csvList).value("category") == "appExtras");
    prefs.setExtraArgs(QString());
    check(starter.validate(csvList).value("ok").toBool());
    // Gate r5m: on any other tuner the targets are inspected only once the arguments build: not for a refused start.
    // Counted at every dsd_app_scan_csv_inspect() call of scan_start.cpp for the file, the TETRA cache already warm.
    const int usbInspections = csv_inspections(targetPath);
    prefs.setExtraArgs(QStringLiteral("-T"));
    check(starter.validate(csvList).value("category") == "appExtras");
    check(csv_inspections(targetPath) == usbInspections);
    prefs.setExtraArgs(QString());
    check(starter.validate(csvList).value("ok").toBool());
    check(csv_inspections(targetPath) == usbInspections + 1);
    // Gate r2 G10: an imported CSV is read for its Airspy target frequencies only on an Airspy tuner.
    const int airspyReads = dsd_qt::scan_list_airspy_csv_reads_for_test();
    check(starter.validate(csvList).value("ok").toBool());
    lists.insert("extras-csv", csvList);
    check(starter.preflightBundle("extras-csv", {}).isEmpty());
    check(dsd_qt::scan_list_airspy_csv_reads_for_test() == airspyReads);
    check(prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    check(starter.preflightBundle("extras-csv", {}).isEmpty());
    check(dsd_qt::scan_list_airspy_csv_reads_for_test() == airspyReads + 1);
    // Gate r5f: preparing an Airspy CSV list inspects its targets once, for the range and the DSP-rate warning both.
    const int inspections = csv_inspections(targetPath);
    check(starter.validate(csvList).value("ok").toBool());
    check(csv_inspections(targetPath) == inspections + 1);
    clearAppReceiver();
}

/* Issue #708: a scan list's start asks the call recording store for the list's folder before the host starts, names
 * it in the argv, and frees it when the start did not happen; a draft asks for none. */
static void
checkRecordingSessions(ScanListStarter& starter, const QVariantMap& list) {
    struct Sessions : RecordingSessions {
        QStringList calls;

        QString
        beginSession(const QString& kind, const QString& uid, const QString& name) override {
            calls.append(QStringLiteral("begin %1 %2 %3").arg(kind, uid, name));
            return QStringLiteral("/recordings/folder");
        }

        void
        endSession() override {
            calls.append(QStringLiteral("end"));
        }
    } sessions;

    struct Host : DecoderHost {
        QStringList* calls = nullptr;
        QStringList received;
        bool accept = true;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& argv) override {
            received = argv;
            calls->append(QStringLiteral("start"));
            return accept;
        }

        void
        stop() override {}
    } host;

    host.calls = &sessions.calls;
    starter.setRecordingSessions(&sessions);
    const QString begin =
        QStringLiteral("begin scan %1 %2").arg(list.value("uid").toString(), list.value("name").toString());
    check(starter.start(list, &host).value("started").toBool());
    check(sessions.calls == QStringList({begin, QStringLiteral("start")}));
    const qsizetype folderAt = host.received.indexOf(QStringLiteral("-7"));
    check(folderAt >= 0 && host.received.value(folderAt + 1) == QStringLiteral("/recordings/folder")
          && host.received.count(QStringLiteral("--wav-journal")) == 1);
    sessions.calls.clear();
    host.accept = false;
    check(!starter.start(list, &host).value("started").toBool());
    check(sessions.calls == QStringList({begin, QStringLiteral("start"), QStringLiteral("end")}));
    // A draft cannot start: no folder is made for it.
    sessions.calls.clear();
    host.accept = true;
    QVariantMap draft = list;
    draft.insert(QStringLiteral("isDraft"), true);
    const auto refused = starter.start(draft, &host);
    check(!refused.value("ok").toBool() && !refused.value("started").toBool() && sessions.calls.isEmpty());
    starter.setRecordingSessions(nullptr);
}

// Issue #697: a manual list's CSV is named after the list, so the engine names the list (toasts, logs, the API) as
// the app does, never by its UUID: unsafe characters made "_", blanks and trailing dots dropped, device names kept
// apart (with or without an extension), no '$' or leading '~' for the engine's path expansion to read, cut to 31 UTF-8
// bytes on a character, and "list N" for nothing left.
static void
checkCsvStem() {
    const struct {
        const char* name;
        const char* stem;
    } cases[] = {
        {"Security", "Security"},
        {"Fire v2.1", "Fire v2.1"},
        {"a/b\\c<d>e:f\"g|h?i*j", "a_b_c_d_e_f_g_h_i_j"},
        {"tab\there\x01", "tab_here_"},
        {"  padded  ", "padded"},
        {"dots...", "dots"},
        {"..", "list 3"},
        {"", "list 3"},
        {"   ", "list 3"},
        {"CON", "CON_"},
        {"lpt1", "lpt1_"},
        {"Console", "Console"},
        /* A device name is one whatever follows its first dot, blanks before the dot not counting. */
        {"CON.local", "CON_.local"},
        {"LPT1.backup", "LPT1_.backup"},
        {"aux .txt", "aux_ .txt"},
        {"Console.local", "Console.local"},
        /* COM and LPT with a superscript 1, 2 or 3 are device names too; a superscript 4 is not. */
        {"COM\xc2\xb9", "COM\xc2\xb9_"},
        {"com\xc2\xb2.log", "com\xc2\xb2_.log"},
        {"LPT\xc2\xb3", "LPT\xc2\xb3_"},
        {"lpt\xc2\xb9 .txt", "lpt\xc2\xb9_ .txt"},
        {"COM\xe2\x81\xb4", "COM\xe2\x81\xb4"},
        /* Nothing the engine's path expansion reads: no '$', and no '~' to start. */
        {"Fire $5", "Fire _5"},
        {"$HOME", "_HOME"},
        {"${X}", "_{X}"},
        {"~home", "_home"},
        {"  ~home", "_home"},
        {"a~b", "a~b"},
        /* No hidden file: a leading dot becomes '_'. */
        {".Dispatch", "_Dispatch"},
        {"  .Dispatch", "_Dispatch"},
        {"Dispatch.v2", "Dispatch.v2"},
        {"0123456789012345678901234567890123456789", "0123456789012345678901234567890"},
        /* 15 two-byte characters fit in 30 bytes; the 16th would make 32. */
        {"\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3"
         "\xa9"
         "\xc3\xa9\xc3\xa9",
         "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3"
         "\xa9"
         "\xc3\xa9"},
        /* A four-byte character is never split: 7 of them are 28 bytes, the 8th would be 32. */
        {"\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93"
         "\xbb"
         "\xf0\x9f\x93\xbb",
         "\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93\xbb\xf0\x9f\x93"
         "\xbb"},
    };

    for (const auto& c : cases) {
        const QString got = scan_list_csv_stem(QString::fromUtf8(c.name), 3);
        if (got != QString::fromUtf8(c.stem)) {
            std::fprintf(stderr, "stem of '%s': got '%s' want '%s'\n", c.name, got.toUtf8().constData(), c.stem);
        }
        check(got == QString::fromUtf8(c.stem));
        check(got.toUtf8().size() <= 31);
    }
    check(scan_list_csv_path("u-1", "Security", 1).endsWith("/scan_lists/u-1/Security.csv"));
    /* A copied target list names its files as Qt would from the folder of the copy. */
    for (const char* file : {"/c/imports/g.csv", "/c/scan_lists/u/g.csv", "/c/scan_lists/ux/g.csv", "/g.csv",
                             "/c/scan_lists/../imports/./g.csv", "/c//imports/a b.csv"}) {
        check(QString::fromStdString(dsd_library::path_seen_from("/c/scan_lists/u", file))
              == QDir("/c/scan_lists/u").relativeFilePath(QDir::cleanPath(file)));
    }
#ifdef Q_OS_WIN
    /* What lies on another drive or share is named whole, as Qt does for a drive. */
    check(dsd_library::path_seen_from("C:/c/scan_lists/u", "D:/g.csv") == "D:/g.csv"
          && QDir("C:/c/scan_lists/u").relativeFilePath("D:/g.csv") == "D:/g.csv");
    check(dsd_library::path_seen_from("//server/one/u", "//server/two/g.csv") == "//server/two/g.csv");
#endif
}

// A list named with characters the engine's path expansion reads ("Fire $5") runs: its CSV, as saved, is the file the
// engine's opener reads at that path, not "Fire " and an empty variable.
static void
checkCsvPathReadsAsSaved() {
    QVariantMap entry{
        {"kind", "freq"}, {"name", "Simplex"}, {"protocol", "p25"}, {"freqMhz", "851.5"}, {"enabled", true}};
    ScanListsModel model;
    check(model.add({{"name", "Fire $5"}, {"sourceType", "usb"}, {"entries", QVariantList{entry}}}));
    const int row = model.count() - 1;
    ScanListStarter starter(nullptr, nullptr);
    const auto built = starter.build(model.get(row));
    const QString path = built.value("csvPath").toString();
    check(built.value("ok").toBool() && QFile::exists(path));
    char opened[2048] = {};
    const bool reads = dsd_path_resolve_user_read_file(path.toUtf8().constData(), opened, sizeof opened) == 0;
    if (!reads || QString::fromUtf8(opened) != path) {
        std::fprintf(stderr, "'%s' opens as '%s'\n", path.toUtf8().constData(), reads ? opened : "(nothing)");
    }
    check(reads && QString::fromUtf8(opened) == path);
    check(model.remove(row));
}

// The list's folder holds its one CSV: a rename leaves no file under the old name, the file older versions wrote
// beside the folder goes at the next build, and removing the list removes the folder.
static void
checkCsvFolder() {
    QVariantMap entry{
        {"kind", "freq"}, {"name", "Simplex"}, {"protocol", "p25"}, {"freqMhz", "851.5"}, {"enabled", true}};
    ScanListsModel model;
    check(model.add({{"name", "Fire / EMS"}, {"sourceType", "usb"}, {"entries", QVariantList{entry}}}));
    const int row = model.count() - 1;
    const QString uid = model.get(row).value("uid").toString();
    const QString legacy = json_store_path("scan_lists/" + uid + ".csv");
    QDir().mkpath(QFileInfo(legacy).absolutePath());
    QFile old(legacy);
    check(old.open(QIODevice::WriteOnly) && old.write("id,type\n") > 0);
    old.close();
    ScanListStarter starter(nullptr, nullptr);
    const auto first = starter.build(model.get(row));
    check(first.value("ok").toBool() && first.value("csvPath").toString().endsWith("/" + uid + "/Fire _ EMS.csv"));
    const auto args = first.value("args").toStringList();
    check(args.value(args.indexOf("--trunk-scan") + 1) == first.value("csvPath").toString());
    check(QFile::exists(first.value("csvPath").toString()) && !QFile::exists(legacy));
    check(model.update(row, {{"name", "Fire"}}));
    /* A hidden CSV left in the folder (a list name that once started with a dot) goes at the next build too. */
    const QString hidden = json_store_path("scan_lists/" + uid + "/.Dispatch.csv");
    QFile stale(hidden);
    check(stale.open(QIODevice::WriteOnly) && stale.write("id,type\n") > 0);
    stale.close();
    const auto renamed = starter.build(model.get(row));
    check(renamed.value("ok").toBool() && renamed.value("csvPath").toString().endsWith("/" + uid + "/Fire.csv"));
    const QDir folder(json_store_path("scan_lists/" + uid));
    check(folder.entryList({"*.csv"}, QDir::Files | QDir::Hidden) == QStringList{"Fire.csv"} && !QFile::exists(hidden));
    /* And removing the list removes the folder, a hidden file in it included. */
    QFile stale2(hidden);
    check(stale2.open(QIODevice::WriteOnly) && stale2.write("id,type\n") > 0);
    stale2.close();
    check(model.remove(row));
    check(!folder.exists() && !QFile::exists(legacy) && !QFile::exists(hidden));
}

// Removing a list touches nothing where scan_lists is a link: what it names is not the app's.
static void
checkRemoveThroughALinkedFolder() {
    ScanListsModel model;
    check(model.add({{"name", "Linked"}, {"sourceType", "usb"}, {"entries", QVariantList{}}}));
    const int row = model.count() - 1;
    const QString uid = model.get(row).value("uid").toString();
    const QTemporaryDir outside;
    check(!uid.isEmpty() && outside.isValid());
    const QString inFolder = outside.filePath(uid + "/kept.csv");
    const QString beside = outside.filePath(uid + ".csv");
    check(QDir().mkpath(outside.filePath(uid)));
    for (const QString& path : {inFolder, beside}) {
        QFile file(path);
        check(file.open(QIODevice::WriteOnly) && file.write("id,type\n") > 0);
    }
    const QString lists = json_store_path("scan_lists");
    check(json_store_remove_tree(lists) && dsd_test_qt_symlink(outside.path(), lists));
    check(model.remove(row));
    check(QFile::exists(inFolder) && QFile::exists(beside));
    check(json_store_remove_tree(lists) && QFile::exists(inFolder));
}

namespace {
// A host that keeps the argv of its last start.
struct ArgvHost : DecoderHost {
    QStringList received;

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& argv) override {
        received = argv;
        return true;
    }

    void
    stop() override {}
};

dsd_trunk_tune_result
acceptTune(dsd_opts*, dsd_state*, long int, int, uint64_t) {
    return DSD_TRUNK_TUNE_RESULT_OK;
}

// An imported targets file as the import stores it: imports/bundles/<id>/targets.csv, its talkgroup file beside it
// and named relative to it.
QString
writeImportedBundle(const QString& root, const QString& id, uint32_t hz, const QByteArray& groupName) {
    const QString folder = root + "/" + id;
    QDir().mkpath(folder + "/rev");
    QFile groups(folder + "/rev/0.csv");
    check(groups.open(QIODevice::WriteOnly) && groups.write("id,mode,name\n123,B," + groupName + "\n") > 0);
    groups.close();
    QFile targets(folder + "/targets.csv");
    const QByteArray body = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n" + id.toUtf8()
                            + ",p25-conventional," + QByteArray::number(hz) + ",,,,,-G rev/0.csv\n";
    check(targets.open(QIODevice::WriteOnly) && targets.write(body) == body.size());
    targets.close();
    return targets.fileName();
}
} // namespace

// Issue #697: every imported list is stored as targets.csv, so the decoder named each one "targets". Each now runs
// from its own copy named after the list, its companion files still found: two imported lists started together are
// named apart in the argv and by the real coordinator, each target with its own talkgroups.
static void
checkImportedListsNamedApart() {
    // Where the import keeps them: a copy names its companions relative to itself, which needs one drive on Windows.
    const QString root = json_store_path("imports/bundles");
    const QString hospitalFile = writeImportedBundle(root, "hospital-target", 852012500U, "Hospital TG");
    const QString parksFile = writeImportedBundle(root, "parks-target", 853012500U, "Parks TG");
    const QByteArray hospitalBefore = [&] {
        QFile f(hospitalFile);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }();
    ScanListsModel model;
    const QVariantMap common{{"sourceType", "rtltcp"}, {"host", "127.0.0.1"}, {"port", 1234}, {"targetSource", "csv"}};
    QVariantMap hospital = common;
    hospital.insert("name", "Hospital");
    hospital.insert("targetsCsvPath", hospitalFile);
    QVariantMap parks = common;
    parks.insert("name", "Parks");
    parks.insert("targetsCsvPath", parksFile);
    check(model.add(hospital) && model.add(parks));
    hospital = model.get(model.count() - 2);
    parks = model.get(model.count() - 1);
    ScanListStarter starter(nullptr, nullptr);
    starter.setTargetFileLookup([&](const QString& path) { return path == hospitalFile || path == parksFile; });
    ArgvHost host;
    const auto started = starter.startLists({hospital, parks}, &host);
    check(started.value("started").toBool());
    QStringList paths;
    for (qsizetype i = 0; i + 1 < host.received.size(); ++i) {
        if (host.received.at(i) == "--trunk-scan") {
            paths << host.received.at(i + 1);
        }
    }
    check(paths
          == QStringList({scan_list_csv_path(hospital.value("uid").toString(), "Hospital", 1),
                          scan_list_csv_path(parks.value("uid").toString(), "Parks", 2)}));
    // The imported file is never written.
    QFile original(hospitalFile);
    check(original.open(QIODevice::ReadOnly) && original.readAll() == hospitalBefore);
    original.close();

    // The real coordinator over those copies: the lists named after the lists, and the target first in the
    // rotation holding its own talkgroups from the file its copy names. Run in both orders, so each copy's companion
    // is read.
    const struct {
        int first;
        const char* names[2];
        const char* group;
    } orders[] = {{0, {"Hospital", "Parks"}, "Hospital TG"}, {1, {"Parks", "Hospital"}, "Parks TG"}};

    for (const auto& order : orders) {
        auto* opts = new dsd_opts{};
        auto* state = new dsd_state{};
        initOpts(opts);
        // No sound card: initOpts() picks the PulseAudio output, which a scan opens, and libpulse then makes a runtime
        // folder in TMPDIR wherever XDG_RUNTIME_DIR is unset.
        opts->audio_out_type = 9;
        initState(state);
        opts->trunk_scan_enabled = 1;
        opts->use_rigctl = 1;
        opts->trunk_scan_list_count = 2;
        for (int i = 0; i < 2; ++i) {
            DSD_SNPRINTF(opts->trunk_scan_lists[i].path, sizeof opts->trunk_scan_lists[i].path, "%s",
                         paths.value((order.first + i) % 2).toUtf8().constData());
        }
        dsd_trunk_tuning_hooks hooks{};
        hooks.tune_to_freq_request = acceptTune;
        hooks.tune_to_cc_request = acceptTune;
        dsd_trunk_tuning_hooks_set(hooks);
        char error[256]{};
        const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
        if (!initialized) {
            std::fprintf(stderr, "imported lists: %s\n", error);
        }
        check(initialized);
        if (initialized) {
            check(state->trunk_scan_list_count == 2
                  && QString::fromUtf8(state->trunk_scan_lists[0].name) == QLatin1String(order.names[0])
                  && QString::fromUtf8(state->trunk_scan_lists[1].name) == QLatin1String(order.names[1]));
            dsd_tg_policy_lookup found{};
            check(dsd_tg_policy_lookup_id(state, 123, &found) == 0
                  && QString::fromUtf8(found.entry.name) == QLatin1String(order.group));
        }
        dsd_engine_trunk_scan_shutdown(opts, state);
        dsd_trunk_tuning_hooks_set({});
        dsd_trunk_scan_hooks_set(nullptr);
        freeState(state);
        delete state;
        delete opts;
    }
    check(model.remove(model.count() - 1) && model.remove(model.count() - 1));
}

/* Issue #801: a list's fallback talkgroups and radio IDs name library files too. Removing such a file empties that
 * field (the list keeps running, without it, and is no draft), names the list beforehand, and is saved. */
static void
checkFallbackPathsClear() {
    ScanListsModel model;
    const QString groups = json_store_path("imports/groups.csv");
    const QString aliases = json_store_path("imports/aliases.csv");
    const QVariantList entries{QVariantMap{{"kind", "freq"}, {"protocol", "p25"}, {"freqMhz", "851.0125"}}};
    check(model.add({{"name", "Fallback"}, {"groupCsvPath", groups}, {"srcCsvPath", aliases}, {"entries", entries}}));
    const int row = model.count() - 1;
    check(model.listsReferencingPath(groups) == QStringList{"Fallback"}
          && model.listsReferencingPath(aliases) == QStringList{"Fallback"});
    check(model.listsFallingBackOnPath(groups) == QStringList{"Fallback"}
          && model.listsTargetingPath(groups).isEmpty());
    check(model.csvPaths().contains(groups) && model.csvPaths().contains(aliases));
    check(model.clearCsvPath(groups));
    check(model.get(row).value("groupCsvPath").toString().isEmpty() && model.get(row).value("srcCsvPath") == aliases
          && !model.get(row).value("isDraft").toBool());
    check(model.listsReferencingPath(groups).isEmpty());
    check(model.clearCsvPath(aliases));
    const ScanListsModel reloaded;
    check(reloaded.get(row).value("groupCsvPath").toString().isEmpty()
          && reloaded.get(row).value("srcCsvPath").toString().isEmpty() && !reloaded.get(row).value("isDraft").toBool()
          && reloaded.get(row).value("entries").toList().size() == 1);
    check(model.remove(row));
}

/* The list's session switches, Voice only and Skip silent channels (issue #834), are saved with it and read back; a
 * list saved before a switch existed reads it as off, and its next save writes it out. */
static void
checkSessionSwitchesRoundTrip() {
    const QVariantList entries{QVariantMap{{"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "462.5625"}}};
    ScanListsModel model;
    check(model.add({{"name", "Switches"}, {"voiceOnly", true}, {"skipSilent", true}, {"entries", entries}}));
    const int row = model.count() - 1;
    {
        const ScanListsModel reloaded;
        check(reloaded.get(row).value("voiceOnly").toBool() && reloaded.get(row).value("skipSilent").toBool());
    }
    check(model.update(row, {{"voiceOnly", false}, {"skipSilent", false}}));
    {
        const ScanListsModel reloaded;
        check(reloaded.get(row).contains("voiceOnly") && !reloaded.get(row).value("voiceOnly").toBool()
              && reloaded.get(row).contains("skipSilent") && !reloaded.get(row).value("skipSilent").toBool());
    }
    QJsonArray stored = json_store_load_array("scan_lists.json");
    QJsonObject older = stored.at(row).toObject();
    older.remove("voiceOnly");
    older.remove("skipSilent");
    stored.replace(row, older);
    check(json_store_save_array("scan_lists.json", stored));
    ScanListsModel loaded;
    check(loaded.get(row).value("skipSilent") == QVariant(false)
          && loaded.get(row).value("voiceOnly") == QVariant(false));
    check(loaded.update(row, {{"name", "Switches saved"}}));
    const QJsonObject saved = json_store_load_array("scan_lists.json").at(row).toObject();
    check(saved.value("skipSilent") == QJsonValue(false) && saved.value("voiceOnly") == QJsonValue(false));
    check(loaded.remove(row));
}

/* A target-CSV list with no file says to choose one: never picked, or an import that was refused. It is not told a file
 * went missing, which hid the import's own reason. A named file that is not a known imported target CSV (gone, never
 * imported, another type, or no library to ask) is unavailable, without a cause the check cannot know. */
static void
checkCsvListWithoutUsableTargets(const QTemporaryDir& dir) {
    const QString known = dir.filePath("known-targets.csv");
    QFile file(known);
    const QByteArray body = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                            "one,p25-conventional,851500000,,,,\n";
    check(file.open(QIODevice::WriteOnly) && file.write(body) == body.size());
    file.close();
    const QVariantMap base{{"uid", "csv-list"}, {"name", "CSV list"}, {"sourceType", "usb"}, {"targetSource", "csv"}};
    const auto error = [&base](const ScanListStarter& starter, const QString& path) {
        QVariantMap list = base;
        list.insert("targetsCsvPath", path);
        const auto result = starter.validate(list);
        check(!result.value("ok").toBool());
        return result.value("error").toString();
    };
    const QString choose = "Choose a target CSV for this list: import one, or select one you imported before.";
    const QString unavailable =
        "The selected target CSV is unavailable. Import it again or select another imported target CSV.";
    ScanListStarter library(nullptr, nullptr);
    library.setTargetFileLookup([&known](const QString& candidate) { return candidate == known; });
    check(error(library, QString()) == choose);
    check(error(library, dir.filePath("gone-targets.csv")) == unavailable);
    const QString unknown = dir.filePath("unknown-targets.csv");
    check(QFile::copy(known, unknown));
    check(error(library, unknown) == unavailable);
    ScanListStarter noLibrary(nullptr, nullptr);
    check(error(noLibrary, QString()) == choose);
    check(error(noLibrary, known) == unavailable);
    QVariantMap list = base;
    list.insert("targetsCsvPath", known);
    check(library.validate(list).value("ok").toBool());
}

/* Whether the app's target CSV check (the engine's own parser) takes the five issue #890 conventional types. */
static bool
engineTakesSimplexTypes(const QTemporaryDir& dir) {
    const QString probe = dir.filePath("simplex-probe.csv");
    QFile file(probe);
    check(file.open(QIODevice::WriteOnly));
    // The target loader's seven required columns (DSD_TRUNK_SCAN_REQUIRED_CSV_FIELDS), each row filling them.
    file.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
               "y,ysf-conventional,430000000,,,,\nd,dstar-conventional,431000000,,,,\n"
               "p,dpmr-conventional,432000000,,,,\nm,m17-conventional,433000000,,,,\n"
               "t,tetra-dmo-conventional,434000000,,,,\n");
    file.close();
    int count = 0;
    char error[512] = {};
    const bool taken =
        dsd_app_trunk_scan_validate_targets_csv(probe.toUtf8().constData(), &count, error, sizeof error) == 0
        && count == 5;
    if (!taken) {
        std::fprintf(stderr, "simplex type probe refused: %s\n", error);
    }
    return taken;
}

/* The DSP rate an argv's radio spec carries: its field after gain and PPM (":<f>M:<gain>:<ppm>:<bw>:"). */
static QString
specBandwidth(const QStringList& argv) {
    const QString spec = argv.value(argv.indexOf("-i") + 1);
    const QStringList fields = spec.split(QLatin1Char(':'));
    const qsizetype freq = fields.indexOf(QRegularExpression(QStringLiteral("^[0-9.]+M$")));
    return freq >= 0 ? fields.value(freq + 3) : QString();
}

/* Issue #890 (D3): a scan session with a TETRA DMO target runs at one rate, resolved from every target the engine can
   visit during the start: enabled manual entries (a switched-off entry is left out of the CSV and does not count),
   saved TETRA systems, an imported list's rows and every companion list. App default is 72 kHz there; an explicit rate
   TETRA cannot run at is refused before launch, naming the fix. */
static void
checkTetraListRate(const QTemporaryDir& dir) {
    SavedSystemsModel systems;
    check(systems.add({{"name", "DMO site"}, {"decodeFlag", "-fT"}, {"freqMhz", "430.0"}, {"trunking", false}}));
    const QString dmoUid = systems.get(systems.count() - 1).value("uid").toString();
    const QVariantMap p25{
        {"uid", "site"}, {"kind", "freq"}, {"protocol", "p25"}, {"freqMhz", "851.5"}, {"enabled", true}};
    QVariantMap dmo{
        {"uid", "dmo"}, {"kind", "freq"}, {"protocol", "tetra_dmo"}, {"freqMhz", "430.5"}, {"enabled", true}};
    QVariantMap dmoSystem{{"uid", "dmo-sys"}, {"kind", "system"}, {"systemUid", dmoUid}, {"enabled", true}};
    const QVariantMap base{{"name", "Rate"}, {"sourceType", "usb"}, {"bandwidthKhz", -1}};
    const auto listOf = [&base](const QString& uid, const QVariantList& entries, int khz) {
        QVariantMap list = base;
        list.insert("uid", uid);
        list.insert("name", uid);
        list.insert("entries", entries);
        list.insert("bandwidthKhz", khz);
        return list;
    };
    ScanListStarter starter(nullptr, &systems);
    const QString refusal =
        QStringLiteral("This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. "
                       "Set this list's bandwidth to 72 kHz or App default, or remove the TETRA "
                       "DMO targets.");
    // Which targets count: enabled ones only, a frequency entry's and a saved TETRA system's alike.
    check(!starter.hasTetraTargets(listOf("p25-only", {p25}, -1)));
    check(starter.hasTetraTargets(listOf("freq-dmo", {p25, dmo}, -1)));
    check(starter.hasTetraTargets(listOf("sys-dmo", {p25, dmoSystem}, -1)));
    dmo["enabled"] = false;
    dmoSystem["enabled"] = false;
    check(!starter.hasTetraTargets(listOf("off-dmo", {p25, dmo, dmoSystem}, -1)));
    // Explicit 48 with the TETRA entries switched off: they are not in the CSV, so 48 kHz builds.
    const auto omitted = starter.build(listOf("omitted", {p25, dmo, dmoSystem}, 48));
    check(omitted.value("ok").toBool() && omitted.value("targetCount").toInt() == 1
          && specBandwidth(omitted.value("args").toStringList()) == "48");
    if (!omitted.value("ok").toBool()) {
        std::fprintf(stderr, "omitted TETRA entry: %s\n", qPrintable(omitted.value("error").toString()));
    }
    dmo["enabled"] = true;
    dmoSystem["enabled"] = true;
    // Explicit 48 with one on: refused before the engine is asked anything.
    for (const QVariantMap& tetra : {dmo, dmoSystem}) {
        const auto refused = starter.validate(listOf("explicit-48", {p25, tetra}, 48));
        check(!refused.value("ok").toBool() && refused.value("error").toString() == refusal);
    }
    // The editor's App default note reads the same rate.
    check(starter.bandwidthKhz(listOf("note", {p25, dmo}, -1)) == 72);
    check(starter.bandwidthKhz(listOf("note", {p25}, -1)) == 48);
    check(starter.bandwidthKhz(listOf("note", {p25, dmo}, 48)) == 48);
    // Joining: two lists are one session, so App default is 72 kHz for both when either has TETRA.
    check(starter.joinConflict(listOf("a", {p25}, -1), listOf("b", {dmo}, -1)).isEmpty());
    check(starter.joinConflict(listOf("a", {p25}, 72), listOf("b", {dmo}, -1)).isEmpty());
    check(starter.joinConflict(listOf("a", {p25}, 48), listOf("b", {dmo}, -1)) == "Different bandwidth");
    // ...and with the lists already switched on: Default P25 joins an explicit-48 P25 list and a Default TETRA list
    // each alone, but not both, whichever was switched on first, as the start would refuse them together.
    const QVariantMap primaryDefault = listOf("primary", {p25}, -1);
    const QVariantMap narrowP25 = listOf("narrow", {p25}, 48);
    const QVariantMap defaultDmo = listOf("direct", {dmo}, -1);
    check(starter.joinConflict(primaryDefault, narrowP25, {}).isEmpty());
    check(starter.joinConflict(primaryDefault, defaultDmo, {}).isEmpty());
    check(starter.joinConflict(primaryDefault, defaultDmo, {narrowP25}) == "Different bandwidth");
    check(starter.joinConflict(primaryDefault, narrowP25, {defaultDmo}) == "Different bandwidth");
    // A chosen list that no longer exists (an empty map) is in no session.
    check(starter.joinConflict(primaryDefault, narrowP25, {QVariantMap()}).isEmpty());
    // A list counts once: one already on is judged as itself, not twice.
    check(starter.joinConflict(primaryDefault, defaultDmo, {defaultDmo, primaryDefault}).isEmpty());
    // Switching the TETRA DMO list off: a list fixed at 72 kHz no longer joins and leaves the choice, but it names no
    // reason for a Default list beside it, which still joins the Default primary at the app's 48 kHz.
    const QVariantMap wideP25 = listOf("wide", {p25}, 72);
    const QVariantMap defaultP25 = listOf("default-p25", {p25}, -1);
    check(starter.joinConflict(primaryDefault, wideP25, {defaultDmo, wideP25, defaultP25}).isEmpty());
    check(starter.joinConflict(primaryDefault, defaultP25, {defaultDmo, wideP25, defaultP25}).isEmpty());
    check(starter.joinConflict(primaryDefault, wideP25, {wideP25, defaultP25}) == "Different bandwidth");
    check(starter.joinConflict(primaryDefault, defaultP25, {wideP25, defaultP25}).isEmpty());
    // The TETRA DMO list switched on again joins both: the session runs at 72 kHz.
    check(starter.joinConflict(primaryDefault, defaultDmo, {defaultP25}).isEmpty());
    // Two lists at the same explicit 48 kHz agree on the bandwidth, but TETRA cannot decode at it.
    check(starter.joinConflict(listOf("p48", {p25}, 48), listOf("d48", {dmo}, 48), {}) == "TETRA DMO needs 72 kHz");
    check(starter.joinConflict(listOf("p48", {p25}, 48), narrowP25, {}).isEmpty());
    check(starter.rateError(listOf("d48", {dmo}, 48)) == refusal
          && starter.rateError(listOf("d", {dmo}, -1)).isEmpty());
    // The start refuses that set too: each list's own check comes first, so it names the list whose bandwidth TETRA
    // cannot run, with the fix.
    ArgvHost setHost;
    check(starter.startLists({primaryDefault, narrowP25, defaultDmo}, &setHost).value("error").toString()
              == QString::fromUtf8("\u201cnarrow\u201d: ") + refusal
          && setHost.received.isEmpty());
    // A session-wide refusal: an explicit-48 P25 list started with a TETRA companion names the fix, before any file
    // is written.
    ArgvHost host;
    const auto mixedRate = starter.startLists({listOf("p25-48", {p25}, 48), listOf("dmo-default", {dmo}, -1)}, &host);
    check(!mixedRate.value("ok").toBool()
          && mixedRate.value("error").toString() == QString::fromUtf8("“p25-48”: ") + refusal
          && host.received.isEmpty());

    check(engineTakesSimplexTypes(dir));
    // Default P25 started with a Default TETRA companion: the session runs at 72 kHz; so does explicit 72 with a
    // Default one.
    for (int primaryKhz : {-1, 72}) {
        ArgvHost started;
        const auto result = starter.startLists(
            {listOf("p25-default", {p25}, primaryKhz), listOf("dmo-companion", {dmo}, -1)}, &started);
        check(result.value("started").toBool() && specBandwidth(started.received) == "72");
        if (!result.value("started").toBool()) {
            std::fprintf(stderr, "TETRA companion start: %s\n", qPrintable(result.value("error").toString()));
        }
    }
    // An analog target is held at the rate the session runs: 72 kHz, not the app's 6.
    AppPrefs prefs;
    prefs.setBandwidthKhz(6);
    ScanListStarter narrow(&prefs, &systems);
    const QVariantMap guard{{"uid", "guard"},   {"kind", "freq"},     {"name", "Guard"},
                            {"protocol", "am"}, {"freqMhz", "121.5"}, {"enabled", true}};
    check(
        narrow.validate(listOf("am-only", {guard}, -1)).value("warnings").toStringList().join("\n").contains("Guard"));
    const auto heldAt72 = narrow.validate(listOf("am-dmo", {guard, dmo}, -1));
    check(heldAt72.value("ok").toBool() && heldAt72.value("warnings").toStringList().isEmpty());
    // Each family's frequency entry round-trips through the engine's parser with the catalog's type, no modulation.
    const QStringList protocols{"ysf", "dstar", "dpmr", "m17", "tetra_dmo"};
    QVariantList entries;
    for (int i = 0; i < protocols.size(); ++i) {
        entries << QVariantMap{{"uid", protocols[i]},      {"kind", "freq"},
                               {"protocol", protocols[i]}, {"freqMhz", QString::number(440 + i)},
                               {"modulation", "gfsk"},     {"enabled", true}};
    }
    const QVariantMap families = listOf("families", entries, -1);
    const auto built = starter.build(families);
    check(built.value("ok").toBool() && built.value("targetCount").toInt() == 5
          && specBandwidth(built.value("args").toStringList()) == "72");
    const auto generated = inspectTargets(built.value("csvPath").toString());
    check(generated.types
          == QStringList({"ysf-conventional", "dstar-conventional", "dpmr-conventional", "m17-conventional",
                          "tetra-dmo-conventional"}));
    // An imported list's TETRA DMO row counts as a manual entry does.
    const QString targetPath = dir.filePath("dmo-targets.csv");
    QFile targets(targetPath);
    check(targets.open(QIODevice::WriteOnly));
    targets.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "dmo,tetra-dmo-conventional,430500000,,,,,\nsite,p25-conventional,851500000,,,,,\n");
    targets.close();
    ScanListStarter csvStarter(nullptr, nullptr);
    csvStarter.setTargetFileLookup([&targetPath](const QString& candidate) { return candidate == targetPath; });
    QVariantMap csvList{{"uid", "dmo-csv"},   {"name", "DMO CSV"},     {"sourceType", "usb"},
                        {"bandwidthKhz", 48}, {"targetSource", "csv"}, {"targetsCsvPath", targetPath}};
    check(csvStarter.hasTetraTargets(csvList));
    check(csvStarter.validate(csvList).value("error").toString() == refusal);
    csvList["bandwidthKhz"] = -1;
    const auto csvBuilt = csvStarter.build(csvList);
    check(csvBuilt.value("ok").toBool() && specBandwidth(csvBuilt.value("args").toStringList()) == "72");

    // The Scan with other lists sheet asks at each change: the file is read once, not at every ask, while it stays the
    // same file; a rewrite and forgetTargetFiles() each read it again.
    csvList["bandwidthKhz"] = -1;
    const QVariantMap p25List = listOf("p25-default", {p25}, -1);
    const int readsBefore = scan_list_tetra_csv_reads_for_test();
    for (int i = 0; i < 8; ++i) {
        check(csvStarter.hasTetraTargets(csvList));
        check(csvStarter.joinConflict(p25List, csvList, {csvList}).isEmpty());
    }
    check(scan_list_tetra_csv_reads_for_test() - readsBefore <= 1);
    check(targets.open(QIODevice::WriteOnly | QIODevice::Truncate));
    targets.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "site,p25-conventional,851500000,,,,,\n");
    targets.close();
    check(!csvStarter.hasTetraTargets(csvList));
    const int readsAfterRewrite = scan_list_tetra_csv_reads_for_test();
    check(!csvStarter.hasTetraTargets(csvList) && scan_list_tetra_csv_reads_for_test() == readsAfterRewrite);
    csvStarter.forgetTargetFiles();
    check(!csvStarter.hasTetraTargets(csvList) && scan_list_tetra_csv_reads_for_test() == readsAfterRewrite + 1);
    check(QFile::remove(targetPath));
    check(!csvStarter.hasTetraTargets(csvList));
}

int
main(int argc, char** argv) {
    QTemporaryDir dir;
    QCoreApplication app(argc, argv);
    app.setOrganizationName(QStringLiteral("dsd-neo-test"));
    app.setApplicationName(QStringLiteral("scan-list-roundtrip-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dataDir).removeRecursively();
    QVariantMap entry{
        {"kind", "freq"}, {"name", "Simplex"}, {"protocol", "p25"}, {"freqMhz", "851.5"}, {"enabled", true}};
    QVariantMap list{{"name", "Local"}, {"sourceType", "usb"}, {"entries", QVariantList{entry}}};
    ScanListsModel model;
    model.add(list);
    list = model.get(0);
    const QString uid = list.value("uid").toString();
    check(!uid.isEmpty() && !list.value("entries").toList().first().toMap().value("uid").toString().isEmpty());
    checkCsvStem();
    checkCsvPathReadsAsSaved();
    checkCsvFolder();
    checkRemoveThroughALinkedFolder();
    checkImportedListsNamedApart();
    checkCsvListWithoutUsableTargets(dir);
    model.update(0, {{"name", "Updated"}, {"uid", "replacement"}});
    model.touch(0);
    ScanListsModel loaded;
    check(loaded.count() == 1 && loaded.get(0).value("uid") == uid
          && loaded.get(0).value("lastHeard").toLongLong() > 0);
    ScanListStarter starter(nullptr, nullptr);
#if defined(Q_OS_UNIX)
    // Android has no usable global /tmp. Validation and build must still work
    // with only the app's cache writable, including before that cache exists.
    const bool hadTmpDir = qEnvironmentVariableIsSet("TMPDIR");
    const QByteArray previousTmpDir = qgetenv("TMPDIR");
    qputenv("TMPDIR", (dir.path() + "/missing-temp").toUtf8());
    const auto validation = starter.validate(list);
    check(validation.value("ok").toBool() && validation.value("targetCount").toInt() == 1);
    const auto withoutTemp = starter.build(list);
    check(withoutTemp.value("ok").toBool() && withoutTemp.value("targetCount").toInt() == 1);
    if (hadTmpDir) {
        qputenv("TMPDIR", previousTmpDir);
    } else {
        qunsetenv("TMPDIR");
    }
#endif
    auto result = starter.build(list);
    check(result.value("ok").toBool() && result.value("targetCount").toInt() == 1);
    checkRecordingSessions(starter, list);
    const QString path = dsd_qt::scan_list_csv_path(uid, list.value("name").toString(), 1);
    int count = 0;
    char error[256] = {};
    check(dsd_app_trunk_scan_validate_targets_csv(path.toUtf8().constData(), &count, error, sizeof error) == 0
          && count == 1);
    QFile file(path);
    check(file.open(QIODevice::ReadOnly));
    auto csv = file.readAll();
    file.close();
    auto duplicate = csv.mid(csv.indexOf('\n') + 1);
    duplicate.replace(list.value("entries").toList().first().toMap().value("uid").toString().toUtf8(), "duplicate");
    check(file.open(QIODevice::Append));
    file.write(duplicate);
    file.close();
    check(dsd_app_trunk_scan_validate_targets_csv(path.toUtf8().constData(), &count, error, sizeof error) != 0
          && error[0] && count == 0);
    list["groupCsvPath"] = dir.path() + "/absent.csv";
    check(!starter.build(list).value("ok").toBool());
    // Relative saved paths keep their standalone working-directory meaning.
    const QString previousDirectory = QDir::currentPath();
    check(QDir::setCurrent(dir.path()));
    QFile groups("groups.csv");
    check(groups.open(QIODevice::WriteOnly));
    groups.write("id,mode,name\n123,A,Global\n");
    groups.close();
    list["groupCsvPath"] = "groups.csv";
    const auto relative = starter.build(list);
    check(relative.value("ok").toBool() && relative.value("args").toStringList().contains(dir.path() + "/groups.csv"));
    check(QDir::setCurrent(previousDirectory));
    check(file.open(QIODevice::ReadOnly));
    const auto lastValidCsv = file.readAll();
    file.close();
    // The facade's protocol-specific rejection reaches the caller safely.
    SavedSystemsModel systems;
    systems.add(
        {{"name", "P25"}, {"decodeFlag", "-ft"}, {"freqMhz", "851.5"}, {"encKeyType", "basic"}, {"encKeyValue", "7"}});
    list.remove("groupCsvPath");
    list["entries"] = QVariantList{QVariantMap{
        {"uid", "keyed"}, {"kind", "system"}, {"systemUid", systems.get(0).value("uid")}, {"enabled", true}}};
    ScanListStarter keyedStarter(nullptr, &systems);
    // A key setting a P25 row cannot take (Basic Privacy is DMR's) is refused by name before anything is written,
    // as the engine would refuse the row, and the last valid CSV stays.
    const auto rejected = keyedStarter.build(list);
    check(!rejected.value("ok").toBool()
          && rejected.value("error").toString().contains("P25 entries take no Motorola Basic Privacy key"));
    check(file.open(QIODevice::ReadOnly));
    check(file.readAll() == lastValidCsv);
    file.close();
    // INT-3 redacts QML maps; a supported saved key must still reach the private CSV.
    const QString directKey = QStringLiteral("123456789A");
    systems.update(0, {{"encKeyType", "rc4"}, {"encKeyValue", directKey}});
    check(!systems.get(0).contains("encKeyValue"));
    check(keyedStarter.build(list).value("ok").toBool());
    check(file.open(QIODevice::ReadOnly));
    check(file.readAll().contains(QByteArray("-1 ") + directKey.toUtf8()));
    file.close();
    // An NXDN system's keys reach the real target parser only as its class takes them: a scrambler key with privacy
    // forcing loads; Basic Privacy and an algorithm fallback, DMR's only, are refused by name before the engine is
    // asked, where they used to fail the whole list with the parser's message.
    systems.update(0, {{"decodeFlag", "-fi"}, {"encKeyType", "scrambler"}, {"encKeyValue", "17"}, {"encForceKey", 1}});
    const auto nxdnKeyed = keyedStarter.build(list);
    check(nxdnKeyed.value("ok").toBool());
    if (!nxdnKeyed.value("ok").toBool()) {
        std::fprintf(stderr, "NXDN keyed row: %s\n", qPrintable(nxdnKeyed.value("error").toString()));
    }
    systems.update(0, {{"encForceKey", 2}});
    const QString nxdnForce = keyedStarter.build(list).value("error").toString();
    check(nxdnForce.contains("NXDN48 entries take privacy forcing only") && !nxdnForce.contains("Scan list rejected"));
    systems.update(0, {{"encForceKey", 0}, {"encKeyType", "basic"}, {"encKeyValue", "7"}});
    const QString nxdnBasic = keyedStarter.build(list).value("error").toString();
    check(nxdnBasic.contains("NXDN48 entries take no Motorola Basic Privacy key")
          && !nxdnBasic.contains("Scan list rejected"));
    systems.update(0, {{"decodeFlag", "-ft"}, {"encKeyType", "rc4"}, {"encKeyValue", directKey}});
    // RadioReference's combined P25 flags pass the real target parser with their scoped preference.
    systems.update(0, {{"decodeFlag", "-mq -^"}, {"trunking", true}});
    check(keyedStarter.build(list).value("ok").toBool());
    check(file.open(QIODevice::ReadOnly));
    const auto importedCsv = file.readAll();
    check(importedCsv.contains("p25-trunk") && importedCsv.contains("cqpsk") && importedCsv.contains("-^"));
    file.close();
    // A list replaces each system's source aliases; unused paths cannot block it.
    QFile aliases(dir.filePath("sources.csv"));
    check(aliases.open(QIODevice::WriteOnly));
    aliases.write("id,name\n123,Dispatch\n");
    aliases.close();
    list["srcCsvPath"] = aliases.fileName();
    for (const auto& unused : {dir.filePath("missing.csv"), QStringLiteral("invalid,\"\npath.csv")}) {
        systems.update(0, {{"srcCsvPath", unused}});
        const auto built = keyedStarter.build(list);
        check(built.value("ok").toBool() && !built.value("warnings").toStringList().isEmpty());
        check(built.value("args").toStringList().contains(aliases.fileName()));
    }
    list["srcCsvPath"] = dir.filePath("missing-effective.csv");
    check(!keyedStarter.build(list).value("ok").toBool());
    list["srcCsvPath"] = "invalid,effective.csv";
    check(!keyedStarter.build(list).value("ok").toBool());
    list.remove("srcCsvPath");
    check(systems.remove(0));
    // Removing a list also removes its private generated session input.
    check(starter.build(model.get(0)).value("ok").toBool());
    model.remove(0);
    check(!QFile::exists(path));
    check(model.count() == 0);
    // CSV-backed lists preserve their durable input and bypass manual systems.
    const QString targetPath = dir.filePath("targets.csv");
    QFile targets(targetPath);
    check(targets.open(QIODevice::WriteOnly));
    targets.write("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                  "CSV ID,p25-conventional,851500000,,,,,--scan-max-visit-ms 20000\n");
    targets.close();
    check(model.add({{"name", "Imported"},
                     {"sourceType", "rtltcp"},
                     {"host", "localhost"},
                     {"port", 1234},
                     {"targetSource", "csv"},
                     {"targetsCsvPath", targetPath},
                     {"entries", QVariantList{entry}}}));
    auto imported = model.get(0);
    check(imported.value("entries").toList().isEmpty());
    check(!starter.build(imported).value("ok").toBool());
    starter.setTargetFileLookup([&targetPath](const QString& candidate) { return candidate == targetPath; });
    const auto builtCsv = starter.build(imported);
    check(builtCsv.value("ok").toBool() && builtCsv.value("targetCount").toInt() == 1);
    const auto importedArgs = builtCsv.value("args").toStringList();
    // Issue #697: an imported list runs from its own copy, named after the list, in its folder; nothing at the old
    // per-uid path.
    const QString importedCopy =
        scan_list_csv_path(imported.value("uid").toString(), imported.value("name").toString(), 1);
    check(importedArgs.value(importedArgs.indexOf("--trunk-scan") + 1) == importedCopy && QFile::exists(importedCopy)
          && importedCopy != targetPath);
    check(!QFile::exists(json_store_path("scan_lists/" + imported.value("uid").toString() + ".csv")));
    imported["entries"] = QVariantList{entry};
    check(!starter.build(imported).value("ok").toBool());
    imported["entries"] = QVariantList();
    imported["sourceType"] = "udp";
    check(!starter.build(imported).value("ok").toBool());
    imported["sourceType"] = "rtltcp";
    imported["defaultDwellMs"] = 1;
    check(!starter.build(imported).value("ok").toBool());
    ScanListsModel csvReloaded;
    check(csvReloaded.get(0).value("targetSource") == "csv"
          && csvReloaded.get(0).value("targetsCsvPath") == targetPath);
    check(model.listsReferencingPath(targetPath) == QStringList{"Imported"});
    check(model.clearCsvPath(targetPath));
    check(model.get(0).value("isDraft").toBool() && model.get(0).value("targetsCsvPath").toString().isEmpty());
    check(!starter.build(model.get(0)).value("ok").toBool());
    check(model.remove(0) && QFile::exists(targetPath));
    checkMixedAnalogRoundTrip(dir);
    checkAnalogEntriesIgnoreHiddenDecryption();
    checkAnalogRateDiagnostic(dir);
    checkAppReceiver();
    checkReceiverSaveBundleAndExtras(dir);
    checkFallbackPathsClear();
    checkSessionSwitchesRoundTrip();
    checkTetraListRate(dir);
    QDir(dataDir).removeRecursively();
    return failures ? 1 : 0;
}
