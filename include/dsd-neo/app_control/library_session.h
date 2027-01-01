// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One session on an entry of a list, for a program without Qt: a saved system of the shared library, or a config
 * file (<dsd-neo/app_control/config_entries.h>).
 *
 *     LibrarySession session;
 *     Message refusal = session.prepare(system, host);
 *     if (refusal.id == MessageId::None)
 *         refusal = session.bootstrap(opts, state, &rc, &exit_rc);
 *     ...                          the engine runs, and session.opened() once its input is open
 *     session.end();               after the engine's last use of a file, its last upload included
 *
 * All of it on the thread that decodes later, one of them at a time in a program. What the user is asked comes before
 * prepare(): of a saved system every shared file counts as used from there until the bootstrap has read its files, for
 * every program, where the file system has locks.
 *
 * Each function that refuses has given back before it returns what it had taken: the protection of the files, the files
 * made for this start, the recording folder and the arguments. So does the destructor. A session that runs is ended by
 * end() alone: until then another start is refused, of this object and of every other one, and takes nothing from it.
 * The arguments hold the system's keys. Those that this object holds are wiped when they go; the copies that are made
 * while a start is worked out are not all (stored_record.h). No message and no log line made here has a key in it.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_SESSION_H
#define DSD_NEO_APP_CONTROL_LIBRARY_SESSION_H

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <string>
#include <vector>

namespace dsd_session {
struct ConfigEntry;
struct StartPrefs;
} // namespace dsd_session

namespace dsd_library {

struct StartPlan;

/** A saved system that was chosen from the list. */
struct ChosenSystem {
    /** Library::mark() of the list it was chosen from. */
    std::string mark;
    Text uid;
};

/** What the program itself decides of a session. */
struct SessionHost {
    /** Its options, as on a command line: the front end, the sound output. They come first. */
    std::vector<std::string> args;
    /** Where the recording folders lie (dsd_app_recording_root()); empty when there is no such place. */
    std::string recording_root;
};

class LibrarySession {
  public:
    /** @param wait_ms How long one look at the library may wait for other programs. */
    explicit LibrarySession(unsigned wait_ms = Library::kWaitMs);
    ~LibrarySession();
    LibrarySession(const LibrarySession&) = delete;
    LibrarySession& operator=(const LibrarySession&) = delete;

    /**
     * @brief Works out the start of @p chosen from the library as it is now, in the place of what was prepared before.
     *
     * It has the saved system with its decryption profile, and the shared settings with the app receiver. A recording
     * folder is always asked for, since recording can be switched on later. Without one the session runs all the same,
     * unless an option asks for recordings. So it does when its DMR Tier III channels cannot be written down for the
     * decoder; the log says that.
     * @return None: bootstrap() comes next. Else why it cannot start; of arguments that the decoder refuses the first of
     *         the two sentences (structure_message()).
     */
    dsd_session::Message prepare(const ChosenSystem& chosen, const SessionHost& host);

    /** @brief The same for @p config, which needs no library. Its recordings go where it says. The bootstrap reads the
     * file, and refuses it when it does not load whole. */
    dsd_session::Message prepare(const dsd_session::ConfigEntry& config, const SessionHost& host);

    /**
     * @brief Looks whether the library still has what the start was made from (Library::start_holds()), then starts the
     * decoder's bootstrap. Once for each prepare() that refused nothing: without one it is refused.
     * @param rc      Receives what dsd_runtime_bootstrap_as() returns; DSD_BOOTSTRAP_ERROR when it was not asked.
     * @param exit_rc Receives the exit code when that is not DSD_BOOTSTRAP_CONTINUE.
     * @return Why it was not asked. What the bootstrap itself refuses is None here: the exit code tells, and the log says
     *         why but for want of memory.
     */
    dsd_session::Message bootstrap(dsd_opts* opts, dsd_state* state, int* rc, int* exit_rc);

    /** @brief Once the input is open: the library notes the system as the one started last, and as heard now. What cannot
     * be noted is logged, and the session goes on. Nothing for a config. */
    void opened();

    /** @brief Gives everything back. The files made for the start go with it, or later when they cannot go now
     * (dsd_managed_session_dir()). Nothing when there is nothing. A program that ends without it, killed or by Ctrl+C while
     * a server does not answer, leaves them to the next start, which takes them away. */
    void end();

  private:
    /** Wiped when it is freed. */
    using Argument = std::vector<char, WipingAllocator<char>>;
    enum class Stage { Empty, Prepared, Started };

    dsd_session::Message prepare_system(const ChosenSystem& chosen, const SessionHost& host);
    dsd_session::Message read_records(const ChosenSystem& chosen, StartPlan* plan);
    void take_recording_folder(const SessionHost& host, const Text& name, dsd_session::StartPrefs* prefs);
    bool is_whole(Store store) const;
    bool take_turn();
    void begin_arguments(const SessionHost& host);
    void add_argument(const std::string& argument);

    Library m_library;
    Stage m_stage = Stage::Empty;
    dsd_start_kind m_kind = DSD_START_LIBRARY;
    ChosenSystem m_chosen;
    std::string m_config_path;
    std::string m_config_profile;
    std::vector<UsedRecord> m_used;
    std::vector<Argument> m_arguments;
    dsd_app_recording_hold* m_recording = nullptr;
};

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_SESSION_H */
