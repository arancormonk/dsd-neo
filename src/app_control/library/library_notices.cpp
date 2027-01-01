// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the programs say once about the library. Nothing is noted yet, so nothing is owed. */

#include <dsd-neo/app_control/library_notices.h>

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_message.h>
#include <vector>

namespace dsd_library {

dsd_session::Message
owners_said(Owners owners, const Pairing& data) {
    (void)data;
    return owners == Owners::Certain ? dsd_session::Message()
                                     : dsd_session::Message{dsd_session::MessageId::LibraryCannotRead, {}};
}

std::vector<Owed>
Library::owed(Program program, const Pairing& data, bool has_variable) const {
    (void)program;
    (void)data;
    (void)has_variable;
    (void)m_loaded;
    return {};
}

Saved
Library::told(Program program, const std::vector<Owed>& notices) {
    (void)program;
    (void)notices;
    Saved out;
    out.status = load();
    return out;
}

LeftOut
Library::left_out() const {
    (void)m_loaded;
    return {};
}

} // namespace dsd_library
