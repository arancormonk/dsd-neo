// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "start_prompt.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/core/utf16.h>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "dsd-neo/app_control/session_input.h"
#include "dsd-neo/app_control/stored_record.h"

namespace dsd_cli {

namespace {

using dsd_library::shown_text;
using dsd_library::StartEntry;

/* The columns of a line, without the two blanks between them: the longest mode is "P25 LSM trunked", and the longest
   time "23 months ago". A name gets what these leave. */
constexpr int kNumber = 4;
constexpr int kMode = 15;
constexpr int kReceiver = 7;
constexpr int kHeard = 13;
constexpr int kBlanks = 5 * 2;

/* @p text with blanks up to @p width columns, of which it takes @p used. */
std::string
filled(const std::string& text, int used, int width) {
    return text + std::string(static_cast<std::size_t>(std::max(width - used, 0)), ' ');
}

/* @p text without blanks at its ends. */
std::string
trimmed(const std::string& text) {
    const char* const blanks = " \t\r\n";
    const std::size_t first = text.find_first_not_of(blanks);
    return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(blanks) - first + 1);
}

/* @p hz in MHz with @p decimals of its six digits after the point. */
std::string
megahertz(std::uint32_t hz, int decimals) {
    if (hz == 0U) {
        return {};
    }
    std::string rest = std::to_string(hz % 1000000U);
    rest.insert(0, 6 - rest.size(), '0');
    return std::to_string(hz / 1000000U) + '.' + rest.substr(0, static_cast<std::size_t>(decimals));
}

/* How many digits after the point @p hz needs. */
int
decimals_of(std::uint32_t hz) {
    int decimals = 6;
    for (std::uint32_t rest = hz % 1000000U; decimals > 0 && rest % 10U == 0U; rest /= 10U) {
        --decimals;
    }
    return decimals;
}

/* The number that @p text is, 0 for none; the largest when it is larger. */
std::size_t
number_in(const std::string& text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
        return 0;
    }
    return std::accumulate(text.begin(), text.end(), std::size_t{0}, [](std::size_t sum, char digit) {
        return std::min<std::size_t>(sum * 10U + static_cast<std::size_t>(digit - '0'), 1000000U);
    });
}

} // namespace

std::uint32_t
next_character(const std::string& text, std::size_t* at) {
    const std::size_t length = dsd_utf8_sequence_len(&text[*at], text.size() - *at);
    std::uint32_t scalar = static_cast<unsigned char>(text[(*at)++]);
    if (length > 1) {
        scalar &= 0x7FU >> length;
        for (std::size_t i = 1; i < length; ++i) {
            scalar = (scalar << 6U) | (static_cast<unsigned char>(text[(*at)++]) & 0x3FU);
        }
    }
    return scalar;
}

StartPrompt::StartPrompt(const std::vector<StartEntry>& entries, std::int64_t now, Columns columns)
    : m_entries(entries), m_now(now), m_columns(std::move(columns)), m_listed(entries.size()) {
    std::iota(m_listed.begin(), m_listed.end(), std::size_t{0});
    m_decimals = std::accumulate(entries.begin(), entries.end(), m_decimals, [](int most, const StartEntry& entry) {
        return std::max(most, decimals_of(entry.hz));
    });
    show_page("");
}

int
StartPrompt::width_of(const std::string& text) const {
    int width = 0;
    for (std::size_t at = 0; at < text.size();) {
        width += m_columns(next_character(text, &at));
    }
    return width;
}

/* @p text in just @p width columns: filled with blanks, or its beginning and its end with "..." between them, since two
   names can differ in the end alone. */
std::string
StartPrompt::fitted(const std::string& text, int width) const {
    const int whole = width_of(text);
    if (whole <= width) {
        return filled(text, whole, width);
    }
    const int room = width - 3;
    const int last = room / 2;
    std::size_t end = 0;   /* of the beginning */
    std::size_t again = 0; /* where the end begins */
    int passed = 0;
    int used = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t here = at;
        const int columns = m_columns(next_character(text, &at));
        if (end == here && passed + columns <= room - last) {
            end = at;
            used = passed + columns;
        }
        if (again == 0 && columns > 0 && whole - passed <= last) {
            again = here;
            used += whole - passed;
        }
        passed += columns;
    }
    const std::string cut = text.substr(0, end) + "..." + (again > 0 ? text.substr(again) : std::string());
    return filled(cut, used + 3, width);
}

/* @p text, in the middle of a sentence. */
std::string
StartPrompt::short_text(const std::string& text) const {
    constexpr int kMost = 24;
    return width_of(text) > kMost ? fitted(text, kMost) : text;
}

/* The name of @p entry in @p width columns. Of a config the name of its file gives way first: what tells two apart is
   their profiles. */
std::string
StartPrompt::name_of(const StartEntry& entry, int width) const {
    const std::string whole = entry.name.empty() ? "(no name)" : shown_text(entry.name);
    const std::string profile = shown_text(dsd_library::text_from_utf8(entry.config_profile));
    if (profile.empty() || width_of(whole) <= width || profile.size() >= whole.size()) {
        return fitted(whole, width);
    }
    const std::string file = whole.substr(0, whole.size() - profile.size()); /* with the colon */
    const int file_width = std::min(width_of(file), width / 2);
    return fitted(file, file_width) + fitted(profile, width - file_width);
}

std::string
StartPrompt::line_of(std::size_t place) const {
    const StartEntry& entry = m_entries[place];
    const std::string number = std::to_string(place + 1);
    const std::string frequency = megahertz(entry.hz, m_decimals);
    const std::string mode = shown_text(entry.mode);
    const std::string reason = shown_text(entry.obstacle);
    const int frequency_width = 5 + m_decimals; /* four digits and the point */
    const int name_width = kWidth - kNumber - kMode - frequency_width - kReceiver - kHeard - kBlanks;
    std::string line = std::string(number.size() < kNumber ? kNumber - number.size() : 0, ' ') + number + "  "
                       + name_of(entry, name_width) + "  ";
    /* A reason comes after the last column that the entry has. */
    if (!reason.empty() && mode.empty()) {
        line += reason;
    } else if (!reason.empty()) {
        line += fitted(mode, kMode) + "  " + reason;
    } else {
        line += fitted(mode, kMode) + "  " + filled("", static_cast<int>(frequency.size()), frequency_width) + frequency
                + "  " + fitted(shown_text(entry.receiver), kReceiver) + "  "
                + (entry.kind == dsd_library::StartKind::Config ? "" : dsd_library::heard_ago(entry.last_heard, m_now));
    }
    if (!reason.empty() && width_of(line) > kWidth) {
        line.replace(line.size() - reason.size(), reason.size(), '\n' + std::string(kNumber + 2, ' ') + reason);
    }
    /* No line ends in blanks, before a reason on a line of its own neither. */
    const std::size_t first_end = std::min(line.find('\n'), line.size());
    const std::size_t last = line.find_last_not_of(' ', first_end == 0 ? 0 : first_end - 1);
    line.replace(last + 1, first_end - last - 1, "");
    if (!entry.apart.empty()) { /* what tells it from another of its name, on a line of its own */
        const std::string apart = shown_text(entry.apart);
        const int room = kWidth - kNumber - 2;
        line += '\n' + std::string(kNumber + 2, ' ') + (width_of(apart) > room ? fitted(apart, room) : apart);
    }
    return line + '\n';
}

/* How many lines of the screen @p text takes. */
std::size_t
StartPrompt::rows_of(const std::string& text) const {
    std::size_t rows = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = text.find('\n', at);
        rows += static_cast<std::size_t>(std::max(width_of(text.substr(at, end - at)) - 1, 0) / kWidth + 1);
        at = end + 1;
    }
    return rows;
}

void
StartPrompt::show_page(const std::string& said) {
    m_enter = m_listed[m_first]; /* never one that is not on the screen */
    m_text = said + (m_search.empty() ? "Your systems" : "With \"" + m_search + "\" in the name");
    m_text += " (Enter for " + std::to_string(m_enter + 1) + ", n for something new, part of a name to search):\n";
    std::size_t rows = 0;
    for (m_shown = m_first; m_shown < m_listed.size(); ++m_shown) {
        const std::string line = line_of(m_listed[m_shown]);
        rows += rows_of(line);
        if (rows > kPage && m_shown > m_first) {
            break;
        }
        m_text += line;
    }
    if (m_shown < m_listed.size()) {
        m_text += "      m for " + std::to_string(m_listed.size() - m_shown) + " more\n";
    }
}

Chosen
StartPrompt::choose(std::size_t place) {
    const StartEntry& entry = m_entries[place];
    if (entry.obstacle.empty()) {
        m_choice = place;
        return Chosen::Entry;
    }
    show_page(std::to_string(place + 1) + " cannot start here: " + shown_text(entry.obstacle) + ".\n");
    return Chosen::AskAgain;
}

Chosen
StartPrompt::answer(const std::string& typed) {
    const std::string asked = trimmed(typed);
    if (asked.empty()) {
        return choose(m_enter);
    }
    if (asked == "n" || asked == "N") {
        return Chosen::SomethingNew;
    }
    if ((asked == "m" || asked == "M") && m_shown < m_listed.size()) {
        m_first = m_shown;
        show_page("");
        return Chosen::AskAgain;
    }
    const std::size_t number = number_in(asked);
    if (number >= 1 && number <= m_entries.size()) {
        return choose(number - 1);
    }
    const dsd_library::Text part = dsd_library::text_from_utf8(asked);
    std::vector<std::size_t> found = dsd_library::entries_with(m_entries, part);
    const std::string nothing =
        found.empty() ? "Nothing has \"" + short_text(shown_text(part)) + "\" in its name.\n" : "";
    m_search = found.empty() ? "" : short_text(shown_text(part));
    if (found.empty()) { /* all of it again */
        found.resize(m_entries.size());
        std::iota(found.begin(), found.end(), std::size_t{0});
    }
    m_listed = std::move(found);
    m_first = 0;
    show_page(nothing);
    return Chosen::AskAgain;
}

} // namespace dsd_cli
