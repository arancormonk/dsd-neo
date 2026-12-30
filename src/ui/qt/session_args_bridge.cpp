// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The session plan maps letters in ASCII alone. Where a function here returns or measures mapped text, Qt maps the rest
   of Unicode, in the expression dsd_qt has: what becomes of half of a surrogate pair depends on whether another letter
   changes and on whether Qt maps a temporary, in place, or a named string, into a copy. */

#include "session_args_next.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLatin1Char>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/platform/env.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "app_receiver.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "ui_words.h"

namespace dsd_qt::next {

namespace {

QString
shown(const dsd_session::Message& message) {
    const QString source = QCoreApplication::translate("Session", dsd_session::message_source(message.id));
    return to_qstring(dsd_session::message_text(source.toUtf8().constData(), message.args));
}

QStringList
to_qstrings(const std::vector<dsd_session::Text>& texts) {
    QStringList out;
    std::transform(texts.begin(), texts.end(), std::back_inserter(out), to_qstring);
    return out;
}

// Built arguments, which can hold keys: the plan's own copy is erased.
QStringList
taken(std::vector<dsd_session::Text> args) {
    QStringList out = to_qstrings(args);
    dsd_session::erase_args(&args);
    return out;
}

std::vector<dsd_session::Text>
to_texts(const QStringList& texts) {
    std::vector<dsd_session::Text> out;
    std::transform(texts.cbegin(), texts.cend(), std::back_inserter(out), to_text);
    return out;
}

// The names by which two receivers are told apart, in the case they are compared in.
void
map_receiver_names(dsd_session::TunerInput* tuner) {
    const QString airspySerial = to_qstring(tuner->airspy.settings[0].text);
    const QString host = to_qstring(tuner->host);
    tuner->airspy.settings[0].text = to_text(airspySerial.toUpper());
    tuner->host = to_text(host.trimmed().toLower());
}

QString
identity(dsd_session::TunerInput tuner, const dsd_session::Text& filePath) {
    map_receiver_names(&tuner);
    return to_qstring(dsd_session::receiver_identity(tuner, filePath));
}

// A side file as the session opens it, so that "a/../b.csv" and "b.csv" are one; empty for none.
dsd_session::Text
opened_path(const dsd_session::Text& path) {
    return path.empty() ? path : to_text(QDir::cleanPath(QFileInfo(to_qstring(path)).absoluteFilePath()));
}

// A scan list as it is compared with another.
dsd_session::ScanListInput
join_input(const QVariantMap& list) {
    dsd_session::ScanListInput input = scan_list_input(list);
    map_receiver_names(&input.tuner);
    input.group_csv = opened_path(input.group_csv);
    input.source_csv = opened_path(input.source_csv);
    return input;
}

dsd_session::RadioInput
radio_input(const QVariant& settings) {
    return system_input({{QStringLiteral("radioSettings"), settings}}).radio;
}

dsd_session::AppReceiver
receiver_input(const AppReceiver& receiver) {
    dsd_session::AppReceiver out;
    out.kind = to_text(receiver.kind);
    out.rtl_serial = to_text(receiver.rtlSerial);
    out.host = to_text(receiver.host);
    out.port = receiver.port;
    out.airspy = system_input({{QStringLiteral("airspy"), receiver.airspy}}).tuner.airspy;
    out.damaged = receiver.damaged;
    return out;
}

// DSD_NEO_CONFIG as the session a start runs reads it, the way dsd_cli_check_start_profile_source() does.
std::string
start_config_path() {
    char path[DSD_ENV_PATH_MAX] = {};
    (void)dsd_env_copy_below(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", path, sizeof path);
    return path;
}

dsd_session::StartPrefs
prefs_input(const SessionArgPrefs& prefs) {
    dsd_session::StartPrefs out;
    out.gain_db = prefs.gainDb;
    out.ppm = prefs.ppm;
    out.bandwidth_khz = prefs.bandwidthKhz;
    out.bias_tee = prefs.biasTee;
    out.skip_encrypted = prefs.skipEncrypted;
    out.persist_lockouts = prefs.persistTgLockouts;
    out.auto_ppm = prefs.autoPpm;
    out.relaxed_crc = prefs.relaxedCrc;
    out.hangtime_sec = prefs.hangtimeSec;
    out.extra_args = to_text(prefs.extraArgs);
    out.squelch_default = to_text(prefs.squelchDefault);
    out.record_calls = prefs.recordCalls;
    out.record_unknown_only = prefs.recordUnknownOnly;
    out.analog_max_gap_ms = prefs.analogMaxGapMs;
    out.analog_preroll_ms = prefs.analogPrerollMs;
    out.recording_folder = to_text(prefs.recordingFolder);
    out.recording_unavailable = prefs.recordingUnavailable;
    out.iq_capture_path = to_text(prefs.iqCapturePath);
    out.iq_capture_max_mb = prefs.iqCaptureMaxMb;
    out.app_receiver = receiver_input(prefs.appReceiver);
    out.check_structure = prefs.checkStructure;
    out.desktop_window = prefs.desktopWindow;
    out.config_path = start_config_path();
    return out;
}

} // namespace

bool
app_receiver_rtl_serial_valid(const QString& serial) {
    return dsd_session::rtl_serial_valid(to_text(serial));
}

bool
app_receiver_airspy_serial_valid(const QString& serial) {
    return dsd_session::airspy_serial_valid(to_text(serial));
}

QString
app_receiver_endpoint_error(const QString& host, const QVariant& port) {
    dsd_session::PortInput number;
    number.valid = app_receiver_port_valid(port);
    return shown({dsd_session::endpoint_error(to_text(host), number), {}});
}

QString
app_receiver_airspy_value(const QString& key, const QVariant& value) {
    const QString text = key == QLatin1String("gain_mode") ? value.toString().trimmed().toLower() : value.toString();
    return to_qstring(dsd_session::airspy_value(to_text(key), to_text(text)));
}

QString
app_receiver_airspy_error(const QVariantMap& airspy) {
    return shown({dsd_session::airspy_error(system_input({{QStringLiteral("airspy"), airspy}}).tuner.airspy), {}});
}

QVariantMap
app_receiver_airspy_defaults() {
    const dsd_session::AirspyInput defaults = dsd_session::airspy_defaults();
    QVariantMap out;
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        if (defaults.settings[i].present) {
            out.insert(QString::fromLatin1(dsd_session::kAirspyKeys[i]), to_qstring(defaults.settings[i].text));
        }
    }
    return out;
}

bool
app_receiver_airspy_tunes(quint32 hz) {
    return dsd_session::airspy_tunes(hz);
}

QString
app_receiver_airspy_range_text(const QString& subject) {
    return shown({dsd_session::MessageId::AirspyRange, {to_text(subject)}});
}

QString
receiver_identity(const QVariantMap& system) {
    dsd_session::SystemInput input = system_input(system);
    return identity(std::move(input.tuner), input.file_path);
}

QString
receiver_identity(const QString& source, const QString& host, int port, const QString& airspySerial,
                  const QString& rtlSerial, const QString& filePath) {
    dsd_session::TunerInput tuner;
    tuner.source = to_text(source);
    tuner.host = to_text(host);
    tuner.port.number = port;
    tuner.airspy.settings[0].present = true;
    tuner.airspy.settings[0].text = to_text(airspySerial);
    tuner.rtl_serial = to_text(rtlSerial);
    return identity(std::move(tuner), to_text(filePath));
}

quint32
session_args_freq_hz(const QString& freqMhz) {
    return dsd_session::freq_hz(to_text(freqMhz));
}

int
session_args_dsp_bandwidth_khz(const QString& sourceType, int requestedKhz) {
    return dsd_session::dsp_bandwidth_khz(to_text(sourceType), requestedKhz);
}

bool
session_args_analog_width_fits(const QString& sourceType, int requestedKhz, int kind, int widthHz, QString* why) {
    dsd_session::Text reason;
    const bool fits = dsd_session::analog_width_fits(to_text(sourceType), requestedKhz, kind, widthHz, &reason);
    if (!fits && why != nullptr) {
        *why = to_qstring(reason);
    }
    return fits;
}

bool
session_args_am_fits_bandwidth(const QString& sourceType, int bandwidthKhz) {
    return dsd_session::am_fits_bandwidth(to_text(sourceType), bandwidthKhz);
}

QString
session_args_am_bandwidth_choices() {
    return to_qstring(dsd_session::am_bandwidth_choices());
}

bool
session_args_tetra_runs_on(const QString& sourceType, int bandwidthKhz) {
    return dsd_session::tetra_runs_on(to_text(sourceType), bandwidthKhz);
}

QString
session_args_tetra_rate_error(const QString& sourceType, int bandwidthKhz) {
    return session_args_tetra_runs_on(sourceType, bandwidthKhz)
               ? QString()
               : session_args_error_text(dsd_session::SessionArgsError::TetraRate);
}

bool
session_args_key_type_hex(const QString& type) {
    return dsd_session::key_type_hex(to_text(type));
}

QString
session_args_key_hex_normalize(const QString& value) {
    const QString digits = to_qstring(dsd_session::key_hex_digits(to_text(value)));
    return digits.toUpper();
}

QString
session_args_key_value_normalize(const QString& type, const QString& value) {
    return session_args_key_type_hex(type)
               ? session_args_key_hex_normalize(value)
               : to_qstring(dsd_session::key_value_normalize(to_text(type), to_text(value)));
}

bool
session_args_key_valid(const QString& type, const QString& value) {
    return dsd_session::key_valid(to_text(type), to_text(value));
}

QString
session_args_key_protocol_error(const QString& protocol, const QString& type, const QString& value) {
    // The rule counts the letters, and one can have an upper case of several.
    return shown({dsd_session::key_protocol_error(to_text(protocol), to_text(type), to_text(value.toUpper())), {}});
}

bool
session_args_profile_compatible(const QVariantMap& system) {
    return dsd_session::profile_compatible(system_input(system));
}

int
decode_mode_for_flag(const QString& flag) {
    return dsd_session::decode_mode_for_flag(to_text(flag));
}

bool
app_squelch_default_valid(const QString& setting) {
    return dsd_session::squelch_default_valid(to_text(setting));
}

bool
radio_squelch_valid(const QString& text) {
    return dsd_session::squelch_valid(to_text(text));
}

bool
radio_settings_valid(const QVariant& value) {
    // A start takes a QVariantHash with a decode flag for a map (session_input_qt.cpp); this never did.
    return !value.isValid()
           || (value.typeId() == QMetaType::QVariantMap && dsd_session::radio_settings_valid(radio_input(value)));
}

void
radio_settings_append(QStringList& args, const QVariantMap& settings) {
    args.append(to_qstrings(dsd_session::radio_settings_args(radio_input(settings))));
}

bool
is_iq_capture_name(const QString& path) {
    return dsd_session::iq_capture_name(to_text(path));
}

bool
session_args_extra_safe(const QString& tokens) {
    return dsd_session::extra_safe(to_text(tokens));
}

bool
session_args_scan_extra_safe(const QString& tokens) {
    return dsd_session::scan_extra_safe(to_text(tokens));
}

bool
session_args_extra_incomplete(const QString& tokens) {
    return dsd_session::extra_incomplete(to_text(tokens));
}

dsd_session::SessionArgsError
session_args_recording_extra_error(const QString& tokens, bool recordCalls, bool noStorage) {
    return dsd_session::recording_extra_error(to_text(tokens), recordCalls, noStorage);
}

dsd_session::SessionArgsError
session_args_window_extra_error(const QString& tokens) {
    return dsd_session::window_extra_error(to_text(tokens));
}

dsd_session::SessionArgsError
session_args_capture_extra_error(const QString& tokens) {
    return dsd_session::capture_extra_error(to_text(tokens));
}

bool
session_args_extra_sets_pause_hold(const QString& tokens) {
    return dsd_session::extra_sets_pause_hold(to_text(tokens));
}

bool
session_args_extra_sets_preroll(const QString& tokens) {
    return dsd_session::extra_sets_preroll(to_text(tokens));
}

QString
session_args_scan_extras(const QString& extraArgs) {
    return to_qstring(dsd_session::scan_extras(to_text(extraArgs)));
}

QVariantMap
session_args_receiver_option_conflict(const QVariantMap& system, const QString& kind, const SessionArgPrefs& prefs) {
    using dsd_session::MessageId;
    const MessageId conflict =
        dsd_session::receiver_option_conflict(system_input(system), to_text(kind), to_text(prefs.extraArgs));
    if (conflict == MessageId::None) {
        return {};
    }
    const char* field = conflict == MessageId::ReceiverChosenDecode   ? "decodeFlag"
                        : conflict == MessageId::ReceiverChosenExtras ? "extraArgs"
                                                                      : "appExtraArgs";
    return {{QStringLiteral("field"), QString::fromLatin1(field)}, {QStringLiteral("message"), shown({conflict, {}})}};
}

dsd_session::SessionArgsError
override_field_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    return dsd_session::app_receiver_options_error(system_input(system), to_text(prefs.extraArgs));
}

QString
session_args_capture_route_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    dsd_session::SystemInput input = system_input(system);
    (void)dsd_session::apply_app_receiver(&input.tuner, receiver_input(prefs.appReceiver));
    return shown({dsd_session::capture_route_error(input, to_text(prefs.extraArgs)), {}});
}

QStringList
session_args_recording_decode_flags() {
    return to_qstrings(dsd_session::capture_decode_flags());
}

int
session_args_effective_bandwidth_khz(const QString& decodeFlag, const QString& sourceType, int systemKhz,
                                     int prefsKhz) {
    return dsd_session::effective_bandwidth_khz(to_text(decodeFlag), to_text(sourceType), systemKhz, prefsKhz);
}

QStringList
session_args_build(const QVariantMap& system, const SessionArgPrefs& prefs, dsd_session::SessionArgsError* error,
                   QString* message, SessionArgsFault* fault) {
    using dsd_session::SessionArgsError;
    dsd_session::StartArgs built = dsd_session::build_start(system_input(system), prefs_input(prefs));
    const dsd_session::Refusal& refusal = built.refusal;
    if (error != nullptr) {
        *error = refusal.error;
    }
    // The other two are left alone when there is nothing to say there.
    if (message != nullptr && refusal.message.id != dsd_session::MessageId::None) {
        *message = shown(refusal.message);
    }
    if (fault != nullptr
        && (refusal.error == SessionArgsError::ExtraStructure || refusal.error == SessionArgsError::ProfileArguments)) {
        *fault = {built.fault.field, to_qstring(built.fault.detail)};
    }
    return taken(std::move(built.args));
}

dsd_session::SessionArgsError
session_args_preflight_error(const QVariantMap& map, const SessionArgPrefs& prefs, QString* message) {
    const dsd_session::Refusal refusal = dsd_session::preflight(system_input(map), prefs_input(prefs));
    if (message != nullptr && refusal.message.id != dsd_session::MessageId::None) {
        *message = shown(refusal.message);
    }
    return refusal.error;
}

QString
session_args_saved_row_error(const QVariantMap& system, const SessionArgPrefs& prefs) {
    return shown(dsd_session::saved_row_error(system_input(system), prefs_input(prefs)));
}

QString
session_args_error_owner(dsd_session::SessionArgsError error, const QVariantMap& system, const SessionArgPrefs& prefs) {
    return QString::fromLatin1(dsd_session::refusal_owner(error, system_input(system), prefs_input(prefs)));
}

QString
session_args_field_name(dsd_session::SessionArgsField field) {
    return QString::fromLatin1(dsd_session::field_name(field));
}

QString
session_args_structure_text(const SessionArgsFault& fault, const QString& name, bool instruction) {
    const dsd_session::ArgvFault found{fault.field, to_text(fault.detail)};
    const QString text = shown(dsd_session::structure_message(found, to_text(name)));
    const bool computer = computer_words_flag().load();
    return instruction ? text + QLatin1Char(' ') + shown({dsd_session::structure_advice(found, computer), {}}) : text;
}

bool
session_args_argv_sound(const QStringList& args) {
    std::vector<dsd_session::Text> given = to_texts(args);
    const bool sound = dsd_session::argv_sound(given, start_config_path());
    dsd_session::erase_args(&given);
    return sound;
}

QByteArray
session_args_dmr_channels_csv(const QVariantMap& system) {
    std::vector<dsd_session::DmrChannel> channels;
    for (const QVariant& row : SavedSystemsModel::validDmrChannels(system.value("dmrChannels"))) {
        const QVariantMap entry = row.toMap();
        channels.push_back({entry.value("lpcn").toInt(), entry.value("hz").toLongLong()});
    }
    return QByteArray::fromStdString(dsd_session::dmr_channels_csv(channels));
}

dsd_session::SessionArgsError
session_args_airspy_ranges_error(const QVariantList& ranges, QString* message) {
    const dsd_session::Message error =
        dsd_session::airspy_ranges_error(system_input({{QStringLiteral("searchRanges"), ranges}}).search_ranges);
    if (error.id == dsd_session::MessageId::None) {
        return dsd_session::SessionArgsError::None;
    }
    if (message != nullptr) {
        *message = shown(error);
    }
    return dsd_session::SessionArgsError::AirspyFrequency;
}

QString
session_args_search_resume_error(const QVariantList& ranges, const QVariantMap& runningSource) {
    QString message;
    if (runningSource.value("sourceType").toString() == QLatin1String("airspy")) {
        (void)session_args_airspy_ranges_error(ranges, &message);
    }
    return message;
}

bool
session_args_app_receiver_overridden(const QVariantMap& map) {
    return map.value("appReceiver").toBool();
}

bool
session_args_app_receiver_applies(const QVariantMap& map, const AppReceiver& receiver) {
    return dsd_session::app_receiver_applies(to_text(map.value("sourceType").toString()), receiver_input(receiver));
}

QVariantMap
session_args_apply_app_receiver(const QVariantMap& map, const AppReceiver& receiver) {
    dsd_session::TunerInput tuner = system_input(map).tuner;
    if (!dsd_session::apply_app_receiver(&tuner, receiver_input(receiver))) {
        return map;
    }
    QVariantMap out = map;
    out.insert(QStringLiteral("sourceType"), to_qstring(tuner.source));
    out.insert(QStringLiteral("rtlSerial"), to_qstring(tuner.rtl_serial));
    out.insert(QStringLiteral("host"), to_qstring(tuner.host));
    out.insert(QStringLiteral("port"), tuner.port.number);
    // As they are stored: the plan keeps only the settings it knows.
    out.insert(QStringLiteral("airspy"), tuner.source == u"airspy" ? receiver.airspy : QVariantMap());
    out.insert(QStringLiteral("ppm"), to_qstring(tuner.ppm));
    out.insert(QStringLiteral("biasTee"), tuner.bias_tee.number.value);
    out.insert(QStringLiteral("appReceiver"), tuner.app_receiver);
    return out;
}

QVariantMap
session_args_receiver_of_map(const QVariantMap& map) {
    const dsd_session::OpenedReceiver opened = dsd_session::opened_receiver(system_input(map));
    QVariantMap receiver{
        {QStringLiteral("kind"), to_qstring(opened.source)},
        {QStringLiteral("rtlSerial"), opened.source == u"usb" ? to_qstring(opened.serial) : QString()},
        {QStringLiteral("host"), to_qstring(opened.host)},
        {QStringLiteral("port"), opened.port},
        {QStringLiteral("airspy"), opened.source == u"airspy" ? map.value("airspy").toMap() : QVariantMap()}};
    if (opened.file_path.present) {
        receiver.insert(QStringLiteral("filePath"), to_qstring(opened.file_path.text));
    }
    return receiver;
}

QVariantMap
session_args_start_receiver(const QVariantMap& target, const SessionArgPrefs& prefs) {
    dsd_session::SystemInput input = system_input(target);
    (void)dsd_session::apply_app_receiver(&input.tuner, receiver_input(prefs.appReceiver));
    const dsd_session::OpenedReceiver opened = dsd_session::opened_receiver(input);
    QVariantMap start{{QStringLiteral("kind"), to_qstring(opened.source)},
                      {QStringLiteral("serial"), to_qstring(opened.serial)}};
    if (opened.file_path.present) {
        start.insert(QStringLiteral("filePath"), to_qstring(opened.file_path.text));
    }
    return start;
}

QStringList
session_args_scan_build(const QVariantMap& list, const QString& firstFreqMhz, const QString& csvPath,
                        const SessionArgPrefs& prefs, QString* error) {
    return next::session_args_scan_build_lists(list, firstFreqMhz, {csvPath}, prefs, error);
}

QStringList
session_args_scan_build_lists(const QVariantMap& list, const QString& firstFreqMhz, const QStringList& csvPaths,
                              const SessionArgPrefs& prefs, QString* error, bool tetraTargets,
                              SessionArgsFault* fault) {
    dsd_session::ScanTargets targets;
    targets.csv_paths = to_texts(csvPaths);
    targets.first_freq_mhz = to_text(firstFreqMhz);
    targets.tetra = tetraTargets;
    dsd_session::ScanArgs built = dsd_session::build_scan(scan_list_input(list), targets, prefs_input(prefs));
    const SessionArgsFault found{built.fault.field, to_qstring(built.fault.detail)};
    const bool faulty = found.field != dsd_session::SessionArgsField::None;
    if (error != nullptr) {
        *error = faulty ? next::session_args_structure_text(found, QString(), true) : shown(built.refusal);
    }
    if (faulty && fault != nullptr) {
        *fault = found;
    }
    return taken(std::move(built.args));
}

QString
session_args_scan_extras_error(const SessionArgPrefs& prefs) {
    return session_args_error_text(dsd_session::scan_extras_error(prefs_input(prefs)));
}

dsd_session::SessionArgsError
session_args_scan_preflight_error(const QVariantMap& list, const SessionArgPrefs& prefs) {
    return dsd_session::scan_receiver_error(scan_list_input(list).tuner, prefs_input(prefs));
}

int
session_args_scan_list_bandwidth_khz(const QVariantMap& list, bool tetraTargets, int prefsKhz) {
    return dsd_session::scan_bandwidth_khz(scan_list_input(list).tuner, tetraTargets, prefsKhz);
}

QString
session_args_scan_list_rate_error(const QVariantMap& list, bool tetraTargets, int prefsKhz) {
    return shown({dsd_session::scan_rate_error(scan_list_input(list).tuner, tetraTargets, prefsKhz), {}});
}

QString
session_args_scan_join_conflict(const QVariantMap& primary, const QVariantMap& other, const SessionArgPrefs& prefs,
                                bool tetraTargets) {
    static_assert(dsd_session::kDefaultScanDwellMs == SessionArgsScanDwellDefaultMs, "the window's default dwell");
    static_assert(dsd_session::kDefaultScanHoldMs == SessionArgsScanHoldDefaultMs, "the window's default hold");
    return shown(
        {dsd_session::scan_join_conflict(join_input(primary), join_input(other), tetraTargets, prefs_input(prefs)),
         {}});
}

bool
session_args_scan_hold_id_valid(const QString& targetId) {
    return dsd_session::scan_hold_id_valid(to_text(targetId));
}

QStringList
session_args_with_scan_hold(const QStringList& args, const QString& targetId) {
    return taken(dsd_session::with_scan_hold(to_texts(args), to_text(targetId)));
}

QString
session_args_error_text(dsd_session::SessionArgsError error) {
    return shown(dsd_session::error_message(error));
}

QString
session_args_error_code(dsd_session::SessionArgsError error) {
    return QString::fromLatin1(dsd_session::error_code(error));
}

QString
am_bandwidth_error(const QString& sourceType, int systemKhz, int prefsKhz) {
    return session_args_error_text(dsd_session::am_bandwidth_error(to_text(sourceType), systemKhz, prefsKhz));
}

QString
tetra_rate_error(const QString& decodeFlag, const QString& sourceType, int systemKhz, int prefsKhz) {
    return session_args_error_text(
        dsd_session::tetra_rate_error(to_text(decodeFlag), to_text(sourceType), systemKhz, prefsKhz));
}

QString
key_error(const QString& type, const QString& value, const QString& csvPath, int force, const QString& protocol) {
    const QString rule = session_args_key_protocol_error(protocol, type, value);
    return rule.isEmpty() ? session_args_error_text(dsd_session::key_fields_error(system_input({
                                {QStringLiteral("encKeyType"), type},
                                {QStringLiteral("encKeyValue"), value},
                                {QStringLiteral("keyCsvPath"), csvPath},
                                {QStringLiteral("encForceKey"), force},
                            })))
                          : rule;
}

QVariantMap
preflight_error(const QVariantMap& input, const SessionArgPrefs& prefs) {
    const dsd_session::SystemInput system = system_input(input);
    const dsd_session::StartPrefs app = prefs_input(prefs);
    const dsd_session::Refusal refusal = dsd_session::preflight(system, app);
    if (refusal.error == dsd_session::SessionArgsError::None) {
        return {};
    }
    QVariantMap out{
        {QStringLiteral("code"), session_args_error_code(refusal.error)},
        {QStringLiteral("category"), QString::fromLatin1(dsd_session::refusal_owner(refusal.error, system, app))},
        {QStringLiteral("message"), shown(dsd_session::refusal_message(refusal))}};
    if (refusal.error == dsd_session::SessionArgsError::AmBandwidth) {
        out.insert(QStringLiteral("bandwidthChoices"), session_args_am_bandwidth_choices());
    }
    return out;
}

QVariantMap
verdict(dsd_session::SessionArgsError error, const QVariantMap& input, const SessionArgPrefs& prefs,
        const QString& profileError, const SessionArgsFault& fault) {
    using dsd_session::SessionArgsError;
    QVariantMap result{{QStringLiteral("ok"), error == SessionArgsError::None},
                       {QStringLiteral("error"), session_args_error_code(error)}};
    if (error == SessionArgsError::ExtraStructure) {
        const QString name = input.value("name").toString();
        const bool extras = fault.field == dsd_session::SessionArgsField::AppExtras;
        result.insert(QStringLiteral("errorText"), next::session_args_structure_text(fault, name, true));
        result.insert(QStringLiteral("category"), QString::fromLatin1(extras ? "appExtras" : "item"));
        result.insert(QStringLiteral("field"), session_args_field_name(fault.field));
        result.insert(QStringLiteral("shortText"), next::session_args_structure_text(fault, name, false));
        result.insert(QStringLiteral("code"), session_args_error_code(error));
        result.insert(QStringLiteral("detail"), fault.detail);
        return result;
    }
    // The preflight's closer sentence, when it refuses the start for the same reason.
    const dsd_session::SystemInput system = system_input(input);
    const dsd_session::StartPrefs app = prefs_input(prefs);
    dsd_session::Refusal refusal = dsd_session::preflight(system, app);
    if (refusal.error != error) {
        refusal = {error, {}};
    }
    result.insert(QStringLiteral("errorText"), shown(dsd_session::refusal_message(refusal)));
    result.insert(QStringLiteral("category"), QString::fromLatin1(dsd_session::refusal_owner(error, system, app)));
    if (error == SessionArgsError::AmBandwidth) {
        result.insert(QStringLiteral("bandwidthChoices"), session_args_am_bandwidth_choices());
    }
    const bool profile = error == SessionArgsError::ProfileProtocol || error == SessionArgsError::ProfileArguments;
    const QString profile_text = profile ? session_args_error_text(error) : profileError;
    if (error != SessionArgsError::None && !profile_text.isEmpty()) {
        result.insert(QStringLiteral("profileError"), profile_text);
    }
    return result;
}

} // namespace dsd_qt::next
