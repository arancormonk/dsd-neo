// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief What the parts of APP_CONTROL_LIBRARY_* share: a config folder with a library in it, a second program that
 * changes the same library when it is told to, and one step of a change that fails, is stopped or lets something
 * happen. */
#ifndef DSD_NEO_TESTS_UI_LIBRARY_CHECKS_H
#define DSD_NEO_TESTS_UI_LIBRARY_CHECKS_H

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <string>
#include <vector>

#include "library_files.h"
#include "library_made.h"
#include "second_process.h"
#include "stored_record_checks.h"

namespace library_checks {

using dsd_library::Fields;
using dsd_library::FileStep;
using dsd_library::Library;
using dsd_library::Row;
using dsd_library::Saved;
using dsd_library::Status;
using dsd_library::StepFate;
using dsd_library::Store;
using dsd_library::Text;
using State = dsd_library::StoredRows::State;
using stored_record_checks::fields;
using stored_record_checks::object;

/** Long enough for the slowest machine: what must not end in Busy is given this. */
constexpr unsigned kPatientMs = 60000;

constexpr const char* kMark = "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d";
constexpr const char* kOtherMark = "0f0e0d0c0f0e0d0c0f0e0d0c0f0e0d0c";
constexpr const char* kSystem = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kSecond = "0a0b0c0d-0000-4000-8000-000000000002";

/* ---- The folder ---- */

#ifdef _WIN32
constexpr char kSeparator = '\\';
#else
constexpr char kSeparator = '/';
#endif

/** @brief The path of @p name in the config folder. */
std::string at(const std::string& name);
std::string store_file(Store store);
void put_text(const std::string& path, const std::string& text);
/** @brief What is in the file at @p path; "(none)" when it cannot be read. */
std::string text_at(const std::string& path);
bool is_there(const std::string& path);
/** @brief How many files of the library folder have @p part in their name. */
int files_named(const std::string& part);

/** @brief The path of @p name beside the config folder. */
std::string in_temporary(const std::string& name);

/** @brief Makes the library with its mark and its four stores, with nothing in them. */
void make_library();

/** @brief dsd_managed_share() as the terminal program. After the second program was started: fork() hands it on. */
void share();

/* ---- Records ---- */

/** The record of an imported file of the user's own. */
constexpr const char* kOwnRecord = "kind = group\nsid = 0\n";

/** @brief A profile that a start can use. */
std::string profile(const std::string& uid, const std::string& protocol, const std::string& mode = "automatic");
/** @brief The system kSystem with the members @p more. */
std::string system_with(const std::string& more);
/** @brief The fields of settings without what the maker of a library noted in them, which is in @p made then. */
std::string settings_of_user(const Fields& settings, dsd_library::Made* made);
/** @brief The path of the note of what was lost. */
std::string loss_note_file();

/** What the library takes for the window's data folder where it asks the system; null for none. */
extern const char* g_user_data_dir;
/** @brief Writes three stores, each with the records that are in it, of which nothing was lost. */
void put_stores(const std::string& systems, const std::string& lists, const std::string& profiles);
/** @brief The path of the import @p name. */
std::string import_file(const std::string& name);
/** @brief A path of this machine, which can have any character in it, as a record has it: what it expands to is @p
 * path. */
Text path_text(const std::string& path);
dsd_library::PickedFile pick(const std::string& path);
/** @brief The edit that names @p path in the field @p key. */
Fields naming(const char16_t* key, const std::string& path);

Text wide(const std::string& ascii);
std::string narrow(const Text& ascii);
std::vector<std::string> keys_of(const std::vector<dsd_library::Clash>& clashes);
/** @brief The record @p uid as it is on the disk, as text; "" for none. */
std::string on_disk(Store store, const std::string& uid);
/** @brief The value of @p key there. */
std::string stored_value(Store store, const std::string& uid, const std::string& key);
/** @brief A record of the library with @p mark. */
Row record(const std::string& mark, const std::string& uid, const std::string& text);

/* ---- The other program ---- */

/** A second process that loads the library anew for each change it is told to make. */
class Peer {
  public:
    Peer();
    /** Ends it, and checks that it had nothing to complain about. */
    ~Peer();
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    Status save(Store store, const std::string& uid, const std::string& draft) const;
    Status add(Store store, const std::string& uid, const std::string& draft) const;
    Status remove(Store store, const std::string& uid) const;

    /** @brief Has it hold the lock between the programs until let_go(). */
    void hold_lock() const;
    void let_go() const;

    Status ask(const std::string& what, Store store, const std::string& uid, const std::string& draft) const;

  private:
    void* m_process;
};

/** @brief Starts the part @p name of the second process, given @p word. */
dsd_test_process* start_part(const std::string& name, const std::string& word);

/** @brief Runs it to its end. @return Its exit code. */
int run_part(const std::string& name, const std::string& word);

/** The answer of a part that was stopped on purpose. */
constexpr int kStopped = 9;

/* ---- One step ---- */

/** Calls what is given to it before each step, while it lives. */
class Steps {
  public:
    using Before = std::function<StepFate(FileStep step, int number)>;

    /** @param before Called with the step and how many came before it. */
    explicit Steps(Before before);
    ~Steps();
    Steps(const Steps&) = delete;
    Steps& operator=(const Steps&) = delete;

    static int count();
};

/** Counts the steps of the library and those of a change of the imports (dsd_app_import_step) together, and asks what
 * becomes of each. */
class AllSteps {
  public:
    /** With how many came before it, and whether it changes something that others can see. */
    using Before = std::function<StepFate(int number, bool changes)>;

    explicit AllSteps(const Before& before);
    ~AllSteps();
    AllSteps(const AllSteps&) = delete;
    AllSteps& operator=(const AllSteps&) = delete;

    static int count();
    /** @brief Whether the library has taken the lock since the first step: another program waits then. */
    static bool is_locked();
    /** @brief Whether the step is about the second, third or fourth store. The four go through the same code, one after
     * the other: what stops or fails at each step of the first and at the mark has all kinds of steps. */
    static bool is_repeated();

  private:
    Steps m_steps;
};

/** @brief What @p change comes to when @p meanwhile happens once after it was worked out and before it takes the lock. */
Saved change_while(const std::function<Saved()>& change, const std::function<void()>& meanwhile);

/* ---- The cases outside test_app_control_library.cpp ---- */

int stops();
int stops_damaged();
int failures();
int failures_damaged();
int failures_reading();
int failures_of_two();
int open_elsewhere();
int memory();
int profiles();
int profile_removal();
int files();
int attached_list();
int added_together();
int pins();
int heard_and_started();
int removed_files();
int removed_agreed();
int removed_spellings();
int removed_lists();
int removed_bundles();
int removed_unreadable();
int removed_changed();
int removed_in_use();
int removed_names();
int removed_made();
int removed_key_files();
int removed_damaged();
int removed_modes();
int removed_left();
int removed_left_named();
int removed_left_twins();
int removed_left_bundles();
int removed_left_many();
int removed_races();
int removed_stops();
int removed_failures();
int removed_uncertain();
int removed_times();
int names_handed();
int adding_twice();
int adding_what_is_here();
int adding_files();
int adding_beside();
int adding_stops();
int adding_failures();
int adding_told_failed();
int adding_refused();
int adding_memory();
int saved_all();
int edited_again();
int picked_for_field();
int picked_untold();
int added_again();
int needed_systems();
int start_holding();
int protected_recordings();
int owners_told();
int owners_no_lock();
int losses_noted();
int losses_again();
int losses_written();
int losses_known();
int losses_unknown();
int losses_stopped();
int losses_without_room();
int losses_of_ids();
int losses_accepted();
int losses_accepted_halfway();
int losses_of_settings();
int folder_changed_meanwhile();
int folder_held();
int folder_looked_at();
int folder_names();
int folder_once_a_run();
int folder_shared_with();
int notices_of_making();
int notices_told();
int notices_of_losses();
int notices_fit();
int notices_go_on();
int notices_of_owners();
int notices_of_no_lists();
int notices_of_own_lists();
int notices_in_c();
int sentences();
int session_started();
int session_settings();
int session_refused();
int session_changed();
int session_profile();
int session_without_folders();
int session_path_expands();
int session_path_bytes();
int session_bootstrap_fails();
int session_config();
int session_memory();
int session_scan();
int session_scan_file();
int session_scan_used();
int session_scan_meant();
int session_scan_refused();
int session_scan_changed();
int session_scan_memory();
int listed();
int told_apart();
int looks();
int obstacles();
int scan_obstacles();
int setup_kept();
int setup_record();
int setup_not_kept();
int setup_differences();
int setup_saved();
int setup_saved_as_compared();
int setup_for_all_systems();
int setup_paths();
int import_saved();
int import_saved_on_input();
int import_saved_antenna_power();
int import_saved_receiver_options();
int import_saved_as_installed();
int import_saved_alone();
int import_saved_in_session();
int asked_for();
int replacing_all();
int replacing_refused();
int replacing_no_slot();
int replacing_beside();
int replacing_stops();
int replacing_failures();
int replacing_told_failed();
int replacing_memory();
int start_first();
int start_config_folder();
int start_reasons();
int start_maker_fails();
int start_others_run();
int start_stuck();
int start_no_locks();
int start_disk_full();
int start_memory();
int start_not_ours();
int start_not_known();
int start_restless();
int start_moves();
int start_busy();
int start_waits();
int start_deleted();
int start_stays_out();
int start_owner_told();
int start_owner_untold();
int start_dots();
int start_stray_file();
int start_old_lists_changed();
int start_only_joins();
int start_probe();
int start_pairs();
int start_beside_a_service();
int start_brought_back();
int start_replaced_removed();
int start_read_only();
int start_reader();
int start_in_c();
int start_both_at_once();
int start_stopped();
int start_stopped_replacing();
int start_killed();
int start_terminal_made();
int start_terminal_changed();
int start_terminal_nothing();
int start_terminal_wrong();
int start_terminal_leaves();
int start_terminal_in_c();
int start_terminal_reasons();
int start_terminal_disk_full();
int start_terminal_memory();
int start_terminal_killed();
int start_terminal_both_at_once();
int window_made();
int window_pairs();
int window_mended();
int window_making();
int window_nothing();
int window_again();
int window_antenna_power();
int window_same_imports();
int window_reasons();
int window_memory();
int window_killed();
int window_both_at_once();
/** @brief Whether this program can run out of memory on purpose. */
bool can_be_short_of_memory();
/** @brief Runs @p work with all allocations from the one with the number @p nth on failing. @return Whether one did. */
bool short_of_memory(long nth, const std::function<void()>& work);
/** The parts of the second process that they need; -1 for none of them. */
int faults_part(const std::string& name, const std::string& word);
int removal_part(const std::string& name, const std::string& word);
int adding_part(const std::string& name, const std::string& word);
int start_part_of(const std::string& name, const std::string& word);
int window_part(const std::string& name, const std::string& word);
/** @brief Gives back what a start keeps, and removes what one leaves. */
void start_clean_up();
void window_clean_up();
/** @brief Does @p order in the other program (Peer::ask()) if it is one for these cases. */
bool obey_reference(Library* library, const std::vector<std::string>& order, Status* answer);
bool obey_removal(Library* library, const std::vector<std::string>& order, Status* answer);
bool obey_adding(Library* library, const std::vector<std::string>& order, Status* answer);

} // namespace library_checks

#endif /* DSD_NEO_TESTS_UI_LIBRARY_CHECKS_H */
