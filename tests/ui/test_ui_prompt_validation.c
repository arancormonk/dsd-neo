// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <ctype.h>
#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/ui/keymap.h>
#include <locale.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "locale_test_support.h"

#include <time.h>
#include "menu_env.h"
#include "menu_prompts.h"
#include "ui_keys.h"
#include "ui_text.h"

static int g_string_done_called = 0;
static int g_string_was_null = 0;
static char g_string_text[128];
static int g_int_done_called = 0;
static int g_int_ok = -1;
static int g_int_value = -1;
static int g_double_done_called = 0;
static int g_double_ok = -1;
static double g_double_value = -1.0;
static int g_status_called = 0;
static char g_status_text[128];

WINDOW* ui_make_window(int h, int w, int y, int x);                  // NOLINT(misc-use-internal-linkage)
void ui_statusf(const char* fmt, ...) DSD_ATTR_FORMAT(printf, 1, 2); // NOLINT(misc-use-internal-linkage)

WINDOW*
ui_make_window(int h, int w, int y, int x) { // NOLINT(misc-use-internal-linkage)
    (void)h;
    (void)w;
    (void)y;
    (void)x;
    return NULL;
}

int ui_status_peek(char* buf, size_t n, time_t now); // NOLINT(misc-use-internal-linkage)
void ui_status_clear_if_expired(time_t now);         // NOLINT(misc-use-internal-linkage)

/* The widgets now draw the live toast; these tests raise none. */
int
ui_status_peek(char* buf, size_t n, time_t now) { // NOLINT(misc-use-internal-linkage)
    (void)buf;
    (void)n;
    (void)now;
    return 0;
}

void
ui_status_clear_if_expired(time_t now) { // NOLINT(misc-use-internal-linkage)
    (void)now;
}

void
ui_statusf(const char* fmt, ...) { // NOLINT(misc-use-internal-linkage)
    va_list ap;
    va_start(ap, fmt);
    DSD_VSNPRINTF(g_status_text, sizeof g_status_text, fmt, ap);
    va_end(ap);
    g_status_called++;
}

static void
reset_string_capture(void) {
    g_string_done_called = 0;
    g_string_was_null = 0;
    g_string_text[0] = '\0';
}

static void
capture_string_done(void* user, const char* text) {
    (void)user;
    g_string_done_called++;
    g_string_was_null = (text == NULL);
    if (text) {
        DSD_SNPRINTF(g_string_text, sizeof g_string_text, "%s", text);
    } else {
        g_string_text[0] = '\0';
    }
}

static void
reset_int_capture(void) {
    g_int_done_called = 0;
    g_int_ok = -1;
    g_int_value = -1;
    g_status_called = 0;
    g_status_text[0] = '\0';
}

static void
capture_int_done(void* user, int ok, int value) {
    (void)user;
    g_int_done_called++;
    g_int_ok = ok;
    g_int_value = value;
}

static void
reset_double_capture(void) {
    g_double_done_called = 0;
    g_double_ok = -1;
    g_double_value = -1.0;
    g_status_called = 0;
    g_status_text[0] = '\0';
}

static void
capture_double_done(void* user, int ok, double value) {
    (void)user;
    g_double_done_called++;
    g_double_ok = ok;
    g_double_value = value;
}

static void
clear_prompt_prefill(void) {
    for (int i = 0; i < 16; i++) {
        assert(ui_prompt_handle_key(KEY_BACKSPACE) == 1);
    }
}

static void
type_text(const char* text) {
    for (const char* p = text; p && *p; p++) {
        assert(ui_prompt_handle_key((unsigned char)*p) == 1);
    }
}

static void
test_string_prompt_completion_paths(void) {
    assert(ui_prompt_handle_key('x') == 0);

    reset_string_capture();
    ui_prompt_open_string_async("Small", "abc", 1, capture_string_done, NULL);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_handle_key('Z') == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "a") == 0);
    assert(ui_prompt_active() == 0);

    reset_string_capture();
    ui_prompt_open_string_async("Empty", NULL, 8, capture_string_done, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "") == 0);

    reset_string_capture();
    ui_prompt_open_string_async("Cancel", "kept", 16, capture_string_done, NULL);
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1);

    reset_string_capture();
    ui_prompt_open_string_async("Force close", "pending", 16, capture_string_done, NULL);
    ui_prompt_close_all();
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1);
    ui_prompt_close_all();
    assert(g_string_done_called == 1);
}

static void
test_string_prompt_key_edges(void) {
    reset_string_capture();
    ui_prompt_open_string_async("Capacity", "a", 3, capture_string_done, NULL);
    assert(ui_prompt_handle_key('b') == 1);
    assert(ui_prompt_handle_key('c') == 1);
    assert(ui_prompt_handle_key('d') == 1);
    assert(ui_prompt_handle_key(KEY_ENTER) == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "ab") == 0);

    reset_string_capture();
    ui_prompt_open_string_async("Alternate delete", "abc", 16, capture_string_done, NULL);
    assert(ui_prompt_handle_key(127) == 1);
    assert(ui_prompt_handle_key(8) == 1);
    assert(ui_prompt_handle_key(1) == 1);
    assert(ui_prompt_handle_key('\n') == 1);
    assert(g_string_done_called == 1);
    assert(strcmp(g_string_text, "a") == 0);

    reset_string_capture();
    ui_prompt_open_string_async("Printable q", "", 16, capture_string_done, NULL);
    assert(ui_prompt_handle_key(KEY_RESIZE) == 1);
    assert(ui_prompt_handle_key(ERR) == 1);
    assert(g_string_done_called == 0);
    assert(ui_prompt_handle_key('q') == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "q") == 0);
}

static void
test_string_prompt_cursor_editing(void) {
    reset_string_capture();
    ui_prompt_open_string_async("Edit", "abcd", 16, capture_string_done, NULL);
    assert(ui_prompt_handle_key(KEY_HOME) == 1);
    assert(ui_prompt_handle_key('X') == 1);
    assert(ui_prompt_handle_key(KEY_RIGHT) == 1);
    assert(ui_prompt_handle_key(KEY_RIGHT) == 1);
    assert(ui_prompt_handle_key(KEY_DC) == 1);
    assert(ui_prompt_handle_key(KEY_END) == 1);
    assert(ui_prompt_handle_key('Y') == 1);
    assert(ui_prompt_handle_key(KEY_LEFT) == 1);
    assert(ui_prompt_handle_key(KEY_BACKSPACE) == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "XabY") == 0);
}

static void
test_typed_prompt_validation(void) {
    reset_int_capture();
    ui_prompt_open_int_async("Integer", 42, capture_int_done, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_int_done_called == 1);
    assert(g_int_ok == 1);
    assert(g_int_value == 42);
    assert(g_status_called == 0);

    reset_int_capture();
    ui_prompt_open_int_async("Integer", 0, capture_int_done, NULL);
    clear_prompt_prefill();
    assert(ui_prompt_handle_key('x') == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_int_done_called == 1);
    assert(g_int_ok == 0);
    assert(g_int_value == 0);
    assert(g_status_called == 1);
    assert(strcmp(g_status_text, "Invalid integer input") == 0);

    reset_int_capture();
    ui_prompt_open_int_async("Integer", 0, capture_int_done, NULL);
    clear_prompt_prefill();
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_int_done_called == 1);
    assert(g_int_ok == 0);
    assert(g_int_value == 0);
    assert(g_status_called == 0);

    reset_double_capture();
    ui_prompt_open_double_async("Number", 1.25, capture_double_done, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_double_done_called == 1);
    assert(g_double_ok == 1);
    assert(g_double_value > 1.249 && g_double_value < 1.251);
    assert(g_status_called == 0);

    reset_double_capture();
    ui_prompt_open_double_async("Number", 0.0, capture_double_done, NULL);
    clear_prompt_prefill();
    type_text("1.2x");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_double_done_called == 1);
    assert(g_double_ok == 0);
    assert(g_double_value == 0.0);
    assert(g_status_called == 1);
    assert(strcmp(g_status_text, "Invalid numeric input") == 0);

    /* Spellings strtod() reads but a decimal field must not: non-finite, overflowing and hex values. */
    static const char* const refused[] = {"nan",  "NaN", "inf", "-inf", "infinity", "1e999",
                                          "0x10", "1e",  ".",   "+",    "1.5 "};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        reset_double_capture();
        ui_prompt_open_double_async("Number", 0.0, capture_double_done, NULL);
        clear_prompt_prefill();
        type_text(refused[i]);
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_double_done_called == 1);
        assert(g_double_ok == 0);
        assert(g_status_called == 1);
        assert(strcmp(g_status_text, "Invalid numeric input") == 0);
    }

    static const struct {
        const char* text;
        double want;
    } accepted[] = {{"1.5", 1.5}, {"-2", -2.0}, {"3e2", 300.0}, {".5", 0.5}, {"+4.", 4.0}};

    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        reset_double_capture();
        ui_prompt_open_double_async("Number", 0.0, capture_double_done, NULL);
        clear_prompt_prefill();
        type_text(accepted[i].text);
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_double_ok == 1);
        assert(g_double_value > accepted[i].want - 1e-9 && g_double_value < accepted[i].want + 1e-9);
        assert(g_status_called == 0);
    }
}

/* An integer the field cannot hold is refused, never wrapped or saturated (B6). */
static void
test_int_prompt_rejects_out_of_range(void) {
    static const char* const too_big[] = {"4294967297", "5145979796", "99999999999999999999", "-2147483649"};
    for (size_t i = 0; i < sizeof too_big / sizeof too_big[0]; i++) {
        reset_int_capture();
        ui_prompt_open_int_async("Integer", 0, capture_int_done, NULL);
        clear_prompt_prefill();
        type_text(too_big[i]);
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_int_done_called == 1);
        assert(g_int_ok == 0);
        assert(g_int_value == 0);
        assert(g_status_called == 1);
        assert(strcmp(g_status_text, "Invalid integer input") == 0);
    }

    reset_int_capture();
    ui_prompt_open_int_async("Integer", 0, capture_int_done, NULL);
    clear_prompt_prefill();
    type_text("-2147483648");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_int_ok == 1);
    assert(g_int_value == -2147483647 - 1);
    assert(g_status_called == 0);

    reset_int_capture();
    ui_prompt_open_int_async("Integer", 0, capture_int_done, NULL);
    clear_prompt_prefill();
    type_text("2147483647");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_int_ok == 1);
    assert(g_int_value == 2147483647);
    assert(g_status_called == 0);
}

static void
open_plain_prompt(void) {
    reset_string_capture();
    ui_prompt_open_string_async("Characters", NULL, 32, capture_string_done, NULL);
    assert(ui_prompt_active() == 1);
}

static void
submit_plain_prompt(const char* want) {
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, want) == 0);
}

/* Keys that are not characters never reach the field, and never reach isprint() (B7). */
static void
test_prompt_ignores_non_character_keys(void) {
    open_plain_prompt();
    type_text("a");
    static const int keys[] = {KEY_UP,  KEY_DOWN,        KEY_NPAGE,        KEY_PPAGE, KEY_F(1), KEY_F(12), KEY_MOUSE,
                               KEY_MAX, KEY_MAX - 1,     KEY_MAX + 75,     0x1FF,     0x4FE,    0x10000,   1,
                               0x1F,    UI_KEY_WHEEL_UP, UI_KEY_WHEEL_DOWN};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        assert(ui_prompt_handle_key(keys[i]) == 1);
        assert(ui_prompt_active() == 1);
    }
    type_text("b");
    submit_plain_prompt("ab");
}

/* Type the bytes 0x80-0xFF one key at a time, between "1" and "2", and return what the field shows. */
static const char*
type_high_bytes(const int* bytes, size_t count) {
    static char shown[64];
    open_plain_prompt();
    type_text("1");
    for (size_t i = 0; i < count; i++) {
        assert(ui_prompt_handle_key(bytes[i]) == 1);
    }
    type_text("2");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    return shown;
}

/* In a multibyte (UTF-8) locale one character shows as one '?' whatever isprint() says of its bytes: macOS calls
   0xA0-0xFF printable in a UTF-8 locale, glibc does not, and the field must read the same on both (D8). */
static void
test_prompt_marks_unholdable_multibyte_characters(void) {
#if defined(DSD_USE_PDCURSES)
    return; // PDCurses delivers whole characters; see test_prompt_marks_unholdable_characters()
#else
    if (MB_CUR_MAX <= 1) {
        printf("UI_PROMPT_VALIDATION: no UTF-8 locale here; multibyte case not run\n");
        return;
    }
    /* U+FF0E FULLWIDTH FULL STOP as UTF-8: one character, one '?'. */
    open_plain_prompt();
    type_text("145");
    assert(ui_prompt_handle_key(0xEF) == 1);
    assert(ui_prompt_handle_key(0xBC) == 1);
    assert(ui_prompt_handle_key(0x8E) == 1);
    type_text("5");
    char shown[64];
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "145?5") == 0);
    submit_plain_prompt("145?5");

    /* Every UTF-8 lead byte opens one character: a 2-byte, 3-byte and 4-byte sequence; é has a continuation byte
       0xA9 that macOS calls printable. */
    static const int utf8[] = {0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x93, 0xBB};
    assert(strcmp(type_high_bytes(utf8, sizeof utf8 / sizeof utf8[0]), "1???2") == 0);
    submit_plain_prompt("1???2");

    /* A byte that cannot start a sequence (0xC0, 0xC1, 0xF5-0xFF) is a character the field cannot hold too. */
    static const int invalid[] = {0xC0, 0xC1, 0xF5, 0xFF};
    assert(strcmp(type_high_bytes(invalid, sizeof invalid / sizeof invalid[0]), "1????2") == 0);
    submit_plain_prompt("1????2");
#endif
}

/* In a single-byte locale each byte 0x80-0xFF is a whole character: itself when isprint() accepts it, else one
   '?'. The "C" locale is single-byte; which bytes it calls printable is the libc's choice, so ask it (D8). */
static void
test_prompt_marks_unholdable_single_byte_characters(void) {
    const char* saved = setlocale(LC_CTYPE, NULL);
    char saved_name[128];
    DSD_SNPRINTF(saved_name, sizeof saved_name, "%s", saved ? saved : "C");
    assert(setlocale(LC_CTYPE, "C") != NULL);
    assert(MB_CUR_MAX == 1);

    static const int bytes[] = {0xEF, 0xBC, 0x8E, 0xE9, 0x80, 0xA0, 0xFF};

    enum { BYTE_COUNT = sizeof bytes / sizeof bytes[0] };

    char want[BYTE_COUNT + 3];
    size_t n = 0;
    want[n++] = '1';
    for (size_t i = 0; i < BYTE_COUNT; i++) {
        want[n++] = isprint(bytes[i]) ? (char)bytes[i] : '?';
    }
    want[n++] = '2';
    want[n] = '\0';
    assert(strcmp(type_high_bytes(bytes, BYTE_COUNT), want) == 0);
    submit_plain_prompt(want);

    assert(setlocale(LC_CTYPE, saved_name) != NULL);
}

/* A character the field cannot hold shows as one '?', so typed input is never silently lost (D8). */
static void
test_prompt_marks_unholdable_characters(void) {
#if defined(DSD_USE_PDCURSES)
    /* PDCurses delivers each byte 0x80-0xFF as a whole character, so each shows. */
    static const int fullwidth_stop[] = {0xEF, 0xBC, 0x8E};
    char want[8];
    DSD_SNPRINTF(want, sizeof want, "1%c%c%c2", isprint(0xEF) ? 0xEF : '?', isprint(0xBC) ? 0xBC : '?',
                 isprint(0x8E) ? 0x8E : '?');
    assert(strcmp(type_high_bytes(fullwidth_stop, 3), want) == 0);
    submit_plain_prompt(want);
#endif
    test_prompt_marks_unholdable_multibyte_characters();
    test_prompt_marks_unholdable_single_byte_characters();

    /* A wide PDCurses character above 0xFF arrives as one sentinel. */
    open_plain_prompt();
    type_text("1");
    assert(ui_prompt_handle_key(UI_KEY_WIDE_CHAR) == 1);
    type_text("2");
    submit_plain_prompt("1?2");

    /* The '?' obeys the capacity like any other byte. */
    reset_string_capture();
    ui_prompt_open_string_async("Capacity", "a", 3, capture_string_done, NULL);
    assert(ui_prompt_handle_key(UI_KEY_WIDE_CHAR) == 1);
    assert(ui_prompt_handle_key(UI_KEY_WIDE_CHAR) == 1);
    submit_plain_prompt("a?");
}

/* The PDCurses keypad character keys type their characters (D8). */
static void
test_prompt_keypad_character_keys(void) {
    open_plain_prompt();
#ifdef PADMINUS
    assert(ui_prompt_handle_key(PADMINUS) == 1);
#else
    type_text("-");
#endif
    type_text("50");
#ifdef PADPLUS
    assert(ui_prompt_handle_key(PADPLUS) == 1);
#else
    type_text("+");
#endif
#ifdef PADSTAR
    assert(ui_prompt_handle_key(PADSTAR) == 1);
#else
    type_text("*");
#endif
#ifdef PADSLASH
    assert(ui_prompt_handle_key(PADSLASH) == 1);
#else
    type_text("/");
#endif
    submit_plain_prompt("-50+*/");
}

/* Keypad Enter on a Windows terminal submits like Enter (B13). */
static void
test_prompt_keypad_enter_submits(void) {
#ifdef PADENTER
    open_plain_prompt();
    type_text("146.52");
    assert(ui_prompt_handle_key(PADENTER) == 1);
    assert(ui_prompt_active() == 0);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "146.52") == 0);
    /* Shift+keypad Enter, the Windows alias of '=' on the main screen, is Enter inside a prompt (issue #671). */
    open_plain_prompt();
    type_text("146.52");
    assert(ui_prompt_handle_key(SHF_PADENTER) == 1);
    assert(ui_prompt_active() == 0);
    assert(g_string_done_called == 1);
    assert(strcmp(g_string_text, "146.52") == 0);
#endif
}

static void
test_typed_prompt_cancel_paths(void) {
    reset_int_capture();
    ui_prompt_open_int_async("Integer cancel", 123, capture_int_done, NULL);
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_int_done_called == 1);
    assert(g_int_ok == 0);
    assert(g_int_value == 0);
    assert(g_status_called == 0);

    reset_double_capture();
    ui_prompt_open_double_async("Number cancel", 3.5, capture_double_done, NULL);
    ui_prompt_close_all();
    assert(g_double_done_called == 1);
    assert(g_double_ok == 0);
    assert(g_double_value == 0.0);
    assert(g_status_called == 0);
}

typedef struct {
    int calls;
    int first_sel;
    int second_sel;
} ChooserCapture;

static const char* const CHOOSER_ONE[] = {"one", "two", "three"};
static const char* const CHOOSER_TWO[] = {"red", "green"};
static const char* const CHOOSER_MANY[] = {"zero", "one", "two", "three", "four", "five"};

static void
capture_chooser_reentry(void* user, int selected) {
    ChooserCapture* capture = (ChooserCapture*)user;
    capture->calls++;
    if (capture->calls == 1) {
        capture->first_sel = selected;
        ui_chooser_start("Second", CHOOSER_TWO, 2, capture_chooser_reentry, user);
        return;
    }
    capture->second_sel = selected;
}

static void
capture_chooser_selected(void* user, int selected) {
    int* out = (int*)user;
    *out = selected;
}

static void
test_chooser_edge_paths(void) {
    assert(ui_chooser_handle_key('x') == 0);

    static int selected;
    selected = -2;
    ui_chooser_start("Empty", NULL, 0, capture_chooser_selected, &selected);
    assert(selected == -1);
    assert(ui_chooser_active() == 0);

    /* An empty list cancels through the same path a selection takes, so the
       chooser state is torn down before the callback runs: a callback that
       opens its own chooser from the cancel keeps it. */
    static ChooserCapture empty_reentry;
    empty_reentry = (ChooserCapture){0, -2, -2};
    ui_chooser_start("Empty reentry", NULL, 0, capture_chooser_reentry, &empty_reentry);
    assert(empty_reentry.calls == 1);
    assert(empty_reentry.first_sel == -1);
    assert(ui_chooser_active() == 1);
    UiChooserTestSnapshot reentered = ui_chooser_test_snapshot();
    assert(reentered.count == 2);
    assert(ui_chooser_handle_key(27) == 1);
    assert(empty_reentry.calls == 2);
    assert(empty_reentry.second_sel == -1);
    assert(ui_chooser_active() == 0);

    selected = -2;
    ui_chooser_start("Single", CHOOSER_ONE, 1, capture_chooser_selected, &selected);
    assert(ui_chooser_handle_key(KEY_RESIZE) == 1);
    assert(ui_chooser_handle_key(KEY_UP) == 1);
    assert(ui_chooser_handle_key(KEY_DOWN) == 1);
    assert(ui_chooser_handle_key(KEY_ENTER) == 1);
    assert(selected == 0);
    assert(ui_chooser_active() == 0);

    static ChooserCapture capture;
    capture = (ChooserCapture){0, -2, -2};
    ui_chooser_start("First", CHOOSER_ONE, 3, capture_chooser_reentry, &capture);
    assert(ui_chooser_active() == 1);
    assert(ui_chooser_handle_key(KEY_DOWN) == 1);
    assert(ui_chooser_handle_key(KEY_RIGHT) == 1);
    assert(capture.calls == 1);
    assert(capture.first_sel == 1);
    assert(ui_chooser_active() == 1);

    UiChooserTestSnapshot snapshot = ui_chooser_test_snapshot();
    assert(snapshot.count == 2);
    assert(snapshot.sel == 0);
    assert(ui_chooser_handle_key('q') == 1);
    assert(capture.calls == 1);
    assert(ui_chooser_active() == 1);
    assert(ui_chooser_handle_key(27) == 1);
    assert(capture.calls == 2);
    assert(capture.second_sel == -1);
    assert(ui_chooser_active() == 0);
}

static void
test_chooser_page_navigation_clamps_selection(void) {
    static int selected;
    selected = -2;
    ui_chooser_start("Many", CHOOSER_MANY, 6, capture_chooser_selected, &selected);
    ui_chooser_test_set_page_rows(3);
    UiChooserTestSnapshot snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 0);
    assert(snapshot.top == 0);

    assert(ui_chooser_handle_key(KEY_NPAGE) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 2);
    assert(snapshot.top == 2);

    assert(ui_chooser_handle_key(KEY_NPAGE) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 4);
    assert(snapshot.top == 3);

    assert(ui_chooser_handle_key(KEY_END) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 5);
    assert(snapshot.top == 3);

    assert(ui_chooser_handle_key(KEY_PPAGE) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 3);
    assert(snapshot.top == 1);

    assert(ui_chooser_handle_key(KEY_HOME) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 0);
    assert(snapshot.top == 0);

    assert(ui_chooser_handle_key('\r') == 1);
    assert(selected == 0);
    assert(ui_chooser_active() == 0);
}

static void
test_chooser_up_down_wraparound(void) {
    static int selected;
    selected = -2;
    ui_chooser_start("Wrap", CHOOSER_ONE, 3, capture_chooser_selected, &selected);
    ui_chooser_test_set_page_rows(2);

    assert(ui_chooser_handle_key(KEY_UP) == 1);
    UiChooserTestSnapshot snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 2);
    assert(snapshot.top == 1);

    assert(ui_chooser_handle_key(KEY_DOWN) == 1);
    snapshot = ui_chooser_test_snapshot();
    assert(snapshot.sel == 0);
    assert(snapshot.top == 0);

    assert(ui_chooser_handle_key(KEY_LEFT) == 1);
    assert(selected == -1);
    assert(ui_chooser_active() == 0);
}

static void
test_help_activation_and_close_keys(void) {
    ui_help_close();
    ui_help_open(NULL);
    assert(ui_help_active() == 0);
    ui_help_open("");
    assert(ui_help_active() == 0);

    ui_help_open("line one\nline two");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key(ERR) == 1);
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key('h') == 1);
    assert(ui_help_active() == 0);

    ui_help_open("close with enter");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key('\r') == 1);
    assert(ui_help_active() == 0);

#ifdef PADENTER
    /* Keypad Enter on a Windows terminal closes help like Enter (B13). */
    ui_help_open("close with keypad enter");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key(PADENTER) == 1);
    assert(ui_help_active() == 0);
    ui_help_open("close with shift+keypad enter");
    assert(ui_help_handle_key(SHF_PADENTER) == 1);
    assert(ui_help_active() == 0);
#endif

    ui_help_open("close with escape");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key(DSD_KEY_ESC) == 1);
    assert(ui_help_active() == 0);

    ui_help_open("close with shifted help");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key('H') == 1);
    assert(ui_help_active() == 0);

    ui_help_open("close with left");
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key(KEY_LEFT) == 1);
    assert(ui_help_active() == 0);
}

static void
test_help_scroll_navigation_clamps_to_content(void) {
    ui_help_open("scrollable help");
    assert(ui_help_active() == 1);
    ui_help_test_set_metrics(12, 4, -5);
    UiHelpTestSnapshot snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 0);
    assert(snapshot.line_count == 12);
    assert(snapshot.page_rows == 4);

    assert(ui_help_handle_key(KEY_DOWN) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 1);

    assert(ui_help_handle_key(KEY_NPAGE) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 4);

    assert(ui_help_handle_key(KEY_END) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 8);

    assert(ui_help_handle_key(KEY_DOWN) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 8);

    assert(ui_help_handle_key(KEY_PPAGE) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 5);

    assert(ui_help_handle_key(KEY_UP) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 4);

    assert(ui_help_handle_key(KEY_HOME) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 0);

    assert(ui_help_handle_key(KEY_UP) == 1);
    snapshot = ui_help_test_snapshot();
    assert(snapshot.scroll == 0);

    assert(ui_help_handle_key(KEY_RESIZE) == 1);
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key('x') == 1);
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key('Q') == 1);
    assert(ui_help_active() == 1);
    assert(ui_help_handle_key(27) == 1);
    assert(ui_help_active() == 0);
}

static void
test_help_wrap_text_contracts(void) {
    char line[64];

    int count = ui_help_wrap_line_for_test("alpha beta", 20, 0, line, sizeof line);
    assert(count == 1);
    assert(strcmp(line, "alpha beta") == 0);

    count = ui_help_wrap_line_for_test("   \nnext", 10, 0, line, sizeof line);
    assert(count == 2);
    assert(strcmp(line, "") == 0);

    count = ui_help_wrap_line_for_test("   \nnext", 10, 1, line, sizeof line);
    assert(count == 2);
    assert(strcmp(line, "next") == 0);

    count = ui_help_wrap_line_for_test("alpha beta\nsuperlongword tail", 6, 0, line, sizeof line);
    assert(count == 6);
    assert(strcmp(line, "alpha") == 0);

    count = ui_help_wrap_line_for_test("alpha beta\nsuperlongword tail", 6, 1, line, sizeof line);
    assert(count == 6);
    assert(strcmp(line, "beta") == 0);

    count = ui_help_wrap_line_for_test("alpha beta\nsuperlongword tail", 6, 2, line, sizeof line);
    assert(count == 6);
    assert(strcmp(line, "superl") == 0);

    count = ui_help_wrap_line_for_test("alpha beta\nsuperlongword tail", 6, 3, line, sizeof line);
    assert(count == 6);
    assert(strcmp(line, "ongwor") == 0);

    count = ui_help_wrap_line_for_test("alpha beta\nsuperlongword tail", 6, 5, line, sizeof line);
    assert(count == 6);
    assert(strcmp(line, "tail") == 0);

    count = ui_help_wrap_line_for_test(NULL, 12, 0, line, sizeof line);
    assert(count == 1);
    assert(strcmp(line, "") == 0);

    count = ui_help_wrap_line_for_test("ignored", 0, 0, line, sizeof line);
    assert(count == 0);
    assert(strcmp(line, "") == 0);
}

static void
test_chooser_layout_contracts(void) {
    static const char* const ITEMS[] = {"short", "a much longer option"};
    int h = -1;
    int w = -1;
    int y = -1;
    int x = -1;

    int max_item = ui_chooser_max_item_width_for_test(ITEMS, 2);
    assert(max_item == (int)strlen("a much longer option"));
    assert(ui_chooser_max_item_width_for_test(ITEMS, 0) == 0);

    assert(ui_chooser_layout_for_test("Pick", "Footer", max_item, 2, 24, 80, &h, &w, &y, &x) == 1);
    assert(h == 7);
    assert(w == 26);
    assert(y == 8);
    assert(x == 27);

    assert(ui_chooser_layout_for_test("Pick", "Footer", max_item, 12, 10, 24, &h, &w, &y, &x) == 1);
    assert(h == 8);
    assert(w == 22);
    assert(y == 1);
    assert(x == 1);

    assert(ui_chooser_layout_for_test("Pick", "Footer", max_item, 2, 3, 80, &h, &w, &y, &x) == 0);
    assert(ui_chooser_layout_for_test("Pick", "Footer", max_item, 2, 24, 7, &h, &w, &y, &x) == 0);
    assert(ui_chooser_layout_for_test(NULL, "Footer", max_item, 2, 24, 80, &h, &w, &y, &x) == 0);
    assert(ui_chooser_layout_for_test("Pick", NULL, max_item, 2, 24, 80, &h, &w, &y, &x) == 0);
}

/* Issue #672 (B7): the window is sized in cells, not bytes: "漢字漢字" is 12 bytes, and 8 cells on ncurses with UTF-8
   output, four ('?' each, or one cell each on PDCurses) otherwise. The footer is empty so the title sets the width in
   both: a six-cell footer would outgrow a four-cell title. */
static void
test_chooser_layout_measures_cells(void) {
    static const char kTitle[] = "\xE6\xBC\xA2\xE5\xAD\x97\xE6\xBC\xA2\xE5\xAD\x97";
    static const char* const WIDE[] = {"\xE6\xBC\xA2\xE5\xAD\x97\xE6\xBC\xA2\xE5\xAD\x97\xE6\xBC\xA2\xE5\xAD\x97"};
#if defined(DSD_USE_PDCURSES)
    const int two_cells = 0;
#else
    const int two_cells = ui_text_unicode_output();
#endif
    assert(ui_chooser_max_item_width_for_test(WIDE, 1) == (two_cells ? 12 : 6));
    int h = -1;
    int w = -1;
    int y = -1;
    int x = -1;
    assert(ui_chooser_layout_for_test(kTitle, "", 0, 1, 24, 80, &h, &w, &y, &x) == 1);
    assert(w == (two_cells ? 4 + 8 + 2 : 4 + 4 + 2));
}

/* ---- Owned prompts (issue #672, B8) ---- */

typedef struct {
    int disposed;
    int callbacks;
    int got_null;
    char text[32];
    int in_callback;
    int disposed_in_callback;
    int take;         /* 1: the callback takes the context and hands it to the next owned prompt */
    int fail_handoff; /* 1: that next prompt cannot allocate */
    void* taken_again;
} OwnedPrompt;

static OwnedPrompt g_owned;

static void
owned_prompt_dispose(void* user) {
    OwnedPrompt* p = (OwnedPrompt*)user;
    p->disposed++;
    if (p->in_callback) {
        p->disposed_in_callback = 1;
    }
}

static void
owned_prompt_done(void* user, const char* text) {
    OwnedPrompt* p = (OwnedPrompt*)user;
    p->in_callback = 1;
    p->callbacks++;
    p->got_null = (text == NULL);
    DSD_SNPRINTF(p->text, sizeof p->text, "%s", text ? text : "");
    if (p->take) {
        p->take = 0;
        void* taken = ui_prompt_take_context();
        assert(taken == p);
        p->taken_again = ui_prompt_take_context();
        if (p->fail_handoff) {
            ui_prompt_test_fail_next_alloc();
        }
        ui_prompt_open_string_owned("Next", NULL, 16, owned_prompt_done, taken, owned_prompt_dispose);
    }
    p->in_callback = 0;
}

static void
open_owned(void) {
    DSD_MEMSET(&g_owned, 0, sizeof g_owned);
    ui_prompt_open_string_owned("Owned", "ab", 16, owned_prompt_done, &g_owned, owned_prompt_dispose);
    assert(ui_prompt_active() == 1);
}

/* A borrowed prompt whose cancel opens another prompt, as a multi-step entry might. */
static void
cancel_opens_prompt(void* user, const char* text) {
    (void)user;
    if (!text) {
        ui_prompt_open_string_async("Follow-up", NULL, 8, capture_string_done, NULL);
    }
}

static void
test_owned_prompt(void) {
    /* Submit: the callback, then the dispose, once. */
    open_owned();
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_owned.callbacks == 1 && !g_owned.got_null && strcmp(g_owned.text, "ab") == 0);
    assert(g_owned.disposed == 1 && !g_owned.disposed_in_callback);
    assert(ui_prompt_active() == 0);

    /* Esc. */
    open_owned();
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_owned.callbacks == 1 && g_owned.got_null && g_owned.disposed == 1 && !g_owned.disposed_in_callback);

    /* Closed (the exit path): the cancel, then the dispose; a second close does nothing. */
    open_owned();
    ui_prompt_close_all();
    assert(g_owned.callbacks == 1 && g_owned.got_null && g_owned.disposed == 1);
    ui_prompt_close_all();
    assert(g_owned.callbacks == 1 && g_owned.disposed == 1);

    /* Replaced by another prompt: cancelled and disposed; the new prompt stays open. */
    open_owned();
    reset_string_capture();
    ui_prompt_open_string_async("Plain", NULL, 8, capture_string_done, NULL);
    assert(g_owned.callbacks == 1 && g_owned.got_null && g_owned.disposed == 1);
    assert(ui_prompt_active() == 1);
    assert(g_string_done_called == 0);
    ui_prompt_close_all();
    assert(g_string_done_called == 1 && g_string_was_null == 1);

    /* No buffer: the cancel and the dispose at once, nothing left open. */
    DSD_MEMSET(&g_owned, 0, sizeof g_owned);
    ui_prompt_test_fail_next_alloc();
    ui_prompt_open_string_owned("No memory", NULL, 16, owned_prompt_done, &g_owned, owned_prompt_dispose);
    assert(g_owned.callbacks == 1 && g_owned.got_null && g_owned.disposed == 1);
    assert(ui_prompt_active() == 0);

    /* Taken and handed to the next prompt: not disposed until that one is done. */
    open_owned();
    g_owned.take = 1;
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_owned.taken_again == NULL);
    assert(g_owned.disposed == 0);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_handle_key('z') == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_owned.callbacks == 2 && strcmp(g_owned.text, "z") == 0);
    assert(g_owned.disposed == 1);

    /* The same hand-off whose next prompt cannot allocate: still disposed exactly once. */
    open_owned();
    g_owned.take = 1;
    g_owned.fail_handoff = 1;
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_owned.callbacks == 2 && g_owned.got_null);
    assert(g_owned.disposed == 1);
    assert(ui_prompt_active() == 0);

    /* Nothing to take outside a callback, or in a borrowed prompt's. */
    assert(ui_prompt_take_context() == NULL);

    /* A prompt the closed prompt's cancel opens survives the close: the cancel runs after the old prompt is gone. */
    reset_string_capture();
    ui_prompt_open_string_async("Steps", NULL, 8, cancel_opens_prompt, NULL);
    ui_prompt_close_all();
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_handle_key('q') == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1 && strcmp(g_string_text, "q") == 0);
    assert(ui_prompt_active() == 0);

    /* Replaced while such a prompt is open: the follow-up its cancel opens is closed too (cancelled, so its context is
       released), and the new prompt is the one left open. */
    reset_string_capture();
    ui_prompt_open_string_async("Steps", NULL, 8, cancel_opens_prompt, NULL);
    open_owned();
    assert(g_string_done_called == 1 && g_string_was_null == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_owned.callbacks == 1 && strcmp(g_owned.text, "ab") == 0 && g_owned.disposed == 1);
}

/* ---- Implicit ownership and the secret prompt's mask (issue #672, B8; review round 1) ---- */

typedef struct {
    int callbacks;
    int got_null;
    int reopen;   /* 1: the callback reopens a prompt with its own context, without taking it */
    int borrowed; /* 1: that reopen is a plain (borrowed) open */
} HeapPrompt;

static int g_heap_prompt_disposed = 0;

static void
heap_prompt_dispose(void* user) {
    g_heap_prompt_disposed++;
    free(user);
}

static void
heap_prompt_done(void* user, const char* text) {
    HeapPrompt* p = (HeapPrompt*)user;
    p->callbacks++;
    p->got_null = (text == NULL);
    if (p->reopen) {
        p->reopen = 0;
        if (p->borrowed) {
            ui_prompt_open_string_async("Again", NULL, 8, heap_prompt_done, p);
        } else {
            ui_prompt_open_string_owned("Again", NULL, 8, heap_prompt_done, p, heap_prompt_dispose);
        }
    }
}

static HeapPrompt*
new_heap_prompt(int reopen, int borrowed) {
    HeapPrompt* p = (HeapPrompt*)calloc(1, sizeof(*p));
    assert(p != NULL);
    p->reopen = reopen;
    p->borrowed = borrowed;
    return p;
}

/* An owned chooser's callback that opens a plain prompt with its own context: the prompt takes the ownership over. */
static void
chooser_opens_prompt_done(void* user, int sel) {
    (void)sel;
    ui_prompt_open_string_async("From chooser", NULL, 8, heap_prompt_done, user);
}

static void
plain_prompt_after_cancel(void* user, const char* text) {
    (void)user;
    if (!text) {
        ui_prompt_open_string_async("Follow-up", NULL, 8, capture_string_done, NULL);
    }
}

static void
test_owned_prompt_reuse(void) {
    static const char* const ITEMS[] = {"One"};
    for (int borrowed = 0; borrowed <= 1; borrowed++) {
        /* A callback that reopens with its own context without taking it: no dispose under the new prompt. */
        g_heap_prompt_disposed = 0;
        HeapPrompt* p = new_heap_prompt(1, borrowed);
        ui_prompt_open_string_owned("Owned", NULL, 8, heap_prompt_done, p, heap_prompt_dispose);
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_heap_prompt_disposed == 0);
        assert(ui_prompt_active() == 1);
        assert(p->callbacks == 1);
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_heap_prompt_disposed == 1);
        assert(ui_prompt_active() == 0);

        /* An open over the open owned prompt handed its context: the old one is cancelled, not disposed. */
        g_heap_prompt_disposed = 0;
        p = new_heap_prompt(0, 0);
        ui_prompt_open_string_owned("Owned", NULL, 8, heap_prompt_done, p, heap_prompt_dispose);
        if (borrowed) {
            ui_prompt_open_string_async("Plain", NULL, 8, heap_prompt_done, p);
        } else {
            ui_prompt_open_string_owned("Again", NULL, 8, heap_prompt_done, p, heap_prompt_dispose);
        }
        assert(p->callbacks == 1 && p->got_null);
        assert(g_heap_prompt_disposed == 0);
        assert(ui_prompt_active() == 1);
        assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
        assert(g_heap_prompt_disposed == 1);
    }

    /* Across widgets: an owned chooser's callback hands its context to a plain prompt by opening it there. */
    g_heap_prompt_disposed = 0;
    HeapPrompt* p = new_heap_prompt(0, 0);
    ui_chooser_start_owned("Owned", ITEMS, 1, 0, chooser_opens_prompt_done, p, heap_prompt_dispose);
    assert(ui_chooser_handle_key('\n') == 1);
    assert(g_heap_prompt_disposed == 0);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_heap_prompt_disposed == 1);
}

/* A secret prompt that cannot allocate answers cancel at once; a plain prompt that cancel opens is not masked. */
static void
test_secret_mask_stays_with_its_prompt(void) {
    reset_string_capture();
    ui_prompt_test_fail_next_alloc();
    ui_prompt_open_secret_async("Secret", 16, plain_prompt_after_cancel, NULL);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_mask_active_for_test() == 0);
    ui_prompt_close_all();
    assert(g_string_done_called == 1 && g_string_was_null == 1);

    /* And a secret prompt that opens is masked. */
    ui_prompt_open_secret_async("Secret", 16, capture_string_done, NULL);
    assert(ui_prompt_mask_active_for_test() == 1);
    ui_prompt_close_all();
}

static void
test_prompt_layout_and_view_contracts(void) {
    assert(ui_prompt_center_axis_for_test(24, 8) == 8);
    assert(ui_prompt_center_axis_for_test(4, 9) == 0);

    assert(ui_prompt_fit_width_for_test(60, 80) == 60);
    assert(ui_prompt_fit_width_for_test(90, 80) == 78);
    assert(ui_prompt_fit_width_for_test(5, 80) == 10);
    assert(ui_prompt_fit_width_for_test(20, 3) == 0);
    assert(ui_prompt_fit_width_for_test(20, 8) == 8);

    assert(ui_prompt_fit_height_for_test(8, 24) == 8);
    assert(ui_prompt_fit_height_for_test(12, 8) == 6);
    assert(ui_prompt_fit_height_for_test(2, 10) == 6);
    assert(ui_prompt_fit_height_for_test(2, 5) == 3);
    assert(ui_prompt_fit_height_for_test(8, 2) == 0);

    int title_y = -2;
    int input_y = -2;
    int footer_y = -2;
    ui_prompt_rows_for_test(6, NULL, &input_y, &footer_y);
    assert(input_y == -2);
    assert(footer_y == -2);

    ui_prompt_rows_for_test(6, &title_y, &input_y, &footer_y);
    assert(title_y == 1);
    assert(input_y == 3);
    assert(footer_y == 4);
    ui_prompt_rows_for_test(5, &title_y, &input_y, &footer_y);
    assert(title_y == 1);
    assert(input_y == 2);
    assert(footer_y == 3);
    ui_prompt_rows_for_test(4, &title_y, &input_y, &footer_y);
    assert(title_y == 1);
    assert(input_y == 2);
    assert(footer_y == -1);
    ui_prompt_rows_for_test(3, &title_y, &input_y, &footer_y);
    assert(title_y == -1);
    assert(input_y == 1);
    assert(footer_y == -1);

    int field_col = -1;
    int field_right = -1;
    int field_width = -1;
    ui_prompt_field_geometry_for_test(12, &field_col, NULL, &field_width);
    assert(field_col == -1);
    assert(field_width == -1);

    ui_prompt_field_geometry_for_test(12, &field_col, &field_right, &field_width);
    assert(field_col == 4);
    assert(field_right == 10);
    assert(field_width == 6);
    ui_prompt_field_geometry_for_test(4, &field_col, &field_right, &field_width);
    assert(field_col == 2);
    assert(field_right == 2);
    assert(field_width == 1);
    ui_prompt_field_geometry_for_test(2, &field_col, &field_right, &field_width);
    assert(field_col == 2);
    assert(field_right == 0);
    assert(field_width == 1);

    UiPromptViewTestSnapshot view = ui_prompt_view_for_test("abc", 99, 4, 12, 8);
    assert(view.start == 0);
    assert(view.cursor == 3);
    assert(view.show_left_ellipsis == 0);
    assert(view.cursor_x == 7);

    view = ui_prompt_view_for_test("abcdefghij", 10, 4, 12, 8);
    assert(view.start == 6);
    assert(view.cursor == 10);
    assert(view.show_left_ellipsis == 1);
    assert(view.cursor_x == 11);

    view = ui_prompt_view_for_test("abcdefghij", 2, 4, 12, 8);
    assert(view.start == 0);
    assert(view.cursor == 2);
    assert(view.show_left_ellipsis == 0);
    assert(view.cursor_x == 6);

    view = ui_prompt_view_for_test("abcdefghij", 9, 4, 12, 3);
    assert(view.start == 7);
    assert(view.cursor == 9);
    assert(view.show_left_ellipsis == 0);
    assert(view.cursor_x == 6);

    view = ui_prompt_view_for_test(NULL, 99, -5, 0, 8);
    assert(view.start == 0);
    assert(view.cursor == 0);
    assert(view.show_left_ellipsis == 0);
    assert(view.cursor_x == 2);
}

/* Issue #1037: a number prompt's prefill is written in the "C" locale its parser reads: under a comma locale "1,250000"
   was refused when the prompt was accepted unchanged. */
static void
expect_prefill_accepted_unchanged(double initial) {
    reset_double_capture();
    ui_prompt_open_double_async("Number", initial, capture_double_done, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    if (g_double_done_called != 1 || g_double_ok != 1 || !dsd_double_same_bits(g_double_value, initial)) {
        DSD_FPRINTF(stderr, "a prefill of %.17g accepted unchanged gave ok %d, %.17g\n", initial, g_double_ok,
                    g_double_value);
        assert(0);
    }
}

/* Issue #1037 (gate r11): the prefill holds every digit the value needs, so accepting it unchanged keeps the value
   ("%.6f" turned 1e-20 into 0, which switches a P25 error hold off). */
static void
test_double_prefill_keeps_the_value(void) {
    expect_prefill_accepted_unchanged(1e-20);
    expect_prefill_accepted_unchanged(0.1);
    expect_prefill_accepted_unchanged(-40.05);
    if (dsd_test_use_comma_numeric_locale() != NULL) {
        expect_prefill_accepted_unchanged(1e-20);
        expect_prefill_accepted_unchanged(-40.05);
        (void)setlocale(LC_NUMERIC, "C");
    }
}

static void
test_double_prefill_in_a_comma_locale(void) {
    if (dsd_test_use_comma_numeric_locale() == NULL) {
        printf("UI_PROMPT_VALIDATION: no comma-decimal locale installed; the prefill check is skipped\n");
        return;
    }
    reset_double_capture();
    ui_prompt_open_double_async("Number", 1.25, capture_double_done, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    (void)setlocale(LC_NUMERIC, "C");
    assert(g_double_done_called == 1);
    assert(g_double_ok == 1);
    assert(g_double_value > 1.249 && g_double_value < 1.251);
}

/* The decoder side of the terminal's re-parse (menu_env.c asks it to apply the config it published); UI_MENU_ENV pins
   what it is asked. */
int
dsd_app_command_action(int cmd_id) {
    (void)cmd_id;
    return DSD_APP_COMMAND_SUBMIT_QUEUED;
}

/* Issue #1037 (S5): more values whose prefill must read back bit for bit: 17 significant digits, a value just off a
   round one, a tiny normal, a whole number. */
static void
test_double_prompt_unchanged_keeps_its_value(void) {
    static const double values[] = {12.345678901234567, -0.04, -80.000000000000014, 1e-300, 7.0};
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        expect_prefill_accepted_unchanged(values[i]);
        assert(g_status_called == 0);
    }
}

static env_edit_result g_snr_edit = ENV_EDIT_OUT_OF_RANGE;

static void
edit_snr(void* user, int ok, double value) {
    (void)user;
    char why[160];
    g_snr_edit = ok ? env_edit_double("DSD_NEO_AUTO_PPM_SNR_DB", value, why, sizeof why) : ENV_EDIT_OUT_OF_RANGE;
}

/* Issue #1037 (S5): the auto-PPM SNR prompt accepted unchanged, through the real writer and re-parse: the threshold in
   force afterwards is the one it opened on (the writer's six digits used to make it 12.3457). */
static void
test_unchanged_prompt_keeps_the_setting_in_force(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "12.345678901234567") == 0);
    assert(dsd_neo_config_init_checked() == 0);
    const double before = dsd_neo_get_config()->auto_ppm_snr_db;
    assert(before > 12.3456789 && before < 12.3456790);
    g_snr_edit = ENV_EDIT_OUT_OF_RANGE;
    ui_prompt_open_double_async("Auto-PPM SNR threshold (dB)", before, edit_snr, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_snr_edit == ENV_EDIT_APPLIED);
    assert(dsd_double_same_bits(dsd_neo_get_config()->auto_ppm_snr_db, before));
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

/* Issue #1037 (review): the same round trip with a decimal-comma locale active: the prefill accepted unchanged and an
   edited value typed with a '.' go through the checked edit, which stores '.' text the runtime publishes. */
static void
test_prompt_edit_round_trip_in_a_comma_locale(void) {
    const char* chosen = dsd_test_use_comma_numeric_locale();
    if (chosen == NULL) {
        printf("UI_PROMPT_VALIDATION: no comma-decimal locale installed; the prompt round trip check is skipped\n");
        return;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "12.345678901234567") == 0);
    assert(dsd_neo_config_init_checked() == 0);
    const double before = dsd_neo_get_config()->auto_ppm_snr_db;
    g_snr_edit = ENV_EDIT_OUT_OF_RANGE;
    ui_prompt_open_double_async("Auto-PPM SNR threshold (dB)", before, edit_snr, NULL);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_snr_edit == ENV_EDIT_APPLIED);
    char text[64];
    assert(dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text) != NULL);
    if (strcmp(text, "12.345678901234567") != 0) {
        DSD_FPRINTF(stderr, "under %s the unchanged prompt stored \"%s\"\n", chosen, text);
        assert(0);
    }
    assert(dsd_double_same_bits(dsd_neo_get_config()->auto_ppm_snr_db, before));

    g_snr_edit = ENV_EDIT_OUT_OF_RANGE;
    ui_prompt_open_double_async("Auto-PPM SNR threshold (dB)", before, edit_snr, NULL);
    clear_prompt_prefill();
    clear_prompt_prefill();
    type_text("17.5");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_snr_edit == ENV_EDIT_APPLIED);
    assert(dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text) != NULL && strcmp(text, "17.5") == 0);
    assert(dsd_neo_get_config()->auto_ppm_snr_db_is_set);
    assert(dsd_double_same_bits(dsd_neo_get_config()->auto_ppm_snr_db, 17.5));
    (void)setlocale(LC_NUMERIC, "C");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
}

int
main(void) {
    /* A UTF-8 locale where one exists, whatever the environment says: the multibyte rule is the input the prompt
       must handle, and glibc reads key codes above 0xFF past its table there (B7). */
    static const char* const utf8_locales[] = {"C.UTF-8", "en_US.UTF-8", "UTF-8"};
    for (size_t i = 0; i < sizeof utf8_locales / sizeof utf8_locales[0]; i++) {
        if (setlocale(LC_CTYPE, utf8_locales[i]) && MB_CUR_MAX > 1) {
            break;
        }
    }
    test_string_prompt_completion_paths();
    test_string_prompt_key_edges();
    test_string_prompt_cursor_editing();
    test_typed_prompt_validation();
    test_double_prefill_in_a_comma_locale();
    test_double_prefill_keeps_the_value();
    test_double_prompt_unchanged_keeps_its_value();
    test_unchanged_prompt_keeps_the_setting_in_force();
    test_prompt_edit_round_trip_in_a_comma_locale();
    test_int_prompt_rejects_out_of_range();
    test_prompt_ignores_non_character_keys();
    test_prompt_marks_unholdable_characters();
    test_prompt_keypad_character_keys();
    test_prompt_keypad_enter_submits();
    test_typed_prompt_cancel_paths();
    test_chooser_edge_paths();
    test_chooser_page_navigation_clamps_selection();
    test_chooser_up_down_wraparound();
    test_help_activation_and_close_keys();
    test_help_scroll_navigation_clamps_to_content();
    test_help_wrap_text_contracts();
    test_chooser_layout_contracts();
    test_chooser_layout_measures_cells();
    test_owned_prompt();
    test_owned_prompt_reuse();
    test_secret_mask_stays_with_its_prompt();
    test_prompt_layout_and_view_contracts();
    printf("UI_PROMPT_VALIDATION: OK\n");
    return 0;
}
