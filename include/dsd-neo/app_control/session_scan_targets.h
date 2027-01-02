// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The file of targets a scan reads (docs/csv-formats.md), made from the entries of a scan list.
 *
 * Nothing here opens, writes or looks for a file: who writes the text and where is the caller's.
 * The window calls it through src/ui/qt/scan_list_targets.h.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_SCAN_TARGETS_H
#define DSD_NEO_APP_CONTROL_SESSION_SCAN_TARGETS_H

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <vector>

namespace dsd_session {

struct StartPrefs;

/** A sentence about a scan list or one of its entries. */
struct ScanNote {
    Message message;
    /** The name of the entry it is about, or its frequency ("155.5 MHz") when it has none; a frontend shows it with ": "
        before the sentence. Not present for one about the whole list or an entry that names nothing. */
    OptionalText name;
};

/** A target that demodulates an analog signal. */
struct AnalogScanTarget {
    /** What a sentence calls it. */
    Text label;
    /** The dsd_analog_demod it runs. */
    int kind = 0;
    /** Its own channel width in Hz; 0 for none. */
    int width_hz = 0;
};

/** What build_scan_targets() gives. */
struct BuiltScanTargets {
    BuiltScanTargets() = default;
    BuiltScanTargets(BuiltScanTargets&&) = default;
    BuiltScanTargets(const BuiltScanTargets&) = delete;
    BuiltScanTargets& operator=(const BuiltScanTargets&) = delete;
    BuiltScanTargets& operator=(BuiltScanTargets&&) = delete;
    /** Overwrites the text of the file. */
    ~BuiltScanTargets();

    /** The file, in UTF-8. It can hold keys: never show it. */
    std::string csv;
    /** Why there is no file; its message is None when there is one. Only the warnings are given with it, and whose it
     * is. */
    ScanNote refusal;
    /** The entry that is refused, by its place in the list; -1 when it is none of them. Given with a refusal too. */
    int refused_entry = -1;
    std::vector<ScanNote> warnings;
    /** The files the list and its targets name, each once, as they are written. Nobody has looked for them. */
    std::vector<Text> paths;
    /** The entry that names each of @c paths first, by its place in the list; -1 for the list itself. */
    std::vector<int> path_entries;
    /** The frequency field of the first target, for ScanTargets::first_freq_mhz. */
    Text first_freq_mhz;
    /** The frequency of each target, in the order of the rows. */
    std::vector<std::uint32_t> target_hz;
    /** The analog ones, for analog_rate_warning(). */
    std::vector<AnalogScanTarget> analog;
    /** Whether one of the targets is TETRA DMO, for ScanTargets::tetra. */
    bool tetra = false;
};

/**
 * @brief The targets of @p list's entries that are switched on, or why they cannot be written.
 *
 * A squelch goes to a row as the row can run it, so that a saved one never refuses the list (issue #899): a dynamic one
 * becomes "off" in a digital row, which a level among the session's extra options must not gate either, and "auto" in an
 * AM one, as the engine runs it there; a level becomes whole dB, with a warning when that is not the level itself. A row
 * without one takes the session's, an analog one the app's default (--squelch-analog-default) while nothing sets one.
 *
 * As in build_start(), what is dropped is erased, but not every shorter-lived text.
 */
BuiltScanTargets build_scan_targets(const ScanTargetsInput& list);

/** @brief The first entry of @p list that is switched on and whose decryption profile build_scan_targets() would refuse:
 * it is a vendor's, or made for another protocol. Without a message when there is none. */
ScanNote scan_profile_refusal(const ScanTargetsInput& list);

/** @brief Why no scan can run with the settings of @p list, whatever its targets, those of an imported file included:
 * ScanListSource, TargetTiming, TargetPath or None. */
MessageId scan_list_error(const ScanTargetsInput& list);

/** @brief Whether @p uid can name a scan list's files: 1 to 63 letters, digits, "_" and "-". */
bool scan_list_id_valid(const Text& uid);

/**
 * @brief The name, without ".csv", of the file that the decoder is given for the list @p name. The decoder calls the
 * list by it.
 *
 * Path separators, control characters, "$" and the characters that Android or Windows refuse in a file name become "_",
 * and so does a "~" or "." at the start. Blanks around it and dots at the end are dropped, a Windows device name gets a
 * "_", and it is cut to the bytes that the decoder names a list by, whole characters only. "list N", with @p position,
 * when nothing is left.
 */
Text scan_list_file_stem(const Text& name, int position);

/** @brief AirspyRange for the first of @p hz that an Airspy cannot tune, when @p source is one; else None. */
Message airspy_target_error(const Text& source, const std::vector<std::uint32_t>& hz);

/** @brief ScanRateSkip or ScanRateSkips when the decoder would skip some of @p targets at every visit, for the rate
 * that @p tuner runs at cannot filter their width; else None. The rest of the list still scans.
 * @param tetra Whether a target of the session is TETRA DMO. */
Message analog_rate_warning(const TunerInput& tuner, bool tetra, const StartPrefs& prefs,
                            const std::vector<AnalogScanTarget>& targets);

/** @brief Whether a cell of the file can hold @p path: it has no comma, quote, line break or NUL. */
bool scan_path_fits(const Text& path);

/** @brief The name an entry or a saved system goes by (issue #782): @p name without the blanks around it, or without one
 * @p label, its protocol's, and @p freq_mhz: "DMR · 455.5000 MHz". One of the two when the other is empty. */
Text scan_entry_name(const Text& name, const Text& label, const Text& freq_mhz);

/** One use of an analog width option among extra options. */
struct AnalogWidthOption {
    /** Its value; 0 when that is not one to nine digits. */
    int hz = 0;
    /** The words it takes: 2 for "--name N", 1 for "--name=N" or without a value. */
    std::size_t words = 0;
};

/** @brief Every use of the width option of @p kind (dsd_analog_demod: --am-bandwidth-hz, else --nfm-bandwidth-hz) in
 * @p options, in order. The last one counts on a command line. @p word_count gets the number of words unless it is null. */
std::vector<AnalogWidthOption> analog_width_options(const Text& options, int kind, std::size_t* word_count);

/** @brief The channel width in Hz that a saved analog system of @p kind takes into a scan list: its @p extra_args have to
 * be that one option, with a width the engine takes. 0 for anything else, which a list refuses. */
int saved_analog_width_hz(const Text& extra_args, int kind);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_SCAN_TARGETS_H */
