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
 * app_squelch_default.h, decode_mode_flag.h and iq_capture_name.h. override_field_error() is private to session_args.cpp.
 * The last five are what SessionArgsBuilder answers once it has read the app's settings: amBandwidthError(),
 * tetraRateError() and keyError(), then preflightError() and build() for a start that it has resolved.
 */

#ifndef DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_
#define DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

namespace dsd_session {
enum class SessionArgsError;
enum class SessionArgsField;
} // namespace dsd_session

namespace dsd_qt {
struct AppReceiver;
struct SessionArgPrefs;
struct SessionArgsFault;
} // namespace dsd_qt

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

bool session_args_extra_safe(const QString& tokens);
bool session_args_scan_extra_safe(const QString& tokens);
bool session_args_extra_incomplete(const QString& tokens);
dsd_session::SessionArgsError session_args_recording_extra_error(const QString& tokens, bool recordCalls,
                                                                 bool noStorage);
dsd_session::SessionArgsError session_args_window_extra_error(const QString& tokens);
dsd_session::SessionArgsError session_args_capture_extra_error(const QString& tokens);
bool session_args_extra_sets_pause_hold(const QString& tokens);
bool session_args_extra_sets_preroll(const QString& tokens);
QString session_args_scan_extras(const QString& extraArgs);
QVariantMap session_args_receiver_option_conflict(const QVariantMap& system, const QString& kind,
                                                  const SessionArgPrefs& prefs);
dsd_session::SessionArgsError override_field_error(const QVariantMap& system, const SessionArgPrefs& prefs);
QString session_args_capture_route_error(const QVariantMap& system, const SessionArgPrefs& prefs);
QStringList session_args_recording_decode_flags();
int session_args_effective_bandwidth_khz(const QString& decodeFlag, const QString& sourceType, int systemKhz,
                                         int prefsKhz);

QStringList session_args_build(const QVariantMap& system, const SessionArgPrefs& prefs,
                               dsd_session::SessionArgsError* error, QString* message = nullptr,
                               SessionArgsFault* fault = nullptr);
dsd_session::SessionArgsError session_args_preflight_error(const QVariantMap& map, const SessionArgPrefs& prefs,
                                                           QString* message = nullptr);
QString session_args_saved_row_error(const QVariantMap& system, const SessionArgPrefs& prefs);
QString session_args_error_owner(dsd_session::SessionArgsError error, const QVariantMap& system,
                                 const SessionArgPrefs& prefs);
QString session_args_field_name(dsd_session::SessionArgsField field);
QString session_args_structure_text(const SessionArgsFault& fault, const QString& name, bool instruction);
bool session_args_argv_sound(const QStringList& args);
QByteArray session_args_dmr_channels_csv(const QVariantMap& system);
dsd_session::SessionArgsError session_args_airspy_ranges_error(const QVariantList& ranges, QString* message = nullptr);
QString session_args_search_resume_error(const QVariantList& ranges, const QVariantMap& runningSource);

bool session_args_app_receiver_overridden(const QVariantMap& map);
bool session_args_app_receiver_applies(const QVariantMap& map, const AppReceiver& receiver);
QVariantMap session_args_apply_app_receiver(const QVariantMap& map, const AppReceiver& receiver);
QVariantMap session_args_receiver_of_map(const QVariantMap& map);
QVariantMap session_args_start_receiver(const QVariantMap& target, const SessionArgPrefs& prefs);

QStringList session_args_scan_build(const QVariantMap& list, const QString& firstFreqMhz, const QString& csvPath,
                                    const SessionArgPrefs& prefs, QString* error);
QStringList session_args_scan_build_lists(const QVariantMap& list, const QString& firstFreqMhz,
                                          const QStringList& csvPaths, const SessionArgPrefs& prefs, QString* error,
                                          bool tetraTargets = false, SessionArgsFault* fault = nullptr);
QString session_args_scan_extras_error(const SessionArgPrefs& prefs);
dsd_session::SessionArgsError session_args_scan_preflight_error(const QVariantMap& list, const SessionArgPrefs& prefs);
int session_args_scan_list_bandwidth_khz(const QVariantMap& list, bool tetraTargets, int prefsKhz);
QString session_args_scan_list_rate_error(const QVariantMap& list, bool tetraTargets, int prefsKhz);
QString session_args_scan_join_conflict(const QVariantMap& primary, const QVariantMap& other,
                                        const SessionArgPrefs& prefs, bool tetraTargets = false);
bool session_args_scan_hold_id_valid(const QString& targetId);
QStringList session_args_with_scan_hold(const QStringList& args, const QString& targetId);

QString session_args_error_text(dsd_session::SessionArgsError error);
QString session_args_error_code(dsd_session::SessionArgsError error);

QString am_bandwidth_error(const QString& sourceType, int systemKhz, int prefsKhz);
QString tetra_rate_error(const QString& decodeFlag, const QString& sourceType, int systemKhz, int prefsKhz);
QString key_error(const QString& type, const QString& value, const QString& csvPath, int force,
                  const QString& protocol);
QVariantMap preflight_error(const QVariantMap& input, const SessionArgPrefs& prefs);
QVariantMap verdict(dsd_session::SessionArgsError error, const QVariantMap& input, const SessionArgPrefs& prefs,
                    const QString& profileError, const SessionArgsFault& fault);

} // namespace dsd_qt::next

#endif /* DSD_NEO_SRC_UI_QT_SESSION_ARGS_NEXT_H_ */
