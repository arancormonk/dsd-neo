// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Reads typed options as the decoder reads its command line, by the parser's own tables.
 *
 * The decoder reads twice. Its long options come out of the whole list first, each with its value, up to a "--" that is
 * no value. getopt then reads what is left as groups of short options.
 *
 * Three questions are asked of that second reading, and each stops where its answer is known:
 *
 *                         an unknown long option    a word that is no option    "--"
 *   read_options()        is named, and ends it     is skipped                  ends it
 *   options_incomplete()  is skipped                is skipped                  is found by the first reading
 *   hides_what_follows()  ends it: no               ends it: yes                is found by options_incomplete()
 *
 * An unknown short option ends all three, since the decoder refuses it.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_SESSION_OPTION_WALK_H_
#define DSD_NEO_SRC_APP_CONTROL_SESSION_OPTION_WALK_H_

#include <cstddef>
#include <dsd-neo/app_control/session_input.h>
#include <string>
#include <vector>

namespace dsd_session {

/** The options found in a list of words. */
struct OptionReading {
    /** A long option as typed, with its "=value" if it has one; a short one as "-" and its letter. */
    std::vector<Text> names;
    /** The values given to -i and to -f, in order. */
    std::vector<Text> inputs;
    std::vector<Text> modes;
};

/** @brief The options the decoder reads in @p given. */
OptionReading read_options(const std::vector<Text>& given);

/** @brief Whether @p given holds a "--" that is no value, or ends with an option that still waits for its value. */
bool options_incomplete(const std::vector<Text>& given);

/** @brief Whether options written after @p given might not be read: options_incomplete(), or a word that is no option,
 * where a getopt may stop. */
bool hides_what_follows(const std::vector<Text>& given);

/** @brief Where the first reading of @p args ends: the place of the first "--" that is no value, or the size. */
std::size_t long_options_end(const std::vector<Text>& args);

/** @brief Whether the short option @p letter takes a value. */
bool short_option_takes_value(char16_t letter);

} // namespace dsd_session

#endif /* DSD_NEO_SRC_APP_CONTROL_SESSION_OPTION_WALK_H_ */
