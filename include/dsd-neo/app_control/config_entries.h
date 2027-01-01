// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The user's config.ini and its profiles as entries of a list to start from.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_CONFIG_ENTRIES_H
#define DSD_NEO_APP_CONTROL_CONFIG_ENTRIES_H

#include <dsd-neo/runtime/config.h>
#include <string>
#include <vector>

namespace dsd_session {

/** One start: a config file as it is, or with one of its profiles. */
struct ConfigEntry {
    /** As dsd_start_policy::config_path takes it. */
    std::string path;
    /** Empty for the file as it is. */
    std::string profile;
    /** Why a start of it would be refused, to follow "it cannot start: "; empty when it loads whole. */
    std::string refusal;
    /** What it sets, UNSET for what it leaves open: an input without what it takes to open one, too. */
    dsdneoUserInputSource source = DSDCFG_INPUT_UNSET;
    dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
    /** Its output is "null": nothing of it is heard. */
    bool silent = false;
};

/**
 * @brief The entries of the config file that DSD_NEO_CONFIG names, as a session would read it, else of the one at the
 * default path: the file first, then its profiles in their order.
 *
 * One that sets neither an input nor a mode is left out, for that is no start. One that does not load whole is there with
 * its refusal; of a file that does not, the profiles are not looked for. No file at the default path is no entry. What a
 * start checks only once the file is loaded, as an input whose name begins with '-', it refuses then, and is not told
 * here.
 *
 * Loads the file anew for each profile, and the loader logs what it has to say each time. Not for the thread that
 * draws or decodes. Nothing is written.
 */
std::vector<ConfigEntry> config_entries();

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_CONFIG_ENTRIES_H */
