// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Lifecycle contracts for the async UI wrapper without starting a real curses thread.
 */

#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ncurses.h>
#include <dsd-neo/ui/ui_async.h>
#include <dsd-neo/ui/ui_prims.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/app_control/commands_internal.h"
#include "../../src/app_control/snapshot_internal.h"
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state.h"
#include "dsd-neo/core/state_fwd.h"
#include "rr_panel.h"
#include "test_support.h"
#include "ui_keys.h"
#include "ui_mouse.h"
#include "ui_notice.h"
#include "ui_shown.h"

#if UI_KEY_HAVE_WHEEL && !defined(DSD_USE_PDCURSES)
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#if DSD_PLATFORM_POSIX
#include <signal.h>
#endif
#endif

WINDOW* stdscr;

static int g_create_calls;
static int g_join_calls;
static int g_history_mode = -1;
static int g_fail_create;
static dsd_control_pump_fn g_control_pump;
static const dsd_opts* g_latest_opts;
static const dsd_state* g_latest_state;
static int g_menu_open;
static int g_menu_handle_calls;
static int g_menu_tick_calls;
static int g_commit_calls;
static int g_getch_calls;
static int g_getch_value = ERR;
/* The value is one key a frame: read once, the queue is dry until the next frame. */
static int g_getch_taken;
/* Keys typed one after another, read before the value above, and one typed while a frame is being drawn. */
static int g_typed[128];
static int g_typed_count;
static int g_typed_next;
static int g_typed_while_drawing = ERR;

/* The keys the frames handled, each with the talkgroup and save setting a lockout of slot 1 named then. */
static struct {
    int key;
    int target;
    int persist;
} g_handled[128];

static int g_handled_count;
static void note_handled_key(int key);
static int g_menu_close_in_tick;
static int g_typed_in_menu_tick = ERR;
static int g_keypad_calls;
static int g_timeout_calls;
static int g_escdelay_calls;
static int g_ncurses_open_calls;
static int g_ncurses_close_calls;
/* What the fake terminal open answers: OPENED, or FAILED as a terminal curses cannot set up. */
static dsd_terminal_open_result g_open_result = DSD_TERMINAL_OPEN_OPENED;
/* The UI thread's exit, in order ("rr", "overlays", "notice", "close"), and the -Z flag curses was opened with (issue #672). */
static char g_exit_log[64];
static int g_open_payload = -1;
static int g_clearok_calls;
static int g_ncurses_input_calls;
static int g_last_menu_key = ERR;
static int g_last_ncurses_key = ERR;
static int g_printer_calls;
static const dsd_opts* g_printer_opts;
static const dsd_state* g_printer_state;
/* Issue #672 (B9): the pair each key-path entry point was handed, and what it read there. */
static const dsd_opts* g_menu_key_opts;
static const dsd_state* g_menu_key_state;
static const dsd_opts* g_menu_tick_opts;
static const dsd_state* g_menu_tick_state;
static const dsd_opts* g_input_opts;
static const dsd_state* g_input_state;
static uint32_t g_menu_key_tg = UINT32_MAX;
static uint32_t g_menu_tick_tg = UINT32_MAX;
static uint32_t g_printer_tg = UINT32_MAX;
/* The accessors as app-control's are: a single consumer buffer each, refreshed from the published copy when the
   publication moved (g_consumer_buffers on). g_publish_in_menu_key publishes a new tg_hold from inside the menu's key
   handling, as a decoder publication landing while a deferred callback runs would. */
static int g_consumer_buffers;
static dsd_opts g_consume_opts;
static dsd_state g_consume_state;
static unsigned g_pub_seq;
static unsigned g_consume_seq;
static dsd_state* g_publish_into;
static uint32_t g_publish_in_menu_key;
static int g_opts_acquisitions;
static int g_state_acquisitions;
static int g_redraw_requested;
static uint64_t g_time_ns;

/* Commands the frame loop posted itself (the wheel). */
static int g_posted_cmds[16];
static int g_posted_count;

/* Mouse: what the frame loop asked of curses, and the event getmouse() reports. */
static int g_mousemask_calls;
static unsigned long g_last_mousemask;
static int g_mouseinterval_calls;
static int g_last_mouseinterval = -1;
static int g_getmouse_rc = OK;
static int g_mouse_queued;
static unsigned long g_mouse_bstate;
static int g_putp_calls;
static char g_last_putp[96];
static const char* g_env_term = "xterm-256color";
static const char* g_env_gpm_terms;
static char g_kmous[8] = "\033[<";
static char g_xm[48];
static int g_xm_num = -1;
static bool g_isendwin;

/*
 * How many times the fake creation ran the UI thread's entry. ui_start() waits for the entry's start report, so the
 * fake runs the entry at once, as a thread that ran before its starter looked: with the stop already requested, the
 * entry opens the terminal, reports, and returns (after the frame loop's exit when the terminal opened). The join then
 * has nothing left to run.
 */
static int g_entry_runs;
/* Set while the fake creation runs the entry, so a call can tell the UI thread's entry from the starting thread. */
static int g_in_created_entry;

/* The start report's lock and condition: initialised and destroyed in pairs, locked and unlocked in pairs, and never
   waited on here (a wait would mean the start report never came, which the real thread would hang on). */
static int g_fail_mutex_init;
static int g_mutex_live;
static int g_mutex_locked;
static int g_cond_live;
static int g_cond_broadcasts;

/* dsd_thread_block_stop_signal() calls, how many of them the UI thread's entry made, and how many times curses had
   opened at the last one. */
static int g_stop_signal_calls;
static int g_stop_signal_calls_in_entry;
static int g_last_stop_signal_blocked = -1;
static int g_open_calls_at_stop_signal = -1;

int
dsd_thread_create_impl(dsd_thread_t* thread, void* arg, dsd_thread_fn func) {
    g_create_calls++;
    if (g_fail_create) {
        return EAGAIN;
    }
    if (!thread || !func) {
        return EINVAL;
    }
    *thread = (dsd_thread_t)0x1234U;
    dsd_neo_ui_async_test_request_stop();
    g_entry_runs++;
    g_in_created_entry = 1;
    (void)func(arg);
    g_in_created_entry = 0;
    return 0;
}

static int g_join_says;

int
dsd_thread_join(dsd_thread_t thread) {
    (void)thread;
    g_join_calls++;
    if (g_join_says) {
        DSD_FPRINTF(stderr, "(the thread is joined)\n");
    }
    return 0;
}

int
dsd_mutex_init(dsd_mutex_t* mutex) {
    (void)mutex;
    if (g_fail_mutex_init) {
        return -1;
    }
    g_mutex_live++;
    return 0;
}

int
dsd_mutex_destroy(dsd_mutex_t* mutex) {
    (void)mutex;
    g_mutex_live--;
    return 0;
}

int
dsd_mutex_lock(dsd_mutex_t* mutex) {
    (void)mutex;
    g_mutex_locked++;
    return 0;
}

int
dsd_mutex_unlock(dsd_mutex_t* mutex) {
    (void)mutex;
    g_mutex_locked--;
    return 0;
}

int
dsd_cond_init(dsd_cond_t* cond) {
    (void)cond;
    g_cond_live++;
    return 0;
}

int
dsd_cond_destroy(dsd_cond_t* cond) {
    (void)cond;
    g_cond_live--;
    return 0;
}

int
dsd_cond_broadcast(dsd_cond_t* cond) {
    (void)cond;
    g_cond_broadcasts++;
    return 0;
}

int
dsd_cond_wait(dsd_cond_t* cond, dsd_mutex_t* mutex) {
    (void)cond;
    (void)mutex;
    DSD_FPRINTF(stderr, "ui_start() waited for a start report the UI thread's entry never made\n");
    abort();
}

int
dsd_thread_block_stop_signal(int blocked) {
    g_stop_signal_calls++;
    if (g_in_created_entry) {
        g_stop_signal_calls_in_entry++;
    }
    g_last_stop_signal_blocked = blocked;
    g_open_calls_at_stop_signal = g_ncurses_open_calls;
    return 0;
}

void
dsd_runtime_set_control_pump(dsd_control_pump_fn fn) {
    g_control_pump = fn;
}

void
dsd_app_frontend_history_set_mode(int mode) {
    g_history_mode = mode;
}

int
dsd_app_drain_cmds(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    return 7;
}

void
dsd_app_install_telemetry_hooks(void) {}

static void
test_frontend_control_pump(dsd_opts* opts, dsd_state* state) {
    (void)dsd_app_drain_cmds(opts, state);
}

/* With g_runtime_start_unpublished the start publishes nothing, as before the decoder's first publication. */
static int g_runtime_start_unpublished;

void
dsd_app_frontend_runtime_start(const dsd_opts* initial_opts, const dsd_state* initial_state) {
    if (!g_runtime_start_unpublished) {
        g_latest_opts = initial_opts;
        g_latest_state = initial_state;
    }
    dsd_runtime_set_control_pump(test_frontend_control_pump);
}

void
dsd_app_frontend_runtime_stop(void) {
    dsd_runtime_set_control_pump(NULL);
}

int
ui_menu_is_open(void) {
    return g_menu_open;
}

int
ui_menu_handle_key(int ch, const dsd_opts* opts, const dsd_state* state) {
    note_handled_key(ch);
    g_menu_handle_calls++;
    g_last_menu_key = ch;
    g_menu_key_opts = opts;
    g_menu_key_state = state;
    g_menu_key_tg = state ? state->tg_hold : UINT32_MAX;
    if (g_publish_in_menu_key != 0 && g_publish_into != NULL) {
        g_publish_into->tg_hold = g_publish_in_menu_key;
        g_pub_seq++;
        g_publish_in_menu_key = 0;
    }
    return 0;
}

void
ui_menu_tick(const dsd_opts* opts, const dsd_state* state) {
    if (g_typed_in_menu_tick != ERR) {
        g_typed[g_typed_count++] = g_typed_in_menu_tick;
        g_typed_in_menu_tick = ERR;
    }
    if (g_menu_close_in_tick) {
        g_menu_close_in_tick = 0;
        g_menu_open = 0;
    }
    g_menu_tick_calls++;
    g_menu_tick_opts = opts;
    g_menu_tick_state = state;
    g_menu_tick_tg = state ? state->tg_hold : UINT32_MAX;
}

void
ui_commit_frame(void) {
    g_commit_calls++;
}

const dsd_opts*
dsd_app_get_latest_opts_snapshot(void) {
    g_opts_acquisitions++;
    g_getch_taken = 0; /* each frame acquires once, first */
    if (g_consumer_buffers && g_latest_opts) {
        DSD_MEMCPY(&g_consume_opts, g_latest_opts, sizeof g_consume_opts);
        return &g_consume_opts;
    }
    return g_latest_opts;
}

const dsd_state*
dsd_app_get_latest_snapshot(void) {
    g_state_acquisitions++;
    if (g_consumer_buffers && g_latest_state) {
        if (g_consume_seq != g_pub_seq) {
            DSD_MEMCPY(&g_consume_state, g_latest_state, sizeof g_consume_state);
            g_consume_seq = g_pub_seq;
        }
        return &g_consume_state;
    }
    return g_latest_state;
}

void
dsd_app_request_redraw(void) {
    g_redraw_requested = 1;
}

int
dsd_app_frontend_redraw_consume(void) {
    int requested = g_redraw_requested;
    g_redraw_requested = 0;
    return requested;
}

dsd_terminal_open_result
dsd_terminal_open(const dsd_opts* opts, dsd_state* state) {
    (void)state;
    g_open_payload = opts ? opts->payload : -1;
    g_ncurses_open_calls++;
    return g_open_result;
}

static void
log_exit(const char* what) {
    const size_t used = strlen(g_exit_log);
    (void)DSD_SNPRINTF(g_exit_log + used, sizeof g_exit_log - used, "%s%s", used ? "," : "", what);
}

void
dsd_terminal_close(void) {
    log_exit("close");
    g_ncurses_close_calls++;
}

void
rr_panel_shutdown(void) {
    log_exit("rr");
}

void
dsd_app_snapshot_consumer_wipe_keys(void) {
    log_exit("keys");
}

void
dsd_app_opts_snapshot_consumer_wipe_keys(void) {
    log_exit("api-keys");
}

void
ui_overlays_shutdown(void) {
    log_exit("overlays");
}

void
ui_notice_begin(void) {}

void
ui_notice_end(void) {
    log_exit("notice");
}

void
dsd_terminal_render(dsd_opts* opts, dsd_state* state) {
    g_printer_calls++;
    g_printer_opts = opts;
    g_printer_state = state;
    g_printer_tg = state ? state->tg_hold : UINT32_MAX;
    if (g_typed_while_drawing != ERR && g_typed_count < (int)(sizeof g_typed / sizeof g_typed[0])) {
        g_typed[g_typed_count++] = g_typed_while_drawing;
        g_typed_while_drawing = ERR;
    }
}

uint8_t
dsd_terminal_handle_input(const dsd_opts* opts, const dsd_state* state, int c) {
    g_input_opts = opts;
    g_input_state = state;
    g_ncurses_input_calls++;
    g_last_ncurses_key = c;
    note_handled_key(c);
    if (c == 'M') {
        g_menu_open = 1; /* the test's key for the menu */
    }
    return 0U;
}

static dsd_app_call_action_payload g_named_call;

int
dsd_app_command_call_action(int cmd_id, const dsd_app_call_action_payload* shown) {
    (void)cmd_id;
    g_named_call = *shown;
    return 0;
}

int
dsd_app_command_scan_action(int cmd_id, const dsd_app_scan_action_payload* shown) {
    (void)cmd_id;
    (void)shown;
    return 0;
}

int
dsd_app_command_action(int cmd_id) {
    if (g_posted_count < (int)(sizeof g_posted_cmds / sizeof g_posted_cmds[0])) {
        g_posted_cmds[g_posted_count] = cmd_id;
    }
    g_posted_count++;
    return 0;
}

#if UI_KEY_HAVE_WHEEL
mmask_t
mousemask(mmask_t newmask, mmask_t* oldmask) {
    (void)oldmask;
    g_mousemask_calls++;
    g_last_mousemask = (unsigned long)newmask;
    return newmask;
}

int
mouseinterval(int erval) {
    g_mouseinterval_calls++;
    g_last_mouseinterval = erval;
    return 166;
}

/* One event behind each KEY_MOUSE getch() returns; ERR once it was read (ncurses' queue is empty). */
static int
fake_getmouse(MEVENT* event) {
    DSD_MEMSET(event, 0, sizeof(*event));
    if (!g_mouse_queued) {
        return ERR;
    }
    g_mouse_queued = 0;
    event->bstate = (mmask_t)g_mouse_bstate;
    return g_getmouse_rc;
}

#if defined(DSD_USE_PDCURSES)
int
nc_getmouse(MEVENT* event) {
    return fake_getmouse(event);
}
#else
int
getmouse(MEVENT* event) {
    return fake_getmouse(event);
}

char*
tigetstr(const char* cap) {
    if (strcmp(cap, "kmous") == 0) {
        return g_kmous[0] != '\0' ? g_kmous : NULL;
    }
    if (strcmp(cap, "XM") == 0) {
        return g_xm[0] != '\0' ? g_xm : NULL;
    }
    return NULL;
}

int
tigetnum(const char* cap) {
    return strcmp(cap, "XM") == 0 ? g_xm_num : -1;
}

/* The template and its one parameter, so a test sees which tracking string and which direction were written. */
char*
tiparm(const char* str, ...) {
    static char out[96];
    va_list ap;
    va_start(ap, str);
    const int param = va_arg(ap, int);
    va_end(ap);
    DSD_SNPRINTF(out, sizeof out, "%s|%d", str, param);
    return out;
}

int
putp(const char* str) {
    g_putp_calls++;
    DSD_SNPRINTF(g_last_putp, sizeof g_last_putp, "%s", str);
    return 0;
}

bool
isendwin(void) {
    return g_isendwin;
}

static size_t
fake_env_copy_value(const char* value, char* buf, size_t cap) {
    if (value == NULL) {
        if (cap > 0) {
            buf[0] = '\0';
        }
        return 0;
    }
    DSD_SNPRINTF(buf, cap, "%s", value);
    return strlen(value) + 1U;
}

size_t
dsd_env_copy(const char* name, char* buf, size_t cap) {
    if (strcmp(name, "TERM") == 0) {
        return fake_env_copy_value(g_env_term, buf, cap);
    }
    if (strcmp(name, "NCURSES_GPM_TERMS") == 0) {
        return fake_env_copy_value(g_env_gpm_terms, buf, cap);
    }
    return fake_env_copy_value(NULL, buf, cap);
}
#endif
#endif

uint64_t
dsd_realtime_mono_ns(void) {
    return g_time_ns;
}

void
dsd_sleep_ms(unsigned int ms) {
    (void)ms;
}

/* PDCurses (Windows) has no set_escdelay(), and dsd_curses_set_escdelay() skips it there. */
#if defined(DSD_USE_PDCURSES)
enum { kEscdelayCallsPerConfigure = 0 };
#else
enum { kEscdelayCallsPerConfigure = 1 };

int
set_escdelay(int delay) {
    (void)delay;
    g_escdelay_calls++;
    return 0;
}
#endif

int
keypad(WINDOW* win, bool bf) {
    (void)win;
    (void)bf;
    g_keypad_calls++;
    return 0;
}

void
wtimeout(WINDOW* win, int delay) {
    (void)win;
    (void)delay;
    g_timeout_calls++;
}

#if defined(DSD_USE_PDCURSES)
/* PDCurses (Windows) implements timeout() as a function; ncurses defines it as wtimeout() on stdscr. */
void
timeout(int delay) {
    wtimeout(stdscr, delay);
}
#endif

int
wgetch(WINDOW* win) {
    (void)win;
    g_getch_calls++;
    if (g_typed_next < g_typed_count) {
        return g_typed[g_typed_next++];
    }
    if (g_getch_taken) {
        return ERR;
    }
    g_getch_taken = 1;
    g_mouse_queued = g_getch_value == KEY_MOUSE;
    return g_getch_value;
}

#if defined(DSD_USE_PDCURSES) && defined(DSD_HAS_PDCURSES_WIDE_API)
/* A wide PDCurses build reads keys through wget_wch(): the same scripted key, as a key code or a character. */
int
wget_wch(WINDOW* win, wint_t* wch) {
    int key = wgetch(win);
    if (key == ERR) {
        return ERR;
    }
    *wch = (wint_t)key;
    return key >= KEY_MIN ? KEY_CODE_YES : OK;
}
#endif

int
clearok(WINDOW* win, bool bf) {
    (void)win;
    (void)bf;
    g_clearok_calls++;
    return 0;
}

int
resize_term(int lines, int columns) {
    (void)lines;
    (void)columns;
    return 0;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_ptr(const char* tag, const void* got, const void* want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %p want %p\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_pump_set(const char* tag, dsd_control_pump_fn fn) {
    if (!fn) {
        DSD_FPRINTF(stderr, "%s: expected non-NULL pointer\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_pump_null(const char* tag, dsd_control_pump_fn fn) {
    if (fn) {
        DSD_FPRINTF(stderr, "%s: expected NULL pointer\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_start_sync_released(const char* tag) {
    int rc = 0;
    if (g_mutex_live != 0 || g_cond_live != 0 || g_mutex_locked != 0) {
        DSD_FPRINTF(stderr, "%s: start lock %d, condition %d, held %d; want all 0\n", tag, g_mutex_live, g_cond_live,
                    g_mutex_locked);
        rc = 1;
    }
    return rc;
}

static int
test_ui_start_failure_resets_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.frontend_terminal_display.terminal_history = 2;

    g_create_calls = 0;
    g_join_calls = 0;
    g_entry_runs = 0;
    g_history_mode = -1;
    g_control_pump = NULL;
    g_fail_create = 1;

    int rc = expect_int("start-failure-return", ui_start(&opts, &state), -1);
    rc |= expect_int("start-failure-create-count", g_create_calls, 1);
    rc |= expect_int("start-failure-history-mode", g_history_mode, 2);
    rc |= expect_pump_null("start-failure-control-pump", g_control_pump);
    rc |= expect_int("start-failure-thread-context", ui_is_thread_context(), 0);
    rc |= expect_int("start-failure-no-entry", g_entry_runs, 0);
    rc |= expect_start_sync_released("start-failure-sync");

    ui_stop();
    rc |= expect_int("start-failure-no-join", g_join_calls, 0);
    g_fail_create = 0;

    /* No lock for the start report: nothing starts, not even the frontend runtime. */
    g_fail_mutex_init = 1;
    g_create_calls = 0;
    rc |= expect_int("start-lock-failure-return", ui_start(&opts, &state), -1);
    rc |= expect_int("start-lock-failure-no-create", g_create_calls, 0);
    rc |= expect_pump_null("start-lock-failure-control-pump", g_control_pump);
    rc |= expect_start_sync_released("start-lock-failure-sync");
    g_fail_mutex_init = 0;
    ui_stop();
    rc |= expect_int("start-lock-failure-no-join", g_join_calls, 0);
    return rc;
}

static int
test_ui_start_stop_idempotency_and_control_pump(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.frontend_terminal_display.terminal_history = 1;

    g_create_calls = 0;
    g_join_calls = 0;
    g_history_mode = -1;
    g_control_pump = NULL;
    g_fail_create = 0;
    g_cond_broadcasts = 0;

    int rc = expect_int("start-success-return", ui_start(&opts, &state), 0);
    rc |= expect_int("start-success-create-count", g_create_calls, 1);
    rc |= expect_int("start-success-history-mode", g_history_mode, 1);
    rc |= expect_pump_set("start-success-control-pump", g_control_pump);
    /* No terminal frontend: the entry reports that none was needed, and the start succeeds without a join. */
    rc |= expect_int("start-success-report", g_cond_broadcasts, 1);
    rc |= expect_int("start-success-no-join", g_join_calls, 0);
    rc |= expect_int("start-success-sync-kept", g_mutex_live + g_cond_live, 2);

    rc |= expect_int("duplicate-start-return", ui_start(&opts, &state), 0);
    rc |= expect_int("duplicate-start-no-create", g_create_calls, 1);

    g_control_pump(&opts, &state);

    dsd_app_request_redraw();
    /* The line for the user to copy comes after the thread was joined, which closes its screen before it ends. Only the
       last one comes, and once. */
    ui_say_at_end("dsd-neo --system first");
    ui_say_at_end("dsd-neo --system \"County - Site A\"");
    char said[512] = "";
    dsd_test_capture_stderr cap;
    rc |= expect_int("stop-capture", dsd_test_capture_stderr_begin(&cap, "ui_stop"), 0);
    g_join_says = 1;
    ui_stop();
    ui_stop();
    /* Nor has another session anything to say. */
    rc |= expect_int("start-again", ui_start(&opts, &state), 0);
    ui_stop();
    g_join_says = 0;
    rc |= expect_int("stop-capture-end", dsd_test_capture_stderr_end(&cap), 0);
    rc |= expect_int("stop-capture-read", dsd_test_capture_stderr_read(&cap, said, sizeof said), 0);
    if (strcmp(said, "(the thread is joined)\n"
                     "\nTo start the system you chose:\n  dsd-neo --system \"County - Site A\"\n\n"
                     "(the thread is joined)\n")
        != 0) {
        DSD_FPRINTF(stderr, "stop said '%s'\n", said);
        rc |= 1;
    }
    rc |= expect_int("stop-join-count", g_join_calls, 2);
    rc |= expect_pump_null("stop-control-pump", g_control_pump);
    rc |= expect_start_sync_released("stop-sync");

    ui_stop();
    rc |= expect_int("second-stop-no-join", g_join_calls, 2);
    return rc;
}

/*
 * Issue #1023 (B11): ui_start() succeeds only once the UI thread opened its terminal. A terminal that cannot open (an
 * unknown TERM) fails the start: the entry reports the failure, runs no frame, has no overlay or screen to close, and
 * still wipes its snapshot copies; the start stops the frontend runtime it opened, joins the thread and returns -1, so
 * the frontend's start hook fails before the run. Nothing is left running: a stop joins nothing, and a later start
 * opens anew.
 */
static int
test_ui_start_fails_when_the_terminal_cannot_open(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "terminal-failure: out of memory\n");
        return 1;
    }
    opts->frontend_kind = DSD_FRONTEND_TERMINAL;

    g_create_calls = 0;
    g_join_calls = 0;
    g_entry_runs = 0;
    g_fail_create = 0;
    g_control_pump = NULL;
    g_ncurses_open_calls = 0;
    g_ncurses_close_calls = 0;
    g_cond_broadcasts = 0;
    g_exit_log[0] = '\0';
    g_latest_opts = NULL;
    g_latest_state = NULL;
    g_open_result = DSD_TERMINAL_OPEN_FAILED;

    int rc = expect_int("terminal-failure-return", ui_start(opts, state), -1);
    rc |= expect_int("terminal-failure-entry-ran", g_entry_runs, 1);
    rc |= expect_int("terminal-failure-open-tried", g_ncurses_open_calls, 1);
    rc |= expect_int("terminal-failure-report", g_cond_broadcasts, 1);
    rc |= expect_int("terminal-failure-no-close", g_ncurses_close_calls, 0);
    rc |= expect_int("terminal-failure-joined", g_join_calls, 1);
    rc |= expect_pump_null("terminal-failure-control-pump", g_control_pump);
    rc |= expect_start_sync_released("terminal-failure-sync");
    /* Without a publication the frame would fall back to the start-time copy, which the failed start dropped. */
    g_latest_opts = NULL;
    g_latest_state = NULL;
    rc |= expect_ptr("terminal-failure-start-copy-dropped", dsd_neo_ui_async_test_opts_snapshot_or_default(), NULL);
    if (strcmp(g_exit_log, "keys,api-keys") != 0) {
        DSD_FPRINTF(stderr, "terminal-failure exit '%s', want 'keys,api-keys'\n", g_exit_log);
        rc |= 1;
    }

    /* Nothing is running: a stop joins nothing. */
    ui_stop();
    rc |= expect_int("terminal-failure-stop-no-join", g_join_calls, 1);

    /* A later start opens anew, and a duplicate of it starts nothing. */
    g_open_result = DSD_TERMINAL_OPEN_OPENED;
    g_exit_log[0] = '\0';
    rc |= expect_int("restart-return", ui_start(opts, state), 0);
    rc |= expect_int("restart-create-count", g_create_calls, 2);
    rc |= expect_int("restart-open-count", g_ncurses_open_calls, 2);
    rc |= expect_pump_set("restart-control-pump", g_control_pump);
    rc |= expect_int("restart-no-join", g_join_calls, 1);
    rc |= expect_int("restart-duplicate-return", ui_start(opts, state), 0);
    rc |= expect_int("restart-duplicate-no-create", g_create_calls, 2);
    /* The entry ran to its end at once (the fake): it closed the terminal it opened. */
    if (strcmp(g_exit_log, "rr,overlays,notice,close,keys,api-keys") != 0) {
        DSD_FPRINTF(stderr, "restart exit '%s', want 'rr,overlays,notice,close,keys,api-keys'\n", g_exit_log);
        rc |= 1;
    }

    ui_stop();
    rc |= expect_int("restart-stop-join", g_join_calls, 2);
    rc |= expect_pump_null("restart-stop-control-pump", g_control_pump);
    rc |= expect_start_sync_released("restart-stop-sync");
    free(state);
    free(opts);
    return rc;
}

static int
test_ui_curses_close_uses_opened_state(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;

    g_ncurses_open_calls = 0;
    g_ncurses_close_calls = 0;
    dsd_neo_ui_async_test_set_context(&opts, &state);
    /* Curses opens on the frame's options: the published ones (issue #672, B9), here the session's own. */
    g_latest_opts = &opts;
    g_latest_state = &state;

    int curses_opened = dsd_neo_ui_async_test_open_curses_if_needed();
    opts.frontend_kind = DSD_FRONTEND_NONE;
    dsd_neo_ui_async_test_close_curses_if_opened(curses_opened);

    int rc = expect_int("curses-opened", curses_opened, 1);
    rc |= expect_int("curses-open-count", g_ncurses_open_calls, 1);
    rc |= expect_int("curses-close-after-frontend-change", g_ncurses_close_calls, 1);

    g_ncurses_open_calls = 0;
    g_ncurses_close_calls = 0;
    curses_opened = dsd_neo_ui_async_test_open_curses_if_needed();
    dsd_neo_ui_async_test_close_curses_if_opened(curses_opened);
    rc |= expect_int("curses-not-opened-after-disable", curses_opened, 0);
    rc |= expect_int("curses-no-open-after-disable", g_ncurses_open_calls, 0);
    rc |= expect_int("curses-no-close-after-disable", g_ncurses_close_calls, 0);

    /* A terminal that failed to open is not closed: the failure is not an opened terminal. */
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    g_open_result = DSD_TERMINAL_OPEN_FAILED;
    curses_opened = dsd_neo_ui_async_test_open_curses_if_needed();
    dsd_neo_ui_async_test_close_curses_if_opened(curses_opened);
    g_open_result = DSD_TERMINAL_OPEN_OPENED;
    rc |= expect_int("curses-open-failed", curses_opened, DSD_TERMINAL_OPEN_FAILED);
    rc |= expect_int("curses-open-tried", g_ncurses_open_calls, 1);
    rc |= expect_int("curses-no-close-after-failure", g_ncurses_close_calls, 0);
    return rc;
}

/* Ctrl+Z is the UI thread's (every other thread starts with SIGTSTP blocked): its entry unblocks the signal for itself
   before curses opens, as the open installs curses' handler, and ui_start() leaves the starting thread's mask alone
   (the one call is the entry's unblock: the fake runs the entry inside the start, and marks the call as the entry's). */
static int
test_ui_thread_takes_the_stop_signal(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;

    g_create_calls = 0;
    g_join_calls = 0;
    g_fail_create = 0;
    g_open_result = DSD_TERMINAL_OPEN_OPENED;
    g_ncurses_open_calls = 0;
    g_ncurses_close_calls = 0;
    g_stop_signal_calls = 0;
    g_stop_signal_calls_in_entry = 0;
    g_last_stop_signal_blocked = -1;
    g_open_calls_at_stop_signal = -1;
    g_exit_log[0] = '\0';
    g_open_payload = -1;
    opts.payload = 1; /* -Z: curses opens on the start-time copy, which must carry it for the warning */

    /* Nothing published yet, so curses opens on the start-time copy. */
    g_latest_opts = NULL;
    g_latest_state = NULL;
    g_consumer_buffers = 0;
    g_runtime_start_unpublished = 1;

    /* The stop is already requested when the entry runs: it opens curses, reports, runs no frame and closes. */
    int rc = expect_int("stop-signal-start-return", ui_start(&opts, &state), 0);
    g_runtime_start_unpublished = 0;
    ui_stop();
    rc |= expect_int("stop-signal-entry-ran", g_ncurses_open_calls, 1);
    rc |= expect_int("stop-signal-calls", g_stop_signal_calls, 1);
    rc |= expect_int("stop-signal-call-in-ui-entry", g_stop_signal_calls_in_entry, 1);
    rc |= expect_int("stop-signal-unblocked", g_last_stop_signal_blocked, 0);
    rc |= expect_int("stop-signal-before-curses-opens", g_open_calls_at_stop_signal, 0);
    /* Issue #672: the start-time copy keeps -Z for dsd_terminal_open()'s warning (nothing was published here). */
    rc |= expect_int("start-copy-keeps-payload", g_open_payload, 1);
    /* Issue #672 (B17): RadioReference first, then every other overlay, while curses still runs. Last, the thread that
       reads the snapshots no more wipes its buffers' key copies, the state's then the options' API keys (the stop
       left them to a next read). */
    if (strcmp(g_exit_log, "rr,overlays,notice,close,keys,api-keys") != 0) {
        DSD_FPRINTF(stderr, "exit order '%s', want 'rr,overlays,notice,close,keys,api-keys'\n", g_exit_log);
        rc |= 1;
    }
    return rc;
}

static void
reset_frame_counters(void) {
    g_menu_open = 0;
    g_menu_handle_calls = 0;
    g_menu_tick_calls = 0;
    g_commit_calls = 0;
    g_getch_calls = 0;
    g_getch_value = ERR;
    g_typed_count = 0;
    g_typed_next = 0;
    g_typed_while_drawing = ERR;
    g_handled_count = 0;
    g_keypad_calls = 0;
    g_timeout_calls = 0;
    g_escdelay_calls = 0;
    g_clearok_calls = 0;
    g_ncurses_input_calls = 0;
    g_last_menu_key = ERR;
    g_last_ncurses_key = ERR;
    g_printer_calls = 0;
    g_printer_opts = NULL;
    g_printer_state = NULL;
    g_menu_key_opts = NULL;
    g_menu_key_state = NULL;
    g_menu_tick_opts = NULL;
    g_menu_tick_state = NULL;
    g_input_opts = NULL;
    g_input_state = NULL;
    g_menu_key_tg = UINT32_MAX;
    g_menu_tick_tg = UINT32_MAX;
    g_printer_tg = UINT32_MAX;
    g_consumer_buffers = 0;
    g_pub_seq = 0;
    g_consume_seq = 0;
    g_publish_into = NULL;
    g_publish_in_menu_key = 0;
    g_latest_opts = NULL;
    g_latest_state = NULL;
    g_redraw_requested = 0;
    g_time_ns = 0U;
    g_posted_count = 0;
    g_mousemask_calls = 0;
    g_last_mousemask = 0UL;
    g_mouseinterval_calls = 0;
    g_last_mouseinterval = -1;
    g_getmouse_rc = OK;
    g_mouse_bstate = 0UL;
    g_putp_calls = 0;
    g_last_putp[0] = '\0';
    g_env_term = "xterm-256color";
    g_env_gpm_terms = NULL;
    DSD_SNPRINTF(g_kmous, sizeof g_kmous, "%s", "\033[<");
    g_xm[0] = '\0';
    g_xm_num = -1;
    g_isendwin = false;
}

static int
test_ui_single_frame_snapshot_input_and_draw_helpers(void) {
    static dsd_opts opts;
    static dsd_opts latest_opts;
    static dsd_state state;
    static dsd_state latest_state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&latest_opts, 0, sizeof(latest_opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&latest_state, 0, sizeof(latest_state));
    opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    latest_opts.frontend_kind = DSD_FRONTEND_TERMINAL;

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&opts, &state);
    stdscr = NULL;

    int rc = 0;
    /* Issue #672 (B9): before a publication the frame reads a UI-owned copy of the start-time fields, never the
       decoder's live options. */
    const dsd_opts* fallback = dsd_neo_ui_async_test_opts_snapshot_or_default();
    rc |= expect_int("opts snapshot fallback is not the live options", fallback != NULL && fallback != &opts, 1);
    rc |= expect_int("opts snapshot fallback keeps the frontend",
                     fallback != NULL && fallback->frontend_kind == DSD_FRONTEND_TERMINAL, 1);
    g_latest_opts = &latest_opts;
    rc |= expect_ptr("opts snapshot preferred", dsd_neo_ui_async_test_opts_snapshot_or_default(), &latest_opts);
    rc |= expect_int("curses inactive without stdscr", dsd_neo_ui_async_test_curses_is_active(&opts), 0);
    stdscr = (WINDOW*)0x1;
    rc |= expect_int("curses active with stdscr", dsd_neo_ui_async_test_curses_is_active(&opts), 1);
    latest_opts.frontend_kind = DSD_FRONTEND_NONE;
    rc |= expect_int("curses inactive when disabled", dsd_neo_ui_async_test_curses_is_active(&latest_opts), 0);

    opts.audio_in_type = AUDIO_IN_STDIN;
    g_getch_value = 'x';
    rc |= expect_int("stdin input suppresses getch", dsd_neo_ui_async_test_read_key_nonblocking(&opts), ERR);
    rc |= expect_int("stdin input getch count", g_getch_calls, 0);

    opts.audio_in_type = 0;
    g_getch_value = 'n';
    rc |= expect_int("non-stdin input reads getch", dsd_neo_ui_async_test_read_key_nonblocking(&opts), 'n');
    rc |= expect_int("non-stdin getch count", g_getch_calls, 1);

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&opts, &state);
    stdscr = (WINDOW*)0x1;
    g_getch_value = 'a';
    dsd_neo_ui_async_test_process_input_frame(&opts);
    rc |= expect_int("configure escdelay once", g_escdelay_calls, kEscdelayCallsPerConfigure);
    rc |= expect_int("configure keypad once", g_keypad_calls, 1);
    rc |= expect_int("configure timeout once", g_timeout_calls, 1);
    rc |= expect_int("normal input delivered", g_ncurses_input_calls, 1);
    rc |= expect_int("normal input key", g_last_ncurses_key, 'a');

    g_getch_value = KEY_RESIZE;
    dsd_neo_ui_async_test_process_input_frame(&opts);
    rc |= expect_int("configure not repeated", g_escdelay_calls, kEscdelayCallsPerConfigure);
    rc |= expect_int("resize clearok", g_clearok_calls, 1);

    uint64_t last_draw_ns = 100U;
    g_time_ns = 100U;
    dsd_neo_ui_async_test_draw_if_needed(&opts, &last_draw_ns, 1000U);
    rc |= expect_int("resize dirty draws", g_printer_calls, 1);
    /* Issue #672 (B9): before the first publication the draw gets no state (and the printer draws nothing), never the
       decoder's live one. */
    rc |= expect_ptr("draw before a publication has no state", g_printer_state, NULL);
    rc |= expect_int("draw context restored", ui_is_thread_context(), 0);

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&opts, &state);
    stdscr = (WINDOW*)0x1;
    g_menu_open = 1;
    g_getch_value = 'm';
    dsd_neo_ui_async_test_process_input_frame(&opts);
    rc |= expect_int("menu key handled", g_menu_handle_calls, 1);
    rc |= expect_int("menu key value", g_last_menu_key, 'm');
    rc |= expect_int("menu tick", g_menu_tick_calls, 1);
    rc |= expect_int("menu commit", g_commit_calls, 1);

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&opts, &state);
    g_latest_state = &latest_state;
    g_time_ns = 500U;
    last_draw_ns = 500U;
    dsd_neo_ui_async_test_draw_if_needed(&opts, &last_draw_ns, 1000U);
    rc |= expect_int("clean frame skipped", g_printer_calls, 0);
    dsd_app_request_redraw();
    dsd_neo_ui_async_test_draw_if_needed(&opts, &last_draw_ns, 1000U);
    rc |= expect_int("dirty frame draws", g_printer_calls, 1);
    rc |= expect_ptr("draw uses latest state", g_printer_state, &latest_state);
    rc |= expect_ptr("draw opts", g_printer_opts, &opts);
    rc |= expect_int("draw commit", g_commit_calls, 1);
    return rc;
}

/* Issue #672 (B9): the hotkeys, the menu's key handling, its tick and the draw all get the frame's published pair,
   never the decoder's live structs; before the first publication the hotkeys get no state (they honour Quit alone,
   pinned by UI_HOTKEYS_REGRESSION) and the draw has nothing to draw. */
static int
test_ui_key_path_reads_the_published_pair(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts pub_opts;
    static dsd_state pub_state;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    DSD_MEMSET(&live_state, 0, sizeof(live_state));
    DSD_MEMSET(&pub_opts, 0, sizeof(pub_opts));
    DSD_MEMSET(&pub_state, 0, sizeof(pub_state));
    live_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    pub_opts.frontend_kind = DSD_FRONTEND_TERMINAL;

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    uint64_t last_draw_ns = 0U;
    int rc = 0;

    g_getch_value = 'q';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_int("unpublished: key delivered", g_ncurses_input_calls, 1);
    rc |= expect_int("unpublished: the key", g_last_ncurses_key, 'q');
    rc |= expect_ptr("unpublished: no state", g_input_state, NULL);
    rc |= expect_int("unpublished: not the live options", g_input_opts != NULL && g_input_opts != &live_opts, 1);
    rc |= expect_int("unpublished: drawn", g_printer_calls, 1);
    rc |= expect_ptr("unpublished: draw has no state", g_printer_state, NULL);

    g_latest_opts = &pub_opts;
    g_latest_state = &pub_state;
    g_getch_value = 'm';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_ptr("hotkeys: published options", g_input_opts, &pub_opts);
    rc |= expect_ptr("hotkeys: published state", g_input_state, &pub_state);
    rc |= expect_ptr("draw: published options", g_printer_opts, &pub_opts);
    rc |= expect_ptr("draw: published state", g_printer_state, &pub_state);

    g_menu_open = 1;
    g_getch_value = KEY_DOWN;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_int("menu: key handled", g_menu_handle_calls, 1);
    rc |= expect_ptr("menu key: published options", g_menu_key_opts, &pub_opts);
    rc |= expect_ptr("menu key: published state", g_menu_key_state, &pub_state);
    rc |= expect_ptr("menu tick: published options", g_menu_tick_opts, &pub_opts);
    rc |= expect_ptr("menu tick: published state", g_menu_tick_state, &pub_state);
    rc |= expect_ptr("menu frame draw: published state", g_printer_state, &pub_state);
    return rc;
}

/* Issue #672 (B9): a frame reads one publication. One that lands while the menu handles a key (a prompt's or chooser's
   callback answered in this frame) changes nothing the rest of the frame reads: the menu's tick and the draw read what
   the key handling read, from the same consumer buffers. The next frame reads it. */
static int
test_ui_frame_reads_one_publication(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts pub_opts;
    static dsd_state pub_state;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    DSD_MEMSET(&live_state, 0, sizeof(live_state));
    DSD_MEMSET(&pub_opts, 0, sizeof(pub_opts));
    DSD_MEMSET(&pub_state, 0, sizeof(pub_state));
    live_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    pub_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    live_state.tg_hold = 999U;
    pub_state.tg_hold = 100U;

    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    g_consumer_buffers = 1;
    g_latest_opts = &pub_opts;
    g_latest_state = &pub_state;
    g_pub_seq = 1U;
    g_publish_into = &pub_state;
    g_publish_in_menu_key = 200U;
    g_menu_open = 1;
    g_getch_value = KEY_DOWN;
    uint64_t last_draw_ns = 0U;
    int rc = 0;

    g_opts_acquisitions = 0;
    g_state_acquisitions = 0;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_int("one frame: one options acquisition", g_opts_acquisitions, 1);
    rc |= expect_int("one frame: one state acquisition", g_state_acquisitions, 1);
    rc |= expect_int("one frame: key read the frame's publication", (int)g_menu_key_tg, 100);
    rc |= expect_int("one frame: tick read the same", (int)g_menu_tick_tg, 100);
    rc |= expect_int("one frame: draw read the same", (int)g_printer_tg, 100);
    rc |= expect_ptr("one frame: tick's buffer is the key's", g_menu_tick_state, g_menu_key_state);
    rc |= expect_ptr("one frame: draw's buffer is the key's", g_printer_state, g_menu_key_state);

    g_getch_value = ERR;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_int("next frame: tick reads the new publication", (int)g_menu_tick_tg, 200);
    rc |= expect_int("next frame: draw reads it too", (int)g_printer_tg, 200);
    g_consumer_buffers = 0;
    return rc;
}

static void
note_handled_key(int key) {
    if (g_handled_count >= (int)(sizeof g_handled / sizeof g_handled[0])) {
        return;
    }
    DSD_MEMSET(&g_named_call, 0, sizeof g_named_call);
    ui_shown_lockout(0U);
    g_handled[g_handled_count].key = key;
    g_handled[g_handled_count].target = (int)g_named_call.target;
    g_handled[g_handled_count].persist = g_named_call.persist;
    g_handled_count++;
}

static void
type_keys(const char* keys) {
    g_typed_next = 0;
    g_typed_count = 0;
    for (size_t i = 0U; keys[i] != '\0'; i++) {
#if UI_KEY_HAVE_WHEEL
        g_typed[g_typed_count++] = keys[i] == '~' ? KEY_MOUSE : keys[i];
#else
        g_typed[g_typed_count++] = keys[i];
#endif
    }
    g_handled_count = 0;
}

static int
expect_handled(const char* tag, int index, int key, int target, int persist) {
    int rc = expect_int(tag, index < g_handled_count, 1);
    if (rc == 0) {
        rc |= expect_int(tag, g_handled[index].key, key);
        rc |= expect_int(tag, g_handled[index].target, target);
        rc |= expect_int(tag, g_handled[index].persist, persist);
    }
    return rc;
}

static dsd_opts g_named_opts;
static dsd_state g_named_state;

static void
named_frames_ready(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    DSD_MEMSET(&live_opts, 0, sizeof live_opts);
    DSD_MEMSET(&live_state, 0, sizeof live_state);
    DSD_MEMSET(&g_named_opts, 0, sizeof g_named_opts);
    DSD_MEMSET(&g_named_state, 0, sizeof g_named_state);
    live_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    g_named_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    g_latest_opts = &g_named_opts;
    g_latest_state = &g_named_state;
    g_getch_value = ERR;
    ui_shown_forget();
}

/* Issue #1086: a key that acts on the call on a slot names the call on the screen it was typed at. A frame handles one
   key and then draws, and draws only when a redraw is due: a publication the screen does not show yet changes nothing,
   and a key waiting behind others, or typed while a frame is being drawn, keeps the screen it was typed at, while one
   typed after the draw names the new one. */
static int
test_ui_keys_name_the_screen_they_were_typed_at(void) {
    named_frames_ready();
    uint64_t last_draw_ns = 0U;
    type_keys("a");
    g_named_state.tg_hold = 100U;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U); /* draws TG 100 */
    int rc = expect_handled("nothing drawn yet", 0, 'a', 0, 0);

    type_keys("b");
    g_named_state.tg_hold = 200U;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX); /* draws nothing */
    rc |= expect_handled("a publication not drawn", 0, 'b', 100, 0);

    /* Three waiting, one behind a mouse click, and the frame that handles the first draws TG 200. Two more come after
       that draw, one while the next frame draws TG 300. */
#if UI_KEY_HAVE_WHEEL
    type_keys("c~de");
#else
    type_keys("cde"); /* no mouse report is read as one */
#endif
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    g_typed[g_typed_count++] = 'f';
    g_named_state.tg_hold = 300U;
    g_typed_while_drawing = 'g';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    g_typed[g_typed_count++] = 'h';
    for (int i = 0; i < 4; i++) {
        dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    }
    rc |= expect_handled("the key read", 0, 'c', 100, 0);
    rc |= expect_handled("a key waiting behind a click", 1, 'd', 100, 0);
    rc |= expect_handled("the last one waiting", 2, 'e', 100, 0);
    rc |= expect_handled("typed at the new screen", 3, 'f', 200, 0);
    rc |= expect_handled("typed while the next was drawn", 4, 'g', 200, 0);
    rc |= expect_handled("typed at that one", 5, 'h', 300, 0);

    /* More than a frame takes: the rest are handled after draws they were not typed at, so they name nothing, until the
       queue is empty. */
    type_keys("");
    for (int i = 0; i < 100; i++) {
        g_typed[g_typed_count++] = '.';
    }
    g_typed[g_typed_count++] = 'z';
    g_named_state.tg_hold = 400U;
    for (int i = 0; i < 4; i++) {
        dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    }
    rc |= expect_handled("the first of many", 0, '.', 300, 0);
    rc |= expect_handled("the last of many", 100, 'z', 0, 0);
    type_keys("i");
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_handled("the queue empty again", 0, 'i', 300, 0);
    ui_shown_forget();
    return rc;
}

/* The same with the menu over the display: its rows show the save setting, not the calls, and it is drawn each frame. The
   tick that closes it draws nothing. */
static int
test_ui_menu_keys_name_the_screen_they_were_typed_at(void) {
    named_frames_ready();
    uint64_t last_draw_ns = 0U;
    g_named_state.tg_hold = 100U;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    g_menu_open = 1;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    type_keys("ab");
    g_named_state.tg_hold = 200U; /* drawn under the menu, which can cover it */
    g_named_opts.persist_tg_lockouts = 1U;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    g_typed[g_typed_count++] = 'c';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    int rc = expect_handled("the key read", 0, 'a', 100, 0);
    rc |= expect_handled("the key waiting behind it", 1, 'b', 100, 0);
    rc |= expect_handled("typed at the menu redrawn", 2, 'c', 100, 1);

    /* One typed while the menu alone is drawn again, with nothing waiting before. */
    type_keys("");
    g_named_opts.persist_tg_lockouts = 0U;
    g_typed_in_menu_tick = 'e';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_handled("typed while the menu was drawn", 0, 'e', 100, 1);
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);

    type_keys("");
    g_named_opts.persist_tg_lockouts = 1U;
    g_menu_close_in_tick = 1;
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_int("the menu closed", g_menu_open, 0);
    type_keys("d");
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_handled("the menu closed, nothing drawn", 0, 'd', 100, 0);
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    type_keys("f");
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_handled("the display without the menu", 0, 'f', 200, 1);

    /* Enter typed at TG 200 while TG 300 is drawn opens the menu on TG 200. */
    type_keys("");
    g_named_state.tg_hold = 300U;
    g_typed_while_drawing = 'M';
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    rc |= expect_int("the menu opened", g_menu_open, 1);
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, 0U);
    type_keys("g");
    dsd_neo_ui_async_test_run_frame(&last_draw_ns, UINT64_MAX);
    rc |= expect_handled("the menu opened during a draw", 0, 'g', 200, 1);
    g_menu_open = 0;
    ui_shown_forget();
    return rc;
}

#if UI_KEY_HAVE_WHEEL

/* The mask the first capture sets: press and release of buttons 1-3 and the wheel presses, and on PDCurses its
   MOUSE_WHEEL_SCROLL. */
#if defined(DSD_USE_PDCURSES) && defined(MOUSE_WHEEL_SCROLL)
#define TEST_WHEEL_ON_MASK (TEST_WHEEL_PARSE_MASK | MOUSE_WHEEL_SCROLL)
#else
#define TEST_WHEEL_ON_MASK TEST_WHEEL_PARSE_MASK
#endif
#define TEST_WHEEL_PARSE_MASK                                                                                          \
    (BUTTON1_PRESSED | BUTTON1_RELEASED | BUTTON2_PRESSED | BUTTON2_RELEASED | BUTTON3_PRESSED | BUTTON3_RELEASED      \
     | BUTTON4_PRESSED | BUTTON5_PRESSED)

/* A running -Y scan with the wheel setting on, in the published snapshots. */
static void
wheel_snapshots_ready(dsd_opts* osnap, dsd_state* ssnap) {
    DSD_MEMSET(osnap, 0, sizeof(*osnap));
    DSD_MEMSET(ssnap, 0, sizeof(*ssnap));
    osnap->frontend_kind = DSD_FRONTEND_TERMINAL;
    osnap->frontend_terminal_display.mouse_wheel = 1;
    osnap->scanner_mode = 1;
    g_latest_opts = osnap;
    g_latest_state = ssnap;
}

/* One frame of the UI thread with the published snapshots, as ui_thread_main() runs it. */
static void
wheel_frame(const dsd_opts* osnap) {
    dsd_neo_ui_async_test_process_input_frame(osnap);
}

#if defined(DSD_USE_PDCURSES)
/* PDCurses switches with the mask: the full one on, 0 off. */
static int
expect_tracking_write(const char* tag, int on, int switches) {
    int rc = expect_int(tag, g_mousemask_calls, 1 + switches);
    rc |= expect_int(tag, (int)(g_last_mousemask == (on ? (unsigned long)TEST_WHEEL_ON_MASK : 0UL)), 1);
    return rc;
}
#else
/* ncurses keeps the mask and switches the terminal's tracking with the XM string. */
static int
expect_tracking_write(const char* tag, int on, int switches) {
    char want[96];
    DSD_SNPRINTF(want, sizeof want, "%s|%d", "\033[?1006;1000%?%p1%{1}%=%th%el%;", on);
    int rc = expect_int(tag, g_mousemask_calls, 1);
    rc |= expect_int(tag, g_putp_calls, switches);
    if (strcmp(g_last_putp, want) != 0) {
        DSD_FPRINTF(stderr, "%s: wrote \"%s\" want \"%s\"\n", tag, g_last_putp, want);
        rc = 1;
    }
    return rc;
}
#endif

/* The capture follows the setting, the running scan, the overlay and the input kind in the published snapshots,
   whatever the decoder's live structs say; the first capture sets the mask and mouseinterval(0) once, and every later
   switch is the terminal's tracking string (ncurses) or the mask (PDCurses). */
static int
test_wheel_capture_follows_the_snapshots(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    DSD_MEMSET(&live_state, 0, sizeof(live_state));
    reset_frame_counters();
    /* The live structs say the opposite of the snapshots throughout. */
    live_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    live_opts.frontend_terminal_display.mouse_wheel = 0;
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    DSD_SNPRINTF(g_xm, sizeof g_xm, "%s", "\033[?1006;1000%?%p1%{1}%=%th%el%;");
    wheel_snapshots_ready(&osnap, &ssnap);

    int rc = 0;
    wheel_frame(&osnap);
    rc |= expect_int("wheel on: capture", ui_mouse_capture_is_on(), 1);
    rc |= expect_int("wheel on: mask once", g_mousemask_calls, 1);
    rc |= expect_int("wheel on: full mask", (int)(g_last_mousemask == (unsigned long)TEST_WHEEL_ON_MASK), 1);
    rc |= expect_int("wheel on: mouseinterval once", g_mouseinterval_calls, 1);
    rc |= expect_int("wheel on: no click wait", g_last_mouseinterval, 0);
    rc |= expect_int("wheel on: no tracking string yet", g_putp_calls, 0);
    wheel_frame(&osnap);
    rc |= expect_int("wheel on again: no curses call", g_mousemask_calls + g_putp_calls, 1);

    g_menu_open = 1;
    wheel_frame(&osnap);
    rc |= expect_int("menu open: capture off", ui_mouse_capture_is_on(), 0);
    rc |= expect_tracking_write("menu open: tracking off", 0, 1);
    g_menu_open = 0;
    live_opts.frontend_terminal_display.mouse_wheel = 1;
    wheel_frame(&osnap);
    rc |= expect_int("menu closed: capture on", ui_mouse_capture_is_on(), 1);
    rc |= expect_tracking_write("menu closed: tracking on", 1, 2);

    osnap.frontend_terminal_display.mouse_wheel = 0;
    wheel_frame(&osnap);
    rc |= expect_int("setting off: capture off", ui_mouse_capture_is_on(), 0);
    rc |= expect_tracking_write("setting off: tracking off", 0, 3);
    osnap.frontend_terminal_display.mouse_wheel = 1;
    wheel_frame(&osnap);
    rc |= expect_tracking_write("setting on: tracking on", 1, 4);

    /* -Y stopped in the snapshot while the live opts still run it. */
    live_opts.scanner_mode = 1;
    osnap.scanner_mode = 0;
    wheel_frame(&osnap);
    rc |= expect_int("scan stopped: capture off", ui_mouse_capture_is_on(), 0);
    rc |= expect_tracking_write("scan stopped: tracking off", 0, 5);

    /* A running --trunk-scan captures; a paused one does not, though trunk_scan_enabled stays 1. */
    osnap.trunk_scan_enabled = 1;
    wheel_frame(&osnap);
    rc |= expect_int("trunk scan running: capture on", ui_mouse_capture_is_on(), 1);
    ssnap.trunk_scan_paused = 1;
    wheel_frame(&osnap);
    rc |= expect_int("trunk scan paused: capture off", ui_mouse_capture_is_on(), 0);
    ssnap.trunk_scan_paused = 0;
    wheel_frame(&osnap);
    rc |= expect_int("trunk scan resumed: capture on", ui_mouse_capture_is_on(), 1);

    /* No state snapshot yet: no scan can be shown running. */
    g_latest_state = NULL;
    wheel_frame(&osnap);
    rc |= expect_int("no state snapshot: capture off", ui_mouse_capture_is_on(), 0);
    g_latest_state = &ssnap;

    /* STDIN input reads no keys, so it captures nothing. */
    osnap.audio_in_type = AUDIO_IN_STDIN;
    wheel_frame(&osnap);
    rc |= expect_int("stdin input: capture off", ui_mouse_capture_is_on(), 0);
    osnap.audio_in_type = 0;
    wheel_frame(&osnap);
    rc |= expect_int("back on: capture on", ui_mouse_capture_is_on(), 1);

    /* A running -Y list under an I/Q replay: the replay refuses every retune, so it captures nothing. */
    osnap.trunk_scan_enabled = 0;
    osnap.scanner_mode = 1;
    osnap.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "iqreplay:capture.json");
    wheel_frame(&osnap);
    rc |= expect_int("I/Q replay: capture off", ui_mouse_capture_is_on(), 0);
    /* Nor under an I/Q stream (issue #743): its sending program picks the channel, TCP or UDP. */
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "rtl:0");
    wheel_frame(&osnap);
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "iqtcp:127.0.0.1:1234:240000:cs16");
    wheel_frame(&osnap);
    rc |= expect_int("I/Q stream over TCP: capture off", ui_mouse_capture_is_on(), 0);
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "rtl:0");
    wheel_frame(&osnap);
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "iqudp:0.0.0.0:7355:48000:cu8");
    wheel_frame(&osnap);
    rc |= expect_int("I/Q stream over UDP: capture off", ui_mouse_capture_is_on(), 0);
    DSD_SNPRINTF(osnap.audio_in_dev, sizeof osnap.audio_in_dev, "%s", "rtl:0");
    wheel_frame(&osnap);
    rc |= expect_int("live radio: capture on", ui_mouse_capture_is_on(), 1);
    rc |= expect_int("mouseinterval still once", g_mouseinterval_calls, 1);
#if !defined(DSD_USE_PDCURSES)
    rc |= expect_int("ncurses mask still set once", g_mousemask_calls, 1);
#endif
    rc |= expect_int("no command posted", g_posted_count, 0);
    rc |= expect_int("no key handed on", g_ncurses_input_calls + g_menu_handle_calls, 0);
    return rc;
}

#if !defined(DSD_USE_PDCURSES)
/* With no XM string in terminfo, the tracking string is ncurses' own: the SGR form when XM is the number 1006, else
   plain mode 1000. */
static int
test_wheel_tracking_string_fallback(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    int rc = 0;
    for (int num = 0; num < 2; num++) {
        DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
        reset_frame_counters();
        dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
        stdscr = (WINDOW*)0x1;
        g_xm_num = num ? 1006 : -1;
        wheel_snapshots_ready(&osnap, &ssnap);
        wheel_frame(&osnap);
        g_menu_open = 1;
        wheel_frame(&osnap);
        char want[96];
        DSD_SNPRINTF(want, sizeof want, "%s|0",
                     num ? "\033[?1006;1000%?%p1%{1}%=%th%el%;" : "\033[?1000%?%p1%{1}%=%th%el%;");
        if (strcmp(g_last_putp, want) != 0) {
            DSD_FPRINTF(stderr, "XM fallback %d: wrote \"%s\" want \"%s\"\n", num, g_last_putp, want);
            rc = 1;
        }
    }
    return rc;
}

/* A terminal ncurses would read through GPM, or one without an ESC [ kmous, never turns the capture on. */
static int
test_wheel_refused_without_the_xterm_driver(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    int rc = 0;
    for (int which = 0; which < 3; which++) {
        DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
        reset_frame_counters();
        dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
        stdscr = (WINDOW*)0x1;
        if (which == 0) {
            g_env_term = "linux";
        } else if (which == 1) {
            g_env_gpm_terms = "";
        } else {
            g_kmous[0] = '\0';
        }
        wheel_snapshots_ready(&osnap, &ssnap);
        wheel_frame(&osnap);
        rc |= expect_int("refused: row hidden", ui_mouse_wheel_available(NULL) ? 1 : 0, 0);
        rc |= expect_int("refused: capture off", ui_mouse_capture_is_on(), 0);
        rc |= expect_int("refused: no curses call", g_mousemask_calls + g_mouseinterval_calls + g_putp_calls, 0);
    }
    return rc;
}
#endif

/* Wheel up posts Previous and down posts Next, at most once per 150 ms; neither reaches the key handler. */
static int
test_wheel_steps_throttled(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    wheel_snapshots_ready(&osnap, &ssnap);
    wheel_frame(&osnap);

    const uint64_t ms = 1000ULL * 1000ULL;
    int rc = 0;
    g_getch_value = KEY_MOUSE;
    g_mouse_bstate = (unsigned long)BUTTON4_PRESSED;
    g_time_ns = 1000U * ms;
    wheel_frame(&osnap);
    rc |= expect_int("first notch steps", g_posted_count, 1);
    rc |= expect_int("wheel up is Previous", g_posted_cmds[0], DSD_APP_CMD_CHANNEL_CYCLE_PREV);
    /* A burst inside 150 ms is one step. */
    for (uint64_t t = 1010U; t < 1150U; t += 20U) {
        g_time_ns = t * ms;
        wheel_frame(&osnap);
    }
    g_time_ns = 1149U * ms;
    wheel_frame(&osnap);
    rc |= expect_int("burst is one step", g_posted_count, 1);
    g_mouse_bstate = (unsigned long)BUTTON5_PRESSED;
    g_time_ns = 1150U * ms;
    wheel_frame(&osnap);
    rc |= expect_int("next notch after the gap steps", g_posted_count, 2);
    rc |= expect_int("wheel down is Next", g_posted_cmds[1], DSD_APP_CMD_CHANNEL_CYCLE);

    /* A click or an unreadable event is nothing. */
    g_mouse_bstate = (unsigned long)BUTTON1_PRESSED;
    g_time_ns = 2000U * ms;
    wheel_frame(&osnap);
    g_mouse_bstate = (unsigned long)BUTTON4_PRESSED;
    g_getmouse_rc = ERR;
    wheel_frame(&osnap);
    rc |= expect_int("click and unreadable event post nothing", g_posted_count, 2);
    g_getmouse_rc = OK;

    /* A notch queued before the menu opened arrives while the capture is off: dropped, and the menu sees no key. */
    g_menu_open = 1;
    g_time_ns = 3000U * ms;
    wheel_frame(&osnap);
    rc |= expect_int("menu open: notch dropped", g_posted_count, 2);
    rc |= expect_int("menu open: menu gets no key", g_menu_handle_calls, 0);
    rc |= expect_int("menu open: menu still ticks", g_menu_tick_calls, 1);
    g_menu_open = 0;
    osnap.frontend_terminal_display.mouse_wheel = 0;
    wheel_frame(&osnap);
    rc |= expect_int("setting off: notch dropped", g_posted_count, 2);
    osnap.frontend_terminal_display.mouse_wheel = 1;
    osnap.scanner_mode = 0;
    wheel_frame(&osnap);
    rc |= expect_int("no scan: notch dropped", g_posted_count, 2);
    rc |= expect_int("wheel never reaches the key handler", g_ncurses_input_calls, 0);
    return rc;
}

/* Closing the terminal turns the capture off, and a reopened terminal starts over with the mask. */
static int
test_wheel_close_leaves_capture_off(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    reset_frame_counters();
    live_opts.frontend_kind = DSD_FRONTEND_TERMINAL;
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    DSD_SNPRINTF(g_xm, sizeof g_xm, "%s", "\033[?1006;1000%?%p1%{1}%=%th%el%;");
    wheel_snapshots_ready(&osnap, &ssnap);
    wheel_frame(&osnap);

    int rc = expect_int("before close: capture on", ui_mouse_capture_is_on(), 1);
    g_ncurses_close_calls = 0;
    dsd_neo_ui_async_test_close_curses_if_opened(1);
    rc |= expect_int("close: terminal closed", g_ncurses_close_calls, 1);
    rc |= expect_int("close: capture off", ui_mouse_capture_is_on(), 0);
    /* ncurses too releases the mask (mousemask(0) turns tracking off), which it would otherwise keep past endwin()
       and turn back on at a reopened terminal's first refresh. */
    rc |= expect_int("close: mask released", g_mousemask_calls, 2);
    rc |= expect_int("close: mask 0", (int)(g_last_mousemask == 0UL), 1);
    rc |= expect_int("close: no tracking string", g_putp_calls, 0);

    wheel_frame(&osnap);
    rc |= expect_int("reopened: capture on", ui_mouse_capture_is_on(), 1);
    rc |= expect_int("reopened: mask set again", g_mousemask_calls, 3);
    rc |= expect_int("reopened: mouseinterval again", g_mouseinterval_calls, 2);
    return rc;
}

#if !defined(DSD_USE_PDCURSES) && DSD_PLATFORM_POSIX
/* After Ctrl+Z / fg ncurses' resume turns tracking on (the mask is set): SIGCONT makes the next frame after the resume
   send the capture's state once more, however the capture stands, and later frames send nothing. While isendwin()
   holds, the resume is still to come, so the frame waits. */
static int
test_wheel_resume_resends_tracking(void) {
    static dsd_opts live_opts;
    static dsd_state live_state;
    static dsd_opts osnap;
    static dsd_state ssnap;
    DSD_MEMSET(&live_opts, 0, sizeof(live_opts));
    reset_frame_counters();
    dsd_neo_ui_async_test_set_context(&live_opts, &live_state);
    stdscr = (WINDOW*)0x1;
    DSD_SNPRINTF(g_xm, sizeof g_xm, "%s", "\033[?1006;1000%?%p1%{1}%=%th%el%;");
    wheel_snapshots_ready(&osnap, &ssnap);
    wheel_frame(&osnap);
    g_menu_open = 1;
    wheel_frame(&osnap);
    int rc = expect_tracking_write("capture off", 0, 1);

    g_isendwin = true;
    (void)raise(SIGCONT);
    wheel_frame(&osnap);
    rc |= expect_int("before the resume: nothing sent", g_putp_calls, 1);
    g_isendwin = false;
    wheel_frame(&osnap);
    rc |= expect_tracking_write("resumed: tracking off again", 0, 2);
    wheel_frame(&osnap);
    rc |= expect_int("next frame: nothing sent", g_putp_calls, 2);

    g_menu_open = 0;
    wheel_frame(&osnap);
    rc |= expect_tracking_write("capture on", 1, 3);
    (void)raise(SIGCONT);
    wheel_frame(&osnap);
    rc |= expect_tracking_write("resumed: tracking on again", 1, 4);
    wheel_frame(&osnap);
    rc |= expect_int("next frame: nothing sent", g_putp_calls, 4);
    return rc;
}
#endif

#endif /* UI_KEY_HAVE_WHEEL */

int
main(void) {
    int rc = 0;

    rc |= test_ui_start_failure_resets_state();
    rc |= test_ui_start_stop_idempotency_and_control_pump();
    rc |= test_ui_start_fails_when_the_terminal_cannot_open();
    rc |= test_ui_curses_close_uses_opened_state();
    rc |= test_ui_thread_takes_the_stop_signal();
    rc |= test_ui_single_frame_snapshot_input_and_draw_helpers();
    rc |= test_ui_key_path_reads_the_published_pair();
    rc |= test_ui_frame_reads_one_publication();
    rc |= test_ui_keys_name_the_screen_they_were_typed_at();
    rc |= test_ui_menu_keys_name_the_screen_they_were_typed_at();
#if UI_KEY_HAVE_WHEEL
    rc |= test_wheel_capture_follows_the_snapshots();
#if !defined(DSD_USE_PDCURSES)
    rc |= test_wheel_tracking_string_fallback();
    rc |= test_wheel_refused_without_the_xterm_driver();
#endif
    rc |= test_wheel_steps_throttled();
    rc |= test_wheel_close_leaves_capture_off();
#if !defined(DSD_USE_PDCURSES) && DSD_PLATFORM_POSIX
    rc |= test_wheel_resume_resends_tracking();
#endif
#endif

    if (rc == 0) {
        printf("UI_ASYNC_LIFECYCLE: OK\n");
    }
    return rc;
}
