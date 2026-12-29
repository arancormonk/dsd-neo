// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's start rules made from the session plan, under the names and with the types they have in dsd_qt.
 *
 * They stand beside the ones a start uses until all of them are here, and UI_QT_SESSION_ARGS_DIFFERENTIAL holds each to
 * its namesake. Each is documented where that is: session_args.h, app_receiver.h, site_groups.h, radio_settings.h,
 * app_squelch_default.h, decode_mode_flag.h and iq_capture_name.h.
 */

#ifndef DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_
#define DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_

#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

namespace dsd_session {
enum class SessionArgsError;
}

namespace dsd_qt::next {

bool app_receiver_rtl_serial_valid(const QString& serial);
bool app_receiver_airspy_serial_valid(const QString& serial);
QString app_receiver_endpoint_error(const QString& host, const QVariant& port);
QString app_receiver_airspy_value(const QString& key, const QVariant& value);
QString app_receiver_airspy_error(const QVariantMap& airspy);
QVariantMap app_receiver_airspy_defaults();
bool app_receiver_airspy_tunes(quint32 hz);
QString app_receiver_airspy_range_text(const QString& subject);

QString receiver_identity(const QVariantMap& system);
QString receiver_identity(const QString& source, const QString& host, int port, const QString& airspySerial,
                          const QString& rtlSerial, const QString& filePath);

quint32 session_args_freq_hz(const QString& freqMhz);
int session_args_dsp_bandwidth_khz(const QString& sourceType, int requestedKhz);
bool session_args_analog_width_fits(const QString& sourceType, int requestedKhz, int kind, int widthHz, QString* why);
bool session_args_am_fits_bandwidth(const QString& sourceType, int bandwidthKhz);
QString session_args_am_bandwidth_choices();
bool session_args_tetra_runs_on(const QString& sourceType, int bandwidthKhz);
QString session_args_tetra_rate_error(const QString& sourceType, int bandwidthKhz);

bool session_args_key_type_hex(const QString& type);
QString session_args_key_hex_normalize(const QString& value);
QString session_args_key_value_normalize(const QString& type, const QString& value);
bool session_args_key_valid(const QString& type, const QString& value);
QString session_args_key_protocol_error(const QString& protocol, const QString& type, const QString& value);
bool session_args_profile_compatible(const QVariantMap& system);

int decode_mode_for_flag(const QString& flag);
bool app_squelch_default_valid(const QString& setting);
bool radio_squelch_valid(const QString& text);
bool radio_settings_valid(const QVariant& value);
void radio_settings_append(QStringList& args, const QVariantMap& settings);
bool is_iq_capture_name(const QString& path);

QString session_args_error_text(dsd_session::SessionArgsError error);
QString session_args_error_code(dsd_session::SessionArgsError error);

} // namespace dsd_qt::next

#endif /* DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_ */
