// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/cli.h>
#include <iterator>
#include <string>
#include <vector>

#include "start_parts.h"
#include "text_rules.h"

namespace dsd_session {

namespace {

/* The arguments as the decoder gets them, after the program's name. They hold keys, so every copy is erased when it
   goes. */
class Utf8Argv {
  public:
    explicit Utf8Argv(const std::vector<Text>& args) {
        static const char kProgram[] = "dsd-neo";
        /* A buffer stays where it is while the list grows within what is reserved. */
        m_buffers.reserve(args.size() + 1U);
        m_argv.reserve(args.size() + 2U);
        m_buffers.emplace_back(std::begin(kProgram), std::end(kProgram));
        m_argv.push_back(m_buffers.back().data());
        for (const Text& arg : args) {
            m_buffers.emplace_back(arg.size() * 3U + 1U, '\0');
            std::vector<char>& out = m_buffers.back();
            std::vector<std::uint16_t> units(arg.begin(), arg.end());
            const std::size_t length = dsd_utf16_to_utf8(units.data(), units.size(), out.data(), out.size());
            DSD_SECURE_ZERO(units.data(), units.size() * sizeof(std::uint16_t));
            if (length == DSD_UTF16_TO_UTF8_FAILED) {
                m_unreadable = true;
                return;
            }
            m_argv.push_back(out.data());
        }
        m_argv.push_back(nullptr);
    }

    Utf8Argv(const Utf8Argv&) = delete;
    Utf8Argv& operator=(const Utf8Argv&) = delete;

    ~Utf8Argv() {
        for (std::vector<char>& buffer : m_buffers) {
            DSD_SECURE_ZERO(buffer.data(), buffer.size());
        }
    }

    /* Whether an argument holds a NUL, which no C string can. It is then the last one read. */
    bool
    unreadable() const {
        return m_unreadable;
    }

    /* How many there are, the program's name included and the closing null pointer not. */
    int
    argc() const {
        return static_cast<int>(m_buffers.size());
    }

    char**
    argv() {
        return m_argv.data();
    }

  private:
    std::vector<std::vector<char>> m_buffers;
    std::vector<char*> m_argv;
    bool m_unreadable = false;
};

/* Whether argument @p index stands in @p run. The program's name is argument 0 and in no run. */
bool
in_run(const ArgRun& run, int index) {
    return index > 0 && static_cast<std::size_t>(index) > run.begin && static_cast<std::size_t>(index) <= run.end;
}

/* The typed field that argument @p index stands in, and its place there from 1 on in @p position; Item and 0 for any
   other argument. */
SessionArgsField
field_of(const ArgRuns& runs, int index, int* position) {
    const struct {
        const ArgRun& run;
        SessionArgsField field;
    } fields[] = {{runs.system, SessionArgsField::SystemExtras},
                  {runs.app, SessionArgsField::AppExtras},
                  {runs.decode_flag, SessionArgsField::DecodeFlag}};

    const auto* const holder = std::find_if(std::begin(fields), std::end(fields),
                                            [index](const auto& field) { return in_run(field.run, index); });
    *position = holder == std::end(fields) ? 0 : index - static_cast<int>(holder->run.begin);
    return holder == std::end(fields) ? SessionArgsField::Item : holder->field;
}

/* Whether the decoder's sentence names the argument by its position alone. */
bool
named_by_position(const dsd_cli_argv_check& check) {
    return check.status == DSD_CLI_ARGV_OPERAND || check.status == DSD_CLI_ARGV_UNKNOWN_LONG || check.option[0] == '\0';
}

/* Whether it gives the position beside the option's name. */
bool
gives_position(const dsd_cli_argv_check& check) {
    static const dsd_cli_argv_status kStatuses[] = {
        DSD_CLI_ARGV_BAD_NUMBER,           DSD_CLI_ARGV_CALC_UNPAIRED,    DSD_CLI_ARGV_BAD_KEY,
        DSD_CLI_ARGV_BAD_REFERENCE,        DSD_CLI_ARGV_BAD_PROFILE_NAME, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG,
        DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG};
    return std::find(std::begin(kStatuses), std::end(kStatuses), check.status) != std::end(kStatuses);
}

/* The decoder's sentence for @p check, the argument counted from the start of its field. An argument outside the typed
   fields has no place to give, and no sentence when the place is all the sentence has. */
Text
reason(dsd_cli_argv_check check, int position) {
    if (named_by_position(check) && position == 0) {
        return {};
    }
    if (named_by_position(check) || gives_position(check)) {
        check.index = position;
    }
    char text[256] = {};
    (void)dsd_cli_format_argv_refusal(&check, text, sizeof text);
    return from_c_text(text);
}

} // namespace

SessionArgsError
argv_error(const std::vector<Text>& args, const Text& decode_flag, const ArgRuns& runs, const std::string& config_path,
           ArgvFault* fault) {
    if (extra_incomplete(decode_flag)) {
        fault->field = SessionArgsField::DecodeFlag;
        return SessionArgsError::ExtraStructure;
    }
    Utf8Argv argv(args);
    dsd_cli_argv_check check{};
    if (argv.unreadable()) {
        check.index = argv.argc() - 1;
    } else if (dsd_cli_check_argv(argv.argc(), argv.argv(), &check) == DSD_CLI_ARGV_OK
               && dsd_cli_check_values(argv.argc(), argv.argv(), &check) == DSD_CLI_ARGV_OK
               && dsd_cli_check_profile_source(argv.argc(), argv.argv(), config_path.c_str(), 0, &check)
                      == DSD_CLI_ARGV_OK) {
        return SessionArgsError::None;
    }
    if (in_run(runs.profile_files, check.index) || in_run(runs.profile, check.index)) {
        return SessionArgsError::ProfileArguments;
    }
    int position = 0;
    fault->field = field_of(runs, check.index, &position);
    if (!argv.unreadable()) {
        fault->detail = reason(check, position);
    } else if (position > 0) {
        fault->detail = u"argument " + number(position) + u" holds a character the decoder cannot read";
    }
    return SessionArgsError::ExtraStructure;
}

bool
argv_sound(const std::vector<Text>& args, const std::string& config_path) {
    ArgvFault fault;
    return argv_error(args, Text(), ArgRuns(), config_path, &fault) == SessionArgsError::None;
}

} // namespace dsd_session
