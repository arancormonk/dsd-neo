// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(misc-use-internal-linkage)
/*
 * Focused checks for terminal header/footer panel contracts without a real
 * curses screen.
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/library_left.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/panels.h>
#include <dsd-neo/ui/ui_prims.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "ui_notice.h"
#include "ui_text.h"

/* attron() and attroff() take NCURSES_ATTR_T under ncurses and chtype under PDCurses (Windows); the stubs follow the
 * selected curses. */
#if defined(DSD_USE_PDCURSES)
typedef chtype stub_attr_t;
#else
typedef NCURSES_ATTR_T stub_attr_t;
#endif

/* Of no screen. The data of curses that footer.c names has to be here: with CURSES_LIBRARY, PDCurses' import library
   cannot give it. */
WINDOW* stdscr;
int LINES = 2;
int COLS = 80;

const char GIT_TAG[] = "test-tag";
const char GIT_HASH[] = "test-hash";

static int g_attron_calls;
static int g_attroff_calls;
static int g_hr_calls;
static int g_printw_calls;
static stub_attr_t g_last_attron;
static stub_attr_t g_last_attroff;
static char g_last_printw[256];

static void
reset_calls(void) {
    g_attron_calls = 0;
    g_attroff_calls = 0;
    g_hr_calls = 0;
    g_printw_calls = 0;
    g_last_attron = 0;
    g_last_attroff = 0;
    g_last_printw[0] = '\0';
}

int
attron(stub_attr_t attrs) { // NOLINT(misc-use-internal-linkage)
    g_attron_calls++;
    g_last_attron = attrs;
    return 0;
}

int
attroff(stub_attr_t attrs) { // NOLINT(misc-use-internal-linkage)
    g_attroff_calls++;
    g_last_attroff = attrs;
    return 0;
}

int
printw(const char* fmt, ...) { // NOLINT(misc-use-internal-linkage)
    va_list ap;
    va_start(ap, fmt);
    DSD_VSNPRINTF(g_last_printw, sizeof g_last_printw, fmt, ap);
    va_end(ap);
    g_printw_calls++;
    return 0;
}

void
ui_print_hr(void) { // NOLINT(misc-use-internal-linkage)
    g_hr_calls++;
}

/* ---- What the library has to tell ---- */

static uint64_t g_now_ns = 1;
static int g_menu_is_open;
static int g_is_console = 1;
static dsd_app_lists g_lists = DSD_APP_LISTS_LIBRARY;
static int g_can_read = 1;
static size_t g_notices;
static atomic_int g_told;  /* a bit for each that was noted */
static atomic_int g_lefts; /* how many were not freed */
static atomic_int g_reads;

struct dsd_app_left {
    int is_read;
};

uint64_t
test_mono_ns(void) {
    return g_now_ns;
}

int
test_is_console(int fd) {
    (void)fd;
    return g_is_console;
}

int
ui_text_cells(int unicode, const char* text, size_t len) {
    (void)unicode;
    (void)text;
    return (int)len;
}

int
ui_menu_is_open(void) {
    return g_menu_is_open;
}

int
ui_text_unicode_output(void) {
    return 1;
}

size_t
ui_text_sanitize(int unicode, const char* text, size_t len, char* out, size_t out_size) {
    (void)unicode;
    DSD_SNPRINTF(out, out_size, "%.*s", (int)len, text);
    return strlen(out);
}

dsd_app_lists
dsd_app_library_source(void) {
    return g_lists;
}

dsd_app_left*
dsd_app_left_new(void) {
    static dsd_app_left left;
    left.is_read = 0;
    atomic_fetch_add(&g_lefts, 1);
    return &left;
}

void
dsd_app_left_free(dsd_app_left* left) {
    if (left != NULL) {
        atomic_fetch_sub(&g_lefts, 1);
    }
}

int
dsd_app_left_read(dsd_app_left* left) {
    atomic_fetch_add(&g_reads, 1);
    left->is_read = g_can_read;
    return g_can_read;
}

size_t
dsd_app_left_notice_count(const dsd_app_left* left) {
    assert(left->is_read);
    return g_notices;
}

const char*
dsd_app_left_notice(const dsd_app_left* left, size_t index) {
    static const char* const k_texts[] = {"The first one.", "The second one, which is longer than one row of 32."};
    assert(left->is_read && index < g_notices);
    return k_texts[index];
}

int
dsd_app_left_told(dsd_app_left* left, size_t index) {
    assert(left->is_read);
    atomic_fetch_add(&g_told, 1 << index);
    return 1;
}

static void
test_header_null_opts_is_noop(void) {
    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof state);

    reset_calls();
    ui_panel_header_render(NULL, &state);

    assert(g_attron_calls == 0);
    assert(g_attroff_calls == 0);
    assert(g_hr_calls == 0);
    assert(g_printw_calls == 0);
}

static void
test_header_compact_shows_indicator_and_banner_color(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.frontend_terminal_display.terminal_compact = 1;

    reset_calls();
    ui_panel_header_render(&opts, &state);

    assert(g_attron_calls == 2);
    assert(g_attroff_calls == 1);
    assert(g_last_attroff == COLOR_PAIR(6));
    assert(g_last_attron == COLOR_PAIR(4));
    assert(g_hr_calls == 2);
    assert(g_printw_calls == 1);
    assert(strstr(g_last_printw, "test-tag") != NULL);
    assert(strstr(g_last_printw, "test-hash") != NULL);
    assert(strstr(g_last_printw, "Compact (c)") != NULL);
}

static void
test_header_full_renders_banner_and_body_colors(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    reset_calls();
    ui_panel_header_render(&opts, &state);

    assert(g_attron_calls == 2);
    assert(g_attroff_calls == 1);
    assert(g_last_attroff == COLOR_PAIR(6));
    assert(g_last_attron == COLOR_PAIR(4));
    assert(g_hr_calls == 2);
    assert(g_printw_calls == 1);
    assert(strstr(g_last_printw, "Compact (c)") == NULL);
}

static void
test_footer_null_inputs_are_noop(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    reset_calls();
    ui_panel_footer_status_render(NULL, &state);
    ui_panel_footer_status_render(&opts, NULL);

    assert(g_attron_calls == 0);
    assert(g_attroff_calls == 0);
    assert(g_hr_calls == 0);
    assert(g_printw_calls == 0);
}

static void
test_footer_active_toast_renders_without_clearing(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(state.ui_msg, sizeof state.ui_msg, "muted");
    state.ui_msg_expire = time(NULL) + 60;

    reset_calls();
    ui_panel_footer_status_render(&opts, &state);

    assert(g_attron_calls == 1);
    assert(g_last_attron == COLOR_PAIR(2));
    assert(g_attroff_calls == 1);
    assert(g_last_attroff == COLOR_PAIR(2));
    assert(g_hr_calls == 1);
    assert(g_printw_calls == 1);
    assert(strstr(g_last_printw, "muted") != NULL);
    assert(strcmp(state.ui_msg, "muted") == 0);
}

static void
test_footer_expired_toast_clears_snapshot_only(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(state.ui_msg, sizeof state.ui_msg, "expired");
    state.ui_msg_expire = time(NULL) - 1;

    reset_calls();
    ui_panel_footer_status_render(&opts, &state);

    assert(g_attron_calls == 0);
    assert(g_attroff_calls == 0);
    assert(g_hr_calls == 0);
    assert(g_printw_calls == 0);
    assert(state.ui_msg[0] == '\0');
    assert(state.ui_msg_expire == 0);
}

/* A frame @p ms later. @return What its message line has; "" for none. */
static const char*
frame_after(unsigned ms, dsd_state* state) {
    static dsd_opts opts;
    g_now_ns += (uint64_t)ms * 1000000U;
    reset_calls();
    ui_panel_footer_status_render(&opts, state);
    return g_last_printw;
}

#define FIRST  "| The first one.\n"
#define SECOND "| The second one, which is longer than one row of 32.\n"

enum { TURNS_MAX = 20000 }; /* of a millisecond at least */

/* Frames without a passing of time until one has @p text. */
static void
await_line(const char* text, dsd_state* state) {
    int turns = 0;
    while (strcmp(frame_after(0, state), text) != 0) {
        turns++;
        assert(turns < TURNS_MAX);
        dsd_sleep_ms(1);
    }
}

/* Frames until nothing is left to tell; none of them has a line. */
static void
await_end(dsd_state* state) {
    for (int turns = 0; atomic_load(&g_lefts) != 0; turns++) {
        assert(turns < TURNS_MAX && frame_after(1, state)[0] == '\0');
        dsd_sleep_ms(1);
    }
}

/* @p text stands for @p ms, a frame every 100 of them, and is not noted as told in that time. */
static void
expect_stands(const char* text, unsigned ms, dsd_state* state) {
    const int told = atomic_load(&g_told);
    for (unsigned at = 0; at < ms; at += 100U) {
        assert(strcmp(frame_after(100, state), text) == 0 && atomic_load(&g_told) == told);
    }
}

/* Each notice stands for its time without a break, is told then, and the next one comes. */
static void
test_notices_are_told_once_read(void) {
    static dsd_state state;
    g_notices = 2;
    ui_notice_begin();
    await_line(FIRST, &state);
    expect_stands(FIRST, 2900, &state);
    /* The decoder has something to say: the time begins anew. */
    DSD_SNPRINTF(state.ui_msg, sizeof state.ui_msg, "%s", "Muted");
    state.ui_msg_expire = time(NULL) + 60;
    assert(strcmp(frame_after(50, &state), "| Muted\n") == 0);
    state.ui_msg_expire = time(NULL) - 1;
    expect_stands(FIRST, 2900, &state);
    /* So it does for a menu over it, */
    g_menu_is_open = 1;
    (void)frame_after(50, &state);
    g_menu_is_open = 0;
    expect_stands(FIRST, 2900, &state);
    /* for a screen without room for all of it and the line below, where it is not drawn, */
    LINES = 1;
    assert(strcmp(frame_after(50, &state), "") == 0);
    LINES = 2;
    COLS = 10;
    assert(strcmp(frame_after(50, &state), "") == 0);
    COLS = 80;
    expect_stands(FIRST, 2900, &state);
    /* and for a program that was stopped for a while. */
    assert(strcmp(frame_after(60000, &state), FIRST) == 0);
    expect_stands(FIRST, 2900, &state);
    assert(strcmp(frame_after(100, &state), FIRST) == 0); /* the last frame that it needs */
    await_line(SECOND, &state);
    assert(atomic_load(&g_told) == 1);
    expect_stands(SECOND, 3900, &state);
    (void)frame_after(100, &state);
    await_end(&state); /* there is no third one */
    assert(atomic_load(&g_told) == 3 && atomic_load(&g_reads) == 1);
    ui_notice_end();
}

/* Nothing to tell, a library that cannot be read, a program that has none, and a screen that nobody sees. */
static void
test_no_notices(void) {
    static dsd_state state;
    atomic_store(&g_told, 0);
    for (int i = 0; i < 2; i++) {
        g_notices = (size_t)i;
        g_can_read = i == 0;
        ui_notice_begin();
        await_end(&state);
    }
    g_can_read = 1;
    const int reads = atomic_load(&g_reads);
    for (int i = 0; i < 2; i++) {
        g_lists = i == 0 ? DSD_APP_LISTS_OLD : DSD_APP_LISTS_LIBRARY;
        g_is_console = i == 0;
        ui_notice_begin();
        assert(frame_after(100, &state)[0] == '\0');
        ui_notice_end();
        assert(atomic_load(&g_reads) == reads);
    }
    g_is_console = 1;
    /* The screen closes before anybody has read it. */
    ui_notice_begin();
    await_line(FIRST, &state);
    expect_stands(FIRST, 2000, &state);
    ui_notice_end();
    assert(atomic_load(&g_lefts) == 0 && atomic_load(&g_told) == 0 && frame_after(1, &state)[0] == '\0');
    ui_notice_begin();
    ui_notice_end();
    assert(atomic_load(&g_lefts) == 0);
}

int
main(void) {
    test_header_null_opts_is_noop();
    test_header_compact_shows_indicator_and_banner_color();
    test_header_full_renders_banner_and_body_colors();
    test_footer_null_inputs_are_noop();
    test_footer_active_toast_renders_without_clearing();
    test_footer_expired_toast_clears_snapshot_only();
    test_notices_are_told_once_read();
    test_no_notices();
    return 0;
}

// NOLINTEND(misc-use-internal-linkage)
