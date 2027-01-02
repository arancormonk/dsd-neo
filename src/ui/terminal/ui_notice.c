// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* See ui_notice.h. */

#include <dsd-neo/app_control/library_left.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ui_notice.h"

static struct {
    dsd_app_left* left; /* NULL: there is nothing to tell, now or any more */
    int is_read;
    size_t index;      /* of the notice that is shown, or told */
    uint64_t since_ns; /* since when it is to be read without a break; 0 when it is not */
    uint64_t last_ns;  /* the last frame that had it */
    dsd_thread_t thread;
    int has_thread; /* which has @c left until g_is_through */
} g_notice;

static atomic_int g_is_through;
static int g_is_done; /* what the thread came to; read after g_is_through */

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    notice_main(void* arg) {
    (void)arg;
    g_is_done = g_notice.is_read ? dsd_app_left_told(g_notice.left, g_notice.index) : dsd_app_left_read(g_notice.left);
    atomic_store(&g_is_through, 1);
    DSD_THREAD_RETURN;
}

static void
notice_over(void) {
    dsd_app_left_free(g_notice.left);
    g_notice.left = NULL;
}

/* Reads the library, or notes that the notice was told. */
static void
notice_start(void) {
    atomic_store(&g_is_through, 0);
    g_notice.has_thread = dsd_thread_create(&g_notice.thread, notice_main, NULL) == 0;
    if (!g_notice.has_thread) {
        notice_over();
    }
}

static void
notice_join(void) {
    (void)dsd_thread_join(g_notice.thread);
    g_notice.has_thread = 0;
}

/* The thread is through: the first notice, or the next one. One that could not be noted comes at the next start. */
static void
notice_go_on(void) {
    notice_join();
    if (!g_notice.is_read) {
        g_notice.is_read = g_is_done;
    } else {
        g_notice.index++;
    }
    if (!g_notice.is_read || g_notice.index >= dsd_app_left_notice_count(g_notice.left)) {
        notice_over();
    }
}

/* How long it takes to read @p text: as a message of the menus stays (ui_statusf()). */
static uint64_t
reading_ns(const char* text) {
    const uint64_t seconds = 3U + (strlen(text) / 32U);
    return (seconds < 8U ? seconds : 8U) * UINT64_C(1000000000);
}

void
ui_notice_begin(void) {
    ui_notice_end();
    if (dsd_app_library_source() != DSD_APP_LISTS_LIBRARY || !dsd_fd_is_console(DSD_STDOUT_FILENO)) {
        return;
    }
    g_notice.is_read = 0;
    g_notice.index = 0;
    g_notice.since_ns = 0;
    g_notice.left = dsd_app_left_new();
    if (g_notice.left != NULL) {
        notice_start();
    }
}

const char*
ui_notice_text(void) {
    if (g_notice.has_thread && atomic_load(&g_is_through)) {
        notice_go_on();
    }
    const int is_ready = g_notice.left != NULL && !g_notice.has_thread;
    return is_ready ? dsd_app_left_notice(g_notice.left, g_notice.index) : NULL;
}

void
ui_notice_drawn(int is_whole, uint64_t now_ns) {
    static const uint64_t k_break_ns = UINT64_C(1000000000);
    if (!is_whole || g_notice.left == NULL || g_notice.has_thread) {
        g_notice.since_ns = 0;
        return;
    }
    if (g_notice.since_ns == 0U || now_ns - g_notice.last_ns >= k_break_ns) {
        g_notice.since_ns = now_ns;
    }
    g_notice.last_ns = now_ns;
    if (now_ns - g_notice.since_ns >= reading_ns(dsd_app_left_notice(g_notice.left, g_notice.index))) {
        g_notice.since_ns = 0;
        notice_start();
    }
}

void
ui_notice_end(void) {
    if (g_notice.has_thread) {
        notice_join();
    }
    notice_over();
}
