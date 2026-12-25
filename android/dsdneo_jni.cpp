// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief JNI lifecycle surface for the Android app: init/configure/run/stop/destroy.
 *
 * The Qt UI links the engine in-process and reads app-control directly, so JNI carries
 * only what has to cross into Java: lifecycle, platform glue, and one read-only status
 * record -- the scanner readout the foreground service renders into its notification,
 * which it needs with no Qt in the picture. No audio, symbols or I/Q cross here.
 *
 * One engine instance per process (ground rule 4), guarded by a single mutex.
 * Nothing throws across JNI — every entry point returns a status code.
 */

#include <jni.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <android/log.h>
#include <pthread.h>
#include <unistd.h>

#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/notification_status.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/shutdown.h>
#ifdef USE_RADIO
#include <dsd-neo/io/rtl_device.h>
#endif

#include <QChar>
#include <QString>

#include "decoder_host_android.h"
#include "diagnostics_log.h"
#include "dsdneo_jni.h"
#include "run_status.h"
#include "session_objects.h"
#include "start_argv.h"
#include "teardown_receiver.h"

namespace {

constexpr const char* kLogTag = "dsd-neo";

/* Status codes shared with DsdNative.kt. Keep the two in sync. */
constexpr jint kStatusOk = 0;
constexpr jint kStatusError = -1;
constexpr jint kStatusBadState = -2;
constexpr jint kStatusConfigExit = 1;

std::mutex g_lock;
std::mutex g_lifecycle_lock;
dsd_android::RunStatus g_run_status;
/* The one dsd_opts/dsd_state pair, from nativeInit to nativeDestroy; every configure starts it fresh (#786 B1). */
dsd_android::SessionObjects g_session;
bool g_configured = false;
std::atomic<bool> g_running{false};
std::atomic<bool> g_log_pump_started{false};
/* Mirrors "g_session exists" for nativeStop, which must not take g_lock; see
 * there. Written under g_lock by nativeInit/nativeDestroy. */
std::atomic<bool> g_initialized{false};
/* Latches a stop that arrives before the engine loop is watching the exit flag.
 *
 * dsd_engine_run_with_lifecycle() zeroes the flag on entry so a second run in one
 * process is not killed by the previous run's shutdown, but the service publishes
 * RUNNING (and so starts accepting stops) before the engine thread gets that far.
 * A stop landing in between would raise the flag only for the engine to clear it,
 * and the session would then decode with no way left to stop it. The latch is
 * cleared in nativeConfigure -- while the service is still STARTING and rejecting
 * stops, so nothing can be dropped. Every stop also latches the runtime's host stop
 * (dsd_host_stop_latch(), which raises the flag, cleared with this one), which the
 * engine's reset raises again in order with it, before the run's setup and its radio
 * receiver's start wait (issue #1023); the lifecycle start hook re-asserts this one too. */
std::atomic<bool> g_stop_requested{false};
/* Set when the app's teardown asks the engine to stop (dsd_android::request_teardown_stop(), issue #979), also when no
 * engine exists yet, and never cleared: the process is on its way out. nativeRun reads it under g_lock where it admits
 * a run, so a start that was still being configured when the teardown began opens no receiver behind the teardown's
 * wait. Apart from g_stop_requested, which belongs to one session and which every configure clears. */
std::atomic<bool> g_teardown{false};

/**
 * @brief Drains redirected stdout/stderr into the single redacted capture stage.
 *
 * Most decode output is written straight to stderr (not through the LOG_* funnel),
 * and Android drops both streams for an app process. LOG_* messages keep their own
 * severities via the platform log sink, so they must not travel through here twice.
 */
void*
// cppcheck-suppress constParameterCallback -- pthread_create entry point signature
log_pump_thread(void* arg) {
    const int read_fd = *static_cast<const int*>(arg);
    dsd_qt::DiagnosticsLog::StreamCapture records(dsd_qt::DiagnosticsLog::instance(), QStringLiteral("stderr"));
    char buf[512];

    for (;;) {
        const ssize_t n = read(read_fd, buf, sizeof buf);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            break;
        }
        records.feed(buf, static_cast<size_t>(n));
    }

    records.finish();
    (void)close(read_fd);
    return nullptr;
}

void
close_if_open(int fd) {
    if (fd >= 0) {
        (void)close(fd);
    }
}

/** @brief Redirect fds 1 and 2 into logcat. Installed once per process. */
void
start_log_pump(void) {
    bool expected = false;
    if (!g_log_pump_started.compare_exchange_strong(expected, true)) {
        return;
    }

    int fds[2];
    if (pipe(fds) != 0) {
        g_log_pump_started.store(false);
        return;
    }

    /* A pipe whose reader is gone is fatal to the decoder: writes to it raise
     * SIGPIPE, whose default disposition kills the process, and a full pipe with
     * no reader blocks every stderr write forever. Neither is acceptable for a
     * logging convenience, so keep the originals to fall back on and make the
     * failure mode "logs go nowhere" rather than "the app dies". */
    const int saved_out = dup(STDOUT_FILENO);
    const int saved_err = dup(STDERR_FILENO);
    (void)signal(SIGPIPE, SIG_IGN);

    (void)dup2(fds[1], STDOUT_FILENO);
    (void)dup2(fds[1], STDERR_FILENO);
    (void)close(fds[1]);

    /* stdout is not a TTY here, so stdio would buffer it fully and decode lines
     * would sit unseen until the buffer filled. */
    (void)setvbuf(stdout, nullptr, _IONBF, 0);
    (void)setvbuf(stderr, nullptr, _IONBF, 0);

    /* Outlives this call for the thread to read; the pump starts once per process, so nothing writes it again. */
    static int read_fd;
    read_fd = fds[0];
    pthread_t tid;
    if (pthread_create(&tid, nullptr, log_pump_thread, &read_fd) != 0) {
        /* Put the process's own streams back before the unread pipe can fill. */
        if (saved_out >= 0) {
            (void)dup2(saved_out, STDOUT_FILENO);
        }
        if (saved_err >= 0) {
            (void)dup2(saved_err, STDERR_FILENO);
        }
        (void)close(fds[0]);
        close_if_open(saved_out);
        close_if_open(saved_err);
        return;
    }
    (void)pthread_detach(tid);
    close_if_open(saved_out);
    close_if_open(saved_err);
}

/**
 * @brief Reports and clears a pending JNI exception.
 *
 * Every JNI call made while one is pending is undefined, so a failure has to be
 * absorbed here rather than carried into the next call.
 *
 * @return True when an exception was pending.
 */
bool
clear_pending_exception(JNIEnv* env) {
    if (env == nullptr || env->ExceptionCheck() == JNI_FALSE) {
        return false;
    }
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

/** Erases @p size bytes at @p data when it goes out of scope, however the scope is left. */
struct WipeOnExit {
    void* data;
    size_t size;

    WipeOnExit(void* d, size_t n) : data(d), size(n) {}

    WipeOnExit(const WipeOnExit&) = delete;
    WipeOnExit& operator=(const WipeOnExit&) = delete;

    ~WipeOnExit() {
        if (data != nullptr && size > 0U) {
            DSD_SECURE_ZERO(data, size);
        }
    }
};

/**
 * @brief Converts a Java string to standard UTF-8.
 *
 * Read as its UTF-16 code units and encoded here (dsd_utf16_to_utf8(), <dsd-neo/core/utf16.h>), never through
 * GetStringUTFChars(), whose modified UTF-8 writes a supplementary character as two 3-byte surrogates and U+0000 as
 * C0 80: a target id, a file path or a name outside the BMP would not match what a UTF-8 file holds (issue #644). An
 * unpaired surrogate becomes U+FFFD, as everywhere else the project decodes UTF-16.
 *
 * @param ok Set to false when the conversion failed: no memory, a JNI exception, or an embedded U+0000, which would
 *           otherwise end the text early and quietly hand on another, shorter string. A failure otherwise looks
 *           exactly like a legitimately empty string, and silently substituting one for the other turns an
 *           allocation failure into a bogus CLI argument.
 * @return The converted text, or an empty string on failure.
 */
std::string
jstring_to_utf8(JNIEnv* env, jstring value, bool* ok) {
    if (ok != nullptr) {
        *ok = true;
    }
    if (env == nullptr || value == nullptr) {
        return std::string();
    }
    const auto failed = [env, ok]() {
        clear_pending_exception(env);
        if (ok != nullptr) {
            *ok = false;
        }
        return std::string();
    };
    const jsize length = env->GetStringLength(value);
    if (clear_pending_exception(env) || length < 0) {
        return failed();
    }
    std::vector<uint16_t> units(static_cast<size_t>(length));
    /* The units are the argument's text (a key, a token): erased on every way out, an exception's included. */
    const WipeOnExit units_wipe(units.data(), units.size() * sizeof(uint16_t));
    static_assert(sizeof(jchar) == sizeof(uint16_t), "jchar is a UTF-16 code unit");
    if (length > 0) {
        env->GetStringRegion(value, 0, length, reinterpret_cast<jchar*>(units.data()));
        if (clear_pending_exception(env)) {
            return failed();
        }
    }
    std::string out(units.size() * 3U + 1U, '\0');
    const size_t used = dsd_utf16_to_utf8(units.data(), units.size(), &out[0], out.size());
    if (used == DSD_UTF16_TO_UTF8_FAILED) {
        DSD_SECURE_ZERO(&out[0], out.size()); /* what it encoded before it failed */
        return failed();
    }
    out.resize(used);
    return out;
}

/**
 * @brief Copies a Java string into @p out, through a native UTF-16 buffer cleared before it is freed.
 *
 * For a credential: the code units go straight into the QString, with no UTF-8 copy on the way. A null string reads
 * as empty.
 *
 * @return false, with @p out empty, when the string could not be read (a JNI exception, cleared here): the caller
 *         must not take that for an empty value.
 */
bool
jstring_to_qstring_scrubbed(JNIEnv* env, jstring value, QString* out) {
    out->clear();
    if (value == nullptr) {
        return true;
    }
    const jsize length = env->GetStringLength(value);
    if (clear_pending_exception(env) || length < 0) {
        return false;
    }
    if (length == 0) {
        return true;
    }
    std::vector<jchar> units(static_cast<size_t>(length));
    env->GetStringRegion(value, 0, length, units.data());
    const bool ok = !clear_pending_exception(env);
    if (ok) {
        static_assert(sizeof(jchar) == sizeof(QChar), "jchar and QChar are both one UTF-16 code unit");
        *out = QString(reinterpret_cast<const QChar*>(units.data()), static_cast<qsizetype>(length));
    }
    DSD_SECURE_ZERO(units.data(), units.size() * sizeof(jchar));
    return ok;
}

/**
 * @brief Sets a host override (<dsd-neo/platform/env.h>) from a Java string, never the process environment.
 *
 * Qt's thread reads the environment while this runs on the Android main thread, and on bionic adding a variable can
 * free the environ array under that read (#782). The override lasts the life of the process; every in-process reader
 * reads it through the store. An empty or failed conversion leaves the name as it was; a refused set is logged.
 */
void
set_host_override_from_jstring(JNIEnv* env, const char* name, jstring value) {
    bool ok = false;
    const std::string text = jstring_to_utf8(env, value, &ok);
    if (!ok || text.empty()) {
        return;
    }
    if (dsd_env_set(DSD_ENV_LAYER_HOST, name, text.c_str()) != 0) {
        LOG_WARN("nativeInit: could not set %s for the engine\n", name);
    }
}

/**
 * @brief A CLI-shaped argv plus a stable record of the strings it owns.
 *
 * dsd_runtime_bootstrap compacts @ref argv in place (see bootstrap.h): surviving
 * pointers shift down and the tail keeps stale duplicates of them. Freeing through
 * the compacted array would therefore free some strings twice and leak the rest,
 * so ownership is tracked in @ref owned, which the bootstrap never sees.
 */
struct cli_argv {
    char** argv;
    char** owned;
    size_t* owned_sizes;
    int argc;
};

/** @brief Frees an argv built by build_argv(). */
void
free_argv(cli_argv* cli) {
    if (cli == nullptr) {
        return;
    }
    if (cli->owned != nullptr) {
        for (int i = 0; i < cli->argc; i++) {
            if (cli->owned[i] != nullptr && cli->owned_sizes != nullptr) {
                // Bootstrap may insert NULs while parsing. Erase the allocation's
                // original span, not strlen() of its now-shortened contents.
                DSD_SECURE_ZERO(cli->owned[i], cli->owned_sizes[i]);
            }
            free(cli->owned[i]);
        }
        free(static_cast<void*>(cli->owned));
        cli->owned = nullptr;
    }
    free(cli->owned_sizes);
    cli->owned_sizes = nullptr;
    free(static_cast<void*>(cli->argv));
    cli->argv = nullptr;
    cli->argc = 0;
}

/** build_argv()'s conversion, which may throw std::bad_alloc; build_argv() catches it. */
bool build_argv_converting(JNIEnv* env, jobjectArray args, cli_argv* out);

/**
 * @brief Converts a Java String[] into a CLI-shaped argv with a placeholder argv[0].
 *
 * No exception leaves it: a conversion that runs out of memory frees and erases what it built and answers false.
 * @return True on success; release with free_argv().
 */
bool
build_argv(JNIEnv* env, jobjectArray args, cli_argv* out) {
    try {
        return build_argv_converting(env, args, out);
    } catch (...) {
        free_argv(out);
        *out = cli_argv{};
        return false;
    }
}

bool
build_argv_converting(JNIEnv* env, jobjectArray args, cli_argv* out) {
    const jsize extra = (args != nullptr) ? env->GetArrayLength(args) : 0;
    const int argc = static_cast<int>(extra) + 1;

    out->argc = argc;
    /* One extra slot: compaction writes a NULL terminator at the new argc. */
    out->argv = static_cast<char**>(calloc(static_cast<size_t>(argc) + 1U, sizeof(char*)));
    out->owned = static_cast<char**>(calloc(static_cast<size_t>(argc), sizeof(char*)));
    out->owned_sizes = static_cast<size_t*>(calloc(static_cast<size_t>(argc), sizeof(size_t)));
    if (out->argv == nullptr || out->owned == nullptr || out->owned_sizes == nullptr) {
        free_argv(out);
        return false;
    }

    out->argv[0] = strdup("dsd-neo");
    out->owned[0] = out->argv[0];
    out->owned_sizes[0] = sizeof("dsd-neo");
    if (out->argv[0] == nullptr) {
        free_argv(out);
        return false;
    }

    for (jsize i = 0; i < extra; i++) {
        jstring item = static_cast<jstring>(env->GetObjectArrayElement(args, i));
        if (clear_pending_exception(env)) {
            free_argv(out);
            return false;
        }
        bool converted = false;
        std::string text = jstring_to_utf8(env, item, &converted);
        if (item != nullptr) {
            env->DeleteLocalRef(item);
        }
        /* Failing the whole configure beats handing the bootstrap an argv with an
         * empty element in it: the run would fail later, on an option unrelated to
         * what actually went wrong. */
        if (!converted) {
            free_argv(out);
            return false;
        }
        // Allocate the complete converted span, even if malformed input contains
        // an embedded NUL; the erasure length must never exceed the allocation.
        out->owned_sizes[i + 1] = text.size() + 1U;
        out->argv[i + 1] = static_cast<char*>(malloc(out->owned_sizes[i + 1]));
        out->owned[i + 1] = out->argv[i + 1];
        if (out->argv[i + 1] != nullptr) {
            DSD_MEMCPY(out->argv[i + 1], text.c_str(), out->owned_sizes[i + 1]);
        }
        if (!text.empty()) {
            DSD_SECURE_ZERO(&text[0], text.size());
        }
        // Java/QString copies cannot promise erasure; all native owned copies can.
        if (out->argv[i + 1] == nullptr) {
            free_argv(out);
            return false;
        }
    }

    return true;
}

/**
 * @brief Re-asserts a stop that was requested before the decode loop started.
 *
 * The engine calls this after its own shutdown-flag reset and immediately before
 * live processing begins. A stop latched before the reset was raised again already
 * (dsd_host_stop_latch()); this keeps the session from being marked initialized
 * and raises the flag for a stop latched since. Returning 0 lets the run proceed and
 * unwind through the normal stop path rather than reporting a failed start.
 */
int
engine_lifecycle_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)context;
    if (!g_stop_requested.load()) {
        std::lock_guard<std::mutex> guard(g_lifecycle_lock);
        // This callback follows tuner open and trunk-scan initialization. The
        // earlier g_running flag only protects ownership during initialization.
        g_run_status.mark_initialized();
    }
    if (g_stop_requested.load()) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "stop requested during startup; shutting down immediately");
        dsd_request_shutdown(opts, state);
    }
    return 0;
}

/**
 * @brief Where a stop's cause comes from: a cause of the native side's own, or nativeStop's Java string, which is
 * read only once the stop is known to go ahead (the engine initialised, the diagnostics window armed).
 */
struct StopCauseSource {
    dsd_android::RunEndCause fixed = dsd_android::kEndLifecycle; /* the cause, when env is null */
    JNIEnv* env = nullptr; /* else the JNI environment and the string to read the cause from */
    jstring wire = nullptr;
};

dsd_android::RunEndCause
resolve_stop_cause(const StopCauseSource& source) {
    if (source.env == nullptr) {
        return source.fixed;
    }
    bool converted = false;
    const std::string wire = jstring_to_utf8(source.env, source.wire, &converted);
    return dsd_android::end_cause_from_wire(converted ? wire.c_str() : nullptr);
}

/**
 * @brief A stop's native work, for nativeStop and for the teardown's own request (request_teardown_stop()).
 *
 * Never takes g_lock. This is called from the main thread (a USB detach
 * broadcast, the Activity's teardown), from the Qt thread under the service's
 * lock, and from the Qt thread again once its event loop has ended, and
 * nativeConfigure holds g_lock across the whole bootstrap, which reads
 * the user config and every CSV and key file the arguments name from storage.
 * The input itself, an rtl_tcp connect included, opens later in nativeRun,
 * outside g_lock. A stop has to land at once, not behind that file I/O, and there
 * is nothing to protect: dsd_host_stop_latch() only latches the stop and raises
 * the process exit flag, so the guard below is purely "has the engine been
 * initialized".
 */
jint
request_stop(bool user_requested, const StopCauseSource& source) {
    if (!g_initialized.load()) {
        return kStatusBadState;
    }
    /* #963: every stop (the service's, a USB detach's, the Activity teardown's) opens the diagnostics' per-append sync
     * window before it is latched and raised, so the stop's records, from the receiver's steps to the run's end, are
     * synced as they are written and a restart right after a Stop still finds them. No I/O and no long lock: the call
     * only moves the window's deadline and wakes the log's writer thread (or, before the log is published, leaves the
     * request for the publish), and nothing waits for a flush. */
    dsd_qt::DiagnosticsLog::armStartupDiagnostics();
    /* Read here, after the guard and the arm, and before the lock: a stop with no engine touches no Java string. */
    const dsd_android::RunEndCause cause = resolve_stop_cause(source);
    /* #647: the session's first accepted ending is latched before the exit flag rises, so a user Stop that crosses a
     * receiver report reads as the user's, and an unplug followed by Stop now stays an unplug. g_lifecycle_lock is
     * only ever held for a copy or a latch, never across a device open. */
    {
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        dsd_android::note_stop_cause(g_run_status, cause);
        g_stop_requested.store(true);
        /* #718 D4: the user's Stop does not wait for the rdio upload backlog. Device detach, lifecycle teardowns and a
         * roaming switch (#786) pass false and drain, so a normal end still uploads its last calls. A user Stop that
         * follows a drain already under way is a stop of its own and abandons what is left: the upgrade is this call
         * (and note_stop_cause() names the user over a switch). Takes no lock. Published before the exit flag rises
         * below, so the final call the decoder closes on seeing it is not uploaded either. */
        if (user_requested) {
            dsd_rdio_upload_cancel();
        }
        /* Latched as well as raised: a stop arriving before the engine loop starts would
         * otherwise be lost to the engine's own shutdown-flag reset. See g_stop_requested.
         * Under the lock with the cause, so nativeConfigure's reset keeps or drops both. */
        dsd_host_stop_latch();
    }
    return kStatusOk;
}

} // namespace

namespace dsd_android {

bool
engine_is_running(void) {
    return g_running.load();
}

void
request_teardown_stop(void) {
    /* First, and whether or not an engine exists: from here on nativeRun admits no run. */
    g_teardown.store(true);
    /* Not the user's stop: the uploads queued so far are not abandoned (#718 D4). */
    (void)request_stop(false, StopCauseSource{kEndLifecycle, nullptr, nullptr});
}

ReceiverOwner
session_receiver_owner(void) {
    std::lock_guard<std::mutex> guard(g_lifecycle_lock);
    return local_receiver_owner(g_run_status);
}

} // namespace dsd_android

extern "C" {

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeInit(JNIEnv* env, jclass clazz, jstring config_dir) {
    (void)clazz;

    // WP-F5: LOG_* enters through the tap only; choose the platform sink before the pump starts.
    dsd_qt::DiagnosticsLog::installTap();
    dsd_neo_log_set_sink(DSD_NEO_LOG_SINK_PLATFORM);
    start_log_pump();

    /* The app owns the paths and must not steal the process signal dispositions. Host overrides, not the process
     * environment, which Qt's thread is reading (#782). */
    set_host_override_from_jstring(env, "HOME", config_dir);
    set_host_override_from_jstring(env, "XDG_CONFIG_HOME", config_dir);
    if (dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_NO_SIGNAL_HANDLERS", "1") != 0) {
        LOG_WARN("nativeInit: could not set DSD_NEO_NO_SIGNAL_HANDLERS; the engine may install signal handlers\n");
    }
    /* #647: before any session can be configured. Without the unplug-owner grace the reader's own -1 ends a session
     * at once, racing the detach broadcast that names the unplug. */
    dsd_android::install_receiver_policy();

    std::lock_guard<std::mutex> guard(g_lock);
    if (g_session.exists()) {
        return kStatusBadState;
    }
    /* initState() logs which buffer it could not allocate; a state missing one cannot decode. */
    if (!g_session.create()) {
        return kStatusError;
    }
    g_configured = false;
    g_initialized.store(true);
    return kStatusOk;
}

/** @brief Copies @p item's UTF-16 units into @p out, in a buffer erase_utf16_args() frees; false when it cannot. */
static bool
read_utf16_arg(JNIEnv* env, jstring item, dsd_android::Utf16Arg* out) {
    const jsize length = env->GetStringLength(item);
    if (clear_pending_exception(env) || length < 0) {
        return false;
    }
    auto* units = static_cast<uint16_t*>(calloc(static_cast<size_t>(length) + 1U, sizeof(uint16_t)));
    if (units == nullptr) {
        return false;
    }
    static_assert(sizeof(jchar) == sizeof(uint16_t), "jchar is a UTF-16 code unit");
    *out = dsd_android::Utf16Arg{units, static_cast<size_t>(length), true};
    if (length > 0) {
        env->GetStringRegion(item, 0, length, reinterpret_cast<jchar*>(units));
        return !clear_pending_exception(env);
    }
    return true;
}

/** @brief Reads the @p count elements of @p args into @p items; false at the first that is null or unreadable. */
static bool
read_utf16_args(JNIEnv* env, jobjectArray args, jsize count, dsd_android::Utf16Arg* items) {
    for (jsize i = 0; i < count; i++) {
        auto item = static_cast<jstring>(env->GetObjectArrayElement(args, i));
        /* a null element is unreadable, never "" */
        const bool readable = !clear_pending_exception(env) && item != nullptr && read_utf16_arg(env, item, &items[i]);
        if (item != nullptr) {
            env->DeleteLocalRef(item);
        }
        if (!readable) {
            return false;
        }
    }
    return true;
}

/** @brief Erases and frees what read_utf16_args() copied, and @p items itself (null allowed). */
static void
erase_utf16_args(dsd_android::Utf16Arg* items, jsize count) {
    for (jsize i = 0; items != nullptr && i < count; i++) {
        if (items[i].units != nullptr) {
            auto* units = const_cast<uint16_t*>(items[i].units);
            DSD_SECURE_ZERO(units, (items[i].length + 1U) * sizeof(uint16_t));
            free(units);
        }
    }
    free(items);
}

/** @brief Stores @p text in @p message[0], when there is one and the string can be made. */
static void
store_message(JNIEnv* env, jobjectArray message, const char* text) {
    if (message == nullptr || env->GetArrayLength(message) <= 0) {
        return;
    }
    jstring made = env->NewStringUTF(text);
    if (made != nullptr) {
        env->SetObjectArrayElement(message, 0, made);
        env->DeleteLocalRef(made);
    }
    (void)clear_pending_exception(env);
}

/**
 * The start's arguments checked as the bootstrap checks them first (issue #1037), before the service takes a receiver:
 * DSD_STATUS_OK when their structure is sound, kStatusError when it is refused, in which case @p message[0] holds the
 * value-free reason when it could be made. Fails closed: a null array or element, a conversion or an allocation that
 * fails is a refusal. Nothing is configured, read or printed; the converted copies are erased.
 */
JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeCheckArgv(JNIEnv* env, jclass clazz, jobjectArray args,
                                                            jobjectArray message) {
    (void)clazz;
    static const char k_unreadable[] = "the start's arguments could not be read";
    char msg[256];
    msg[0] = '\0';
    const jsize count = args != nullptr ? env->GetArrayLength(args) : 0;
    /* Each argument's UTF-16 units in a native buffer erased before it is freed; no C++ allocation, so nothing throws
       across the JNI boundary. */
    auto* items = static_cast<dsd_android::Utf16Arg*>(
        calloc(static_cast<size_t>(count > 0 ? count : 1), sizeof(dsd_android::Utf16Arg)));
    const bool readable = args != nullptr && count >= 0 && items != nullptr && read_utf16_args(env, args, count, items);
    int refused = 1;
    if (readable) {
        /* Refusing, it always words why: the structural reason, or that the arguments could not be read. */
        refused = dsd_android::check_start_argv_utf16(items, static_cast<size_t>(count), msg, sizeof msg);
    } else {
        DSD_SNPRINTF(msg, sizeof msg, "%s", k_unreadable);
    }
    erase_utf16_args(items, count);
    if (refused) {
        /* The message is printable ASCII (dsd_cli_format_argv_refusal()), so valid modified UTF-8. */
        store_message(env, message, msg);
    }
    return refused ? kStatusError : kStatusOk;
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeConfigure(JNIEnv* env, jclass clazz, jobjectArray args,
                                                            jlong session_id) {
    (void)clazz;

    std::lock_guard<std::mutex> guard(g_lock);
    if (!g_session.exists() || g_running.load()) {
        return kStatusBadState;
    }
    /* The app's teardown has begun (issue #979): no new session is configured. Refused before the bootstrap, which a
     * run nativeRun would refuse need not get as far as (it opens no output: only a run's start does, issue #1023). */
    if (g_teardown.load()) {
        return kStatusBadState;
    }

    {
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        /* A completed run leaves the shutdown flag raised; main() never restarts, an
         * embedding host always does. Safe to clear both here and nowhere else: the
         * service is STARTING for the whole of this call and rejects stops, so no stop
         * request for the run being configured can exist yet. A direct nativeStop (a
         * detach broadcast, the Activity's teardown) that lands before this block is
         * discarded whole: its flag here and its latched cause by begin() below, under the
         * lock nativeStop latches and raises its flag under (#647). */
        dsd_exitflag_store(0);
        g_stop_requested.store(false);
        dsd_host_stop_clear();
        /* #718 D4: a user Stop that landed after the last run's upload shutdown must not abandon this run's uploads. */
        dsd_rdio_upload_cancel_reset();
        /* The last run's committed receiver ending stays latched until the bootstrap clears it; cleared here with
         * the new record, under the same lock, so no poll can read it into this session. */
        dsd_input_failure_clear();
        g_run_status.begin(static_cast<uint64_t>(session_id));
    }
#ifdef USE_RADIO
    rtl_device_clear_open_error();
    rtl_device_airspy_clear_open_error();
#endif
    /* This attempt ends any configuration an earlier one left: no run takes that from here. */
    g_configured = false;
    /* #786 B1: a start can reach the service instance, and so the objects, an earlier attempt configured or ran on, and
     * the bootstrap only adds to what it finds. Every configure after the first therefore gives up a configured session
     * that never ran (its output requests, #782; it opened no output, issue #1023), and resets both objects in place to what nativeInit made, so a replay after a live run gets a fresh decode clock. A
     * reset that cannot allocate fails the start; the next configure retries it. */
    if (!g_session.prepare_for_configure()) {
        /* The record begun above ends with the failure, as a bootstrap failure's does. */
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        dsd_android::collect_run_result(g_run_status, kStatusError, false);
        return kStatusError;
    }
    cli_argv cli = {};
    if (!build_argv(env, args, &cli)) {
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        dsd_android::collect_run_result(g_run_status, kStatusError, false);
        return kStatusError;
    }

    int exit_rc = 0;
    const int rc = dsd_runtime_bootstrap(cli.argc, cli.argv, g_session.opts(), g_session.state(), nullptr, &exit_rc);
    free_argv(&cli);

    if (rc == DSD_BOOTSTRAP_CONTINUE) {
        g_configured = true;
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        g_run_status.note_configured(dsd_android::receiver_source_for_input(g_session.opts()->audio_in_dev));
        return kStatusOk;
    }

    g_configured = false;
    /* A configure that failed or exited gives its session up (#782); the bootstrap opened no output (issue #1023). */
    g_session.release_outputs();
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        dsd_input_failure_report(DSD_INPUT_FAILURE_CONFIGURATION, exit_rc);
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        dsd_android::collect_run_result(g_run_status, kStatusError, false);
    }
    /* EXIT is not a failure: one-shot flows such as -h take it. */
    return (rc == DSD_BOOTSTRAP_EXIT && exit_rc == 0) ? kStatusConfigExit : kStatusError;
}

/**
 * @brief Give up a configured session that will never run (#782): DecoderService cancelled its start attempt.
 *
 * Clears the configuration and the run record's receiver, so neither nativeRun nor a USB detach takes the session for
 * one that owns its receiver, and drops its output requests (it opened no output); the record ends cancelled. g_running
 * stays false: a run already under way is refused.
 */
JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeDiscardConfigured(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;

    std::lock_guard<std::mutex> guard(g_lock);
    if (g_running.load()) {
        return kStatusBadState;
    }
    g_configured = false;
    /* No nativeRun, so no dsd_engine_cleanup(): the session is given up here (#782); it opened no output, as only a
     * run's start does (issue #1023). The next configure resets the objects (#786 B1). */
    g_session.release_outputs();
    std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
    g_run_status.discard_configured();
    return kStatusOk;
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeRun(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;

    dsd_opts* opts = nullptr;
    dsd_state* state = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (g_teardown.load() && g_session.exists() && g_configured && !g_running.load()) {
            /* The app's teardown has begun (issue #979): the configured session is given up as
             * nativeDiscardConfigured gives one up, so it opens no receiver the teardown no longer waits for. */
            g_configured = false;
            g_session.release_outputs();
            std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
            g_run_status.discard_configured();
            return kStatusBadState;
        }
        if (!g_session.exists() || !g_configured || g_running.load()) {
            // Do not overwrite an active run when rejecting a duplicate caller.
            if (!g_running.load()) {
                std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
                g_run_status.finish(kStatusBadState, false, 0);
            }
            return kStatusBadState;
        }
        opts = g_session.opts();
        state = g_session.state();
        g_running.store(true);
    }

    /* Installs the telemetry hooks and control pump the UI's app-control reads and
     * command submits need; the CLI's frontend-none path never does this. */
    dsd_app_frontend_runtime_start(opts, state);
    dsd_engine_lifecycle_hooks hooks = {};
    hooks.start = engine_lifecycle_start;
    const int rc = dsd_engine_run_with_lifecycle(opts, state, &hooks);
    dsd_app_frontend_runtime_stop();
    {
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        // Retained until the next configure: even a failure shorter than one
        // status poll must survive cleanup and reach the UI with its own session id.
        dsd_android::collect_run_result(g_run_status, rc, g_stop_requested.load());
    }

    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_running.store(false);
        g_configured = false;
    }
    return (rc == 0) ? kStatusOk : kStatusError;
}

JNIEXPORT jlongArray JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeLifecycleStatus(JNIEnv* env, jclass clazz) {
    (void)clazz;
    dsd_android::RunStatus status;
    {
        std::lock_guard<std::mutex> guard(g_lifecycle_lock);
        // #647: a committed receiver ending is published while the run still goes, not after its cleanup.
        dsd_android::note_receiver_fact(g_run_status);
        status = g_run_status;
    }
    const jlong fields[] = {static_cast<jlong>(status.session_id),
                            status.initialized ? 1 : 0,
                            static_cast<jlong>(status.reason),
                            status.run_code,
                            status.device_error,
                            status.input_failure.kind,
                            status.input_failure.native_code,
                            static_cast<jlong>(status.end_cause),
                            static_cast<jlong>(status.receiver_source)};
    constexpr jsize kFieldCount = static_cast<jsize>(sizeof(fields) / sizeof(fields[0]));
    jlongArray out = env->NewLongArray(kFieldCount);
    if (!out) {
        clear_pending_exception(env);
        return nullptr;
    }
    env->SetLongArrayRegion(out, 0, kFieldCount, fields);
    if (clear_pending_exception(env)) {
        env->DeleteLocalRef(out);
        return nullptr;
    }
    return out;
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeStop(JNIEnv* env, jclass clazz, jboolean user_requested,
                                                       jstring cause) {
    (void)clazz;

    /* The stop itself is request_stop(), which the app's teardown calls too (issue #979); it reads the cause only
     * once the stop goes ahead. */
    return request_stop(user_requested == JNI_TRUE, StopCauseSource{dsd_android::kEndLifecycle, env, cause});
}

/**
 * @brief Whether the session is configured or running with a local RTL-SDR (not rtl_tcp) or Airspy (#647).
 *
 * A USB detach stops the engine only for such a session: a retained connection outlives the sessions that used it.
 * Called from the detach broadcast on the main thread, so it takes only the short lifecycle-status lock.
 */
JNIEXPORT jboolean JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeSessionUsesLocalReceiver(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    std::lock_guard<std::mutex> guard(g_lifecycle_lock);
    return g_run_status.uses_local_receiver() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeDestroy(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;

    std::lock_guard<std::mutex> guard(g_lock);
    if (g_running.load()) {
        return kStatusBadState;
    }
    g_initialized.store(false);
    const bool configured = g_configured;
    /* Gives up a session configured and never run (#782), then frees both objects. */
    g_session.destroy();
    g_configured = false;
    /* A session configured and never run ends here: its record no longer says a session owns a local receiver (issue
     * #979). A run's own result ended its record already, and nothing runs now; a configure that failed, early or in
     * the bootstrap, ended it as failed, and one that took a one-shot exit (-h) configured no session, so neither is
     * cancelled here. */
    if (configured) {
        std::lock_guard<std::mutex> status_guard(g_lifecycle_lock);
        g_run_status.discard_configured();
    }
    return kStatusOk;
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeSetUsbFd(JNIEnv* env, jclass clazz, jint sys_fd,
                                                           jboolean reset_first) {
    (void)env;
    (void)clazz;

#ifdef USE_RADIO
    /* USE_RADIO alone is not enough: the radio pipeline builds without an SDR library
     * (rtl_tcp only), and there the descriptor is recorded but nothing ever opens from
     * it. Reporting success would leave the app showing a ready USB source that fails
     * at start with nothing pointing at the missing backend. Clearing stays a success
     * either way, so release paths need no build knowledge. */
    if (sys_fd >= 0 && !rtl_device_preopened_fd_supported()) {
        return kStatusError;
    }
    /* Java owns the descriptor: it comes from a UsbDeviceConnection that the service
     * holds open for the engine's lifetime, and -1 clears the slot on detach. The
     * engine reads it during input setup, so it has to be set before nativeRun. The
     * reset obligation travels bound to it (#782). */
    rtl_device_publish_preopened_fd(static_cast<int>(sys_fd), reset_first == JNI_TRUE ? 1 : 0);
    return kStatusOk;
#else
    (void)sys_fd;
    (void)reset_first;
    return kStatusError;
#endif
}

JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeSetAirspyUsbFd(JNIEnv* env, jclass clazz, jint fd) {
    (void)env;
    (void)clazz;
#ifdef USE_RADIO
    return rtl_device_airspy_set_preopened_fd((int)fd) == 0 ? kStatusOk : kStatusError;
#else
    return fd < 0 ? kStatusOk : kStatusError;
#endif
}

/**
 * @brief The RTL-SDR descriptor whose dongle owes a USB reset before its next open, or -1 (#782).
 *
 * UsbSourceManager records it on the attachment it handed that descriptor with. Lock-free, so the main thread never
 * waits behind a configure.
 */
JNIEXPORT jint JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeUsbResetOwed(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
#ifdef USE_RADIO
    return rtl_device_preopened_fd_reset_owed();
#else
    return -1;
#endif
}

/**
 * @brief The descriptors the engine holds: { RTL-SDR, Airspy }, each -1 when none (#782).
 *
 * UsbSourceManager closes a retired connection once its own descriptor is no longer held. Lock-free reads, so the
 * closer's poll never waits behind a configure.
 */
JNIEXPORT jintArray JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeHeldUsbFds(JNIEnv* env, jclass clazz) {
    (void)clazz;
#ifdef USE_RADIO
    const jint fields[] = {rtl_device_preopened_fd_held(), rtl_device_airspy_preopened_fd_held()};
#else
    const jint fields[] = {-1, -1};
#endif
    constexpr jsize kFieldCount = static_cast<jsize>(sizeof(fields) / sizeof(fields[0]));
    jintArray out = env->NewIntArray(kFieldCount);
    if (!out) {
        clear_pending_exception(env);
        return nullptr;
    }
    env->SetIntArrayRegion(out, 0, kFieldCount, fields);
    if (clear_pending_exception(env)) {
        env->DeleteLocalRef(out);
        return nullptr;
    }
    return out;
}

/**
 * @brief The published descriptors whose connections are retired: { RTL-SDR, Airspy }, each -1 when not (#963).
 *
 * A receiver that stopped completing USB transfers retires the connection it took; the engine never opens it again.
 * Bound to that connection's publish: a fresh connection published with the same descriptor number is not retired.
 * UsbSourceManager replaces a retired connection (close, reopen the same attachment) after the session and before
 * the next one takes it. Each slot's short lock, never held across an open.
 */
JNIEXPORT jintArray JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeRetiredUsbFds(JNIEnv* env, jclass clazz) {
    (void)clazz;
#ifdef USE_RADIO
    const jint fields[] = {rtl_device_preopened_fd_retired(), rtl_device_airspy_preopened_fd_retired()};
#else
    const jint fields[] = {-1, -1};
#endif
    constexpr jsize kFieldCount = static_cast<jsize>(sizeof(fields) / sizeof(fields[0]));
    jintArray out = env->NewIntArray(kFieldCount);
    if (!out) {
        clear_pending_exception(env);
        return nullptr;
    }
    env->SetIntArrayRegion(out, 0, kFieldCount, fields);
    if (clear_pending_exception(env)) {
        env->DeleteLocalRef(out);
        return nullptr;
    }
    return out;
}

JNIEXPORT jboolean JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeIsRunning(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;
    return g_running.load() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeIsUsbFdInUse(JNIEnv* env, jclass clazz) {
    (void)env;
    (void)clazz;

    /* Either backend's descriptor; the teardown's wait asks the same question (issue #979). */
    return dsd_android::receiver_descriptor_held() ? JNI_TRUE : JNI_FALSE;
}

/**
 * @brief A password manager filled the RadioReference sign-in form of session @p token (SignInAutofill.kt).
 *
 * The values are copied out of Java and queued to the Qt thread's relay (DecoderHostAndroid::postSignInFill()), which
 * drops a fill for any other token; with no Qt host they are scrubbed and dropped. A field whose value could not be
 * read counts as not filled, never as filled empty. Takes no engine lock.
 */
JNIEXPORT void JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeSignInFilled(JNIEnv* env, jclass clazz, jint token, jboolean hasUser,
                                                               jstring user, jboolean hasPass, jstring pass) {
    (void)clazz;
    QString username;
    QString password;
    const bool userRead = jstring_to_qstring_scrubbed(env, user, &username);
    const bool passRead = jstring_to_qstring_scrubbed(env, pass, &password);
    dsd_android::DecoderHostAndroid::postSignInFill(static_cast<int>(token), hasUser == JNI_TRUE && userRead, username,
                                                    hasPass == JNI_TRUE && passRead, password);
}

/**
 * @brief The answer to a load or save of the RadioReference password (SavedPassword.kt, on its own thread).
 *
 * The UTF-8 bytes are copied out and queued to the Qt thread (DecoderHostAndroid::postSavedPassword()); the Kotlin side
 * overwrites its array once this returns. A loaded record whose bytes cannot be read counts as one that could not be
 * opened now. No exception is printed: this path logs outcomes only.
 */
JNIEXPORT void JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeSavedPassword(JNIEnv* env, jclass clazz, jint request, jint outcome,
                                                                jbyteArray password) {
    (void)clazz;
    QString text;
    int told = static_cast<int>(outcome);
    if (told == dsd_qt::DecoderHost::SavedPasswordLoaded) {
        const jsize length = password != nullptr ? env->GetArrayLength(password) : 0;
        std::vector<jbyte> bytes(static_cast<size_t>(length > 0 ? length : 0));
        if (!bytes.empty()) {
            env->GetByteArrayRegion(password, 0, length, bytes.data());
        }
        if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
        } else if (!bytes.empty()) {
            text = QString::fromUtf8(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(length));
        }
        if (!bytes.empty()) {
            DSD_SECURE_ZERO(bytes.data(), bytes.size());
        }
        if (text.isEmpty()) {
            told = dsd_qt::DecoderHost::SavedPasswordUnavailable;
        }
    }
    dsd_android::DecoderHostAndroid::postSavedPassword(static_cast<int>(request), told, text);
}

JNIEXPORT jstring JNICALL
Java_io_github_arancormonk_dsdneo_DsdNative_nativeNotificationStatus(JNIEnv* env, jclass clazz) {
    (void)clazz;

    /* Deliberately lock-free with respect to g_lock. This is polled from the service's
     * main thread once a second, and the publisher behind it takes only its own short
     * mutex -- taking g_lock here would put a UI-thread poll behind nativeConfigure's
     * whole bootstrap. */
    char record[DSD_APP_NOTIFICATION_RECORD_SIZE];
    if (dsd_app_notification_encode(record, sizeof(record)) == 0) {
        return nullptr;
    }
    jstring result = env->NewStringUTF(record);
    if (result == nullptr) {
        /* Allocation failure leaves a pending OutOfMemoryError: returning null with it
         * still pending would throw into the service's poll loop instead of handing back
         * a value, so absorb it here and let this poll look like "nothing published". */
        clear_pending_exception(env);
    }
    return result;
}

} // extern "C"
