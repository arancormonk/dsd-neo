// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What a start of a saved system takes from the library, and why there is none: for the start itself
 * (library_session.cpp) and for the list that says so before (start_list.cpp). A start of a scan list shares the
 * settings with it and has a plan of its own (scan_plan.cpp). */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_START_PLAN_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_START_PLAN_H_

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <vector>

namespace dsd_library {

class Library;
struct Row;
struct StoredSettings;

struct StartPlan {
    dsd_session::SystemInput system;
    std::vector<dsd_session::DmrChannel> channels;
    /** Of a program that writes the options of its own itself. Without the folder of the recordings. */
    dsd_session::StartPrefs prefs;
    /** The profile's record in the library; null for none. */
    const Row* profile = nullptr;
};

/** @brief The shared settings as a start takes them, of a saved system or of a scan list: for a program that writes the
 * options of its own itself. Without the folder of the recordings. */
dsd_session::StartPrefs start_prefs(const StoredSettings& settings);

/** @brief Works out in @p plan what a start of the system @p row of @p library takes, in the order of the window: what
 * cannot be read, the site, the receiver and the input, the profile. @return Why it cannot start. */
dsd_session::Message plan_start(const Library& library, const Row& row, StartPlan* plan);

/** @brief The arguments of @p plan in @p args, whose old ones are wiped, or why there are none. */
dsd_session::Message plan_arguments(const StartPlan& plan, std::vector<dsd_session::Text>* args);

/** @brief What a start of @p row would say first, before anything is made for it. */
dsd_session::Message start_refusal(const Library& library, const Row& row);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_START_PLAN_H_ */
