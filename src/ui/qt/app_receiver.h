// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The app receiver (#924): one receiver that replaces the receiver of every radio start while it is set, and
 * the rules a receiver's fields follow wherever they are typed or stored.
 *
 * Pure and Qt-Core only, so AppPrefs (which stores the choice) and the session builder (which applies it) share one
 * set of rules without either depending on the other.
 */

#ifndef DSD_NEO_SRC_UI_QT_APP_RECEIVER_H_
#define DSD_NEO_SRC_UI_QT_APP_RECEIVER_H_

#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <cstddef>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>

namespace dsd_qt {

/** @brief The receiver Settings chose for every radio start, as one prefs snapshot holds it. */
struct AppReceiver {
    /* "" for As saved (each item's own receiver), else "usb", "airspy" or "rtltcp"; with damaged, whatever was
       stored. */
    QString kind;
    /* Each kind's own fields, stored apart and kept while another kind is chosen. */
    QString rtlSerial;
    QString host;
    int port = 1234;
    QVariantMap airspy;
    /* The stored choice fails its rules (an unknown kind, or fields its kind cannot run): radio starts refuse rather
       than run on "any". */
    bool damaged = false;

    /** @brief Whether a choice other than As saved is stored, a damaged one included. */
    bool
    isSet() const {
        return damaged || !kind.isEmpty();
    }
};

/** @brief The AirspyControls keys, in the order a start names them: serial, sample_rate, gain_mode,
 *         sensitivity_gain, linearity_gain, lna_gain, mixer_gain, vga_gain, lna_agc, mixer_agc and bias_tee. */
const QStringList& app_receiver_airspy_keys();

/** @brief Whether @p serial can name an RTL-SDR in an `rtl:serial=` spec (session_args_rtl_serial_valid()); empty is
 *         any dongle. */
bool app_receiver_rtl_serial_valid(const QString& serial);

/** @brief Whether @p serial names an Airspy as the native grammar takes one: empty (the first Airspy) or exactly 16
 *         hexadecimal digits. */
bool app_receiver_airspy_serial_valid(const QString& serial);

/**
 * @brief Why @p host and @p port cannot name an rtl_tcp server or a TCP audio source, or empty: the host, trimmed,
 * is letters, digits, '_', '.' and '-' only, and the port a decimal whole number from 1 to 65535 (text with anything
 * else, "1e3" included, is none). The host's reason comes first.
 */
QString app_receiver_endpoint_error(const QString& host, const QVariant& port);

/**
 * @brief An Airspy setting as the engine takes it (dsd_airspy_config_set()): the gain mode by name in lower case, a
 * sample rate of "auto" as "0", a switch written true/on/yes or false/off/no (any case) as "1" or "0", a number as a
 * number; anything else as written, for the engine to refuse.
 */
QString app_receiver_airspy_value(const QString& key, const QVariant& value);

/** @brief Whether the serial of Airspy settings @p airspy names an Airspy: absent, or text that
 *         app_receiver_airspy_serial_valid() takes. A serial that is no text (a restored `{"serial":{}}`) names none:
 *         read as text it would be empty, any Airspy. */
bool app_receiver_airspy_map_serial_valid(const QVariantMap& airspy);
/**
 * @brief Gate r5m: a stored Airspy serial @p serial as the text an editor shows and saves, or a null QVariant (nullptr, QML null) when no
 * text names it: a string as it is; none (an invalid QVariant) as "" (any Airspy); a whole number from 0 to 2^53 - 1,
 * which a double and JavaScript carry exactly, in decimal digits; anything else (a larger or fractional number, a
 * list, an object, a bool, null) needs correcting, never "any".
 */
QVariant app_receiver_airspy_serial_text(const QVariant& serial);

/** @brief Why the Airspy settings @p airspy cannot run, or empty: each known key's value as the engine reads it, and
 *         the serial by app_receiver_airspy_serial_valid(). Keys that are no AirspyControls key are not settings. */
QString app_receiver_airspy_error(const QVariantMap& airspy);

/** @brief The engine's default of every Airspy setting but the serial (dsd_airspy_config_defaults()), by
 *         AirspyControls key, as the option values a start writes. */
QVariantMap app_receiver_airspy_defaults();

/* The Airspy's tuning range, in Hz: the native input's (airspy_config.c) and its retune's. */
constexpr quint32 kAppReceiverAirspyMinHz = 24000000U;
constexpr quint32 kAppReceiverAirspyMaxHz = 1700000000U;

/** @brief Whether an Airspy tunes @p hz (kAppReceiverAirspyMinHz..kAppReceiverAirspyMaxHz). */
bool app_receiver_airspy_tunes(quint32 hz);

/** @brief The one refusal of a frequency an Airspy cannot tune, @p subject naming the item and its frequency
 *         ("“Name” at 10 MHz", "Range “Low” (10 to 30 MHz)", "A target at 10 MHz"). */
QString app_receiver_airspy_range_text(const QString& subject);

/** @brief @p airspy's known keys only, each value canonical (app_receiver_airspy_value()), the serial as given. */
QVariantMap app_receiver_airspy_canonical(const QVariantMap& airspy);

/**
 * @brief Why the choice @p choice ({kind, rtlSerial, host, port, airspy}) cannot be stored, or empty: a kind that is
 * none of "", "usb", "airspy" and "rtltcp", or the chosen kind's own fields (the other kinds' are not looked at).
 */
QString app_receiver_error(const QVariantMap& choice);

/** @brief The receiver @p map ({kind, rtlSerial, host, port, airspy, damaged}) holds; damaged also when its kind or
 *         its kind's fields fail app_receiver_error(). */
AppReceiver app_receiver_from_map(const QVariantMap& map);

/**
 * @brief The choice stored as one JSON object text @p text (gate r3 R21, the `receiver/choice` preference), as the map
 * AppPrefs::appReceiver() gives: {kind, rtlSerial, host, port, airspy, damaged}. @p present: whether the preference is
 * stored at all; absent is As saved. Present, it must be a JSON object that names its kind ("" for As saved) and whose
 * every present field has its JSON type
 * (kind, rtlSerial and host strings, port a whole number, airspy an object of strings) and passes its rule, and whose
 * kind's own fields pass app_receiver_error(); anything else (an empty or truncated text, a number for a serial) is
 * damaged, never any receiver. Unknown keys are ignored.
 */
QVariantMap app_receiver_from_stored(const QString& text, bool present);

/** @brief The text to store for choice @p choice (one compact JSON object) over the stored text @p storedText: its kind
 *         and its kind's own fields, the other kinds' fields of @p storedText that pass their rules kept for a switch
 *         back (a malformed one dropped, so a new choice is never damaged by an old field). @p choice must pass
 *         app_receiver_error(). */
QString app_receiver_to_stored(const QVariantMap& choice, const QString& storedText);

/** @brief @p receiver as the map AppPrefs::appReceiver() gives QML. */
QVariantMap app_receiver_to_map(const AppReceiver& receiver);

/* Gate r5y: the longest host an endpoint takes, in characters: what dsd_opts' rtl_tcp and TCP host fields hold with
   their terminator, the smaller of the two. */
constexpr std::size_t kAppReceiverHostMax =
    (sizeof(dsd_opts::rtltcp_hostname) < sizeof(dsd_opts::tcp_hostname) ? sizeof(dsd_opts::rtltcp_hostname)
                                                                        : sizeof(dsd_opts::tcp_hostname))
    - 1U;

/** @brief Whether @p port is a port (1..65535: decimal digits, or a number exactly whole), as the endpoint rule reads
 *         it (app_receiver_endpoint_error()); a UDP input's port is judged by it too (gate r5y). */
bool app_receiver_port_valid(const QVariant& port);

/* Texts the editors and the start refusals share. */
constexpr const char* kAppReceiverHostText = "Enter a host name or IPv4 address.";
constexpr const char* kAppReceiverPortText = "Enter a port from 1 to 65535.";
constexpr const char* kAppReceiverRtlSerialText =
    "Enter an RTL-SDR serial of up to 127 printable ASCII characters, with no : or \" and no space at either end.";
constexpr const char* kAppReceiverAirspySerialText =
    "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy.";
constexpr const char* kAppReceiverAirspySettingsText = "Check the Airspy settings.";
constexpr const char* kAppReceiverKindText = "Choose As saved, RTL-SDR, Airspy or RTL-TCP.";

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_APP_RECEIVER_H_ */
