// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a saved system or a scan list gives a start, one member per field, each already read the way its rule
 * reads it.
 *
 * A field is read where the record comes from: the window's rows are read by src/ui/qt/session_input_qt.cpp, with the
 * expressions the window's own start uses. These structs keep what the rules tell apart: a field left out from an
 * empty one, a number that could not be read from none, a value's text from its number.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_INPUT_H
#define DSD_NEO_APP_CONTROL_SESSION_INPUT_H

#include <cstddef>
#include <string>
#include <vector>

namespace dsd_session {

/** UTF-16 code units, whole or not: a stored text can hold half of a surrogate pair. */
using Text = std::u16string;

/** A text that may be left out, which is not the same as empty. */
struct OptionalText {
    bool present = false;
    Text text;
};

/** A whole number within int; not valid when the field is left out or holds none. */
struct OptionalInt {
    bool valid = false;
    int value = 0;
};

/** A number, which may still be infinite or NaN; not valid when the field is left out or holds none. */
struct OptionalReal {
    bool valid = false;
    double value = 0.0;
};

/** A network port. Two readings that can differ: a value the port rule refuses can still have a number. */
struct PortInput {
    /** Whether the port rule takes it: decimal digits or an exactly whole number, from 1 to 65535. */
    bool valid = false;
    /** The number an input spec is written with, 0 for none. */
    int number = 0;
};

/** The bias tee: -1 follows the app, 0 is off, 1 is on. A store older than those three holds a yes or no. */
struct BiasTeeInput {
    /** Whether the value is a yes or no, then in `on`. */
    bool is_bool = false;
    bool on = false;
    OptionalInt number;
};

/** The Airspy settings, in the order a start names them. */
constexpr const char* kAirspyKeys[] = {"serial",         "sample_rate", "gain_mode",  "sensitivity_gain",
                                       "linearity_gain", "lna_gain",    "mixer_gain", "vga_gain",
                                       "lna_agc",        "mixer_agc",   "bias_tee"};
constexpr std::size_t kAirspyKeyCount = sizeof(kAirspyKeys) / sizeof(kAirspyKeys[0]);

struct AirspyInput {
    /** One for each of kAirspyKeys. One left out runs at the engine's default; the engine refuses an empty one. */
    OptionalText settings[kAirspyKeyCount];
    /** Whether the serial was stored as text. One that was not names no Airspy, whatever its text reads. */
    bool serial_is_text = false;
    /** The gain mode as an app receiver's is written and as two lists' are compared, where the reader maps letters itself;
        empty for airspy_value(). */
    Text gain_mode;
};

/** The receiver and its tuning, which a system and a scan list share. */
struct TunerInput {
    /** "usb", "airspy", "rtltcp", "udp", "tcp" or "file". */
    Text source;
    /** Whether the source was stored as text: a scan list's endpoint is checked only then. */
    bool source_is_text = false;
    Text host;
    PortInput port;
    Text rtl_serial;
    AirspyInput airspy;
    OptionalInt gain_db;
    OptionalInt bandwidth_khz;
    BiasTeeInput bias_tee;
    Text ppm;
    Text freq_mhz;
    /** The app receiver has replaced this record's own. */
    bool app_receiver = false;
};

/** The radio settings confirmed while listening, which a start writes last. */
struct RadioInput {
    bool given = false;
    /** Whether they are a set of named settings; anything else is refused. */
    bool is_map = false;
    /** Whether they name a setting other than the three below. */
    bool unknown_key = false;
    OptionalText decode_flag;
    /** Checked by its text and written by its number, which can differ. */
    OptionalText modulation;
    int modulation_number = 0;
    OptionalText squelch;
};

/** One range of a Signal search. */
struct SearchRange {
    bool enabled = false;
    Text name;
    OptionalReal start_mhz;
    OptionalReal end_mhz;
};

/** What a decryption profile adds to a start. */
struct ProfileInput {
    Text protocol;
    Text keys_hex_csv;
    Text keys_dec_csv;
    Text dmr_tg_key_csv;
    Text reference;
    /** A profile made from a system's own older key fields, which fits any protocol. */
    bool legacy = false;
    bool dmr_tg_key_clear = false;
    bool clear_keys = false;
    OptionalInt force;
    std::vector<Text> vendor_args;
    /** Where its key comes from ("direct", "vendor"). A scan alone asks. */
    Text mode;
};

/** A saved system, with what a start adds to it: the receiver, the search ranges, the decryption profile. */
struct SystemInput {
    TunerInput tuner;
    Text name;
    Text file_path;
    Text hangtime;
    Text extra_args;
    OptionalText decode_flag;
    bool trunking = false;
    Text channel_csv;
    Text group_csv;
    Text key_csv;
    bool key_csv_hex = false;
    Text bandplan_csv;
    Text source_csv;
    Text key_type;
    Text key_value;
    /** Left out is 0; stored and unreadable is refused. */
    OptionalInt force_key = {true, 0};
    ProfileInput profile;
    RadioInput radio;
    Text dmr_overrides_path;
    bool signal_search = false;
    std::vector<SearchRange> search_ranges;
};

/** A scan list: its tuner and the options of its scan. The three tuner texts are what its number check reads: "-1" for
    a field left out, empty for a stored null. */
struct ScanListInput {
    TunerInput tuner;
    Text file_path;
    Text group_csv;
    Text source_csv;
    Text gain_text;
    Text bandwidth_text;
    Text bias_text;
    /** The number decides whether the option is written, the text is what it is written with. */
    OptionalInt dwell_ms;
    OptionalInt hold_ms;
    Text dwell_text;
    Text hold_text;
    bool voice_only = false;
    bool skip_silent = false;
};

/** A number of a scan entry: checked by the number its text reads as, and written as the number it is. The two differ
    for a value that is neither a number nor a text. */
struct ScanNumber {
    OptionalInt checked;
    int written = 0;
};

/** What an entry of a scan list names. */
enum class ScanEntryKind {
    /** Neither a saved system nor a frequency. */
    None,
    /** A saved system that is not there. */
    MissingSystem,
    /** A saved system or a frequency, both in ScanEntryInput::system. */
    Target,
};

/** One entry of a scan list, as build_scan_targets() reads it. */
struct ScanEntryInput {
    Text id;
    ScanEntryKind kind = ScanEntryKind::None;
    bool enabled = true;
    /** The saved system with the decryption the entry chooses in place of its own. For a frequency entry a system that
        is not trunked, with the entry's name, frequency and decryption and the decode flag of its protocol, which is
        empty for one the table does not have. */
    SystemInput system;
    /** The system's own gain, for an entry whose gain is -1. */
    ScanNumber system_gain_db = {{true, -1}, -1};
    ScanNumber gain_db = {{true, -1}, -1};
    ScanNumber dwell_ms = {{true, 0}, 0};
    ScanNumber hold_ms = {{true, 0}, 0};
    Text modulation;
};

/** A scan list as its file of targets is written from it. */
struct ScanTargetsInput {
    /** As in TunerInput; empty when it was not stored as text. */
    Text source;
    /** The number its text reads as. */
    OptionalInt dwell_ms = {true, 0};
    OptionalInt hold_ms = {true, 0};
    Text group_csv;
    Text source_csv;
    std::vector<ScanEntryInput> entries;
};

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_INPUT_H */
