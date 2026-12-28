// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-suspicious-include)
/*
 * Pure-helper checks for the ncurses dashboard printer.
 *
 * Built twice (tests/CMakeLists.txt): as a radio-off build compiles the
 * printer, and with USE_RADIO as any radio build does, which adds the Visual
 * Aids checks.
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/app_control/unit_activity_view.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/dsp/fsk_modem.h>
#include <dsd-neo/protocol/edacs/edacs_afs.h>
#include <dsd-neo/protocol/m17/m17_parse.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/number_text.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/unicode.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ncurses_dsp_display.h>
#include <dsd-neo/ui/ncurses_internal.h>
#include <dsd-neo/ui/ncurses_p25_display.h>
#include <dsd-neo/ui/ncurses_trunk_display.h>
#include <dsd-neo/ui/panels.h>
#include <dsd-neo/ui/ui_async.h>
#include <dsd-neo/ui/ui_prims.h>
#include <limits.h>
#include <math.h>
#include <sndfile.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/call_state.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/runtime/decode_clock.h"
#include "ui_key_status.h"
#include "ui_row.h"
#include "unit_activity_panel.h"

#if defined(NCURSES_VERSION)
/* Read the real cursor before replacing ncurses accessors with helper-test stubs. */
static void
assert_window_cursor(WINDOW* win, int expected_y, int expected_x) {
    int y, x;
    getyx(win, y, x);
    assert(y == expected_y);
    assert(x == expected_x);
}

static WINDOW* g_cursor_window;
#endif

/* ncurses builds with NCURSES_OPAQUE=0 (Debian/Ubuntu) expose these accessors as
   function-like macros, which would expand over the stub definitions below. */
#undef getcurx
#undef getcury
#undef getmaxx
#undef getmaxy

/* Keep the real library accessors available to the cursor regression above. */
#define getcurx  test_getcurx
#define getcury  test_getcury
#define getmaxx  test_getmaxx
#define getmaxy  test_getmaxy
#define waddch   test_waddch
#define waddnstr test_waddnstr
#define wmove    test_wmove
#define werase   test_werase

int ncurses_last_synctype;
WINDOW* stdscr;

static char g_printw_capture[4096];
static size_t g_printw_capture_len;
/* The field labels, which go through addstr() and not printw(), one per line. */
static char g_label_capture[2048];
static int g_voice_average_valid;

static void
reset_printw_capture(void) {
    DSD_MEMSET(g_printw_capture, 0, sizeof(g_printw_capture));
    g_printw_capture_len = 0U;
    g_label_capture[0] = '\0';
}

static void append_printw_capture(const char* fmt, va_list ap) DSD_ATTR_FORMAT(printf, 1, 0);

static void
append_printw_capture(const char* fmt, va_list ap) {
    if (!fmt || g_printw_capture_len >= sizeof(g_printw_capture) - 1U) {
        return;
    }
    size_t remaining = sizeof(g_printw_capture) - g_printw_capture_len;
    int wrote = DSD_VSNPRINTF(g_printw_capture + g_printw_capture_len, remaining, fmt, ap);
    if (wrote <= 0) {
        return;
    }
    if ((size_t)wrote >= remaining) {
        g_printw_capture_len = sizeof(g_printw_capture) - 1U;
    } else {
        g_printw_capture_len += (size_t)wrote;
    }
}

static void
assert_capture_contains(const char* needle) {
    assert(needle != NULL);
    if (strstr(g_printw_capture, needle) == NULL) {
        DSD_FPRINTF(stderr, "capture:\n%s\nlacks: '%s'\n", g_printw_capture, needle);
        assert(0);
    }
}

static void
assert_capture_equals(const char* expected) {
    assert(expected != NULL);
    if (strcmp(g_printw_capture, expected) != 0) {
        DSD_FPRINTF(stderr, "capture:\n'%s'\nwant:\n'%s'\n", g_printw_capture, expected);
        assert(0);
    }
}

static void
assert_capture_starts_with(const char* prefix) {
    assert(prefix != NULL);
    assert(strncmp(g_printw_capture, prefix, strlen(prefix)) == 0);
}

int
printw(const char* fmt, ...) { // NOLINT(misc-use-internal-linkage)
    va_list ap;
    va_start(ap, fmt);
#if defined(NCURSES_VERSION)
    if (g_cursor_window) {
        va_list cursor_ap;
        va_copy(cursor_ap, ap);
        assert(vw_printw(g_cursor_window, fmt, cursor_ap) != ERR);
        va_end(cursor_ap);
    }
#endif
    append_printw_capture(fmt, ap);
    va_end(ap);
    return 0;
}

int
wprintw(WINDOW* win, const char* fmt, ...) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)fmt;
    return 0;
}

static int
waddch(WINDOW* win, const chtype ch) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)ch;
    return 0;
}

static int
waddnstr(WINDOW* win, const char* str, int n) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)n;
    const size_t used = strlen(g_label_capture);
    DSD_SNPRINTF(g_label_capture + used, sizeof(g_label_capture) - used, "%s\n", str);
    return 0;
}

/* Colour-pair trace: "+n" when a pair is switched on, "-n" when switched off, in
   render order. Lets tests assert that a highlight is balanced and that the
   section colour is restored before the rest of a line is drawn. */
static char g_color_trace[256];
static size_t g_color_trace_len;

static void
reset_color_trace(void) {
    DSD_MEMSET(g_color_trace, 0, sizeof(g_color_trace));
    g_color_trace_len = 0U;
}

static void
append_color_trace(char sign, attr_t attrs) {
    const short pair = (short)PAIR_NUMBER(attrs);
    if (pair == 0 || g_color_trace_len + 4U >= sizeof(g_color_trace)) {
        return;
    }
    int wrote = DSD_SNPRINTF(g_color_trace + g_color_trace_len, sizeof(g_color_trace) - g_color_trace_len, "%c%d", sign,
                             (int)pair);
    if (wrote > 0) {
        g_color_trace_len += (size_t)wrote;
    }
}

int
wattr_on(WINDOW* win, attr_t attrs, void* opts) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)opts;
    append_color_trace('+', attrs);
    return 0;
}

int
wattr_off(WINDOW* win, attr_t attrs, void* opts) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)opts;
    append_color_trace('-', attrs);
    return 0;
}

static int
werase(WINDOW* win) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    return 0;
}

static int
wmove(WINDOW* win, int y, int x) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)y;
    (void)x;
    return 0;
}

int
whline(WINDOW* win, chtype ch, int n) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    (void)ch;
    (void)n;
    return 0;
}

/* Terminal width the printer sees. Settable so a test can narrow it and check that a row
   which does not fit is cut rather than wrapped; 80 is the default every other test
   renders against, and a test that changes it restores it. */
static int g_stub_max_x = 80;

static int
getmaxx(const WINDOW* win) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    return g_stub_max_x;
}

static int
getmaxy(const WINDOW* win) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    return 24;
}

static int
getcurx(const WINDOW* win) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    return 0;
}

static int
getcury(const WINDOW* win) { // NOLINT(misc-use-internal-linkage)
    (void)win;
    return 0;
}

int
ui_is_thread_context(void) { // NOLINT(misc-use-internal-linkage)
    return 1;
}

/* The --dmr-force-algid value the Basic Privacy tag reads, by dsd_audio_gate.c's rule (0 and 1 are off, 0x16 is none). */
int
dsd_dmr_forced_algid(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    return (state == NULL || state->M <= 1 || state->M == 0x16) ? 0 : (state->M & 0xFF);
}

int
ui_is_locked_from_label(const dsd_state* state, const char* label) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return label != NULL && strstr(label, "Locked") != NULL;
}

int
ui_is_enc_locked_from_label(const dsd_state* state, const char* label) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return label != NULL && strstr(label, "TransientEnc") != NULL;
}

int
dsd_tg_policy_lookup_label(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name,
                           size_t name_sz) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    if (id != 1234U) {
        return 0;
    }
    if (mode && mode_sz > 0U) {
        DSD_SNPRINTF(mode, mode_sz, "A");
    }
    if (name && name_sz > 0U) {
        DSD_SNPRINTF(name, name_sz, "Dispatch");
    }
    return 1;
}

/* The talkgroup label: the deciding row, here an exact row for 1234 and a range-only "Ops" for 1250 that the exact
   label above never sees (issue #773 D4). */
int
dsd_tg_policy_lookup_group_label(const dsd_state* state, uint32_t tg, char* mode, size_t mode_sz, char* name,
                                 size_t name_sz) { // NOLINT(misc-use-internal-linkage)
    if (tg == 1250U) {
        if (mode && mode_sz > 0U) {
            DSD_SNPRINTF(mode, mode_sz, "A");
        }
        if (name && name_sz > 0U) {
            DSD_SNPRINTF(name, name_sz, "Ops");
        }
        return 1;
    }
    return dsd_tg_policy_lookup_label(state, tg, mode, mode_sz, name, name_sz);
}

/* The terminal's UTF-8 answer, set per case: the real one reads the locale and environment. */
static int g_unicode_stub = 1;

const char*
dsd_unicode_or_ascii(const char* unicode_str, const char* ascii_str) {
    return g_unicode_stub ? unicode_str : ascii_str;
}

static const char* g_source_alias_stub;

int
dsd_source_alias_lookup(const dsd_state* state, uint32_t id, char* name, size_t size) {
    (void)state;
    if (name && size) {
        name[0] = '\0';
    }
    if (id != 1234U || !g_source_alias_stub) {
        return 0;
    }
    if (name && size) {
        DSD_SNPRINTF(name, size, "%s", g_source_alias_stub);
    }
    return 1;
}

int
dsd_source_label_lookup(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name, size_t name_sz) {
    if (mode && mode_sz) {
        mode[0] = '\0';
    }
    int found = dsd_tg_policy_lookup_label(state, id, mode, mode_sz, name, name_sz);
    if (g_source_alias_stub && id == 1234U) {
        return dsd_source_alias_lookup(state, id, name, name_sz);
    }
    return found;
}

/* Routes by call kind as the core helper does (source_alias.c), over the stubs above. */
int
dsd_call_target_label_lookup(const dsd_state* state, dsd_call_kind kind, uint32_t id, char* mode, size_t mode_sz,
                             char* name, size_t name_sz) {
    if (kind == DSD_CALL_KIND_GROUP_VOICE) {
        return dsd_tg_policy_lookup_group_label(state, id, mode, mode_sz, name, name_sz);
    }
    if (kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        return dsd_source_label_lookup(state, id, mode, mode_sz, name, name_sz);
    }
    return dsd_tg_policy_lookup_label(state, id, mode, mode_sz, name, name_sz);
}

/* Scan-list row names. The real store lives in core, which this target does not
 * link, so a small table stands in for it: an unset row reports "", exactly as
 * dsd_state_trunk_lcn_name_get() does. */
static char g_lcn_name_stub[8][DSD_CHANNEL_LABEL_SIZE];

static void
reset_lcn_name_stub(void) {
    DSD_MEMSET(g_lcn_name_stub, 0, sizeof(g_lcn_name_stub));
}

const char*
dsd_state_trunk_lcn_name_get(const dsd_state* state, size_t index) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    if (index >= sizeof(g_lcn_name_stub) / sizeof(g_lcn_name_stub[0])) {
        return "";
    }
    return g_lcn_name_stub[index];
}

/* The printer reads only the scan avoid view's summary (issue #672); its list half links against this. */
int
dsd_state_trunk_lcn_avoid_get(const dsd_state* state, size_t index) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    (void)index;
    return 0;
}

/* Mirrors the real resolver's contract over the name stub above, so the Call Info
 * line is checkable without linking core's name store: the trunk-scan target wins,
 * only an idle trunk scan lets the -Y row on air have a say, and that row is the real
 * core rule's row heard (dsd_state_lcn_heard_row(), linked from its own source),
 * which never names a placeholder the scan parked over. */
static const char*
stub_channel_label_pick(const dsd_opts* opts, const dsd_state* state, dsd_channel_label_source* source) {
    *source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    if (!opts || !state) {
        return "";
    }
    if (opts->trunk_scan_enabled == 1 && state->trunk_scan_active_id[0] != '\0') {
        *source = DSD_CHANNEL_LABEL_SOURCE_TRUNK_SCAN;
        return state->trunk_scan_active_id;
    }
    const int heard = opts->scanner_mode == 1 ? dsd_state_lcn_heard_row(state) : -1;
    if (heard >= 0) {
        const char* name = dsd_state_trunk_lcn_name_get(state, (size_t)heard);
        if (name[0] != '\0') {
            *source = DSD_CHANNEL_LABEL_SOURCE_SCAN_LIST;
        }
        return name;
    }
    return "";
}

dsd_channel_label_source
dsd_channel_label_current_source(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    dsd_channel_label_source source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    (void)stub_channel_label_pick(opts, state, &source);
    return source;
}

int
dsd_channel_label_current(const dsd_opts* opts, const dsd_state* state, char* out,
                          size_t out_sz) { // NOLINT(misc-use-internal-linkage)
    if (out && out_sz > 0U) {
        out[0] = '\0';
    }
    dsd_channel_label_source source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    const char* label = stub_channel_label_pick(opts, state, &source);
    if (source == DSD_CHANNEL_LABEL_SOURCE_NONE || label[0] == '\0') {
        return 0;
    }
    if (out && out_sz > 0U) {
        DSD_SNPRINTF(out, out_sz, "%s", label);
    }
    return 1;
}

/* The core conversion (10*log10, clamped to -120..0 dB), so thresholds built with
 * dsd_squelch_level_from_sql() read back as the decibels they were built from. */
double
pwr_to_dB(double mean_power) { // NOLINT(misc-use-internal-linkage)
    if (mean_power <= 0.0) {
        return -120.0;
    }
    const double dB = 10.0 * log10(mean_power);
    return dB > 0.0 ? 0.0 : (dB < -120.0 ? -120.0 : dB);
}

/* Mirrors the real formatter's shape over the pwr_to_dB() above, so the
 * rendered field is checkable without linking core. */
int
dsd_squelch_format(double mean_power, const char* unit, char* out,
                   size_t out_size) { // NOLINT(misc-use-internal-linkage)
    if (!out || out_size == 0U) {
        return -1;
    }
    if (dsd_squelch_is_off(mean_power)) {
        DSD_SNPRINTF(out, out_size, "off");
        return 0;
    }
    char db[32];
    (void)dsd_number_text(db, sizeof db, pwr_to_dB(mean_power), 0, 1, 0);
    DSD_SNPRINTF(out, out_size, "%s%s", db, unit ? unit : "");
    return 0;
}

/* The real labels (runtime/input_level.c), so the level row's goldens and widths run against what ships. */
const char*
dsd_input_level_status_label(dsd_input_level_status status) { // NOLINT(misc-use-internal-linkage)
    switch (status) {
        case DSD_INPUT_LEVEL_OK: return "OK";
        case DSD_INPUT_LEVEL_LOW: return "LOW";
        case DSD_INPUT_LEVEL_HOT: return "HOT";
        case DSD_INPUT_LEVEL_CLIPPING: return "CLIP";
        case DSD_INPUT_LEVEL_UNKNOWN:
        default: return "UNKNOWN";
    }
}

const char*
dsd_input_level_display_label(dsd_input_level_source source) { // NOLINT(misc-use-internal-linkage)
    return source == DSD_INPUT_LEVEL_SOURCE_PCM ? "Input Level" : "RF Level";
}

int
dsd_input_level_source_is_rf(dsd_input_level_source source) { // NOLINT(misc-use-internal-linkage)
    return source != DSD_INPUT_LEVEL_SOURCE_PCM;
}

/* The advice the row prints, named by what it was asked (runtime/input_level.c owns the words, CORE_INPUT_LEVEL pins
   them): none for a status that needs none or for a HOT or CLIP reading measured under the digital AGC (the real rule,
   dsd_input_level_warns(), is pinned there too; issue #963), else a token saying whether the row asked for a replay's
   (B8). */
const char*
dsd_input_level_advice(const dsd_input_level_snapshot* snapshot, int replay) { // NOLINT(misc-use-internal-linkage)
    if (snapshot->status != DSD_INPUT_LEVEL_LOW && snapshot->status != DSD_INPUT_LEVEL_HOT
        && snapshot->status != DSD_INPUT_LEVEL_CLIPPING) {
        return NULL;
    }
    if (snapshot->status != DSD_INPUT_LEVEL_LOW && snapshot->digital_agc != 0U) {
        return NULL;
    }
    return replay ? "advice(replay=1)" : "advice(replay=0)";
}

int
getAfsString(const dsd_state* state, char* buffer, int a, int f, int s) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    (void)a;
    (void)f;
    (void)s;
    DSD_SNPRINTF(buffer, 8, "00-00");
    return 0;
}

int
getAfsStringLength(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return 6;
}

int
compute_p25p1_voice_avg_err(const dsd_state* s, double* out_avg) { // NOLINT(misc-use-internal-linkage)
    (void)s;
    if (out_avg) {
        *out_avg = 2.5;
    }
    return g_voice_average_valid;
}

size_t
dsd_app_frontend_history_compact_event_text(char* out, size_t out_size, const char* event_text,
                                            int mode) { // NOLINT(misc-use-internal-linkage)
    (void)mode;
    if (out_size > 0U) {
        DSD_SNPRINTF(out, out_size, "%s", event_text ? event_text : "");
    }
    return event_text ? strlen(event_text) : 0U;
}

time_t
dsd_app_frontend_history_event_sort_time(const char* event_text,
                                         time_t fallback_time) { // NOLINT(misc-use-internal-linkage)
    (void)event_text;
    return fallback_time;
}

int
dsd_app_frontend_history_get_mode(void) { // NOLINT(misc-use-internal-linkage)
    return 0;
}

const char*
dsd_synctype_to_string(int synctype) { // NOLINT(misc-use-internal-linkage)
    (void)synctype;
    return "SYNC";
}

static dsd_scan_mode g_scan_mode_active = DSD_SCAN_MODE_INHERIT;
/* Issue #521: the scan scope as the shared squelch view sees it. The stubs below replace the
 * runtime definitions at link time, like the other link stubs here, so they keep external
 * linkage; the pointers they hand back stay file-local. */
static const dsd_scan_option_values* g_scan_row_options;
static const dsd_scan_settings* g_scan_configured;

const dsd_scan_option_values*
dsd_scan_mode_row_options(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return g_scan_row_options;
}

const dsd_scan_settings*
dsd_scan_mode_configured_view(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return g_scan_configured;
}

/* Issue #526: the configured width the analog width view reads, as scan_mode.c reads it: the stubbed configured view
 * while one is set, dsd_opts otherwise. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_scan_mode_configured_analog_width(const dsd_opts* opts, const dsd_state* state, int kind) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    int width_hz = 0;
    if (configured) {
        width_hz =
            kind == DSD_ANALOG_DEMOD_AM ? configured->analog_am_bandwidth_hz : configured->analog_nfm_bandwidth_hz;
    } else if (opts) {
        width_hz = kind == DSD_ANALOG_DEMOD_AM ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz;
    }
    return width_hz > 0 ? width_hz : 0;
}

/* The configured Relaxed CRC the CRC policy view reads, as scan_mode.c reads it: the stubbed configured view while one
 * is set, dsd_opts otherwise. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_scan_mode_configured_relaxed_crc(const dsd_opts* opts, const dsd_state* state) {
    if (!opts) {
        return 0;
    }
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (!configured) {
        return dsd_opts_relaxed_crc(opts) ? 1 : 0;
    }
    return (configured->aggressive_framesync == 0 || configured->dmr_crc_relaxed_default != 0) ? 1 : 0;
}

/* Issue #527: the configured tone policy the rx tone view names beside a row's own, as scan_mode.c reads it: the
 * stubbed configured view while one is set, dsd_opts otherwise. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_scan_mode_configured_tone_policy(const dsd_opts* opts, const dsd_state* state, int* mode, dsd_tone_set* set) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    int configured_mode = DSD_TONE_FILTER_OFF;
    dsd_tone_set configured_set;
    DSD_MEMSET(&configured_set, 0, sizeof(configured_set));
    if (configured) {
        configured_mode = configured->analog_tone_filter;
        configured_set = configured->analog_tone_set;
    } else if (opts) {
        configured_mode = opts->analog_tone_filter;
        configured_set = opts->analog_tone_set;
    }
    if (mode) {
        *mode = configured_mode;
    }
    if (set) {
        *set = configured_set;
    }
}

dsd_scan_mode
dsd_scan_mode_active(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return g_scan_mode_active;
}

int
dsd_scan_mode_is_analog(dsd_scan_mode mode) { // NOLINT(misc-use-internal-linkage)
    return mode == DSD_SCAN_MODE_NFM || mode == DSD_SCAN_MODE_AM;
}

uint8_t
m17_address_classify(unsigned long long address) { // NOLINT(misc-use-internal-linkage)
    (void)address;
    return M17_ADDRESS_STANDARD;
}

int
p25_patch_compose_details(const dsd_state* state, char* out, size_t cap) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    if (cap > 0U) {
        out[0] = '\0';
    }
    return 0;
}

void
p25_wacn_sysid_to_callsign(uint32_t wacn, uint16_t sysid, char out[7]) { // NOLINT(misc-use-internal-linkage)
    (void)wacn;
    (void)sysid;
    if (out) {
        out[0] = '\0';
    }
}

long int
ui_guess_active_vc_freq(const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)state;
    return 0;
}

int
ui_menu_is_open(void) { // NOLINT(misc-use-internal-linkage)
    return 0;
}

void
ui_menu_tick(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

static char g_last_header[64];

void
ui_print_header(const char* title) {
    DSD_SNPRINTF(g_last_header, sizeof(g_last_header), "%s", title ? title : "");
} // NOLINT(misc-use-internal-linkage)

void
ui_print_hr(void) {} // NOLINT(misc-use-internal-linkage)

void
ui_print_lborder_green(void) {} // NOLINT(misc-use-internal-linkage)

void
ui_print_lborder(void) { // NOLINT(misc-use-internal-linkage)
    if (g_printw_capture_len < sizeof(g_printw_capture) - 1U) {
        g_printw_capture[g_printw_capture_len++] = '|';
    }
}

void
ui_panel_header_render(const dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
ui_panel_footer_status_render(const dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
ui_print_learned_lcns(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

int
ui_print_p25_metrics(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    return 0;
}

void
ui_print_p25_neighbors(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
ui_print_p25_iden_plan(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
ui_print_p25_cc_candidates(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
ui_print_p25_secondary_ccs(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
print_dsp_status(dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

/* The analog width view's reading of the unset NFM default asks DSD_NEO_CHANNEL_LPF (unset here) and, where the
   channel filter runs but the rate cannot realize the default, the legacy WIDE plan's passband, which no rate these
   cases run at falls back on. */
const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return NULL;
}

int
dsd_channel_lpf_legacy_wide_width_hz(int rate_hz) {
    (void)rate_hz;
    return 0;
}

/* The unit activity view, as the Unit Activity section reads it: g_ua_rows rows, revised in order, read after the
   cursor; the real view and the panel over a real ring are UI_UNIT_ACTIVITY_PANEL's. */
static dsd_app_unit_activity_row g_ua_rows[4];
static int g_ua_row_count;

int
dsd_app_unit_activity_rows(const dsd_state* snapshot, dsd_app_unit_activity_cursor* cursor,
                           dsd_app_unit_activity_row* out, int cap, dsd_app_unit_activity_meta* meta) {
    (void)snapshot;
    DSD_MEMSET(meta, 0, sizeof(*meta));
    meta->held = 1U;
    meta->reset = cursor->instance != 1U ? 1U : 0U;
    if (meta->reset) {
        cursor->instance = 1U;
        cursor->rev = 0U;
    }
    int n = 0;
    const int held = g_ua_row_count < (int)(sizeof g_ua_rows / sizeof g_ua_rows[0])
                         ? g_ua_row_count
                         : (int)(sizeof g_ua_rows / sizeof g_ua_rows[0]);
    for (int i = 0; i < held && n < cap; i++) {
        if (g_ua_rows[i].rev > cursor->rev) {
            out[n++] = g_ua_rows[i];
            cursor->rev = g_ua_rows[i].rev;
        }
    }
    return n;
}

uint64_t
dsd_app_unit_activity_name_key(const dsd_state* snapshot) {
    (void)snapshot;
    return 1U;
}

void
dsd_app_unit_activity_headline(const dsd_app_unit_activity_row* row, char* out, size_t cap) {
    if (strcmp(row->kind_label, "Denied") == 0 && row->reason_text[0] != '\0') {
        DSD_SNPRINTF(out, cap, "%s: %s", row->kind_label, row->reason_text);
    } else {
        DSD_SNPRINTF(out, cap, "%s", row->kind_label);
    }
}

#if defined(DSD_USE_PDCURSES)
#include "pdcurses_macro_stubs.h"
#endif
#include "../../src/ui/terminal/dsd_ncurses_printer.c"
#include "dsd-neo/app_control/frontend.h"
#include "dsd-neo/core/input_level.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/secret_redaction.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/runtime/analog_channel.h"
#include "dsd-neo/runtime/analog_tones.h"
#include "dsd-neo/ui/ncurses_snr.h"
#include "dsd-neo/ui/ncurses_visualizers.h"
#include "ui_snr_readout.h"

static int g_requested_ppm;
/* The applied tuner gain the front end reports. */
static int g_tuner_gain_valid;
static int g_tuner_gain_is_auto;
static int g_tuner_gain_tenth_db;
/* The channel the front end reports (issue #525): its width, whether the DSP rate limits it, its output, and whether
   a stream runs at all (the mirror behind the width outlives the stream). */
static int g_channel_bandwidth_hz;
static int g_channel_bandwidth_dsp_limited;
static int g_output_kind = DSD_FRONTEND_RTL_OUTPUT_AUDIO_MONITOR;
static int g_stream_active;
static int g_demod_rate_hz;
static int g_complex_rate_hz;
/* The demodulator kind of the published analog width (DSD_ANALOG_DEMOD_*), or -1 for none (issue #524). */
static int g_channel_analog_kind = DSD_ANALOG_DEMOD_FM;
/* How often a line fetched the metrics: the audio input lines read none (issue #621). */
static int g_metrics_calls;

/* The radio input level app-control presents (dsd_app_frontend_input_level()): g_presented_level when
   g_presented_level_result is 1, else a blank copy. */
static int g_presented_level_result;
static dsd_input_level_snapshot g_presented_level;
static int g_presented_level_calls;

int
dsd_app_frontend_input_level(const dsd_opts* opts, dsd_input_level_snapshot* out) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    g_presented_level_calls++;
    DSD_MEMSET(out, 0, sizeof(*out));
    if (g_presented_level_result == 1) {
        *out = g_presented_level;
    }
    return g_presented_level_result;
}

/* Where the I/Q stream stands, as app-control names it (dsd_app_frontend_iq_stream_state()); NULL off a stream. */
static const char* g_iq_stream_state = "connected";

const char*
dsd_app_frontend_iq_stream_state(const dsd_opts* opts) {
    return dsd_opts_input_is_iq_stream(opts) ? g_iq_stream_state : NULL;
}

/* Where the IF audio input stands (dsd_app_frontend_if_audio_state()) and its channels; NULL off one. */
static const char* g_if_audio_state = "receiving";
static int g_if_audio_channels = 2;

const char*
dsd_app_frontend_if_audio_state(const dsd_opts* opts, int* out_channels) {
    if (out_channels) {
        *out_channels = g_if_audio_channels;
    }
    return dsd_opts_input_is_if_audio(opts) ? g_if_audio_state : NULL;
}

int
dsd_app_frontend_get_metrics_for_snapshot(const dsd_opts* opts, const dsd_state* state, dsd_frontend_metrics* out,
                                          unsigned int snr_fallbacks) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    (void)snr_fallbacks;
    g_metrics_calls++;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->requested_ppm = g_requested_ppm;
    out->tuner_gain_valid = g_tuner_gain_valid;
    out->tuner_gain_is_auto = g_tuner_gain_is_auto;
    out->tuner_gain_tenth_db = g_tuner_gain_tenth_db;
    out->output_kind = g_output_kind;
    out->channel_bandwidth_hz = g_channel_bandwidth_hz;
    out->channel_bandwidth_dsp_limited = g_channel_bandwidth_dsp_limited;
    out->stream_active = g_stream_active;
    out->demod_rate_hz = g_demod_rate_hz;
    out->complex_rate_hz = g_complex_rate_hz;
    out->channel_analog_kind = g_channel_analog_kind;
    return 0;
}

#ifdef USE_RADIO
void
print_constellation_view(dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
print_eye_view(dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
print_fsk_hist_view(void) { // NOLINT(misc-use-internal-linkage)
}

void
print_spectrum_view(const dsd_opts* opts, const dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

void
print_snr_meter(const dsd_opts* opts, double snr_db, int mod) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)snr_db;
    (void)mod;
}

void
print_snr_meter_blank(void) { // NOLINT(misc-use-internal-linkage)
}

ui_snr_readout
ui_snr_readout_for_mod(const dsd_opts* opts, const dsd_state* state, int rf_mod) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
    (void)rf_mod;
    ui_snr_readout readout = {0};
    readout.mod_label = "C4FM";
    return readout;
}

/* The Visual Aids section shows for every radio input and its title names the backend that runs. */
static void
test_visual_aids_title_names_the_backend(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;

    static const struct {
        const char* dev;
        const char* title;
    } k_cases[] = {
        {"rtl", "RTL-SDR Visual Aids"},
        {"rtltcp:127.0.0.1:1234", "RTL-SDR Visual Aids"},
        {"soapy", "SoapySDR Visual Aids"},
        {"soapy:driver=airspy", "SoapySDR Visual Aids"},
        {"airspy", "Airspy Visual Aids"},
        {"airspy:0123456789abcdef", "Airspy Visual Aids"},
        {"iqtcp:127.0.0.1:1234:240000:cs16", "I/Q Stream Visual Aids"},
        {"iqudp:0.0.0.0:7355:48000:cu8", "I/Q Stream Visual Aids"},
        {"iqreplay:capture.iq.json", "I/Q Replay Visual Aids"},
        {"ifaudio:851375000:Receiver", "IF Audio Visual Aids"},
        {"ifaudio", "IF Audio Visual Aids"},
    };

    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", k_cases[i].dev);
        g_last_header[0] = '\0';
        reset_printw_capture();
        ui_render_rtl_visual_aids(&opts, &state);
        assert(strcmp(g_last_header, k_cases[i].title) == 0);
        assert_capture_contains("| Const View:");
    }

    /* An audio input draws no Visual Aids section. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "pulse");
    g_last_header[0] = '\0';
    reset_printw_capture();
    ui_render_rtl_visual_aids(&opts, &state);
    assert(g_last_header[0] == '\0');
    assert(strstr(g_printw_capture, "Const View") == NULL);
}
#endif

/*
 * The output lines name the sinks that are open: "Pulse Analog Output" for an EDACS session or the -8 monitor, not for
 * Auto merely enabling ProVoice with no EDACS addressing selected; "UDP Analog Output" only for an open socket on
 * port + 2.
 */
static void
test_analog_output_lines_follow_open_sinks(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_out_type = 0;
    opts.pulse_raw_rate_out = 48000;
    opts.pulse_raw_out_channels = 1;
    opts.frame_p25p1 = opts.frame_dmr = opts.frame_nxdn48 = opts.frame_provoice = opts.frame_m17 = 1;
    opts.udp_sockfdA = DSD_INVALID_SOCKET;
    state.ea_mode = -1;
    reset_printw_capture();
    ui_render_audio_output_block(&opts, &state);
    assert(strstr(g_printw_capture, "Pulse Analog Output") == NULL);
    state.ea_mode = 0; /* EDACS addressing selected (-fh -fa) */
    reset_printw_capture();
    ui_render_audio_output_block(&opts, &state);
    assert_capture_contains("| Pulse Analog Output: 48 kHz; 1 Ch;");
    state.ea_mode = -1;
    opts.monitor_input_audio = 1;
    reset_printw_capture();
    ui_render_audio_output_block(&opts, &state);
    assert_capture_contains("| Pulse Analog Output: 48 kHz; 1 Ch;");

    opts.audio_out_type = 8;
    DSD_SNPRINTF(opts.udp_hostname, sizeof opts.udp_hostname, "%s", "127.0.0.1");
    opts.udp_portno = 23456;
    reset_printw_capture();
    ui_render_audio_output_block(&opts, &state);
    assert_capture_contains("| UDP Digital Output: 127.0.0.1:23456;");
    assert(strstr(g_printw_capture, "UDP Analog Output") == NULL);
    opts.udp_sockfdA = (dsd_socket_t)42;
    reset_printw_capture();
    ui_render_audio_output_block(&opts, &state);
    assert_capture_contains("| UDP Analog Output: 127.0.0.1:23458;");
}

static void
test_input_source_helpers(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));

    assert(ui_audio_in_is_soapy(NULL) == 0);
    assert(ui_audio_in_is_soapy(&opts) == 0);

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "soapy");
    assert(ui_audio_in_is_soapy(&opts) == 1);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "soapy:driver=rtlsdr");
    assert(ui_audio_in_is_soapy(&opts) == 1);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    assert(ui_audio_in_is_soapy(&opts) == 0);
}

static void
test_dmr_mono_override_terminal_reporting(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.frame_dmr = 1;
    opts.dmr_stereo = 1;
    opts.slot1_on = 1;
    opts.slot2_on = 1;
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof(opts.mbe_out_dir), "%s", "/tmp/mbe");
    ncurses_last_synctype = DSD_SYNC_DMR_BS_VOICE_POS;

    reset_printw_capture();
    ui_render_file_output_status(&opts);
    assert(strstr(g_printw_capture, "Writing MBE data files") == NULL);
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert_capture_contains("Slot 2 (2)");

    opts.dmr_mono = 1;
    opts.mbe_out_dir_ready = 1;
    reset_printw_capture();
    ui_render_file_output_status(&opts);
    assert_capture_contains("| Writing MBE data files to directory /tmp/mbe");
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert(strstr(g_printw_capture, "Slot 2 (2)") == NULL);

    state.dmr_mono_slot = 1;
    state.errs = 0x01;
    state.errs2 = 0x02;
    state.errsR = 0x0A;
    state.errs2R = 0x0B;
    opts.slot1_on = 1;
    opts.slot2_on = 0;
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert_capture_contains("[A][B] Off");
    assert(strstr(g_printw_capture, "[1][2] On") == NULL);

    opts.frame_p25p2 = 1;
    ncurses_last_synctype = DSD_SYNC_P25P2_POS;
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert_capture_contains("*Preferred (3)");

    /* The Decoding line names relaxed CRC, the setting in force (crc_policy_view.h), not a protocol: it said "CRC/(RAS)"
       whenever -F was on. A scan row's own --strict-crc decides while it is on air. */
    dsd_opts_set_relaxed_crc(&opts, 1);
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert_capture_contains("Relaxed CRC ");
    assert(strstr(g_printw_capture, "CRC/(RAS)") == NULL);
    static const dsd_scan_option_values strict_row = {.present = DSD_SCAN_OPT_CRC, .strict_crc = 1};
    g_scan_row_options = &strict_row;
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert(strstr(g_printw_capture, "Relaxed CRC") == NULL);
    g_scan_row_options = NULL;
    dsd_opts_set_relaxed_crc(&opts, 0);
    reset_printw_capture();
    ui_render_audio_decode_section(&opts, &state, 0);
    assert(strstr(g_printw_capture, "Relaxed CRC") == NULL);

    ncurses_last_synctype = DSD_SYNC_NONE;
}

/* The file outputs a session asked for are named only once they are there (issue #1023): the MBE folder once the run's
   start created or found it, the static WAV while its file is open. A request alone (a refused start, a folder that
   could not be created, a WAV that did not open) names nothing. */
static void
test_file_outputs_named_only_when_open(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    assert(opts != NULL);
    static int fake_handle;
    DSD_SNPRINTF(opts->mbe_out_dir, sizeof(opts->mbe_out_dir), "%s", "rec/mbe");
    DSD_SNPRINTF(opts->wav_out_file, sizeof(opts->wav_out_file), "%s", "static.wav");
    opts->static_wav_file = 1;

    reset_printw_capture();
    ui_render_file_output_status(opts);
    assert(strstr(g_printw_capture, "Writing MBE data files") == NULL);
    assert(strstr(g_printw_capture, "Decoded WAV Output") == NULL);

    opts->mbe_out_dir_ready = 1;
    opts->wav_out_f = (SNDFILE*)(void*)&fake_handle;
    reset_printw_capture();
    ui_render_file_output_status(opts);
    assert_capture_contains("| Writing MBE data files to directory rec/mbe");
    assert_capture_contains("| Decoded WAV Output: static.wav");
    opts->wav_out_f = NULL;
    free(opts);
}

/* The column a field starts at in the first row of the capture, or -1. */
static int
capture_column_of(const char* needle) {
    const char* hit = strstr(g_printw_capture, needle);
    return hit ? (int)(hit - g_printw_capture) : -1;
}

static void
test_basic_input_source_rendering(void) {
    /* The cut goldens name the ASCII marker ("..."): the writer draws "…" only where the terminal takes UTF-8, which
       depends on the platform the test runs on, so they select ASCII. */
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    /* Wide enough that nothing is cut; the 80-column cases below say what a narrow panel keeps. */
    g_stub_max_x = 200;

    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_digi_rate_in = 48000;
    opts.pulse_digi_in_channels = 2;
    opts.input_volume_multiplier = 3;
    opts.use_rigctl = 1;
    opts.rigctlportno = 4532;
    DSD_SNPRINTF(opts.pa_input_idx, sizeof(opts.pa_input_idx), "pulse-device");
    DSD_SNPRINTF(opts.rigctlhostname, sizeof(opts.rigctlhostname), "radio.local");
    DSD_SNPRINTF(opts.tcp_hostname, sizeof(opts.tcp_hostname), "audio.local");
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    /* The source row, then the channel row: audio input shows the squelch as a radio input does (issue #628). The
       device and the rigctl peer, configuration, go last; one space after every separator (B4). */
    assert_capture_equals("| Pulse Signal Input: 48 kHz; 2 Ch; IV:  3X; D: pulse-device; RIG: radio.local:4532;\n"
                          "| SQL: off;\n");
    /* At 80 columns the row is cut after its last whole field, and says so. */
    g_stub_max_x = 80;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_equals("| Pulse Signal Input: 48 kHz; 2 Ch; IV:  3X; D: pulse-device;...\n"
                          "| SQL: off;\n");
    g_stub_max_x = 200;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.wav_sample_rate = 48000;
    opts.tcp_portno = 7355;
    opts.input_volume_multiplier = 4;
    DSD_SNPRINTF(opts.tcp_hostname, sizeof(opts.tcp_hostname), "10.0.0.5");
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_equals("| TCP Signal Input: 10.0.0.5:7355; 48 kHz; 1 Ch; IV:  4X;\n"
                          "| SQL: off;\n");

    /* The PCM noise squelch on an FM monitor: learning, then its quieting, then no band above voice. The readout keeps
       one length while it changes, so a field after it holds its column. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 12;
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    state.squelch_noise_active = 1;
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_LEARNING;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("\n| SQL: noise +12 dB (learning);\n");
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_KNOWN;
    state.squelch_noise_measured = 1;
    state.squelch_noise_quieting_cdb = 2300;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("\n| SQL: noise +12 dB (quieting   23 dB);\n");
    /* A reading that rounds to zero has no sign (issue #669). */
    state.squelch_noise_quieting_cdb = -49;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("\n| SQL: noise +12 dB (quieting    0 dB);\n");
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_NO_BAND;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("\n| SQL: noise +12 dB (off: no band above voice);\n");
    DSD_MEMSET(&state, 0, sizeof(state));

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.wav_sample_rate = 96000;
    opts.udp_in_portno = 23456;
    opts.input_volume_multiplier = 5;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    /* Before the first packet "[Waiting]" takes the counters' room, so nothing moves when they appear. */
    assert_capture_equals("| UDP Signal Input: 127.0.0.1:23456; [Waiting]                    96 kHz; 1 Ch; IV:  5X;\n"
                          "| SQL: off;\n");
    const int rate_col = capture_column_of(" 96 kHz;");

    opts.udp_in_packets = 42ULL;
    opts.udp_in_drops = 3ULL;
    DSD_SNPRINTF(opts.udp_in_bindaddr, sizeof(opts.udp_in_bindaddr), "0.0.0.0");
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_equals("| UDP Signal Input: 0.0.0.0:23456; Pkts:     42; Drops:      3; 96 kHz; 1 Ch; IV:  5X;\n"
                          "| SQL: off;\n");
    DSD_SNPRINTF(opts.udp_in_bindaddr, sizeof(opts.udp_in_bindaddr), "%s", "127.0.0.1");
    /* The counts grow in place: Drops and the rate keep their columns from 9 to 10 and past a million. */
    const unsigned long long counts[] = {1ULL, 9ULL, 10ULL, 999999ULL, 1000000ULL, 4294967295ULL, ULLONG_MAX};
    for (size_t i = 0; i < sizeof counts / sizeof counts[0]; i++) {
        opts.udp_in_packets = counts[i];
        opts.udp_in_drops = counts[i];
        reset_printw_capture();
        ui_render_basic_input_sources(&opts, &state);
        assert(capture_column_of(" 96 kHz;") == rate_col);
        assert(capture_column_of(" Drops:") == capture_column_of(" Pkts:") + 14);
    }
    opts.udp_in_packets = 1000000ULL;
    opts.udp_in_drops = 4294967295ULL;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" Pkts:   1.0M; Drops:   4.2G;");

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    opts.input_volume_multiplier = 2;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "capture.wav");
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-50.0);
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_equals("| WAV Audio Input: capture.wav; 48 kHz; IV:  2X;\n"
                          "| SQL: -50.0 dB;\n");

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_STDIN;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_equals("| STDIN Standard Input: - Menu Disabled when using STDIN!\n"
                          "| SQL: off;\n");
    g_stub_max_x = 80;
    g_unicode_stub = 1;
}

/* The dashboard as a playback run draws it: @p proto the protocol the reader is at. */
static void
render_playback_frame(dsd_opts* opts, dsd_state* state, int proto) {
    state->synctype = proto;
    state->lastsynctype = proto;
    reset_printw_capture();
    dsd_terminal_render(opts, state);
}

static void
assert_capture_lacks(const char* needle) {
    if (strstr(g_printw_capture, needle) != NULL) {
        DSD_FPRINTF(stderr, "capture:\n%s\nholds: '%s'\n", g_printw_capture, needle);
        assert(0);
    }
}

/* Issue #1093: while -r plays files, one row names the file in place of the configured input's rows, whatever that input
   is, and nothing else on the dashboard describes a receiver. */
static void
test_mbe_playback_names_the_file_for_every_input(void) {
    g_unicode_stub = 0;
    g_stub_max_x = 80;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);

    static const struct {
        int type;
        const char* dev;
        const char* live; /* what the input's own row starts with */
    } k_inputs[] = {
        {AUDIO_IN_PULSE, "pulse", "| Pulse Signal Input:"},
        {AUDIO_IN_TCP, "tcp", "| TCP Signal Input:"},
        {AUDIO_IN_UDP, "udp", "| UDP Signal Input:"},
        {AUDIO_IN_WAV, "capture.wav", "| WAV Audio Input:"},
        {AUDIO_IN_STDIN, "-", "| STDIN Standard Input:"},
        {AUDIO_IN_SYMBOL_BIN, "symbols.bin", "| Dibit Bin Input:"},
        {AUDIO_IN_RTL, "rtl", "| RTL: 0;"},
        {AUDIO_IN_RTL, "rtltcp:radio.example:1234", "| rtl_tcp:"},
        {AUDIO_IN_RTL, "iqreplay:capture.iq.json", "| I/Q replay:"},
    };

    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "/data/calls/one call.mbe");
    DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "MBE Playback");
    opts->rtlsdr_center_freq = 851012500;
    opts->pulse_digi_rate_in = 48000;
    opts->wav_sample_rate = 48000;
    opts->trunk_enable = 1;
    opts->scanner_mode = 1;
    opts->frame_provoice = 1;
    opts->trunk_hangtime = 2.0F;
    opts->monitor_input_audio = 1;
    for (size_t i = 0; i < sizeof k_inputs / sizeof k_inputs[0]; i++) {
        opts->audio_in_type = k_inputs[i].type;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", k_inputs[i].dev);
        opts->playfiles = 1;
        reset_printw_capture();
        ui_render_input_sources_block(opts, state);
        const int keys_off = k_inputs[i].type == AUDIO_IN_STDIN;
        assert_capture_equals(keys_off ? "| MBE File Input: one call.mbe\n"
                                         "| STDIN Standard Input: - Menu Disabled when using STDIN!\n"
                                       : "| MBE File Input: one call.mbe\n");
        for (int compact = 0; compact < 2; compact++) {
            opts->frontend_terminal_display.terminal_compact = compact;
            render_playback_frame(opts, state, DSD_SYNC_NONE);
            static const char* const k_live[] = {"FRQ:",        "PPM",       "SQL:",       "G:  ",       "Tuner",
                                                 "PWR:",        "RF Level:", "Scan Mode:", "Trunking -", "EDACS -",
                                                 "Const View:", " MHz;",     "851.0125",   "In ["};
            for (size_t k = 0; k < sizeof k_live / sizeof k_live[0]; k++) {
                assert_capture_lacks(k_live[k]);
            }
            if (!keys_off) {
                assert_capture_lacks(k_inputs[i].live);
            }
            assert(strstr(g_label_capture, "Tuner state") == NULL);
            assert(strstr(g_label_capture, "In Level") == NULL);
        }
        opts->frontend_terminal_display.terminal_compact = 0;
        /* The same options without -r: the input's own rows. */
        opts->playfiles = 0;
        render_playback_frame(opts, state, DSD_SYNC_NONE);
        assert_capture_contains(k_inputs[i].live);
        assert_capture_contains("Scan Mode:");
        assert_capture_contains("EDACS -");
        assert(strstr(g_label_capture, "Tuner state") != NULL);
        assert_capture_lacks("MBE File Input");
    }
    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    g_unicode_stub = 1;
}

/* The name itself: none yet, a Windows path, bytes a terminal cannot draw, and one longer than the row, which is cut
   inside the name with the marker and never wraps. */
static void
test_mbe_playback_file_name(void) {
    g_unicode_stub = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->playfiles = 1;
    g_stub_max_x = 80;
    reset_printw_capture();
    ui_render_mbe_file_input_source(opts);
    assert_capture_equals("| MBE File Input: [Waiting]\n");

    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "C:\\calls\\one.imb");
    reset_printw_capture();
    ui_render_mbe_file_input_source(opts);
    assert_capture_equals("| MBE File Input: one.imb\n");

    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "calls/a\x1b[2J\n\xff%s.amb");
    reset_printw_capture();
    ui_render_mbe_file_input_source(opts);
    assert_capture_equals("| MBE File Input: a?[2J??%s.amb\n");

    g_stub_max_x = 40;
    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s",
                 "calls/20240101_120000_Example_TO_1234_FROM_5678.mbe");
    reset_printw_capture();
    ui_render_mbe_file_input_source(opts);
    /* 39 cells: the last column is never written. */
    assert_capture_equals("| MBE File Input: 20240101_120000_Ex...\n");
    g_stub_max_x = 80;
    g_unicode_stub = 1;
    free(opts);
}

/* A P25 Phase 2 recording holds descrambled frames: neither the seed set by hand nor the parameters live descrambling
   lacks is shown for one, and both still are for a live Phase 2 signal. */
static void
test_mbe_playback_hides_the_phase2_seed(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    opts->audio_in_type = AUDIO_IN_PULSE;
    static const char k_bare[] = "| P25p2  - WACN: ----- SYS: --- NAC: ---; RFSS: -- SITE: -- ";
    for (int seeded = 0; seeded < 3; seeded++) {
        state->p2_hardset = seeded != 0 ? 1U : 0U;
        state->p2_wacn = seeded == 0 ? 0ULL : (seeded == 1 ? 0xBEE00ULL : 0xFFFFFULL);
        state->p2_sysid = seeded == 0 ? 0ULL : 0x123ULL;
        state->p2_cc = seeded == 0 ? 0ULL : 0x293ULL;
        opts->playfiles = 1;
        render_playback_frame(opts, state, DSD_SYNC_P25P2_POS);
        assert_capture_contains(k_bare);
        assert_capture_lacks("Parameters");
        assert_capture_lacks("Seed:");
        opts->playfiles = 0;
        render_playback_frame(opts, state, DSD_SYNC_P25P2_POS);
        if (seeded != 1) {
            assert_capture_contains(seeded == 0 ? "Phase 2 Missing Parameters" : "Phase 2 Invalid Parameters");
        }
        if (seeded != 0) {
            assert_capture_contains("Seed: ");
        }
    }
    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* A raw .amb or .imb file names no protocol: the header of the recording played before it goes, and so does that
   recording's P25 error average. Live, a carrier that fades keeps the header. */
static void
test_mbe_playback_raw_file_drops_the_last_header(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    opts->audio_in_type = AUDIO_IN_PULSE;

    static const struct {
        int proto;
        const char* header;
    } k_files[] = {
        {DSD_SYNC_DMR_BS_DATA_POS, "| DMR BS - "},
        {DSD_SYNC_P25P1_POS, "| P25p1  - "},
        {DSD_SYNC_P25P2_POS, "| P25p2  - "},
        {DSD_SYNC_NXDN_POS, "NXDN"},
    };

    g_voice_average_valid = 1;
    for (size_t i = 0; i < sizeof k_files / sizeof k_files[0]; i++) {
        opts->playfiles = 1;
        ncurses_last_synctype = DSD_SYNC_NONE;
        render_playback_frame(opts, state, k_files[i].proto);
        assert_capture_contains(k_files[i].header);
        render_playback_frame(opts, state, DSD_SYNC_NONE);
        assert_capture_lacks(k_files[i].header);
        assert_capture_lacks("Avg errs/frame");
        opts->playfiles = 0;
        render_playback_frame(opts, state, k_files[i].proto);
        render_playback_frame(opts, state, DSD_SYNC_NONE);
        assert_capture_contains(k_files[i].header);
    }
    g_voice_average_valid = 0;
    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/*
 * Issue #621: on audio input with a rigctl peer (-U) the peer demodulates, and the analog width is the passband it is
 * asked for. Each audio input line shows it after the squelch, as app-control's analog width view reads it ("Passband:
 * NFM 12.5 kHz (-B)" while -B stands in for an unset NFM width), and nothing without a peer. The RIG field names the
 * rigctl host, which a menu reconnect of rigctl or of TCP audio can set apart from the TCP audio host.
 */
static void
test_peer_passband_status_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.wav_sample_rate = 48000;
    opts.tcp_portno = 7355;
    opts.input_volume_multiplier = 1;
    DSD_SNPRINTF(opts.tcp_hostname, sizeof(opts.tcp_hostname), "audio.local");
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    opts.rigctlportno = 4532;
    DSD_SNPRINTF(opts.rigctlhostname, sizeof(opts.rigctlhostname), "rig.local");
    opts.setmod_bw = 12500;
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    g_stub_max_x = 200;

    reset_printw_capture();
    g_metrics_calls = 0;
    ui_render_basic_input_sources(&opts, &state);
    /* The passband leads nothing: the squelch reading comes first on the channel row (issue #669). */
    assert_capture_equals("| TCP Signal Input: audio.local:7355; 48 kHz; 1 Ch; IV:  1X; RIG: rig.local:4532;\n"
                          "| SQL: off; Passband: NFM 12.5 kHz (-B);\n");
    assert(strstr(g_printw_capture, "Analog:") == NULL);
    /* The peer's passband needs no stream metrics, and the audio line, drawn every frame, fetches none. */
    assert(g_metrics_calls == 0);
    /* The configured width, then the AM default under AM. */
    opts.analog_nfm_bandwidth_hz = 20000;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" Passband: NFM 20 kHz;");
    opts.analog_nfm_bandwidth_hz = 0;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" Passband: AM 6 kHz (default);");
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    /* -B 0: the peer keeps its own passband. */
    opts.setmod_bw = 0;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" Passband: NFM peer's own;");
    opts.setmod_bw = 12500;

    /* UDP, Pulse, WAV and stdin show it too; UDP names the rig as Pulse and TCP do. */
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.udp_in_portno = 23456;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("| UDP Signal Input: 127.0.0.1:23456;");
    assert_capture_contains(" 48 kHz; 1 Ch; IV:  1X; RIG: rig.local:4532;\n");
    assert_capture_contains(" Passband: NFM 12.5 kHz (-B);");
    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_digi_rate_in = 48000;
    opts.pulse_digi_in_channels = 1;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("RIG: rig.local:4532;");
    assert_capture_contains(" Passband: NFM 12.5 kHz (-B);");
    opts.audio_in_type = AUDIO_IN_WAV;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "capture.wav");
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" SQL: off; Passband: NFM 12.5 kHz (-B);");
    opts.audio_in_type = AUDIO_IN_STDIN;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" SQL: off; Passband: NFM 12.5 kHz (-B);");

    /* No peer: no passband, on any of them. */
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert(strstr(g_printw_capture, "Passband:") == NULL);
    opts.rigctl_sockfd = (dsd_socket_t)5;
    opts.use_rigctl = 0;
    opts.audio_in_type = AUDIO_IN_UDP;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert(strstr(g_printw_capture, "Passband:") == NULL);
    assert(strstr(g_printw_capture, "RIG:") == NULL);
    /* A digital session with a peer shows none either. */
    opts.use_rigctl = 1;
    opts.analog_only = 0;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert(strstr(g_printw_capture, "Passband:") == NULL);
    /* ...unless the passband controls are offered there (an explicit NFM default, issue #621 review): the field then
       reads what the peer is asked for now, FM at -B, never the configured width nothing asks for, as the Qt Passband
       row reads it. */
    opts.analog_nfm_bandwidth_hz = 20000;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" SQL: off; Passband: NFM 12.5 kHz (-B);");
    assert(strstr(g_printw_capture, "20 kHz") == NULL);
    opts.setmod_bw = 0;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains(" Passband: NFM peer's own;");
    opts.setmod_bw = 12500;
    opts.analog_nfm_bandwidth_hz = 0;

    /* A radio input with a live rigctl peer: the peer only follows the frequency, and the field is the channel filter,
       read from the stream's metrics, as without a peer. */
    opts.analog_only = 1;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 48;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    g_stream_active = 1;
    g_channel_bandwidth_hz = 0;
    reset_printw_capture();
    g_metrics_calls = 0;
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 48 kHz;");
    assert_capture_contains(" Analog: NFM 16 kHz (default);");
    assert(strstr(g_printw_capture, "Passband:") == NULL);
    assert(g_metrics_calls > 0);
    g_stream_active = 0;
    g_stub_max_x = 80;
}

static void
test_rtl_and_soapy_input_source_rendering(void) {
    /* The cut goldens name the ASCII marker ("..."): the writer draws "…" only where the terminal takes UTF-8, which
       depends on the platform the test runs on, so they select ASCII. */
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dev_index = 2;
    opts.rtl_gain_value = 21;
    opts.rtl_volume_multiplier = 3;
    opts.rtlsdr_ppm_error = -7;
    g_requested_ppm = opts.rtlsdr_ppm_error;
    /* A stored threshold is a mean power; it reads back as the decibels it was set in. */
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-47.5);
    opts.rtl_dsp_bw_khz = 24;
    opts.rtlsdr_center_freq = 851012500;
    opts.rtl_udp_port = 5555;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    DSD_SNPRINTF(opts.rtl_udp_bindaddr, sizeof(opts.rtl_udp_bindaddr), "127.0.0.1");
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    /* Issue #669: the receiver's readings at fixed widths on the source row, the tuned frequency last; the squelch on
       the channel row below; Auto PPM and the External RTL Tuning endpoint on rows of their own. */
    assert_capture_equals("| RTL: 2; G:  21dB; PPM:   -7; Mon: 3X; DSP-BW: 24 kHz; FRQ:  851.012500 MHz;\n"
                          "| SQL: -47.5 dB;\n"
                          "| Auto PPM: Off\n"
                          "| External RTL Tuning on UDP: 127.0.0.1:5555\n");

    /* An RTL-SDR chosen by USB serial names its serial (the index it resolved to can change between boots) on a row of
       its own, as an Airspy does: at 80 columns the readings keep their room and the frequency stays on the row. */
    DSD_SNPRINTF(opts.rtl_dev_serial, sizeof(opts.rtl_dev_serial), "%s", "00000001");
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_starts_with("| RTL: SN 00000001;\n"
                               "| G:  21dB; PPM:   -7; Mon: 3X; DSP-BW: 24 kHz; FRQ:  851.012500 MHz;\n");
    opts.rtl_dev_serial[0] = '\0';

    /* Issue #575: an I/Q replay's recorded RETUNEs leave rtlsdr_center_freq on the capture's opening centre; the field
     * reads the centre the samples being decoded were captured on, and the tuned centre again once there is none. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "iqreplay:capture.iq.json");
    opts.iq_replay_center_freq = 851500000U;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" FRQ:  851.500000 MHz;");
    opts.iq_replay_center_freq = 0U;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" FRQ:  851.012500 MHz;");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");

    /* Squelch off is the default every documented example uses. Printed as a
     * number it read as a threshold that had been applied. */
    opts.rtl_squelch_level = 0.0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" SQL: off;");

    /* Issue #521: while a scan row overrides the squelch, the line leads with the threshold in
     * force and names the configured default beside it -- the text every frontend shows.
     * The stubs hand these back by pointer, so they need static storage. */
    static dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof(row));
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -60;
    static dsd_scan_settings configured;
    DSD_MEMSET(&configured, 0, sizeof(configured));
    configured.rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    g_scan_row_options = &row;
    g_scan_configured = &configured;
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" SQL: -60.0 dB (row; default -80.0 dB);");
    row.squelch_db = 0;
    opts.rtl_squelch_level = 0.0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" SQL: off (row; default -80.0 dB);");
    /* A row that inherits shows the one value, as before. */
    row.present = DSD_SCAN_OPT_MAX_VISIT;
    opts.rtl_squelch_level = configured.rtl_squelch_level;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" SQL: -80.0 dB;");

    /* The M17 VOX field on a non-RTL input reads the same threshold, so it reads the same way:
     * the measured power, then the shared readout with the row note. */
    static dsd_opts vox_opts;
    static dsd_state vox_state;
    DSD_MEMSET(&vox_opts, 0, sizeof(vox_opts));
    DSD_MEMSET(&vox_state, 0, sizeof(vox_state));
    vox_opts.m17encoder = 1;
    vox_opts.audio_in_type = AUDIO_IN_PULSE;
    vox_opts.rtl_pwr = dsd_squelch_level_from_sql(-70.0);
    vox_state.m17_vox = 1;
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -60;
    vox_opts.rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    reset_printw_capture();
    ui_render_m17_encoder_status(&vox_opts, &vox_state);
    /* At 80 columns the live reading stays and the gain setting is what the cut takes (issue #669). */
    assert_capture_equals("| M17 Encoder: Vox Mode; SQL:  -70.0 : -60.0 dB (row; default -80.0 dB);...\n");
    g_scan_row_options = NULL;
    g_scan_configured = NULL;
    vox_opts.rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    g_stub_max_x = 200;
    reset_printw_capture();
    ui_render_m17_encoder_status(&vox_opts, &vox_state);
    assert_capture_equals("| M17 Encoder: Vox Mode; SQL:  -70.0 : -80.0 dB; Input Gain (/|*): Auto   F: |  |  |  |\n");
    /* A fixed analog gain keeps its fraction, as the menu label shows it, in the room auto takes (issue #518). */
    const int vox_filter_col = capture_column_of(" F:");
    vox_opts.audio_gainA = 37.25f;
    reset_printw_capture();
    ui_render_m17_encoder_status(&vox_opts, &vox_state);
    assert_capture_contains(" Input Gain (/|*): 37.25% F:");
    assert(capture_column_of(" F:") == vox_filter_col);
    vox_opts.audio_gainA = 100.0f;
    reset_printw_capture();
    ui_render_m17_encoder_status(&vox_opts, &vox_state);
    assert_capture_contains(" Input Gain (/|*):   100% F:");
    assert(capture_column_of(" F:") == vox_filter_col);
    vox_opts.audio_gainA = 0.0f;
    g_stub_max_x = 80;

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_gain_value = 0;
    opts.rtl_dsp_bw_khz = 12;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "soapy:driver=rtlsdr");
    /* A SoapySDR centre above 2^31 Hz prints as itself, not as a negative number. */
    opts.rtlsdr_center_freq = 2400000000U;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    /* The device arguments, free-form configuration, go last; AGC takes the room a gain does. At 80 columns the cut
       takes the arguments and keeps the frequency, with the short `Soapy` lead (issue #670). */
    assert_capture_contains("| Soapy; G:   AGC; PPM:   -7; Mon: 0X; DSP-BW: 12 kHz; FRQ: 2400.000000 MHz;...\n");
    g_stub_max_x = 200;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(
        "| Soapy; G:   AGC; PPM:   -7; Mon: 0X; DSP-BW: 12 kHz; FRQ: 2400.000000 MHz; Args: driver=rtlsdr;\n");
    /* The arguments keep their column across a retune: the frequency takes eleven places whatever its digits, and
       none (0) is a dash in the same room. */
    const int args_col = capture_column_of(" Args:");
    const uint32_t retunes[] = {95000000U, 462012500U, 0U, 4294967295U};
    for (size_t i = 0; i < sizeof retunes / sizeof retunes[0]; i++) {
        opts.rtlsdr_center_freq = retunes[i];
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert(capture_column_of(" Args:") == args_col);
    }
    assert_capture_contains(" FRQ: 4294.967295 MHz; Args:");
    opts.rtlsdr_center_freq = 0U;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 12 kHz; FRQ:           - MHz; Args: driver=rtlsdr;\n");
    opts.rtlsdr_center_freq = 95000000U;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" FRQ:   95.000000 MHz; Args:");
    opts.rtlsdr_center_freq = 2400000000U;
    g_stub_max_x = 80;

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "soapy");
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    /* A bare soapy input fits at 80 columns, the frequency last. */
    assert_capture_starts_with("| Soapy; G:   AGC; PPM:   -7; Mon: 0X; DSP-BW: 12 kHz; FRQ: 2400.000000 MHz;\n");
    g_unicode_stub = 1;
}

/*
 * Issue #525: beside the DSP rate, the status line names the analog channel width in force -- the front end's while a
 * running stream runs the monitor, else the configured one -- and says when the DSP rate rather than the filter bounds
 * it, or that it is the default. App-control's analog width view decides and spells it for the Qt Radio sheet too, and
 * runs here for real. The front end's width is kept apart from the configured one, so each case shows which of the two
 * the line took.
 */
static void
test_analog_channel_status_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 48;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    g_stream_active = 1;

    /* Digital: no analog field. */
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert(strstr(g_printw_capture, "Analog:") == NULL);

    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    /* No published width yet: the configured one, the default here, marked as such. */
    g_channel_bandwidth_hz = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 48 kHz;");
    assert_capture_contains(" Analog: NFM 16 kHz (default);");

    opts.analog_nfm_bandwidth_hz = 12500;
    g_channel_bandwidth_hz = 20000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: NFM 20 kHz;");

    /* A stopped stream: the mirror still holds the last session's width, which is not this one's. */
    g_stream_active = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: NFM 12.5 kHz;");
    g_stream_active = 1;

    /* A typed digital scan row on the analog session: the configured preset stays analog, and the row filters with its
       own profile, so the line shows the configured width the row's leave returns to. */
    static dsd_scan_settings configured;
    DSD_MEMSET(&configured, 0, sizeof(configured));
    configured.analog_only = 1;
    configured.analog_demod = DSD_ANALOG_DEMOD_FM;
    configured.analog_nfm_bandwidth_hz = 12500;
    g_scan_configured = &configured;
    opts.analog_only = 0;
    opts.frame_dmr = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: NFM 12.5 kHz;");
    /* ...and with the unset default at a 12 kHz DSP rate, what that leave returns to: the rate itself, DSP-limited,
       not the 16 kHz the rate cannot filter. The row's front end reports its own channel meanwhile. */
    configured.analog_nfm_bandwidth_hz = 0;
    opts.analog_nfm_bandwidth_hz = 0;
    opts.rtl_dsp_bw_khz = 12;
    g_demod_rate_hz = 12000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 12 kHz;");
    assert_capture_contains(" Analog: NFM 12 kHz (DSP-limited);");
    opts.rtl_dsp_bw_khz = 48;
    g_demod_rate_hz = 0;

    /* Issue #526: an nfm row with its own width, on a digital session too. The row's width is in force, and the line
       names the configured width the row's leave returns to, whatever dsd_opts reads under the row. */
    configured.analog_only = 0;
    configured.analog_nfm_bandwidth_hz = 20000;
    static dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof(row));
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    g_scan_row_options = &row;
    g_scan_mode_active = DSD_SCAN_MODE_NFM;
    opts.frame_dmr = 0;
    opts.analog_only = 1;
    opts.analog_nfm_bandwidth_hz = 12500;
    g_channel_bandwidth_hz = 12500;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: NFM 12.5 kHz (row; default 20 kHz);");
    /* ...and an nfm row without one shows the configured width it runs. */
    g_scan_row_options = NULL;
    opts.analog_nfm_bandwidth_hz = 20000;
    g_channel_bandwidth_hz = 20000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: NFM 20 kHz;");
    assert(strstr(g_printw_capture, "(row") == NULL);
    g_scan_mode_active = DSD_SCAN_MODE_INHERIT;
    g_channel_bandwidth_hz = 20000;
    opts.analog_nfm_bandwidth_hz = 12500;
    g_scan_configured = NULL;

    /* The default below a 20 kHz DSP rate runs no channel filter: the 12 kHz rate itself bounds the channel. */
    opts.analog_nfm_bandwidth_hz = 0;
    opts.rtl_dsp_bw_khz = 12;
    g_channel_bandwidth_hz = 12000;
    g_channel_bandwidth_dsp_limited = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 12 kHz;");
    assert_capture_contains(" Analog: NFM 12 kHz (DSP-limited);");
    /* ...and with the stream stopped (an rtl_tcp disconnect, a failed restart), from the options alone: the 12 kHz DSP
       bandwidth is the rate the next start runs the default at, so the line reads what that start publishes, not the
       default's 16 kHz. */
    g_stream_active = 0;
    g_channel_bandwidth_hz = 0;
    g_channel_bandwidth_dsp_limited = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 12 kHz;");
    assert_capture_contains(" Analog: NFM 12 kHz (DSP-limited);");
    g_stream_active = 1;

    /* The M17 encoder shares the monitor output without being the analog receiver. */
    opts.m17encoder = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert(strstr(g_printw_capture, "Analog:") == NULL);

    g_channel_bandwidth_hz = 0;
    g_channel_bandwidth_dsp_limited = 0;
    g_stream_active = 0;
}

/* Issue #669: the receiver rows. An Airspy names itself on a bordered row of its own (B1); every reading on the source
   row keeps one width, so the fields after it hold their columns; a gain past its field saturates instead of widening
   it, and a replay's gain near INT_MAX rounds without overflow (B7). */
static void
test_receiver_rows_fixed_width(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_volume_multiplier = 2;
    opts.rtl_dsp_bw_khz = 48;
    opts.rtlsdr_center_freq = 146520000;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "airspy:0123456789abcdef");
    DSD_SNPRINTF(opts.airspy_info.serial, sizeof(opts.airspy_info.serial), "0123456789abcdef");
    opts.airspy_info.sample_rate = 3000000U;
    opts.rtl_gain_value = 21;
    g_requested_ppm = 0;
    g_stub_max_x = 200;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_starts_with("| Airspy: 0123456789abcdef; 3000000 samples/s;\n"
                               "| G:  21dB; PPM:    0; Mon: 2X; DSP-BW: 48 kHz; FRQ:  146.520000 MHz;\n"
                               "| SQL: off;");

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    opts.rtl_dev_index = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_starts_with("| RTL: 0; G:  21dB; PPM:    0; Mon: 2X; DSP-BW: 48 kHz; FRQ:  146.520000 MHz;\n");
    const int mon_col = capture_column_of(" Mon:");
    const int frq_col = capture_column_of(" FRQ:");
    /* PPM across its live range and past it (an I/Q replay's int32): Mon and FRQ hold. */
    const int ppms[] = {0, 5, -5, 99, -99, 200, -200, 1000, -1000, INT_MAX, INT_MIN};
    for (size_t i = 0; i < sizeof ppms / sizeof ppms[0]; i++) {
        g_requested_ppm = ppms[i];
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert(capture_column_of(" Mon:") == mon_col);
    }
    assert_capture_contains(" PPM: <-99;");
    g_requested_ppm = 0;
    /* The requested gain, AGC in the same room, and the DSP width from 4 to 72 kHz. */
    const int gains[] = {0, 1, 9, 10, 49};
    for (size_t i = 0; i < sizeof gains / sizeof gains[0]; i++) {
        opts.rtl_gain_value = gains[i];
        opts.rtl_dsp_bw_khz = (i % 2U) ? 4 : 72;
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert(capture_column_of(" Mon:") == mon_col);
        assert(capture_column_of(" FRQ:") == frq_col);
    }
    opts.rtl_gain_value = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" G:   AGC;");

#ifdef USE_RADIO
    /* The gain the front end applied: tenths rounded half away from zero, negative gains (E4K -1.0 dB, FC0012 -9.9 dB)
       included, and an absurd replay value saturated rather than overflowed or widened. */
    g_tuner_gain_valid = 1;
    const int tenths[] = {496, 495, 494, -10, -99, -95, -94, 0, INT_MAX, INT_MIN, INT_MAX - 4};
    const char* const want[] = {" G:  50dB;", " G:  50dB;", " G:  49dB;", " G:  -1dB;", " G: -10dB;", " G: -10dB;",
                                " G:  -9dB;", " G:   0dB;", " G: >99dB;", " G: <-9dB;", " G: >99dB;"};
    for (size_t i = 0; i < sizeof tenths / sizeof tenths[0]; i++) {
        g_tuner_gain_tenth_db = tenths[i];
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert_capture_contains(want[i]);
        assert(capture_column_of(" PPM:") == capture_column_of(" G:") + 10);
    }
    g_tuner_gain_is_auto = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" G:   AGC;");
    g_tuner_gain_valid = 0;
    g_tuner_gain_is_auto = 0;
    g_tuner_gain_tenth_db = 0;
#endif
    g_stub_max_x = 80;
}

/* Issue #743 (B5): rtl_tcp, an I/Q replay and an I/Q stream name themselves on a row of their own, as an Airspy does,
   where every radio input once read "| RTL: N;" with an RTL-SDR's gain and PPM. A replay and a stream show no gain,
   PPM, Auto PPM or External RTL Tuning row: their capture or sending program set those. The stream's row is its
   endpoint, its samples and where it stands, last. At 80 columns both rows fit whole, the tuned frequency included;
   a host too long for the row is cut (its port kept), so the samples and the state stay. */
static void
test_radio_input_identity_rows(void) {
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_volume_multiplier = 2;
    opts.rtl_dsp_bw_khz = 48;
    opts.rtlsdr_center_freq = 851012500;
    opts.rtl_gain_value = 21;
    opts.rtl_udp_port = 5555;
    DSD_SNPRINTF(opts.rtl_udp_bindaddr, sizeof(opts.rtl_udp_bindaddr), "127.0.0.1");
    g_requested_ppm = 0;
    g_stub_max_x = 80;

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtltcp:radio.example:1234");
    DSD_SNPRINTF(opts.rtltcp_hostname, sizeof(opts.rtltcp_hostname), "radio.example");
    opts.rtltcp_portno = 1234;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| rtl_tcp: radio.example:1234;\n"
                          "| G:  21dB; PPM:    0; Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                          "| SQL: off;\n"
                          "| Auto PPM: Off\n"
                          "| External RTL Tuning on UDP: 127.0.0.1:5555\n");

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "iqreplay:/data/captures/capture.iq.json");
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| I/Q replay: capture.iq.json;\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                          "| SQL: off;\n");

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "iqtcp:127.0.0.1:1234:240000:cs16:851012500");
    static const char* const k_tcp_states[] = {"connecting",       "reconnecting", "connected",
                                               "waiting for data", "no input",     "stopped"};
    for (size_t i = 0; i < sizeof k_tcp_states / sizeof k_tcp_states[0]; i++) {
        g_iq_stream_state = k_tcp_states[i];
        char want[256];
        DSD_SNPRINTF(want, sizeof want,
                     "| I/Q stream: 127.0.0.1:1234; cs16, 240 kHz; %s\n"
                     "| Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                     "| SQL: off;\n",
                     k_tcp_states[i]);
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert_capture_equals(want);
    }

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "iqudp:0.0.0.0:7355:48000:cu8");
    opts.rtlsdr_center_freq = 0;
    g_iq_stream_state = "receiving";
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| I/Q stream: UDP :7355; cu8, 48 kHz; receiving\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:           - MHz;\n"
                          "| SQL: off;\n");

    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev),
                 "iqtcp:a-sending-program-host-with-a-long-name.example.internal:1234:240000:cs16");
    g_iq_stream_state = "waiting for data";
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| I/Q stream: a-sending-program-host-w...:1234; cs16, 240 kHz; waiting for data\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:           - MHz;\n"
                          "| SQL: off;\n");
    g_iq_stream_state = "connected";

    /* Issue #947: a receiver's IF audio input names its sound card, the IF it reads and where it stands, last; one that
       fell back to mono reads "mono" for the channel; a long device name is cut so the state stays on the row. */
    dsd_real_if_settings_default(&opts.real_if);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "ifaudio:851012500:Receiver");
    opts.rtlsdr_center_freq = 851012500U;
    static const char* const k_if_states[] = {"opening", "receiving", "no input", "reopening", "stopped"};
    for (size_t i = 0; i < sizeof k_if_states / sizeof k_if_states[0]; i++) {
        g_if_audio_state = k_if_states[i];
        char want[256];
        DSD_SNPRINTF(want, sizeof want,
                     "| IF audio: Receiver; 12 kHz IF, 48 kHz, mix; %s\n"
                     "| Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                     "| SQL: off;\n",
                     k_if_states[i]);
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert_capture_equals(want);
    }
    opts.real_if.inverted = 1U;
    opts.real_if.lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    g_if_audio_state = "receiving";
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| IF audio: Receiver; 12 kHz IF inverted, 48 kHz, right; receiving\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                          "| SQL: off;\n");
    g_if_audio_channels = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| IF audio: Receiver; 12 kHz IF inverted, 48 kHz, mono; receiving\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:  851.012500 MHz;\n"
                          "| SQL: off;\n");
    g_if_audio_channels = 2;
    dsd_real_if_settings_default(&opts.real_if);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev),
                 "ifaudio::alsa_input.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo");
    opts.rtlsdr_center_freq = 0;
    g_if_audio_state = "no input";
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| IF audio: alsa_input.usb-Burr-Brown_from...; 12 kHz IF, 48 kHz, mix; no input\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:           - MHz;\n"
                          "| SQL: off;\n");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "ifaudio");
    g_if_audio_state = "receiving";
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_equals("| IF audio: default input; 12 kHz IF, 48 kHz, mix; receiving\n"
                          "| Mon: 2X; DSP-BW: 48 kHz; FRQ:           - MHz;\n"
                          "| SQL: off;\n");
    /* Measured in cells, not bytes: a name of 30 two-byte characters (60 bytes) takes 30 cells and fits whole, each
       drawn as this ASCII capture draws a character it cannot ('?'), never cut inside one. */
    {
        char wide[128] = "ifaudio::";
        for (int i = 0; i < 30; i++) {
            DSD_SNPRINTF(wide + strlen(wide), sizeof wide - strlen(wide), "%s", "\xc3\xa9");
        }
        DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", wide);
        reset_printw_capture();
        ui_render_rtl_input_source(&opts, &state);
        assert_capture_equals("| IF audio: ??????????????????????????????; 12 kHz IF, 48 kHz, mix; receiving\n"
                              "| Mon: 2X; DSP-BW: 48 kHz; FRQ:           - MHz;\n"
                              "| SQL: off;\n");
    }
}

/* Issue #669: the input level row keeps its columns while the status word and the readings change, and a reading that
   rounds to zero has no sign. */
static void
test_input_level_row_fixed_width(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    static dsd_state state;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    state.input_level.source = DSD_INPUT_LEVEL_SOURCE_PCM;
    state.input_level.sample_count = 100U;
    state.input_level.status = DSD_INPUT_LEVEL_OK;
    state.input_level.rms_dbfs = -23.44;
    state.input_level.peak_dbfs = -0.04;
    state.input_level.clip_pct = 0.0;
    g_stub_max_x = 200;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| Input Level: OK      rms  -23.4 dBFS peak    0.0 dBFS clip   0.0%\n");
    /* Issue #936: options of the next input (its PCM stream generation moved) with the old input's level: no row. */
    opts->pcm_input_generation = 1U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("");
    opts->pcm_input_generation = 0U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    const int rms_col = capture_column_of(" rms");
    const int peak_col = capture_column_of(" peak");
    const int clip_col = capture_column_of(" clip");
    const dsd_input_level_status statuses[] = {DSD_INPUT_LEVEL_LOW, DSD_INPUT_LEVEL_HOT, DSD_INPUT_LEVEL_CLIPPING,
                                               DSD_INPUT_LEVEL_UNKNOWN, DSD_INPUT_LEVEL_OK};
    const double levels[] = {-120.0, -0.0, -9.95, -100.0, -5.0};
    for (size_t i = 0; i < sizeof statuses / sizeof statuses[0]; i++) {
        state.input_level.status = statuses[i];
        state.input_level.rms_dbfs = levels[i];
        state.input_level.peak_dbfs = levels[(i + 1U) % 5U];
        state.input_level.clip_pct = (i == 2U) ? 100.0 : 1.25;
        reset_printw_capture();
        ui_render_input_level_status(opts, &state);
        assert(capture_column_of(" rms") == rms_col);
        assert(capture_column_of(" peak") == peak_col);
        assert(capture_column_of(" clip") == clip_col);
        assert(strstr(g_printw_capture, "-0.0") == NULL);
    }
    /* A radio input's row is the level app-control presents, not the decoder's copy. */
    opts->audio_in_type = AUDIO_IN_RTL;
    g_presented_level_result = 1;
    DSD_MEMSET(&g_presented_level, 0, sizeof(g_presented_level));
    g_presented_level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    g_presented_level.sample_count = 16384U;
    g_presented_level.status = DSD_INPUT_LEVEL_CLIPPING;
    g_presented_level.rms_dbfs = -3.0;
    g_presented_level.peak_dbfs = 0.0;
    g_presented_level.clip_pct = 100.0;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: CLIP    rms   -3.0 dBFS peak    0.0 dBFS clip 100.0% advice(replay=0)\n");
    /* B8: a replay's row asks for a replay's advice, never the tuner's: the reading's own flag says so (issue #936). */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/tmp/capture.iq.json");
    g_presented_level.replay = 1U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: CLIP    rms   -3.0 dBFS peak    0.0 dBFS clip 100.0% advice(replay=1)\n");
    /* A live receiver's reading under options that still say replay (a redraw across a switch) asks for the tuner's. */
    g_presented_level.replay = 0U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: CLIP    rms   -3.0 dBFS peak    0.0 dBFS clip 100.0% advice(replay=0)\n");
    opts->audio_in_dev[0] = '\0';
    /* Issue #963: a reading the digital AGC set has no advice: the row shows the status and the readings, in the CLIP
       row's columns, and stops there. Without the flag the same reading has its advice. */
    g_presented_level.status = DSD_INPUT_LEVEL_HOT;
    g_presented_level.rms_dbfs = -11.7;
    g_presented_level.peak_dbfs = -0.5;
    g_presented_level.clip_pct = 0.0;
    g_presented_level.digital_agc = 1U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: HOT     rms  -11.7 dBFS peak   -0.5 dBFS clip   0.0%\n");
    g_presented_level.status = DSD_INPUT_LEVEL_CLIPPING;
    g_presented_level.peak_dbfs = 0.0;
    g_presented_level.clip_pct = 0.3;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: CLIP    rms  -11.7 dBFS peak    0.0 dBFS clip   0.3%\n");
    g_presented_level.digital_agc = 0U;
    reset_printw_capture();
    ui_render_input_level_status(opts, &state);
    assert_capture_equals("| RF Level: CLIP    rms  -11.7 dBFS peak    0.0 dBFS clip   0.3% advice(replay=0)\n");
    g_presented_level_result = 0;
    g_stub_max_x = 80;
    free(opts);
}

/* Issue B6: a receiver that stops delivering samples (a stalled USB dongle, an rtl_tcp server gone quiet) reads
   "No input", with no readings, rather than its last level forever; so does one that has delivered none yet. */
static void
test_input_level_row_no_input(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->input_warn_db = -40.0;
    /* The decoder's last copy, from before the receiver stopped. */
    state->input_level.source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    state->input_level.sample_count = 16384U;
    state->input_level.status = DSD_INPUT_LEVEL_OK;
    state->input_level.rms_dbfs = -29.0;
    state->input_level.peak_dbfs = -10.0;
    g_stub_max_x = 200;

    g_presented_level_result = 0;
    g_presented_level_calls = 0;
    reset_printw_capture();
    ui_render_input_level_status(opts, state);
    assert_capture_equals("| RF Level: No input\n");
    assert(g_presented_level_calls == 1);

    /* Never received: no decoder copy either. */
    DSD_MEMSET(&state->input_level, 0, sizeof(state->input_level));
    reset_printw_capture();
    ui_render_input_level_status(opts, state);
    assert_capture_equals("| RF Level: No input\n");

    /* A PCM input keeps the decoder's level, which it measures as it reads, and asks app-control for none. */
    opts->audio_in_type = AUDIO_IN_PULSE;
    g_presented_level_calls = 0;
    reset_printw_capture();
    ui_render_input_level_status(opts, state);
    assert_capture_equals("");
    assert(g_presented_level_calls == 0);
    g_stub_max_x = 80;
    free(state);
    free(opts);
}

/* Issue #669: the output rows keep their columns while a gain moves from 99 % to 100 %, and when the analog gain
   switches between auto and manual. The UDP analog output and the M17 UDP input appear only while their sockets are
   open: invalid is DSD_INVALID_SOCKET, and 0 is a valid descriptor (B8). */
static void
test_output_rows_fixed_width(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    g_stub_max_x = 200;
    opts.audio_out_type = 0;
    opts.pulse_digi_rate_out = 8000;
    opts.pulse_digi_out_channels = 2;
    /* Issue #518: the applied gain in dB per channel under auto, the -g multiplier under a fixed gain, each form in the
       room the widest auto form takes, so the flags after it keep their column. */
    state.aout_gain = 4.5f;
    state.aout_gainR = -12.04f;
    opts.use_hpf_d = 1;
    reset_printw_capture();
    ui_render_pulse_digital_output(&opts, &state);
    assert_capture_equals("| Pulse Digital Output: 8 kHz; 2 Ch; G: Auto (+4.5 / -12.0 dB) (+|-)  HPF\n");
    const int flag_col = capture_column_of(" HPF");
    state.aout_gain = 18.0f;
    state.aout_gainR = 0.0f;
    reset_printw_capture();
    ui_render_pulse_digital_output(&opts, &state);
    assert_capture_contains(" G: Auto (+18.0 / +0.0 dB) (+|-)  HPF\n");
    assert(capture_column_of(" HPF") == flag_col);
    opts.audio_gain = 2.5f;
    reset_printw_capture();
    ui_render_pulse_digital_output(&opts, &state);
    assert_capture_contains(" G: x2.5 (+|-) Manual");
    assert(capture_column_of(" HPF") == flag_col);
    opts.pulse_digi_out_channels = 1;
    opts.audio_gain = 0.0f;
    state.aout_gain = -0.04f;
    reset_printw_capture();
    ui_render_pulse_digital_output(&opts, &state);
    assert_capture_equals("| Pulse Digital Output: 8 kHz; 1 Ch; G: Auto (+0.0 dB) (+|-)  HPF\n");
    const int mono_col = capture_column_of(" HPF");
    opts.audio_gain = 0.001f;
    reset_printw_capture();
    ui_render_pulse_digital_output(&opts, &state);
    assert_capture_equals("| Pulse Digital Output: 8 kHz; 1 Ch; G: x0.001 (+|-) Manual   HPF\n");
    assert(capture_column_of(" HPF") == mono_col);
    opts.audio_gain = 0.0f;
    opts.use_hpf_d = 0;
    opts.pulse_digi_out_channels = 2;
    state.aout_gain = 18.0f;

    opts.frame_provoice = 1;
    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_raw_rate_out = 48000;
    opts.pulse_raw_out_channels = 1;
    opts.audio_gainA = 0.0f;
    state.aout_gainA = -0.04f;
    opts.rtl_pwr = dsd_squelch_level_from_sql(-70.0);
    reset_printw_capture();
    ui_render_pulse_analog_output(&opts, &state);
    assert_capture_equals(
        "| Pulse Analog Output: 48 kHz; 1 Ch; G: Auto ( +0.0 dB) (/|*) PWR:  -70.0 dB; F: |  |  |  |\n");
    const int pwr_col = capture_column_of(" PWR:");
    opts.audio_gainA = 100.0f;
    reset_printw_capture();
    ui_render_pulse_analog_output(&opts, &state);
    assert_capture_contains(" G: 100% (/|*) Manual     PWR:");
    assert(capture_column_of(" PWR:") == pwr_col);
    /* A fraction shows as the menu label shows it, not rounded to a whole percent (issue #518). */
    opts.audio_gainA = 37.5f;
    reset_printw_capture();
    ui_render_pulse_analog_output(&opts, &state);
    assert_capture_contains(" G: 37.5% (/|*) Manual    PWR:");
    assert(capture_column_of(" PWR:") == pwr_col);
    opts.audio_gainA = 0.0f;
    state.aout_gainA = 18.0f;
    reset_printw_capture();
    ui_render_pulse_analog_output(&opts, &state);
    assert(capture_column_of(" PWR:") == pwr_col);
    opts.frame_provoice = 0;

    opts.audio_out_type = 8;
    opts.udp_portno = 23456;
    DSD_SNPRINTF(opts.udp_hostname, sizeof(opts.udp_hostname), "127.0.0.1");
    opts.udp_sockfdA = DSD_INVALID_SOCKET;
    reset_printw_capture();
    ui_render_udp_output(&opts, &state);
    assert_capture_contains("| UDP Digital Output: 127.0.0.1:23456; 8 kHz 2 Ch; G: Auto (+18.0 / +0.0 dB) (+|-)\n");
    assert(strstr(g_printw_capture, "UDP Analog Output") == NULL);
    opts.udp_sockfdA = (dsd_socket_t)0;
    reset_printw_capture();
    ui_render_udp_output(&opts, &state);
    assert_capture_contains("| UDP Analog Output: 127.0.0.1:23458; 48 kHz 1 Ch; G: Auto (+18.0 dB) (/|*) PWR:");

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.m17decoderip = 1;
    opts.m17_portno = 17000;
    DSD_SNPRINTF(opts.m17_hostname, sizeof(opts.m17_hostname), "127.0.0.1");
    opts.m17_ip_rx_sock = DSD_INVALID_SOCKET;
    opts.audio_in_type = AUDIO_IN_NULL;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert(strstr(g_printw_capture, "M17 UDP IP Frame Input") == NULL);
    /* Issue #1023: the UDP audio output's socket is not the receiver's. */
    opts.udp_sockfd = (dsd_socket_t)0;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert(strstr(g_printw_capture, "M17 UDP IP Frame Input") == NULL);
    opts.m17_ip_rx_sock = (dsd_socket_t)0;
    reset_printw_capture();
    ui_render_basic_input_sources(&opts, &state);
    assert_capture_contains("| M17 UDP IP Frame Input: 127.0.0.1:17000 \n");
    g_stub_max_x = 80;
}

static void
test_rtl_auto_ppm_status_rendering(void) {
    reset_printw_capture();
    ui_print_rtl_auto_ppm_status_values(0, 0, 0, -100.0, 0.0, 0);
    assert_capture_contains("| Auto PPM: Off");

    reset_printw_capture();
    ui_print_rtl_auto_ppm_status_values(1, 0, 0, 18.2, -122.5, 1);
    assert_capture_contains("| Auto PPM: On; SNR:   18.2 dB; df:   -122.5 Hz; step: +1;");

    reset_printw_capture();
    ui_print_rtl_auto_ppm_status_values(1, 0, 0, 20.0, 0.0, 0);
    assert_capture_contains("| Auto PPM: On; SNR:   20.0 dB; df:     +0.0 Hz; step: hold;");

    /* Issue #669: the step word keeps its column from the -100.0 placeholder to a reading and across offsets, an offset
       that rounds to zero reads +0.0, and one past the field saturates instead of widening it. */
    reset_printw_capture();
    ui_print_rtl_auto_ppm_status_values(1, 0, 0, -100.0, -0.04, 0);
    assert_capture_contains("| Auto PPM: On; SNR: -100.0 dB; df:     +0.0 Hz; step: hold;");
    const int step_col = capture_column_of(" step:");
    const double offsets[] = {-0.04, 3.5, -122.5, 11459.2, -11459.2, 250000.0};
    for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; i++) {
        reset_printw_capture();
        ui_print_rtl_auto_ppm_status_values(1, 0, 0, (i % 2U) ? 7.5 : -100.0, offsets[i], (int)(i % 3U) - 1);
        assert(capture_column_of(" step:") == step_col);
    }
    assert_capture_contains(" df: >+9999.9 Hz;");

    reset_printw_capture();
    ui_print_rtl_auto_ppm_status_values(1, 1, -12, 25.0, 10.0, -1);
    assert_capture_contains("| Auto PPM: Locked (PPM:  -12)");
}

/* Issue #524: under the AM preset the field names AM and the width in force, as app-control's analog width view spells
 * it for NFM: the configured width while no width is published (the 6 kHz default marked as such), the front end's
 * while a running stream runs the monitor. AM's unset default is never DSP-limited: a rate that cannot filter it is
 * refused rather than run without the filter, so a 12 kHz DSP bandwidth, which filters it, still reads 6 kHz. */
static void
test_am_channel_field_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 48;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    g_stream_active = 1;
    g_channel_bandwidth_hz = 0;

    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 48 kHz;");
    assert_capture_contains(" Analog: AM 6 kHz (default);");

    opts.analog_am_bandwidth_hz = 8333;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: AM 8.333 kHz;");

    /* The running monitor's own width wins over the configured one, once it is an AM width. An FM width still
       published (a switch to AM not landed yet) belongs to another channel, so the configured width stays. */
    g_channel_bandwidth_hz = 10000;
    g_channel_analog_kind = DSD_ANALOG_DEMOD_FM;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: AM 8.333 kHz;");
    g_channel_analog_kind = DSD_ANALOG_DEMOD_AM;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: AM 10 kHz;");
    g_channel_analog_kind = DSD_ANALOG_DEMOD_FM;

    /* Stopped, at a 12 kHz DSP bandwidth: the default AM channel fits that rate, so it is not DSP-limited. */
    g_stream_active = 0;
    g_channel_bandwidth_hz = 0;
    opts.analog_am_bandwidth_hz = 0;
    opts.rtl_dsp_bw_khz = 12;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" DSP-BW: 12 kHz;");
    assert_capture_contains(" Analog: AM 6 kHz (default);");

    /* Issue #526: an am row with its own width, on a digital session. The row's width is in force, and the line names
       the configured AM width -- the 6 kHz default here -- that the row's leave returns to, as for an nfm row. */
    static dsd_scan_settings configured;
    DSD_MEMSET(&configured, 0, sizeof(configured));
    configured.analog_nfm_bandwidth_hz = 12500;
    g_scan_configured = &configured;
    static dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof(row));
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 8333;
    row.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
    g_scan_row_options = &row;
    g_scan_mode_active = DSD_SCAN_MODE_AM;
    g_stream_active = 1;
    opts.rtl_dsp_bw_khz = 48;
    opts.analog_am_bandwidth_hz = 8333;
    g_channel_bandwidth_hz = 8333;
    g_channel_analog_kind = DSD_ANALOG_DEMOD_AM;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: AM 8.333 kHz (row; default 6 kHz);");
    /* An NFM row width is not an AM one: it overrides nothing on the AM monitor. */
    row.channel_bw_kind = DSD_ANALOG_DEMOD_FM;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert(strstr(g_printw_capture, "(row") == NULL);
    /* ...and an am row without one shows the configured width it runs. */
    g_scan_row_options = NULL;
    opts.analog_am_bandwidth_hz = 0;
    g_channel_bandwidth_hz = 6000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(" Analog: AM 6 kHz");
    assert(strstr(g_printw_capture, "(row") == NULL);
    g_scan_mode_active = DSD_SCAN_MODE_INHERIT;
    g_scan_configured = NULL;
    g_channel_analog_kind = DSD_ANALOG_DEMOD_FM;

    g_stream_active = 0;
    g_channel_bandwidth_hz = 0;
}

static void
test_demod_symbol_rate_helpers(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    assert(ui_demod_symbol_rate_hz(NULL, NULL) == 48000);

    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    state.samplesPerSymbol = 10;
    assert(ui_demod_symbol_rate_hz(&opts, &state) == 4800);

    opts.wav_sample_rate = 44100;
    state.samplesPerSymbol = 9;
    assert(ui_demod_symbol_rate_hz(&opts, &state) == 4900);

    state.samplesPerSymbol = 0;
    assert(ui_demod_symbol_rate_hz(&opts, &state) == 44100);

    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_digi_rate_in = 0;
    state.samplesPerSymbol = 12;
    assert(ui_demod_symbol_rate_hz(&opts, &state) == 4000);
}

static void
test_input_level_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    assert(ui_compute_input_level_and_color(NULL, &state) == 0);
    assert(ui_compute_input_level_and_color(&opts, NULL) == 0);

    state.carrier = 0;
    state.max = 10000.0f;
    assert(ui_compute_input_level_and_color(&opts, &state) == 0);

    state.carrier = 1;
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.mod_qpsk = 0;
    state.rf_mod = 0;
    state.max = 8200.0f;
    assert(ui_compute_input_level_and_color(&opts, &state) == 50);

    opts.mod_qpsk = 1;
    assert(ui_compute_input_level_and_color(&opts, &state) == 100);

    opts.mod_qpsk = 0;
    opts.audio_in_type = AUDIO_IN_SYMBOL_BIN;
    assert(ui_compute_input_level_and_color(&opts, &state) == 50);

    /* A radio's discriminator gives the same counts per hertz at every DSP bandwidth: a 1800 Hz outer symbol, C4FM's full
       deviation, reads half scale, a quieter one less, and one past twice that deviation full scale. */
    opts.audio_in_type = AUDIO_IN_RTL;
    static const int k_bandwidths_khz[] = {8, 24, 48, 72};
    for (size_t i = 0; i < sizeof k_bandwidths_khz / sizeof k_bandwidths_khz[0]; i++) {
        opts.rtl_dsp_bw_khz = k_bandwidths_khz[i];
        state.max = 1800.0f * DSD_FSK_DISCRIMINATOR_COUNTS_PER_HZ;
        assert(ui_compute_input_level_and_color(&opts, &state) == 50);
        state.max = 900.0f * DSD_FSK_DISCRIMINATOR_COUNTS_PER_HZ;
        assert(ui_compute_input_level_and_color(&opts, &state) == 25);
        state.max = 4000.0f * DSD_FSK_DISCRIMINATOR_COUNTS_PER_HZ;
        assert(ui_compute_input_level_and_color(&opts, &state) == 100);
    }
}

#ifdef USE_RADIO
/* A DSP rate too narrow for the decoders in force has a row of its own under the receiver's rows, and in the compact
   status block, while the FSK discriminator runs at it, whole at 80 columns: not on CQPSK, not with the stream stopped,
   not at a rate that fits, and not for a mode a narrow channel carries. */
static void
test_fsk_bandwidth_row(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    static const char k_narrow[] = "\n| DSP rate 8 kHz is too narrow for 12.5 kHz channels; use DSP-BW 24 or 48\n";
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dsp_bw_khz = 8;
    opts.frame_dmr = 1;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "rtl");
    g_stub_max_x = 80;
    g_stream_active = 1;
    g_output_kind = DSD_FRONTEND_RTL_OUTPUT_FSK_DISCRIMINATOR;
    g_complex_rate_hz = 8000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains(k_narrow);
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 0);
    assert_capture_contains(k_narrow);

    g_complex_rate_hz = 16000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_contains("\n| DSP rate 16 kHz is marginal for DMR and P25 Phase 2; use DSP-BW 24 or 48\n");
    g_complex_rate_hz = 24000;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    ui_render_compact_status_section(&opts, &state, 0);
    assert_capture_lacks("; use DSP-BW 24 or 48");

    g_complex_rate_hz = 8000;
    /* In Level is the discriminator's: hidden on CQPSK symbols, whatever slicer a -m lock keeps (rf_mod 2). */
    state.rf_mod = 2;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 47);
    assert_capture_contains("In [47%]");
    g_output_kind = DSD_FRONTEND_RTL_OUTPUT_SYMBOL_CQPSK;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 47);
    assert_capture_lacks("In [");
    state.rf_mod = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_lacks("; use DSP-BW 24 or 48");
    g_output_kind = DSD_FRONTEND_RTL_OUTPUT_FSK_DISCRIMINATOR;
    g_stream_active = 0;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_lacks("; use DSP-BW 24 or 48");
    g_stream_active = 1;
    opts.frame_dmr = 0;
    opts.frame_nxdn48 = 1;
    reset_printw_capture();
    ui_render_rtl_input_source(&opts, &state);
    assert_capture_lacks("; use DSP-BW 24 or 48");

    g_stream_active = 0;
    g_complex_rate_hz = 0;
    g_output_kind = DSD_FRONTEND_RTL_OUTPUT_AUDIO_MONITOR;
}
#endif

static void
test_compact_status_section_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    /* Null inputs render nothing */
    reset_printw_capture();
    ui_render_compact_status_section(NULL, &state, 0);
    ui_render_compact_status_section(&opts, NULL, 0);
    assert(g_printw_capture[0] == '\0');

    /* Trunking tuned: Tuner [Busy]; dual-slot shows both slot states */
    DSD_SNPRINTF(opts.output_name, sizeof(opts.output_name), "AUTO");
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.wav_sample_rate = 48000;
    state.samplesPerSymbol = 10;
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    opts.audio_out = 1;
    opts.dmr_stereo = 1;
    opts.slot1_on = 1;
    opts.slot2_on = 0;
    ncurses_last_synctype = DSD_SYNC_NONE;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert_capture_contains("[AUTO] [C4FM][4800]");
    assert_capture_contains("Tuner [Busy]");
    /* SNR line starts with its own left border in compact view */
    assert_capture_contains("Tuner [Busy]\n|");
    assert_capture_contains("In [42%]");
    assert_capture_contains("Out (x) [On]");
    assert_capture_contains("S1 (1) [On]");
    assert_capture_contains("S2 (2) [Off]");

    /* The M17 packet encoder reads no input to have a level (issue #1093) */
    opts.m17encoderpkt = 1;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert_capture_lacks("In [");
    assert_capture_contains("Out (x) [On]");
    opts.m17encoderpkt = 0;

    /* Trunking not tuned: Tuner [Free] */
    opts.trunk_is_tuned = 0;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert_capture_contains("Tuner [Free]");

    /* Trunking off: no Tuner field; muted output */
    opts.trunk_enable = 0;
    opts.audio_out = 0;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert(strstr(g_printw_capture, "Tuner [") == NULL);
    assert_capture_contains("Out (x) [Muted]");

    /* Single-slot mode shows only S1 */
    opts.dmr_stereo = 0;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert_capture_contains("S1 (1) [On]");
    assert(strstr(g_printw_capture, "S2 (2)") == NULL);

    /* RTL QPSK hides In Level (fixed differential symbols) */
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rf_mod = 1;
    reset_printw_capture();
    ui_render_compact_status_section(&opts, &state, 42);
    assert(strstr(g_printw_capture, "In [") == NULL);
    assert_capture_contains("[QPSK]");
}

static void
test_scanner_status_row_rendering(void) {
    /* The cut goldens name the ASCII marker ("..."): the writer draws "…" only where the terminal takes UTF-8, which
       depends on the platform the test runs on, so they select ASCII. */
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();

    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.lcn_freq_count = 2;
    state.lcn_freq_roll = 1;
    state.trunk_lcn_freq[0] = 462012500;
    state.trunk_lcn_freq[1] = 462037500;
    state.scan_avoids_complete = 1; /* a whole copy, as live states and good publications hold */
    g_stub_max_x = 200;

    /* An unnamed row keeps the row byte-identical to what it has always been. */
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec\n");

    /* A named row spells the name out after the fixed fields, so the frequency and hangtime keep
       their columns and only the operator-length name reaches a narrow terminal's edge. */
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion\n");

    /* HOLD is a state of the channel on air, so it sits with the channel's fixed fields. The
       avoid count is a property of the list, not of this channel, so it trails the name: a
       reader must not take "Avoided" beside HOLD as a verdict on the channel they are hearing
       (PR #463 feedback). */
    state.lcn_scan_hold = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz HOLD Hangtime: 2.00 sec Channel: Marion\n");
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals(
        "| Scan Mode: Frequency:  462.012500 MHz HOLD Hangtime: 2.00 sec Channel: Marion Avoids: 2\n");
    state.lcn_scan_hold = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals(
        "| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion Avoids: 2\n");

    /* An unnamed row on air: the count still closes the row, after the fixed fields. */
    reset_lcn_name_stub();
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Avoids: 2\n");
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;

    /* The last row of the list is on air once roll has caught up with the count: the bound is
       inclusive, so this row renders like any other. */
    DSD_SNPRINTF(g_lcn_name_stub[1], sizeof(g_lcn_name_stub[1]), "Delaware");
    state.lcn_freq_roll = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.037500 MHz      Hangtime: 2.00 sec Channel: Delaware\n");

    /* A row the importer kept for its numbering but could not use: the scanner parks on the
       frequency it is already on rather than tuning this one, so neither its name nor its 0 Hz
       names the channel heard (issue #666: the frequency field printed "0.000000 MHz"). With no
       row recorded as heard, nothing prints. */
    state.trunk_lcn_freq[1] = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode:                                 Hangtime: 2.00 sec\n");

    /* Parked on it after row 0 was heard: the row heard, its frequency and its name, stay (B4). */
    dsd_state_lcn_on_air_note(&state, 0);
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion\n");
    state.trunk_lcn_freq[1] = 462037500;

    /* A step to row 1 that failed or still waits on its tune moved the cursor, not the row heard. */
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion\n");
    dsd_state_lcn_on_air_note(&state, 1);
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.037500 MHz      Hangtime: 2.00 sec Channel: Delaware\n");
    dsd_state_lcn_nav_reset(&state);

    /* Before the first tune there is no row on air, so neither field prints. */
    state.lcn_freq_roll = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode:                                 Hangtime: 2.00 sec\n");

    /* A roll left past a shrunken count must not reach into the stale tail. */
    DSD_SNPRINTF(g_lcn_name_stub[2], sizeof(g_lcn_name_stub[2]), "Ghost");
    state.lcn_freq_roll = 3;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode:                                 Hangtime: 2.00 sec\n");

    /* No -Y list, no row at all. */
    opts.scanner_mode = 0;
    state.lcn_freq_roll = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("");

    /* Issue #672 B1: a stopped -Y list's avoids still keep its rows out of the -T control-channel hunts, so while any
       are left the Scan Mode row stays, saying the scan is off and how many rows it left out. */
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: OFF Avoids: 2\n");
    opts.trunk_enable = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: OFF Avoids: 2\n");
    opts.trunk_enable = 0;
    /* Exact past the 65,535 lcn_avoid_count saturates at (B6), as the Avoids menu rows count. */
    state.lcn_avoid_count = 65535;
    state.lcn_avoid_total = 65537;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: OFF Avoids: 65537\n");
    /* A copy that could not hold the whole store knows only that some exist (B2). */
    state.scan_avoids_complete = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: OFF Avoids: ?\n");
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("");
    state.scan_avoids_complete = 1;
    /* A trunk scan's own rows carry its count; the -Y list's are not its avoids. */
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    opts.trunk_scan_enabled = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("");
    opts.trunk_scan_enabled = 0;
    /* A running -Y row counts through the view too. */
    opts.scanner_mode = 1;
    state.lcn_avoid_count = 65535;
    state.lcn_avoid_total = 65537;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals(
        "| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion Avoids: 65537\n");
    opts.scanner_mode = 0;
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;

    /* A -Y scan the operator paused (issue #671) keeps its row, saying so and how to resume: the receiver is on the
       operator's frequency, so no row's frequency, hangtime or name shows; the list's avoid count still closes it. A
       resume waiting on its row's tune is still paused. */
    state.lcn_scan_paused = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: PAUSED (y resumes)\n");
    state.lcn_scan_resume_pending = 1;
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: PAUSED (y resumes) Avoids: 2\n");
    state.lcn_scan_paused = 0;
    state.lcn_scan_resume_pending = 0;
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;

    /* Issue #669: at 80 columns a named row fits whole, HOLD included; the fields after the name are what a cut takes.
       The frequency and the hangtime keep their columns whatever the channel. */
    g_stub_max_x = 80;
    opts.scanner_mode = 1;
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    state.lcn_scan_hold = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz HOLD Hangtime: 2.00 sec Channel: Marion\n");
    const int hang_col = capture_column_of(" Hangtime:");
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    state.lcn_scan_hold = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    /* The count makes the row one field too long for 80 columns beside the marker; the cut takes whole fields. */
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec...\n");
    assert(capture_column_of(" Hangtime:") == hang_col);
    state.lcn_freq_roll = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert(capture_column_of(" Hangtime:") == hang_col);
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;

    reset_lcn_name_stub();
    g_unicode_stub = 1;
}

static void
test_trunk_scan_status_row_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();

    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    state.trunk_scan_rotation_ordinal = 3;
    state.trunk_scan_rotation_count = 6;
    /* Issue #697: the position is among the targets of the lists switched on, not the target's place among every
       loaded one (the identity ordinal), which the row no longer reads. */
    state.trunk_scan_active_ordinal = 8;
    state.trunk_scan_target_count = 11;
    g_stub_max_x = 200;

    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)                Target: county-p25\n");

    /* HOLD and the parked-on-avoided fallback describe the target on air and follow its
       position; the list-wide avoid count comes last and under a different word, so the two
       meanings of "avoided" never sit side by side. */
    state.trunk_scan_hold = 1;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) HOLD           Target: county-p25\n");
    state.trunk_scan_active_avoided = 1;
    state.trunk_scan_avoided_count = 2;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) HOLD [avoided] Target: county-p25 Avoids: 2\n");
    state.trunk_scan_hold = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)      [avoided] Target: county-p25 Avoids: 2\n");
    state.trunk_scan_active_avoided = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)                Target: county-p25 Avoids: 2\n");
    state.trunk_scan_avoided_count = 0;

    /* No position published yet: name the target without inventing an "n of m". */
    state.trunk_scan_rotation_ordinal = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan:                      Target: county-p25\n");

    /* Half a position is no position: an ordinal with no rotation length behind it prints
       no suffix either. */
    state.trunk_scan_rotation_ordinal = 3;
    state.trunk_scan_rotation_count = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan:                Target: county-p25\n");
    state.trunk_scan_rotation_count = 6;

    /* A stale id from an earlier run must not show once scanning is off. */
    state.trunk_scan_rotation_ordinal = 3;
    opts.trunk_scan_enabled = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("");

    /* A paused trunk scan (issue #671) names no target, but its row stays, saying so and how to resume, with the
       list's avoid count. No timing row: a paused scan runs no timer. */
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_paused = 1;
    state.trunk_scan_active_id[0] = '\0';
    state.trunk_scan_rotation_ordinal = 0;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: PAUSED (y resumes)\n");
    state.trunk_scan_avoided_count = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: PAUSED (y resumes) Avoids: 2\n");
    state.trunk_scan_avoided_count = 0;
    state.trunk_scan_paused = 0;
    state.trunk_scan_rotation_ordinal = 3;
    opts.trunk_scan_enabled = 0;

    /* Enabled but between targets: nothing is on air to name. */
    opts.trunk_scan_enabled = 1;
    DSD_MEMSET(state.trunk_scan_active_id, 0, sizeof(state.trunk_scan_active_id));
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("");

    /* Both scanners on: the Scan Mode row keeps its place above the new one, and drops its
       own name while the target owns the label, so the screen never names two channels. */
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.lcn_freq_count = 1;
    state.lcn_freq_roll = 1;
    state.trunk_lcn_freq[0] = 462012500;
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec\n"
                          "| Trunk Scan: (3/6)                Target: county-p25\n");

    /* Between targets the -Y row's name is the answer again. */
    DSD_MEMSET(state.trunk_scan_active_id, 0, sizeof(state.trunk_scan_active_id));
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion\n");

    /* Issue #669: the target's id keeps its column from 1 of 12 to 12 of 12, and HOLD and [avoided] take their room
       whether or not they are shown. */
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    opts.scanner_mode = 0;
    state.trunk_scan_rotation_count = 12;
    int target_col = -1;
    for (unsigned int ordinal = 1; ordinal <= 12U; ordinal++) {
        state.trunk_scan_rotation_ordinal = (uint16_t)ordinal;
        state.trunk_scan_hold = (uint8_t)(ordinal % 2U);
        state.trunk_scan_active_avoided = (uint8_t)(ordinal % 3U == 0U);
        reset_printw_capture();
        ui_render_trunk_scan_status(&opts, &state);
        if (target_col < 0) {
            target_col = capture_column_of(" Target:");
        }
        assert(capture_column_of(" Target:") == target_col);
    }
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (12/12)      [avoided] Target: county-p25\n");
    g_stub_max_x = 80;

    reset_lcn_name_stub();
}

/* Issue #697: with two or more target lists the Trunk Scan row names the list on air after the target, shows
   [list off] in the room [avoided] has (wider by a cell; [avoided] when both hold), and reads "(-/m)" while the target
   on air's list is off; one list changes nothing. The paused row says how many lists are on. A narrow terminal drops
   whole fields from the end, the list's name first, and 80 columns hold a long id and list name whole. */
static void
test_trunk_scan_list_fields(void) {
    /* The cut golden names the ASCII marker ("..."): the writer draws "…" only where the terminal takes UTF-8, which
       depends on the platform the test runs on, so it selects ASCII. */
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();
    g_stub_max_x = 200;
    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "gate-a");
    static const char* const names[] = {"security", "hospital", "municipality"};
    static const uint16_t targets[] = {2, 1, 1};
    for (int i = 0; i < 3; i++) {
        DSD_SNPRINTF(state.trunk_scan_lists[i].name, sizeof(state.trunk_scan_lists[i].name), "%s", names[i]);
        state.trunk_scan_lists[i].enabled = 1;
        state.trunk_scan_lists[i].targets = targets[i];
    }
    state.trunk_scan_list_count = 3;
    state.trunk_scan_session = 7;
    state.trunk_scan_active_list = 1;
    state.trunk_scan_rotation_ordinal = 1;
    state.trunk_scan_rotation_count = 4;

    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (1/4)                 Target: gate-a List: security\n");
    const int target_col = capture_column_of(" Target:");

    /* Hospital off, the receiver still on security's second target: 1..3 of the three left. */
    state.trunk_scan_lists[1].enabled = 0;
    state.trunk_scan_rotation_ordinal = 2;
    state.trunk_scan_rotation_count = 3;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "gate-b");
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (2/3)                 Target: gate-b List: security\n");

    /* Security switched off while on air: no position among the lists on, the flag says why, the column holds. */
    state.trunk_scan_lists[0].enabled = 0;
    state.trunk_scan_lists[1].enabled = 1;
    state.trunk_scan_active_list_off = 1;
    state.trunk_scan_rotation_ordinal = 0;
    state.trunk_scan_rotation_count = 2;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (-/2)      [list off] Target: gate-b List: security\n");
    assert(capture_column_of(" Target:") == target_col);
    state.trunk_scan_hold = 1;
    state.trunk_scan_active_avoided = 1;
    state.trunk_scan_avoided_count = 1;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    /* Avoided as well: [avoided] takes the room, and "(-/2)" still says the list is off. */
    assert_capture_equals("| Trunk Scan: (-/2) HOLD [avoided]  Target: gate-b List: security Avoids: 1\n");
    assert(capture_column_of(" Target:") == target_col);

    /* Cut at a whole field (issue #669): the list's name goes before the target's id, never half of either. */
    g_stub_max_x = 60;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (-/2) HOLD [avoided]  Target: gate-b...\n");
    g_stub_max_x = 200;
    state.trunk_scan_hold = 0;
    state.trunk_scan_active_avoided = 0;
    state.trunk_scan_avoided_count = 0;

    /* 80 columns: a long id and a long list name fit whole. */
    g_stub_max_x = 80;
    state.trunk_scan_lists[0].enabled = 1;
    state.trunk_scan_active_list = 3;
    state.trunk_scan_active_list_off = 0;
    state.trunk_scan_rotation_ordinal = 4;
    state.trunk_scan_rotation_count = 4;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "public-works");
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (4/4)                 Target: public-works List: municipality\n");
    g_stub_max_x = 200;
    state.trunk_scan_lists[0].enabled = 0;
    state.trunk_scan_active_list = 1;
    state.trunk_scan_active_list_off = 1;
    state.trunk_scan_rotation_ordinal = 0;
    state.trunk_scan_rotation_count = 2;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "gate-b");

    /* A target on air with no list published names no list. */
    state.trunk_scan_active_list = 0;
    state.trunk_scan_active_list_off = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan:                       Target: gate-b\n");

    /* One list: no list name and no [list off] room, as before lists existed. */
    state.trunk_scan_list_count = 1;
    state.trunk_scan_lists[0].enabled = 1;
    state.trunk_scan_active_list = 1;
    state.trunk_scan_rotation_ordinal = 2;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (2/2)                Target: gate-b\n");

    /* Paused: no target, and the count of lists on with two or more. */
    state.trunk_scan_list_count = 3;
    state.trunk_scan_lists[0].enabled = 0;
    state.trunk_scan_paused = 1;
    state.trunk_scan_active_id[0] = '\0';
    state.trunk_scan_active_list = 0;
    state.trunk_scan_rotation_ordinal = 0;
    state.trunk_scan_avoided_count = 2;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: PAUSED (y resumes) Lists: 2/3 on Avoids: 2\n");
    state.trunk_scan_list_count = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: PAUSED (y resumes) Avoids: 2\n");

    g_stub_max_x = 80;
    reset_lcn_name_stub();
    g_unicode_stub = 1;
}

/* Issue #644: a hold a typed frequency set reads `HOLD (y continues)` in the HOLD field of both running rows, as the
   paused row names the key that resumes it, while a `Y` hold reads `HOLD` in its room as before. The hint is one field:
   at 80 columns the cut takes whole fields after it, never part of it. */
static void
test_scan_entry_hold_rows(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();
    g_stub_max_x = 200;

    /* -Y: the entry hold, then a Y hold, then an entry mark the scan holds nothing under. */
    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.lcn_freq_count = 2;
    state.lcn_freq_roll = 1;
    state.trunk_lcn_freq[0] = 462012500;
    state.trunk_lcn_freq[1] = 462037500;
    state.scan_avoids_complete = 1;
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    state.lcn_scan_hold = 1;
    state.lcn_scan_entry_hold = 1;
    reset_printw_capture();
    ui_render_scan_mode_row(&opts, &state);
    assert_capture_equals(
        "| Scan Mode: Frequency:  462.012500 MHz HOLD (y continues) Hangtime: 2.00 sec Channel: Marion\n");
    state.lcn_scan_entry_hold = 0;
    reset_printw_capture();
    ui_render_scan_mode_row(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz HOLD Hangtime: 2.00 sec Channel: Marion\n");
    state.lcn_scan_hold = 0;
    state.lcn_scan_entry_hold = 1;
    reset_printw_capture();
    ui_render_scan_mode_row(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec Channel: Marion\n");

    /* 80 columns: whole fields go after the hint, never part of it. The golden names the ASCII marker ("..."), which
       the writer draws where the terminal takes no UTF-8 (a platform answer), and whose three cells leave no room for
       the hangtime either; the one-cell "…" of a UTF-8 terminal keeps it. */
    g_stub_max_x = 80;
    state.lcn_scan_hold = 1;
    g_unicode_stub = 0;
    reset_printw_capture();
    ui_render_scan_mode_row(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz HOLD (y continues)...\n");
    g_unicode_stub = 1;
    g_stub_max_x = 200;

    /* --trunk-scan: the entry hold widens the HOLD field; [avoided] and the target follow it. */
    opts.scanner_mode = 0;
    state.lcn_scan_hold = 0;
    state.lcn_scan_entry_hold = 0;
    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    state.trunk_scan_rotation_ordinal = 3;
    state.trunk_scan_rotation_count = 6;
    state.trunk_scan_hold = 1;
    state.trunk_scan_entry_hold = 1;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) HOLD (y continues)           Target: county-p25\n");
    state.trunk_scan_active_avoided = 1;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) HOLD (y continues) [avoided] Target: county-p25\n");
    state.trunk_scan_active_avoided = 0;
    state.trunk_scan_entry_hold = 0;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) HOLD           Target: county-p25\n");

    /* Both scanners on: the trunk scan owns the entry, so the -Y row's own HOLD stays plain. */
    opts.scanner_mode = 1;
    state.lcn_scan_hold = 1;
    state.lcn_scan_entry_hold = 1;
    state.trunk_scan_entry_hold = 1;
    reset_printw_capture();
    ui_render_running_scan_rows(&opts, &state);
    assert_capture_contains("| Scan Mode: Frequency:  462.012500 MHz HOLD Hangtime: 2.00 sec\n");
    assert_capture_contains("| Trunk Scan: (3/6) HOLD (y continues)           Target: county-p25\n");
    opts.scanner_mode = 0;
    state.lcn_scan_hold = 0;
    state.lcn_scan_entry_hold = 0;

    /* 80 columns with two lists: the list's name is the one field the cut takes. */
    g_stub_max_x = 80;
    g_unicode_stub = 0;
    static const char* const names[] = {"security", "municipality"};
    for (int i = 0; i < 2; i++) {
        DSD_SNPRINTF(state.trunk_scan_lists[i].name, sizeof(state.trunk_scan_lists[i].name), "%s", names[i]);
        state.trunk_scan_lists[i].enabled = 1;
        state.trunk_scan_lists[i].targets = 2;
    }
    state.trunk_scan_list_count = 2;
    state.trunk_scan_session = 7;
    state.trunk_scan_active_list = 2;
    state.trunk_scan_rotation_ordinal = 4;
    state.trunk_scan_rotation_count = 4;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "public-works");
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (4/4) HOLD (y continues)            Target: public-works...\n");

    g_stub_max_x = 80;
    reset_lcn_name_stub();
    g_unicode_stub = 1;
}

static void
test_call_info_channel_line_rendering(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    reset_lcn_name_stub();
    ncurses_last_synctype = DSD_SYNC_NONE;

    /* -Y scan list: the row on air names the line, printed in the Call Info
       colour, with the section colour restored before the newline. */
    opts.scanner_mode = 1;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 1;
    state->trunk_lcn_freq[0] = 462012500;
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_channel_line(&opts, state);
    assert_capture_equals("| Channel: Marion\n");
    assert(strcmp(g_color_trace, "+4+4") == 0);

    /* Carrier up: the restore hands back to the carrier pair, not to cyan. */
    state->carrier = 1;
    reset_color_trace();
    ui_render_call_info_channel_line(&opts, state);
    assert(strcmp(g_color_trace, "+4+3") == 0);
    state->carrier = 0;

    /* A trunk-scan target outranks the conventional scan list, and is worded the way the
       Trunk Scan row words it: a target is a system, not a channel. */
    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state->trunk_scan_active_id, sizeof(state->trunk_scan_active_id), "county-p25");
    reset_printw_capture();
    ui_render_call_info_channel_line(&opts, state);
    assert_capture_equals("| Target: county-p25\n");

    /* It is the first row of the section ... */
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert_capture_starts_with("| Target: county-p25\n");

    /* ... in compact view too, which is the view that hides the Input Output
       section carrying the Scan Mode and Trunk Scan rows. */
    opts.frontend_terminal_display.terminal_compact = 1;
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert_capture_starts_with("| Target: county-p25\n");
    opts.frontend_terminal_display.terminal_compact = 0;

    /* ... and it stays above the protocol rows. */
    ncurses_last_synctype = DSD_SYNC_DSTAR_VOICE_POS;
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    const char* channel_row = strstr(g_printw_capture, "| Target: county-p25");
    const char* dstar_row = strstr(g_printw_capture, "| RPT2:");
    assert(channel_row != NULL);
    assert(dstar_row != NULL);
    assert(channel_row < dstar_row);
    ncurses_last_synctype = DSD_SYNC_NONE;

    /* Neither scanner running: no line, and no empty label either. */
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 0;
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert(strstr(g_printw_capture, "| Channel:") == NULL);
    assert(strstr(g_printw_capture, "| Target:") == NULL);

    reset_lcn_name_stub();
    dsd_state_ext_free_all(state);
    free(state);
}

static void
seed_rx_tone(dsd_state* state, int carrier, int tone_state, int tenths) {
    DSD_MEMSET(&state->analog_rx, 0, sizeof(state->analog_rx));
    state->analog_rx.carrier_open = carrier;
    state->analog_rx.tone_state = tone_state;
    if (tenths > 0) {
        state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_CTCSS;
        state->analog_rx.ctcss_tenths_hz = tenths;
    }
}

/* A received DCS code, as the detector publishes it (issue #523). */
static void
seed_rx_code(dsd_state* state, int code, int inverted) {
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 0);
    state->analog_rx.tone_kind = DSD_ANALOG_TONE_KIND_DCS;
    state->analog_rx.dcs_code = code;
    state->analog_rx.dcs_inverted = inverted;
}

static void
assert_rx_tone_line(const dsd_opts* opts, const dsd_state* state, const char* expected) {
    char line[64];
    const int len = ui_format_rx_tone_line(opts, state, 0.0, line, sizeof(line));
    assert(len == (int)strlen(expected));
    assert(strcmp(line, expected) == 0);
}

/*
 * The received tone or code (issues #522, #523) on its own Call Info line, which compact view
 * keeps: the formatter's exact bytes for every state the shared view names, and the row's place
 * and colours in the section.
 */
static void
test_call_info_rx_tone_line_rendering(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    reset_lcn_name_stub();
    ncurses_last_synctype = DSD_SYNC_NONE;
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;

    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1000);
    assert_rx_tone_line(&opts, state, "| Rx tone: CTCSS 100.0 Hz");
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 670);
    assert_rx_tone_line(&opts, state, "| Rx tone: CTCSS 67.0 Hz");
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_ACQUIRING, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: detecting");
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_NONE, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: none");
    seed_rx_tone(state, 0, DSD_ANALOG_TONE_STATE_IDLE, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: \xE2\x80\x94");
    seed_rx_tone(state, 0, DSD_ANALOG_TONE_STATE_INACTIVE, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: \xE2\x80\x94");

    /* A received DCS code: both supported spellings of its signal, canonical first, each three
       octal digits with leading zeros and the polarity letter. The policy gate the publication
       carries is configuration's business and never changes the received line. */
    seed_rx_code(state, 0023, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: DCS D023N / D047I");
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    assert_rx_tone_line(&opts, state, "| Rx tone: DCS D023N / D047I");
    seed_rx_code(state, 0754, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: DCS D754N / D116I");
    seed_rx_tone(state, 0, DSD_ANALOG_TONE_STATE_INACTIVE, 0);

    /* Without UTF-8 the em dash is a hyphen; everything else the line says is ASCII already. */
    g_unicode_stub = 0;
    assert_rx_tone_line(&opts, state, "| Rx tone: -");
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1000);
    assert_rx_tone_line(&opts, state, "| Rx tone: CTCSS 100.0 Hz");
    seed_rx_code(state, 0047, 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: DCS D047N / D023I");
    g_unicode_stub = 1;

    /* A paused live stream's publication, past its deadline on the caller's clock, is no
       carrier: the same em dash, not the tone the decoder last heard. */
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1000);
    state->analog_rx.stale_after_ms = 2000U;
    char stale[64];
    assert(ui_format_rx_tone_line(&opts, state, 1.5, stale, sizeof(stale)) > 0);
    assert(strcmp(stale, "| Rx tone: CTCSS 100.0 Hz") == 0);
    assert(ui_format_rx_tone_line(&opts, state, 2.5, stale, sizeof(stale)) > 0);
    assert(strcmp(stale, "| Rx tone: \xE2\x80\x94") == 0);
    state->analog_rx.stale_after_ms = 0U;

    /* Rendered in the Call Info colour, restored before the newline. */
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1318);
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_rx_tone_line(&opts, state);
    assert_capture_equals("| Rx tone: CTCSS 131.8 Hz\n");
    assert(strcmp(g_color_trace, "+4+4") == 0);
    seed_rx_code(state, 0245, 0);
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_rx_tone_line(&opts, state);
    assert_capture_equals("| Rx tone: DCS D245N / D072I\n");
    assert(strcmp(g_color_trace, "+4+4") == 0);
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1318);

    /* Issue #527: the tone policy on a line of its own under the received tone, only while a policy is in force, with
       what it does to the carrier on air; the received line never changes for it. */
    char policy[192];
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) == 0);
    opts.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    assert(dsd_tone_set_parse("100.0/D023N", &opts.analog_tone_set, NULL, 0) == 0);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_ALLOWED;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy, "| Tone filter: allow 100.0 Hz/D023N \xE2\x80\x94 passing") == 0);
    assert_rx_tone_line(&opts, state, "| Rx tone: CTCSS 131.8 Hz");
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy, "| Tone filter: allow 100.0 Hz/D023N \xE2\x80\x94 muted: not allowed") == 0);
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_ACQUIRING, 0);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_PENDING;
    g_unicode_stub = 0;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy, "| Tone filter: allow 100.0 Hz/D023N - muted: checking tone") == 0);
    g_unicode_stub = 1;
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_NONE, 0);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_REJECTED;
    state->analog_rx.gate_no_tone = 1;
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_tone_filter_line(&opts, state);
    assert_capture_equals("| Tone filter: allow 100.0 Hz/D023N \xE2\x80\x94 muted: no tone\n");
    assert(strcmp(g_color_trace, "+4+4") == 0);
    seed_rx_tone(state, 0, DSD_ANALOG_TONE_STATE_IDLE, 0);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_PENDING;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy, "| Tone filter: allow 100.0 Hz/D023N") == 0);
    /* A list too long for the line ends in a count after an overflow mark, which a terminal without UTF-8 gets as
       "..." like the separator's hyphen: nothing but ASCII reaches it. */
    assert(dsd_tone_set_parse("67/69.3/71.9/74.4/77/79.7/82.5/85.4/88.5/91.5/94.8/97.4", &opts.analog_tone_set, NULL, 0)
           == 0);
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_ACQUIRING, 0);
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_PENDING;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy,
                  "| Tone filter: allow 67.0 Hz/69.3 Hz/71.9 Hz/74.4 Hz/77.0 Hz/79.7 Hz/82.5 Hz/85.4 Hz/88.5 Hz/"
                  "\xE2\x80\xA6+3 \xE2\x80\x94 muted: checking tone")
           == 0);
    g_unicode_stub = 0;
    assert(ui_format_tone_filter_line(&opts, state, 0.0, policy, sizeof(policy)) > 0);
    assert(strcmp(policy,
                  "| Tone filter: allow 67.0 Hz/69.3 Hz/71.9 Hz/74.4 Hz/77.0 Hz/79.7 Hz/82.5 Hz/85.4 Hz/88.5 Hz/"
                  "...+3 - muted: checking tone")
           == 0);
    reset_printw_capture();
    ui_render_call_info_tone_filter_line(&opts, state);
    assert_capture_equals(
        "| Tone filter: allow 67.0 Hz/69.3 Hz/71.9 Hz/74.4 Hz/77.0 Hz/79.7 Hz/82.5 Hz/85.4 Hz/88.5 Hz/"
        "...+3 - muted: checking tone\n");
    g_unicode_stub = 1;
    opts.analog_tone_filter = DSD_TONE_FILTER_OFF;
    seed_rx_tone(state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1318);

    /* A Call Info row, so compact view shows it too, and it sits under the channel line. */
    opts.scanner_mode = 1;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 1;
    state->trunk_lcn_freq[0] = 462012500;
    DSD_SNPRINTF(g_lcn_name_stub[0], sizeof(g_lcn_name_stub[0]), "Marion");
    opts.frontend_terminal_display.terminal_compact = 1;
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert_capture_starts_with("| Channel: Marion\n| Rx tone: CTCSS 131.8 Hz\n");
    opts.frontend_terminal_display.terminal_compact = 0;
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert_capture_starts_with("| Channel: Marion\n| Rx tone: CTCSS 131.8 Hz\n");
    opts.scanner_mode = 0;

    /* Outside the analog FM monitor there is no detection, so no line, whatever is left in
       the publication. */
    opts.analog_only = 0;
    char line[64];
    assert(ui_format_rx_tone_line(&opts, state, 0.0, line, sizeof(line)) == 0);
    assert(line[0] == '\0');
    reset_printw_capture();
    ui_render_call_info_and_history(&opts, state);
    assert(strstr(g_printw_capture, "Rx tone") == NULL);

    reset_lcn_name_stub();
    dsd_state_ext_free_all(state);
    free(state);
}

static void
test_history_and_sort_helpers(void) {
    Event_History item;
    DSD_MEMSET(&item, 0, sizeof(item));
    assert(ui_eh_item_has_content(NULL) == 0);
    assert(ui_eh_item_has_content(&item) == 0);

    DSD_SNPRINTF(item.alias, sizeof(item.alias), "Unit 12");
    assert(ui_eh_item_has_content(&item) == 1);

    time_t last_seen[4] = {(time_t)10, (time_t)40, (time_t)20, (time_t)30};
    int idxs[4] = {0, 1, 2, 3};
    ui_sort_indices_by_last_seen(last_seen, idxs, 4);
    assert(idxs[0] == 1);
    assert(idxs[1] == 3);
    assert(idxs[2] == 2);
    assert(idxs[3] == 0);

    ui_history_item_ref newer = {.slot = 1, .idx = 7, .sort_time = (time_t)200};
    ui_history_item_ref older = {.slot = 0, .idx = 1, .sort_time = (time_t)100};
    assert(ui_history_item_ref_compare(&newer, &older) < 0);
    assert(ui_history_item_ref_compare(&older, &newer) > 0);

    ui_history_item_ref same_time_low_idx = {.slot = 1, .idx = 2, .sort_time = (time_t)200};
    ui_history_item_ref same_time_high_idx = {.slot = 0, .idx = 3, .sort_time = (time_t)200};
    assert(ui_history_item_ref_compare(&same_time_low_idx, &same_time_high_idx) < 0);

    static dsd_state state;
    static Event_History_I history[2];
    ui_history_item_ref refs[4];
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(history, 0, sizeof(history));
    DSD_MEMSET(refs, 0, sizeof(refs));
    state.event_history_s = history;

    DSD_SNPRINTF(history[0].Event_History_Items[1].event_string, sizeof(history[0].Event_History_Items[1].event_string),
                 "slot0 old");
    history[0].Event_History_Items[1].event_time = (time_t)100;
    DSD_SNPRINTF(history[1].Event_History_Items[3].text_message, sizeof(history[1].Event_History_Items[3].text_message),
                 "slot1 newest");
    history[1].Event_History_Items[3].event_time = (time_t)300;
    DSD_SNPRINTF(history[1].Event_History_Items[4].alias, sizeof(history[1].Event_History_Items[4].alias),
                 "slot1 middle");
    history[1].Event_History_Items[4].event_time = (time_t)200;

    assert(ui_history_collect_slot_items(NULL, 0, refs, 0U, 4U) == 0U);
    assert(ui_history_collect_slot_items(&state, 2, refs, 0U, 4U) == 0U);
    assert(ui_history_collect_slot_items(&state, 0, NULL, 0U, 4U) == 0U);
    assert(ui_history_collect_slot_items(&state, 0, refs, 4U, 4U) == 4U);

    DSD_MEMSET(refs, 0, sizeof(refs));
    assert(ui_history_collect_slot_items(&state, 0, refs, 0U, 4U) == 1U);
    assert(refs[0].slot == 0);
    assert(refs[0].idx == 1);
    assert(refs[0].sort_time == (time_t)100);

    DSD_MEMSET(refs, 0, sizeof(refs));
    assert(ui_history_collect_sorted_items(&state, 2, refs, 4U) == 3U);
    assert(refs[0].slot == 1);
    assert(refs[0].idx == 3);
    assert(refs[1].slot == 1);
    assert(refs[1].idx == 4);
    assert(refs[2].slot == 0);
    assert(refs[2].idx == 1);
}

static void
test_history_color_pair_policy(void) {
    static const struct {
        uint8_t severity;
        uint8_t category;
        uint8_t legacy_pair;
        short expected_pair;
    } cases[] = {
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_UNKNOWN, 0U, 4},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_UNKNOWN, 7U, 7},
        {DSD_EVENT_SEVERITY_DEBUG, DSD_EVENT_CATEGORY_UNKNOWN, 3U, 4},
        {DSD_EVENT_SEVERITY_INFO, DSD_EVENT_CATEGORY_UNKNOWN, 3U, 4},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_STATUS, 2U, 4},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_VOICE, 2U, 3},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_DATA, 2U, 4},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_CONTROL, 2U, 1},
        {DSD_EVENT_SEVERITY_UNKNOWN, DSD_EVENT_CATEGORY_SYSTEM, 2U, 4},
        {DSD_EVENT_SEVERITY_INFO, DSD_EVENT_CATEGORY_VOICE, 2U, 3},
        {DSD_EVENT_SEVERITY_DEBUG, DSD_EVENT_CATEGORY_CONTROL, 2U, 1},
        {DSD_EVENT_SEVERITY_WARNING, DSD_EVENT_CATEGORY_UNKNOWN, 3U, 1},
        {DSD_EVENT_SEVERITY_WARNING, DSD_EVENT_CATEGORY_VOICE, 3U, 1},
        {DSD_EVENT_SEVERITY_WARNING, DSD_EVENT_CATEGORY_DATA, 3U, 1},
        {DSD_EVENT_SEVERITY_ERROR, DSD_EVENT_CATEGORY_UNKNOWN, 3U, 2},
        {DSD_EVENT_SEVERITY_ERROR, DSD_EVENT_CATEGORY_CONTROL, 3U, 2},
        {DSD_EVENT_SEVERITY_ERROR, DSD_EVENT_CATEGORY_SYSTEM, 3U, 2},
        {UINT8_MAX, DSD_EVENT_CATEGORY_VOICE, 3U, 3},
        {UINT8_MAX, UINT8_MAX, 3U, 4},
        {DSD_EVENT_SEVERITY_INFO, UINT8_MAX, 3U, 4},
        {DSD_EVENT_SEVERITY_WARNING, UINT8_MAX, 3U, 1},
        {DSD_EVENT_SEVERITY_ERROR, UINT8_MAX, 3U, 2},
    };

    assert(ui_history_color_pair_for_event(NULL) == 4);
    for (size_t i = 0U; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Event_History item;
        DSD_MEMSET(&item, 0, sizeof(item));
        item.severity = cases[i].severity;
        item.category = cases[i].category;
        item.color_pair = cases[i].legacy_pair;
        assert(ui_history_color_pair_for_event(&item) == cases[i].expected_pair);
    }
}

static void
test_history_viewport_helpers(void) {
    int draw_footer = 1;
    ui_history_render_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof(ctx));

    ui_history_setup_render_ctx(1, &draw_footer, &ctx);
    assert(draw_footer == 1);
    assert(ctx.history_mode == 1);
    assert(ctx.rows == 24);
    assert(ctx.cols == 80);
    assert(ctx.history_stop_y == 22);
    assert(ctx.events_to_show == 22);
    assert(ctx.string_size == 71);

    assert(ui_history_has_room_for_line(0) == 0);
    assert(ui_history_has_room_for_line(1) == 1);
    assert(ui_history_clamp_line_size(&ctx, 2) == 71U);
    assert(ui_history_clamp_line_size(&ctx, 90) == 0U);

    draw_footer = 1;
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    ui_history_setup_render_ctx(2, &draw_footer, &ctx);
    assert(draw_footer == 1);
    assert(ctx.history_mode == 2);
    assert(ctx.events_to_show == 22);
    assert(ctx.history_stop_y == 22);
    assert(ctx.string_size == 1999U);
    assert(ui_history_clamp_line_size(&ctx, 90) == 1999U);

    Event_History item;
    DSD_MEMSET(&item, 0, sizeof(item));
    assert(ui_history_print_detail_line(1, NULL, "Alias: ", "") == 1);
    assert(ui_history_print_detail_line(1, NULL, "Alias: ", NULL) == 1);
    assert(ui_history_print_detail_line(0, NULL, "Alias: ", "Unit") == 0);
    assert(ui_history_print_detail_line(1, "[S1] ", "Alias: ", "Unit") == 1);
}

static void
test_history_merged_slot_tags(void) {
    int draw_footer = 1;
    ui_history_render_ctx ctx;
    ui_history_setup_render_ctx(1, &draw_footer, &ctx);
    Event_History item = {0};
    DSD_SNPRINTF(item.event_string, sizeof(item.event_string), "%s", "DMR TGT: 100; SRC: 200;");
    item.event_time = time(NULL);
    item.systype = DSD_SYNC_DMR_BS_VOICE_POS;
    reset_printw_capture();
    ui_history_render_dual_slot_item(&item, 1, &ctx);
    assert_capture_contains("|[S2] ");

    item.systype = DSD_SYNC_P25P2_POS;
    reset_printw_capture();
    ui_history_render_dual_slot_item(&item, 0, &ctx);
    assert_capture_contains("|[S1] ");

    item.systype = DSD_SYNC_NXDN_POS;
    reset_printw_capture();
    ui_history_render_dual_slot_item(&item, 0, &ctx);
    assert(strncmp(g_printw_capture, "|     ", 6) == 0);
    assert(strstr(g_printw_capture, "[S1]") == NULL);

    item.systype = DSD_SYNC_P25P1_POS;
    DSD_SNPRINTF(item.text_message, sizeof(item.text_message), "%s", "MEET AT GATE");
    reset_printw_capture();
    ui_history_render_dual_slot_item(&item, 0, &ctx);
    assert_capture_contains("|     \\-- MEET AT GATE");
}

static void
test_loaded_scalar_key_status(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(state);
    state->K = 42;
    state->R = state->RR = 0x0123456789ULL; /* `-1` mirrors the RC4/DES key into both slots */
    reset_printw_capture();
    ui_render_forced_key_status(state, 0);
    assert_capture_contains("Moto BP Key Loaded (not forced): [redacted]");
    assert_capture_contains("RC4/DES Key Loaded (not forced): [redacted]");
    assert(strstr(g_printw_capture, "0123456789") == NULL);
    assert(strstr(g_printw_capture, "Forcing Key Priority") == NULL);
    assert(strstr(g_printw_capture, "Scrambler") == NULL);
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert_capture_contains("042");
    assert_capture_contains("0000000123456789");
    /* `-R` stores a 15-bit scrambler value in R alone: decimal, never a hex RC4 line. */
    state->R = 1;
    state->RR = 0;
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert_capture_contains("NXDN/dPMR Scrambler Key Loaded (not forced): 00001");
    assert(strstr(g_printw_capture, "RC4/DES") == NULL);
    /* Keyring slots holding two different RC4/DES keys show both. */
    state->R = 0x0123456789ULL;
    state->RR = 0x0000000ABCDEULL;
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert_capture_contains("RC4/DES Keys Loaded (not forced): 0000000123456789 / 00000000000ABCDE");
    state->RR = state->R;
    /* Any active forcing (BP, RC4, TYT marker, or the -2 TYT key) hides the loaded lines. */
    state->M = 1;
    reset_printw_capture();
    ui_render_forced_key_status(state, 0);
    assert_capture_contains("Forcing Key Priority -- Moto BP Key");
    assert(strstr(g_printw_capture, "Loaded (not forced)") == NULL);
    state->M = 0x21;
    reset_printw_capture();
    ui_render_forced_key_status(state, 0);
    assert_capture_contains("Forcing Key Priority -- RC4 Key");
    assert(strstr(g_printw_capture, "Loaded (not forced)") == NULL);
    for (int algid = 1; algid <= 0xFF; algid++) {
        state->M = algid;
        reset_printw_capture();
        ui_render_forced_key_status(state, 0);
        assert(strstr(g_printw_capture, "Loaded (not forced)") == NULL);
    }
    /* A forced ALG ID of 0x16 forces no TYT key: -2 alone does (tyt_bp), and its row shows its own key. */
    state->M = 0x16;
    reset_printw_capture();
    ui_render_forced_key_status(state, 0);
    assert(strstr(g_printw_capture, "TYT") == NULL);
    state->M = 0;
    state->tyt_bp = 1;
    state->tyt_bp_key = 0xBEEFU;
    reset_printw_capture();
    ui_render_forced_key_status(state, 0);
    assert_capture_contains("Forcing Key Priority -- TYT 16-bit Key: [redacted]");
    assert(strstr(g_printw_capture, "BEEF") == NULL);
    assert(strstr(g_printw_capture, "Loaded (not forced)") == NULL);
    /* A Hytera key loaded beside it (-H) has its own row, and neither shows the other's value. */
    state->H = state->K1 = 0x1234567890ULL;
    state->hytera_key_segments = 1U;
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert_capture_contains("Forcing Key Priority -- TYT 16-bit Key: BEEF");
    assert_capture_contains("Hytera BP Key Loaded (not forced): 1234567890");
    assert(strstr(g_printw_capture, "RC4/DES") == NULL && strstr(g_printw_capture, "Moto BP") == NULL);
    /* An all-zero Hytera key is loaded too; an M17 AES-192 key, whose words are the same fields, is no Hytera key. */
    state->H = state->K1 = 0ULL;
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert_capture_contains("Hytera BP Key Loaded (not forced): 0000000000");
    state->H = state->K1 = 0x1111111111111111ULL;
    state->K3 = 0x3333333333333333ULL;
    state->hytera_key_segments = 3U;
    reset_printw_capture();
    ui_render_forced_key_status(state, 1);
    assert(strstr(g_printw_capture, "Hytera") == NULL);
    free(state);
}

/* Whether the capture holds @p needle, as @p want says it must (1) or must not (0); prints @p what when it does not. */
static int
capture_check(const char* what, const char* needle, int want) {
    const int got = strstr(g_printw_capture, needle) != NULL;
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", what, got, want);
        return 1;
    }
    return 0;
}

/* Slot @p slot's open DMR group call on talkgroup @p tg, Basic Privacy under FID 0x10 (a Motorola LC). */
static void
open_dmr_basic_privacy_call(dsd_state* state, uint8_t slot, uint64_t tg) {
    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    observation.slot = slot;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = tg;
    observation.policy_target_id = tg;
    observation.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    if (slot == 0U) {
        state->dmrburstL = 16;
        state->dmr_so = 0x40U;
        state->dmr_fid = 0x10U;
    } else {
        state->dmrburstR = 16;
        state->dmr_soR = 0x40U;
        state->dmr_fidR = 0x10U;
    }
}

/* Slot 1's call keyed from talkgroup 123's key (51), the working key both slots share: what
   keyring_dmr_tg_autoload_apply() leaves, over the operator's own key @p operator_key (0: none). */
static void
seed_slot1_autoloaded_key(dsd_state* state, unsigned long long operator_key) {
    const unsigned long long key[6] = {51ULL, 51ULL, 0ULL, 0ULL, 0ULL, 51ULL};
    for (int i = 0; i < 6; i++) {
        state->dmr_tg_autoload.installed[i] = key[i];
        state->dmr_tg_autoload.slot_key[0][i] = key[i];
        state->dmr_tg_autoload.baseline[i] = 0ULL;
    }
    state->dmr_tg_autoload.baseline[0] = operator_key;
    state->dmr_tg_autoload.baseline_flags[0] = operator_key != 0ULL ? 1U : 0U;
    state->dmr_tg_autoload.baseline_flags[1] = 0U;
    state->dmr_tg_autoload.installed_flags[0] = state->dmr_tg_autoload.installed_flags[1] = 1U;
    state->dmr_tg_autoload.slot_key_flags[0][0] = state->dmr_tg_autoload.slot_key_flags[0][1] = 1U;
    state->dmr_tg_autoload.slot_tg[0] = 123U;
    state->dmr_tg_autoload.active = 1U;
    state->K = 51ULL;
    state->K1 = state->H = 51ULL;
    state->basic_key_present = 1U;
    state->hytera_key_segments = 1U;
}

/* A slot row's BP Key is its own call's key, or none, never the working key another slot's talkgroup put there, and
   --show-keys alone reveals it. The Loaded lines show the keys the user loaded, not a talkgroup's. */
static void
test_slot_row_shows_its_own_calls_key(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    int rc = 0;
    for (int with_direct = 0; with_direct < 2; with_direct++) {
        dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
        assert(state != NULL);
        open_dmr_basic_privacy_call(state, 0U, 123U);
        open_dmr_basic_privacy_call(state, 1U, 124U);
        seed_slot1_autoloaded_key(state, with_direct ? 70ULL : 0ULL);

        opts.show_keys = 1;
        ui_slot_view slot1 = ui_build_slot_view(&opts, state, 0);
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &slot1);
        rc |= capture_check("slot 1 (talkgroup 123) shows its key", "BP Key: 051", 1);
        ui_slot_view slot2 = ui_build_slot_view(&opts, state, 1);
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &slot2);
        rc |= capture_check("slot 2 (talkgroup 124) never shows talkgroup 123's key", "051", 0);
        rc |= capture_check(with_direct ? "slot 2 shows the key set directly" : "slot 2, which has no key, shows none",
                            with_direct ? "BP Key: 070" : "BP Key", with_direct);
        opts.show_keys = 0;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &slot1);
        rc |= capture_check("without --show-keys slot 1's key is redacted", "BP Key: [redacted]", 1);
        rc |= capture_check("without --show-keys slot 1's key value is hidden", "051", 0);

        reset_printw_capture();
        ui_render_forced_key_status(state, 1);
        rc |= capture_check("the Loaded lines never show talkgroup 123's key", "051", 0);
        rc |= capture_check("the Loaded lines show no Hytera key the user never loaded", "Hytera", 0);
        rc |= capture_check(with_direct ? "the Loaded lines show the key set directly" : "no key is loaded",
                            with_direct ? "Moto BP Key Loaded (not forced): 070" : "Moto BP Key Loaded", with_direct);
        dsd_state_ext_free_all(state);
        free(state);
    }
    assert(rc == 0);
}

/* An encrypted Hytera call's slot row shows the key its voice is keyed with, by the vocoder's rule: an all-zero key is
   one, and a 192-bit key of another protocol, in the same words, is none. */
static void
test_slot_row_hytera_key_follows_the_vocoder(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.show_keys = 1;
    int rc = 0;
    for (int slot = 0; slot < 2; slot++) {
        dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
        assert(state != NULL);
        open_dmr_basic_privacy_call(state, (uint8_t)slot, 123U);
        state->dmr_fid = state->dmr_fidR = 0x68U;
        ui_slot_view view = ui_build_slot_view(&opts, state, slot);

        state->K1 = state->H = 0x1234567890ULL;
        state->hytera_key_segments = 1U;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &view);
        rc |= capture_check("a 40-bit key is shown", "Hytera BP Key: 1234567890", 1);

        state->K1 = state->H = 0ULL;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &view);
        rc |= capture_check("an all-zero key is shown", "Hytera BP Key: 0000000000", 1);

        state->K2 = 0x1122334455667788ULL;
        state->hytera_key_segments = 2U;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &view);
        rc |= capture_check("a 128-bit key is shown whole", "Hytera Key: 0000000000000000 1122334455667788", 1);
        opts.show_keys = 0;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &view);
        rc |= capture_check("and redacted by default", "Hytera Key: [redacted]", 1);
        rc |= capture_check("no word of it is shown then", "1122334455667788", 0);
        opts.show_keys = 1;

        state->K1 = state->H = 0x1111111111111111ULL;
        state->K2 = 0x2222222222222222ULL;
        state->K3 = 0x3333333333333333ULL;
        state->hytera_key_segments = 3U;
        reset_printw_capture();
        ui_render_slot_basic_privacy(&opts, state, &view);
        rc |= capture_check("a 192-bit key is not", "Hytera", 0);

        /* A call that signals a key ID is keyed by neither key, on this slot alone, unless the key is forced. */
        state->K1 = state->H = 0x1234567890ULL;
        state->K2 = state->K3 = 0ULL;
        state->hytera_key_segments = 1U;
        state->K = 70ULL;
        state->basic_key_present = 1U;
        for (int fid = 0; fid < 2; fid++) {
            const char* const shown = fid ? "Hytera BP Key: 1234567890" : "BP Key: 070";
            state->dmr_fid = state->dmr_fidR = fid ? 0x68U : 0x10U;
            state->payload_keyid = slot == 0 ? 0 : 5;
            state->payload_keyidR = slot == 0 ? 5 : 0;
            view = ui_build_slot_view(&opts, state, slot);
            reset_printw_capture();
            ui_render_slot_basic_privacy(&opts, state, &view);
            rc |= capture_check("the other slot's key ID hides nothing", shown, 1);
            state->payload_keyid = state->payload_keyidR = 5;
            view = ui_build_slot_view(&opts, state, slot);
            reset_printw_capture();
            ui_render_slot_basic_privacy(&opts, state, &view);
            rc |= capture_check("a call with a key ID keeps its tag", "**BP**", 1);
            rc |= capture_check("and shows no key", "Key:", 0);
            state->M = 1;
            reset_printw_capture();
            ui_render_slot_basic_privacy(&opts, state, &view);
            rc |= capture_check("a forced key is shown all the same", shown, 1);
            state->M = 0;
        }
        dsd_state_ext_free_all(state);
        free(state);
    }
    assert(rc == 0);
}

static void
test_hytera_key_format_helper(void) {
    static dsd_state state;
    char key_text[96];
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(key_text, 0, sizeof(key_text));
    ui_dmr_key key;

    state.K1 = 0x123456789AULL;
    ui_dmr_key_working(&state, &key);
    assert(strcmp(ui_format_hytera_key(key_text, sizeof(key_text), &key, 1, 1U), "123456789A") == 0);
    assert(strcmp(ui_format_hytera_key(key_text, sizeof(key_text), &key, 0, 1U), DSD_SECRET_REDACTED) == 0);

    state.K1 = 0x1111222233334444ULL;
    state.K2 = 0x5555666677778888ULL;
    ui_dmr_key_working(&state, &key);
    assert(strcmp(ui_format_hytera_key(key_text, sizeof(key_text), &key, 1, 2U), "1111222233334444 5555666677778888")
           == 0);

    state.K3 = 0x9999AAAABBBBCCCCULL;
    state.K4 = 0xDDDDEEEEFFFF0001ULL;
    ui_dmr_key_working(&state, &key);
    assert(strcmp(ui_format_hytera_key(key_text, sizeof(key_text), &key, 1, 4U),
                  "1111222233334444 5555666677778888 9999AAAABBBBCCCC DDDDEEEEFFFF0001")
           == 0);

    state.K1 = 0xABCDEF123456ULL;
    ui_dmr_key_working(&state, &key);
    assert(strcmp(ui_format_hytera_key(key_text, sizeof(key_text), &key, 1, 3U), "CDEF123456") == 0);
}

static void
test_edacs_tree_update_helpers(void) {
    static dsd_state state;
    static dsd_opts opts;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    ncurses_last_synctype = DSD_SYNC_NONE;

    ui_update_sync_and_edacs_tree(NULL);
    assert(ncurses_last_synctype == DSD_SYNC_NONE);

    state.synctype = DSD_SYNC_EDACS_POS;
    ui_update_sync_and_edacs_tree(&state);
    assert(ncurses_last_synctype == DSD_SYNC_EDACS_POS);

    dsd_call_observation observation = {
        .protocol = DSD_SYNC_EDACS_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1234U,
        .policy_target_id = 1234U,
        .ota_source_id = 5678U,
        .channel = 5U,
    };
    const uint64_t now_ms = (uint64_t)(dsd_decode_now_mono_s() * 1000.0);
    assert(dsd_recent_activity_publish(&state, 5U, &observation, "Group Voice Ch: 5 TG: 1234 Src: 5678;", now_ms) == 1);
    state.trunk_lcn_freq[4] = 851012500L;
    dsd_recent_activity_snapshot recent;
    assert(dsd_recent_activity_copy_snapshot(&state, &recent) == 1);
    reset_printw_capture();
    ui_render_edacs_lcn_row(&opts, &state, 5, &recent);
    assert_capture_contains("LCN [05][851.012500] MHz");
    assert_capture_contains("Group Voice Ch: 5 TG: 1234 Src: 5678;");
    assert_capture_contains("[Dispatch][A]");

    state.synctype = DSD_SYNC_NONE;
    ui_update_sync_and_edacs_tree(&state);
    assert(ncurses_last_synctype == DSD_SYNC_EDACS_POS);
    dsd_state_ext_free_all(&state);
}

/* A ProVoice or YSF call played from a file: who it is from and to, and that it is encrypted; a live call's rows are as
   they were. */
static void
test_played_provoice_and_ysf_call_rows(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    dsd_call_observation observation = {
        .protocol = DSD_SYNC_PROVOICE_POS,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1234U,
        .policy_target_id = 1234U,
        .ota_source_id = 5678U,
        .observed_m = 1.0,
        .replay = DSD_CALL_REPLAY_PLAYED,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    ncurses_last_synctype = DSD_SYNC_PROVOICE_POS;
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert_capture_contains("| ProVoice - TGT: [    1234] SRC: [    5678] Group [Dispatch][A]\n");

    /* The talkgroup's imported name and the radio's, both. */
    dsd_call_observation named = observation;
    named.ota_source_id = 1234U;
    named.observed_m = 1.5;
    g_source_alias_stub = "Radio 1234";
    assert(dsd_call_state_observe(state, &named, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert_capture_contains("| ProVoice - TGT: [    1234] SRC: [    1234] Group [Dispatch][A] SRC: [Radio 1234]\n");
    named.ota_target_id = named.policy_target_id = 0U;
    named.observed_m = 1.6;
    assert(dsd_call_state_observe(state, &named, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert_capture_contains("| ProVoice - TGT: [        ] SRC: [    1234] Group SRC: [Radio 1234]\n");
    g_source_alias_stub = NULL;
    observation.observed_m = 1.7;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);

    const dsd_call_crypto_update encrypted = {.classification = DSD_CALL_CRYPTO_ENCRYPTED};
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_PROVOICE_POS, &encrypted) >= 0);
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert_capture_contains("| ProVoice - TGT: [    1234] SRC: [    5678] Group Encrypted [Dispatch][A]\n");

    /* An ID the file leaves out is not 0. */
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.ota_target_id = observation.policy_target_id = 0U;
    observation.observed_m = 2.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert_capture_contains("| ProVoice - TGT: [        ] SRC: [    5678] Private\n");

    observation.replay = 0U;
    observation.observed_m = 3.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_call_info_edacs(opts, state);
    assert(strstr(g_printw_capture, "ProVoice") == NULL);

    dsd_call_observation ysf = {
        .protocol = DSD_SYNC_YSF_POS,
        .kind = DSD_CALL_KIND_VOICE,
        .observed_m = 4.0,
        .replay = DSD_CALL_REPLAY_PLAYED,
    };
    DSD_SNPRINTF(ysf.source_text, sizeof(ysf.source_text), "%s", "N0CALL");
    assert(dsd_call_state_observe(state, &ysf, DSD_CALL_BOUNDARY_BEGIN) == 1);
    state->ysf_dt = state->ysf_cm = state->ysf_fi = 9U; /* no FICH, as at start */
    ncurses_last_synctype = DSD_SYNC_YSF_POS;
    reset_printw_capture();
    ui_render_call_info_ysf(state);
    assert_capture_contains("SRC: N0CALL");
    assert(strstr(g_printw_capture, "Encrypted") == NULL);
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_YSF_POS, &encrypted) >= 0);
    reset_printw_capture();
    ui_render_call_info_ysf(state);
    assert_capture_contains("| Fusion - ");
    assert_capture_contains("Encrypted");
    assert_capture_contains("SRC: N0CALL");

    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_sync_tree_follows_scan_class(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    state->synctype = DSD_SYNC_NONE;
    g_scan_mode_active = DSD_SCAN_MODE_DMR;
    ncurses_last_synctype = DSD_SYNC_NXDN_POS;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_DMR_BS_DATA_POS);

    g_scan_mode_active = DSD_SCAN_MODE_P25;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_P25P1_POS);
    state->p25_cc_is_tdma = 1;
    ncurses_last_synctype = DSD_SYNC_NXDN_POS;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_P25P2_POS);
    state->p25_cc_is_tdma = 0;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_P25P2_POS);

    g_scan_mode_active = DSD_SCAN_MODE_NXDN96;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_DMR_BS_VOICE_POS);

    /* Issue #890: a tetra-dmo row idles on the TETRA synchronisation burst, and keeps a TETRA sync it last saw. */
    g_scan_mode_active = DSD_SCAN_MODE_TETRA_DMO;
    state->synctype = DSD_SYNC_NONE;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_TETRA_SB_POS);
    ncurses_last_synctype = DSD_SYNC_TETRA_NDB_NEG;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_TETRA_NDB_NEG);

    g_scan_mode_active = DSD_SCAN_MODE_NXDN48;
    state->synctype = DSD_SYNC_NONE;
    state->nxdn_last_ran = (unsigned int)-1;
    ui_update_sync_and_edacs_tree(state);
    reset_printw_capture();
    ui_render_call_info_nxdn(opts, state);
    assert_capture_contains("NXDN - RAN: --;");
    assert(strstr(g_printw_capture, "RAN: -1") == NULL);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 1);
    assert_capture_contains("IDAS - Area: --;");
    /* Issue #575: DCR's fixed 7 stands in for a RAN it does not carry; the IDAS area keeps its own label. */
    state->nxdn_last_ran = 7U;
    state->nxdn_last_ran_stand_in = 1U;
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert_capture_contains("NXDN - RAN: --;");
    assert(strstr(g_printw_capture, "RAN: 07") == NULL);
    /* The IDAS area, system and site are what this carrier sent (the received identity record), never decoder state:
       the area stand-in alone shows none. */
    state->nxdn_last_ran = 1U;
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 1);
    assert_capture_contains("IDAS - Area: --;");
    dsd_rxid_note_nxdn_idas_area(state, 1U);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 1);
    assert_capture_contains("IDAS - Area: 01;");
    /* An IDAS site shows its own System ID and Site Code, never a Type-C location left in the state. */
    state->nxdn_location_site_code = 3U;
    state->nxdn_location_sys_code = 12U;
    state->nxdn_idas_site_code = 77U;
    dsd_rxid_note_nxdn_idas_site(state, 1U, 200U);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 1);
    assert_capture_contains("IDAS - Area: 01; Site Code: 200;");
    assert(strstr(g_printw_capture, "Sys") == NULL);
    state->nxdn_idas_system_id = 0x12345U;
    dsd_rxid_note_nxdn_typed_system(state, 0x5A5A5U, 200U);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 1);
    assert_capture_contains("Sys ID: 370085; Site Code: 200;");
    /* A Type-C location shows only once received. */
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert(strstr(g_printw_capture, "Sys Code") == NULL);
    dsd_rxid_note_nxdn_location(state, 1U, 12U, 3U);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert_capture_contains("Cat: Regional; Sys Code: 12; Site Code: 3;");
    dsd_rxid_reset(state);
    state->nxdn_location_site_code = 0U;
    state->nxdn_location_sys_code = 0U;
    state->nxdn_idas_site_code = 0U;
    state->nxdn_idas_system_id = 0U;
    state->nxdn_last_ran = 7U;
    state->nxdn_last_ran_stand_in = 0U;
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert_capture_contains("NXDN - RAN: --;"); /* the decoder's RAN alone is no received one */
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_NXDN, (uint8_t)DSD_ACCESS_CODE_RAN, 7U);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert_capture_contains("NXDN - RAN: 07;");
    /* A sync loss resets the decoder's RAN; the record keeps the RAN with the location, both retained. */
    dsd_rxid_note_nxdn_location(state, 1U, 12U, 3U);
    state->nxdn_last_ran = (unsigned int)-1;
    dsd_rxid_mark_stale(state);
    reset_printw_capture();
    ui_render_nxdn_site_line(state, 0);
    assert_capture_contains("NXDN - RAN: 07; Cat: Regional; Sys Code: 12; Site Code: 3;");
    dsd_rxid_reset(state);
    /* The record, not the decoder's location category, says which kind of NXDN site this is: a checked Type-D
       SRV_INFO shows on the IDAS line with no category set (an SCCH that failed, a cleanup that cleared it), and a
       Type-C location on the NXDN line whatever category the decoder last wrote. */
    DSD_SNPRINTF(state->nxdn_location_category, sizeof state->nxdn_location_category, "%s", " ");
    dsd_rxid_note_nxdn_typed_system(state, 0x5A5A5U, 200U);
    reset_printw_capture();
    ui_render_call_info_nxdn(opts, state);
    assert_capture_contains("Sys ID: 370085; Site Code: 200;");
    dsd_rxid_reset(state);
    DSD_SNPRINTF(state->nxdn_location_category, sizeof state->nxdn_location_category, "%s", "Type-D");
    dsd_rxid_note_nxdn_location(state, 1U, 12U, 3U);
    reset_printw_capture();
    ui_render_call_info_nxdn(opts, state);
    assert_capture_contains("Cat: Regional; Sys Code: 12; Site Code: 3;");
    /* IDAS reception, then a checked Type-C SACCH's RAN alone (the decoder's category still "Type-D"): a RAN is Type-C
       evidence, so the NXDN line shows it, as the shared view names the record NXDN. */
    dsd_rxid_reset(state);
    dsd_rxid_note_nxdn_idas_area(state, 1U);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_NXDN, (uint8_t)DSD_ACCESS_CODE_RAN, 5U);
    reset_printw_capture();
    ui_render_call_info_nxdn(opts, state);
    assert_capture_contains("NXDN - RAN: 05;");
    dsd_rxid_reset(state);
    DSD_SNPRINTF(state->nxdn_location_category, sizeof state->nxdn_location_category, "%s", " ");
    state->nxdn_last_ran = (unsigned int)-1;
    /* Issue #526: an analog row has no frame sync, so the last digital sync type is dropped
       rather than shown beside an nfm row. */
    g_scan_mode_active = DSD_SCAN_MODE_NFM;
    ncurses_last_synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->synctype = DSD_SYNC_NONE;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_NONE);
    /* ...nor beside an am row. */
    g_scan_mode_active = DSD_SCAN_MODE_AM;
    ncurses_last_synctype = DSD_SYNC_DMR_BS_DATA_POS;
    ui_update_sync_and_edacs_tree(state);
    assert(ncurses_last_synctype == DSD_SYNC_NONE);
    g_scan_mode_active = DSD_SCAN_MODE_INHERIT;
    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_patch_and_slot_helpers(void) {
    char tokens[48][64];
    int count = 0;
    DSD_MEMSET(tokens, 0, sizeof(tokens));
    ui_parse_patch_tokens(" TG 100 ; ; TG 200 ; very-long-token-that-keeps-its-text ", tokens, &count);
    assert(count == 3);
    assert(strcmp(tokens[0], "TG 100") == 0);
    assert(strcmp(tokens[1], "TG 200") == 0);
    assert(strcmp(tokens[2], "very-long-token-that-keeps-its-text") == 0);
    assert(ui_patch_tokens_col_width(tokens, count) == 28);

    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    state.dmrburstL = 16;
    state.dmrburstR = 21;
    state.payload_algid = 0x24;
    state.payload_algidR = 0x21;
    state.payload_keyid = 11;
    state.payload_keyidR = 22;
    state.payload_mi = 0x12345678ULL;
    state.payload_miR = 0x87654321ULL;
    state.payload_miP = 0x1111222233334444ULL;
    state.payload_miN = 0x5555666677778888ULL;
    state.R = 0x12345ULL;
    state.RR = 0x67890ULL;
    state.aes_key_loaded[0] = 1;
    state.A2[0] = 0x1111ULL;
    state.A4[0] = 0x2222ULL;
    DSD_SNPRINTF(state.dmr_embedded_gps[1], sizeof(state.dmr_embedded_gps[1]), "gps");
    DSD_SNPRINTF(state.dmr_lrrp_gps[1], sizeof(state.dmr_lrrp_gps[1]), "lrrp");
    DSD_SNPRINTF(state.generic_talker_alias[1], sizeof(state.generic_talker_alias[1]), "alias");

    dsd_call_observation observation = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 1U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 202U,
        .policy_target_id = 202U,
        .ota_source_id = 404U,
    };
    assert(dsd_call_state_observe(&state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_crypto_update crypto = {
        .classification = DSD_CALL_CRYPTO_ENCRYPTED,
        .algid = 0x21U,
        .kid = 22U,
        .mi = 0x5555666677778888ULL,
    };
    assert(dsd_call_state_update_crypto(&state, 1U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) == 1);

    ui_slot_view right = ui_build_slot_view(&(dsd_opts){0}, &state, 1);
    assert(right.slot_no == 2);
    assert(right.burst == 21);
    assert(right.target == 202);
    assert(right.source == 404);
    assert(right.payload_algid == 0x21);
    assert(right.payload_keyid == 22);
    assert(right.payload_mi_dmr == 0x87654321ULL);
    assert(right.payload_mi_p25 == 0x5555666677778888ULL);
    assert(right.rc4_key == 0x67890ULL);
    assert(strcmp(right.call_banner, " Group Encrypted") == 0);
    assert(strcmp(right.embedded_gps, "gps") == 0);
    assert(strcmp(right.lrrp_gps, "lrrp") == 0);
    assert(strcmp(right.talker_alias, "alias") == 0);

    assert(ui_slot_has_dxtra_embedded(1, 26) == 1);
    assert(ui_slot_has_dxtra_embedded(2, 26) == 0);
    assert(ui_slot_has_dxtra_embedded(2, 21) == 1);
    dsd_state_ext_free_all(&state);
}

/* Discussion #900 F3: the Channels panel opens on its own while Tier III channels are missing a frequency, with the
   menu toggle off; the toggle still opens it, and compact mode never shows it. */
static void
test_channels_panel_opens_for_missing_t3_channels(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    static dsd_ui_dmr_t3_view view;
    DSD_MEMSET(&view, 0, sizeof(view));
    assert(ui_channels_panel_open(opts, state) == 0);
    state->state_ext[DSD_STATE_EXT_APP_DMR_T3_VIEW] = &view;
    view.present = 1U;
    view.dmr_decoding = 1U;
    assert(ui_channels_panel_open(opts, state) == 0);
    view.missing.missing[12 >> 3] = (uint8_t)(1U << (12 & 7));
    assert(ui_channels_panel_open(opts, state) == 1);
    opts->frontend_terminal_display.terminal_compact = 1;
    assert(ui_channels_panel_open(opts, state) == 0);
    opts->frontend_terminal_display.terminal_compact = 0;
    /* A carrier naming another system (Connect Plus, or P25 under Auto) has that system's map: the Tier III channels
       missing a frequency are not listed there, as Qt's NO FREQ is hidden. */
    view.other_system_here = 1U;
    assert(ui_channels_panel_open(opts, state) == 0);
    view.other_system_here = 0U;
    assert(ui_channels_panel_open(opts, state) == 1);
    /* A live mode change left DMR off: no Tier III grant is followed, so none is missing a frequency
       (the same rule as Qt's NO FREQ). */
    view.dmr_decoding = 0U;
    assert(ui_channels_panel_open(opts, state) == 0);
    view.dmr_decoding = 1U;
    assert(ui_channels_panel_open(opts, state) == 1);
    view.missing.missing[12 >> 3] = 0U;
    opts->frontend_display.show_channels = 1;
    assert(ui_channels_panel_open(opts, state) == 1);
    free(state);
    free(opts);
}

static void
test_lock_and_protocol_helpers(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    assert(ui_channel_label_is_locked(&opts, &state, "Already Locked") == 1);
    assert(ui_channel_label_is_locked(NULL, &state, "TG: 123") == 0);

    opts.trunk_tune_data_calls = 0;
    assert(ui_channel_label_is_locked(&opts, &state, "Active Data Ch: 7") == 1);
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_group_calls = 0;
    assert(ui_channel_label_is_locked(&opts, &state, "TG: 123") == 1);
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 0;
    assert(ui_channel_label_is_locked(&opts, &state, "TGT: 456") == 1);

    DSD_SNPRINTF(state.nxdn_location_category, sizeof(state.nxdn_location_category), "Type-D");
    assert(ui_nxdn_is_idas(&state) == 1);
    DSD_SNPRINTF(state.nxdn_location_category, sizeof(state.nxdn_location_category), "Type-C");
    assert(ui_nxdn_is_idas(&state) == 0);
    /* The IDAS label is the carrier's, as the Type-D address evidence is (issue #903): a checked SCCH's "Type-D"
       shows "Monitoring RTCH2 Channel" until a carrier boundary or trunk-scan switch starts the received identity over;
       the category a trunk-scan snapshot restores after that is no evidence of the carrier reached. */
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 0;
    dsd_nxdn_note_type_d_layout(&state);
    assert(ui_nxdn_is_idas(&state) == 1);
    reset_printw_capture();
    ui_render_nxdn_monitor_line(&opts, &state, ui_nxdn_is_idas(&state));
    assert_capture_contains("Monitoring RTCH2 Channel");
    dsd_rxid_reset(&state);
    assert(strcmp(state.nxdn_location_category, "Type-D") == 0);
    assert(ui_nxdn_is_idas(&state) == 0);
    reset_printw_capture();
    ui_render_nxdn_monitor_line(&opts, &state, ui_nxdn_is_idas(&state));
    assert_capture_contains("Monitoring RCCH Channel");
    /* A recording monitors no channel, trunking configured or not (issue #1093). */
    opts.playfiles = 1;
    reset_printw_capture();
    ui_render_nxdn_monitor_line(&opts, &state, ui_nxdn_is_idas(&state));
    ui_render_p25_dmr_tuned_freq_line(&opts, &state);
    assert_capture_equals("");
    opts.playfiles = 0;
    dsd_nxdn_note_type_d_layout(&state);
    assert(ui_nxdn_is_idas(&state) == 1);
    opts.trunk_enable = 0;
}

static void
test_canonical_p25_slot_and_recent_activity(void) {
    /* One zeroed options block for every render below: a compound literal per call is a frame-sized copy each. */
    static dsd_opts no_opts;
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_P25P2_POS;
    state->dmrburstL = 0;

    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_P25P2_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 1201U;
    observation.policy_target_id = 1201U;
    observation.frequency_hz = 851012500;
    observation.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);

    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    crypto.algid = 0x84U;
    crypto.kid = 0x2468U;
    crypto.mi = 0x1122334455667788ULL;
    crypto.audio_permitted = 0U;
    crypto.observed_m = 1.1;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);

    // Issue #995: values no message of the call named (the decoder's working pair) show the algorithm in use and no
    // key ID.
    ui_slot_view slot = ui_build_slot_view(&no_opts, state, 0);
    reset_printw_capture();
    ui_slot_render_flags flags = {0};
    ui_render_slot_header_line(state, &slot, &flags);
    ui_render_slot_vxtra_line(&no_opts, state, &slot, &flags);
    assert_capture_contains("ALG: 0x84 MI: 0x1122334455667788");
    assert(strstr(g_printw_capture, "KEY ID") == NULL);
    // Its own checked tuple names the key ID.
    crypto.received = DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);

    slot = ui_build_slot_view(&no_opts, state, 0);
    assert(slot.canonical_p25 == 1);
    assert(slot.burst == 21);
    assert(slot.target == 1201);
    assert(slot.source == 0);
    reset_printw_capture();
    DSD_MEMSET(&flags, 0, sizeof(flags));
    ui_render_slot_header_line(state, &slot, &flags);
    ui_render_slot_vxtra_line(&no_opts, state, &slot, &flags);
    assert_capture_contains("TGT: [    1201]");
    assert_capture_contains("SRC: [       0]");
    assert_capture_contains("ALG: 0x84 KEY ID: 0x2468 MI: 0x1122334455667788");
    // A pending reset clears the live algorithm; the key ID the call named still shows, beside the algorithm the tuple
    // naming it named (issue #1063), with no MI: the MI goes with the working algorithm.
    crypto.algid = 0U;
    crypto.kid = 0U;
    crypto.received = 0U;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    reset_printw_capture();
    DSD_MEMSET(&flags, 0, sizeof(flags));
    ui_render_slot_header_line(state, &slot, &flags);
    ui_render_slot_vxtra_line(&no_opts, state, &slot, &flags);
    assert_capture_contains("ALG: 0x84 KEY ID: 0x2468");
    assert(strstr(g_printw_capture, "MI:") == NULL);
    // The same call returned to clear (a forced-clear restart): its retained key ID is no longer shown.
    crypto.classification = DSD_CALL_CRYPTO_CLEAR;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    reset_printw_capture();
    DSD_MEMSET(&flags, 0, sizeof(flags));
    ui_render_slot_vxtra_line(&no_opts, state, &slot, &flags);
    assert(strstr(g_printw_capture, "KEY ID") == NULL);
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    crypto.algid = 0x84U;
    crypto.kid = 0x2468U;
    crypto.received = DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    reset_printw_capture();
    DSD_MEMSET(&flags, 0, sizeof(flags));
    ui_render_slot_header_line(state, &slot, &flags);
    ui_render_slot_vxtra_line(&no_opts, state, &slot, &flags);
    assert_capture_contains("ALG: 0x84 KEY ID: 0x2468 MI: 0x1122334455667788");
    assert(strstr(g_printw_capture, "UNKNOWN") == NULL);
    assert(strstr(g_printw_capture, "ENC?") == NULL);
    assert(strstr(g_printw_capture, "Freq:") == NULL);
    assert(strstr(g_printw_capture, "[GROUP]") == NULL);
    assert(strstr(g_printw_capture, "P25 VOICE") == NULL);
    assert_capture_contains(" | VOICE");

    /* Issue #637: a call the receive policy rejects shows no identity here, as the shared call view hides it. */
    static dsd_opts rejecting;
    DSD_MEMSET(&rejecting, 0, sizeof rejecting);
    assert(dsd_receive_edit_parse(&rejecting.receive, DSD_RECEIVE_NAC, 1, "", "293", "", NULL, 0) == 0);
    state->p2_cc = 0x293; /* A Phase 2 call: its NAC is the one proven on the carrier. */
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    dsd_call_state_refresh_receive(&rejecting, state, 0U);
    ui_slot_view rejected = ui_build_slot_view(&rejecting, state, 0);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&rejecting, state, &rejected);
    assert(strstr(g_printw_capture, "1201") == NULL);
    DSD_MEMSET(&rejecting.receive, 0, sizeof rejecting.receive);
    /* A service name the policy gives the admitted call names it in the call line, as in the shared call view. */
    assert(dsd_receive_names_parse("--nac-name 293=Fire", &rejecting.receive.names, NULL, 0) == 0);
    dsd_call_state_refresh_receive(&rejecting, state, 0U);
    ui_slot_view named = ui_build_slot_view(&rejecting, state, 0);
    reset_printw_capture();
    ui_render_slot_dxtra_line(state, &named, 1);
    assert_capture_contains("[Fire]");
    DSD_MEMSET(&rejecting.receive, 0, sizeof rejecting.receive);
    dsd_call_state_refresh_receive(&rejecting, state, 0U);
    state->p2_cc = 0;
    state->p2_cc_verified = 0U;
    state->p2_proven_nac = -1;

    state->dmrburstR = 21;
    ui_slot_view idle_companion = ui_build_slot_view(&no_opts, state, 1);
    assert(idle_companion.canonical_p25 == 0);
    assert(idle_companion.call.phase == DSD_CALL_PHASE_IDLE);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&no_opts, state, &idle_companion);
    assert_capture_contains("TGT: [        ] SRC: [        ]");
    assert(strstr(g_printw_capture, "9999") == NULL);
    assert(strstr(g_printw_capture, "8888") == NULL);

    const uint64_t now_ms = (uint64_t)(dsd_decode_now_mono_s() * 1000.0);
    dsd_call_observation old_activity = observation;
    old_activity.ota_target_id = 100U;
    old_activity.policy_target_id = 100U;
    dsd_call_observation fresh_activity = observation;
    fresh_activity.ota_target_id = 200U;
    fresh_activity.policy_target_id = 200U;
    assert(dsd_recent_activity_publish(state, 0U, &old_activity, "old TG: 100; ", now_ms - 4000U) == 1);
    assert(dsd_recent_activity_publish(state, 1U, &fresh_activity, "fresh TG: 200; ", now_ms - 1000U) == 1);
    reset_printw_capture();
    ui_render_active_channel_list(&no_opts, state, 31U);
    assert(strstr(g_printw_capture, "old") == NULL);
    assert_capture_contains("fresh TG: 200");
    reset_printw_capture();
    ui_render_p25_dmr_active_channels_line(&no_opts, state);
    assert_capture_contains("|        | fresh TG: 200");
    assert(strstr(g_printw_capture, "RECENT") == NULL);

    dsd_call_observation data_observation = observation;
    data_observation.kind = DSD_CALL_KIND_DATA;
    data_observation.ota_target_id = 2202U;
    data_observation.policy_target_id = 2202U;
    data_observation.observed_m = 1.5;
    assert(dsd_call_state_observe(state, &data_observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    assert(slot.canonical_p25 == 1);
    assert(slot.burst == 6);
    assert(strcmp(slot.call_banner, " Data") == 0);

    assert(dsd_call_state_end(state, 0U, 2.0) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    assert(slot.call.phase == DSD_CALL_PHASE_ENDED);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&no_opts, state, &slot);
    assert_capture_contains("TGT: [        ] SRC: [        ]");
    assert(strstr(g_printw_capture, "1201") == NULL);

    state->dmrburstL = 25;
    state->payload_algid = 0x84;
    state->payload_keyid = 0x2468;
    state->payload_miP = 0x1122334455667788ULL;
    slot = ui_build_slot_view(&no_opts, state, 0);
    assert(slot.canonical_p25 == 0);
    assert(slot.call.phase == DSD_CALL_PHASE_ENDED);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&no_opts, state, &slot);
    assert_capture_contains("HDU");
    assert_capture_contains("ALG: 0x84 KEY ID: 0x2468 MI: 0x1122334455667788");

    static dsd_opts tuned_opts;
    DSD_MEMSET(&tuned_opts, 0, sizeof(tuned_opts));
    tuned_opts.trunk_enable = 1;
    tuned_opts.trunk_is_tuned = 1;
    state->trunk_vc_freq[0] = 851025000L;
    reset_printw_capture();
    ui_render_p25_dmr_tuned_freq_line(&tuned_opts, state);
    assert_capture_contains("Frequency: 851.025000 MHz");

    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->dmrburstL = 21;
    observation.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 4321U;
    observation.policy_target_id = 4321U;
    observation.ota_source_id = 8765U;
    observation.frequency_hz = 0;
    observation.observed_m = 3.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    slot = ui_build_slot_view(&no_opts, state, 0);
    assert(slot.canonical_p25 == 0);
    assert(slot.target == 4321);
    assert(slot.source == 8765);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&no_opts, state, &slot);
    assert_capture_contains("TGT: [    4321]");
    assert_capture_contains("SRC: [    8765]");
    dsd_state_ext_free_all(state);
    free(state);
}

/* Offset of the separator that precedes the burst/DUID indicator on a slot
   header line. The whole point of the fixed status column is that this offset
   does not move when optional call tags or banner text appear. */
static size_t
capture_burst_separator_offset(void) {
    const char* separator = strstr(g_printw_capture, " | ");
    assert(separator != NULL);
    return (size_t)(separator - g_printw_capture);
}

static void
capture_slot_header_line(dsd_state* state, int slot_index) {
    ui_slot_view slot = ui_build_slot_view(&(dsd_opts){0}, state, slot_index);
    ui_slot_render_flags flags = {0};
    reset_printw_capture();
    ui_render_slot_header_line(state, &slot, &flags);
}

static void
test_slot_header_burst_column_is_fixed(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_P25P2_POS;
    state->lastsynctype = DSD_SYNC_P25P2_POS;

    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_P25P2_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 1201U;
    observation.policy_target_id = 1201U;
    observation.ota_source_id = 404U;
    observation.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);

    capture_slot_header_line(state, 0);
    assert_capture_contains(" | VOICE");
    const size_t baseline_offset = capture_burst_separator_offset();

    // A grant carrying a priority must not push the burst indicator out of column.
    observation.has_service_metadata = 1U;
    observation.priority = 3U;
    observation.observed_m = 1.2;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    capture_slot_header_line(state, 0);
    assert_capture_contains("[PR:3]");
    assert_capture_contains(" | VOICE");
    assert(capture_burst_separator_offset() == baseline_offset);

    // Emergency is reported once, by the [EM] tag; the banner must not repeat it.
    observation.emergency = 1U;
    observation.observed_m = 1.4;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    capture_slot_header_line(state, 0);
    assert_capture_contains("[EM][PR:3]");
    assert(strstr(g_printw_capture, "Emergency") == NULL);
    assert(capture_burst_separator_offset() == baseline_offset);

    // A longer banner (encrypted) shares the same column budget.
    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x84U;
    crypto.kid = 0x2468U;
    crypto.observed_m = 1.5;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) == 1);
    capture_slot_header_line(state, 0);
    assert_capture_contains("Group Encrypted");
    assert(capture_burst_separator_offset() == baseline_offset);

    // The idle-slot placeholder lands on the same column as a live call.
    state->dmrburstR = 21;
    capture_slot_header_line(state, 1);
    assert_capture_contains("TGT: [        ] SRC: [        ]");
    assert(capture_burst_separator_offset() == baseline_offset);

    // A roaming radio shown by its home identity, wider than the ID field, keeps the column too.
    dsd_call_observation roam = {0};
    roam.protocol = DSD_SYNC_P25P2_POS;
    roam.slot = 1U;
    roam.kind = DSD_CALL_KIND_GROUP_VOICE;
    roam.ota_target_id = 1202U;
    roam.policy_target_id = 1202U;
    roam.observed_m = 1.6;
    assert(dsd_call_state_observe(state, &roam, DSD_CALL_BOUNDARY_BEGIN) == 1);
    const dsd_call_source_home home = {.wacn = 0xABCDEU, .sysid = 0x2A7U, .unit = 1234567U, .valid = 1U};
    assert(dsd_call_state_note_source_home(state, 1U, DSD_SYNC_P25P2_POS, &home, NULL) == 1);
    capture_slot_header_line(state, 1);
    assert_capture_contains("SRC: [1234567@2A7]");
    assert(capture_burst_separator_offset() == baseline_offset);

    dsd_state_ext_free_all(state);
    free(state);
}

/* The NXDN line shows NXDN's untagged early alias, and tagged text only on the NXDN call it was published for: never a
   P25 call's alias the slot still holds after the decoder moved to NXDN. */
static void
test_nxdn_line_alias_belongs_to_an_nxdn_call(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_P25P1_POS;
    obs.slot = 0U;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1201U;
    obs.policy_target_id = 1201U;
    obs.ota_source_id = 404U;
    obs.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    DSD_SNPRINTF(state->generic_talker_alias[0], sizeof state->generic_talker_alias[0], "%s", "P25NAME");
    state->generic_talker_alias_epoch[0] = call.epoch;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    assert(strcmp(ui_nxdn_alias_text(opts, state), "") == 0);

    obs.protocol = DSD_SYNC_NXDN_POS;
    obs.observed_m = 2.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    state->generic_talker_alias_epoch[0] = call.epoch;
    assert(strcmp(ui_nxdn_alias_text(opts, state), "P25NAME") == 0);
    state->generic_talker_alias_epoch[0] = 0U;
    assert(strcmp(ui_nxdn_alias_text(opts, state), "P25NAME") == 0);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Slot @p slot's D XTRA line, as rendered. */
static void
capture_dxtra_line(const dsd_opts* opts, const dsd_state* state, int slot) {
    const ui_slot_view view = ui_build_slot_view(opts, state, slot);
    reset_printw_capture();
    ui_render_slot_dxtra_line(state, &view, 0);
}

/* The D XTRA line shows a P25 call's own live position, on its own slot and only on that call: never the text a data
   packet left there, never while the receive policy withholds the call. A DMR call shows the slot's decoded text as
   before. */
static void
test_dxtra_line_live_position(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_P25P2_POS;
    state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->dmrburstL = 21;
    state->dmrburstR = 21;
    for (int slot = 0; slot < 2; slot++) {
        DSD_SNPRINTF(state->dmr_embedded_gps[slot], sizeof state->dmr_embedded_gps[slot], "%s", "LIP: packet");
    }
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_P25P2_POS;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1201U;
    obs.policy_target_id = 1201U;
    obs.ota_source_id = 404U;
    obs.observed_m = 1.0;
    for (uint8_t slot = 0U; slot < 2U; slot++) {
        obs.slot = slot;
        assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    }
    capture_dxtra_line(&opts, state, 0);
    assert(strstr(g_printw_capture, "LIP") == NULL);

    const dsd_gps_report_ctx report = {
        .source_id = 404U, .protocol = DSD_SYNC_P25P2_POS, .pos_verified = 1U, .source_verified = 1U};
    assert(dsd_p25_live_position_bind(state, &report, "(22.500000, 45.000000)") == 1);
    capture_dxtra_line(&opts, state, 0);
    assert_capture_contains("| D XTRA | (22.500000, 45.000000) ");
    capture_dxtra_line(&opts, state, 1);
    assert(strstr(g_printw_capture, "22.5") == NULL && strstr(g_printw_capture, "LIP") == NULL);

    /* A call the receive policy rejects shows none of it. */
    static dsd_opts rejecting;
    DSD_MEMSET(&rejecting, 0, sizeof rejecting);
    assert(dsd_receive_edit_parse(&rejecting.receive, DSD_RECEIVE_NAC, 1, "", "293", "", NULL, 0) == 0);
    state->p2_cc = 0x293;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    dsd_call_state_refresh_receive(&rejecting, state, 0U);
    capture_dxtra_line(&rejecting, state, 0);
    assert(strstr(g_printw_capture, "22.5") == NULL && strstr(g_printw_capture, "LIP") == NULL);
    dsd_call_state_refresh_receive(&opts, state, 0U);
    capture_dxtra_line(&opts, state, 0);
    assert_capture_contains("(22.500000, 45.000000)");

    /* The next radio's call, then a DMR call. */
    obs.slot = 0U;
    obs.ota_source_id = 405U;
    obs.observed_m = 2.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_CONTINUE) == 1);
    capture_dxtra_line(&opts, state, 0);
    assert(strstr(g_printw_capture, "22.5") == NULL);
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.observed_m = 3.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    state->dmrburstL = 16;
    capture_dxtra_line(&opts, state, 0);
    assert_capture_contains("| D XTRA | LIP: packet ");
    dsd_state_ext_free_all(state);
    free(state);
}

static void
test_slot_header_id_highlight_is_balanced(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->synctype = DSD_SYNC_P25P2_POS;
    state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->carrier = 1;

    dsd_call_observation observation = {0};
    observation.protocol = DSD_SYNC_P25P2_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 1201U;
    observation.policy_target_id = 1201U;
    observation.ota_source_id = 404U;
    observation.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);

    // Voice burst: IDs are not highlighted, but the section colour is still restored.
    ui_slot_view slot = ui_build_slot_view(&(dsd_opts){0}, state, 0);
    assert(slot.burst == 21);
    ui_slot_render_flags flags = {0};
    reset_color_trace();
    ui_render_slot_header_line(state, &slot, &flags);
    assert(strcmp(g_color_trace, "+3") == 0);

    // Non-voice burst with resolved IDs: the highlight is turned on and off again.
    dsd_call_observation data_observation = observation;
    data_observation.kind = DSD_CALL_KIND_DATA;
    data_observation.ota_target_id = 2202U;
    data_observation.policy_target_id = 2202U;
    data_observation.observed_m = 2.0;
    assert(dsd_call_state_observe(state, &data_observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    slot = ui_build_slot_view(&(dsd_opts){0}, state, 0);
    assert(slot.burst == 6);
    reset_color_trace();
    ui_render_slot_header_line(state, &slot, &flags);
    assert(strcmp(g_color_trace, "+2-2+3") == 0);

    // Without carrier there is nothing to highlight and the idle section colour applies.
    state->carrier = 0;
    reset_color_trace();
    ui_render_slot_header_line(state, &slot, &flags);
    assert(strcmp(g_color_trace, "+4") == 0);

    dsd_state_ext_free_all(state);
    free(state);
}

static void
test_live_protocol_panels_ignore_ended_call_identity(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    dsd_call_observation observation = {
        .protocol = DSD_SYNC_DSTAR_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_VOICE,
        .ota_target_id = 424242U,
        .ota_source_id = 434343U,
        .observed_m = 1.0,
    };
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", "STALE-DST");
    DSD_SNPRINTF(observation.source_text, sizeof(observation.source_text), "%s", "STALE-SRC");
    DSD_SNPRINTF(observation.route_text[0], sizeof(observation.route_text[0]), "%s", "STALE-RPT1");
    DSD_SNPRINTF(observation.route_text[1], sizeof(observation.route_text[1]), "%s", "STALE-RPT2");
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);

    ncurses_last_synctype = DSD_SYNC_DSTAR_VOICE_POS;
    reset_printw_capture();
    ui_render_call_info_dstar(state);
    assert_capture_contains("STALE-DST");
    assert_capture_contains("STALE-SRC");
    assert(dsd_call_state_end(state, 0U, 2.0) == 1);

    reset_printw_capture();
    ui_render_call_info_dstar(state);
    assert(strstr(g_printw_capture, "STALE-") == NULL);
    assert_capture_contains("DEST: unknown");
    assert_capture_contains("SRC: unknown");

    ncurses_last_synctype = DSD_SYNC_M17_STR_POS;
    reset_printw_capture();
    ui_render_call_info_m17(state);
    assert(strstr(g_printw_capture, "STALE-") == NULL);
    assert(strstr(g_printw_capture, "424242") == NULL);
    assert(strstr(g_printw_capture, "434343") == NULL);

    reset_printw_capture();
    ui_print_ysf_call_routes(state);
    assert(strstr(g_printw_capture, "STALE-") == NULL);
    assert_capture_contains("DST: unknown SRC: unknown");

    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&(dsd_opts){0}, state);
    assert(strstr(g_printw_capture, "424242") == NULL);
    assert(strstr(g_printw_capture, "434343") == NULL);
    assert_capture_contains("TGT: [    0]");
    assert_capture_contains("SRC: [    0]");

    ncurses_last_synctype = DSD_SYNC_DPMR_FS1_POS;
    reset_printw_capture();
    ui_render_call_info_dpmr(&(dsd_opts){0}, state);
    assert(strstr(g_printw_capture, "STALE-") == NULL);
    assert_capture_contains("TGT: [unknown] SRC: [unknown]");

    dsd_state_ext_free_all(state);
    free(state);
}

/* Between transmissions the DMR colour code is back at 16 and the dPMR one at -1, "nothing decoded" (issue #575): the
   panels print "--" there, as the NXDN RAN line does, rather than the sentinel. */
static void
test_colour_code_sentinels_print_as_unknown(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    state->dmr_rest_channel = -1;

    /* From the received identity: the decoder's sentinel or a value no message on this carrier carried is none. */
    state->dmr_color_code = 16U;
    ncurses_last_synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_contains("DMR BS - DCC: --;");
    assert(strstr(g_printw_capture, "16") == NULL);
    state->dmr_color_code = 7U;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_contains("DMR BS - DCC: --;");

    ncurses_last_synctype = DSD_SYNC_DMR_MS_VOICE;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_contains("DMR MS - DCC: --;");
    assert(strstr(g_printw_capture, "16") == NULL);

    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 0U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_contains("DMR MS - DCC: 00;");
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 15U);
    ncurses_last_synctype = DSD_SYNC_DMR_BS_DATA_NEG;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_contains("DMR BS - DCC: 15;");

    state->dpmr_color_code = -1;
    ncurses_last_synctype = DSD_SYNC_DPMR_FS1_POS;
    reset_printw_capture();
    ui_render_call_info_dpmr(opts, state);
    assert_capture_contains("| DCC: [--] ");
    assert(strstr(g_printw_capture, "-1") == NULL);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DPMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 0U);
    reset_printw_capture();
    ui_render_call_info_dpmr(opts, state);
    assert_capture_contains("| DCC: [0] ");
    /* A sync loss resets the decoder's colour code; the record keeps it, as the System line shows it. */
    state->dpmr_color_code = -1;
    dsd_rxid_mark_stale(state);
    reset_printw_capture();
    ui_render_call_info_dpmr(opts, state);
    assert_capture_contains("| DCC: [0] ");
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DPMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 63U);
    reset_printw_capture();
    ui_render_call_info_dpmr(opts, state);
    assert_capture_contains("| DCC: [63] ");

    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* An encryption-lockout-suppressed P25p2 companion (canonical call ended by
   lockout, crypto BLOCKED, MAC repeats keeping the raw burst hint on
   MAC_ACTIVE and ESS repeats keeping ALG/KID/MI current) renders as an idle
   slot: no VOICE status, no crypto line, blank identity. Follow mode keeps
   the raw rendering. */
static void
test_lockout_suppressed_companion_slot_renders_idle(void) {
    static dsd_opts lockout_opts;
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    DSD_MEMSET(&lockout_opts, 0, sizeof(lockout_opts));
    lockout_opts.trunk_enable = 1;
    lockout_opts.trunk_tune_enc_calls = 0;

    state->synctype = DSD_SYNC_P25P2_POS;
    state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->carrier = 1;
    state->dmrburstR = 21; /* MAC_ACTIVE repeat after lockout ended the call */
    state->payload_algidR = 0x84;
    state->payload_keyidR = 0x026C;
    state->payload_miN = 0x1122334455667788ULL;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;

    ui_slot_view slot = ui_build_slot_view(&lockout_opts, state, 1);
    assert(slot.burst == 24);
    assert(slot.payload_algid == 0);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&lockout_opts, state, &slot);
    assert(strstr(g_printw_capture, "VOICE") == NULL);
    assert(strstr(g_printw_capture, "ALG:") == NULL);
    assert(strstr(g_printw_capture, "0x84") == NULL);
    assert_capture_contains("TGT: [        ] SRC: [        ]");
    assert_capture_contains("IDLE");

    /* Follow mode (or non-trunked decode) keeps showing what the slot
       carries. */
    static dsd_opts follow_opts;
    DSD_MEMSET(&follow_opts, 0, sizeof(follow_opts));
    follow_opts.trunk_enable = 1;
    follow_opts.trunk_tune_enc_calls = 1;
    slot = ui_build_slot_view(&follow_opts, state, 1);
    assert(slot.burst == 21);
    assert(slot.payload_algid == 0x84);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(&follow_opts, state, &slot);
    assert_capture_contains("VOICE");
    assert_capture_contains("ALG: 0x84");

    dsd_state_ext_free_all(state);
    free(state);
}

/* Voice-gated scan (#381): with the gate on, both scan rows name the gate
 * phase; with it off, both rows stay byte-identical to their ungated shape.
 * Function-static fixtures keep the neighbour captures green on their own,
 * and the gate is left off here as well so nothing leaks past this test. */
static void
test_scan_voice_gate_status_rendering(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();

    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.lcn_freq_count = 1;
    state.lcn_freq_roll = 1;
    state.trunk_lcn_freq[0] = 462012500;

    /* Gate off: the -Y row is exactly the ungated capture. */
    opts.scan_voice_only = 0;
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_VOICE;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec\n");

    /* Gate on: each phase names itself after the fixed fields. */
    opts.scan_voice_only = 1;
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz Voice: QUALIFY      Hangtime: 2.00 sec\n");
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_VOICE;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz Voice: VOICE        Hangtime: 2.00 sec\n");
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_TAIL;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz Voice: TAIL         Hangtime: 2.00 sec\n");
    /* Gate on but the phase not yet published (OFF): nothing is printed. */
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz                     Hangtime: 2.00 sec\n");

    /* The trunk-scan row carries the same suffix, ahead of HOLD. */
    opts.scanner_mode = 0;
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    state.trunk_scan_rotation_ordinal = 3;
    state.trunk_scan_rotation_count = 6;

    opts.scan_voice_only = 0;
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_VOICE;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)                Target: county-p25\n");

    opts.scan_voice_only = 1;
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_QUALIFY;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) Voice: QUALIFY                Target: county-p25\n");
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_VOICE;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) Voice: VOICE                  Target: county-p25\n");
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_TAIL;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6) Voice: TAIL                   Target: county-p25\n");
    /* A trunked target leaves the phase OFF: gate on, but no marker. */
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    reset_printw_capture();
    ui_render_trunk_scan_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)                               Target: county-p25\n");

    opts.scan_voice_only = 0;
    state.scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    reset_lcn_name_stub();
}

static void
test_source_alias_rendering(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state && opts);
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1234;
    obs.policy_target_id = 1234;
    obs.ota_source_id = 1234;
    obs.observed_m = 1.0;
    state->synctype = obs.protocol;
    state->lastsynctype = obs.protocol;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    const char* names[] = {"Unit", "1234567890123456789012345678901234567890123456789", NULL};
    size_t baseline = 0;
    for (size_t i = 0; i < 3; ++i) {
        g_source_alias_stub = names[i];
        ui_slot_view slot = ui_build_slot_view(opts, state, 0);
        reset_printw_capture();
        ui_render_p25_dmr_slot_block(opts, state, &slot);
        assert_capture_contains("[Dispatch][A]");
        if (names[i]) {
            assert_capture_contains(names[i]);
        }
        size_t offset = capture_burst_separator_offset();
        if (i == 0) {
            baseline = offset;
        } else {
            assert(offset == baseline);
        }
        slot = ui_build_slot_view(opts, state, 1);
        reset_printw_capture();
        ui_render_p25_dmr_slot_block(opts, state, &slot);
        assert(capture_burst_separator_offset() == baseline);
        if (names[i]) {
            assert(strstr(g_printw_capture, names[i]) == NULL);
        }
    }
    g_source_alias_stub = "Radio alias";
    obs.protocol = DSD_SYNC_NXDN_POS;
    obs.observed_m = 2.0;
    state->lastsynctype = obs.protocol;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&(dsd_opts){0}, state);
    assert_capture_contains("[Dispatch][A]");
    assert_capture_contains("[Radio alias]");
    g_source_alias_stub = NULL;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #773 D4: a group call's target is labelled by the row that decides the talkgroup (a range here), a private
 * call's target as a radio; never the other way round. */
static void
test_target_labels_follow_call_kind(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state && opts);
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1250;
    obs.policy_target_id = 1250;
    obs.ota_source_id = 99;
    obs.observed_m = 1.0;
    state->synctype = obs.protocol;
    state->lastsynctype = obs.protocol;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    ui_slot_view slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(opts, state, &slot);
    assert_capture_contains("[Ops][A]");

    /* A private call to 1234: the radio's label, not the talkgroup row that shares its ID. */
    g_source_alias_stub = "Radio 1234";
    obs.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    obs.ota_target_id = 1234;
    obs.policy_target_id = 1234;
    obs.observed_m = 2.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_p25_dmr_slot_block(opts, state, &slot);
    assert_capture_contains("[Radio 1234]");
    assert(strstr(g_printw_capture, "Dispatch") == NULL);

    obs.protocol = DSD_SYNC_NXDN_POS;
    obs.observed_m = 3.0;
    state->synctype = obs.protocol;
    state->lastsynctype = obs.protocol;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&(dsd_opts){0}, state);
    assert_capture_contains("[Radio 1234]");
    assert(strstr(g_printw_capture, "Dispatch") == NULL);
    g_source_alias_stub = NULL;

    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1250;
    obs.policy_target_id = 1250;
    obs.observed_m = 4.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&(dsd_opts){0}, state);
    assert_capture_contains("[Ops][A]");

    obs.protocol = DSD_SYNC_EDACS_POS;
    obs.channel = 5U;
    reset_printw_capture();
    ui_render_edacs_channel_label(state, &obs);
    assert_capture_contains("[Ops][A]");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
test_voice_average_units(void) {
    static dsd_opts opts;
    static dsd_state state;
    g_voice_average_valid = 1;
    reset_printw_capture();
    ui_render_voice_error_single_slot(&opts, &state, 0, 0);
    assert_capture_contains("Avg errs/frame: 2.5");
    assert(strchr(g_printw_capture, '%') == NULL);
    g_voice_average_valid = 0;
}

/* Issue #1122: the counts print whole. A frame can count more than 15 errors (27 in a YSF V/D type 2 block, more in a
   P25 Phase 1 frame), and the row kept a count's last hex digit alone: 16 errors read as none, 27 as 11. */
static void
test_voice_error_counts_print_whole(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    assert(opts != NULL && state != NULL);
    state->errs = 16;
    state->errs2 = 27;
    state->errsR = 15;
    state->errs2R = 184;

    reset_printw_capture();
    ui_render_voice_error_single_slot(opts, state, 0, 0);
    assert_capture_contains("[10][1B]");
    reset_printw_capture();
    ui_render_voice_error_single_slot(opts, state, 0, 1);
    assert_capture_contains("[F][B8]");

    reset_printw_capture();
    ui_render_voice_error_dual_slot(opts, state, 0);
    assert_capture_contains("[10][1B] Slot 1 (1)");
    assert_capture_contains("[F][B8] Slot 2 (2)");
    free(state);
    free(opts);
}

/* One published stay, stamped the way the decoder stamps it: an absolute monotonic
   deadline, or a negative one when nothing is counting down. */
static void
seed_scan_timing(dsd_state* state, uint8_t reason, uint8_t conventional, double deadline_m, uint32_t span_ms,
                 uint32_t dwell_ms, uint32_t hold_ms) {
    DSD_MEMSET(&state->scan_timing, 0, sizeof(state->scan_timing));
    /* A zeroed block leaves visit_deadline_m at 0.0, which reads as a per-visit deadline
       at monotonic 0 -- long past. The decoder never publishes that: an unanchored cap is
       negative (#507), so the seed says so too. */
    state->scan_timing.visit_deadline_m = -1.0;
    state->scan_timing.reason = reason;
    state->scan_timing.conventional = conventional;
    state->scan_timing.started_m = (deadline_m >= 0.0) ? deadline_m - ((double)span_ms / 1000.0) : -1.0;
    state->scan_timing.deadline_m = deadline_m;
    state->scan_timing.span_ms = span_ms;
    state->scan_timing.dwell_ms = dwell_ms;
    state->scan_timing.hold_ms = hold_ms;
}

/* The per-visit cap on top of a published stay (issue #507): its own seed because the cap
   is anchored at parking and rides whatever reason happens to be holding the row. */
static void
seed_visit(dsd_state* state, uint32_t limit_ms, double visit_deadline_m) {
    state->scan_timing.visit_limit_ms = limit_ms;
    state->scan_timing.visit_deadline_m = visit_deadline_m;
}

/* The Scan Timing row at monotonic 100 s, drawn through the row writer on a panel @p cols wide: 1 and the bytes in
   the capture when there is a row, 0 and nothing drawn when there is none. */
static int
render_scan_timing_at(const dsd_opts* opts, const dsd_state* state, int cols) {
    ui_row row;
    ui_row_begin(&row, cols, 0);
    reset_printw_capture();
    if (ui_format_scan_timing_row(opts, state, 100.0, &row) != 1) {
        return 0;
    }
    ui_row_end(&row);
    return 1;
}

/* The formatter is pure and takes the clock, so a golden can be the exact bytes rather
   than a substring: the Qt panel renders the same grammar from the same view. */
static void
assert_scan_timing_row(const dsd_opts* opts, const dsd_state* state, const char* expected) {
    assert(render_scan_timing_at(opts, state, 400) == 1);
    char want[256];
    DSD_SNPRINTF(want, sizeof want, "%s\n", expected);
    if (strcmp(g_printw_capture, want) != 0) {
        DSD_FPRINTF(stderr, "scan timing '%s', want '%s'\n", g_printw_capture, want);
        assert(0);
    }
}

static void
test_scan_timing_row_phrases(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;
    opts.trunk_hangtime = 2.0f;

    /* Trunked rows carry no conventional activity hold, so none is printed beside them. */
    seed_scan_timing(&state, DSD_SCAN_STAY_RETUNE_RETRY, 0U, 102.0, 2000U, 3000U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Retune retry        2.0s/  2.0s  dwell 3.0s (suspended)");

    seed_scan_timing(&state, DSD_SCAN_STAY_CC_ACQUIRE, 0U, -1.0, 0U, 3000U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Acquiring control                dwell 3.0s (suspended)");

    /* -t is what ends a followed call, so it is the budget named beside the dwell. */
    seed_scan_timing(&state, DSD_SCAN_STAY_CALL_FOLLOW, 0U, -1.0, 0U, 3000U, 0U);
    state.scan_timing.hang_ms = 2000U;
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Following call                   dwell 3.0s (suspended)  hang 2.0s");

    seed_scan_timing(&state, DSD_SCAN_STAY_MANUAL_HOLD, 0U, -1.0, 0U, 3000U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Manual hold                      dwell 3.0s (paused)");

    /* Conventional rows add the effective activity hold, except where that hold is
       already the window counting down. */
    seed_scan_timing(&state, DSD_SCAN_STAY_RETUNE_PENDING, 1U, -1.0, 0U, 3000U, 1200U);
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Retune pending                   dwell 3.0s (suspended)  hold 1.2s");

    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          1.8s/  3.0s  hold 2.0s");
    /* The same 1855 ms fixture as Qt: both surfaces truncate to tenths. */
    state.scan_timing.deadline_m = 101.855;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          1.8s/  3.0s  hold 2.0s");

    seed_scan_timing(&state, DSD_SCAN_STAY_VOICE, 1U, 101.2, 2000U, 3000U, 2000U);
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_VOICE;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Voice               1.2s/  2.0s  dwell 3.0s (suspended)");

    /* Both voice-gate variants: the same reason reads differently once the gate says
       where in a transmission the hold is. */
    seed_scan_timing(&state, DSD_SCAN_STAY_ACTIVITY_HOLD, 1U, 101.5, 2000U, 3000U, 2000U);
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_OFF;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Activity hold       1.5s/  2.0s  dwell 3.0s (suspended)");
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_TAIL;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Voice tail          1.5s/  2.0s  dwell 3.0s (suspended)");

    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 100.6, 1000U, 1000U, 2000U);
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_OFF;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          0.6s/  1.0s  hold 2.0s");
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_QUALIFY;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Qualify             0.6s/  1.0s  hold 2.0s");

    /* The -Y legacy rule: -t since the last sync is the whole stay, with no dwell or hold
       of its own to state. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.scan_voice_gate_phase = DSD_SCAN_VOICE_GATE_OFF;
    seed_scan_timing(&state, DSD_SCAN_STAY_HANGTIME, 1U, 101.4, 3000U, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Hangtime            1.4s/  3.0s");
    seed_scan_timing(&state, DSD_SCAN_STAY_HANGTIME, 1U, 172901.0, 172801000U, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Hangtime           48.0h/ 48.0h");
    seed_scan_timing(&state, DSD_SCAN_STAY_HANGTIME, 1U, 1.0e9, UINT32_MAX, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Hangtime           1193h/ 1193h");

    /* Nothing has synced on this row yet: the reason holds, the countdown has no anchor
       to run from, and an unanchored timer is left off rather than shown as zero. */
    seed_scan_timing(&state, DSD_SCAN_STAY_HANGTIME, 1U, -1.0, 0U, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Hangtime");

    /* Issue #526: an analog row's carrier holds it. On -Y it restarts the hangtime window; on a
       trunk-scan nfm-conventional target it restarts the activity hold and suspends the dwell. */
    seed_scan_timing(&state, DSD_SCAN_STAY_CARRIER, 1U, 101.9, 2000U, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Carrier             1.9s/  2.0s");
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_CARRIER, 1U, 101.2, 1200U, 3000U, 1200U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Carrier             1.2s/  1.2s  dwell 3.0s (suspended)");
    /* Issue #527: the same carrier while the tone policy is still checking it: no activity, so no window of its own,
       and no budget reads as suspended beneath it. */
    seed_scan_timing(&state, DSD_SCAN_STAY_TONE_PENDING, 1U, -1.0, 0U, 3000U, 1200U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Tone check");
    /* Issue #697: -Y with no channel map imported stays where it is, so nothing counts down. */
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.scanner_mode = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_NO_LIST, 1U, -1.0, 0U, 0U, 0U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No channel map");
}

/* The decoder decides when the receiver moves. A poll that lands after the deadline is a
   frame late, not a scanner that overstayed, so the row floors at zero instead of
   reporting a negative age that wrapped through an unsigned. */
static void
test_scan_timing_row_clamps_expired_timers(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 95.0, 3000U, 3000U, 2000U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          0.0s/  3.0s  hold 2.0s");
}

/* The per-visit cap closes the row (issue #507): the widest budget, and the only one that
   can read as a word instead of a countdown. Two spaces before it, like every other group,
   and one decimal place, like every other number. */
static void
test_scan_timing_row_visit_cap(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;

    /* No cap configured: the row is byte-for-byte the one #510 pinned. */
    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          1.8s/  3.0s  hold 2.0s");

    /* A cap counting down against the same clock as the window above it. */
    seed_visit(&state, 20000U, 112.3);
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Idle dwell          1.8s/  3.0s  Visit:  12.3s/ 20.0s  hold 2.0s");

    /* A poll that lands after the cap floors at zero rather than wrapping, the same rule
       the window countdown follows. */
    seed_visit(&state, 20000U, 97.5);
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Idle dwell          1.8s/  3.0s  Visit:   0.0s/ 20.0s  hold 2.0s");

    /* A hold suspends the cap: there is no deadline to count from, and printing 0.0s would
       read as a visit that just ran out. */
    seed_scan_timing(&state, DSD_SCAN_STAY_MANUAL_HOLD, 1U, -1.0, 0U, 3000U, 0U);
    seed_visit(&state, 20000U, -1.0);
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Manual hold                      Visit: paused         dwell 3.0s (paused)");

    /* The cap appears beside the published effective protocol hangtime too. */
    seed_scan_timing(&state, DSD_SCAN_STAY_CALL_FOLLOW, 0U, -1.0, 0U, 3000U, 0U);
    state.scan_timing.hang_ms = 2000U;
    seed_visit(&state, 45000U, 130.0);
    assert_scan_timing_row(
        &opts, &state,
        "| Scan Timing: Following call                   Visit:  30.0s/ 45.0s  dwell 3.0s (suspended)  hang 2.0s");
}

static void
test_scan_timing_row_is_silent_without_a_scan(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    /* No scanner is running: a publication left over from an earlier session says nothing
       about a receiver now parked by hand. */
    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert(render_scan_timing_at(&opts, &state, 400) == 0);
    assert(g_printw_capture[0] == '\0');

    /* Scanning, but nothing holds the row and nothing is published for it. */
    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_NONE, 1U, -1.0, 0U, 0U, 0U);
    assert(render_scan_timing_at(&opts, &state, 400) == 0);
    assert(g_printw_capture[0] == '\0');
}

/* The row sits directly under whichever scanner row is on screen, and there is only ever
   one of it: with both scanners running the stay belongs to the trunk-scan target. */
static void
test_scan_timing_row_placement(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    reset_lcn_name_stub();

    /* A stay with no live timer, so the rendered bytes do not depend on the wall clock
       the renderer reads for itself. */
    seed_scan_timing(&state, DSD_SCAN_STAY_MANUAL_HOLD, 1U, -1.0, 0U, 3000U, 0U);

    opts.scanner_mode = 1;
    opts.trunk_hangtime = 2.0f;
    state.lcn_freq_count = 1;
    state.lcn_freq_roll = 1;
    state.trunk_lcn_freq[0] = 462012500;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec\n"
                          "| Scan Timing: Manual hold                      dwell 3.0s (paused)\n");

    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    DSD_SNPRINTF(state.trunk_scan_active_id, sizeof(state.trunk_scan_active_id), "county-p25");
    state.trunk_scan_rotation_ordinal = 3;
    state.trunk_scan_rotation_count = 6;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Trunk Scan: (3/6)                Target: county-p25\n"
                          "| Scan Timing: Manual hold                      dwell 3.0s (paused)\n");

    opts.scanner_mode = 1;
    reset_printw_capture();
    ui_render_scanner_and_reverse_status(&opts, &state);
    assert_capture_equals("| Scan Mode: Frequency:  462.012500 MHz      Hangtime: 2.00 sec\n"
                          "| Trunk Scan: (3/6)                Target: county-p25\n"
                          "| Scan Timing: Manual hold                      dwell 3.0s (paused)\n");
}

/* A narrow terminal cuts the row instead of wrapping it: this line redraws several times
   a second as the countdown moves, and a wrapped one would push every row below it down
   by one for as long as the phrase stayed long. */
static void
test_scan_timing_row_truncates_to_panel_width(void) {
    /* The cut goldens name the ASCII marker ("..."): the writer draws "…" only where the terminal takes UTF-8, which
       depends on the platform the test runs on, so they select ASCII. */
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_RETUNE_PENDING, 1U, -1.0, 0U, 3000U, 1200U);
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: Retune pending                   dwell 3.0s (suspended)  hold 1.2s");

    g_stub_max_x = 40;
    reset_printw_capture();
    ui_render_scan_timing_row(&opts, &state);
    g_stub_max_x = 80;
    /* Cut after the last whole field that fits beside the marker; the phrase's padding is not shown before it. */
    assert_capture_equals("| Scan Timing: Retune pending...\n");
    assert(strlen(g_printw_capture) <= 40U);
    /* At 80 columns the room kept for the countdown leaves the dwell group whole and cuts the hold group. */
    g_stub_max_x = 80;
    reset_printw_capture();
    ui_render_scan_timing_row(&opts, &state);
    assert_capture_equals("| Scan Timing: Retune pending                   dwell 3.0s (suspended)...\n");
    g_unicode_stub = 1;
}

/* The silent-channel skip's status is the phrase itself (issue #834 R7): no trailing field, and every variant fits the
   phrase column, so the countdown and the budgets keep their columns, for both owners and both stays it is shown on. */
static void
test_scan_timing_row_quiet_variants(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Idle dwell          1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_CHECKING;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Quiet check         1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_NO_CHECK;
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_INPUT;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: input     1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_TUNER;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: tuner     1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_RATE;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: rate      1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_MODES;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: modes     1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_WIDTH;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: width     1.8s/  3.0s  hold 2.0s");
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_NO_WIDTH;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: width     1.8s/  3.0s  hold 2.0s");

    /* -Y: its hangtime carries the status too. */
    opts.trunk_scan_enabled = 0;
    opts.scanner_mode = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_HANGTIME, 1U, 101.4, 3000U, 0U, 0U);
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_CHECKING;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Quiet check         1.4s/  3.0s");
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_NO_CHECK;
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_MODES;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: No check: modes     1.4s/  3.0s");

    /* A stay that explains the visit keeps its own phrase. */
    seed_scan_timing(&state, DSD_SCAN_STAY_CARRIER, 1U, 101.9, 2000U, 0U, 0U);
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_NO_CHECK;
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_TUNER;
    assert_scan_timing_row(&opts, &state, "| Scan Timing: Carrier             1.9s/  2.0s");
}

/* A narrow terminal cuts the row after whole fields, and the phrase is the first field: the status survives every cut
   that keeps the row at all. ASCII output, the one-cell path a PDCurses build takes, names the "..." marker. */
static void
test_scan_timing_row_quiet_variants_cut(void) {
    g_unicode_stub = 0;
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));

    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_IDLE_DWELL, 1U, 101.8, 3000U, 3000U, 2000U);
    seed_visit(&state, 20000U, 112.3);
    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_NO_CHECK;
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_WIDTH;
    assert_scan_timing_row(&opts, &state,
                           "| Scan Timing: No check: width     1.8s/  3.0s  Visit:  12.3s/ 20.0s  hold 2.0s");
    /* The dwell unarmed after a hold's release, and the cap still paused by it: the row outgrows 80 columns. No live
       countdown either, so the rendered bytes do not hang on the clock the renderer reads for itself. */
    state.scan_timing.deadline_m = -1.0;
    seed_visit(&state, 20000U, -1.0);
    assert_scan_timing_row(
        &opts, &state, "| Scan Timing: No check: width                  Visit: paused         dwell 3.0s  hold 2.0s");

    g_stub_max_x = 80;
    reset_printw_capture();
    ui_render_scan_timing_row(&opts, &state);
    assert_capture_equals("| Scan Timing: No check: width                  Visit: paused...\n");
    assert(strlen(g_printw_capture) <= 80U);

    g_stub_max_x = 40;
    reset_printw_capture();
    ui_render_scan_timing_row(&opts, &state);
    assert_capture_equals("| Scan Timing: No check: width...\n");
    assert(strlen(g_printw_capture) <= 40U);

    state.scan_timing.quiet_status = DSD_SCAN_QUIET_STATUS_CHECKING;
    state.scan_timing.quiet_reason = DSD_SCAN_QUIET_REASON_NONE;
    reset_printw_capture();
    ui_render_scan_timing_row(&opts, &state);
    assert_capture_equals("| Scan Timing: Quiet check...\n");
    g_stub_max_x = 80;
    g_unicode_stub = 1;
}

#if defined(NCURSES_VERSION)
static void
test_scan_timing_row_real_cursor(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.trunk_scan_enabled = 1;
    seed_scan_timing(&state, DSD_SCAN_STAY_RETUNE_PENDING, 1U, -1.0, 0U, 3000U, 1200U);
    assert(render_scan_timing_at(&opts, &state, 400) == 1);
    const int len = (int)strlen(g_printw_capture) - 1;
    const int widths[] = {1, 40, len, len + 1, 80};
    FILE* input = tmpfile();
    FILE* output = tmpfile();
    assert(input && output);
    SCREEN* screen = newterm("xterm", output, input);
    assert(screen);
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); ++i) {
        g_stub_max_x = widths[i];
        g_cursor_window = newwin(4, widths[i], 0, 0);
        assert(g_cursor_window);
        reset_printw_capture();
        ui_render_scan_timing_row(&opts, &state);
        assert_window_cursor(g_cursor_window, 1, 0);
        assert(delwin(g_cursor_window) != ERR);
        g_cursor_window = NULL;
    }
    g_stub_max_x = 80;
    endwin();
    delscreen(screen);
    stdscr = NULL;
    assert(fclose(output) == 0);
    assert(fclose(input) == 0);
}
#endif

/* A TMO downlink control channel as the TETRA decoder publishes it: network known, SYSINFO and an allocation seen, and
   the cell's checked BSCH noted as received on this carrier. */
static void
tetra_publish_control_channel(dsd_state* state) {
    dsd_tetra_publication* const pub = &state->tetra_pub;
    pub->mode = DSD_TETRA_MODE_TMO_DOWNLINK;
    pub->net_known = 1U;
    pub->mcc = 262U;
    pub->mnc = 1001U;
    pub->colour = 25U;
    dsd_rxid_note_tetra_cell(state, 262U, 1001U, 25U);
    pub->air_encryption = DSD_TETRA_AIR_ENC_CLEAR;
    pub->cc_known = 1U;
    pub->cc_carrier = 321U;
    pub->cc_freq_hz = 392012500U;
}

/* The TETRA rows come from the shared view, from the snapshot alone: no protocol call, no environment. They show only
   while the TETRA preset runs and the publication holds a working mode, and a terminal without UTF-8 gets ASCII. */
static void
test_tetra_rows_follow_the_view(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);
    ui_tetra_lines lines;

    tetra_publish_control_channel(state);
    assert(ui_format_tetra_lines(opts, state, &lines) == 0); /* not the TETRA preset */
    opts->frame_tetra = 1;
    g_unicode_stub = 1;
    assert(ui_format_tetra_lines(opts, state, &lines) == 3);
    assert(strcmp(lines.text[0], "TETRA: TMO downlink \xC2\xB7 clear") == 0);
    assert(strcmp(lines.text[1], "Network: MCC 262 \xC2\xB7 MNC 1001 \xC2\xB7 CC 25") == 0);
    assert(strcmp(lines.text[2], "Control: carrier 321 \xC2\xB7 392.0125 MHz") == 0);

    opts->trunk_enable = 1;
    state->tetra_pub.trunk_state = DSD_TETRA_TRUNK_ON_TRAFFIC;
    state->tetra_pub.traffic_valid = 1U;
    state->tetra_pub.traffic_carrier = 654U;
    state->tetra_pub.traffic_slots = 0x0AU; /* timeslots 1 and 3 */
    state->tetra_pub.traffic_freq_hz = 392125000U;
    state->tetra_pub.mm_status_valid = 1U;
    state->tetra_pub.mm_status_code = 7U;
    state->tetra_pub.codec_status = DSD_TETRA_CODEC_DECODE_ERRORS;
    state->tetra_pub.aie = DSD_TETRA_AIE_AVAILABLE;
    state->tetra_pub.sec_known = 1U;
    state->tetra_pub.sec_sckn = 3U;
    state->tetra_pub.key_kind = DSD_TETRA_KEY_TEA1_REDUCED;
    state->tetra_pub.key_tea = 1U;
    state->tetra_pub.ksg_mask = 1U;
    state->tetra_pub.la_known = 1U;
    state->tetra_pub.la = 4097U;
    dsd_rxid_note_tetra_la(state, 4097U);
    state->tetra_pub.rx_carrier_known = 1U;
    state->tetra_pub.rx_carrier = 654U;
    g_unicode_stub = 0;
    assert(ui_format_tetra_lines(opts, state, &lines) == 8);
    assert(strcmp(lines.text[0], "TETRA: TMO downlink - clear - TEA1") == 0);
    assert(strcmp(lines.text[1], "Network: MCC 262 - MNC 1001 - LA 4097 - CC 25 - carrier 654") == 0);
    assert(strcmp(lines.text[2], "Security: class 2 - SCKN 3 - TEA1 reduced key") == 0);
    assert(strcmp(lines.text[3], "Trunk: traffic channel") == 0);
    assert(strcmp(lines.text[4], "Control: carrier 321 - 392.0125 MHz") == 0);
    assert(strcmp(lines.text[5], "Traffic: carrier 654 - TS 1,3 - 392.1250 MHz") == 0);
    assert(strcmp(lines.text[6], "MM status: 7 - MS frequency bands request") == 0);
    assert(strcmp(lines.text[7], "Codec: decode errors") == 0);

    reset_printw_capture();
    ui_render_call_info_tetra(opts, state);
    /* The call block (issue #773) heads the rows: idle here, so blank brackets and an empty second line. */
    assert_capture_starts_with("| CALL   - TGT: [        ] SRC: [        ]                               \n"
                               "|        | \n"
                               "| TETRA: TMO downlink - clear - TEA1\n| Network: ");

    /* An uplink whose network named no algorithm, and whose radios' clear registrations proposed one. */
    state->tetra_pub.mode = DSD_TETRA_MODE_TMO_CONTROL_UPLINK;
    state->tetra_pub.air_encryption = DSD_TETRA_AIR_ENC_ENCRYPTED;
    state->tetra_pub.ksg_mask = 0U;
    state->tetra_pub.ksg_requested_mask = 1U;
    assert(ui_format_tetra_lines(opts, state, &lines) >= 1);
    assert(strcmp(lines.text[0], "TETRA: TMO control uplink - encrypted (TEA not broadcast) - radios propose TEA1")
           == 0);

    state->tetra_pub.mode = DSD_TETRA_MODE_NONE; /* reset: nothing decoded yet */
    assert(ui_format_tetra_lines(opts, state, &lines) == 0);
    reset_printw_capture();
    ui_render_call_info_tetra(opts, state);
    assert_capture_equals("");

    g_unicode_stub = 1;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #773: the TETRA call block's first line, padded as the P25/DMR slot header pads its banner column. */
static void
assert_tetra_call_line0(const ui_tetra_call_lines* lines, const char* head) {
    char want[UI_TETRA_CALL_LINE_SIZE];
    DSD_SNPRINTF(want, sizeof want, "%-71s", head);
    if (strcmp(lines->text[0], want) != 0) {
        DSD_FPRINTF(stderr, "line 0:\n'%s'\nwant:\n'%s'\n", lines->text[0], want);
        assert(0);
    }
}

static void
assert_tetra_call_line1(const ui_tetra_call_lines* lines, const char* want) {
    if (strcmp(lines->text[1], want) != 0) {
        DSD_FPRINTF(stderr, "line 1:\n'%s'\nwant:\n'%s'\n", lines->text[1], want);
        assert(0);
    }
}

/* A TETRA call on canonical slot 0 as tetra_calls.c publishes it, observed at @p now_m. */
static void
tetra_observe_call(dsd_state* state, dsd_call_kind kind, uint64_t target, uint64_t source, double now_m) {
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, source, target);
    observation.kind = kind;
    observation.policy_target_id = target;
    observation.observed_m = now_m;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

/* The labels the event layer stages on the slot's active history row. */
static void
tetra_stage_labels(dsd_state* state, uint32_t target, const char* t_name, uint32_t source, const char* s_name) {
    Event_History* item = &state->event_history_s[0].Event_History_Items[0];
    item->target_id = target;
    DSD_SNPRINTF(item->t_name, sizeof item->t_name, "%s", t_name);
    item->source_id = source;
    DSD_SNPRINTF(item->s_name, sizeof item->s_name, "%s", s_name);
}

static dsd_state*
tetra_call_state(void) {
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(state != NULL);
    state->event_history_s = (Event_History_I*)calloc(2U, sizeof(Event_History_I));
    assert(state->event_history_s != NULL);
    return state;
}

static void
tetra_call_state_free(dsd_state* state) {
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
}

/* Issue #773 D9: the live TETRA call in Call Info, in the P25/DMR slot header's grammar: the group and its talker with
   their labels on the continuation line; an unknown talker, an unknown target and an idle slot as blank brackets. */
static void
test_tetra_call_block(void) {
    ui_tetra_call_lines lines;

    /* tetra_call_idle: nothing on the slot. */
    dsd_state* state = tetra_call_state();
    assert(ui_format_tetra_call_lines(state, 10.0, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [        ] SRC: [        ]");
    assert_tetra_call_line1(&lines, "       | ");

    /* tetra_call_group */
    tetra_observe_call(state, DSD_CALL_KIND_GROUP_VOICE, 100601U, 100702U, 10.0);
    tetra_stage_labels(state, 100601U, "Fire Dispatch", 100702U, "Engine 21");
    assert(ui_format_tetra_call_lines(state, 10.5, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [  100601] SRC: [  100702] Group");
    assert_tetra_call_line1(&lines, "       | [Fire Dispatch] SRC: [Engine 21]");
    tetra_call_state_free(state);

    /* tetra_call_unknown_talker: the group is known, its talker is not. */
    state = tetra_call_state();
    tetra_observe_call(state, DSD_CALL_KIND_GROUP_VOICE, 100601U, 0U, 10.0);
    tetra_stage_labels(state, 100601U, "Fire Dispatch", 0U, "");
    assert(ui_format_tetra_call_lines(state, 10.5, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [  100601] SRC: [        ] Group");
    assert_tetra_call_line1(&lines, "       | [Fire Dispatch]");
    tetra_call_state_free(state);

    /* tetra_call_private: the other party as the target, labelled as a radio. */
    state = tetra_call_state();
    tetra_observe_call(state, DSD_CALL_KIND_PRIVATE_VOICE, 2001U, 100702U, 10.0);
    tetra_stage_labels(state, 2001U, "Dispatcher 7", 100702U, "Engine 21");
    assert(ui_format_tetra_call_lines(state, 10.5, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [    2001] SRC: [  100702] Private");
    assert_tetra_call_line1(&lines, "       | [Dispatcher 7] SRC: [Engine 21]");
    tetra_call_state_free(state);

    /* tetra_call_anonymous_encrypted: speech before any D-SETUP named a party, on an encrypted carrier. */
    state = tetra_call_state();
    tetra_observe_call(state, DSD_CALL_KIND_VOICE, 0U, 0U, 10.0);
    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof crypto);
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.observed_m = 10.1;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_TETRA_NDB_POS, &crypto) > 0);
    assert(ui_format_tetra_call_lines(state, 10.5, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [        ] SRC: [        ] Voice Encrypted");
    assert_tetra_call_line1(&lines, "       | ");
    tetra_call_state_free(state);

    /* tetra_call_em_pr: emergency and priority take their tags left of the banner, which keeps the column width. */
    state = tetra_call_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, 100702U, 100601U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.has_service_metadata = 1U;
    observation.emergency = 1U;
    observation.priority = 3U;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    assert(ui_format_tetra_call_lines(state, 10.5, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [  100601] SRC: [  100702] [EM][PR:3] Group");
    tetra_call_state_free(state);

    /* tetra_call_ended_hold: the ended call stays for the shared view's hold, then the block reads idle. */
    state = tetra_call_state();
    tetra_observe_call(state, DSD_CALL_KIND_GROUP_VOICE, 100601U, 100702U, 10.0);
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    assert(ui_format_tetra_call_lines(state, 14.9, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [  100601] SRC: [  100702] Group");
    assert(ui_format_tetra_call_lines(state, 15.1, &lines) == 2);
    assert_tetra_call_line0(&lines, "CALL   - TGT: [        ] SRC: [        ]");
    assert_tetra_call_line1(&lines, "       | ");
    tetra_call_state_free(state);
}

/* The block renders at the top of the TETRA rows, only while they render, in the slot rows' colours: the section
   colour for a live call's IDs, the terminated-call colour for an ended one's, cyan labels. */
static void
test_tetra_call_block_renders_above_the_rows(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    dsd_state* state = tetra_call_state();
    tetra_publish_control_channel(state);
    tetra_observe_call(state, DSD_CALL_KIND_GROUP_VOICE, 100601U, 100702U, dsd_decode_now_mono_s());
    tetra_stage_labels(state, 100601U, "Fire Dispatch", 100702U, "Engine 21");
    state->carrier = 1;

    reset_printw_capture();
    ui_render_call_info_tetra(opts, state); /* not the TETRA preset: no rows, no call block */
    assert_capture_equals("");

    opts->frame_tetra = 1;
    g_unicode_stub = 0;
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_tetra(opts, state);
    assert_capture_starts_with("| CALL   - TGT: [  100601] SRC: [  100702] Group                         \n"
                               "|        | [Fire Dispatch] SRC: [Engine 21]\n"
                               "| TETRA: TMO downlink - clear\n");
    assert(strncmp(g_color_trace, "+3+4+3", 6) == 0);

    assert(dsd_call_state_end_ex(state, 0U, dsd_decode_now_mono_s(), DSD_CALL_END_TERMINATOR) > 0);
    reset_printw_capture();
    reset_color_trace();
    ui_render_call_info_tetra(opts, state);
    assert_capture_starts_with("| CALL   - TGT: [  100601] SRC: [  100702] Group");
    assert(strncmp(g_color_trace, "+2-2+3+4+3", 10) == 0);

    g_unicode_stub = 1;
    tetra_call_state_free(state);
    free(opts);
}

/* Issue #773: the labels line is cut at the screen width, not wrapped onto a line of its own, so the block keeps its
   two lines and the TETRA rows below it never move. */
static void
test_tetra_call_labels_clip_at_the_screen_width(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    assert(opts != NULL);
    opts->frame_tetra = 1;
    dsd_state* state = tetra_call_state();
    tetra_publish_control_channel(state);
    tetra_observe_call(state, DSD_CALL_KIND_GROUP_VOICE, 100601U, 100702U, dsd_decode_now_mono_s());
    tetra_stage_labels(state, 100601U, "County Fire and Rescue Dispatch North Zone Simulcast", 100702U,
                       "Engine 21 Second Due");
    state->carrier = 1;
    g_unicode_stub = 0;
    g_stub_max_x = 60;

    reset_printw_capture();
    ui_render_call_info_tetra(opts, state);
    const char* line2 = strchr(g_printw_capture, '\n');
    assert(line2 != NULL);
    line2++;
    const char* end = strchr(line2, '\n');
    assert(end != NULL);
    /* The last column is never written (the cursor would wrap), so at most 59 cells, ending with the cut marker. */
    const size_t width = (size_t)(end - line2);
    assert(width <= 59U);
    assert(strncmp(line2, "|        | [County Fire and Rescue", 34) == 0);
    assert(strncmp(end - 3, "...", 3) == 0);
    /* The TETRA rows follow on the very next line. */
    assert(strncmp(end + 1, "| TETRA: ", 9) == 0);

    /* Labels that fit are drawn whole, as before. */
    g_stub_max_x = 80;
    tetra_stage_labels(state, 100601U, "Fire Dispatch", 100702U, "Engine 21");
    reset_printw_capture();
    ui_render_call_info_tetra(opts, state);
    assert_capture_starts_with("| CALL   - TGT: [  100601] SRC: [  100702] Group                         \n"
                               "|        | [Fire Dispatch] SRC: [Engine 21]\n"
                               "| TETRA: ");

    g_unicode_stub = 1;
    tetra_call_state_free(state);
    free(opts);
}

/* Issue #773 (Task 10 review): a slot row naming the target of the ended call it still holds labels it by that call's
   kind -- a private call's target as a radio -- and a target the call does not hold as a talkgroup. */
static void
test_slot_label_follows_ended_call_kind(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    assert(state != NULL);
    dsd_call_observation obs = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, 0U, 99U, 1234U);
    obs.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    obs.policy_target_id = 1234U;
    obs.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    assert(dsd_call_state_end_ex(state, 0U, 2.0, DSD_CALL_END_TERMINATOR) > 0);
    ui_slot_view slot;
    DSD_MEMSET(&slot, 0, sizeof slot);
    assert(dsd_call_state_get(state, 0U, &slot.call) == 1);
    assert(slot.call.phase == DSD_CALL_PHASE_ENDED);

    g_source_alias_stub = "Radio 1234";
    slot.target = 1234;
    reset_printw_capture();
    ui_render_slot_group_label(state, &slot, 1);
    assert_capture_contains("[Radio 1234]");
    assert(strstr(g_printw_capture, "Dispatch") == NULL);

    slot.target = 1250; /* the decoder's last talkgroup, not the ended call's target */
    reset_printw_capture();
    ui_render_slot_group_label(state, &slot, 1);
    assert_capture_contains("[Ops][A]");
    g_source_alias_stub = NULL;
    dsd_state_ext_free_all(state);
    free(state);
}

/* Issue #637: data the receive policy withholds (an LRRP fix, an alias) shows nowhere, a data-only transmission with no
   canonical call included. */
static void
test_withheld_data_without_a_call(void) {
    static dsd_state state;
    static dsd_opts rejecting;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&rejecting, 0, sizeof(rejecting));
    state.synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state.dmr_color_code = 7;
    DSD_SNPRINTF(state.dmr_lrrp_gps[1], sizeof(state.dmr_lrrp_gps[1]), "%s", "lrrp-fix");
    DSD_SNPRINTF(state.generic_talker_alias[1], sizeof(state.generic_talker_alias[1]), "%s", "alias-text");
    ui_slot_view open = ui_build_slot_view(&rejecting, &state, 1);
    assert(strcmp(open.lrrp_gps, "lrrp-fix") == 0 && strcmp(open.talker_alias, "alias-text") == 0);
    rejecting.receive.filters[DSD_RECEIVE_DCC].enabled = 1;
    rejecting.receive.filters[DSD_RECEIVE_DCC].block.bits[0] = UINT64_C(1) << 7; /* --dcc-block 7 */
    ui_slot_view withheld = ui_build_slot_view(&rejecting, &state, 1);
    assert(withheld.lrrp_gps[0] == '\0' && withheld.talker_alias[0] == '\0' && withheld.embedded_gps[0] == '\0');
    dsd_state_ext_free_all(&state);
}

/* Issue #995: a call the receive policy withholds is still a call: the slot line takes the key ID it named (none here),
   never the decoder's placeholder a forced ALG wrote for the voice burst. */
static void
test_withheld_call_names_no_placeholder_key_id(void) {
    static dsd_state state;
    static dsd_opts rejecting;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&rejecting, 0, sizeof(rejecting));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.dmr_color_code = 7;
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.slot = 0U;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 100U;
    obs.policy_target_id = 100U;
    obs.observed_m = 1.0;
    assert(dsd_call_state_observe(&state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x21U;
    crypto.kid = 0xFFU;
    assert(dsd_call_state_update_crypto(&state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) == 1);
    rejecting.receive.filters[DSD_RECEIVE_DCC].enabled = 1;
    rejecting.receive.filters[DSD_RECEIVE_DCC].block.bits[0] = UINT64_C(1) << 7; /* --dcc-block 7 */
    dsd_call_state_refresh_receive(&rejecting, &state, 0U);
    state.dmrburstL = 16;
    state.dmr_so = 0x40;
    state.payload_algid = 0x21;
    state.payload_keyid = 0xFF;
    ui_slot_view slot = ui_build_slot_view(&rejecting, &state, 0);
    assert(slot.canonical_active == 0 && slot.call_crypto_known == 1);
    reset_printw_capture();
    ui_render_slot_p25_dmr_alg_details(&slot, 0);
    assert_capture_contains("ALG: 0x21");
    assert(strstr(g_printw_capture, "KEY ID") == NULL);
    // A packet's cipher in the working values: the line's algorithm, number and name, is still the call's.
    state.payload_algid = 0x25;
    slot = ui_build_slot_view(&rejecting, &state, 0);
    reset_printw_capture();
    ui_render_slot_p25_dmr_alg_details(&slot, 0);
    assert_capture_contains("ALG: 0x21");
    assert(slot.payload_algid == 0x21);
    dsd_state_ext_free_all(&state);

    // A vendor LC named the key ID of an admitted call whose classification is not known yet: shown, beside the
    // algorithm it named (issue #1063).
    DSD_MEMSET(&state, 0, sizeof(state));
    static dsd_opts open_opts;
    DSD_MEMSET(&open_opts, 0, sizeof(open_opts));
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    assert(dsd_call_state_observe(&state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot opened;
    assert(dsd_call_state_get(&state, 0U, &opened) == 1);
    assert(dsd_call_state_note_kid_evidence(&state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, opened.epoch,
                                            DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x02U, 0x34U)
           == 1);
    slot = ui_build_slot_view(&open_opts, &state, 0);
    reset_printw_capture();
    ui_render_slot_p25_dmr_alg_details(&slot, 0);
    assert_capture_contains("ALG: 0x02 KEY ID: 0x34");
    dsd_state_ext_free_all(&state);
}

/* The NXDN encryption line: a scrambled call's register is loaded from the key (NXDN TS 1-F §16.4.2), so its "Seed" is
   shown only through the key redaction, as the key is. A DES or AES call's "IV" is one received over the air, never the
   register the scrambler left. */
static void
test_nxdn_encryption_line_redacts_the_seed(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    assert(state != NULL && opts != NULL);
    state->carrier = 1;
    state->nxdn_cipher_type = 1;
    state->R = 0x5A5AULL;
    state->nxdn_payload_mi = 0x5A5AULL;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("Seed: [redacted]");
    assert(strstr(g_printw_capture, "5A5A") == NULL);
    opts->show_keys = 1;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("Seed: 5A5A");

    opts->show_keys = 0;
    state->nxdn_cipher_type = 2;
    state->nxdn_payload_mi = 0x5A5AULL; /* a register the scrambler left */
    state->nxdn_iv_on_air = 0U;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("IV: none");
    assert(strstr(g_printw_capture, "5A5A") == NULL);
    /* An IV a VCALL_IV carried is shown. */
    state->nxdn_payload_mi = 0x1122334455667788ULL;
    state->nxdn_iv_on_air = 1U;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("IV: 1122334455667788");
    /* An IV of all zero bits a VCALL_IV carried is one too: shown, not "none". */
    state->nxdn_payload_mi = 0ULL;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("IV: 0000000000000000");
    free(state);
    free(opts);
}

/* Issue #995: the NXDN line names the key ID the call's own messages named, 0 included; a call that named none (a DCR
   call, whose key ID 0 is none; a forced scrambler) shows the cipher alone. */
static void
test_nxdn_encryption_line_names_only_the_calls_key_id(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    assert(state != NULL && opts != NULL);
    state->nxdn_cipher_type = 1;
    state->nxdn_key = 0;
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_NXDN_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 77U,
        .policy_target_id = 77U,
    };
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    crypto.algid = 1U;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_NXDN_POS, &crypto) == 1);
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("ALG: 1 ");
    assert(strstr(g_printw_capture, "Key ID") == NULL);
    crypto.received = DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_NXDN_POS, &crypto) == 1);
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("ALG: 1 Key ID: 00");
    // A replayed recording fills the call, not the live cipher: the line still names what the call named.
    state->nxdn_cipher_type = 0;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("ALG: 1 Key ID: 00");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #903: the NXDN line names an IDAS (Type-D) party by its "pp-iiii" text, which tells two home repeater
   prefixes apart; a party with no text still prints as its number. */
static void
test_nxdn_line_shows_type_d_text(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state != NULL && opts != NULL);
    dsd_call_observation nxdn = {.protocol = DSD_SYNC_NXDN_POS,
                                 .slot = 0,
                                 .kind = DSD_CALL_KIND_GROUP_VOICE,
                                 .ota_target_id = 5,
                                 .policy_target_id = 5,
                                 .ota_source_id = 100};
    DSD_SNPRINTF(nxdn.target_text, sizeof(nxdn.target_text), "%s", "07-0005");
    DSD_SNPRINTF(nxdn.source_text, sizeof(nxdn.source_text), "%s", "07-0100");
    assert(dsd_call_state_observe(state, &nxdn, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(opts, state);
    assert_capture_contains("TGT: [07-0005]");
    assert_capture_contains("SRC: [07-0100]");
    assert(dsd_call_state_end(state, 0U, 0.0) == 1);
    nxdn.target_text[0] = '\0';
    nxdn.source_text[0] = '\0';
    nxdn.ota_target_id = 1201;
    nxdn.policy_target_id = 1201;
    assert(dsd_call_state_observe(state, &nxdn, DSD_CALL_BOUNDARY_BEGIN) == 1);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(opts, state);
    assert_capture_contains("TGT: [ 1201]");
    assert_capture_contains("SRC: [  100]");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* Issue #637: the NXDN line shows the decoder's alias only for admitted reception and names the call by the service the
   receive policy gave it; the analog tone line names the NFM call the same way. */
static void
test_nxdn_and_analog_live_service_names(void) {
    static dsd_state state;
    static dsd_opts opts;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    state.nxdn_last_ran = 9U;
    DSD_SNPRINTF(state.generic_talker_alias[0], sizeof(state.generic_talker_alias[0]), "%s", "Unit 7");
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&opts, &state);
    assert_capture_contains("Alias: [Unit 7]");
    assert(dsd_receive_edit_parse(&opts.receive, DSD_RECEIVE_RAN, 1, "", "9", "", NULL, 0) == 0);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&opts, &state); /* No canonical call: the live verdict withholds it. */
    assert(strstr(g_printw_capture, "Unit 7") == NULL);
    const dsd_call_observation nxdn = {.protocol = DSD_SYNC_NXDN_POS,
                                       .slot = 0,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 100,
                                       .policy_target_id = 100};
    assert(dsd_call_state_observe(&state, &nxdn, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_state_refresh_receive(&opts, &state, 0U);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&opts, &state);
    assert(strstr(g_printw_capture, "Unit 7") == NULL && strstr(g_printw_capture, "100") == NULL);
    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);
    assert(dsd_receive_names_parse("--ran-name '9=Hospital'", &opts.receive.names, NULL, 0) == 0);
    dsd_call_state_refresh_receive(&opts, &state, 0U);
    reset_printw_capture();
    ui_render_nxdn_tgt_src_line(&opts, &state);
    assert_capture_contains("Alias: [Unit 7]");
    assert_capture_contains("[Hospital]");
    assert(dsd_call_state_end(&state, 0U, 0.0) == 1);

    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);
    assert(dsd_receive_names_parse("--tone-name '141.3=Traveler'", &opts.receive.names, NULL, 0) == 0);
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    seed_rx_tone(&state, 1, DSD_ANALOG_TONE_STATE_LOCKED, 1413);
    const dsd_call_observation nfm = {.protocol = DSD_SYNC_ANALOG, .slot = 0, .kind = DSD_CALL_KIND_VOICE};
    assert(dsd_call_state_observe(&state, &nfm, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_state_refresh_receive(&opts, &state, 0U);
    reset_printw_capture();
    ui_render_call_info_rx_tone_line(&opts, &state);
    assert_capture_contains("Rx tone: CTCSS 141.3 Hz [Traveler]");
    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);
    dsd_state_ext_free_all(&state);
}

/* Issue #637: the DMR slot line names the call by its colour code's service, and the Rx tone line names an NFM call
   by its DCS code's (any spelling of the code). */
static void
test_dmr_and_dcs_live_service_names(void) {
    static dsd_state state;
    static dsd_opts opts;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&opts, 0, sizeof(opts));
    assert(dsd_receive_names_parse("--dcc-name 2=Mall --dcc-name '7=Hospital'", &opts.receive.names, NULL, 0) == 0);
    state.synctype = state.lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.dmr_color_code = 7;
    const dsd_call_observation dmr = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                      .slot = 0,
                                      .kind = DSD_CALL_KIND_GROUP_VOICE,
                                      .ota_target_id = 100,
                                      .ota_source_id = 1001,
                                      .policy_target_id = 100};
    assert(dsd_call_state_observe(&state, &dmr, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_state_refresh_receive(&opts, &state, 0U);
    ui_slot_view named = ui_build_slot_view(&opts, &state, 0);
    reset_printw_capture();
    ui_render_slot_dxtra_line(&state, &named, 1);
    assert_capture_contains("[Hospital]");
    assert(strstr(g_printw_capture, "Mall") == NULL);
    assert(dsd_call_state_end(&state, 0U, 0.0) == 1);

    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);
    /* D047I is the other spelling of D023N's signal. */
    assert(dsd_receive_names_parse("--tone-name 'D047I=County fire'", &opts.receive.names, NULL, 0) == 0);
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    seed_rx_code(&state, 0023, 0);
    const dsd_call_observation nfm = {.protocol = DSD_SYNC_ANALOG, .slot = 0, .kind = DSD_CALL_KIND_VOICE};
    assert(dsd_call_state_observe(&state, &nfm, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_state_refresh_receive(&opts, &state, 0U);
    reset_printw_capture();
    ui_render_call_info_rx_tone_line(&opts, &state);
    assert_capture_contains("Rx tone: DCS D023N / D047I [County fire]");
    DSD_MEMSET(&opts.receive, 0, sizeof opts.receive);
    dsd_state_ext_free_all(&state);
}

/* Every identity field of the call-info lines is what this carrier sent (the received identity record), never decoder
   state that a hand-set Phase 2 seed, a control-channel anchor or another carrier wrote: a section that
   ncurses_last_synctype still picks after a carrier boundary prints dashes, not the old system. A hand-set seed shows
   apart, as configuration. */
static void
test_identity_lines_read_the_received_record(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    assert(opts != NULL && state != NULL);

    /* P25: the seed and another carrier's control channel in decoder state, nothing received. */
    state->p2_wacn = 0xBEE00ULL;
    state->p2_sysid = 0x348ULL;
    state->p2_cc = 0x293ULL;
    state->p2_rfssid = 3;
    state->p2_siteid = 21;
    state->p2_hardset = 1U;
    state->trunk_cc_freq = 851012500L;
    state->p25_cc_freq = 851012500L;
    ncurses_last_synctype = DSD_SYNC_P25P1_POS;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| P25p1  - WACN: ----- SYS: --- NAC: ---; RFSS: -- SITE: -- Seed: BEE00.348.293 (set) ");
    state->p2_hardset = 0U;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| P25p1  - WACN: ----- SYS: --- NAC: ---; RFSS: -- SITE: -- ");
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x2A1U);
    dsd_rxid_note_p25_network(state, 0x45564U, 0x006U);
    dsd_rxid_note_p25_site(state, 0x006U, 10U, 11U);
    dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_P25, 769031250U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| P25p1  - WACN: 45564 SYS: 006 NAC: 2A1; RFSS: 10 SITE: 11 Freq: 769.031250 MHz");
    ncurses_last_synctype = DSD_SYNC_P25P2_POS;
    state->p2_hardset = 1U;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| P25p2  - WACN: 45564 SYS: 006 NAC: 2A1; RFSS: 10 SITE: 11 Seed: BEE00.348.293 (set) Freq: "
                          "769.031250 MHz");

    /* A carrier boundary resets the record; the P25 section the latch still picks names no system. */
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    state->p2_hardset = 0U;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| P25p2  - WACN: ----- SYS: --- NAC: ---; RFSS: -- SITE: -- ");

    /* DMR: branding, site and rest channel only as received; the rest LSN's frequency is the channel map's. */
    dsd_rxid_reset(state);
    state->dmr_color_code = 1U;
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    DSD_SNPRINTF(state->dmr_branding, sizeof state->dmr_branding, "%s", "Motorola");
    DSD_SNPRINTF(state->dmr_branding_sub, sizeof state->dmr_branding_sub, "%s", "Cap+ ");
    DSD_SNPRINTF(state->dmr_site_parms, sizeof state->dmr_site_parms, "%s", "TIII Small:1-2;0A3F; ");
    state->dmr_rest_channel = 5;
    state->trunk_chan_map[3] = 451000000L;
    ncurses_last_synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; ");
    dsd_rxid_note_dmr_brand(state, "Capacity Plus");
    dsd_rxid_note_dmr_rest_lsn(state, 3U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; Capacity Plus; Rest LSN: 03; Freq: 451.000000 MHz");
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    dsd_rxid_note_dmr_t3_syscode(state, 0x0A3FU);
    dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_DMR, 452000000U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; SYS: 0A3F; Freq: 452.000000 MHz");
    dsd_rxid_note_dmr_site(state, (uint8_t)DSD_RXID_DMR_TRUNK_TIER3, 1, 0U, 1U, 1U,
                           "TIII Small \xC2\xB7 Net 1 \xC2\xB7 Site 2");
    g_unicode_stub = 0;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; TIII Small - Net 1 - Site 2; Freq: 452.000000 MHz");
    g_unicode_stub = 1;

    /* Hytera XPT: the free channel its site status, call alert or short LC named, from the record alone (the decoder's
       site parameters string another carrier may have left is not read). */
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    DSD_SNPRINTF(state->dmr_site_parms, sizeof state->dmr_site_parms, "%s", "Free LCN - 9 ");
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; ");
    dsd_rxid_note_dmr_brand(state, "Hytera XPT");
    dsd_rxid_note_dmr_xpt_free_lcn(state, 4U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; Hytera XPT; Free LCN: 4; ");

    /* A conventional Hytera or Tait carrier names its vendor, not a trunking brand: shown as the header always showed
       it, from the record (a feature set ID no vendor name is known for shows nothing). */
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    dsd_rxid_note_dmr_vendor(state, 0x68U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; Hytera; ");
    dsd_rxid_note_dmr_vendor(state, 0x58U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; Tait; ");
    dsd_rxid_note_dmr_vendor(state, 0x10U);
    dsd_rxid_note_dmr_brand(state, "Capacity Plus");
    dsd_rxid_note_dmr_rest_lsn(state, 3U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; Motorola; Capacity Plus; Rest LSN: 03; Freq: 451.000000 MHz");
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
    dsd_rxid_note_dmr_vendor(state, 0x99U);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 01; ");

    /* RAS on a carrier whose RAS bursts all verified under the default access key: "RAS" with no hint, relaxed CRC off
       or on. */
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 0U);
    dsd_rxid_note_dmr_ras(state);
    dsd_opts_set_relaxed_crc(opts, 0);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 00; RAS; ");
    dsd_opts_set_relaxed_crc(opts, 1);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 00; RAS; ");

    /* RAS on a carrier that also sent bursts that did not verify (dmr_ras_view.h): beside the colour code, with the
       hint that -F decodes it while relaxed CRC is off; a mobile or direct-mode carrier the same. The longest form adds
       18 columns to the colour code's 21. */
    dsd_rxid_reset(state);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 0U);
    dsd_rxid_note_dmr_ras_unverified(state);
    dsd_opts_set_relaxed_crc(opts, 0);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 00; RAS (-F decodes); ");
    dsd_opts_set_relaxed_crc(opts, 1);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 00; RAS; ");
    dsd_rxid_note_dmr_vendor(state, 0x10U);
    dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_DMR, 452000000U);
    dsd_opts_set_relaxed_crc(opts, 0);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR BS - DCC: 00; RAS (-F decodes); Motorola; Freq: 452.000000 MHz");
    ncurses_last_synctype = DSD_SYNC_DMR_MS_DATA;
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR MS - DCC: 00; RAS (-F decodes); ");
    dsd_opts_set_relaxed_crc(opts, 1);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR MS - DCC: 00; RAS; ");
    dsd_rxid_forget_dmr_ras(state);
    reset_printw_capture();
    ui_render_p25_dmr_header(opts, state);
    assert_capture_equals("| DMR MS - DCC: 00; ");
    ncurses_last_synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_opts_set_relaxed_crc(opts, 0);
    opts->aggressive_framesync = 0; /* as calloc left it */

    /* EDACS: the site header only once this carrier named a site. */
    dsd_rxid_reset(state);
    state->edacs_site_id = 9;
    state->edacs_cc_lcn = 4;
    reset_printw_capture();
    ui_render_edacs_site_header(opts, state);
    assert(g_printw_capture[0] == '\0');
    dsd_rxid_note_edacs_site(state, 12U);
    reset_printw_capture();
    ui_render_edacs_site_header(opts, state);
    assert_capture_contains("| Monitoring CC - LCN [--]\n| SITE [012][0C]");
    dsd_rxid_note_edacs_cc_lcn(state, 2U);
    reset_printw_capture();
    ui_render_edacs_site_header(opts, state);
    assert_capture_contains("| Monitoring CC - LCN [02]\n");

    /* M17: "--" before a CRC-checked LSF, whose CAN 0 is a CAN. */
    dsd_rxid_reset(state);
    state->m17_can = 7;
    ncurses_last_synctype = DSD_SYNC_M17_LSF_POS;
    reset_printw_capture();
    ui_render_call_info_m17(state);
    assert_capture_contains("CAN: -- ");
    assert(strstr(g_printw_capture, "CAN: 07") == NULL);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_M17, (uint8_t)DSD_ACCESS_CODE_CAN, 0U);
    reset_printw_capture();
    ui_render_call_info_m17(state);
    assert_capture_contains("CAN: 00 ");

    /* A packet frame's sync shows the call too, and names its type. */
    static const int k_packet[] = {DSD_SYNC_M17_PKT_POS, DSD_SYNC_M17_PKT_NEG};
    state->m17_str_dt = 20;
    for (size_t i = 0; i < sizeof k_packet / sizeof k_packet[0]; i++) {
        ncurses_last_synctype = k_packet[i];
        reset_printw_capture();
        ui_render_call_info_m17(state);
        assert_capture_contains("M17: Packet ");
        assert_capture_contains("CAN: 00 ");
    }

    ncurses_last_synctype = DSD_SYNC_NONE;
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

static void
ua_stub_row(dsd_app_unit_activity_row* row, uint64_t seq, const char* kind, const char* subject, const char* name,
            const char* target) {
    DSD_MEMSET(row, 0, sizeof(*row));
    row->seq = seq;
    row->rev = seq;
    row->wall_s = 1700000000;
    row->repeat = 1U;
    DSD_SNPRINTF(row->kind_label, sizeof(row->kind_label), "%s", kind);
    DSD_SNPRINTF(row->subject_text, sizeof(row->subject_text), "%s", subject);
    DSD_SNPRINTF(row->subject_name, sizeof(row->subject_name), "%s", name);
    DSD_SNPRINTF(row->target_text, sizeof(row->target_text), "%s", target);
    DSD_SNPRINTF(row->protocol_text, sizeof(row->protocol_text), "%s", "P25 Phase 1");
    DSD_SNPRINTF(row->scope_text, sizeof(row->scope_text), "%s", "WACN BEE00 SYS 123");
}

/* The Unit Activity section (Display -> Sections -> Unit activity): drawn only while on, newest row first, a kill or
   inhibit command in the dashboard's red, the reason and the system on a second line, every line cut to the panel. */
static void
test_unit_activity_section(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state && opts);
    ui_unit_activity_panel_reset(&ui_unit_activity_state);
    g_ua_row_count = 0;

    reset_printw_capture();
    g_last_header[0] = '\0';
    ui_render_unit_activity_section(opts, state);
    assert(g_printw_capture[0] == '\0');
    assert(g_last_header[0] == '\0');

    opts->frontend_display.show_unit_activity = 1U;
    ui_render_unit_activity_section(opts, state);
    assert(strcmp(g_last_header, "Unit Activity") == 0);
    assert(strcmp(g_printw_capture, " (none)\n") == 0);

    char time_text[16];
    (void)dsd_format_local_datetime((time_t)1700000000, DSD_LOCAL_DATETIME_TIME_COLON, time_text, sizeof time_text);
    ua_stub_row(&g_ua_rows[0], 1U, "Joined talkgroup", "1234567", "Engine 5", "TG 100");
    ua_stub_row(&g_ua_rows[1], 2U, "Kill sent", "7654321", "", "from 55");
    g_ua_rows[1].tone = DSD_UA_TONE_WARNING;
    ua_stub_row(&g_ua_rows[2], 3U, "Denied", "1234567", "Engine 5", "TG 200");
    DSD_SNPRINTF(g_ua_rows[2].reason_text, sizeof g_ua_rows[2].reason_text, "%s", "Target Unit Not Valid (0x20)");
    g_ua_rows[2].repeat = 3U;
    g_ua_row_count = 3;
    g_stub_max_x = 120;
    reset_printw_capture();
    reset_color_trace();
    ui_render_unit_activity_section(opts, state);
    char expected[1024];
    DSD_SNPRINTF(expected, sizeof expected,
                 " %s Denied: Target Unit Not Valid (0x20); 1234567 [Engine 5]; TG 200 (x3)\n"
                 "  \\-- P25 Phase 1, WACN BEE00 SYS 123\n"
                 " %s Kill sent; 7654321; from 55\n"
                 " %s Joined talkgroup; 1234567 [Engine 5]; TG 100\n",
                 time_text, time_text, time_text);
    assert(strcmp(g_printw_capture, expected) == 0);
    assert(strcmp(g_color_trace, "+2") == 0);

    /* A merge comes back with its seq and a higher rev: updated in place, never moved. */
    g_ua_rows[0].rev = 4U;
    g_ua_rows[0].repeat = 2U;
    reset_printw_capture();
    ui_render_unit_activity_section(opts, state);
    assert(strstr(g_printw_capture, "TG 100 (x2)\n") != NULL);
    assert(strstr(g_printw_capture, "Joined talkgroup") > strstr(g_printw_capture, "Kill sent"));

    /* A narrow terminal cuts each line with the marker before the last column, after the border and lead. */
    g_stub_max_x = 30;
    g_unicode_stub = 0;
    reset_printw_capture();
    ui_render_unit_activity_section(opts, state);
    const char* line = g_printw_capture;
    int lines = 0;
    while (*line != '\0') {
        const char* end = strchr(line, '\n');
        assert(end != NULL);
        assert((int)(end - line) <= 30 - 2);
        assert(strncmp(end - 3, "...", 3) == 0);
        line = end + 1;
        lines++;
    }
    assert(lines == 4);
    g_stub_max_x = 80;
    g_unicode_stub = 1;

    g_ua_row_count = 0;
    ui_unit_activity_panel_reset(&ui_unit_activity_state);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* A voice burst with the privacy bit and no ALG ID on the call reads "**BP**" (Basic Privacy), except under
   --dmr-force-algid: the voice path decrypts such a call with the forced ALG ID, which the call record shows only from
   the call's next checked LC (issue #1063). An encrypted call whose late-entry identifier named an algorithm is not Basic
   Privacy either, though its working ALG ID is still none. */
static void
test_basic_privacy_tag_respects_the_forced_algid(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state != NULL && opts != NULL);
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.slot = 0U;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 100U;
    obs.policy_target_id = 100U;
    obs.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED_PENDING;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) == 1);
    state->dmrburstL = 16;
    state->dmr_so = 0x40;
    ui_slot_view slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_slot_basic_privacy(opts, state, &slot);
    assert_capture_contains("**BP**");
    // --dmr-force-algid 21, installed by the voice path while the record still names no ALG ID.
    state->M = 0x21;
    state->payload_algid = 0x21;
    state->payload_keyid = 0xFF;
    slot = ui_build_slot_view(opts, state, 0);
    assert(slot.payload_algid == 0);
    reset_printw_capture();
    ui_render_slot_basic_privacy(opts, state, &slot);
    assert(strstr(g_printw_capture, "BP") == NULL);
    // A late-entry identifier named ALG 0x25 / key 0x44 for the call, the record's working ALG ID still none.
    state->M = 0;
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    assert(dsd_call_state_note_kid_evidence(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, call.epoch,
                                            DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x25U, 0x44U)
           == 1);
    slot = ui_build_slot_view(opts, state, 0);
    assert(slot.payload_algid == 0 && slot.canonical_alg_known && slot.canonical_alg == 0x25);
    reset_printw_capture();
    ui_render_slot_basic_privacy(opts, state, &slot);
    assert(strstr(g_printw_capture, "BP") == NULL);
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

/* The slot and NXDN lines show the ALG ID the message naming the key ID named (issue #1063), but name a cipher, and show
   its MI and key material, only when that is the working cipher: a P25 call a forced-clear restart reset, a P25 call
   whose working pair and MI are another tuple's (RC4) than the one its key ID evidence named (AES), a DMR call a
   Hytera Enhanced LC named an unknown cipher (0x82) for before an LC published it, and an NXDN call whose DES key ID
   evidence outlived a forced scrambler. */
static void
test_terminal_names_only_the_working_cipher(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(state != NULL && opts != NULL);
    state->synctype = DSD_SYNC_P25P1_POS;
    dsd_call_observation obs = {0};
    obs.protocol = DSD_SYNC_P25P1_POS;
    obs.slot = 0U;
    obs.kind = DSD_CALL_KIND_GROUP_VOICE;
    obs.ota_target_id = 1201U;
    obs.policy_target_id = 1201U;
    obs.observed_m = 1.0;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_crypto_update crypto = {0};
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x84U;
    crypto.kid = 0x2468U;
    crypto.mi = 0x1122334455667788ULL;
    crypto.received = DSD_CALL_CRYPTO_RX_ALG | DSD_CALL_CRYPTO_RX_KID;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P1_POS, &crypto) == 1);
    state->aes_key_loaded[0] = 1;
    ui_slot_view slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_slot_named_crypto_details(&slot, 1, 0);
    assert_capture_contains("AES-256");
    // The working pair and MI are now an RC4 tuple's; the evidence still names AES 0x2468: no RC4 MI or name beside it.
    crypto.algid = 0xAAU;
    crypto.kid = 0x0101U;
    crypto.mi = 0x99AABBCCDDEEFF00ULL;
    crypto.received = 0U;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P1_POS, &crypto) == 1);
    slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_slot_p25_alg_details(&slot, 1);
    ui_render_slot_named_crypto_details(&slot, 1, 0);
    assert_capture_contains("ALG: 0x84 KEY ID: 0x2468");
    assert(strstr(g_printw_capture, "MI:") == NULL && strstr(g_printw_capture, "RC4") == NULL
           && strstr(g_printw_capture, "AES") == NULL);
    // A forced-clear restart: the working ALG ID goes, the evidence stays; the clear call names no cipher.
    crypto.classification = DSD_CALL_CRYPTO_CLEAR;
    crypto.algid = 0U;
    crypto.kid = 0U;
    crypto.mi = 0U;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P1_POS, &crypto) == 1);
    slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_slot_p25_alg_details(&slot, 1);
    ui_render_slot_named_crypto_details(&slot, 1, 0);
    assert(strstr(g_printw_capture, "AES") == NULL && strstr(g_printw_capture, "ALG") == NULL);
    dsd_state_ext_free_all(state);

    // DMR: a Hytera Enhanced LC named 0x82 / 0x34 on a call the forced ALG keyed (0x21), before an LC published it.
    DSD_MEMSET(state, 0, sizeof(*state));
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    obs.protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x21U;
    crypto.kid = 0xFFU;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, &crypto) == 1);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    assert(dsd_call_state_note_kid_evidence(state, 0U, DSD_SYNC_DMR_BS_VOICE_POS, call.epoch,
                                            DSD_CALL_KID_EVIDENCE_UNCHECKED, 0x82U, 0x34U)
           == 1);
    state->dmrburstL = 16;
    state->dmr_so = 0x40;
    state->payload_algid = 0x82;
    state->payload_keyid = 0x34;
    state->payload_mi = 0x0123456789ULL;
    slot = ui_build_slot_view(opts, state, 0);
    reset_printw_capture();
    ui_render_slot_p25_dmr_alg_details(&slot, 0);
    ui_render_slot_named_crypto_details(&slot, 1, 0);
    assert_capture_contains("ALG: 0x82 KEY ID: 0x34");
    assert(strstr(g_printw_capture, "MI:") == NULL && strstr(g_printw_capture, "DES") == NULL
           && strstr(g_printw_capture, "RC4") == NULL);
    dsd_state_ext_free_all(state);

    // NXDN: a VCALL named DES key 5, then a forced scrambler is the live cipher: the line names no cipher beside DES.
    DSD_MEMSET(state, 0, sizeof(*state));
    state->carrier = 1;
    state->nxdn_cipher_type = 1;
    state->R = 0x5A5AULL;
    obs.protocol = DSD_SYNC_NXDN_POS;
    assert(dsd_call_state_observe(state, &obs, DSD_CALL_BOUNDARY_BEGIN) == 1);
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 1U;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_NXDN_POS, &crypto) == 1);
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    assert(dsd_call_state_note_kid_evidence(state, 0U, DSD_SYNC_NXDN_POS, call.epoch, DSD_CALL_KID_EVIDENCE_UNCHECKED,
                                            2U, 5U)
           == 1);
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("ALG: 2 Key ID: 05");
    assert(strstr(g_printw_capture, "Scrambler") == NULL && strstr(g_printw_capture, "Seed") == NULL);
    // The live cipher agreeing again names it.
    state->nxdn_cipher_type = 2;
    reset_printw_capture();
    ui_render_nxdn_encryption_line(opts, state);
    assert_capture_contains("ALG: 2 Key ID: 05");
    assert_capture_contains("DES1");
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
}

int
main(void) {
    /* A fixed decode clock: activity rows and call holds age by it, never by how long the machine takes. */
    dsd_decode_clock_use_test(UINT64_C(1767261600000000000));
    test_unit_activity_section();
    test_tetra_rows_follow_the_view();
    test_tetra_call_block();
    test_tetra_call_block_renders_above_the_rows();
    test_tetra_call_labels_clip_at_the_screen_width();
    test_slot_label_follows_ended_call_kind();
    test_nxdn_and_analog_live_service_names();
    test_nxdn_line_shows_type_d_text();
    test_nxdn_encryption_line_redacts_the_seed();
    test_nxdn_encryption_line_names_only_the_calls_key_id();
    test_dmr_and_dcs_live_service_names();
    test_withheld_data_without_a_call();
    test_withheld_call_names_no_placeholder_key_id();
    test_basic_privacy_tag_respects_the_forced_algid();
    test_terminal_names_only_the_working_cipher();
    test_voice_average_units();
    test_voice_error_counts_print_whole();
    test_source_alias_rendering();
    test_target_labels_follow_call_kind();
    test_input_source_helpers();
    test_analog_output_lines_follow_open_sinks();
#ifdef USE_RADIO
    test_visual_aids_title_names_the_backend();
#endif
    test_dmr_mono_override_terminal_reporting();
    test_file_outputs_named_only_when_open();
    test_basic_input_source_rendering();
    test_mbe_playback_names_the_file_for_every_input();
    test_mbe_playback_file_name();
    test_mbe_playback_hides_the_phase2_seed();
    test_mbe_playback_raw_file_drops_the_last_header();
    test_peer_passband_status_rendering();
    test_rtl_and_soapy_input_source_rendering();
    test_analog_channel_status_rendering();
    test_rtl_auto_ppm_status_rendering();
    test_receiver_rows_fixed_width();
    test_radio_input_identity_rows();
    test_input_level_row_fixed_width();
    test_input_level_row_no_input();
    test_output_rows_fixed_width();
    test_am_channel_field_rendering();
    test_demod_symbol_rate_helpers();
    test_input_level_policy();
#ifdef USE_RADIO
    test_fsk_bandwidth_row();
#endif
    test_compact_status_section_rendering();
    test_scanner_status_row_rendering();
    test_scan_voice_gate_status_rendering();
    test_trunk_scan_status_row_rendering();
    test_trunk_scan_list_fields();
    test_scan_entry_hold_rows();
    test_scan_timing_row_phrases();
    test_scan_timing_row_clamps_expired_timers();
    test_scan_timing_row_visit_cap();
    test_scan_timing_row_is_silent_without_a_scan();
    test_scan_timing_row_placement();
    test_scan_timing_row_truncates_to_panel_width();
    test_scan_timing_row_quiet_variants();
    test_scan_timing_row_quiet_variants_cut();
#if defined(NCURSES_VERSION)
    test_scan_timing_row_real_cursor();
#endif
    test_call_info_channel_line_rendering();
    test_call_info_rx_tone_line_rendering();
    test_history_and_sort_helpers();
    test_history_color_pair_policy();
    test_history_viewport_helpers();
    test_slot_row_hytera_key_follows_the_vocoder();
    test_hytera_key_format_helper();
    test_loaded_scalar_key_status();
    test_slot_row_shows_its_own_calls_key();
    test_edacs_tree_update_helpers();
    test_played_provoice_and_ysf_call_rows();
    test_sync_tree_follows_scan_class();
    test_history_merged_slot_tags();
    test_patch_and_slot_helpers();
    test_channels_panel_opens_for_missing_t3_channels();
    test_lock_and_protocol_helpers();
    test_canonical_p25_slot_and_recent_activity();
    test_slot_header_burst_column_is_fixed();
    test_nxdn_line_alias_belongs_to_an_nxdn_call();
    test_dxtra_line_live_position();
    test_slot_header_id_highlight_is_balanced();
    test_live_protocol_panels_ignore_ended_call_identity();
    test_colour_code_sentinels_print_as_unknown();
    test_identity_lines_read_the_received_record();
    test_lockout_suppressed_companion_slot_renders_idle();
    dsd_decode_clock_use_system();
    return 0;
}

// NOLINTEND(bugprone-suspicious-include)
