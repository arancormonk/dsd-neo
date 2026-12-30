// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The rules for single fields of a saved system or a scan list: what each may hold, and what a start makes of it.
 *
 * Letters are mapped to upper or lower case in ASCII alone. Where the window's own function returns or measures mapped
 * text, src/ui/qt/session_args_bridge.cpp applies Qt's mapping for the rest of Unicode.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_FIELDS_H
#define DSD_NEO_APP_CONTROL_SESSION_FIELDS_H

#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <vector>

namespace dsd_session {

/* ---- The receiver ---- */

/** @brief Whether an `rtl:serial=` spec can carry @p serial (dsd_rtl_serial_is_valid()); an empty one it cannot. */
bool rtl_serial_valid(const Text& serial);

/** @brief Whether @p serial names an Airspy: empty (the first one) or exactly 16 hexadecimal digits. */
bool airspy_serial_valid(const Text& serial);

/** @brief Why @p host, trimmed, and @p port name no rtl_tcp server or TCP audio source: EndpointHost for a host that is
 * not letters, digits, '_', '.' and '-' or that the decoder has no room for, else EndpointPort; None when they do. */
MessageId endpoint_error(const Text& host, const PortInput& port);

/** @brief Airspy setting @p key's @p value as the engine takes it: a gain mode in lower case, a sample rate of "auto" as
 * "0", a switch written true, on, yes, false, off or no as "1" or "0", a number as a number; anything else as written,
 * for the engine to refuse. */
Text airspy_value(const Text& key, const Text& value);

/** @brief Why the engine cannot run @p airspy: AirspySerial for a serial that names none or was not stored as text, else
 * CheckAirspySettings; None when it can. */
MessageId airspy_error(const AirspyInput& airspy);

/** @brief The engine's default of every Airspy setting but the serial, which is left out. */
AirspyInput airspy_defaults();

/** @brief Whether an Airspy tunes @p hz: 24 to 1700 MHz. */
bool airspy_tunes(std::uint32_t hz);

/** @brief The receiver @p tuner opens, as text that is equal for the same receiver alone: the source, then the serial,
 * the address, the port or @p file_path. */
Text receiver_identity(const TunerInput& tuner, const Text& file_path);

/* ---- Frequency and bandwidth ---- */

/** @brief The Hz a frequency field tunes, read as the rtl spec's "<text>M" is; 0 when it tunes none. */
std::uint32_t freq_hz(const Text& freq_mhz);

/** @brief The DSP bandwidth in kHz a radio of @p source runs at when asked for @p requested_khz: an Airspy the nearest it
 * takes, any other radio 48 for one it does not take. @p requested_khz itself for a source that is no radio. */
int dsp_bandwidth_khz(const Text& source, int requested_khz);

/** @brief Whether the engine takes an analog channel of @p kind and @p width_hz at that bandwidth; always for a source
 * that is no radio. A refusal's reason, the engine's own, goes to @p why unless it is null. */
bool analog_width_fits(const Text& source, int requested_khz, int kind, int width_hz, Text* why);

/** @brief analog_width_fits() for the AM channel at its default width. */
bool am_fits_bandwidth(const Text& source, int bandwidth_khz);

/** @brief The bandwidths in kHz that hold the AM channel, as a sentence lists them. */
Text am_bandwidth_choices();

/** @brief Whether TETRA decodes on @p source at that bandwidth; always for a source that is no radio. */
bool tetra_runs_on(const Text& source, int bandwidth_khz);

/* ---- Keys ---- */

/** @brief Whether a direct key of @p type is made of hexadecimal digits: hex, rc4, m17Scrambler and m17Aes. */
bool key_type_hex(const Text& type);

/** @brief @p value without white space, '-' and ':', then without a leading 0x; its letters as they are. */
Text key_hex_digits(const Text& value);

/** @brief key_hex_digits() in upper case. U+FB00, a ligature of two
 * letters f, becomes "FF", so a key pasted with one is the key it looks like. */
Text key_hex_normalize(const Text& value);

/** @brief A direct key as the decoder takes it: key_hex_normalize() for the hexadecimal types, else trimmed. */
Text key_value_normalize(const Text& type, const Text& value);

/** @brief Whether @p value is a key of @p type; with no type, whether there is none. */
bool key_valid(const Text& type, const Text& value);

/** @brief Why a profile of @p protocol cannot use a key that key_valid() takes: KeyP25Aes, KeyNxdnAes or None. */
MessageId key_protocol_error(const Text& protocol, const Text& type, const Text& value);

/** @brief Why @p system's own key fields cannot be used, or None: a direct key beside a key file, then a key that is none
 * of its type, then a force key mode that is not 0, 1 or 2. */
SessionArgsError key_fields_error(const SystemInput& system);

/** @brief Whether @p system's decryption profile is for what its decode flag decodes. */
bool profile_compatible(const SystemInput& system);

/* ---- Decode mode, squelch and radio settings ---- */

/** @brief The dsdneoUserDecodeMode the first -f preset in @p flag selects, Auto for a blank flag, -1 for none. */
int decode_mode_for_flag(const Text& flag);

/** @brief Whether the app-wide default squelch can be @p setting: "off", "auto+N" or "noise+N", N from 3 to 30. */
bool squelch_default_valid(const Text& setting);

/** @brief Whether @p setting is a squelch, and one word that a scan list's options can hold. */
bool squelch_valid(const Text& setting);

/** @brief Whether the confirmed radio settings hold only what a start may write. */
bool radio_settings_valid(const RadioInput& radio);

/** @brief The options @p radio adds after every other: the last of a kind is the one that counts. */
std::vector<Text> radio_settings_args(const RadioInput& radio);

/* ---- Files ---- */

/** @brief Whether @p path names one of the two files of an I/Q capture, .iq or .iq.json, in any case. */
bool iq_capture_name(const Text& path);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_FIELDS_H */
