// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QChar>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryFile>
#include <QVariant>
#include <QVariantList>
#include <QtGlobal>
#include <algorithm>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "app_receiver.h"
#include "decoder_host.h"
#include "decryption_profile_provider.h"
#include "json_store.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "scan_list_starter.h"
#include "scan_list_targets.h"
#include "scan_protocol_catalog.h"
#include "session_args.h"
#include "session_input_qt.h"

#ifdef DSD_NEO_TEST_HOOKS
#include <QHash>

namespace dsd_qt {
namespace {
/* Gate r5m: every target CSV inspection this file makes, by path, counted at the library boundary: the define below
   routes each call here, a direct one included. */
QHash<QString, int> g_csv_inspections;

int
counted_scan_csv_inspect(const char* path, const char* base_path, int channel_map,
                         const dsd_app_scan_csv_callbacks* callbacks, char* err, size_t err_sz) {
    ++g_csv_inspections[QString::fromUtf8(path)];
    return ::dsd_app_scan_csv_inspect(path, base_path, channel_map, callbacks, err, err_sz);
}
} // namespace
} // namespace dsd_qt

#define dsd_app_scan_csv_inspect dsd_qt::counted_scan_csv_inspect
#endif

namespace dsd_qt {
namespace {
QString
generatedInputError(const QString& uid, const QStringList& paths) {
    if (!QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]{1,63}$")).match(uid).hasMatch()) {
        return QStringLiteral("Invalid scan-list ID.");
    }
    for (const auto& path : paths) {
        const QFileInfo info(path);
        if (!info.isFile() || !info.isReadable()) {
            return QStringLiteral("A CSV file is missing or unreadable. Select an existing imported CSV.");
        }
    }
    return {};
}

/* One analog target a list scans (issue #526): how the validation names it, its demodulator, and its own width in Hz
   (0 when it sets none). */
struct AnalogTarget {
    QString label;
    int kind = DSD_ANALOG_DEMOD_FM;
    int widthHz = 0;
};

void
collectCsvAnalogTarget(const dsd_app_scan_csv_target* target, void* context) {
    const QString type = QString::fromUtf8(target->type);
    const bool am = type == QStringLiteral("am-conventional");
    if (!am && type != QStringLiteral("nfm-conventional")) {
        return;
    }
    static_cast<QList<AnalogTarget>*>(context)->append({QStringLiteral("Target %1").arg(QString::fromUtf8(target->id)),
                                                        am ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM,
                                                        target->bandwidth_hz > 0 ? target->bandwidth_hz : 0});
}

/*
 * The width of analog demodulator @p kind the session is configured with (issue #526): the last --nfm-bandwidth-hz or
 * --am-bandwidth-hz among the app's Extra arguments, in the separate or the = form, as the engine reads them; 0 without
 * one (the kind's default). A value the engine would not parse is its to refuse, and counts as none here.
 */
int
configuredAnalogWidthHz(const QString& extraArgs, int kind) {
    // Issue #1044: read as the scan's argv carries them.
    const std::vector<dsd_session::AnalogWidthOption> found =
        dsd_session::analog_width_options(to_text(session_args_scan_extras(extraArgs)), kind, nullptr);
    return found.empty() ? 0 : found.back().hz;
}

/*
 * Issue #526: the editor's own DSP-rate row diagnostic. A radio list runs every target at the rate its DSP bandwidth
 * sets -- the list's own, else 72 kHz in a session with a TETRA DMO target (issue #890), else the app's, read as the
 * session's spec carries it (session_args_analog_width_fits(): an Airspy's snapped as the session snaps it, its capture
 * rate stepped to it, issue #806) -- so an analog target whose width that rate cannot filter is skipped at every visit:
 * its own width, else the configured width of its kind the session runs (configuredAnalogWidthHz()), else the AM
 * default an am target runs, which always runs its channel filter. The unset NFM default runs at any rate. Said beside
 * the targets ready, as the engine names such a row when a map loads, not as a refusal: the rest of the list still
 * scans.
 */
QString
analogRateWarning(const QVariantMap& list, const SessionArgPrefs& prefs, const QList<AnalogTarget>& targets,
                  bool tetraTargets) {
    if (targets.isEmpty()) {
        return {};
    }
    const QString source = list.value("sourceType").toString();
    /* The rate the session runs at (issue #890): App default is 72 kHz with a TETRA DMO target. */
    const int khz = session_args_scan_list_bandwidth_khz(list, tetraTargets, prefs.bandwidthKhz);
    const int nfmHz = configuredAnalogWidthHz(prefs.extraArgs, DSD_ANALOG_DEMOD_FM);
    const int amHz = configuredAnalogWidthHz(prefs.extraArgs, DSD_ANALOG_DEMOD_AM);
    int skipped = 0;
    QString first;
    for (const auto& target : targets) {
        const int inheritedHz = target.kind == DSD_ANALOG_DEMOD_AM
                                    ? (amHz > 0 ? amHz : dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM))
                                    : nfmHz;
        const int heldHz = target.widthHz > 0 ? target.widthHz : inheritedHz;
        QString why;
        if (heldHz <= 0 || session_args_analog_width_fits(source, khz, target.kind, heldHz, &why)) {
            continue;
        }
        if (skipped++ == 0) {
            first = target.label + QStringLiteral(": ") + why;
        }
    }
    if (skipped == 0) {
        return {};
    }
    return QStringLiteral("Skipped at every visit at this bandwidth: %1%2.")
        .arg(first, skipped > 1 ? QStringLiteral(" (and %1 more)").arg(skipped - 1) : QString());
}

/* The analog demodulator a list entry runs, or -1 (scan_list_entry_analog_kind()), a saved system's by its saved decode
   flags. An analog entry (issue #526) carries no decryption: the editor hides the choice, so whatever it holds is
   resolved, retained and checked for no analog entry. */
int
entryAnalogKind(const QVariantMap& entry, const SavedSystemsModel* systems) {
    const QString flag = entry.value("kind").toString() == QStringLiteral("system") && systems
                             ? systems->getByUid(entry.value("systemUid").toString()).value("decodeFlag").toString()
                             : QString();
    return scan_list_entry_analog_kind(entry, flag);
}

/* The decode flags of saved system entry @p entry's system, empty for a frequency entry. */
QString
entrySystemFlag(const QVariantMap& entry, const SavedSystemsModel* systems) {
    return entry.value("kind").toString() == QStringLiteral("system") && systems
               ? systems->getByUid(entry.value("systemUid").toString()).value("decodeFlag").toString()
               : QString();
}

/* Whether a list entry's own decryption choice applies (scan_list_entry_takes_keys(), issue #890): the editor hides it
   for a protocol with no keys of its own, so whatever it holds is resolved, retained and checked for none of those. */
bool
entryTakesKeys(const QVariantMap& entry, const SavedSystemsModel* systems) {
    return scan_list_entry_takes_keys(entry, entrySystemFlag(entry, systems));
}

/* Whether the decryption profile a saved system entry inherits is resolved: for every protocol with keys, and for M17,
   whose row refuses one with the reason (its session's keys apply); never for one that decrypts nothing. */
bool
entryResolvesSystemKeys(const QVariantMap& entry, const SavedSystemsModel* systems) {
    const ScanProtocol* protocol = scan_list_entry_protocol(entry, entrySystemFlag(entry, systems));
    return protocol == nullptr || protocol->keys != ScanProtocolKeys::None;
}

/* The enabled analog entries of a manual list, each named as the editor shows it: a saved system by its name, a
   frequency entry by its name, else its frequency. A saved system's own width is the one its Extra arguments carry
   into the list (dsd_session::saved_analog_width_hz(), issue #890); a frequency entry sets none. */
QList<AnalogTarget>
manualAnalogTargets(const QVariantMap& list, const SavedSystemsModel* systems) {
    QList<AnalogTarget> analog;
    for (const auto& value : list.value("entries").toList()) {
        const auto entry = value.toMap();
        const int kind = entry.value("enabled", true).toBool() ? entryAnalogKind(entry, systems) : -1;
        if (kind < 0) {
            continue;
        }
        const bool system = entry.value("kind").toString() == QStringLiteral("system") && systems;
        const QVariantMap saved = system ? systems->getByUid(entry.value("systemUid").toString()) : QVariantMap();
        const QString name = system ? saved.value("name").toString() : entry.value("name").toString();
        analog.append({name.isEmpty() ? entry.value("freqMhz").toString() + QStringLiteral(" MHz") : name, kind,
                       dsd_session::saved_analog_width_hz(to_text(saved.value("extraArgs").toString()), kind)});
    }
    return analog;
}

/* Why the Airspy @p list runs on cannot tune one of its targets (@p targetHz), or empty: an Airspy tunes 24 to 1700
   MHz (issue #924, R4#5). Any other tuner: empty. */
QString
airspyTargetError(const QVariantMap& list, const QList<quint32>& targetHz) {
    if (list.value("sourceType").toString() != QStringLiteral("airspy")) {
        return {};
    }
    const auto outside =
        std::find_if(targetHz.cbegin(), targetHz.cend(), [](quint32 hz) { return !app_receiver_airspy_tunes(hz); });
    return outside == targetHz.cend()
               ? QString()
               : app_receiver_airspy_range_text(
                     QStringLiteral("A target at %1 MHz").arg(QString::number(*outside / 1e6, 'f', 6)));
}

#ifdef DSD_NEO_TEST_HOOKS
int g_airspy_csv_reads = 0;
#endif

/* What the start reads of an imported target CSV's targets, in one pass (gate r5f): each one's frequency, which an
   Airspy's range is judged on, and the analog ones, which the DSP-rate warning is (analogRateWarning()). */
struct CsvTargets {
    QList<quint32> hz;
    QList<AnalogTarget> analog;
};

void
collectCsvTargets(const dsd_app_scan_csv_target* target, void* context) {
    auto* targets = static_cast<CsvTargets*>(context);
    targets->hz.append(target->frequency_hz);
    collectCsvAnalogTarget(target, &targets->analog);
}

/* One read-only pass over the imported target CSV at @p path, into @p targets: empty, or why the inspection cannot
   read the file (gate r5 L7: a missing or unreadable file is no list with nothing to tune). */
QString
inspectCsvTargets(const QString& path, CsvTargets* targets) {
    const dsd_app_scan_csv_callbacks callbacks{collectCsvTargets, nullptr, targets, nullptr};
    char detail[512] = {};
    if (dsd_app_scan_csv_inspect(path.toUtf8().constData(), nullptr, 0, &callbacks, detail, sizeof detail) != 0) {
        return detail[0] != '\0' ? QString::fromUtf8(detail)
                                 : QStringLiteral("The selected target CSV is unavailable. Import it again or select "
                                                  "another imported target CSV.");
    }
    return {};
}

/* An imported target CSV's targets (inspectCsvTargets()), read when first asked for and only once: an Airspy list's
   for its range before its arguments build, any other's for the DSP-rate warning once they have (gate r5m). */
class CsvTargetsOnce {
  public:
    explicit CsvTargetsOnce(QString path) : m_path(std::move(path)) {}

    const CsvTargets&
    targets() {
        read();
        return m_targets;
    }

    /* Why the pass could not read the file, or empty. */
    const QString&
    unread() {
        read();
        return m_unread;
    }

  private:
    void
    read() {
        if (!m_read) {
            m_unread = inspectCsvTargets(m_path, &m_targets);
            m_read = true;
        }
    }

    QString m_path;
    CsvTargets m_targets;
    QString m_unread;
    bool m_read = false;
};

/* Why the Airspy @p list runs on cannot run the CSV's targets: the reason the pass could not read the file, else one
   out of its range (airspyTargetError()). Any other tuner: empty, and nothing read. */
QString
csvAirspyError(const QVariantMap& list, CsvTargetsOnce& csv) {
    if (list.value("sourceType").toString() != QStringLiteral("airspy")) {
        return {};
    }
#ifdef DSD_NEO_TEST_HOOKS
    ++g_airspy_csv_reads;
#endif
    return csv.unread().isEmpty() ? airspyTargetError(list, csv.targets().hz) : csv.unread();
}

/* csvAirspyError() over the imported target CSV at @p path, read for it alone (a preflight, which builds nothing). */
QString
csvFileAirspyError(const QVariantMap& list, const QString& path) {
    CsvTargetsOnce csv(path);
    return csvAirspyError(list, csv);
}

/* The DSP-rate warning for a CSV-backed list (analogRateWarning()), each analog target held at its own width; none
   when the pass could not read the file. */
QStringList
csvAnalogRateWarnings(const QVariantMap& list, CsvTargetsOnce& csv, const SessionArgPrefs& prefs, bool tetraTargets) {
    const QString warning =
        csv.unread().isEmpty() ? analogRateWarning(list, prefs, csv.targets().analog, tetraTargets) : QString();
    return warning.isEmpty() ? QStringList() : QStringList{warning};
}

/* Why the manual list @p prepared cannot run its @p generated targets, or empty: an Airspy target out of its range
   (airspyTargetError()), then the list's id and the side files they name (generatedInputError()). */
QString
generatedTargetsError(const QVariantMap& prepared, const ScanListTargets& generated, const QString& uid) {
    const QString airspyError = airspyTargetError(prepared, generated.targetHz);
    return airspyError.isEmpty() ? generatedInputError(uid, generated.paths) : airspyError;
}

/* Who fixes a scan build's refusal @p error (gate r1 F9): Settings' Extra decoder arguments for the app's own
   (session_args_scan_extras_error(), or a structural refusal @p fault puts in them, issue #1044), the list otherwise. */
QString
buildFailureCategory(const QString& error, const SessionArgsFault& fault, const SessionArgPrefs& prefs) {
    if (fault.field != SessionArgsField::None) {
        return fault.field == SessionArgsField::AppExtras ? QStringLiteral("appExtras") : QStringLiteral("item");
    }
    const QString extras = session_args_scan_extras_error(prefs);
    return !extras.isEmpty() && error == extras ? QStringLiteral("appExtras") : QStringLiteral("item");
}

/* A scan build's refusal @p refused with who fixes it and, for a structural one, the field it lies in (issue #1044). */
QVariantMap
withBuildFailure(QVariantMap refused, const QString& error, const SessionArgsFault& fault,
                 const SessionArgPrefs& prefs) {
    refused.insert("category", buildFailureCategory(error, fault, prefs));
    if (fault.field != SessionArgsField::None) {
        refused.insert("field", session_args_field_name(fault.field));
        // Issue #1044: the sentence without the card's instruction, for a screen with no Retry; the code and the
        // decoder's value-free reason, for a caller that tells refusals apart without reading the sentence.
        refused.insert("shortText", session_args_structure_text(fault, QString(), false));
        refused.insert("code", session_args_error_code(SessionArgsError::ExtraStructure));
        refused.insert("detail", fault.detail);
    }
    return refused;
}

/* Why a scan list cannot start held on a channel (issue #644): an id the hold cannot carry, or an argv the hold would
   leave unsound (issue #1044). */
QString
heldStartRefusal() {
    return QStringLiteral("This scan list cannot start held on that channel.");
}

/* A failed preparation: @p error, and who fixes it, @p category (session_args_error_owner()). */
QVariantMap
preparationFailure(const QString& error, const QString& category) {
    return {{"ok", false},      {"args", QStringList()}, {"error", error}, {"warnings", QStringList()},
            {"targetCount", 0}, {"category", category}};
}

/* Why @p list is refused before its targets are looked at, or {}: a draft, for a build that writes its CSV
   (@p materialize), then the app receiver's own refusal (issue #924, session_args_scan_preflight_error()), which names
   who fixes it. */
QVariantMap
earlyRefusal(const QVariantMap& list, bool materialize, const SessionArgPrefs& snapshot) {
    if (materialize && list.value("isDraft").toBool()) {
        return preparationFailure(ScanListStarter::draftRefusal(), QStringLiteral("item"));
    }
    const SessionArgsError error = session_args_scan_preflight_error(list, snapshot);
    return error == SessionArgsError::None
               ? QVariantMap()
               : preparationFailure(session_args_error_text(error), session_args_error_owner(error, list, snapshot));
}

/* Issue #890: the type of each row of an imported target CSV, appended to @p context (a QStringList). */
void
collectCsvTargetType(const dsd_app_scan_csv_target* target, void* context) {
    static_cast<QStringList*>(context)->append(QString::fromUtf8(target->type));
}

/* Whether @p protocol is TETRA DMO; null is not. */
bool
isTetraDmo(const ScanProtocol* protocol) {
    return protocol == dsd_session::scan_protocol_by_id(u"tetra_dmo");
}

QVariantMap
absolutePaths(QVariantMap map) {
    for (const auto& field : {"chanCsvPath", "groupCsvPath", "srcCsvPath", "keyCsvPath", "p25BandplanCsvPath"}) {
        const QString path = map.value(field).toString();
        // Leave invalid text intact for the pure generator's rejection. Resolve
        // legitimate relative saved paths before changing the CSV's directory.
        if (!path.isEmpty() && dsd_session::scan_path_fits(to_text(path))) {
            map[field] = QFileInfo(path).absoluteFilePath();
        }
    }
    return map;
}

/* The CSVs an earlier name of list @p uid left in its folder, and the one older versions wrote beside it
   (scan_lists/<uid>.csv): every one but @p keep goes. */
void
remove_other_list_csvs(const QString& uid, const QString& keep) {
    QFile::remove(json_store_path(QStringLiteral("scan_lists/") + uid + QStringLiteral(".csv")));
    const QDir folder(QFileInfo(keep).absolutePath());
    /* Hidden ones too: a stale file is removed whatever its name, keys and all. */
    for (const QFileInfo& file : folder.entryInfoList({QStringLiteral("*.csv")}, QDir::Files | QDir::Hidden)) {
        if (file.absoluteFilePath() != QFileInfo(keep).absoluteFilePath()) {
            QFile::remove(file.absoluteFilePath());
        }
    }
}

/* One companion file a target CSV names: its reference index and where it resolves. */
struct TargetCompanion {
    size_t index = 0;
    QString resolved;
};

void
collectTargetCompanion(const dsd_app_scan_csv_reference* ref, void* context) {
    static_cast<QList<TargetCompanion>*>(context)->append({ref->index, QString::fromUtf8(ref->resolved_path)});
}

/* Issue #697: copy an imported target CSV to @p destination, so the decoder names the list after its own file there,
   with every companion it names (channel maps, talkgroup and key files) rewritten to the same file, relative to the
   copy's folder. The imported original is never written. Empty on success, else why no copy was written (a companion
   path that cannot be written as a replacement token, among others). */
QString
copy_targets_for_list(const QString& source, const QString& destination) {
    QList<TargetCompanion> refs;
    const dsd_app_scan_csv_callbacks callbacks{nullptr, collectTargetCompanion, &refs, nullptr};
    char error[512] = {};
    if (dsd_app_scan_csv_inspect(source.toUtf8().constData(), nullptr, 0, &callbacks, error, sizeof error) != 0) {
        return QString::fromUtf8(error);
    }
    if (!QDir().mkpath(QFileInfo(destination).absolutePath())) {
        return QStringLiteral("cannot create its folder");
    }
    const QDir folder(QFileInfo(destination).absolutePath());
    QList<QByteArray> paths;
    QList<dsd_app_scan_csv_replacement> mapping;
    for (const auto& ref : refs) {
        paths << folder.relativeFilePath(ref.resolved).toUtf8();
        mapping << dsd_app_scan_csv_replacement{ref.index, nullptr};
    }
    for (qsizetype i = 0; i < mapping.size(); ++i) {
        mapping[i].relative_path = paths.at(i).constData();
    }
    if (dsd_app_scan_csv_rewrite(source.toUtf8().constData(), nullptr, 0, destination.toUtf8().constData(),
                                 mapping.constData(), static_cast<size_t>(mapping.size()), error, sizeof error)
        != 0) {
        return QString::fromUtf8(error);
    }
    return {};
}

/* Characters a file name cannot hold on Android or Windows, or that would make it a path. */
bool
unsafe_in_file_name(QChar c) {
    static const QString refused = QStringLiteral("/\\<>:\"|?*");
    return c.unicode() < 0x20 || c.unicode() == 0x7F || refused.contains(c);
}

/* @p text cut to at most @p bytes UTF-8 bytes, never inside a character. */
QString
cut_utf8(const QString& text, int bytes) {
    QString out;
    int used = 0;
    for (qsizetype i = 0; i < text.size();) {
        const qsizetype step = text.at(i).isHighSurrogate() && i + 1 < text.size() ? 2 : 1;
        const QString ch = text.mid(i, step);
        const int size = static_cast<int>(ch.toUtf8().size());
        if (used + size > bytes) {
            break;
        }
        out += ch;
        used += size;
        i += step;
    }
    return out;
}

/* A CSV list's own fallback talkgroup and source-alias files, where it names them, load. */
bool
fallbackFilesValid(const QVariantMap& prepared) {
    const QStringList fields{QStringLiteral("groupCsvPath"), QStringLiteral("srcCsvPath")};
    return std::all_of(fields.cbegin(), fields.cend(), [&prepared](const QString& field) {
        const QByteArray fallback = prepared.value(field).toString().toUtf8();
        if (fallback.isEmpty()) {
            return true;
        }
        dsd_csv_validation stats{};
        return (field == QLatin1String("groupCsvPath") ? dsd_csv_validate_group_file(fallback.constData(), &stats)
                                                       : dsd_csv_validate_src_file(fallback.constData(), &stats))
               == 0;
    });
}

} // namespace

namespace {
/* @p stem cut to the engine's list name size, whole characters only, so the file says what the engine shows, and
   without the trailing dots and blanks no Windows file name ends in ("." or ".." is not a file either). */
QString
fit_stem(const QString& stem) {
    QString out = cut_utf8(stem, DSD_TRUNK_SCAN_LIST_NAME_SIZE - 1);
    while (!out.isEmpty() && (out.endsWith(QLatin1Char('.')) || out.endsWith(QLatin1Char(' ')))) {
        out.chop(1);
    }
    return out;
}

/* A Windows device name (CON, LPT1, and COM or LPT with a superscript 1 to 3 too) is one whatever follows its first
   dot, and blanks before that dot do not count: "CON.local" is CON. Such a stem gets a '_' after the device name. */
QString
avoid_device_name(const QString& stem) {
    static const QRegularExpression reserved(
        QStringLiteral("^(CON|PRN|AUX|NUL|COM[1-9\u00B9\u00B2\u00B3]|LPT[1-9\u00B9\u00B2\u00B3])$"),
        QRegularExpression::CaseInsensitiveOption);
    const qsizetype dot = stem.indexOf(QLatin1Char('.'));
    QString device = dot < 0 ? stem : stem.left(dot);
    while (device.endsWith(QLatin1Char(' '))) {
        device.chop(1);
    }
    if (!reserved.match(device).hasMatch()) {
        return stem;
    }
    QString out = stem;
    out.insert(device.size(), QLatin1Char('_'));
    return out;
}
} // namespace

QString
scan_list_csv_stem(const QString& name, int listNumber) {
    QString stem = name;
    std::replace_if(stem.begin(), stem.end(), unsafe_in_file_name, QChar('_'));
    /* The engine opens the list through its path expansion (dsd_config_expand_path()), which reads "$NAME" and
       "${NAME}" as variables and a leading '~' as the home folder: a file name keeps none of them. */
    std::replace(stem.begin(), stem.end(), QChar('$'), QChar('_'));
    stem = fit_stem(stem.trimmed());
    stem = fit_stem(avoid_device_name(stem));
    /* No '~' to start for the expansion to read, and no '.' to start, which would make a hidden file the folder's
       cleanup could miss. */
    if (stem.startsWith(QLatin1Char('~')) || stem.startsWith(QLatin1Char('.'))) {
        stem[0] = QLatin1Char('_');
    }
    return stem.isEmpty() ? QStringLiteral("list %1").arg(listNumber) : stem;
}

QString
scan_list_csv_path(const QString& uid, const QString& name, int listNumber) {
    return json_store_path(QStringLiteral("scan_lists/") + uid + QLatin1Char('/') + scan_list_csv_stem(name, listNumber)
                           + QStringLiteral(".csv"));
}

ScanListStarter::ScanListStarter(const AppPrefs* prefs, const SavedSystemsModel* systems, QObject* parent)
    : QObject(parent), m_prefs(prefs), m_systems(systems) {}

namespace {
/* Issue #924: @p list as its session runs it, the app receiver of one prefs snapshot in place of its tuner. Every
   public operation resolves its lists once, so the join, the rate checks, the warnings, the argv and the start's
   diagnostics all judge the receiver the session runs on. */
QVariantMap
resolvedList(const QVariant& list, const SessionArgPrefs& prefs) {
    return session_args_apply_app_receiver(list.toMap(), prefs.appReceiver);
}

QVariantList
resolvedLists(const QVariantList& lists, const SessionArgPrefs& prefs) {
    QVariantList out;
    for (const QVariant& list : lists) {
        out << session_args_apply_app_receiver(list.toMap(), prefs.appReceiver);
    }
    return out;
}
} // namespace

QVariantMap
ScanListStarter::build(const QVariantMap& list) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return prepare(resolvedList(list, prefs), prefs, true, hasTetraTargets(list));
}

#ifdef DSD_NEO_TEST_HOOKS
namespace {
int g_tetra_csv_reads = 0;
} // namespace

int
scan_list_tetra_csv_reads_for_test() {
    return g_tetra_csv_reads;
}

int
scan_list_airspy_csv_reads_for_test() {
    return g_airspy_csv_reads;
}

int
scan_list_csv_inspections_for_test(const QString& path) {
    return g_csv_inspections.value(path);
}
#endif

void
ScanListStarter::forgetTargetFiles() {
    m_csvTetra.clear();
}

bool
ScanListStarter::csvHasTetraTargets(const QString& path) const {
    if (path.isEmpty()) {
        return false;
    }
    QFileInfo info(path);
    info.setCaching(false);
    CsvTetraVerdict now;
    if (info.isFile()) {
        now.size = info.size();
        now.modifiedMs = info.lastModified().toMSecsSinceEpoch();
        now.changedMs = info.metadataChangeTime().toMSecsSinceEpoch();
        now.bornMs = info.birthTime().toMSecsSinceEpoch();
    }
    const auto known = m_csvTetra.constFind(path);
    if (now.size >= 0 && known != m_csvTetra.cend() && known->size == now.size && known->modifiedMs == now.modifiedMs
        && known->changedMs == now.changedMs && known->bornMs == now.bornMs) {
        return known->tetra;
    }
#ifdef DSD_NEO_TEST_HOOKS
    ++g_tetra_csv_reads;
#endif
    QStringList types;
    const dsd_app_scan_csv_callbacks callbacks{collectCsvTargetType, nullptr, &types, nullptr};
    now.tetra = dsd_app_scan_csv_inspect(path.toUtf8().constData(), nullptr, 0, &callbacks, nullptr, 0) == 0
                && std::any_of(types.cbegin(), types.cend(),
                               [](const QString& type) { return isTetraDmo(scan_protocol_for_type(type)); });
    if (now.size >= 0) {
        m_csvTetra.insert(path, now);
    } else {
        m_csvTetra.remove(path);
    }
    return now.tetra;
}

bool
ScanListStarter::hasTetraTargets(const QVariantMap& list) const {
    if (list.value("targetSource", "entries").toString() == QStringLiteral("csv")) {
        return csvHasTetraTargets(list.value("targetsCsvPath").toString());
    }
    const QVariantList entries = list.value("entries").toList();
    return std::any_of(entries.cbegin(), entries.cend(), [this](const QVariant& value) {
        const QVariantMap entry = value.toMap();
        return entry.value("enabled", true).toBool()
               && isTetraDmo(scan_list_entry_protocol(entry, entrySystemFlag(entry, m_systems)));
    });
}

bool
ScanListStarter::sessionHasTetra(const QVariantList& lists) const {
    return std::any_of(lists.cbegin(), lists.cend(),
                       [this](const QVariant& list) { return hasTetraTargets(list.toMap()); });
}

int
ScanListStarter::bandwidthKhz(const QVariantMap& list) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return session_args_scan_list_bandwidth_khz(resolvedList(list, prefs), hasTetraTargets(list), prefs.bandwidthKhz);
}

QVariantMap
ScanListStarter::prepareForStart(const QVariantMap& list, const SessionArgPrefs& prefs, const DecoderHost* host,
                                 bool* recording, const QStringList& companionPaths, bool tetraTargets) const {
    // The list's call recording folder goes into its argv (issue #708), so a start that can record checks the list
    // first and asks for the folder only for a list that can start; the build that writes the CSV then names it. A
    // draft never can (only that build refuses it), so it asks for none.
    const bool canRecord = host && m_recordingSessions && !list.value("isDraft").toBool();
    auto result = prepare(list, prefs, !canRecord, tetraTargets, companionPaths);
    *recording = false;
    if (canRecord && result.value("ok").toBool()) {
        *recording = true;
        const QString folder = m_recordingSessions->beginSession(QStringLiteral("scan"), list.value("uid").toString(),
                                                                 list.value("name").toString());
        SessionArgPrefs recordingPrefs = prefs;
        recordingPrefs.recordingFolder = folder;
        recordingPrefs.recordingUnavailable = folder.isEmpty();
        result = prepare(list, recordingPrefs, true, tetraTargets, companionPaths);
    }
    return result;
}

void
ScanListStarter::endUnstartedRecording(bool recording, bool started, const DecoderHost* host) const {
    if (recording && !started && (host == nullptr || !host->sessionActive())) {
        m_recordingSessions->endSession();
    }
}

void
ScanListStarter::retainProfiles(const QVariantMap& list) const {
    for (const auto& value : list.value("entries").toList()) {
        const auto entry = value.toMap();
        if (!entry.value("enabled", true).toBool() || !entryTakesKeys(entry, m_systems)) {
            continue;
        }
        const QString mode = entry.value("decryptionMode", "inherit").toString();
        if (mode == "profile") {
            m_profiles->retainForSession(entry.value("decryptionProfileUid").toString());
        } else if (mode == "inherit" && entry.value("kind").toString() == "system" && m_systems) {
            m_profiles->retainForSession(
                m_systems->getByUid(entry.value("systemUid").toString()).value("decryptionProfileUid").toString());
        }
    }
}

QVariantMap
ScanListStarter::startPrepared(const QVariantList& lists, const SessionArgPrefs& prefs, DecoderHost* host,
                               const QStringList& companionPaths, const QString& holdTargetId) const {
    const QVariantMap list = lists.value(0).toMap();
    bool recording = false;
    auto result = prepareForStart(list, prefs, host, &recording, companionPaths, sessionHasTetra(lists));
    // The start's from here on: it goes to the host with the argv, and back at every other way out of this function.
    RecordingHold recordingHold = recording ? m_recordingSessions->takeSessionHold() : RecordingHold();
    auto args = result.take("args").toStringList();
    if (result.value("ok").toBool() && !holdTargetId.isEmpty()) {
        args = session_args_with_scan_hold(args, holdTargetId);
        // Issue #1044: the argv the host gets, the hold in it, as the decoder's structural check reads it.
        if (args.isEmpty() || !session_args_argv_sound(args)) {
            args.clear();
            result.insert("ok", false);
            result.insert("error", heldStartRefusal());
        }
    }
    if (!args.isEmpty()) {
        result.insert("receiver", session_args_receiver_of_map(list));
    }
    if (result.value("ok").toBool() && host) {
        host->noteStartAttempt(list.value("sourceType").toString());
    }
    const QPointer<DecoderHost> there(host); // what hears of the start can delete it
    const bool started = result.value("ok").toBool() && host && host->startHolding(args, std::move(recordingHold));
    endUnstartedRecording(recording, started, there);
    result.insert("started", started);
    if (started && host->sessionActive() && m_profiles) {
        for (const auto& value : lists) {
            retainProfiles(value.toMap());
        }
    }
    return result;
}

QVariantMap
ScanListStarter::start(const QVariantMap& list, DecoderHost* host) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return startPrepared({resolvedList(list, prefs)}, prefs, host, {});
}

namespace {
QString
quotedName(const QVariantMap& list) {
    return QStringLiteral("\u201c%1\u201d").arg(list.value("name").toString());
}

QVariantMap
listsRefusal(const QString& error, const QString& category = QStringLiteral("item"), const QString& uid = QString()) {
    return {{"ok", false},      {"args", QStringList()}, {"error", error},       {"warnings", QStringList()},
            {"targetCount", 0}, {"started", false},      {"category", category}, {"uid", uid}};
}
} // namespace

#ifdef DSD_NEO_TEST_HOOKS
namespace {
std::function<void(const QString&)>&
list_copy_written_hook() {
    static std::function<void(const QString&)> hook;
    return hook;
}
} // namespace

void
scan_list_set_copy_written_hook_for_test(std::function<void(const QString&)> hook) {
    list_copy_written_hook() = std::move(hook);
}
#endif

QString
ScanListStarter::listCopyOf(const QVariantMap& list, const QString& source, int listNumber) {
    const QString uid = list.value("uid").toString();
    QString copy = scan_list_csv_path(uid, list.value("name").toString(), listNumber);
    /* A copy that cannot be written, or that does not check out as the original does, leaves the list on the
       imported file itself: it still runs, named after that file, and the log says so. */
    QString why = copy_targets_for_list(source, copy);
    char detail[512] = {};
    if (why.isEmpty()
        && dsd_app_trunk_scan_validate_bundle(copy.toUtf8().constData(), nullptr, nullptr, detail, sizeof detail)
               != 0) {
        why = QString::fromUtf8(detail);
    }
    if (why.isEmpty()) {
        remove_other_list_csvs(uid, copy);
#ifdef DSD_NEO_TEST_HOOKS
        if (list_copy_written_hook()) {
            list_copy_written_hook()(copy);
        }
#endif
        /* The copy is what the decoder will open: one written under another name (a platform layer that read the
           name in another code page) is gone after the cleanup above, and the imported file runs instead. */
        if (!QFileInfo(copy).isFile()) {
            why = QStringLiteral("the copy is not at its path after writing");
        }
    }
    if (!why.isEmpty()) {
        /* The folder holds the run's file or none (sessionCsvPath()): an earlier start's copy goes too. */
        remove_other_list_csvs(uid, copy);
        QFile::remove(copy);
        LOG_INFO("NOTICE: Scan list \"%s\" runs from its imported file, named after that file: no copy under the "
                 "list's name (%s)\n",
                 qUtf8Printable(list.value("name").toString()), qUtf8Printable(why));
        return source;
    }
    return copy;
}

QString
ScanListStarter::sessionCsvPath(const QVariantMap& list) const {
    const QString uid = list.value("uid").toString();
    if (QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]{1,63}$")).match(uid).hasMatch()) {
        const QDir folder(QFileInfo(scan_list_csv_path(uid, QString(), 1)).absolutePath());
        const auto files = folder.entryInfoList({QStringLiteral("*.csv")}, QDir::Files | QDir::Hidden, QDir::Time);
        if (!files.isEmpty()) {
            return files.first().absoluteFilePath();
        }
    }
    return list.value("targetsCsvPath").toString();
}

int
ScanListStarter::maxLists() {
    return DSD_TRUNK_SCAN_MAX_LISTS;
}

QString
ScanListStarter::draftRefusal() {
    return QStringLiteral("This scan list is a draft. Edit and save it before listening.");
}

QString
ScanListStarter::joinConflict(const QVariantMap& primary, const QVariantMap& other, const QVariantList& chosen) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    const QVariantMap first = resolvedList(primary, prefs);
    const QVariantMap joining = resolvedList(other, prefs);
    /* The session the start would run: the primary, @p other, then each other chosen list (none twice), each with the
       app receiver in place of its tuner (issue #924). */
    QVariantList session{first, joining};
    const QString otherUid = joining.value("uid").toString();
    for (const QVariant& value : resolvedLists(chosen, prefs)) {
        /* A list that no longer exists (an empty map) is in no session. */
        const QString uid = value.toMap().value("uid").toString();
        if (!uid.isEmpty() && uid != otherUid && uid != first.value("uid").toString()) {
            session << value;
        }
    }
    /* The chosen lists that stay switched on without @p other: one that cannot join the primary in the session the
       others make leaves the choice (the sheet drops it), and with it any TETRA DMO target it set the bandwidth by, so
       those go until every one left joins at the bandwidth they share. A list dropped so names no reason for
       @p other: switching a TETRA DMO list off drops a list fixed at 72 kHz, not a compatible one beside it. */
    for (bool pruned = true; pruned;) {
        pruned = false;
        QVariantList stay{first};
        for (qsizetype i = 2; i < session.size(); ++i) {
            stay << session.at(i);
        }
        const bool stayTetra = sessionHasTetra(stay);
        for (qsizetype i = 2; i < session.size();) {
            if (session_args_scan_join_conflict(first, session.at(i).toMap(), prefs, stayTetra).isEmpty()) {
                ++i;
            } else {
                session.removeAt(i);
                pruned = true;
            }
        }
    }
    /* @p other joins when it and every list that stays join the primary at the bandwidth they would all run at: one
       whose TETRA DMO target would move a staying list off its fixed bandwidth is named for it. */
    const bool tetraTargets = sessionHasTetra(session);
    for (qsizetype i = 1; i < session.size(); ++i) {
        const QString conflict = session_args_scan_join_conflict(first, session.at(i).toMap(), prefs, tetraTargets);
        if (!conflict.isEmpty()) {
            return conflict;
        }
    }
    /* Every list runs at the primary's bandwidth once they all join it. */
    return session_args_scan_list_rate_error(first, tetraTargets, prefs.bandwidthKhz).isEmpty()
               ? QString()
               : QStringLiteral("TETRA DMO needs 72 kHz");
}

QString
ScanListStarter::rateError(const QVariantMap& list) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return session_args_scan_list_rate_error(resolvedList(list, prefs), hasTetraTargets(list), prefs.bandwidthKhz);
}

QVariantMap
ScanListStarter::checkLists(const QVariantList& lists, const SessionArgPrefs& prefs, bool tetraTargets,
                            QStringList* warnings) const {
    const QVariantMap primary = lists.value(0).toMap();
    const auto refusal = [](const QString& message, const QString& category, const QVariantMap& list) {
        return QVariantMap{{"message", message}, {"category", category}, {"uid", list.value("uid").toString()}};
    };
    if (lists.size() > DSD_TRUNK_SCAN_MAX_LISTS) {
        return refusal(QStringLiteral("Scan at most %1 lists at once.").arg(DSD_TRUNK_SCAN_MAX_LISTS),
                       QStringLiteral("item"), primary);
    }
    // Issue #1044: every list's own checks and the joins first; the decoder's check of the whole session's argv after
    // them (startLists(), sessionStructureRefusal()), as the preflight makes them.
    SessionArgPrefs unchecked = prefs;
    unchecked.checkStructure = false;
    for (const auto& value : lists) {
        const QVariantMap list = value.toMap();
        const auto checked = prepare(list, unchecked, false, tetraTargets);
        if (!checked.value("ok").toBool()) {
            QVariantMap refused = refusal(quotedName(list) + QStringLiteral(": ") + checked.value("error").toString(),
                                          checked.value("category", QStringLiteral("item")).toString(), list);
            if (checked.contains("field")) {
                refused.insert("field", checked.value("field"));
                refused.insert("shortText",
                               quotedName(list) + QStringLiteral(": ") + checked.value("shortText").toString());
                refused.insert("code", checked.value("code"));
                refused.insert("detail", checked.value("detail"));
            }
            return refused;
        }
        for (const auto& warning : checked.value("warnings").toStringList()) {
            *warnings << quotedName(list) + QStringLiteral(": ") + warning;
        }
        const QString conflict = session_args_scan_join_conflict(primary, list, prefs, tetraTargets);
        if (!conflict.isEmpty()) {
            return refusal(
                QStringLiteral("%1 can't scan with %2: %3.")
                    .arg(quotedName(list), quotedName(primary), conflict.left(1).toLower() + conflict.mid(1)),
                QStringLiteral("item"), list);
        }
    }
    return {};
}

QVariantMap
ScanListStarter::preflightBundle(const QString& primaryUid, const QStringList& companionUids,
                                 const QString& holdTarget) const {
    // Gate r4 K8: one session scans at most DSD_TRUNK_SCAN_MAX_LISTS lists, as startLists() refuses more.
    if (1 + companionUids.size() > DSD_TRUNK_SCAN_MAX_LISTS) {
        return {{"message", QStringLiteral("Scan at most %1 lists at once.").arg(DSD_TRUNK_SCAN_MAX_LISTS)},
                {"category", "item"},
                {"uid", primaryUid}};
    }
    QVariantList given;
    for (const QString& uid : QStringList{primaryUid} + companionUids) {
        const QVariantMap list = m_listLookup ? m_listLookup(uid) : QVariantMap();
        if (list.isEmpty()) {
            return {
                {"message", QStringLiteral("This scan list no longer exists.")}, {"category", "item"}, {"uid", uid}};
        }
        if (list.value("isDraft").toBool()) {
            return {{"message", quotedName(list) + QStringLiteral(": ") + draftRefusal()},
                    {"category", "item"},
                    {"uid", uid}};
        }
        // PR follow-up: an imported-CSV list's file as the start takes it, in the library and a regular file, before
        // anything opens it (the TETRA probe below included): a stale path may name a FIFO now.
        const QString selection = list.value("targetSource", "entries").toString() == QStringLiteral("csv")
                                      ? csvSelectionError(absolutePaths(list))
                                      : QString();
        if (!selection.isEmpty()) {
            return {
                {"message", quotedName(list) + QStringLiteral(": ") + selection}, {"category", "item"}, {"uid", uid}};
        }
        // Issue #1044: its side files as the start resolves them (prepare()), so the checks below judge the paths the
        // start will pass, a relative name in a folder whose path the start refuses included.
        given << absolutePaths(list);
    }
    const SessionArgPrefs snapshot = session_args_prefs(m_prefs);
    const QVariantList session = resolvedLists(given, snapshot);
    const bool tetraTargets = sessionHasTetra(session);
    const QVariantMap primary = session.value(0).toMap();
    for (const QVariant& value : session) {
        const QVariantMap list = value.toMap();
        QVariantMap refused = bundleListRefusal(list, snapshot, tetraTargets);
        if (refused.isEmpty()) {
            const QString conflict = session_args_scan_join_conflict(primary, list, snapshot, tetraTargets);
            if (!conflict.isEmpty()) {
                refused = {{"message", QStringLiteral("%1 can't scan with %2: %3.")
                                           .arg(quotedName(list), quotedName(primary),
                                                conflict.left(1).toLower() + conflict.mid(1))},
                           {"category", "item"}};
            }
        }
        if (!refused.isEmpty()) {
            refused.insert("uid", list.value("uid").toString());
            return refused;
        }
    }
    return sessionStructureRefusal(session, snapshot, tetraTargets, holdTarget);
}

QVariantMap
ScanListStarter::sessionStructureRefusal(const QVariantList& session, const SessionArgPrefs& snapshot,
                                         bool tetraTargets, const QString& holdTarget) const {
    const QVariantMap primary = session.value(0).toMap();
    QString error;
    SessionArgsFault fault;
    const QStringList args = sessionCandidate(session, snapshot, tetraTargets, holdTarget, &error, &fault);
    if (args.isEmpty() && fault.field == SessionArgsField::None && error.isEmpty()) {
        return {{"message", heldStartRefusal()}, {"category", "item"}, {"uid", primary.value("uid").toString()}};
    }
    if (fault.field == SessionArgsField::None) {
        return {};
    }
    return {
        {"message", quotedName(primary) + QStringLiteral(": ") + error},
        {"shortText",
         quotedName(primary) + QStringLiteral(": ") + session_args_structure_text(fault, QString(), false)},
        {"category", fault.field == SessionArgsField::AppExtras ? QStringLiteral("appExtras") : QStringLiteral("item")},
        {"field", session_args_field_name(fault.field)},
        {"code", session_args_error_code(SessionArgsError::ExtraStructure)},
        {"detail", fault.detail},
        {"uid", primary.value("uid").toString()}};
}

QStringList
ScanListStarter::sessionCandidate(const QVariantList& session, const SessionArgPrefs& snapshot, bool tetraTargets,
                                  const QString& holdTarget, QString* error, SessionArgsFault* fault) const {
    // The argv the start will build: one list file per list (stand-ins, absolute, as every file the start names is), the
    // recording folder where the start records, the receiver's options last, then the hold.
    SessionArgPrefs prefs = snapshot;
    if (m_recordingSessions != nullptr) {
        prefs.recordingFolder = QDir::rootPath() + QStringLiteral("dsd-neo-recordings");
    }
    QStringList paths;
    for (qsizetype i = 0; i < session.size(); ++i) {
        paths << QDir::rootPath() + QStringLiteral("targets-%1.csv").arg(i + 1);
    }
    QStringList args = session_args_scan_build_lists(session.value(0).toMap(), QStringLiteral("100"), paths, prefs,
                                                     error, tetraTargets, fault);
    if (!args.isEmpty() && !holdTarget.isEmpty()) {
        args = session_args_with_scan_hold(args, holdTarget);
        if (!args.isEmpty() && !session_args_argv_sound(args)) {
            args.clear();
        }
    }
    return args;
}

QList<quint32>
ScanListStarter::manualTargetHz(const QVariantMap& list) const {
    QList<quint32> hz;
    for (const QVariant& value : list.value("entries").toList()) {
        const QVariantMap entry = value.toMap();
        if (!entry.value("enabled", true).toBool()) {
            continue;
        }
        const bool system = entry.value("kind").toString() == QStringLiteral("system") && m_systems;
        const QVariantMap source = system ? m_systems->getByUid(entry.value("systemUid").toString()) : entry;
        const quint32 entryHz = session_args_freq_hz(source.value("freqMhz").toString());
        // Gate r3 H8: an entry with no saved system or frequency tunes nothing; the list's start names it.
        if (!source.isEmpty() && entryHz != 0U) {
            hz << entryHz;
        }
    }
    return hz;
}

QString
ScanListStarter::csvSelectionError(const QVariantMap& prepared) const {
    const QString path = prepared.value("targetsCsvPath").toString();
    // None chosen yet: never picked, an import that was refused, or cleared when its library file was removed.
    if (path.isEmpty()) {
        return QStringLiteral("Choose a target CSV for this list: import one, or select one you imported before.");
    }
    QString trouble = m_targetFileTrouble ? m_targetFileTrouble(path) : QString();
    if (!trouble.isEmpty()) {
        return trouble;
    }
    // A named file the library no longer has as a target CSV: why is not known here, only that it can't be used.
    if (!m_targetFileLookup || !m_targetFileLookup(path) || !QFileInfo(path).isFile()) {
        return QStringLiteral(
            "The selected target CSV is unavailable. Import it again or select another imported target CSV.");
    }
    return {};
}

QVariantMap
ScanListStarter::bundleListRefusal(const QVariantMap& list, const SessionArgPrefs& prefs, bool tetraTargets) const {
    const QString settingsError = scan_list_settings_error(list);
    if (!settingsError.isEmpty()) {
        return {{"message", quotedName(list) + QStringLiteral(": ") + settingsError}, {"category", "item"}};
    }
    // Gate r2 R20: in memory only. The list's tuner as its start builds it (the app receiver's refusals, the app's
    // extra options, the endpoint, tuner fields and serials, the TETRA rate), then an Airspy's tuning range over the
    // targets, read from the entries or by a read-only pass over the imported CSV. Nothing is written.
    const SessionArgsError receiverError = session_args_scan_preflight_error(list, prefs);
    QString error;
    SessionArgsFault fault;
    // Issue #1044: the decoder's check of the whole session's argv comes after every list's own checks and the joins
    // (preflightBundle()), as the start makes them.
    SessionArgPrefs unchecked = prefs;
    unchecked.checkStructure = false;
    (void)session_args_scan_build_lists(list, QStringLiteral("100"), QStringList{QDir::rootPath() + "targets.csv"},
                                        unchecked, &error, tetraTargets, &fault);
    if (!error.isEmpty()) {
        QVariantMap refused{{"message", quotedName(list) + QStringLiteral(": ") + error}};
        if (receiverError != SessionArgsError::None) {
            refused.insert("category", session_args_error_owner(receiverError, list, prefs));
            return refused;
        }
        return withBuildFailure(refused, error, fault, prefs);
    }
    if (list.value("sourceType").toString() != QStringLiteral("airspy")) {
        return {};
    }
    const bool csv = list.value("targetSource", "entries").toString() == QStringLiteral("csv");
    const QString airspyError = csv ? csvFileAirspyError(list, list.value("targetsCsvPath").toString())
                                    : airspyTargetError(list, manualTargetHz(list));
    return airspyError.isEmpty()
               ? QVariantMap()
               : QVariantMap{{"message", quotedName(list) + QStringLiteral(": ") + airspyError}, {"category", "item"}};
}

QVariantMap
ScanListStarter::startStructureRefusal(const QVariantMap& list) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return sessionStructureRefusal({resolvedList(list, prefs)}, prefs, hasTetraTargets(list), QString());
}

QVariantMap
ScanListStarter::validateSaved(const QVariantMap& list) const {
    // Gate r1 F7: the list as stored, on its own tuner; the app receiver is the next start's business.
    SessionArgPrefs prefs = session_args_prefs(m_prefs);
    prefs.appReceiver = AppReceiver();
    // Issue #1044: a save judges the list as stored; the argv's structure (the app's extra options included) is the
    // start's to judge (validate()).
    prefs.checkStructure = false;
    return prepare(list, prefs, false, hasTetraTargets(list));
}

QString
ScanListStarter::materializeLists(const QVariantList& lists, const SessionArgPrefs& prefs, bool tetraTargets,
                                  QStringList* paths, int* total, QString* uid) const {
    // Gate r4 K2: the list a failure is about, which Edit opens; the first for one across the lists.
    *uid = lists.value(0).toMap().value("uid").toString();
    QList<QByteArray> pathBytes;
    QList<QByteArray> nameBytes;
    for (const auto& value : lists) {
        const QVariantMap list = value.toMap();
        const auto built = prepare(list, prefs, true, tetraTargets, QStringList(), static_cast<int>(paths->size()) + 1);
        if (!built.value("ok").toBool()) {
            *uid = list.value("uid").toString();
            return quotedName(list) + QStringLiteral(": ") + built.value("error").toString();
        }
        *paths << built.value("csvPath").toString();
        pathBytes << paths->constLast().toUtf8();
        nameBytes << list.value("name").toString().toUtf8();
    }
    std::vector<const char*> cpaths;
    std::vector<const char*> cnames;
    for (qsizetype i = 0; i < pathBytes.size(); ++i) {
        cpaths.push_back(pathBytes.at(i).constData());
        cnames.push_back(nameBytes.at(i).constData());
    }
    char detail[512] = {};
    if (dsd_app_trunk_scan_validate_target_lists(cpaths.data(), cnames.data(), cpaths.size(), total, detail,
                                                 sizeof detail)
        != 0) {
        return QStringLiteral("Scan lists rejected: ") + QString::fromUtf8(detail);
    }
    return {};
}

QVariantMap
ScanListStarter::startLists(const QVariantList& lists, DecoderHost* host, const QString& holdTargetId) const {
    const SessionArgPrefs snapshot = session_args_prefs(m_prefs);
    const QVariantList session = resolvedLists(lists, snapshot);
    if (session.size() <= 1) {
        return startPrepared({session.value(0).toMap()}, snapshot, host, {}, holdTargetId);
    }
    // Issue #924: the app receiver's own refusals are the whole session's, with who fixes them.
    const SessionArgsError receiverError = session_args_scan_preflight_error(session.value(0).toMap(), snapshot);
    if (receiverError != SessionArgsError::None) {
        return listsRefusal(session_args_error_text(receiverError),
                            session_args_error_owner(receiverError, session.value(0).toMap(), snapshot));
    }
    QStringList warnings;
    const bool tetraTargets = sessionHasTetra(session);
    QVariantMap refused = checkLists(session, snapshot, tetraTargets, &warnings);
    if (refused.isEmpty()) {
        refused = sessionStructureRefusal(session, snapshot, tetraTargets, holdTargetId);
    }
    if (!refused.isEmpty()) {
        // Gate r3 H5: the list refused, which Edit opens.
        QVariantMap result = listsRefusal(refused.value("message").toString(), refused.value("category").toString(),
                                          refused.value("uid").toString());
        for (const char* key : {"field", "shortText", "code", "detail"}) {
            if (refused.contains(key)) {
                result.insert(key, refused.value(key));
            }
        }
        return result;
    }
    QStringList paths;
    int total = 0;
    QString failedUid;
    const QString error = materializeLists(session, snapshot, tetraTargets, &paths, &total, &failedUid);
    if (!error.isEmpty()) {
        return listsRefusal(error, QStringLiteral("item"), failedUid);
    }
    auto result = startPrepared(session, snapshot, host, paths.mid(1), holdTargetId);
    result.insert("warnings", warnings);
    result.insert("targetCount", total);
    return result;
}

QVariantMap
ScanListStarter::validate(const QVariantMap& list) const {
    const SessionArgPrefs prefs = session_args_prefs(m_prefs);
    return prepare(resolvedList(list, prefs), prefs, false, hasTetraTargets(list));
}

QVariantList
ScanListStarter::resolveSystems(const QVariantMap& list, QString* error) const {
    QSet<QString> inheritedSystems;
    for (const auto& value : list.value("entries").toList()) {
        const auto entry = value.toMap();
        if (entry.value("kind").toString() == "system" && entry.value("enabled", true).toBool()
            && (entry.value("decryptionMode", "inherit").toString() == "inherit" || !entryTakesKeys(entry, m_systems))
            && entryResolvesSystemKeys(entry, m_systems)) {
            inheritedSystems.insert(entry.value("systemUid").toString());
        }
    }
    QVariantList systems;
    if (m_systems) {
        for (int row = 0; row < m_systems->count(); ++row) {
            auto system = m_systems->get(row);
            // INT-3 keeps secrets out of QML maps. Resolve them only for the private session input.
            system.insert(QStringLiteral("encKeyValue"),
                          m_systems->keyValueForUid(system.value(QStringLiteral("uid")).toString()));
            const QString profile = system.value("decryptionProfileUid").toString();
            if (!profile.isEmpty() && inheritedSystems.contains(system.value("uid").toString())) {
                QString profileError;
                if (!m_profiles) {
                    *error = QStringLiteral("Decryption profiles are unavailable.");
                    return {};
                }
                const auto configuration = m_profiles->configuration(profile, &profileError);
                if (!profileError.isEmpty()) {
                    *error = std::move(profileError);
                    return {};
                }
                for (auto i = configuration.cbegin(); i != configuration.cend(); ++i) {
                    system.insert(i.key(), i.value());
                }
            }
            systems << absolutePaths(system);
        }
    }
    return systems;
}

bool
ScanListStarter::resolveEntryProfiles(QVariantMap& prepared, QString* error) const {
    QVariantList entries;
    for (const auto& value : prepared.value("entries").toList()) {
        auto entry = value.toMap();
        if (!entry.value("enabled", true).toBool() || !entryTakesKeys(entry, m_systems)) {
            entries.append(entry);
            continue;
        }
        const auto mode = entry.value("decryptionMode", "inherit").toString();
        if (mode != "inherit" && mode != "profile" && mode != "none") {
            *error = QStringLiteral("Choose an inherited profile, a selected profile, or no keys for this entry.");
            return false;
        }
        if (mode == "profile") {
            QString profileError;
            if (!m_profiles) {
                *error = QStringLiteral("Decryption profiles are unavailable.");
                return false;
            }
            const auto configuration =
                m_profiles->configuration(entry.value("decryptionProfileUid").toString(), &profileError);
            if (!profileError.isEmpty()) {
                *error = std::move(profileError);
                return false;
            }
            entry.insert("decryptionConfiguration", configuration);
        } else if (mode == "none") {
            entry.insert("decryptionConfiguration", QVariantMap{{"decryptionClearKeys", true},
                                                                {"encForceKey", 0},
                                                                {"decryptionForce", 0},
                                                                {"encKeyType", ""},
                                                                {"encKeyValue", ""},
                                                                {"keyCsvPath", ""},
                                                                {"keysHexCsvPath", ""},
                                                                {"keysDecCsvPath", ""},
                                                                {"dmrTgKeyCsvPath", ""},
                                                                {"dmrTgKeyClear", true}});
        }
        entries.append(entry);
    }
    prepared.insert("entries", entries);
    return true;
}

static bool
validateAndStoreCsv(const QByteArray& csv, const QString& path, bool materialize, int* count, QString* error) {
    // Android need not have a writable global temp directory. Stage in the
    // app's cache, privately, before touching a previous runnable CSV.
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        *error = QStringLiteral("Cannot prepare the scan-list validation.");
        return false;
    }
    QTemporaryFile staged(directory + QStringLiteral("/dsdneo-scan-XXXXXX.csv"));
    if (!staged.open() || !staged.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || staged.write(csv) != csv.size() || !staged.flush()) {
        *error = QStringLiteral("Cannot prepare the scan-list validation.");
        return false;
    }
    char detail[512] = {};
    if (dsd_app_trunk_scan_validate_targets_csv(staged.fileName().toUtf8().constData(), count, detail, sizeof detail)
        != 0) {
        *error = QStringLiteral("Scan list rejected: ") + QString::fromUtf8(detail);
        return false;
    }
    if (materialize) {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || file.write(csv) != csv.size() || !file.commit()) {
            *error = QStringLiteral("Cannot save the scan-list CSV.");
            return false;
        }
        /* The engine reads the saved file by its path, through its own opener: checked the same way here, so a path
           the opener reads as another file cannot pass. */
        if (dsd_app_trunk_scan_validate_targets_csv(path.toUtf8().constData(), count, detail, sizeof detail) != 0) {
            QFile::remove(path);
            *error = QStringLiteral("Scan list rejected: ") + QString::fromUtf8(detail);
            return false;
        }
    }
    return true;
}

QVariantMap
ScanListStarter::prepare(const QVariantMap& list, const SessionArgPrefs& prefs, bool materialize, bool tetraTargets,
                         const QStringList& companionPaths, int listNumber) const {
    const auto fail = [](const QString& error, const QStringList& warnings = QStringList()) {
        return QVariantMap{{"ok", false},          {"args", QStringList()}, {"error", error},
                           {"warnings", warnings}, {"targetCount", 0},      {"category", QStringLiteral("item")}};
    };
    QVariantMap refused = earlyRefusal(list, materialize, prefs);
    if (!refused.isEmpty()) {
        return refused;
    }
    const QString source = list.value("targetSource", "entries").toString();
    if (source == "csv") {
        return prepareCsv(list, prefs, materialize, tetraTargets, companionPaths, listNumber);
    }
    if (source != "entries" || !list.value("targetsCsvPath").toString().isEmpty()) {
        return fail(QStringLiteral("Choose either manual entries or an imported target CSV."));
    }
    QString preparationError;
    const auto systems = resolveSystems(list, &preparationError);
    if (!preparationError.isEmpty()) {
        return fail(preparationError);
    }
    auto prepared = absolutePaths(list);
    if (!resolveEntryProfiles(prepared, &preparationError)) {
        return fail(preparationError);
    }
    auto generated = scan_list_targets(prepared, systems);
    if (!generated.ok) {
        return fail(generated.error, generated.warnings);
    }
    const QString rateWarning =
        analogRateWarning(prepared, prefs, manualAnalogTargets(prepared, m_systems), tetraTargets);
    if (!rateWarning.isEmpty()) {
        generated.warnings << rateWarning;
    }
    const QString uid = list.value("uid").toString();
    const QString inputError = generatedTargetsError(prepared, generated, uid);
    if (!inputError.isEmpty()) {
        return fail(inputError, generated.warnings);
    }
    const QString path = scan_list_csv_path(uid, list.value("name").toString(), listNumber);
    QString error;
    SessionArgsFault fault;
    const auto args = session_args_scan_build_lists(
        prepared, generated.firstFreqMhz, QStringList{path} + companionPaths, prefs, &error, tetraTargets, &fault);
    if (args.isEmpty()) {
        return withBuildFailure(fail(error, generated.warnings), error, fault, prefs);
    }
    int count = 0;
    if (!validateAndStoreCsv(generated.csv, path, materialize, &count, &error)) {
        return fail(error, generated.warnings);
    }
    if (materialize) {
        remove_other_list_csvs(uid, path);
    }

    return {{"ok", true},           {"args", materialize ? args : QStringList()},
            {"error", QString()},   {"warnings", generated.warnings},
            {"targetCount", count}, {"csvPath", path}};
}

QVariantMap
ScanListStarter::prepareCsv(const QVariantMap& list, const SessionArgPrefs& prefs, bool materialize, bool tetraTargets,
                            const QStringList& companionPaths, int listNumber) const {
    const auto fail = [](const QString& error) {
        return QVariantMap{{"ok", false},      {"args", QStringList()},
                           {"error", error},   {"warnings", QStringList()},
                           {"targetCount", 0}, {"category", QStringLiteral("item")}};
    };
    if (!list.value("entries").toList().isEmpty()) {
        return fail(QStringLiteral("An imported target CSV cannot be combined with manual entries."));
    }
    if (!QRegularExpression(QStringLiteral("^[A-Za-z0-9_-]{1,63}$")).match(list.value("uid").toString()).hasMatch()) {
        return fail(QStringLiteral("Invalid scan-list ID."));
    }
    const auto prepared = absolutePaths(list);
    const QString settingsError = scan_list_settings_error(prepared);
    if (!settingsError.isEmpty()) {
        return fail(settingsError);
    }
    const QString path = prepared.value("targetsCsvPath").toString();
    const QString selectionError = csvSelectionError(prepared);
    if (!selectionError.isEmpty()) {
        return fail(selectionError);
    }
    if (!fallbackFilesValid(prepared)) {
        return fail(QStringLiteral("The list's fallback talkgroup or source-alias CSV is missing or invalid."));
    }
    char detail[512] = {};
    int count = 0;
    uint32_t first = 0;
    if (dsd_app_trunk_scan_validate_bundle(path.toUtf8().constData(), &count, &first, detail, sizeof detail)) {
        return fail(QString::fromUtf8(detail));
    }
    // One pass over the targets (gate r5f): an Airspy's range now, the DSP-rate warning once the arguments build (r5m).
    CsvTargetsOnce csv(path);
    const QString airspyError = csvAirspyError(prepared, csv);
    if (!airspyError.isEmpty()) {
        return fail(airspyError);
    }
    const QString runPath = materialize ? listCopyOf(list, path, listNumber) : path;
    QString error;
    SessionArgsFault fault;
    const auto args =
        session_args_scan_build_lists(prepared, QString::number(first / 1e6, 'f', 6),
                                      QStringList{runPath} + companionPaths, prefs, &error, tetraTargets, &fault);
    if (args.isEmpty()) {
        return withBuildFailure(fail(error), error, fault, prefs);
    }
    return {{"ok", true},           {"args", materialize ? args : QStringList()},
            {"error", QString()},   {"warnings", csvAnalogRateWarnings(prepared, csv, prefs, tetraTargets)},
            {"targetCount", count}, {"csvPath", runPath}};
}
} // namespace dsd_qt
