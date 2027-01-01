// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "start_session.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/setup_system.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/unicode.h>
#include <exception>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#if !DSD_PLATFORM_WIN_NATIVE
#include <wchar.h>
#endif

#include "dsd-neo/app_control/session_input.h"
#include "dsd-neo/app_control/stored_record.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "frontend.h"
#include "start_options.h"
#include "start_prompt.h"
#include "storage_limit.h"

#ifndef DSD_CLI_HAS_TERMINAL_UI
#define DSD_CLI_HAS_TERMINAL_UI 0
#endif

using dsd_library::StartEntry;
using dsd_library::StartKind;
using dsd_library::StartList;
using dsd_session::Message;
using dsd_session::MessageId;

/* What was chosen, and the session on it. */
struct dsd_start_session {
    StartEntry entry;
    /** The library that the entry is from. */
    std::string mark;
    dsd_library::SessionHost host;
    /** Nothing of the list, but the setup's questions, with this command line for the bootstrap: the one that was typed,
     * or one of its own beside an option of the list. */
    bool something_new = false;
    int typed_argc = 0;
    char** typed_argv = nullptr;
    std::vector<std::string> setup_line;
    /** What the setup came to, to be saved in the library under that name once the input is open. */
    dsd_library::SetupSystem answers;
    dsd_library::Text answers_name;
    /** It was in the library before, so that nobody was asked for the name. */
    bool is_there = false;
    /** For the list, and for what is saved into it. */
    dsd_library::Library library;
    std::vector<StartEntry> entries;
    dsd_library::LibrarySession session;
    dsd_storage_limit* limit = nullptr;
    /** The kind and the name of the input that the session was started with. */
    int input_type = 0;
    std::string input_name;
    /** It was another one since. */
    bool is_on_other_input = false;
};

namespace {

/* How long the program waits at its end for the last look at the storage limit. */
constexpr unsigned kLastPassMs = 5000;

/* ---- Output ---- */

/* @p text, whole lines in UTF-8, as the terminal can show it. */
void
say(const std::string& text) {
    for (std::size_t at = 0; at < text.size();) {
        const std::uint32_t scalar = dsd_cli::next_character(text, &at);
        if (scalar == 0x0AU) {
            DSD_FPRINTF(stderr, "\n");
        } else {
            dsd_unicode_fput_scalar(scalar, stderr);
        }
    }
}

void
say(const Message& message) {
    say(dsd_library::shown_text(dsd_session::message_text(dsd_session::message_source(message.id), message.args))
        + "\n");
}

/* How many columns the terminal gives @p scalar. */
int
columns_of(std::uint32_t scalar) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)scalar;
    return 1;
#else
    const int width = dsd_unicode_supported() != 0 ? wcwidth(static_cast<wchar_t>(scalar)) : 1;
    return width < 0 ? 1 : width;
#endif
}

/* What is missing in @p list, if something is. */
void
say_what_is_missing(const StartList& list) {
    if (list.status != dsd_library::Status::Ok) {
        dsd_library::Saved saved;
        saved.status = list.status;
        say(dsd_library::library_said(saved));
    } else if (!list.whole) {
        say("Some of your saved systems and scan lists cannot be read: their files in the library folder are damaged, "
            "or "
            "cannot be opened.\n");
    }
}

/* Where a saved system or a scan list is mended: no sentence of a refusal says that, for the window says the same ones. */
void
say_where_it_is_changed(StartKind kind) {
    if (kind == StartKind::ScanList) {
        say("Scan lists are changed in the desktop window (dsd-neo --frontend gui).\n");
    } else if (kind == StartKind::System) {
        say("Saved systems are changed in the desktop window (dsd-neo --frontend gui), or with \"Systems...\" in the "
            "menu "
            "of a running session.\n");
    }
}

/* Whether @p refusal passes without a change to what was to start. */
bool
passes(const Message& refusal) {
    static const MessageId kPassing[] = {MessageId::LibraryStartBusy,       MessageId::LibraryStartFailed,
                                         MessageId::LibraryStartUnreadable, MessageId::LibraryStartUnprotected,
                                         MessageId::LibraryStartChanged,    MessageId::LibraryReplaced,
                                         MessageId::LibraryDeleted,         MessageId::LibraryNotShared};
    return std::find(std::begin(kPassing), std::end(kPassing), refusal.id) != std::end(kPassing);
}

/* ---- The choice ---- */

bool
somebody_is_there() {
    return dsd_isatty(DSD_STDIN_FILENO) != 0 && dsd_isatty(DSD_STDOUT_FILENO) != 0;
}

enum class Answered { Entry, SomethingNew, EndOfInput };

/* Asks until something is chosen; with nothing to choose from it is something new. */
Answered
ask(const std::vector<StartEntry>& entries, StartEntry* entry) {
    if (entries.empty()) {
        return Answered::SomethingNew;
    }
    dsd_unicode_init_locale();
    dsd_cli::StartPrompt prompt(entries, std::int64_t{dsd_realtime_time()}, columns_of);
    for (;;) {
        say(prompt.page());
        char line[256];
        if (dsd_bootstrap_ask_line("> ", line, static_cast<int>(sizeof line)) == nullptr) {
            say("\n");
            return Answered::EndOfInput;
        }
        switch (prompt.answer(line)) {
            case dsd_cli::Chosen::AskAgain: break;
            case dsd_cli::Chosen::SomethingNew: return Answered::SomethingNew;
            case dsd_cli::Chosen::Entry: *entry = entries[prompt.choice()]; return Answered::Entry;
        }
    }
}

/* Says that what was asked for, @p shown, was not found in @p list, which can be less than all there is. */
void
say_not_found(const StartList& list, const std::string& shown, bool is_shown) {
    say_what_is_missing(list);
    if (list.status != dsd_library::Status::Ok) {
        say("Your list cannot be read now, so " + shown + " was not looked for. Try again in a moment.\n");
    } else if (!list.whole) {
        say("What you asked for, " + shown + ", may be one of them. The others are printed by --list-systems.\n");
    } else {
        say("Nothing in your list " + (is_shown ? "is called " + shown : "has " + shown)
            + ". --list-systems prints what is there.\n");
    }
}

/* The one entry that @p name asks for. */
bool
find(const StartList& list, const char* name, dsd_start_session* chosen) {
    const dsd_library::Text asked = dsd_library::text_from_utf8(name);
    const std::vector<std::size_t> found = dsd_library::entries_named(list.entries, asked);
    /* An option that was taken for the name can have a key in it: it is not said back. */
    const bool is_shown = dsd_cli_value_is_printable(name) != 0;
    const std::string shown = is_shown ? "\"" + std::string(name) + "\"" : "that name";
    if (found.empty()) {
        say_not_found(list, shown, is_shown);
        return false;
    }
    if (found.size() > 1) {
        say("Several " + (is_shown ? "are called " + shown : "have " + shown) + ". Ask for one by its id:\n");
        for (const std::size_t place : found) {
            const StartEntry& entry = list.entries[place];
            say("  " + dsd_library::shown_text(dsd_library::full_id(entry))
                + (entry.apart.empty() ? "" : "  (" + dsd_library::shown_text(entry.apart) + ")") + "\n");
        }
        return false;
    }
    chosen->entry = list.entries[found.front()];
    if (!chosen->entry.obstacle.empty()) {
        say((is_shown ? shown : "It") + " cannot start here: " + dsd_library::shown_text(chosen->entry.obstacle)
            + ".\n");
        say_where_it_is_changed(chosen->entry.kind);
        return false;
    }
    return true;
}

/* One line for each entry: what it is, its id and its name, with tabs between them. An id that two have has its kind
   before it. @return What to exit with. */
int
print(const StartList& list) {
    say_what_is_missing(list);
    for (const StartEntry& entry : list.entries) {
        const bool is_shared = std::count_if(list.entries.begin(), list.entries.end(),
                                             [&entry](const StartEntry& other) { return other.id == entry.id; })
                               > 1;
        DSD_FPRINTF(stdout, "%s\t%s\t%s\n", dsd_library::start_kind_name(entry.kind),
                    dsd_library::shown_text(is_shared ? dsd_library::full_id(entry) : entry.id).c_str(),
                    dsd_library::shown_text(entry.name).c_str());
    }
    return list.status == dsd_library::Status::Ok && list.whole ? 0 : 1;
}

/* Whether the command line's own checks take @p options; else it has said why not. */
bool
options_are_sound(std::vector<std::string> options, int* exit_rc) {
    std::string program = "dsd-neo";
    std::vector<char*> argv = {&program[0]};
    std::transform(options.begin(), options.end(), std::back_inserter(argv),
                   [](std::string& option) { return &option[0]; });
    argv.push_back(nullptr);
    return dsd_cli_refuse_malformed_argv(static_cast<int>(argv.size()) - 1, argv.data(), exit_rc) == 0;
}

/* The terminal's front end for an entry, where somebody is there and none is named. The setup asks for it itself. */
void
add_front_end(const dsd_start_asked& asked, dsd_start_session* chosen) {
    if (DSD_CLI_HAS_TERMINAL_UI != 0 && asked.names_frontend == 0 && somebody_is_there()) {
        chosen->host.args.emplace_back("-N");
    }
}

/* Why what was @p asked is not done; NULL when it is. */
const char*
not_done(const dsd_start_asked& asked, const dsd_launch_facts& facts) {
    if (asked.question != DSD_START_ASKS_LIST) {
        return asked.error;
    }
    if (dsd_launch_forbids_questions(&facts) != 0) {
        return "--systems asks what to start, and DSD_NEO_NO_BOOTSTRAP forbids every question. Use --system.";
    }
    return somebody_is_there() ? nullptr : "--systems asks what to start, which takes a terminal. Use --system.";
}

/* Whether the setup is asked for by its option, which no other option takes for its value. */
bool
asks_for_setup(int argc, char** argv) {
    return std::any_of(argv + std::min(argc, 1), argv + argc,
                       [](const char* arg) { return std::strcmp(arg, "--interactive-setup") == 0; });
}

/* Has @p chosen run the setup with the command line that was typed, and what it comes to go where @p list is from. */
void
take_setup(int argc, char** argv, const StartList& list, dsd_start_session* chosen) {
    chosen->something_new = true;
    chosen->typed_argc = argc;
    chosen->typed_argv = argv;
    chosen->entries = list.entries;
    const bool can_save = list.status == dsd_library::Status::Ok && dsd_library::takes_systems(chosen->library);
    chosen->mark = can_save ? list.mark : std::string();
}

/* @return Whether that was all, with what to exit with. */
bool
choose(int argc, char** argv, const dsd_launch_facts& facts, std::unique_ptr<dsd_start_session>* out, int* exit_rc) {
    std::vector<char*> host(static_cast<std::size_t>(argc) + 1);
    const dsd_start_asked asked = dsd_start_read_options(argc, argv, host.data());
    const bool by_option = asked.question != DSD_START_ASKS_NOTHING;
    const bool is_bare = dsd_launch_asks(&facts) != 0;
    if (!by_option && (!(is_bare || asks_for_setup(argc, argv)) || !somebody_is_there())) {
        return false;
    }
    if (!by_option && !is_bare) {
        out->reset(new dsd_start_session());
        take_setup(argc, argv, dsd_library::start_list(&(*out)->library), out->get());
        return false;
    }
    *exit_rc = 1;
    const char* const reason = not_done(asked, facts);
    if (reason != nullptr) {
        say(std::string(reason) + "\n");
        return true;
    }
    std::unique_ptr<dsd_start_session> chosen(new dsd_start_session());
    chosen->host.args.assign(host.data(), host.data() + asked.host_argc);
    if (!options_are_sound(chosen->host.args, exit_rc)) {
        return true;
    }
    const StartList list = dsd_library::start_list(&chosen->library);
    chosen->mark = list.mark;
    if (asked.question == DSD_START_ASKS_PRINT) {
        *exit_rc = print(list);
        return true;
    }
    if (asked.question == DSD_START_ASKS_ONE) {
        if (!find(list, asked.name, chosen.get())) {
            return true;
        }
        add_front_end(asked, chosen.get());
        *out = std::move(chosen);
        return false;
    }
    say_what_is_missing(list);
    const Answered answer = ask(list.entries, &chosen->entry);
    if (answer == Answered::EndOfInput) {
        *exit_rc = 0;
        return true;
    }
    if (answer != Answered::SomethingNew) {
        add_front_end(asked, chosen.get());
    } else {
        take_setup(argc, argv, list, chosen.get());
        if (by_option) { /* the option of the setup in the place of that of the list */
            chosen->setup_line = chosen->host.args;
            chosen->setup_line.insert(chosen->setup_line.begin(), "dsd-neo");
            chosen->setup_line.emplace_back("--interactive-setup");
        }
    }
    *out = std::move(chosen);
    return false;
}

/* ---- The session ---- */

/* @p typed without what is no character of a name, and without blanks at its ends. */
dsd_library::Text
name_in(const char* typed) {
    dsd_library::Text name = dsd_library::text_from_utf8(typed);
    name.erase(std::remove_if(name.begin(), name.end(), [](char16_t c) { return c < u' ' || c == 0x7F; }), name.end());
    name.erase(0, std::min(name.find_first_not_of(u' '), name.size()));
    name.erase(name.find_last_not_of(u' ') + 1);
    return name;
}

/* The last question of the setup, if what it came to can be kept and is not in the list: what to call it there. */
void
ask_name(dsd_start_session* chosen, const dsd_opts& opts, const dsd_state& state) {
    if (chosen->mark.empty()) {
        say("Not saved in your list: it cannot be read whole now.\n");
        return;
    }
    chosen->answers = dsd_library::system_of_setup(chosen->library, opts, state);
    if (!chosen->answers.obstacle.empty()) {
        say("Not in your list: " + chosen->answers.obstacle + " cannot be kept there.\n");
        return;
    }
    dsd_library::Text proposed = chosen->answers.name;
    for (int i = 2; !dsd_library::entries_named(chosen->entries, proposed).empty(); ++i) {
        proposed = chosen->answers.name + dsd_library::text_from_utf8(" " + std::to_string(i));
    }
    if (dsd_library::has_system(chosen->library, chosen->answers.row.fields)) {
        chosen->is_there = true; /* somebody can have changed it by the time the input is open */
        chosen->answers_name = proposed;
        return;
    }
    say("Name for your list [" + dsd_library::shown_text(proposed) + "]: ");
    char typed[256];
    const char* const line = dsd_bootstrap_ask_line("", typed, static_cast<int>(sizeof typed));
    chosen->answers_name = name_in(line != nullptr ? line : "");
    if (chosen->answers_name.empty()) {
        chosen->answers_name = proposed;
    }
}

/* The setup's questions, beside the options that were typed. */
int
bootstrap_setup(dsd_start_session* chosen, dsd_opts* opts, dsd_state* state, int* exit_rc) {
    std::vector<char*> argv;
    std::transform(chosen->setup_line.begin(), chosen->setup_line.end(), std::back_inserter(argv),
                   [](std::string& option) { return &option[0]; });
    argv.push_back(nullptr);
    const bool is_typed = chosen->setup_line.empty();
    const int rc = dsd_runtime_bootstrap(is_typed ? chosen->typed_argc : static_cast<int>(argv.size()) - 1,
                                         is_typed ? chosen->typed_argv : argv.data(), opts, state, nullptr, exit_rc);
    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        try {
            ask_name(chosen, *opts, *state);
        } catch (const std::exception& error) { /* the session goes on without */
            DSD_FPRINTF(stderr, "Not in your list: %s\n", error.what());
            chosen->answers_name.clear();
        }
    }
    return rc;
}

/* dsd_cli_started_fn: the input is open, so what the setup came to is a start that works. */
void
save_answers(const dsd_opts* /*opts*/, void* user) {
    auto* const chosen = static_cast<dsd_start_session*>(user);
    if (chosen->answers_name.empty()) {
        return;
    }
    try {
        bool is_there = false;
        const dsd_library::Saved saved =
            dsd_library::save_setup(&chosen->library, chosen->mark, chosen->answers, chosen->answers_name, &is_there);
        if (is_there && chosen->is_there) {
            return;
        }
        say((saved.status == dsd_library::Status::Ok
                 ? "Saved in your list as \"" + dsd_library::shown_text(chosen->answers_name) + "\"."
                 : dsd_library::not_saved_text("Not saved in your list.", saved))
            + "\n");
    } catch (const std::exception& error) {
        DSD_FPRINTF(stderr, "Not in your list: %s\n", error.what());
    }
}

Message
prepare(dsd_start_session* chosen) {
    const StartEntry& entry = chosen->entry;
    if (entry.kind == StartKind::Config) {
        dsd_session::ConfigEntry config;
        config.path = entry.config_path;
        config.profile = entry.config_profile;
        return chosen->session.prepare(config, chosen->host);
    }
    char root[DSD_APP_RECORDING_PATH_MAX] = {};
    if (dsd_app_recording_root(root, sizeof root) == 0) {
        chosen->host.recording_root = root;
    }
    return entry.kind == StartKind::ScanList
               ? chosen->session.prepare(dsd_library::ChosenScanList{chosen->mark, entry.id}, chosen->host)
               : chosen->session.prepare(dsd_library::ChosenSystem{chosen->mark, entry.id}, chosen->host);
}

/* dsd_app_command_ran_fn: a command can switch the input. Nothing is asked here that waits. */
void
command_ran(const dsd_opts* opts, void* user) {
    auto* const chosen = static_cast<dsd_start_session*>(user);
    if (opts == nullptr) {
        dsd_storage_limit_input(chosen->limit, DSD_STORAGE_INPUT_IN_A_COMMAND);
        return;
    }
    chosen->is_on_other_input = chosen->is_on_other_input || opts->audio_in_type != chosen->input_type
                                || chosen->input_name != opts->audio_in_dev;
    dsd_storage_limit_input(chosen->limit,
                            chosen->is_on_other_input ? DSD_STORAGE_INPUT_OTHER : DSD_STORAGE_INPUT_SAME);
}

/* dsd_cli_started_fn: the input is open. */
void
started(const dsd_opts* opts, void* user) {
    auto* const chosen = static_cast<dsd_start_session*>(user);
    chosen->session.opened();
    if (!chosen->host.recording_root.empty() && opts->wav_journal_file[0] != '\0' && chosen->limit == nullptr) {
        /* The spec of a radio or an address is the path of no file. */
        const bool is_file = opts->audio_in_type == AUDIO_IN_WAV || dsd_path_exists_nofollow(opts->audio_in_dev) == 1;
        chosen->limit = dsd_storage_limit_begin(chosen->host.recording_root.c_str(), opts->wav_journal_file,
                                                is_file ? opts->audio_in_dev : "");
        if (chosen->limit != nullptr) {
            chosen->input_type = opts->audio_in_type;
            chosen->input_name = opts->audio_in_dev;
            dsd_app_command_watch(command_ran, chosen);
        }
    }
}

} // namespace

int
dsd_start_session_choose(int argc, char** argv, const dsd_launch_facts* facts, dsd_start_session** chosen,
                         int* exit_rc) {
    *chosen = nullptr;
    if (dsd_app_library_source() != DSD_APP_LISTS_LIBRARY) {
        return 0;
    }
    try {
        std::unique_ptr<dsd_start_session> one;
        const bool over = choose(argc, argv, *facts, &one, exit_rc);
        *chosen = over ? nullptr : one.release();
        return over ? 1 : 0;
    } catch (const std::exception& error) {
        DSD_FPRINTF(stderr, "Your list cannot be shown: %s\n", error.what());
    }
    *exit_rc = 1;
    return 1;
}

int
dsd_start_session_bootstrap(dsd_start_session* chosen, dsd_opts* opts, dsd_state* state, int* exit_rc) {
    int rc = DSD_BOOTSTRAP_ERROR;
    *exit_rc = 1;
    try {
        Message refusal;
        if (chosen->something_new) {
            rc = bootstrap_setup(chosen, opts, state, exit_rc);
        } else {
            refusal = prepare(chosen);
        }
        if (!chosen->something_new && refusal.id == MessageId::None) {
            refusal = chosen->session.bootstrap(opts, state, &rc, exit_rc);
        }
        if (refusal.id != MessageId::None) {
            say(refusal);
            if (!passes(refusal)) {
                say_where_it_is_changed(chosen->entry.kind);
            }
        }
    } catch (const std::exception& error) {
        DSD_FPRINTF(stderr, "It cannot start: %s\n", error.what());
        rc = DSD_BOOTSTRAP_ERROR;
    }
    if (rc == DSD_BOOTSTRAP_CONTINUE && chosen->something_new) {
        dsd_cli_frontend_on_open(save_answers, chosen);
    } else if (rc == DSD_BOOTSTRAP_CONTINUE) {
        dsd_cli_frontend_on_start(started, chosen);
    }
    return rc;
}

void
dsd_start_session_end(dsd_start_session* chosen) {
    if (chosen == nullptr) {
        return;
    }
    dsd_cli_frontend_on_start(nullptr, nullptr);
    dsd_cli_frontend_on_open(nullptr, nullptr);
    dsd_app_command_watch(nullptr, nullptr);
    dsd_storage_limit_end(chosen->limit, kLastPassMs);
    if (chosen->something_new) {
        dsd_managed_session_end(); /* the setup's, when no engine came after it */
    }
    chosen->session.end();
    delete chosen;
}
