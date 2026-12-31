// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One decoding session of the desktop window, from its arguments to its end, on the thread that calls it.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_ENGINE_RUN_H_
#define DSD_NEO_APPS_DSD_GUI_ENGINE_RUN_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/input_failure.h>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace dsd_gui {

/** Where a session stands. Running is the decoder's own report: its input is open and it takes commands. */
enum class RunPhase { Starting, Running, Ended };

/** How an ended session ended. A stop asked for before the end makes it Cancelled, whatever the engine returned. */
enum class RunEnd { None, Completed, Cancelled, Failed };

struct RunStatus {
    RunPhase phase = RunPhase::Starting;
    RunEnd end = RunEnd::None;
    bool stopRequested = false;
    bool ran = false; /**< it was Running, also once it has ended */
    int code = 0;
    dsd_input_failure failure = {DSD_INPUT_FAILURE_NONE, 0};
    std::string error; /**< the first error a failed session logged on its own thread, empty for none */
};

/** What a session comes from (dsd_start_policy): by itself its options alone, read as a command line is. */
struct RunSource {
    dsd_start_kind kind = DSD_START_TYPED;
    /** Of a DSD_START_LISTED_CONFIG; no profile is empty. */
    std::string configPath;
    std::string configProfile;
};

/** @brief Erase and drop @p args: an option can carry a radio key or an API key. */
void wipe_args(std::vector<std::string>& args);

/**
 * A session and its record. execute() runs it once; status() and requestStop() are for any other thread, at any time.
 *
 * The engine's stop request, its failure record and the upload cancel are the process's, so one session runs at a time:
 * the owner lets the thread of one end before it starts the next. A stop is never lost. One that comes before the session
 * has cleared those for itself is kept here and ends the session there; one after that goes to the engine as well, which
 * takes it whether or not it has started (dsd_host_stop_latch()).
 */
class EngineRun {
  public:
    /** Called on the session's thread at the points a test holds it at: "init", "configure", "run". */
    using Checkpoint = std::function<void(const char*)>;

    explicit EngineRun(Checkpoint checkpoint = {});

    EngineRun(const EngineRun&) = delete;
    EngineRun& operator=(const EngineRun&) = delete;

    /** @brief Run the session with @p args, as the command line has them after the program's name. Wipes them. */
    void execute(std::vector<std::string> args, const RunSource& source = RunSource());

    /**
     * @brief Ask the session to end. The first call counts; one after the end does nothing.
     * @param abandonUploads the user's own stop, which does not wait for the calls still queued for upload.
     */
    void requestStop(bool abandonUploads);

    RunStatus status() const;

  private:
    bool admit();
    bool stopAsked() const;
    void listenForErrors();
    void finish(RunEnd end, int code);
    void configureAndRun(std::vector<std::string>& args, const RunSource& source, dsd_opts* opts, dsd_state* state);
    void run(dsd_opts* opts, dsd_state* state);
    static int engineStarted(dsd_opts* opts, dsd_state* state, void* context);

    Checkpoint m_checkpoint;
    mutable std::mutex m_lock;
    RunStatus m_status;
    bool m_admitted = false; // the process-wide records are this session's
    char m_error[512] = {};  // the session's thread alone, through dsd_neo_log_capture_error()
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_ENGINE_RUN_H_ */
