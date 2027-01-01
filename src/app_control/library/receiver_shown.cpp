// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "receiver_shown.h"

#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>

#include "../session/text_rules.h"

namespace dsd_library {

namespace {

/* Whether a start takes the serial or the address of @p receiver. */
bool
is_taken(const dsd_session::OpenedReceiver& receiver) {
    if (receiver.source == u"usb") {
        return receiver.serial.empty() || dsd_session::rtl_serial_valid(receiver.serial);
    }
    if (receiver.source == u"airspy") {
        return dsd_session::airspy_serial_valid(receiver.serial);
    }
    return (receiver.source != u"rtltcp" && receiver.source != u"tcp")
           || dsd_session::endpoint_error(receiver.host, {true, 1}) == dsd_session::MessageId::None;
}

} // namespace

Text
shown_file(const Text& path) {
    if (path.find(u"//") != Text::npos) {
        return {};
    }
    const Text file = path.substr(0, path.find(u'?'));
    return file.substr(file.find_last_of(u"/\\") + 1);
}

ShownReceiver
shown_receiver(const dsd_session::OpenedReceiver& receiver) {
    ShownReceiver out;
    out.is_known = is_taken(receiver);
    if (!out.is_known) {
        return out;
    }
    if (receiver.file_path.present) {
        out.which = shown_file(receiver.file_path.text);
        return out;
    }
    const Text port = receiver.port > 0 ? dsd_session::number(receiver.port) : Text();
    out.which = receiver.host.empty() ? receiver.serial + port : receiver.host + u':' + port;
    return out;
}

} // namespace dsd_library
