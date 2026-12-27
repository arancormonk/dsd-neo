// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The stderr line state behind DSD_FPRINTF(), DSD_DIAG_FPRINTF() and the logger (console_line.h).
 *
 * A leaf: it uses only the C library (its lock is stderr's own stdio lock), so dsd-neo_safe_api can link it into
 * every target.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/console_line.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "console_line_test_support.h"

/* A formatted length (an int, so at most INT_MAX) plus its terminator always fits a size_t. */
_Static_assert(SIZE_MAX > (size_t)INT_MAX, "size_t must hold any int length plus one");

/* The console lock is stderr's own stdio lock: the state check, the separator, the message and the state update run
   under it, so a print through these functions and a plain stdio write to stderr never interleave, and the writes
   inside take the stream's lock again only recursively (cheaply) or not at all. */
#if defined(_WIN32)
static void
console_lock(void) {
    _lock_file(stderr);
}

static void
console_unlock(void) {
    _unlock_file(stderr);
}

static size_t
console_fwrite_locked(const char* bytes, size_t len) {
    return _fwrite_nolock(bytes, 1U, len, stderr);
}
#else
/* ThreadSanitizer does not see the C library's stream lock (libc is not instrumented), so a TSan build tells it that
   flockfile() acquires and funlockfile() releases: the accesses under the lock are ordered, as they are at run time.
   CMake defines DSD_CONSOLE_TSAN in a ThreadSanitizer build. */
#if defined(DSD_CONSOLE_TSAN)
#include <sanitizer/tsan_interface.h>
#endif

static void
console_lock(void) {
    flockfile(stderr);
#if defined(DSD_CONSOLE_TSAN)
    __tsan_acquire(stderr);
#endif
}

static void
console_unlock(void) {
#if defined(DSD_CONSOLE_TSAN)
    __tsan_release(stderr);
#endif
    funlockfile(stderr);
}

static size_t
console_fwrite_locked(const char* bytes, size_t len) {
#if defined(__GLIBC__)
    return fwrite_unlocked(bytes, 1U, len, stderr);
#else
    /* No portable unlocked fwrite: the stream's lock is taken again, recursively. */
    return fwrite(bytes, 1U, len, stderr);
#endif
}
#endif

/* Prints shorter than this are formatted on the stack; longer ones take one allocation of their exact size. */
#define CONSOLE_STACK_BYTES 1024

/* Guarded by the console lock (console_lock()). */
static dsd_console_line_state g_line_state = DSD_CONSOLE_LINE_CLOSED;
static dsd_console_test_writer_fn g_test_writer = NULL;
static void* g_test_writer_ctx = NULL;

/* The tap and whether what it got last leaves a line open. Guarded by the console lock. */
static dsd_console_tap_fn g_tap = NULL;
static void* g_tap_ctx = NULL;
static int g_tap_line_open = 0;

/* Set by a test before the prints it affects; read outside the lock, where the print is formatted. */
static int g_test_fail_allocation = 0;

/* What dsd_console_write_error() kept while stderr was hidden (dsd_console_hide()), until dsd_console_write_kept()
   writes it: the messages as they were written, back to back, with their lengths and line kinds (a continuation is
   written again as one, so it still joins the line before it). Guarded by the console lock, as is whether stderr is hidden: the decision to keep
   a message and its write are one step, and so are hiding (or showing) stderr and starting (or stopping) the keeping,
   so no error falls between them and none is shown twice. */
typedef struct {
    int hidden;
    char text[DSD_CONSOLE_HELD_ERROR_BYTES_MAX];
    size_t len;
    size_t lens[DSD_CONSOLE_HELD_ERRORS_MAX];
    dsd_console_kind kinds[DSD_CONSOLE_HELD_ERRORS_MAX];
    unsigned kept;
    unsigned long dropped;
} console_held_errors;

static console_held_errors g_held;

static int
console_sgr_param(char c) {
    return (c >= '0' && c <= '9') || c == ';';
}

/* Length of the complete colour sequence (ESC [ digits/semicolons m) that ends right before bytes[end], else 0. */
static size_t
console_sgr_ending_at(const char* bytes, size_t end) {
    if (end < 3U || bytes[end - 1U] != 'm') {
        return 0U;
    }
    size_t i = end - 1U;
    while (i > 0U && console_sgr_param(bytes[i - 1U])) {
        i--;
    }
    if (i < 2U || bytes[i - 1U] != '[' || bytes[i - 2U] != '\x1b') {
        return 0U;
    }
    return end - (i - 2U);
}

/* Length of the complete colour sequence that starts at bytes[start], else 0. */
static size_t
console_sgr_starting_at(const char* bytes, size_t start, size_t len) {
    if (len - start < 3U || bytes[start] != '\x1b' || bytes[start + 1U] != '[') {
        return 0U;
    }
    size_t i = start + 2U;
    while (i < len && console_sgr_param(bytes[i])) {
        i++;
    }
    if (i < len && bytes[i] == 'm') {
        return i + 1U - start;
    }
    return 0U;
}

/* The end of @p len bytes with any trailing run of colour sequences left out: 0 when they are all colour. */
static size_t
console_text_end(const char* bytes, size_t len) {
    size_t end = len;
    for (;;) {
        const size_t sgr = console_sgr_ending_at(bytes, end);
        if (sgr == 0U) {
            return end;
        }
        end -= sgr;
    }
}

/* The state @p len accepted bytes leave, read from their last byte that is not part of a trailing colour run. */
static dsd_console_line_state
console_state_after(const char* bytes, size_t len, dsd_console_line_state before) {
    const size_t end = console_text_end(bytes, len);
    if (end == 0U) {
        return before;
    }
    return bytes[end - 1U] == '\n' ? DSD_CONSOLE_LINE_CLOSED : DSD_CONSOLE_LINE_OPEN;
}

/* Whether the message's first byte after any leading colour sequences is a newline: it starts its own line. */
static int
console_starts_with_newline(const char* bytes, size_t len) {
    size_t i = 0U;
    for (;;) {
        const size_t sgr = console_sgr_starting_at(bytes, i, len);
        if (sgr == 0U) {
            break;
        }
        i += sgr;
    }
    return i < len && bytes[i] == '\n';
}

/* One write to the stream; returns the count of leading bytes accepted. Caller holds the lock. */
static size_t
console_put_locked(const char* bytes, size_t len) {
    size_t accepted;
    if (g_test_writer != NULL) {
        accepted = g_test_writer(bytes, len, g_test_writer_ctx);
    } else {
        accepted = console_fwrite_locked(bytes, len);
    }
    return accepted > len ? len : accepted;
}

/* The separator a diagnostic needs, the message, and the state they leave. 0 < len <= INT_MAX. Caller holds the
   lock. */
static int
console_write_locked(dsd_console_kind kind, const char* bytes, size_t len) {
    dsd_console_line_state state = g_line_state;
    if (kind == DSD_CONSOLE_DIAGNOSTIC && state == DSD_CONSOLE_LINE_OPEN && !console_starts_with_newline(bytes, len)) {
        if (console_put_locked("\n", 1U) != 1U) {
            return -1; /* the line is still open; the message is not attempted */
        }
        state = DSD_CONSOLE_LINE_CLOSED;
        g_line_state = state;
    }
    const size_t accepted = console_put_locked(bytes, len);
    dsd_console_line_state next = console_state_after(bytes, accepted, state);
    /* Only a lead-in with text is one; colour alone leaves the line as it was. */
    if (kind == DSD_CONSOLE_PREFIX && accepted == len && next == DSD_CONSOLE_LINE_OPEN
        && console_text_end(bytes, accepted) > 0U) {
        next = DSD_CONSOLE_LINE_PREFIX;
    }
    g_line_state = next;
    return accepted == len ? (int)len : -1;
}

/* End the line the tap has open where stderr's ends: before a diagnostic that starts one of its own, and at a line break
   in text the tap does not get (@p tapped is 0). Caller holds the lock. */
static void
console_tap_separate_locked(dsd_console_kind kind, const char* bytes, size_t len, int tapped) {
    if (!g_tap_line_open) {
        return;
    }
    const int ends = tapped ? kind == DSD_CONSOLE_DIAGNOSTIC && !console_starts_with_newline(bytes, len)
                            : kind == DSD_CONSOLE_DIAGNOSTIC || memchr(bytes, '\n', len) != NULL;
    if (ends) {
        g_tap_line_open = 0;
        g_tap("\n", 1U, g_tap_ctx);
    }
}

/* One write for dsd_console_write() (@p tapped) and the logger's. */
static int
console_write_bytes(dsd_console_kind kind, const char* bytes, size_t len, int tapped) {
    if (len == 0U) {
        return 0;
    }
    if (bytes == NULL || len > (size_t)INT_MAX) {
        return -1;
    }
    console_lock();
    if (g_tap != NULL) {
        console_tap_separate_locked(kind, bytes, len, tapped);
        if (tapped) {
            g_tap_line_open = bytes[len - 1U] != '\n';
            g_tap(bytes, len, g_tap_ctx);
        }
    }
    const int rc = console_write_locked(kind, bytes, len);
    console_unlock();
    return rc;
}

int
dsd_console_write(dsd_console_kind kind, const char* bytes, size_t len) {
    return console_write_bytes(kind, bytes, len, 1);
}

int
dsd_console_write_log(dsd_console_kind kind, const char* bytes, size_t len) {
    return console_write_bytes(kind, bytes, len, 0);
}

void
dsd_console_set_tap(dsd_console_tap_fn fn, void* ctx) {
    console_lock();
    g_tap = fn;
    g_tap_ctx = fn != NULL ? ctx : NULL;
    g_tap_line_open = 0;
    console_unlock();
}

int
dsd_console_vfprintf(dsd_console_kind kind, const char* fmt, va_list ap) {
    if (fmt == NULL) {
        return -1;
    }
    char stack_buf[CONSOLE_STACK_BYTES];
    va_list first;
    va_copy(first, ap);
    const int n = DSD_VSNPRINTF(stack_buf, sizeof stack_buf, fmt, first);
    va_end(first);
    if (n < 0) {
        return -1;
    }
    if ((size_t)n < sizeof stack_buf) {
        return dsd_console_write(kind, stack_buf, (size_t)n);
    }

    /* n <= INT_MAX < SIZE_MAX (checked where the file starts), so n + 1 fits a size_t. */
    const size_t capacity = (size_t)n + 1U;
    char* heap_buf = g_test_fail_allocation != 0 ? NULL : (char*)malloc(capacity);
    if (heap_buf == NULL) {
        return -1; /* dropped whole: nothing written, the state kept */
    }
    va_list second;
    va_copy(second, ap);
    const int again = DSD_VSNPRINTF(heap_buf, capacity, fmt, second);
    va_end(second);
    const int rc = again == n ? dsd_console_write(kind, heap_buf, (size_t)n) : -1;
    free(heap_buf);
    return rc;
}

/* Keep a copy of an error written while stderr is hidden: whole, or only counted when it does not fit. Caller holds
   the lock. */
static void
console_keep_locked(dsd_console_kind kind, const char* bytes, size_t len) {
    if (g_held.kept < DSD_CONSOLE_HELD_ERRORS_MAX && len <= sizeof g_held.text - g_held.len) {
        DSD_MEMCPY(g_held.text + g_held.len, bytes, len);
        g_held.len += len;
        g_held.kinds[g_held.kept] = kind;
        g_held.lens[g_held.kept++] = len;
    } else {
        g_held.dropped++;
    }
}

/* Write what was kept, after @p header (when not NULL), then how many were not kept, and forget it. Caller holds the
   lock. */
static void
console_show_held_locked(const char* header) {
    if (g_held.kept > 0U || g_held.dropped > 0U) {
        if (header != NULL && header[0] != '\0') {
            (void)console_write_locked(DSD_CONSOLE_DIAGNOSTIC, header, strlen(header));
        }
        size_t at = 0U;
        for (unsigned i = 0; i < g_held.kept; i++) {
            if (g_held.lens[i] > 0U) {
                (void)console_write_locked(g_held.kinds[i], g_held.text + at, g_held.lens[i]);
            }
            at += g_held.lens[i];
        }
        if (g_held.dropped > 0U) {
            char line[64];
            const int n = DSD_SNPRINTF(line, sizeof line,
                                       g_held.dropped == 1U ? "(%lu more message was not kept)\n"
                                                            : "(%lu more messages were not kept)\n",
                                       g_held.dropped);
            if (n > 0 && (size_t)n < sizeof line) {
                (void)console_write_locked(DSD_CONSOLE_DIAGNOSTIC, line, (size_t)n);
            }
        }
    }
    g_held.len = 0U;
    g_held.kept = 0U;
    g_held.dropped = 0U;
}

int
dsd_console_write_error(dsd_console_kind kind, const char* bytes, size_t len) {
    if (len == 0U) {
        return 0;
    }
    if (bytes == NULL || len > (size_t)INT_MAX) {
        return -1;
    }
    console_lock();
    if (g_held.hidden) {
        console_keep_locked(kind, bytes, len);
    }
    if (g_tap != NULL) {
        console_tap_separate_locked(kind, bytes, len, 0);
    }
    const int rc = console_write_locked(kind, bytes, len);
    console_unlock();
    return rc;
}

int
dsd_console_hide(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state* saved_state) {
    if (change == NULL) {
        return -1;
    }
    console_lock();
    (void)fflush(stderr);
    const int rc = change(ctx);
    if (rc == 0) {
        if (saved_state != NULL) {
            *saved_state = g_line_state;
        }
        g_line_state = DSD_CONSOLE_LINE_CLOSED;
        g_held.hidden = 1;
    }
    console_unlock();
    return rc;
}

int
dsd_console_show(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state state) {
    if (change == NULL) {
        return -1;
    }
    console_lock();
    (void)fflush(stderr);
    const int rc = change(ctx);
    if (rc == 0) {
        g_line_state = state;
        g_held.hidden = 0;
    }
    console_unlock();
    return rc;
}

void
dsd_console_write_kept(const char* header) {
    console_lock();
    if (!g_held.hidden) {
        console_show_held_locked(header);
    }
    console_unlock();
}

int
dsd_console_redirect(int (*change)(const void* ctx), const void* ctx, dsd_console_line_state new_state,
                     dsd_console_line_state* saved_state) {
    if (change == NULL) {
        return -1;
    }
    console_lock();
    (void)fflush(stderr);
    const int rc = change(ctx);
    if (rc == 0) {
        if (saved_state != NULL) {
            *saved_state = g_line_state;
        }
        g_line_state = new_state;
    }
    console_unlock();
    return rc;
}

void
dsd_console_note_line_closed(void) {
    console_lock();
    g_line_state = DSD_CONSOLE_LINE_CLOSED;
    console_unlock();
}

void
dsd_console_test_set_writer(dsd_console_test_writer_fn fn, void* ctx) {
    console_lock();
    g_test_writer = fn;
    g_test_writer_ctx = fn != NULL ? ctx : NULL;
    console_unlock();
}

void
dsd_console_test_fail_allocation(int fail) {
    g_test_fail_allocation = fail != 0;
}

void
dsd_console_test_set_state(dsd_console_line_state state) {
    console_lock();
    g_line_state = state;
    console_unlock();
}

int
dsd_console_test_hidden(void) {
    console_lock();
    const int hidden = g_held.hidden;
    console_unlock();
    return hidden;
}

void
dsd_console_test_reset_hidden(void) {
    console_lock();
    g_held.hidden = 0;
    g_held.len = 0U;
    g_held.kept = 0U;
    g_held.dropped = 0U;
    console_unlock();
}

dsd_console_line_state
dsd_console_test_state(void) {
    console_lock();
    const dsd_console_line_state state = g_line_state;
    console_unlock();
    return state;
}
