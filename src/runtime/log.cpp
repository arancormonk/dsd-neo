// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Runtime logging implementation for environment-independent logging.
 *
 * Implements the low-level write routine used by logging macros, plus sink
 * selection so an embedding application process can divert log output to the
 * platform's native logging facility instead of stderr.
 */

#include <atomic>
#include <cstdarg>
#include <cstring>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/unicode.h>
#include <new>
#include <set>
#include <string>
#include <utility>
#include "dsd-neo/core/safe_api.h"

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace {

/** Sentinel stored until the sink has been resolved from the environment. */
constexpr int kLogSinkUnresolved = -1;

struct LogTap {
    dsd_neo_log_tap_fn fn;
    void* ctx;
};

std::atomic<const LogTap*> g_log_tap{nullptr};
thread_local bool g_in_tap = false;

/* dsd_neo_log_capture_error()'s buffer for this thread, or none. */
thread_local char* g_error_capture = nullptr;
thread_local size_t g_error_capture_size = 0;
/* dsd_neo_log_hush() */
thread_local int g_hushed = 0;
/* dsd_neo_log_once(): what was said since, or none. */
thread_local std::set<std::string>* g_said = nullptr;

/* Whether this thread does not say @p text: it is hushed, or has said it before and says nothing twice now. Without the
   memory to tell it is said. */
bool
is_held_back(const char* text) {
    if (g_hushed != 0 || g_said == nullptr) {
        return g_hushed != 0;
    }
    try {
        return !g_said->insert(text).second;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

std::atomic<int> g_log_sink{kLogSinkUnresolved};

/**
 * @brief Derive the default sink from the `DSD_NEO_LOG_SINK` environment variable.
 *
 * @return Sink value as an int.
 */
int
log_sink_from_env(void) {
    const dsd_env_value v_value("DSD_NEO_LOG_SINK");
    const char* v = v_value.c_str();
    if (v != nullptr && (v[0] == 'p' || v[0] == 'P' || v[0] == 'l' || v[0] == 'L')) {
        /* "platform" or "logcat" */
        return (int)DSD_NEO_LOG_SINK_PLATFORM;
    }
    return (int)DSD_NEO_LOG_SINK_STDERR;
}

/**
 * @brief Fetch the active sink, resolving the environment default exactly once.
 *
 * @return Sink value as an int.
 */
int
log_sink_current(void) {
    int sink = g_log_sink.load(std::memory_order_relaxed);
    if (sink == kLogSinkUnresolved) {
        sink = log_sink_from_env();
        int expected = kLogSinkUnresolved;
        if (!g_log_sink.compare_exchange_strong(expected, sink, std::memory_order_relaxed)) {
            /* Another thread resolved or explicitly set the sink first. */
            sink = expected;
        }
    }
    return sink;
}

#ifdef __ANDROID__
/**
 * @brief Emit one already-formatted message to logcat at the mapped priority.
 *
 * @param level Severity of the message.
 * @param text  NUL-terminated message body.
 */
void
log_write_android(dsd_neo_log_level_t level, const char* text) {
    int prio = ANDROID_LOG_INFO;
    switch (level) {
        case LOG_LEVEL_ERROR: prio = ANDROID_LOG_ERROR; break;
        case LOG_LEVEL_WARN: prio = ANDROID_LOG_WARN; break;
        case LOG_LEVEL_INFO: prio = ANDROID_LOG_INFO; break;
        case LOG_LEVEL_DEBUG: prio = ANDROID_LOG_DEBUG; break;
        default: break;
    }
    (void)__android_log_write(prio, "dsd-neo", text);
}
#endif

} // namespace

extern "C" void
// cppcheck-suppress funcArgNamesDifferentUnnamed -- runtime/log.h declares the same named ctx parameter.
dsd_neo_log_set_tap(dsd_neo_log_tap_fn fn, void* ctx) {
    if (!fn) {
        return;
    }
    const auto* record = new LogTap{fn, ctx};
    const LogTap* expected = nullptr;
    if (!g_log_tap.compare_exchange_strong(expected, record, std::memory_order_release, std::memory_order_relaxed)) {
        delete record;
    }
}

extern "C" void
dsd_neo_log_capture_error(char* buf, size_t size) {
    g_error_capture = size > 0 ? buf : nullptr;
    g_error_capture_size = g_error_capture ? size : 0;
    if (g_error_capture) {
        g_error_capture[0] = '\0';
    }
}

extern "C" void
dsd_neo_log_capture_forget(void) {
    if (g_error_capture) {
        g_error_capture[0] = '\0';
    }
}

extern "C" int
dsd_neo_log_hush(int on) {
    const int before = g_hushed;
    g_hushed = on;
    return before;
}

extern "C" void
dsd_neo_log_once(int on) {
    delete g_said;
    g_said = on != 0 ? new (std::nothrow) std::set<std::string>() : nullptr;
}

extern "C" void
dsd_neo_log_set_sink(dsd_neo_log_sink_t sink) {
    g_log_sink.store((int)sink, std::memory_order_relaxed);
}

extern "C" dsd_neo_log_sink_t
dsd_neo_log_get_sink(void) {
    return (dsd_neo_log_sink_t)log_sink_current();
}

namespace {

/**
 * @brief Format, tap and write one message of the given stderr line kind.
 *
 * @param kind   How the message relates to the stderr line (console_line.h).
 * @param level  Log severity for the message.
 * @param format printf-style format string.
 * @param args   Arguments for @p format.
 */
void log_write_va(dsd_console_kind kind, dsd_neo_log_level_t level, const char* format, va_list args)
    DSD_ATTR_FORMAT(printf, 3, 0);

void
log_write_va(dsd_console_kind kind, dsd_neo_log_level_t level, const char* format, va_list args) {
    /* Format into a temporary buffer first so we can apply ASCII fallback if needed. */
    char buf[4096];
    DSD_VSNPRINTF(buf, sizeof(buf), format, args);
    if (is_held_back(buf)) {
        return;
    }

    /* Writable only where the platform sink trims the message in place. */
#ifdef __ANDROID__
    char* out = buf;
#else
    const char* out = buf;
#endif
    char safe[4096];
    if (!dsd_unicode_supported()) {
        dsd_ascii_fallback(buf, safe, sizeof(safe));
        out = safe;
    }

    /* The message as formatted, not as the terminal shows it: a caller matches the paths it names, and an ASCII
       fallback would have replaced their non-ASCII characters. */
    if (level == LOG_LEVEL_ERROR && g_error_capture && g_error_capture[0] == '\0') {
        DSD_SNPRINTF(g_error_capture, g_error_capture_size, "%s", buf);
    }

    const auto* tap = g_log_tap.load(std::memory_order_acquire);
    if (tap && !g_in_tap) {
        g_in_tap = true;
        tap->fn(level, out, tap->ctx);
        g_in_tap = false;
    }

    const int sink = log_sink_current();
#ifdef __ANDROID__
    if (sink == (int)DSD_NEO_LOG_SINK_PLATFORM) {
        /* Each logcat record is already one line; a trailing newline would show
           up as a spurious blank entry. */
        size_t len = strlen(out);
        while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) {
            len--;
            out[len] = '\0';
        }
        log_write_android(level, out);
        return;
    }
#else
    /* No native facility off-Android: PLATFORM falls through to stderr. */
    (void)sink;
#endif

    /* The message up to its first NUL, as fputs() wrote it, with the line handling of its kind. An error is also kept
       while the terminal UI hides stderr, decided with the write under the console lock (issue #1023). */
    if (level == LOG_LEVEL_ERROR) {
        (void)dsd_console_write_error(kind, out, std::strlen(out));
    } else {
        (void)dsd_console_write_log(kind, out, std::strlen(out));
    }
}

} // namespace

extern "C" void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    if (format == nullptr) {
        return;
    }
    va_list args;
    va_start(args, format);
    log_write_va(DSD_CONSOLE_DIAGNOSTIC, level, format, args);
    va_end(args);
}

extern "C" void
dsd_neo_log_write_as(dsd_console_kind kind, dsd_neo_log_level_t level, const char* format, ...) {
    if (format == nullptr) {
        return;
    }
    va_list args;
    va_start(args, format);
    log_write_va(kind, level, format, args);
    va_end(args);
}
