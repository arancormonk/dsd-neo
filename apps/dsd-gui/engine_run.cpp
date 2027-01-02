// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "engine_run.h"

#include <algorithm>
#include <array>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/shutdown.h>
#include <iterator>
#include <memory>
#include <stdlib.h>
#include <utility>

#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/platform/platform.h>
#endif

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif

namespace dsd_gui {

namespace {

struct OptsDeleter {
    void
    operator()(dsd_opts* opts) const {
        freeOpts(opts);
        free(opts);
    }
};

struct StateDeleter {
    void
    operator()(dsd_state* state) const {
        freeState(state);
        free(state);
    }
};

bool
is_named_pipe(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)path; // they have names of their own there, which no input takes
    return false;
#else
    struct stat st = {};
    return stat(path, &st) == 0 && S_ISFIFO(st.st_mode);
#endif
}

/* The input, and every file the engine opens to write. */
bool
names_a_pipe(const dsd_opts& opts) {
    const std::array<const char*, 12> paths = {
        {opts.audio_in_dev, opts.symbol_out_file, opts.wav_out_file, opts.wav_out_file_raw, opts.wav_journal_file,
         opts.mbe_out_file, opts.lrrp_out_file, opts.event_out_file, opts.frame_log_file, opts.p25_sm_log_file,
         opts.dsp_out_file, opts.p25_bandplan_export_file}};
    return std::any_of(paths.begin(), paths.end(),
                       [](const char* path) { return path[0] != '\0' && is_named_pipe(path); });
}

} // namespace

void
wipe_args(std::vector<std::string>& args) {
    for (std::string& arg : args) {
        if (!arg.empty()) {
            DSD_SECURE_ZERO(&arg[0], arg.size());
        }
    }
    args.clear();
}

EngineRun::EngineRun(Checkpoint checkpoint) : m_checkpoint(std::move(checkpoint)) {
    if (!m_checkpoint) {
        m_checkpoint = [](const char*) {};
    }
}

RunStatus
EngineRun::status() const {
    const std::lock_guard<std::mutex> guard(m_lock);
    return m_status;
}

bool
EngineRun::stopAsked() const {
    const std::lock_guard<std::mutex> guard(m_lock);
    return m_status.stopRequested;
}

void
EngineRun::requestStop(bool abandonUploads) {
    const std::lock_guard<std::mutex> guard(m_lock);
    if (m_status.phase == RunPhase::Ended) {
        return;
    }
    m_status.stopRequested = true;
    if (!m_admitted) {
        return; // admit() finds it; the process-wide records are not this session's yet
    }
    if (abandonUploads) {
        // Before the stop: the last call the decoder closes on seeing it is not queued either.
        dsd_rdio_upload_cancel();
    }
    dsd_host_stop_latch();
}

/* Takes the process-wide records for this session, cleared of what the last one left, unless a stop came first. One
   lock covers both, so a stop is either seen here or raised on records that are already this session's. */
bool
EngineRun::admit() {
    const std::lock_guard<std::mutex> guard(m_lock);
    if (m_status.stopRequested) {
        return false;
    }
    dsd_exitflag_store(0);
    dsd_host_stop_clear();
    dsd_rdio_upload_cancel_reset();
    dsd_input_failure_clear();
#ifdef USE_RADIO
    rtl_device_clear_open_error();
    rtl_device_airspy_clear_open_error();
#endif
    m_admitted = true;
    return true;
}

void
EngineRun::finish(RunEnd end, int code) {
    const std::lock_guard<std::mutex> guard(m_lock);
    if (m_status.stopRequested) {
        end = RunEnd::Cancelled;
    } else if (end == RunEnd::Completed && dsd_input_failure_receiver_ended() != 0) {
        end = RunEnd::Failed; // the engine unwound cleanly from a receiver that was gone
    }
    m_status.phase = RunPhase::Ended;
    m_status.end = end;
    m_status.code = code;
    if (end == RunEnd::Failed && m_admitted) {
        dsd_input_failure_get(&m_status.failure);
        m_status.error = m_error;
        while (!m_status.error.empty() && (m_status.error.back() == '\n' || m_status.error.back() == '.')) {
            m_status.error.pop_back(); // the UI makes a sentence around it
        }
    }
}

/* Keep the first error this thread logs from here on: why the session fails, where the failure record has no kind for it
   (a sound output that does not open). The errors of a step that went well are forgotten with the next call. */
void
EngineRun::listenForErrors() {
    dsd_neo_log_capture_error(m_error, sizeof m_error);
}

void
EngineRun::execute(std::vector<std::string> args, const RunSource& source) {
    /* The start can have begun the use of the shared files for this session, which can end before the bootstrap. */
    struct GiveFilesBack {
        ~GiveFilesBack() { dsd_managed_session_end(); }
    } const giveFilesBack;

    struct StopListening {
        ~StopListening() { dsd_neo_log_capture_error(nullptr, 0); }
    } const stopListening;

    listenForErrors();
    m_checkpoint("init");
    if (!admit()) {
        wipe_args(args);
        finish(RunEnd::Cancelled, 0);
        return;
    }
    if (args.empty()) { // which the bootstrap would take for a person at a terminal, and ask
        dsd_input_failure_report(DSD_INPUT_FAILURE_CONFIGURATION, 1);
        finish(RunEnd::Failed, 1);
        return;
    }
    const std::unique_ptr<dsd_opts, OptsDeleter> opts(static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts))));
    const std::unique_ptr<dsd_state, StateDeleter> state(static_cast<dsd_state*>(calloc(1, sizeof(dsd_state))));
    if (!opts || !state) {
        LOG_ERROR("The session could not start: out of memory.\n");
        wipe_args(args);
        finish(RunEnd::Failed, 1);
        return;
    }
    initOpts(opts.get());
    initState(state.get());
    if (state->init_failed) { // said by initState()
        wipe_args(args);
        finish(RunEnd::Failed, 1);
        return;
    }
    configureAndRun(args, source, opts.get(), state.get());
}

void
EngineRun::configureAndRun(std::vector<std::string>& args, const RunSource& source, dsd_opts* opts, dsd_state* state) {
    m_checkpoint("configure");
    std::string program = "dsd-neo";
    std::vector<char*> argv;
    argv.reserve(args.size() + 2U);
    argv.push_back(&program[0]);
    std::transform(args.begin(), args.end(), std::back_inserter(argv), [](std::string& arg) { return &arg[0]; });
    argv.push_back(nullptr);
    int exitCode = 0;
    const dsd_start_policy policy = {source.kind, source.configPath.c_str(), source.configProfile.c_str()};
    const int configured = dsd_runtime_bootstrap_as(&policy, static_cast<int>(argv.size()) - 1, argv.data(), opts,
                                                    state, nullptr, &exitCode);
    wipe_args(args);
    if (configured != DSD_BOOTSTRAP_CONTINUE) {
        // Nothing was opened: a run opens its outputs when it starts. A one-shot option is no session either.
        dsd_engine_release_outputs(opts, state);
        dsd_input_failure_report(DSD_INPUT_FAILURE_CONFIGURATION, exitCode);
        finish(RunEnd::Failed, exitCode != 0 ? exitCode : 1);
        return;
    }
    if (names_a_pipe(*opts)) {
        // Opening one waits for its other end, and no stop reaches that wait.
        LOG_ERROR("A named pipe is for dsd-neo at the command line only.\n");
        dsd_engine_release_outputs(opts, state);
        finish(RunEnd::Failed, 1);
        return;
    }
    if (opts->api_port > 0) {
        LOG_WARN("The window serves no control API; use dsd-neo --api for one.\n");
    }
    m_checkpoint("run");
    if (stopAsked()) {
        dsd_engine_release_outputs(opts, state);
        finish(RunEnd::Cancelled, 0);
        return;
    }
    run(opts, state);
}

/* The engine calls it once its input is open, before it decodes. */
int
EngineRun::engineStarted(dsd_opts* opts, dsd_state* state, void* context) {
    auto* self = static_cast<EngineRun*>(context);
    bool stop = false;
    {
        const std::lock_guard<std::mutex> guard(self->m_lock);
        stop = self->m_status.stopRequested;
        if (!stop) {
            self->m_status.phase = RunPhase::Running;
            self->m_status.ran = true;
        }
    }
    if (stop) {
        dsd_request_shutdown(opts, state);
    }
    return 0; // a stop unwinds as one, not as a start that failed
}

void
EngineRun::run(dsd_opts* opts, dsd_state* state) {
    listenForErrors();
    dsd_app_frontend_runtime_start(opts, state);
    dsd_engine_lifecycle_hooks hooks = {};
    hooks.start = &EngineRun::engineStarted;
    hooks.context = this;
    const int code = dsd_engine_run_with_lifecycle(opts, state, &hooks);
    dsd_app_frontend_runtime_stop();
    finish(code == 0 ? RunEnd::Completed : RunEnd::Failed, code);
}

} // namespace dsd_gui
