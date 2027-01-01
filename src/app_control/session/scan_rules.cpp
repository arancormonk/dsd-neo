// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <iterator>
#include <string>
#include <vector>

#include "text_rules.h"

namespace dsd_session {

namespace {

/* ---- The name of a list's file ---- */

/* One that a file name cannot hold on Android or Windows, that would make it a path, or that the decoder expands in a
   path. */
bool
is_unsafe(char16_t unit) {
    static const Text refused = u"/\\<>:\"|?*$";
    return unit < 0x20 || unit == 0x7F || refused.find(unit) != Text::npos;
}

bool
is_high_surrogate(char16_t unit) {
    return unit >= 0xD800 && unit <= 0xDBFF;
}

/* @p stem cut to what the decoder names a list by, never inside a character, and without the dots and blanks at the end
   that no Windows file name has. */
Text
fit(const Text& stem) {
    Text out;
    std::size_t used = 0;
    for (std::size_t i = 0; i < stem.size();) {
        const Text character = stem.substr(i, is_high_surrogate(stem[i]) ? 2 : 1);
        used += c_text(character).size();
        if (used >= DSD_TRUNK_SCAN_LIST_NAME_SIZE) {
            break;
        }
        out += character;
        i += character.size();
    }
    out.erase(out.find_last_not_of(u". ") + 1);
    return out;
}

/* A Windows device name is one whatever follows its first dot, and blanks before that dot do not count: "CON.local" is
   CON. It gets a "_" then. */
Text
avoid_device(Text stem) {
    const Text head = stem.substr(0, stem.find(u'.'));
    const std::size_t size = head.find_last_not_of(u' ') + 1;
    const Text device = upper_ascii(head.substr(0, size));
    const Text port = device.substr(0, 3);
    static constexpr char16_t kRaised[] = {u'\u00B9', u'\u00B2', u'\u00B3'};
    const bool numbered = device.size() == 4 && (port == u"COM" || port == u"LPT")
                          && ((device[3] >= u'1' && device[3] <= u'9')
                              || std::find(std::begin(kRaised), std::end(kRaised), device[3]) != std::end(kRaised));
    if (numbered || device == u"CON" || device == u"PRN" || device == u"AUX" || device == u"NUL") {
        stem.insert(size, 1, u'_');
    }
    return stem;
}

/* The width of @p kind that the app's extra options set for the session, 0 for none. */
int
session_width_hz(const StartPrefs& prefs, int kind) {
    const std::vector<AnalogWidthOption> found = analog_width_options(scan_extras(prefs.extra_args), kind, nullptr);
    return found.empty() ? 0 : found.back().hz;
}

} // namespace

bool
scan_list_id_valid(const Text& uid) {
    return !uid.empty() && uid.size() <= 63 && std::all_of(uid.begin(), uid.end(), [](char16_t c) {
        return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || c == u'_'
               || c == u'-';
    });
}

Text
scan_list_file_stem(const Text& name, int position) {
    Text stem = name;
    std::replace_if(stem.begin(), stem.end(), is_unsafe, u'_');
    stem = fit(avoid_device(fit(trim(stem))));
    /* The decoder reads a "~" at the start as the home folder, and a "." there hides the file. */
    if (!stem.empty() && (stem[0] == u'~' || stem[0] == u'.')) {
        stem[0] = u'_';
    }
    return stem.empty() ? u"list " + number(position) : stem;
}

Message
airspy_target_error(const Text& source, const std::vector<std::uint32_t>& hz) {
    const auto outside = std::find_if(hz.begin(), hz.end(), [](std::uint32_t f) { return !airspy_tunes(f); });
    if (source != u"airspy" || outside == hz.end()) {
        return {};
    }
    char mhz[32];
    (void)std::snprintf(mhz, sizeof mhz, "%u.%06u", static_cast<unsigned>(*outside / 1000000U),
                        static_cast<unsigned>(*outside % 1000000U));
    return {MessageId::AirspyRange, {u"A target at " + from_c_text(mhz) + u" MHz"}};
}

Message
analog_rate_warning(const TunerInput& tuner, bool tetra, const StartPrefs& prefs,
                    const std::vector<AnalogScanTarget>& targets) {
    const int khz = scan_bandwidth_khz(tuner, tetra, prefs.bandwidth_khz);
    int skipped = 0;
    Text first;
    for (const AnalogScanTarget& target : targets) {
        int width = target.width_hz > 0 ? target.width_hz : session_width_hz(prefs, target.kind);
        /* An AM target always runs its channel filter; NFM without a width runs none, at any rate. */
        if (width <= 0 && target.kind == DSD_ANALOG_DEMOD_AM) {
            width = dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM);
        }
        Text why;
        if (width > 0 && !analog_width_fits(tuner.source, khz, target.kind, width, &why) && skipped++ == 0) {
            first = target.label + u": " + why;
        }
    }
    if (skipped == 0) {
        return {};
    }
    return skipped == 1 ? Message{MessageId::ScanRateSkip, {first}}
                        : Message{MessageId::ScanRateSkips, {first, number(skipped - 1)}};
}

EntryDecryption
entry_decryption(const Text& mode, const ScanProtocol* protocol) {
    if (protocol != nullptr && protocol->keys == ScanProtocolKeys::None) {
        return EntryDecryption::Nothing;
    }
    if (!scan_protocol_takes_keys(protocol) || mode == u"inherit") {
        return EntryDecryption::AsSaved;
    }
    return mode == u"profile" ? EntryDecryption::OwnProfile
           : mode == u"none"  ? EntryDecryption::NoKeys
                              : EntryDecryption::Unknown;
}

} // namespace dsd_session
