// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a list may show of a receiver. Whatever a record has in the place of a serial, a host or a path can be
 * anything, a name and a password too: every line that names a receiver has it from here.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECEIVER_SHOWN_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECEIVER_SHOWN_H_

#include <dsd-neo/app_control/session_input.h>
#include <string>

namespace dsd_session {
struct OpenedReceiver;
} // namespace dsd_session

namespace dsd_library {

using dsd_session::Text;

struct ShownReceiver {
    /** Whether a start takes its serial or its address. Else nothing of it may be shown. */
    bool is_known = false;
    /** Which one it is: its serial, "192.0.2.1:1234", a port, or the name of the file. Empty for the first one there is,
     * and for a path that is not shown (shown_file()). */
    Text which;
};

ShownReceiver shown_receiver(const dsd_session::OpenedReceiver& receiver);

/** @brief The name of the file at @p path, without what is behind a "?", which can be a key. Empty for a path with "//" in
 * it: that can be an address, with a password in any part of it. */
Text shown_file(const Text& path);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_RECEIVER_SHOWN_H_ */
