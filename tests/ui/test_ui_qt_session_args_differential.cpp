// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds the session plan's rules, as session_args_bridge.cpp gives them to the window, to the ones a start uses.
 *
 * Each input goes to a function of dsd_qt and to its namesake in dsd_qt::next, and the whole results are compared.
 * Nothing here says what a result should be, except which refusal each known faulty start is there for. First come the
 * cases a rule is known to turn on, then every UTF-16 code unit, then random ones. session_args_cases.h has the inputs.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/analog_channel.h>

#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "app_receiver.h"
#include "app_squelch_default.h"
#include "decode_mode_flag.h"
#include "decryption_profile_provider.h"
#include "iq_capture_name.h"
#include "radio_settings.h"
#include "session_args.h"
#include "session_args_cases.h"
#include "session_args_next.h"
#include "session_input_qt.h"
#include "site_groups.h"
#include "ui_words.h"

namespace {

namespace live = dsd_qt;
namespace next = dsd_qt::next;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;
using dsd_session::SessionArgsField;

/* What is being compared, for a failure. */
QString g_subject;
/* The start that is being compared, if one is: written out only for a failure. */
const StartCase* g_start = nullptr;
/* The answers each yes or no rule has given: 1 for yes, 2 for no. */
std::map<std::string, int> g_answers;
/* Every sentence a rule has given. The table of the refusals' own sentences is no rule. */
QSet<QString> g_sentences;

/* @p text with each character that does not print as its number. */
QString
printable(const QString& text) {
    QString out;
    for (const QChar c : text) {
        out += c.unicode() >= 0x20 && c.unicode() < 0x7F
                   ? QString(c)
                   : QStringLiteral("<%1>").arg(static_cast<int>(c.unicode()), 4, 16, QLatin1Char('0'));
    }
    return out;
}

QString
written_out(const StartCase& start) {
    QString out;
    QDebug(&out) << start.system << "/ app's" << start.prefs.extraArgs << "/ receiver" << start.prefs.appReceiver.kind
                 << start.prefs.appReceiver.damaged << "/ desktop" << start.prefs.desktopWindow;
    return QStringLiteral(" / start ") + out;
}

void
expect(bool condition, int line) {
    if (!condition) {
        g_subject += g_start != nullptr ? written_out(*g_start) : QString();
        DSD_FPRINTF(stderr, "session rules differ at line %d: %s\n", line, printable(g_subject).toLatin1().constData());
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

void
same_answer(const char* rule, bool current, bool candidate) {
    if (current != candidate) {
        g_subject += QStringLiteral(" / ") + QLatin1String(rule);
    }
    check(current == candidate);
    g_answers[rule] |= current ? 1 : 2;
}

void
same_sentence(const QString& current, const QString& candidate) {
    check(current == candidate);
    if (!current.isEmpty()) {
        g_sentences.insert(current);
    }
}

void
same_refusal(SessionArgsError current, SessionArgsError candidate) {
    check(current == candidate);
    same_sentence(live::session_args_error_text(current), next::session_args_error_text(candidate));
}

void
same_map(const QVariantMap& current, const QVariantMap& candidate) {
    check(current.keys() == candidate.keys());
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        const QVariant other = candidate.value(it.key());
        check(it->typeId() == other.typeId() && *it == other);
        /* Two numbers of different types are equal: the types inside count too. */
        if (it->typeId() == QMetaType::QVariantMap) {
            same_map(it->toMap(), other.toMap());
        }
    }
}

/* ---- One input for each rule that takes it ---- */

void
compare_serials(const QString& serial) {
    g_subject = QStringLiteral("serial ") + serial;
    same_answer("RTL serial", live::app_receiver_rtl_serial_valid(serial), next::app_receiver_rtl_serial_valid(serial));
    same_answer("Airspy serial", live::app_receiver_airspy_serial_valid(serial),
                next::app_receiver_airspy_serial_valid(serial));
}

void
compare_endpoint(const QString& host, const QVariant& port) {
    g_subject = QStringLiteral("endpoint ") + host + QLatin1Char(' ') + port.toString();
    same_sentence(live::app_receiver_endpoint_error(host, port), next::app_receiver_endpoint_error(host, port));
}

void
compare_airspy(const QVariantMap& airspy) {
    g_subject = QStringLiteral("Airspy");
    for (auto it = airspy.cbegin(); it != airspy.cend(); ++it) {
        g_subject += QLatin1Char(' ') + it.key() + QLatin1Char('=') + it.value().toString();
        check(live::app_receiver_airspy_value(it.key(), it.value())
              == next::app_receiver_airspy_value(it.key(), it.value()));
    }
    same_sentence(live::app_receiver_airspy_error(airspy), next::app_receiver_airspy_error(airspy));
}

void
compare_identity(const QVariantMap& system) {
    const QString source = system.value("sourceType").toString();
    const QString host = system.value("host").toString();
    const QString serial = system.value("airspy").toMap().value("serial").toString();
    const QString rtl_serial = system.value("rtlSerial").toString();
    const QString file = system.value("filePath").toString();
    g_subject = QStringList{"receiver", source, host, serial, rtl_serial, file}.join(QLatin1Char(' '));
    check(live::receiver_identity(system) == next::receiver_identity(system));
    check(live::receiver_identity(source, host, 1234, serial, rtl_serial, file)
          == next::receiver_identity(source, host, 1234, serial, rtl_serial, file));
    /* The rule itself, which the bridge hands mapped text: a serial and a host that are valid need none of Qt's mapping. */
    if (live::app_receiver_airspy_serial_valid(serial) && live::app_receiver_endpoint_error(host, 1).isEmpty()) {
        check(
            live::receiver_identity(system)
            == live::to_qstring(dsd_session::receiver_identity(live::system_input(system).tuner, live::to_text(file))));
    }
}

void
compare_frequency(const QString& mhz) {
    g_subject = QStringLiteral("frequency ") + mhz;
    const quint32 hz = live::session_args_freq_hz(mhz);
    check(hz == next::session_args_freq_hz(mhz));
    same_answer("frequency", hz != 0U, next::session_args_freq_hz(mhz) != 0U);
}

void
compare_tuning(quint32 hz) {
    g_subject = QString::number(hz);
    same_answer("Airspy tunes", live::app_receiver_airspy_tunes(hz), next::app_receiver_airspy_tunes(hz));
}

void
compare_bandwidth(const QString& source, int khz) {
    g_subject = QStringLiteral("bandwidth ") + source + QLatin1Char(' ') + QString::number(khz);
    check(live::session_args_dsp_bandwidth_khz(source, khz) == next::session_args_dsp_bandwidth_khz(source, khz));
    same_answer("AM width", live::session_args_am_fits_bandwidth(source, khz),
                next::session_args_am_fits_bandwidth(source, khz));
    same_answer("TETRA rate", live::session_args_tetra_runs_on(source, khz),
                next::session_args_tetra_runs_on(source, khz));
    same_sentence(live::session_args_tetra_rate_error(source, khz), next::session_args_tetra_rate_error(source, khz));
}

void
compare_width(const QString& source, int khz, int kind, int width_hz) {
    g_subject = QStringLiteral("width %1 %2 kHz, kind %3, %4 Hz").arg(source).arg(khz).arg(kind).arg(width_hz);
    /* Left alone when the width fits. */
    QString why = QStringLiteral("before");
    QString next_why = why;
    same_answer("width", live::session_args_analog_width_fits(source, khz, kind, width_hz, &why),
                next::session_args_analog_width_fits(source, khz, kind, width_hz, &next_why));
    check(why == next_why);
    check(live::session_args_analog_width_fits(source, khz, kind, width_hz, nullptr)
          == next::session_args_analog_width_fits(source, khz, kind, width_hz, nullptr));
}

void
compare_key(const QString& type, const QString& value) {
    g_subject = QStringLiteral("key ") + type + QLatin1Char(' ') + value;
    check(live::session_args_key_hex_normalize(value) == next::session_args_key_hex_normalize(value));
    check(live::session_args_key_value_normalize(type, value) == next::session_args_key_value_normalize(type, value));
    same_answer("hexadecimal key", live::session_args_key_type_hex(type), next::session_args_key_type_hex(type));
    same_answer("key", live::session_args_key_valid(type, value), next::session_args_key_valid(type, value));
    /* The rule itself, which the bridge maps with Qt: the digits a key that is taken is written with. */
    if (live::session_args_key_valid(type, value)) {
        check(live::session_args_key_value_normalize(type, value)
              == live::to_qstring(dsd_session::key_value_normalize(live::to_text(type), live::to_text(value))));
    }
}

void
compare_key_protocol(const QString& protocol, const QString& type, const QString& value) {
    g_subject = QStringList{"key", protocol, type, value}.join(QLatin1Char(' '));
    const QString error = live::session_args_key_protocol_error(protocol, type, value);
    same_sentence(error, next::session_args_key_protocol_error(protocol, type, value));
    /* The rule itself, which the bridge hands the key in upper case. */
    if (live::session_args_key_valid(type, value)) {
        const MessageId id =
            dsd_session::key_protocol_error(live::to_text(protocol), live::to_text(type), live::to_text(value));
        check(error == QString::fromUtf8(dsd_session::message_source(id)));
    }
}

void
compare_profile(const QVariantMap& system) {
    g_subject = QStringLiteral("profile ") + system.value("decryptionProtocol").toString() + QLatin1Char(' ')
                + system.value("decodeFlag").toString();
    same_answer("profile", live::session_args_profile_compatible(system),
                next::session_args_profile_compatible(system));
}

void
compare_flag(const QString& flag) {
    g_subject = QStringLiteral("decode flag ") + flag;
    check(live::decode_mode_for_flag(flag) == next::decode_mode_for_flag(flag));
}

void
compare_squelch(const QString& setting) {
    g_subject = QStringLiteral("squelch ") + setting;
    same_answer("default squelch", live::app_squelch_default_valid(setting), next::app_squelch_default_valid(setting));
    same_answer("squelch", live::radio_squelch_valid(setting), next::radio_squelch_valid(setting));
}

void
compare_radio(const QVariant& settings) {
    const QVariantMap map = settings.toMap();
    g_subject = QStringLiteral("radio settings of type ") + QLatin1String(settings.typeName());
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        g_subject += QLatin1Char(' ') + it.key() + QLatin1Char('=') + it.value().toString();
    }
    QStringList args{"before"};
    QStringList next_args = args;
    live::radio_settings_append(args, map);
    next::radio_settings_append(next_args, map);
    check(args == next_args);
    same_answer("radio settings", live::radio_settings_valid(settings), next::radio_settings_valid(settings));
}

void
compare_file_name(const QString& path) {
    g_subject = QStringLiteral("file ") + path;
    same_answer("capture", live::is_iq_capture_name(path), next::is_iq_capture_name(path));
}

void
compare_options(const QString& options) {
    g_subject = QStringLiteral("options ") + options;
    same_answer("safe", live::session_args_extra_safe(options), next::session_args_extra_safe(options));
    same_answer("safe in a scan", live::session_args_scan_extra_safe(options),
                next::session_args_scan_extra_safe(options));
    same_answer("incomplete", live::session_args_extra_incomplete(options),
                next::session_args_extra_incomplete(options));
    for (const bool record : {false, true}) {
        for (const bool no_storage : {false, true}) {
            same_refusal(live::session_args_recording_extra_error(options, record, no_storage),
                         next::session_args_recording_extra_error(options, record, no_storage));
        }
    }
    same_refusal(live::session_args_window_extra_error(options), next::session_args_window_extra_error(options));
    same_refusal(live::session_args_capture_extra_error(options), next::session_args_capture_extra_error(options));
    same_answer("pause", live::session_args_extra_sets_pause_hold(options),
                next::session_args_extra_sets_pause_hold(options));
    same_answer("pre-roll", live::session_args_extra_sets_preroll(options),
                next::session_args_extra_sets_preroll(options));
    check(live::session_args_scan_extras(options) == next::session_args_scan_extras(options));
}

/* override_field_error() is private to session_args.cpp. The preflight of a start that the app receiver replaced asks
   it before anything else. */
SessionArgsError
live_override_field_error(QVariantMap system, const live::SessionArgPrefs& prefs) {
    system.insert("appReceiver", true);
    const SessionArgsError error = live::session_args_preflight_error(system, prefs);
    return error >= SessionArgsError::ReceiverOptionDecode && error <= SessionArgsError::ReceiverArgsAppExtras
               ? error
               : SessionArgsError::None;
}

void
compare_typed_fields(const QVariantMap& system, const QString& app_extras) {
    g_subject = QStringList{"decode flag", system.value("decodeFlag").toString(),
                            "/ options",   system.value("extraArgs").toString(),
                            "/ app's",     app_extras}
                    .join(QLatin1Char(' '));
    live::SessionArgPrefs prefs;
    prefs.extraArgs = app_extras;
    for (const char* kind : {"usb", "rtltcp", "airspy"}) {
        const QVariantMap conflict = live::session_args_receiver_option_conflict(system, kind, prefs);
        const QVariantMap next_conflict = next::session_args_receiver_option_conflict(system, kind, prefs);
        same_map(conflict, next_conflict);
        same_sentence(conflict.value("message").toString(), next_conflict.value("message").toString());
    }
    same_refusal(live_override_field_error(system, prefs), next::override_field_error(system, prefs));
}

void
compare_typed_fields(const QString& decode_flag, const QString& extras, const QString& app_extras) {
    compare_typed_fields({{"decodeFlag", decode_flag}, {"extraArgs", extras}}, app_extras);
}

void
compare_capture_route(const QVariantMap& system, const live::SessionArgPrefs& prefs) {
    g_subject = QStringList{"capture",
                            system.value("sourceType").toString(),
                            system.value("decodeFlag").toString(),
                            system.value("extraArgs").toString(),
                            "/ app's",
                            prefs.extraArgs,
                            "/ receiver",
                            prefs.appReceiver.kind}
                    .join(QLatin1Char(' '));
    same_sentence(live::session_args_capture_route_error(system, prefs),
                  next::session_args_capture_route_error(system, prefs));
}

void
compare_rates(const live::SessionArgsBuilder& builder, int app_khz, const QString& flag, const QString& source,
              int system_khz) {
    g_subject =
        QStringLiteral("bandwidth %1 %2 kHz, the app's %3 kHz, ").arg(source).arg(system_khz).arg(app_khz) + flag;
    const int effective = next::session_args_effective_bandwidth_khz(flag, source, system_khz, app_khz);
    check(live::session_args_effective_bandwidth_khz(flag, source, system_khz, app_khz) == effective);
    check(builder.effectiveBandwidthKhz(flag, source, system_khz) == effective);
    same_sentence(builder.tetraRateError(flag, source, system_khz),
                  next::tetra_rate_error(flag, source, system_khz, app_khz));
    same_sentence(builder.amBandwidthError(source, system_khz), next::am_bandwidth_error(source, system_khz, app_khz));
}

/* What a build or a preflight answers, over what the caller had there before. */
struct Answer {
    QStringList args;
    SessionArgsError error = SessionArgsError::Ppm;
    QString message = QStringLiteral("before");
    live::SessionArgsFault fault = {SessionArgsField::DecodeFlag, QStringLiteral("before")};
};

void
same_structure_text(const live::SessionArgsFault& fault, const QString& name) {
    const QString text = live::session_args_structure_text(fault, name, false);
    const QString whole = live::session_args_structure_text(fault, name, true);
    same_sentence(text, next::session_args_structure_text(fault, name, false));
    check(whole == next::session_args_structure_text(fault, name, true));
    /* The advice after it is a sentence of its own. */
    g_sentences.insert(whole.mid(text.size() + 1));
}

void
same_owner(SessionArgsError error, const StartCase& start) {
    check(live::session_args_error_owner(error, start.system, start.prefs)
          == next::session_args_error_owner(error, start.system, start.prefs));
}

/* The build and the preflight of @p start; the build's answer. */
Answer
compare_build(const StartCase& start) {
    g_subject = QStringLiteral("build");
    g_start = &start;
    Answer current;
    Answer candidate;
    current.args =
        live::session_args_build(start.system, start.prefs, &current.error, &current.message, &current.fault);
    candidate.args =
        next::session_args_build(start.system, start.prefs, &candidate.error, &candidate.message, &candidate.fault);
    same_refusal(current.error, candidate.error);
    check(current.args == candidate.args);
    check(current.message == candidate.message);
    check(current.fault.field == candidate.fault.field && current.fault.detail == candidate.fault.detail);
    if (current.message != QLatin1String("before")) {
        g_sentences.insert(current.message);
    }

    g_subject = QStringLiteral("preflight");
    Answer asked;
    Answer next_asked;
    asked.error = live::session_args_preflight_error(start.system, start.prefs, &asked.message);
    next_asked.error = next::session_args_preflight_error(start.system, start.prefs, &next_asked.message);
    same_refusal(asked.error, next_asked.error);
    check(asked.message == next_asked.message);
    same_owner(current.error, start);
    same_owner(asked.error, start);
    g_start = nullptr;
    return current;
}

/* The plan's own receiver in the place of the system's or the scan list's, field by field: the bridge writes only some of them. */
void
compare_applied(const StartCase& start) {
    const live::AppReceiver& receiver = start.prefs.appReceiver;
    dsd_session::AppReceiver plan;
    plan.kind = live::to_text(receiver.kind);
    plan.rtl_serial = live::to_text(receiver.rtlSerial);
    plan.host = live::to_text(receiver.host);
    plan.port = receiver.port;
    plan.airspy = live::system_input({{"airspy", receiver.airspy}}).tuner.airspy;
    plan.damaged = receiver.damaged;
    dsd_session::ScanListInput list = live::scan_list_input(start.system);
    const dsd_session::TunerInput& tuner = list.tuner;
    (void)dsd_session::apply_app_receiver(&list, plan);
    const dsd_session::ScanListInput current_list =
        live::scan_list_input(live::session_args_apply_app_receiver(start.system, receiver));
    const dsd_session::TunerInput& current = current_list.tuner;
    check(current_list.bias_text == list.bias_text);
    check(current.source == tuner.source && current.source_is_text == tuner.source_is_text);
    check(current.host == tuner.host && current.rtl_serial == tuner.rtl_serial && current.ppm == tuner.ppm);
    check(current.port.valid == tuner.port.valid && current.port.number == tuner.port.number);
    check(current.bias_tee.is_bool == tuner.bias_tee.is_bool && current.bias_tee.on == tuner.bias_tee.on);
    check(current.bias_tee.number.valid == tuner.bias_tee.number.valid);
    check(current.bias_tee.number.value == tuner.bias_tee.number.value);
    check(current.gain_db.valid == tuner.gain_db.valid && current.gain_db.value == tuner.gain_db.value);
    check(current.bandwidth_khz.valid == tuner.bandwidth_khz.valid);
    check(current.bandwidth_khz.value == tuner.bandwidth_khz.value);
    check(current.freq_mhz == tuner.freq_mhz);
    check(current.app_receiver == tuner.app_receiver);
    check(current.airspy.serial_is_text == tuner.airspy.serial_is_text);
    check(current.airspy.gain_mode == tuner.airspy.gain_mode);
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        check(current.airspy.settings[i].present == tuner.airspy.settings[i].present);
        check(current.airspy.settings[i].text == tuner.airspy.settings[i].text);
    }
}

/* The same, and everything else there is to ask of a start. */
Answer
compare_start(const StartCase& start) {
    const Answer built = compare_build(start);
    g_subject = QStringLiteral("rest");
    g_start = &start;
    if (built.error == SessionArgsError::ExtraStructure) {
        same_structure_text(built.fault, start.system.value("name").toString());
    }
    /* What the decoder's own check would refuse too. */
    StartCase unchecked = start;
    unchecked.prefs.checkStructure = false;
    const QStringList args = live::session_args_build(unchecked.system, unchecked.prefs, nullptr);
    check(args == next::session_args_build(unchecked.system, unchecked.prefs, nullptr));
    /* A sentence that nobody asks for. */
    check(live::session_args_preflight_error(start.system, start.prefs)
          == next::session_args_preflight_error(start.system, start.prefs));
    same_answer("sound", live::session_args_argv_sound(args), next::session_args_argv_sound(args));
    check(live::session_args_saved_row_error(start.system, start.prefs)
          == next::session_args_saved_row_error(start.system, start.prefs));

    const QVariantMap applied = live::session_args_apply_app_receiver(start.system, start.prefs.appReceiver);
    same_map(applied, next::session_args_apply_app_receiver(start.system, start.prefs.appReceiver));
    for (const QVariantMap& system : {start.system, applied}) {
        same_answer("receiver applies", live::session_args_app_receiver_applies(system, start.prefs.appReceiver),
                    next::session_args_app_receiver_applies(system, start.prefs.appReceiver));
        same_answer("receiver replaced", live::session_args_app_receiver_overridden(system),
                    next::session_args_app_receiver_overridden(system));
        same_map(live::session_args_receiver_of_map(system), next::session_args_receiver_of_map(system));
    }
    same_map(live::session_args_start_receiver(start.system, start.prefs),
             next::session_args_start_receiver(start.system, start.prefs));
    compare_applied(start);
    g_start = nullptr;
    return built;
}

/* ---- A scan for each rule that takes it ---- */

/* The sentence of @p refusal, as the library has it. */
QString
library_text(const dsd_session::Message& refusal) {
    return live::to_qstring(dsd_session::message_text(dsd_session::message_source(refusal.id), refusal.args));
}

void
compare_scan_list(const QVariantMap& list, bool tetra, int app_khz) {
    check(live::session_args_scan_list_bandwidth_khz(list, tetra, app_khz)
          == next::session_args_scan_list_bandwidth_khz(list, tetra, app_khz));
    same_sentence(live::session_args_scan_list_rate_error(list, tetra, app_khz),
                  next::session_args_scan_list_rate_error(list, tetra, app_khz));
}

/* What the window's build says of @p scan; empty when it gives arguments. */
QString
compare_scan(const ScanCase& scan) {
    g_subject = QStringLiteral("scan of %1 from %2, TETRA %3")
                    .arg(scan.paths.join(QLatin1Char(' ')), scan.first_freq)
                    .arg(scan.tetra ? 1 : 0);
    g_start = &scan.start;
    const QVariantMap& list = scan.start.system;
    const live::SessionArgPrefs& prefs = scan.start.prefs;
    Answer current;
    Answer candidate;
    current.args = live::session_args_scan_build_lists(list, scan.first_freq, scan.paths, prefs, &current.message,
                                                       scan.tetra, &current.fault);
    candidate.args = next::session_args_scan_build_lists(list, scan.first_freq, scan.paths, prefs, &candidate.message,
                                                         scan.tetra, &candidate.fault);
    same_sentence(current.message, candidate.message);
    check(current.args == candidate.args);
    check(current.args.isEmpty() == !current.message.isEmpty());
    check(current.fault.field == candidate.fault.field && current.fault.detail == candidate.fault.detail);
    if (current.fault.detail != Answer().fault.detail) {
        same_structure_text(current.fault, QString());
    }

    const SessionArgsError receiver = live::session_args_scan_preflight_error(list, prefs);
    same_refusal(receiver, next::session_args_scan_preflight_error(list, prefs));
    same_owner(receiver, scan.start);
    same_sentence(live::session_args_scan_extras_error(prefs), next::session_args_scan_extras_error(prefs));
    compare_scan_list(list, scan.tetra, prefs.bandwidthKhz);
    compare_applied(scan.start);
    g_start = nullptr;
    return current.message;
}

/* What keeps @p two from joining @p one without TETRA targets, then with them. The lists are given in both orders, and
   to the rule itself too where the bridge has nothing to change in the names and the paths it hands over. */
QStringList
compare_join(const QVariantMap& one, const QVariantMap& two, const live::SessionArgPrefs& prefs) {
    g_subject = QStringLiteral("lists ");
    QDebug(&g_subject) << one << "/ other" << two;
    const auto plain = [](const QVariantMap& list) {
        const QVariantMap airspy = list.value("airspy").toMap();
        const auto whole = [&list](const char* key) {
            const QString path = list.value(key).toString();
            return path.isEmpty() || path == QDir::cleanPath(QFileInfo(path).absoluteFilePath());
        };
        return live::app_receiver_airspy_serial_valid(airspy.value("serial").toString())
               && (list.value("host").toString().isEmpty()
                   || live::app_receiver_endpoint_error(list.value("host").toString(), 1).isEmpty())
               && whole("groupCsvPath") && whole("srcCsvPath");
    };
    QStringList conflicts;
    for (const bool tetra : {false, true}) {
        const QString conflict = live::session_args_scan_join_conflict(one, two, prefs, tetra);
        same_sentence(conflict, next::session_args_scan_join_conflict(one, two, prefs, tetra));
        check(live::session_args_scan_join_conflict(two, one, prefs, tetra)
              == next::session_args_scan_join_conflict(two, one, prefs, tetra));
        if (plain(one) && plain(two)) {
            dsd_session::StartPrefs app;
            app.gain_db = prefs.gainDb;
            app.ppm = prefs.ppm;
            app.bandwidth_khz = prefs.bandwidthKhz;
            app.bias_tee = prefs.biasTee;
            const MessageId id =
                dsd_session::scan_join_conflict(live::scan_list_input(one), live::scan_list_input(two), tetra, app);
            check(conflict == library_text({id, {}}));
            g_answers["a join by the library"] |= conflict.isEmpty() ? 1 : 2;
        }
        conflicts << conflict;
    }
    return conflicts;
}

void
compare_hold(const QStringList& args, const QString& id) {
    g_subject = QStringLiteral("hold on ") + id + QStringLiteral(" in ") + args.join(QLatin1Char(' '));
    same_answer("hold", live::session_args_scan_hold_id_valid(id), next::session_args_scan_hold_id_valid(id));
    check(live::session_args_with_scan_hold(args, id) == next::session_args_with_scan_hold(args, id));
}

void
compare_ranges(const QVariantList& ranges) {
    g_subject = QStringLiteral("ranges");
    for (const QVariant& range : ranges) {
        for (const QVariant& value : range.toMap()) {
            g_subject += QLatin1Char(' ') + value.toString();
        }
    }
    QString message = QStringLiteral("before");
    QString next_message = message;
    check(live::session_args_airspy_ranges_error(ranges, &message)
          == next::session_args_airspy_ranges_error(ranges, &next_message));
    check(message == next_message);
    check(live::session_args_airspy_ranges_error(ranges) == next::session_args_airspy_ranges_error(ranges));
    for (const char* source : {"airspy", "usb"}) {
        const QVariantMap running{{"sourceType", source}};
        check(live::session_args_search_resume_error(ranges, running)
              == next::session_args_search_resume_error(ranges, running));
    }
}

/* Stands in for the stored decryption profiles. */
class Profiles : public live::DecryptionProfileProvider {
  public:
    QVariantMap
    configuration(const QString& uid, QString* error) const override {
        if (uid == QLatin1String("files")) {
            return {{"decryptionProtocol", "p25"}, {"keysHexCsvPath", "a.csv"}, {"decryptionForce", 1}};
        }
        if (uid == QLatin1String("other protocol")) {
            return {{"decryptionProtocol", "ysf"}};
        }
        if (uid == QLatin1String("damaged")) {
            return {{"decryptionVendorArgs", QStringList{"-9", "99999"}}};
        }
        *error = uid == QLatin1String("missing") ? QStringLiteral("There is no such profile.") : QString();
        return {};
    }
};

/* @p input with its decryption profile, as the builder reads it; false with @p refusal when it has none to give. */
bool
add_profile(QVariantMap* input, QString* refusal) {
    const QString uid = input->value("decryptionProfileUid").toString();
    if (uid.isEmpty()) {
        return true;
    }
    const QVariantMap profile = Profiles().configuration(uid, refusal);
    for (auto it = profile.cbegin(); it != profile.cend(); ++it) {
        input->insert(it.key(), *it);
    }
    return !profile.isEmpty();
}

/* What the window's builder, with the app's settings @p app, tells QML of a start of @p system. */
void
compare_builder(const live::SessionArgsBuilder& builder, const live::AppPrefs& app, const QVariantMap& system) {
    StartCase start;
    start.prefs = live::session_args_prefs(&app);
    start.system = next::session_args_apply_app_receiver(system, start.prefs.appReceiver);
    g_subject = QStringLiteral("builder");
    g_start = &start;
    same_map(builder.preflightError(system), next::preflight_error(start.system, start.prefs));
    same_map(builder.startReceiver(system), next::session_args_start_receiver(system, start.prefs));

    QVariantMap with_profile = start.system;
    QString profile_error;
    live::SessionArgsFault fault;
    SessionArgsError error = SessionArgsError::KeyType;
    if (add_profile(&with_profile, &profile_error)) {
        (void)next::session_args_build(with_profile, start.prefs, &error, nullptr, &fault);
    }
    same_map(builder.build(system), next::verdict(error, start.system, start.prefs, profile_error, fault));

    QVariantMap saved = system;
    QString row_error;
    if (add_profile(&saved, &row_error)) {
        row_error = next::session_args_saved_row_error(saved, start.prefs);
    } else if (row_error.isEmpty()) {
        row_error = next::session_args_error_text(SessionArgsError::KeyType);
    }
    check(builder.savedRowError(system) == row_error);
    g_start = nullptr;
}

/* ---- Known cases ---- */

void
test_error_table() {
    for (int value = 0; value <= static_cast<int>(dsd_session::SessionArgsErrorLast) + 1; ++value) {
        g_subject = QStringLiteral("refusal ") + QString::number(value);
        const auto error = static_cast<SessionArgsError>(value);
        check(live::session_args_error_text(error) == next::session_args_error_text(error));
        check(live::session_args_error_code(error) == next::session_args_error_code(error));
    }
    check(live::session_args_am_bandwidth_choices() == next::session_args_am_bandwidth_choices());
}

void
test_receivers() {
    for (const char* serial :
         {"", " ", "A1B2", "1090", " A1B2", "A1B2 ", "A:B", "A\"B", "A B", "0123456789ABCDEF", "0123456789abcdef",
          "0123456789ABCDE", "0123456789ABCDEF0", "0123456789ABCDEG", "0123456789ABCDEF\n"}) {
        compare_serials(serial);
    }
    compare_serials(QString(127, 'a'));
    compare_serials(QString(128, 'a'));
    compare_serials(QStringLiteral("A1") + QChar(u'\0') + QStringLiteral("B2"));
    compare_serials(QStringLiteral("A1") + QChar(0xD800) + QStringLiteral("B2"));

    for (const QString& host :
         {QString(), QStringLiteral(" "), QStringLiteral("radio-1.example"), QStringLiteral(" 192.0.2.1\u00A0"),
          QStringLiteral("192.0.2.1:1234"), QStringLiteral("a b"), QStringLiteral("a\n"), QStringLiteral("\u00E9"),
          QString(1023, 'a'), QString(1024, 'a')}) {
        for (const QVariant& port : typed_values()) {
            compare_endpoint(host, port);
        }
    }
    for (const quint32 hz : {0U, 23999999U, 24000000U, 1700000000U, 1700000001U, 4294967295U}) {
        compare_tuning(hz);
    }
    for (const char* subject : {"A target at 10 MHz", "\u201cSite %1\u201d at 10 MHz", "%1%2", ""}) {
        g_subject = QString::fromUtf8(subject);
        same_sentence(live::app_receiver_airspy_range_text(g_subject), next::app_receiver_airspy_range_text(g_subject));
    }
}

void
test_airspy_settings() {
    QStringList keys;
    std::transform(std::begin(dsd_session::kAirspyKeys), std::end(dsd_session::kAirspyKeys), std::back_inserter(keys),
                   [](const char* key) { return QString::fromLatin1(key); });
    g_subject = QStringLiteral("Airspy keys");
    check(keys == live::app_receiver_airspy_keys());

    same_map(live::app_receiver_airspy_defaults(), next::app_receiver_airspy_defaults());

    keys << "other"
         << "Bias_tee";
    compare_airspy({});
    for (const QString& key : keys) {
        for (const QVariant& value : typed_values()) {
            compare_airspy({{key, value}});
        }
        for (const char* value :
             {"auto", " AUTO ", "true", "On", "YES", "false", "off", "No", " +07 ", "-3", "22", "2500000", "10000001",
              "9223372036854775807", "9223372036854775808", "Linearity", "manual", "sensitivity", "\u0130 K\u212A"}) {
            compare_airspy({{key, QString::fromUtf8(value)}});
        }
        compare_airspy({{key, QStringLiteral("1") + QChar(u'\0')}});
    }
    compare_airspy({{"gain_mode", "manual"}, {"lna_gain", "14"}, {"vga_gain", "15"}, {"mixer_gain", "15"}});
    compare_airspy({{"gain_mode", "manual"}, {"lna_gain", "15"}});
    compare_airspy({{"serial", "0123"}, {"sample_rate", "1"}});
}

void
test_identities() {
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "soapy", "USB", ""}) {
        for (const QVariant& value : typed_values()) {
            for (const char* key : {"host", "port", "airspy", "rtlSerial", "filePath"}) {
                compare_identity({{"sourceType", source}, {key, value}});
            }
            compare_identity({{"sourceType", source}, {"airspy", QVariantMap{{"serial", value}}}});
        }
        /* Letters whose other case is another number of letters, or lies outside ASCII. */
        for (const char* text : {" Radio.Example ", "\u0130\u00C9\u212A", "\u00DFa\uFB00\u00E9"}) {
            const QString value = QString::fromUtf8(text);
            compare_identity({{"sourceType", source},
                              {"host", value},
                              {"port", 1234},
                              {"rtlSerial", value},
                              {"airspy", QVariantMap{{"serial", value}}},
                              {"filePath", value}});
        }
    }
    for (const QVariant& value : typed_values()) {
        compare_identity({{"sourceType", value}, {"host", "a"}, {"port", 5}});
    }
}

void
test_frequencies_and_bandwidths() {
    for (const char* mhz :
         {"",          " ",         "0",        "-1",           "155.5",        " +155.500 ",   "1.555e2",
          "155.5M",    "155,5",     "0x9b",     "inf",          "nan",          "1e400",        "1e-400",
          "0.0000004", "0.0000005", "0.000001", "4294.967295",  "4294.9672954", "4294.967296",  "1e9",
          ".5",        "5.",        "155.5\n",  "155.50000049", "155.50000050", "155.50000051", "\u00A0155.5\u3000",
          "155.5 6"}) {
        compare_frequency(QString::fromUtf8(mhz));
    }
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "Airspy", ""}) {
        for (int khz = -2; khz <= 200; ++khz) {
            compare_bandwidth(source, khz);
        }
        compare_bandwidth(source, std::numeric_limits<int>::max());
        compare_bandwidth(source, std::numeric_limits<int>::min());
        for (const int khz : {0, 4, 6, 8, 12, 16, 24, 25, 48, 72, 100}) {
            for (const int width_hz : {0, 1, 5000, 6000, 8333, 12500, 15000, 25000, 200000}) {
                compare_width(source, khz, DSD_ANALOG_DEMOD_AM, width_hz);
                compare_width(source, khz, DSD_ANALOG_DEMOD_FM, width_hz);
            }
        }
    }
}

void
test_keys() {
    QStringList values{"",
                       " ",
                       "0",
                       "255",
                       "256",
                       "32767",
                       "32768",
                       "4294967296",
                       " 12 ",
                       "+5",
                       "-5",
                       "1 2",
                       "007",
                       "12\n3",
                       "0x",
                       "0X0x12",
                       "0x12-34:56",
                       "00-00",
                       "zz",
                       "ZZZZZZZZZZ",
                       "\u066112",
                       "\u00A01\u2003",
                       "ab\uFB00cd",
                       "12345678\uFB00",
                       "\u00DF\u00DF\u00DF\u00DF\u00DF",
                       "\uFB03",
                       "abcdefg",
                       "0 x 1 2 3"};
    for (const int digits : {1, 2, 3, 4, 5, 6, 9, 10, 11, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65}) {
        values << QString(digits, 'a') << QString(digits, '0') << QStringLiteral("0x") + QString(digits, 'B')
               << QString(digits - 1, '0') + QLatin1Char('1') << QString(digits - 1, 'A') + QLatin1Char('g');
    }
    /* A small letter whose two halves a blank parts: joined, it has an upper case. */
    values << QString(QChar(0xD801)) + QLatin1Char(' ') + QChar(0xDC28);
    values << QStringLiteral("AB") + QChar(0xD801) << QStringLiteral("0x") + QChar(0xDC28)
           << QStringLiteral("ab") + QChar(0xDC28) + QStringLiteral("cd") << QStringLiteral("12") + QChar(u'\0');
    for (const QString& type : key_types()) {
        for (const QString& value : values) {
            compare_key(type, value);
            for (const char* protocol : {"p25", "nxdn", "dmr", "P25", ""}) {
                compare_key_protocol(protocol, type, value);
            }
        }
    }
}

void
test_profiles_and_flags() {
    for (const QString& flag : flags()) {
        compare_flag(flag);
        for (const char* protocol : {"", "mixed", "p25", "dmr", "nxdn", "m17", "dstar", "ysf", "edacs", "P25"}) {
            compare_profile({{"decryptionProtocol", protocol}, {"decodeFlag", flag}});
            compare_profile({{"decryptionProtocol", protocol}, {"decodeFlag", flag}, {"decryptionLegacy", true}});
        }
    }
    compare_flag(QStringLiteral("-f\u0131"));
    compare_flag(QStringLiteral("-f\u0173"));
    compare_flag(QStringLiteral("\u00A0"));
    for (const QVariant& value : typed_values()) {
        compare_profile({{"decryptionProtocol", "p25"}, {"decodeFlag", "-fs"}, {"decryptionLegacy", value}});
        compare_profile({{"decryptionProtocol", value}, {"decodeFlag", "-fs"}});
        compare_profile({{"decryptionProtocol", "p25"}, {"decodeFlag", value}});
    }
}

void
test_radio_settings() {
    for (const QString& setting : squelches()) {
        compare_squelch(setting);
        compare_radio(QVariantMap{{"squelch", setting}});
    }
    for (const QString& flag : flags()) {
        compare_radio(QVariantMap{{"decodeFlag", flag}, {"modulation", "1"}});
    }
    for (const QVariant& value : typed_values()) {
        compare_radio(value);
        for (const char* key : {"decodeFlag", "modulation", "squelch", "other"}) {
            compare_radio(QVariantMap{{key, value}});
            compare_radio(QVariantMap{{"decodeFlag", "-fs"}, {"modulation", 2}, {"squelch", "off"}, {key, value}});
        }
    }
}

void
test_file_names() {
    for (const char* path :
         {"", ".iq", "a.iq", "a.IQ", "a.iq.json", "a.Iq.JSON", "a.iq.j\u017Fon", "a.json", "a.iq/", "a.iq/b.wav",
          "a.iq\\b.wav", "x\\a.iq", "x/y\\a.iq.json", "a.iq ", "a.iqx", "iq", "a.iq\n", "a.\u0131q", "a.\u0130q"}) {
        compare_file_name(QString::fromUtf8(path));
    }
}

void
test_options() {
    for (const char* options : {"",
                                " ",
                                "--bogus -i",
                                "--bogus x",
                                "-i -- x",
                                "-i -- -7",
                                "-- -7",
                                "-7 --",
                                "-F -- -7",
                                "--api-token -- -7",
                                "--api-token --",
                                "-c -- -7",
                                "--wav-journal -- -7",
                                "--config -- -7",
                                "--config --",
                                "--config -7",
                                "--config a -7",
                                "--if-hz -7",
                                "--if-hz 1 -7",
                                "--if-hz",
                                "x -7",
                                "- -7",
                                "-Fw a",
                                "-FeP",
                                "-FcP -7",
                                "-c -7",
                                "-c5 -7",
                                "--bogus -7",
                                "-\u00E9",
                                "-\u00E9 -7",
                                "-F\u00E97 -7",
                                "--opt=value -7",
                                "--opt value -7",
                                "--squelch=-7 -7",
                                "--squelch -7",
                                "--squelch -- -7",
                                "-i \uFEFF",
                                "-i\uFEFF -7",
                                "\t-7\n\v\f\r-P",
                                "\u00A0-7",
                                "-7\u00A0",
                                "-c",
                                "-Fc",
                                "-Fc5",
                                "x -c",
                                "--bogus -c",
                                "-\u00E9 -c",
                                "--api-token -c",
                                "-c --api-token x"}) {
        const QString text = QString::fromUtf8(options);
        compare_options(text);
        compare_typed_fields(text, {}, {});
        compare_typed_fields({}, text, {});
        compare_typed_fields({}, {}, text);
    }
    /* Half of a surrogate pair: as an option's letter, in a value, and next to options it must not hide. */
    for (const char16_t half : {char16_t{0xD800}, char16_t{0xDC00}}) {
        for (const char* options : {"-%1", "-F%1", "-%1 -7", "-7 %1", "%1 -7", "-i %1", "-i%1", "--api-token %1 -r a",
                                    "--wav-journal%1", "--bogus%1 -r", "-f %1U", "-c %1"}) {
            const QString text = QString::fromLatin1(options).arg(QChar(half));
            compare_options(text);
            compare_typed_fields(text, {}, {});
            compare_typed_fields({}, text, {});
            compare_typed_fields({}, {}, text);
        }
    }
    compare_options(QStringLiteral("--api") + QChar(u'\0') + QStringLiteral("x -7"));
    compare_options(QStringLiteral("-") + QChar(u'\0') + QStringLiteral(" -7"));

    QStringList gated = gated_options();
    for (char16_t letter = 0x21; letter < 0x7F; ++letter) {
        gated << QStringLiteral("-") + QChar(letter);
    }
    for (const QString& option : gated) {
        for (const char* form :
             {"%1", "%1=1", "%1 1", "%1x", "%1-ms", "x%1", "--api-token %1", "-c %1", "-- %1", "--bogus %1", "%1 -7"}) {
            compare_options(QString::fromLatin1(form).arg(option));
        }
        compare_typed_fields({}, option, {});
        compare_typed_fields({}, option + QStringLiteral("=1"), {});
    }
    for (const QString& first : option_words()) {
        for (const QString& second : option_words()) {
            compare_options(first + QLatin1Char(' ') + second);
            compare_typed_fields({}, first + QLatin1Char(' ') + second, {});
        }
    }
}

void
test_typed_fields() {
    /* What one field ends with and the next begins with. */
    static const QStringList kEnds{"",        "-i",          "-f", "-c", "-F",     "--",
                                   "--bogus", "--api-token", "x",  "U",  "\u00A0", "-r"};
    for (const QString& flag : kEnds) {
        for (const QString& extras : kEnds) {
            for (const QString& app_extras : kEnds) {
                compare_typed_fields(flag, extras, app_extras);
            }
        }
    }
    /* Not through fromUtf8(), which leaves a first U+FEFF out. */
    const QString mark(QChar(0xFEFF));
    for (const QString& value :
         {QStringLiteral("x"), mark, mark + mark, mark + QLatin1Char('x'), QString(QChar(0x00A0)), QString()}) {
        compare_typed_fields("--rdio-api-key", "--api-token -i", value);
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i ") + value, {});
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i ") + value, "-F");
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i") + value, "-F");
    }
    /* Read together, "--bogus" is the value of -c, and the last -i counts. */
    compare_typed_fields("-c", QStringLiteral("--bogus -ia -i") + mark, {});
    compare_typed_fields("-c", QStringLiteral("--bogus -i") + mark + QStringLiteral(" -ia"), {});
    /* Blanks that are trimmed around the two joined fields and kept inside them. */
    for (const char* blank : {" ", "\u00A0", " \u3000 ", "\u0085", "\t\u2028\n"}) {
        const QString around = QString::fromUtf8(blank);
        for (const QString& extras : {QString(), around, around + "-F", "-F" + around, "-F " + around}) {
            for (const QString& app_extras : {QString(), around, around + "-r", "-r" + around, "-c 5 " + around}) {
                compare_typed_fields(around, extras, app_extras);
                compare_typed_fields("-ft" + around, extras, app_extras);
            }
        }
    }
    for (const QVariant& value : typed_values()) {
        compare_typed_fields(QVariantMap{{"decodeFlag", value}}, "x");
        compare_typed_fields(QVariantMap{{"extraArgs", value}}, "-F");
    }
    compare_typed_fields(QVariantMap{}, {});
}

void
test_capture_routes() {
    g_subject = QStringLiteral("capture decode flags");
    check(live::session_args_recording_decode_flags() == next::session_args_recording_decode_flags());

    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "USB", ""}) {
        for (const char* receiver : {"", "usb", "airspy", "rtltcp", "file"}) {
            for (const bool damaged : {false, true}) {
                live::SessionArgPrefs prefs;
                prefs.appReceiver.kind = receiver;
                prefs.appReceiver.damaged = damaged;
                for (const QString& flag : flags()) {
                    compare_capture_route({{"sourceType", source}, {"decodeFlag", flag}}, prefs);
                }
            }
        }
    }
    live::SessionArgPrefs prefs;
    for (const QString& text : {QString(), QStringLiteral(" "), QChar(0x00A0) + QStringLiteral("\n"),
                                QString(QChar(0xFEFF)), QStringLiteral("-F")}) {
        prefs.extraArgs = text;
        compare_capture_route({{"sourceType", "usb"}}, prefs);
        compare_capture_route({{"sourceType", "usb"}, {"extraArgs", "-F"}}, prefs);
        prefs.extraArgs.clear();
        compare_capture_route({{"sourceType", "usb"}, {"extraArgs", text}, {"decodeFlag", "-fx"}}, prefs);
    }
    for (const QVariant& value : typed_values()) {
        for (const char* key : {"sourceType", "decodeFlag", "extraArgs"}) {
            QVariantMap system{{"sourceType", "usb"}};
            system.insert(key, value);
            compare_capture_route(system, prefs);
        }
    }
}

void
test_rates() {
    QStringList modes = flags();
    modes << "-f T"
          << "-fTx"
          << "-fT -fs"
          << "-fs -fT"
          << "-FfT"
          << "-- -fT"
          << "--bogus -fT"
          << "x -fT"
          << "-c -fT"
          << "--api-token -fT"
          << "-fT -f"
          << "-f" << QStringLiteral("\u00A0-fT") << QStringLiteral("-fT ") + QChar(0xD800);
    live::AppPrefs prefs;
    const live::SessionArgsBuilder builder(&prefs);
    const live::SessionArgsBuilder unset(nullptr);
    for (const char* source : {"usb", "airspy", "rtltcp", "udp", "file", ""}) {
        for (const QString& flag : modes) {
            for (const int khz : {-1, 0, 6, 25, 36, 48, 72, 100}) {
                compare_rates(unset, live::SessionArgPrefs().bandwidthKhz, flag, source, khz);
                for (const int app_khz : {6, 48, 72}) {
                    prefs.setBandwidthKhz(app_khz);
                    compare_rates(builder, app_khz, flag, source, khz);
                }
            }
        }
    }
}

/* Each refusal alone, then with each of the next dozen, so that the one that is asked for first is seen. Not with the
   next one alone: many of those are for different sources. */
void
test_faulty_starts() {
    const QList<StartCase>& faults = faulty_starts();
    StartCase sound;
    sound.system = sound_system("usb");
    for (qsizetype i = 0; i < faults.size(); ++i) {
        const StartCase& fault = faults.at(i);
        const StartCase start = with_fault(sound, fault);
        const SessionArgsError error = compare_start(start).error;
        g_subject = QStringLiteral("another refusal than the one meant: ") + live::session_args_error_text(error)
                    + written_out(start);
        check(error == fault.error);
        for (int value = 0; value <= static_cast<int>(dsd_session::SessionArgsErrorLast) + 1; ++value) {
            g_subject = QStringLiteral("owner of refusal ") + QString::number(value);
            same_owner(static_cast<SessionArgsError>(value), start);
        }
        for (qsizetype j = i + 1; j < faults.size() && j <= i + 12; ++j) {
            /* In both orders: where they set the same field, the second one's stays. */
            (void)compare_build(with_fault(start, faults.at(j)));
            (void)compare_build(with_fault(with_fault(sound, faults.at(j)), fault));
        }
    }
}

/* A start says who mends a fault of the receiver it ran on, so it is asked of the system the app receiver is in. */
void
test_receiver_owners() {
    const struct {
        SessionArgsError error;
        const char* kind;
        const char* host;
        const char* serial;
        QVariantMap airspy;
    } receivers[] = {{SessionArgsError::Endpoint, "rtltcp", "a b", "", {}},
                     {SessionArgsError::RtlSerial, "usb", "", "a:b", {}},
                     {SessionArgsError::AirspySerial, "airspy", "", "", {{"serial", "5"}}},
                     {SessionArgsError::AirspySettings, "airspy", "", "", {{"sample_rate", "10000001"}}}};

    for (const auto& receiver : receivers) {
        StartCase start;
        start.system = sound_system("usb");
        start.prefs.appReceiver.kind = receiver.kind;
        start.prefs.appReceiver.host = receiver.host;
        start.prefs.appReceiver.rtlSerial = receiver.serial;
        start.prefs.appReceiver.airspy = receiver.airspy;
        check(compare_start(start).error == receiver.error);
        start.system = live::session_args_apply_app_receiver(start.system, start.prefs.appReceiver);
        check(compare_start(start).error == receiver.error);
        g_subject = QStringLiteral("owner of the receiver's fault");
        check(live::session_args_error_owner(receiver.error, start.system, start.prefs) == QLatin1String("receiver"));
    }
}

void
test_special_starts() {
    const auto config = [](dsd_env_layer layer, const char* path) {
        check(dsd_env_set(layer, "DSD_NEO_CONFIG", path) == 0);
    };
    const QList<StartCase> starts = special_starts();
    config(DSD_ENV_LAYER_HOST, nullptr);
    for (const StartCase& start : starts) {
        (void)compare_start(start);
    }
    /* A --profile needs a settings file, which DSD_NEO_CONFIG can name. */
    config(DSD_ENV_LAYER_HOST, "d.ini");
    for (const StartCase& start : starts) {
        const QString typed = start.system.value("extraArgs").toString() + start.system.value("decodeFlag").toString();
        if ((typed + start.prefs.extraArgs).contains(QLatin1String("--profile"))) {
            (void)compare_start(start);
        }
    }
    /* The plan's own defaults are the window's. */
    StartCase full;
    full.system = sound_system("usb");
    full.prefs.recordCalls = true;
    full.prefs.recordingFolder = QStringLiteral("/calls");
    dsd_session::StartPrefs defaults;
    defaults.record_calls = true;
    defaults.recording_folder = u"/calls";
    const std::vector<dsd_session::Text> args =
        dsd_session::build_start(live::system_input(full.system), defaults).args;
    QStringList next_args;
    std::transform(args.begin(), args.end(), std::back_inserter(next_args), live::to_qstring);
    check(compare_build(full).args == next_args);
    /* One of a running session is not the next start's, and an empty one is none. */
    StartCase start;
    start.system = sound_system("usb");
    start.prefs.extraArgs = QStringLiteral("--profile b");
    check(compare_build(start).error == SessionArgsError::None);
    config(DSD_ENV_LAYER_SESSION, "e.ini");
    config(DSD_ENV_LAYER_HOST, "");
    check(compare_build(start).error == SessionArgsError::ExtraStructure);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    config(DSD_ENV_LAYER_HOST, nullptr);
}

void
test_structure_texts() {
    for (const bool computer : {false, true}) {
        live::use_computer_words(computer);
        for (int value = 0; value <= static_cast<int>(SessionArgsField::Item) + 1; ++value) {
            const auto field = static_cast<SessionArgsField>(value);
            g_subject = QStringLiteral("field ") + QString::number(value);
            check(live::session_args_field_name(field) == next::session_args_field_name(field));
            for (const char* name : {"", "Site %1", "%2 \u00E9"}) {
                same_structure_text({field, QString()}, QString::fromUtf8(name));
                same_structure_text({field, QStringLiteral("-c needs a value %1")}, QString::fromUtf8(name));
            }
        }
    }
    live::use_computer_words(false);
}

void
test_ranges() {
    const auto range = [](const QVariant& start, const QVariant& end) {
        return QVariantMap{{"enabled", true}, {"name", "Range %1 %2"}, {"startMHz", start}, {"endMHz", end}};
    };
    const double infinite = std::numeric_limits<double>::infinity();
    for (const double mhz :
         {-1.0, 0.0, 4e-7, 1e-6, 1.5e-6, 10.0, 23.9999994, 23.9999995, 24.0, 155.1234565, 1700.0, 1700.0000004,
          1700.0000005, 4294.967295, 4294.9672951, 1e300, infinite, std::numeric_limits<double>::quiet_NaN()}) {
        compare_ranges({range(mhz, 100)});
        compare_ranges({range("100", mhz)});
    }
    for (const QVariant& value : typed_values()) {
        compare_ranges({range(value, 100)});
        compare_ranges({value, range(100, 1)});
        for (const char* key : {"enabled", "name"}) {
            QVariantMap low = range(1, 2);
            low.insert(key, value);
            compare_ranges({low, range(3, 4)});
        }
    }
    compare_ranges({});
}

void
test_channel_files() {
    const auto compare = [](const QVariant& channels) {
        g_subject = QStringLiteral("channels of type ") + QLatin1String(channels.typeName());
        const QVariantMap system{{"dmrChannels", channels}};
        check(live::session_args_dmr_channels_csv(system) == next::session_args_dmr_channels_csv(system));
    };
    for (const QVariant& value : typed_values()) {
        compare(value);
        compare(QVariantList{QVariantMap{{"lpcn", 7}, {"hz", value}}, QVariantMap{{"lpcn", value}, {"hz", 0}}});
    }
    compare(QVariantList{QVariantMap{{"lpcn", 40}, {"hz", 451137500}}, QVariantMap{{"lpcn", 3}, {"hz", 4294967295LL}},
                         QVariantMap{{"lpcn", 40}, {"hz", 1}}});
}

void
test_key_fields() {
    const live::SessionArgsBuilder builder(nullptr);
    for (const QString& type : key_types()) {
        for (const char* value :
             {"", "5", "256", "1234567890", "12345678\uFB00", "\u00DF\u00DF\u00DF\u00DF\u00DF", "00"}) {
            const QString key = QString::fromUtf8(value);
            for (const char* file : {"", "keys.csv"}) {
                for (const int force : {-1, 0, 2, 3}) {
                    for (const char* protocol : {"", "p25", "nxdn"}) {
                        g_subject = QStringList{"key fields", type, key, file, protocol}.join(QLatin1Char(' '));
                        same_sentence(builder.keyError(type, key, file, force, protocol),
                                      next::key_error(type, key, file, force, protocol));
                    }
                }
            }
        }
    }
}

void
test_builder() {
    live::AppPrefs prefs;
    live::SessionArgsBuilder builder(&prefs);
    Profiles profiles;
    builder.setDecryptionProfiles(&profiles);
    StartCase sound;
    sound.system = sound_system("usb");
    QList<QVariantMap> systems{sound.system, sound_system("file")};
    for (const char* profile : {"files", "other protocol", "damaged", "missing", "silent"}) {
        systems << sound.system;
        systems.last().insert("decryptionProfileUid", profile);
    }
    QList<QVariantMap> faulty;
    for (const StartCase& fault : faulty_starts()) {
        faulty << with_fault(sound, fault).system;
    }
    /* The settings a start reads, each away from its default. */
    prefs.setGainDb(20);
    prefs.setPpm(3);
    prefs.setBiasTee(true);
    prefs.setHangtimeSec(3.5);
    const QVariantMap receiver{{"kind", "airspy"},
                               {"airspy", QVariantMap{{"gain_mode", "Manual"}, {"bias_tee", "on"}}}};
    for (const bool desktop : {false, true}) {
        live::session_args_set_desktop_window(desktop);
        live::use_computer_words(desktop);
        check(dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", desktop ? "d.ini" : nullptr) == 0);
        for (const bool replaced : {false, true}) {
            check(prefs.setAppReceiver(replaced ? receiver : QVariantMap{{"kind", ""}}));
            for (const char* extras : {"", "-N", "--bogus", "-i ifaudio", "-i a.iq", "--profile b", "-F"}) {
                prefs.setExtraArgs(extras);
                for (const QVariantMap& system : systems) {
                    compare_builder(builder, prefs, system);
                }
            }
            for (const QVariantMap& system : faulty) {
                compare_builder(builder, prefs, system);
            }
        }
    }
    live::session_args_set_desktop_window(false);
    live::use_computer_words(false);
    check(dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr) == 0);
}

/* ---- Known scans ---- */

/* Whether @p sentence is that of @p id, whatever stands for its arguments. */
bool
is_sentence(const QString& sentence, MessageId id) {
    static const QRegularExpression argument(QStringLiteral("%[1-9]"));
    const QStringList parts = QString::fromUtf8(dsd_session::message_source(id)).split(argument);
    return parts.size() == 1 ? sentence == parts.first()
                             : sentence.startsWith(parts.first()) && sentence.contains(parts.at(1))
                                   && sentence.endsWith(parts.last());
}

/* Each refusal alone, then with each that is asked for after it. */
void
test_faulty_scans() {
    const QList<ScanCase>& faults = faulty_scans();
    ScanCase sound;
    sound.start.system = sound_list("usb");
    check(compare_scan(sound).isEmpty());
    for (qsizetype i = 0; i < faults.size(); ++i) {
        const ScanCase& fault = faults.at(i);
        const ScanCase scan = with_fault(sound, fault);
        const QString refusal = compare_scan(scan);
        g_subject = QStringLiteral("another refusal than the one meant: ") + refusal + written_out(scan.start);
        check(is_sentence(refusal, fault.refusal));
        for (qsizetype j = i + 1; j < faults.size(); ++j) {
            (void)compare_scan(with_fault(scan, faults.at(j)));
            (void)compare_scan(with_fault(with_fault(sound, faults.at(j)), fault));
        }
    }
}

void
test_special_scans() {
    const auto config = [](const char* path) { check(dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", path) == 0); };
    for (const ScanCase& scan : special_scans()) {
        (void)compare_scan(scan);
        if (scan.start.prefs.extraArgs.contains(QLatin1String("--profile"))) {
            config("d.ini");
            (void)compare_scan(scan);
            config(nullptr);
        }
    }
    /* On a computer a button is clicked. */
    ScanCase scan;
    scan.start.system = sound_list("usb");
    scan.start.prefs.extraArgs = QStringLiteral("x");
    live::use_computer_words(true);
    (void)compare_scan(scan);
    live::use_computer_words(false);

    /* One list, and callers that want no reason. */
    const QVariantMap list = sound_list("usb");
    for (const char* extras : {"", "x", "-T"}) {
        scan.start.prefs.extraArgs = extras;
        QString error = QStringLiteral("before");
        QString next_error = error;
        const live::SessionArgPrefs& prefs = scan.start.prefs;
        const QStringList args = live::session_args_scan_build(list, "155.5", "/a.csv", prefs, &error);
        check(args == next::session_args_scan_build(list, "155.5", "/a.csv", prefs, &next_error));
        check(error == next_error);
        check(args == next::session_args_scan_build(list, "155.5", "/a.csv", prefs, nullptr));
        check(args == next::session_args_scan_build_lists(list, "155.5", {"/a.csv"}, prefs, nullptr));
    }
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "file", ""}) {
        for (const int khz : {-1, 0, 6, 25, 36, 48, 71, 72, 73, 100}) {
            for (const int app_khz : {-1, 24, 48, 72}) {
                g_subject = QStringLiteral("list on %1 at %2 kHz, the app's %3 kHz").arg(source).arg(khz).arg(app_khz);
                compare_scan_list({{"sourceType", source}, {"bandwidthKhz", khz}}, false, app_khz);
                compare_scan_list({{"sourceType", source}, {"bandwidthKhz", khz}}, true, app_khz);
            }
        }
    }
}

void
test_joined_lists() {
    live::SessionArgPrefs prefs;
    const QVariantMap base = sound_list("usb");
    compare_join(base, base, prefs);
    /* Each setting alone and with each that is looked at after it. One list has both, then each has one. */
    const QList<QVariantMap>& changes = list_changes();
    for (qsizetype i = 0; i < changes.size(); ++i) {
        const QVariantMap first = changed(base, changes.at(i));
        for (qsizetype j = i; j < changes.size(); ++j) {
            compare_join(base, changed(first, changes.at(j)), prefs);
            compare_join(first, changed(base, changes.at(j)), prefs);
        }
    }
    /* What a source does not have keeps no list out. */
    const QVariantMap stored{{"gainDb", 5}, {"ppm", "x"}, {"bandwidthKhz", 24}, {"biasTee", 1}};
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "soapy", "usb|A1"}) {
        const QVariantMap list = sound_list(source);
        for (auto it = stored.cbegin(); it != stored.cend(); ++it) {
            compare_join(list, changed(list, {{it.key(), *it}}), prefs);
        }
        for (const char* other : {"usb", "airspy", "rtltcp", "tcp", "udp", "file"}) {
            compare_join(changed(list, stored), sound_list(other), prefs);
        }
        for (const char* key : {"rtlSerial", "host", "port", "filePath"}) {
            compare_join(list, changed(list, {{key, "5"}}), prefs);
        }
    }
    compare_join(changed(base, {{"rtlSerial", "A1"}, {"ppm", "+"}}), {{"sourceType", "usb|A1"}}, prefs);
}

/* Pairs whose answer is known: what keeps them apart without TETRA targets, and with them. */
void
test_known_joins() {
    live::SessionArgPrefs prefs;
    prefs.bandwidthKhz = 48;
    const auto expect_join = [&prefs](const char* source, const QVariantMap& one, const QVariantMap& two,
                                      const char* conflict, const char* tetra_conflict) {
        const QStringList conflicts =
            compare_join(changed(sound_list(source), one), changed(sound_list(source), two), prefs);
        check(conflicts == (QStringList{conflict, tetra_conflict}));
    };
    const auto airspy = [&expect_join](const QVariantMap& one, const QVariantMap& two, const char* conflict) {
        expect_join("airspy", {{"airspy", one}}, {{"airspy", two}}, conflict, conflict);
    };
    expect_join("usb", {}, {{"bandwidthKhz", 72}}, "Different bandwidth", "");
    expect_join("usb", {{"bandwidthKhz", 48}}, {{"bandwidthKhz", 72}}, "Different bandwidth", "Different bandwidth");
    expect_join("airspy", {}, {{"bandwidthKhz", 65}}, "Different bandwidth", "");
    expect_join("airspy", {{"bandwidthKhz", 65}}, {{"bandwidthKhz", 72}}, "", "");
    /* Two values that are both other than the default. */
    for (const auto& pair : QList<QPair<QVariantMap, const char*>>{
             {{{"gainDb", 10}}, "Different gain"},
             {{{"ppm", "10"}}, "Different PPM correction"},
             {{{"defaultDwellMs", 10}}, "Different default dwell"},
             {{{"defaultHoldMs", 10}}, "Different default hold"},
             /* Too large for a number, so compared as it is written. */
             {{{"ppm", "99999999999"}}, "Different PPM correction"},
         }) {
        const QString key = pair.first.firstKey();
        expect_join("usb", pair.first, {{key, pair.first.first().toString() + QLatin1Char('1')}}, pair.second,
                    pair.second);
    }
    expect_join("usb", {{"rtlSerial", "abc"}}, {{"rtlSerial", "ABC"}}, "Different radio source",
                "Different radio source");
    airspy({}, {{"sensitivity_gain", 10}}, "");
    airspy({}, {{"linearity_gain", 10}}, "");
    airspy({}, {{"linearity_gain", 11}}, "Different Airspy settings");
    airspy({{"lna_agc", true}}, {{"lna_agc", "1"}}, "");
}

void
test_joined_airspy_lists() {
    const live::SessionArgPrefs prefs;
    /* Its settings after the engine's defaults, before the settings that follow them. */
    const auto airspy = [](const QVariantMap& settings) {
        return QVariantMap{{"sourceType", "airspy"}, {"airspy", settings}};
    };
    for (const QString& key : live::app_receiver_airspy_keys()) {
        for (const char* value : {"", "0", "1", "5", "auto", "Sensitivity", "MANUAL", "0123456789abcdef"}) {
            compare_join(airspy({}), airspy({{key, value}}), prefs);
            compare_join(airspy({{key, value}}), airspy({{key, QString::fromUtf8(value).toUpper()}}), prefs);
            compare_join(airspy({{key, value}}), changed(airspy({}), {{"voiceOnly", true}, {"bandwidthKhz", 48}}),
                         prefs);
        }
        for (const QVariant& value : typed_values()) {
            compare_join(airspy({}), airspy({{key, value}}), prefs);
        }
    }
    /* Names and modes whose other case lies outside ASCII, or is half of a pair: Qt maps those. */
    const QString half(QChar(0xD801));
    const QString low(QChar(0xDC28));
    const QStringList names{QStringLiteral("\u00C9"),
                            QStringLiteral("\u00E9"),
                            QStringLiteral("\u0130"),
                            half,
                            half + 'a',
                            half + 'A',
                            low + 'A',
                            half + low,
                            QString(QChar(0xDC00)) + 'a',
                            QStringLiteral("I"),
                            QStringLiteral("\u00A0i")};
    for (const QString& one : names) {
        for (const QString& two : names) {
            compare_join(airspy({{"gain_mode", one}}), airspy({{"gain_mode", two}}), prefs);
            compare_join(airspy({{"serial", one}}), airspy({{"serial", two}}), prefs);
            compare_join(changed(sound_list("tcp"), {{"host", one}}), changed(sound_list("tcp"), {{"host", two}}),
                         prefs);
        }
    }
}

void
test_joined_files_and_values() {
    live::SessionArgPrefs prefs;
    const QVariantMap base = sound_list("usb");
    const QString half(QChar(0xD801));
    /* One file by several names, and files that are not. */
    const QStringList paths{"",       "a.csv",  "./a.csv", "b/../a.csv",  QDir::currentPath() + "/a.csv",
                            "A.csv",  "/a.csv", "//a.csv", "/b/../a.csv", "a.csv/",
                            " a.csv", "-a.csv", half};
    for (const QString& one : paths) {
        for (const QString& two : paths) {
            compare_join(changed(base, {{"groupCsvPath", one}}), changed(base, {{"groupCsvPath", two}}), prefs);
            compare_join(changed(base, {{"srcCsvPath", one}}), changed(base, {{"srcCsvPath", two}}), prefs);
        }
    }
    /* The app's settings fill what a list leaves open, and each kind of value is read. */
    prefs.gainDb = 31;
    prefs.ppm = 3;
    prefs.bandwidthKhz = 24;
    prefs.biasTee = true;
    for (const QVariantMap& change : list_changes()) {
        compare_join(base, changed(base, change), prefs);
    }
    for (const char* ppm : {"+3", "03", "3.0", "-3", "+", "x", " 3 ", "99999999999"}) {
        compare_join(base, changed(base, {{"ppm", ppm}}), prefs);
    }
    for (const QVariant& value : typed_values()) {
        for (const char* key : {"sourceType", "gainDb", "ppm", "bandwidthKhz", "biasTee", "voiceOnly", "skipSilent",
                                "defaultDwellMs", "defaultHoldMs", "groupCsvPath", "srcCsvPath", "airspy"}) {
            compare_join(base, changed(base, {{key, value}}), prefs);
        }
    }
    for (const int ms : {-1, 0, 1, 1200, 3000}) {
        compare_join(base, changed(base, {{"defaultDwellMs", ms}}), prefs);
        compare_join(base, changed(base, {{"defaultHoldMs", ms}}), prefs);
    }
}

void
test_holds() {
    const QStringList scan{"--frontend", "none", "--trunk-scan", "/a.csv", "--trunk-scan", "/b.csv", "-F"};
    for (const QStringList& args :
         {scan, QStringList{}, QStringList{"-F"}, QStringList{"--trunk-scan"}, QStringList{"--trunk-scan", "/a.csv"},
          QStringList{"--trunk-scan", "/a.csv", "--trunk-scan"}, QStringList{"--trunk-scan", "--trunk-scan"}}) {
        compare_hold(args, "desk");
        compare_hold(args, QString());
    }
    const QString half(QChar(0xD800));
    for (const QString& id : {QString(63, 'a'), QString(64, 'a'), QString(31, QChar(0x00E9)),
                              QString(32, QChar(0x00E9)), QString(63, 'a') + half, QString(QChar(0xFEFF)),
                              QStringLiteral("--print-config"), QStringLiteral(" "), QStringLiteral("a\tb")}) {
        compare_hold(scan, id);
    }
    /* Control characters end at U+009F. */
    for (unsigned value = 0; value <= 0x2FFU; ++value) {
        compare_hold(scan, QString(QChar(static_cast<char16_t>(value))));
    }
}

/* ---- Every code unit ---- */

void
test_every_code_unit() {
    /* The rules that know blanks or cases outside ASCII. */
    for (unsigned value = 0; value <= 0xFFFFU; ++value) {
        const QChar unit(static_cast<char16_t>(value));
        const QString key = QStringLiteral("123456789") + unit;
        compare_key(QStringLiteral("hex"), key);
        compare_key_protocol(QStringLiteral("p25"), QStringLiteral("hex"), key);
        compare_file_name(QStringLiteral("a.iq.j") + unit + QStringLiteral("on"));
    }
    /* The rules that know only ASCII, past 0xFF for a unit cut to one byte. */
    for (unsigned value = 0; value <= 0x2FFU; ++value) {
        const QChar unit(static_cast<char16_t>(value));
        compare_endpoint(QLatin1Char('a') + unit + QLatin1Char('b'), 1234);
        compare_serials(QStringLiteral("0123456789ABCDE") + unit);
        compare_key(QStringLiteral("basic"), QLatin1Char('1') + unit);
        compare_squelch(QStringLiteral("auto+1") + unit);
        compare_flag(QStringLiteral("-f") + unit);
        compare_file_name(QStringLiteral("a.i") + unit);
        compare_options(QStringLiteral("-F") + unit + QStringLiteral(" -7"));
    }
}

/* ---- Random cases ---- */

void
test_random_cases() {
    static const QStringList kSources{"usb", "airspy", "rtltcp", "tcp", "udp", "file"};
    static const QStringList kHosts{"192.0.2.1", "radio.example", "a", "Radio_2"};
    static const QStringList kPorts{"1", "1234", "65535", "001234"};
    static const QStringList kSerials{"", "A1B2", "1090", "0123456789ABCDEF"};
    static const QStringList kFiles{"a.iq", "b/a.iq.json", "c\\d.wav", "a.bin"};
    static const QStringList kFrequencies{"155.5", "+851.0125", "8.510125e2", "0.000001", "4294.967295", "162"};
    static const QStringList kProtocols{"p25", "dmr", "nxdn", "m17", "dstar", "ysf", "mixed", ""};
    static const QStringList kModulations{"0", "1", "2"};
    for (int i = 0; i < 3000; ++i) {
        QVariantMap record{{"sourceType", field_value(kSources)}, {"host", field_value(kHosts)},
                           {"port", field_value(kPorts)},         {"rtlSerial", field_value(kSerials)},
                           {"airspy", random_airspy()},           {"filePath", field_value(kFiles)},
                           {"decodeFlag", field_value(flags())},  {"decryptionProtocol", field_value(kProtocols)}};
        compare_identity(record);
        compare_profile(record);
        compare_airspy(record.value("airspy").toMap());
        compare_endpoint(record.value("host").toString(), record.value("port"));
        compare_serials(record.value("rtlSerial").toString());
        compare_file_name(record.value("filePath").toString());
        compare_flag(record.value("decodeFlag").toString());
        compare_frequency(spoiled(one_of(kFrequencies)));
        compare_squelch(spoiled(one_of(squelches())));
        const QString type = one_of(key_types());
        const QString key = random_key();
        compare_key(type, key);
        compare_key_protocol(one_of(kProtocols), type, key);

        QVariantMap radio;
        if (draw(2) == 0) {
            radio.insert("decodeFlag", field_value(flags()));
        }
        if (draw(2) == 0) {
            radio.insert("modulation", field_value(kModulations));
        }
        if (draw(2) == 0) {
            radio.insert("squelch", field_value(squelches()));
        }
        compare_radio(radio);
    }
    /* Fewer: the window's rules compile an expression for each field they split. */
    for (int i = 0; i < 1000; ++i) {
        compare_options(random_options());
        /* Drawn in this order by every compiler, as the arguments of a call need not be. */
        const QStringList fields{draw(2) == 0 ? one_of(flags()) : random_options(), random_options(), random_options()};
        compare_typed_fields(fields.at(0), fields.at(1), fields.at(2));
    }
    constexpr int kStarts = 600;
    int built = 0;
    for (int i = 0; i < kStarts; ++i) {
        built += compare_start(random_start()).args.isEmpty() ? 0 : 1;
    }
    g_subject = QStringLiteral("random starts that give arguments: ") + QString::number(built);
    check(built >= kStarts / 3);
}

void
test_random_scans() {
    constexpr int kScans = 500;
    int built = 0;
    for (int i = 0; i < kScans; ++i) {
        built += compare_scan(random_scan()).isEmpty() ? 1 : 0;
    }
    g_subject = QStringLiteral("random scans that give arguments: ") + QString::number(built);
    check(built >= kScans / 3);
    live::SessionArgPrefs prefs;
    for (int i = 0; i < 1000; ++i) {
        const QPair<QVariantMap, QVariantMap> lists = random_lists();
        compare_join(lists.first, lists.second, prefs);
    }
}

/* ---- What the cases reached ---- */

/* Whether a rule gave the sentence of @p id. */
bool
reached(MessageId id) {
    return std::any_of(g_sentences.cbegin(), g_sentences.cend(),
                       [id](const QString& sentence) { return is_sentence(sentence, id); });
}

/* Each sentence was given, and each yes or no rule said yes and no. Every refusal has a sentence of its own, so none is
   missed either. @p first and @p last: the sentences of the part that ran. */
void
test_everything_was_reached(MessageId first, MessageId last) {
    for (int value = static_cast<int>(first); value <= static_cast<int>(last); ++value) {
        const auto id = static_cast<MessageId>(value);
        g_subject = QStringLiteral("never given: ") + QString::fromUtf8(dsd_session::message_source(id));
        check(reached(id));
    }
    for (const auto& answers : g_answers) {
        g_subject = QStringLiteral("always the same answer: ") + QString::fromStdString(answers.first);
        check(answers.second == 3);
    }
}

/* A saved system's start, and the rules a scan's shares with it. */
void
test_starts() {
    test_error_table();
    test_receivers();
    test_airspy_settings();
    test_identities();
    test_frequencies_and_bandwidths();
    test_keys();
    test_profiles_and_flags();
    test_radio_settings();
    test_file_names();
    test_options();
    test_typed_fields();
    test_capture_routes();
    test_rates();
    test_faulty_starts();
    test_receiver_owners();
    test_special_starts();
    test_structure_texts();
    test_ranges();
    test_channel_files();
    test_key_fields();
    test_builder();
    test_every_code_unit();
    test_random_cases();
    test_everything_was_reached(MessageId::Frequency, MessageId::ChooseDecodeMode);
}

void
test_scans() {
    test_faulty_scans();
    test_special_scans();
    test_joined_lists();
    test_known_joins();
    test_joined_airspy_lists();
    test_joined_files_and_values();
    test_holds();
    test_random_scans();
    test_everything_was_reached(MessageId::ScanListCount, dsd_session::MessageIdLast);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    const QString part = argc == 2 ? QString::fromLocal8Bit(argv[1]) : QString();
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-session-args-differential-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths(); /* AppPrefs' settings */
    /* What the machine has set is no part of any case. */
    check(dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr) == 0);
    /* Two tests, for the time they take. */
    if (part == QLatin1String("starts")) {
        test_starts();
    } else if (part == QLatin1String("scans")) {
        test_scans();
    } else {
        DSD_FPRINTF(stderr, "usage: %s starts|scans\n", argv[0]);
        return 2;
    }
    (void)std::printf("the session plan's rules match the window's\n");
    return 0;
}
