// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_systems_list.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

/* What is told of one system. */
struct Told {
    Text name;
    OwnReceiver receiver;
    bool is_from_terminal = false;
};

/* How many systems of one name have one receiver, and how many of them are from the terminal. */
struct Copies {
    int here = 0;
    int from_terminal = 0;
};

/* The systems of one name. */
struct Namesakes {
    /* What each receiver is called, by what it is: one address can be written in two ways. */
    std::map<Text, std::string> receivers;
    /* By what their receivers are called, since two that are called the same tell nothing apart. */
    std::map<std::string, Copies> copies;
};

Told
told_of(const Row& row) {
    const StoredSystem system = read_system(row.fields);
    Told out;
    out.name = dsd_session::lower_ascii(system.name);
    out.receiver = own_receiver(system);
    out.is_from_terminal = text_of(value_in(row.fields, u"addedBy")) == u"terminal";
    return out;
}

} // namespace

std::vector<std::string>
told_apart(const std::vector<Row>& systems) {
    std::vector<Told> all;
    std::transform(systems.begin(), systems.end(), std::back_inserter(all), told_of);
    std::map<Text, Namesakes> named;
    for (Told& one : all) {
        Namesakes& namesakes = named[one.name];
        one.receiver.text = namesakes.receivers.emplace(one.receiver.identity, one.receiver.text).first->second;
        Copies& copies = namesakes.copies[one.receiver.text];
        ++copies.here;
        copies.from_terminal += one.is_from_terminal ? 1 : 0;
    }
    std::vector<std::string> out;
    std::transform(all.begin(), all.end(), std::back_inserter(out), [&named](const Told& one) {
        const std::map<std::string, Copies>& receivers = named[one.name].copies;
        const Copies& copies = receivers.at(one.receiver.text);
        std::string text = receivers.size() > 1 ? one.receiver.text : std::string();
        if (one.is_from_terminal && copies.here > 1 && copies.from_terminal == 1) {
            text += text.empty() ? "from the terminal" : ", from the terminal";
        }
        return text;
    });
    return out;
}

} // namespace dsd_library
