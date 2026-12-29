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
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <utility>
#include <vector>

#include "app_receiver.h"
#include "session_input_qt.h"

namespace dsd_qt::next {

namespace {

QString
shown(const dsd_session::Message& message) {
    const QString source = QCoreApplication::translate("Session", dsd_session::message_source(message.id));
    return to_qstring(dsd_session::message_text(source.toUtf8().constData(), message.args));
}

QString
identity(dsd_session::TunerInput tuner, const dsd_session::Text& filePath) {
    const QString airspySerial = to_qstring(tuner.airspy.settings[0].text);
    const QString host = to_qstring(tuner.host);
    tuner.airspy.settings[0].text = to_text(airspySerial.toUpper());
    tuner.host = to_text(host.trimmed().toLower());
    return to_qstring(dsd_session::receiver_identity(tuner, filePath));
}

dsd_session::RadioInput
radio_input(const QVariant& settings) {
    return system_input({{QStringLiteral("radioSettings"), settings}}).radio;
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
    for (const dsd_session::Text& argument : dsd_session::radio_settings_args(radio_input(settings))) {
        args.append(to_qstring(argument));
    }
}

bool
is_iq_capture_name(const QString& path) {
    return dsd_session::iq_capture_name(to_text(path));
}

QString
session_args_error_text(dsd_session::SessionArgsError error) {
    return shown(dsd_session::error_message(error));
}

QString
session_args_error_code(dsd_session::SessionArgsError error) {
    return QString::fromLatin1(dsd_session::error_code(error));
}

} // namespace dsd_qt::next
