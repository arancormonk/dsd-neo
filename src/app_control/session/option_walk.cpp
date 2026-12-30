// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "option_walk.h"

#include <cstddef>
#include <cstring>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/runtime/cli.h>
#include <string>
#include <vector>

#include "text_rules.h"

namespace dsd_session {

namespace {

/* getopt's option string marks a value with ':', which is no option itself. */
bool
short_option_known(char16_t letter) {
    return letter != u'\0' && letter != u':' && letter < 0x80
           && std::strchr(dsd_cli_short_options(), static_cast<char>(letter)) != nullptr;
}

/* Whether @p word is no option: a lone "-" is none either. */
bool
is_operand(const Text& word) {
    return word.size() < 2 || word[0] != u'-';
}

bool
is_long(const Text& word) {
    return word.compare(0, 2, u"--") == 0;
}

/* One word of short options, such as "-ab" or "-c5". */
struct ShortGroup {
    /* Those the decoder knows, up to the first that takes a value or the first it does not know. */
    Text letters;
    bool unknown = false;
    /* The last letter's value: the rest of the word, or the next word when nothing is left of this one. */
    Text value;
    bool value_is_next = false;
};

ShortGroup
read_short_group(const Text& word) {
    ShortGroup group;
    for (std::size_t at = 1; at < word.size(); ++at) {
        if (!short_option_known(word[at])) {
            group.unknown = true;
            break;
        }
        group.letters += word[at];
        if (short_option_takes_value(word[at])) {
            group.value = word.substr(at + 1);
            group.value_is_next = group.value.empty();
            break;
        }
    }
    return group;
}

/* Whether a long option of @p arity takes the word at @p next for its value. */
bool
takes_next(dsd_cli_long_arity arity, const std::vector<Text>& given, std::size_t next) {
    return next < given.size()
           && (arity == DSD_CLI_LONG_NEXT || (arity == DSD_CLI_LONG_NEXT_NON_OPTION && given[next][0] != u'-'));
}

/* Whether @p word begins with "--" as the tables read it, where half of a surrogate pair is left out. */
bool
may_be_long(const Text& word) {
    int dashes = 0;
    for (const char16_t unit : word) {
        if (unit == u'-') {
            ++dashes;
        } else if (unit < 0xD800 || unit > 0xDFFF) {
            break;
        }
        if (dashes == 2) {
            return true;
        }
    }
    return false;
}

/* The first reading for read_options(): the long options go to @p names, and what is left for getopt comes back, a "--"
   and everything after it included. A missing value is no matter here. */
std::vector<Text>
take_long_options(const std::vector<Text>& given, std::vector<Text>* names) {
    std::vector<Text> rest;
    std::size_t next = 0;
    for (std::size_t i = 0; i < given.size(); i = next) {
        next = i + 1;
        if (given[i] == u"--") {
            rest.insert(rest.end(), given.begin() + static_cast<std::ptrdiff_t>(i), given.end());
            break;
        }
        const dsd_cli_long_arity arity = dsd_cli_long_option_arity(c_text(given[i]).c_str());
        if (arity == DSD_CLI_LONG_UNKNOWN) {
            rest.push_back(given[i]);
            continue;
        }
        names->push_back(given[i]);
        if (takes_next(arity, given, next)) {
            ++next;
        }
    }
    return rest;
}

/* The first reading for options_incomplete(): whether it finds a "--" that is no value, or a long option without the
   value it needs. What is left for getopt goes to @p rest. */
bool
long_options_incomplete(const std::vector<Text>& given, std::vector<Text>* rest) {
    std::size_t next = 0;
    for (std::size_t i = 0; i < given.size(); i = next) {
        next = i + 1;
        if (given[i] == u"--") {
            return true;
        }
        const std::string option = c_text(given[i]);
        const dsd_cli_long_arity arity = dsd_cli_long_option_arity(option.c_str());
        if (arity == DSD_CLI_LONG_UNKNOWN) {
            rest->push_back(given[i]);
        } else if (arity != DSD_CLI_LONG_ALONE) {
            if (next < given.size() && (arity == DSD_CLI_LONG_NEXT || given[next][0] != u'-')) {
                ++next;
            } else if (arity == DSD_CLI_LONG_NEXT || dsd_cli_long_option_value_optional(option.c_str()) == 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool
short_option_takes_value(char16_t letter) {
    return letter < 0x80 && dsd_cli_short_option_takes_value(static_cast<char>(letter)) != 0;
}

OptionReading
read_options(const std::vector<Text>& given) {
    OptionReading reading;
    const std::vector<Text> rest = take_long_options(given, &reading.names);
    std::size_t next = 0;
    for (std::size_t i = 0; i < rest.size(); i = next) {
        next = i + 1;
        if (is_operand(rest[i])) {
            continue;
        }
        if (is_long(rest[i])) {
            /* getopt takes an unknown one for the option '-'. It is named, so that it can still be refused. */
            if (rest[i] != u"--") {
                reading.names.push_back(rest[i]);
            }
            break;
        }
        ShortGroup group = read_short_group(rest[i]);
        for (const char16_t letter : group.letters) {
            reading.names.push_back(Text{u'-', letter});
        }
        if (group.unknown) {
            break;
        }
        if (group.value_is_next && next < rest.size()) {
            group.value = rest[next++];
        }
        if (!group.value.empty() && group.letters.back() == u'i') {
            reading.inputs.push_back(group.value);
        } else if (!group.value.empty() && group.letters.back() == u'f') {
            reading.modes.push_back(group.value);
        }
    }
    return reading;
}

bool
options_incomplete(const std::vector<Text>& given) {
    std::vector<Text> rest;
    if (long_options_incomplete(given, &rest)) {
        return true;
    }
    std::size_t next = 0;
    for (std::size_t i = 0; i < rest.size(); i = next) {
        next = i + 1;
        if (is_operand(rest[i]) || is_long(rest[i])) {
            continue;
        }
        const ShortGroup group = read_short_group(rest[i]);
        if (group.unknown) {
            return false;
        }
        if (group.value_is_next) {
            if (next == rest.size()) {
                return true;
            }
            ++next;
        }
    }
    return false;
}

bool
hides_what_follows(const std::vector<Text>& given) {
    if (options_incomplete(given)) {
        return true;
    }
    std::vector<Text> names;
    const std::vector<Text> rest = take_long_options(given, &names);
    std::size_t next = 0;
    for (std::size_t i = 0; i < rest.size(); i = next) {
        next = i + 1;
        if (is_operand(rest[i])) {
            return true;
        }
        if (is_long(rest[i])) {
            return false;
        }
        const ShortGroup group = read_short_group(rest[i]);
        if (group.unknown) {
            return false;
        }
        if (group.value_is_next) {
            ++next;
        }
    }
    return false;
}

std::size_t
long_options_end(const std::vector<Text>& args) {
    std::size_t next = 0;
    for (std::size_t i = 0; i < args.size(); i = next) {
        next = i + 1;
        if (args[i] == u"--") {
            return i;
        }
        /* Only the name of what may be a long option is converted: its value can be a key, attached or in the next. */
        const std::size_t equals = args[i].find(u'=');
        const dsd_cli_long_arity arity =
            may_be_long(args[i]) ? dsd_cli_long_option_arity(
                                       c_text(args[i].substr(0, equals == Text::npos ? equals : equals + 1)).c_str())
                                 : DSD_CLI_LONG_UNKNOWN;
        if (takes_next(arity, args, next)) {
            ++next;
        }
    }
    return args.size();
}

} // namespace dsd_session
