// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/ui/keymap.h>
#include <locale.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <time.h>
#include "menu_prompts.h"
#include "ui_keys.h"

static int g_string_done_called = 0;
static int g_string_was_null = 0;
static int g_string_overflow = 0;
static char g_string_text[128];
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
    g_string_overflow = 0;
    g_string_text[0] = '\0';
}

static void
capture_string_done(void* user, const char* text) {
    (void)user;
    g_string_done_called++;
    g_string_was_null = (text == NULL);
    g_string_overflow = ui_prompt_whole_refusal();
    if (text) {
        DSD_SNPRINTF(g_string_text, sizeof g_string_text, "%s", text);
    } else {
        g_string_text[0] = '\0';
    }
}

static void
type_text(const char* text) {
    for (const char* p = text; p && *p; p++) {
        assert(ui_prompt_handle_key((unsigned char)*p) == 1);
    }
}

// The mask changes what is drawn, never what the callback receives.
static void
test_secret_prompt_masks_display_but_not_payload(void) {
    char shown[64];

    reset_string_capture();
    ui_prompt_open_secret_async("RadioReference password", 16, capture_string_done, NULL);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_mask_active_for_test() == 1);

    type_text("s3c");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "***") == 0);

    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0);
    assert(strcmp(g_string_text, "s3c") == 0);
    assert(ui_prompt_active() == 0);
    assert(ui_prompt_mask_active_for_test() == 0);
}

// A plain string prompt keeps rendering its real text.
static void
test_string_prompt_is_not_masked(void) {
    char shown[64];

    reset_string_capture();
    ui_prompt_open_string_async("Plain", NULL, 16, capture_string_done, NULL);
    assert(ui_prompt_mask_active_for_test() == 0);
    type_text("s3c");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "s3c") == 0);
    (void)ui_prompt_zeroed_on_close_for_test();
    assert(ui_prompt_handle_key('\r') == 1);
    assert(strcmp(g_string_text, "s3c") == 0);
    // Unmasked, its whole buffer is still zeroed on close: the environment editor's value prompt can hold a token.
    assert(ui_prompt_zeroed_on_close_for_test() == 16);
}

// A plain prompt closed by force, or cancelled, zeroes its buffer as a submitted one does (#782).
static void
test_plain_prompt_zeroes_on_every_close(void) {
    reset_string_capture();
    ui_prompt_open_string_async("Env value", "prefilled", 32, capture_string_done, NULL);
    (void)ui_prompt_zeroed_on_close_for_test();
    ui_prompt_close_all();
    assert(g_string_done_called == 1 && g_string_was_null == 1);
    assert(ui_prompt_zeroed_on_close_for_test() == 32);

    reset_string_capture();
    ui_prompt_open_string_async("Env value", NULL, 24, capture_string_done, NULL);
    type_text("tok");
    (void)ui_prompt_zeroed_on_close_for_test();
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_string_was_null == 1);
    assert(ui_prompt_zeroed_on_close_for_test() == 24);
}

// Esc delivers NULL, exactly as it does for a plain string prompt.
static void
test_secret_prompt_cancel_delivers_null(void) {
    reset_string_capture();
    ui_prompt_open_secret_async("RadioReference password", 16, capture_string_done, NULL);
    type_text("s3cr3t");
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1);
    assert(strcmp(g_string_text, "") == 0);
    assert(ui_prompt_active() == 0);
    assert(ui_prompt_mask_active_for_test() == 0);
}

// Force-close without an explicit completion also cancels, and clears the mask.
static void
test_secret_prompt_force_close_cancels(void) {
    reset_string_capture();
    ui_prompt_open_secret_async("Forced", 16, capture_string_done, NULL);
    type_text("pw");
    ui_prompt_close_all();
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1);
    assert(ui_prompt_mask_active_for_test() == 0);
}

// ui_prompt_insert_char inserts while len + 1 < cap, so it accepts bytes while
// len <= cap - 2 and the longest secret that survives is cap - 1 -- the ordinary
// calloc(cap, 1) capacity of characters plus the NUL. Typing past the ceiling is
// silently dropped, which is what the fifth byte here proves.
static void
test_secret_prompt_capacity_is_cap_minus_one(void) {
    reset_string_capture();
    ui_prompt_open_secret_async("Tiny", 5, capture_string_done, NULL);
    type_text("abcde");
    assert(ui_prompt_handle_key(KEY_ENTER) == 1);
    assert(g_string_done_called == 1);
    assert(strcmp(g_string_text, "abcd") == 0);
}

// A character the field cannot hold becomes a '?' byte here too: shown masked,
// delivered as typed so a wrong secret fails instead of shrinking silently.
static void
test_secret_prompt_keeps_unholdable_character_as_placeholder(void) {
    char shown[64];

    reset_string_capture();
    ui_prompt_open_secret_async("Secret", 16, capture_string_done, NULL);
    type_text("a");
    assert(ui_prompt_handle_key(UI_KEY_WIDE_CHAR) == 1);
    type_text("b");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "***") == 0);
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(strcmp(g_string_text, "a?b") == 0);
}

// The display hook is defensive about its own arguments and truncates safely.
static void
test_display_text_hook_arguments(void) {
    char shown[4];

    assert(ui_prompt_active() == 0);
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 0);
    assert(shown[0] == '\0');
    assert(ui_prompt_display_text_for_test(NULL, sizeof shown) == 0);

    reset_string_capture();
    ui_prompt_open_secret_async("Truncating", 32, capture_string_done, NULL);
    type_text("abcdefgh");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "***") == 0);
    ui_prompt_close_all();
}

// A whole-value prompt (the stream keys, issue #1037) takes what fits as a secret prompt does: masked, delivered as
// typed, wiped on close, and nothing reads as an overflow.
static void
test_whole_prompt_delivers_what_fits(void) {
    char shown[64];

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 5, capture_string_done, NULL);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_mask_active_for_test() == 1);
    type_text("abcd");
    assert(ui_prompt_display_text_for_test(shown, sizeof shown) == 1);
    assert(strcmp(shown, "****") == 0);
    (void)ui_prompt_zeroed_on_close_for_test();
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 0 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    assert(strcmp(g_string_text, "abcd") == 0);
    assert(ui_prompt_zeroed_on_close_for_test() == 5);
    assert(ui_prompt_whole_refusal() == UI_PROMPT_WHOLE_SENT);
}

// A character typed into a full field is remembered: Enter then closes the prompt, wipes it and delivers no text,
// the callback learning it was an overflow. Deleting back under the cap does not forget it.
static void
test_whole_prompt_refuses_typed_overflow(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 5, capture_string_done, NULL);
    type_text("abcde");
    assert(ui_prompt_handle_key(KEY_BACKSPACE) == 1);
    assert(ui_prompt_handle_key(KEY_BACKSPACE) == 1);
    (void)ui_prompt_zeroed_on_close_for_test();
    assert(ui_prompt_handle_key(KEY_ENTER) == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1);
    assert(g_string_overflow == UI_PROMPT_WHOLE_TOO_LONG);
    assert(ui_prompt_active() == 0);
    assert(ui_prompt_zeroed_on_close_for_test() == 5);
    assert(ui_prompt_whole_refusal() == UI_PROMPT_WHOLE_SENT); /* only inside the callback */
}

// A paste arrives as keys: the same, however far past the cap it runs.
static void
test_whole_prompt_refuses_pasted_overflow(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 16, capture_string_done, NULL);
    type_text("0123456789ABCDEF0123456789ABCDEF");
    assert(ui_prompt_handle_key('\n') == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_TOO_LONG);
    assert(g_string_text[0] == '\0');
}

// Esc after an overflow is a cancel, not a refusal; a forced close too.
static void
test_whole_prompt_cancel_is_not_a_refusal(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 5, capture_string_done, NULL);
    type_text("abcdef");
    assert(ui_prompt_handle_key(DSD_KEY_ESC) == 1);
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_SENT);

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 5, capture_string_done, NULL);
    type_text("abcdef");
    ui_prompt_close_all();
    assert(g_string_done_called == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
}

// The overflow belongs to the prompt it happened in: the next one starts clean, and a plain secret prompt still takes
// what fits and drops the rest.
static void
test_overflow_does_not_outlive_its_prompt(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 5, capture_string_done, NULL);
    type_text("abcdef");
    ui_prompt_open_secret_whole_async("Whole again", 5, capture_string_done, NULL);
    assert(g_string_done_called == 1 && g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    reset_string_capture();
    type_text("ab");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_overflow == UI_PROMPT_WHOLE_SENT && strcmp(g_string_text, "ab") == 0);

    reset_string_capture();
    ui_prompt_open_secret_async("Plain secret", 5, capture_string_done, NULL);
    type_text("abcdef");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    assert(strcmp(g_string_text, "abcd") == 0);
}

// A tab is a separator the key loaders read: a whole-value prompt keeps it as a byte (a plain prompt drops it), so
// words a tab separates reach the callback apart, and the tab counts toward the cap.
static void
test_whole_prompt_keeps_tabs(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 8, capture_string_done, NULL);
    type_text("12\t34");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    assert(strcmp(g_string_text, "12\t34") == 0);

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 8, capture_string_done, NULL);
    type_text("123\t4567");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_TOO_LONG);
}

// Every ASCII blank the key loaders read (tab, vertical tab, form feed) is kept as a byte and counted toward the cap.
// A blank-only value is delivered as typed; the key callbacks treat it as empty.
static void
test_whole_prompt_keeps_every_blank(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 8, capture_string_done, NULL);
    type_text("1\v2\f3");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    assert(strcmp(g_string_text, "1\v2\f3") == 0);

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 4, capture_string_done, NULL);
    type_text("123\f");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_TOO_LONG);
}

// A character the field cannot keep (a control byte) is never dropped silently in a whole-value prompt: Enter refuses,
// naming that reason. A '?' typed as itself is kept; a plain secret prompt still drops the control byte.
static void
test_whole_prompt_refuses_an_unkept_character(void) {
    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 16, capture_string_done, NULL);
    type_text("12\x01"
              "34");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_UNKEPT);

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 3, capture_string_done, NULL);
    type_text("\x01"
              "123");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_TOO_LONG); /* the longer reason first */

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 16, capture_string_done, NULL);
    type_text("1?2");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && strcmp(g_string_text, "1?2") == 0);

    reset_string_capture();
    ui_prompt_open_secret_async("Plain secret", 16, capture_string_done, NULL);
    type_text("12\x01"
              "34");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && strcmp(g_string_text, "1234") == 0);
}

// A whole-value prompt keeps printable ASCII and blanks only: a character outside them (one the field shows as '?', a
// non-ASCII byte, a stray UTF-8 continuation byte from a paste in another encoding) is never dropped or replaced
// silently; Enter refuses the value. Function keys that are not characters change nothing.
static void
whole_prompt_refuses_outside_ascii(void) {
    static const int outside[] = {UI_KEY_WIDE_CHAR, 0xA0, 0xE9, 0x80, 0xFF};
    for (size_t i = 0; i < sizeof outside / sizeof outside[0]; i++) {
        reset_string_capture();
        ui_prompt_open_secret_whole_async("Whole", 16, capture_string_done, NULL);
        type_text("12");
        assert(ui_prompt_handle_key(outside[i]) == 1);
        type_text("34");
        assert(ui_prompt_handle_key('\r') == 1);
        assert(g_string_was_null == 1 && g_string_overflow == UI_PROMPT_WHOLE_UNKEPT);
    }
}

static void
test_whole_prompt_is_ascii_only(void) {
    whole_prompt_refuses_outside_ascii();
    /* In a UTF-8 locale ncurses hands a stray continuation byte over as a byte that adds nothing to a plain prompt: a
       whole-value prompt refuses it too. Run where such a locale exists. */
    const char* saved = setlocale(LC_CTYPE, NULL);
    char saved_copy[64];
    DSD_SNPRINTF(saved_copy, sizeof saved_copy, "%s", saved ? saved : "C");
    if (setlocale(LC_CTYPE, "C.UTF-8") || setlocale(LC_CTYPE, "en_US.UTF-8")) {
        whole_prompt_refuses_outside_ascii();
    }
    (void)setlocale(LC_CTYPE, saved_copy);

    reset_string_capture();
    ui_prompt_open_secret_whole_async("Whole", 16, capture_string_done, NULL);
    type_text("12");
    assert(ui_prompt_handle_key(KEY_F(5)) == 1);
    type_text("34");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && strcmp(g_string_text, "1234") == 0);
}

/* The callback of a refused whole-value prompt that opens another prompt whose allocation fails: the inner, at-once
   cancel reads no refusal, and the outer callback still reads its own after it. */
static int g_nested_inner_reason = -1;
static int g_nested_outer_after = -1;

static void
nested_inner_done(void* user, const char* text) {
    (void)user;
    assert(text == NULL);
    g_nested_inner_reason = ui_prompt_whole_refusal();
}

static void
nested_outer_done(void* user, const char* text) {
    (void)user;
    assert(text == NULL);
    ui_prompt_test_fail_next_alloc();
    ui_prompt_open_secret_whole_async("Inner", 8, nested_inner_done, NULL);
    g_nested_outer_after = ui_prompt_whole_refusal();
}

static void
test_whole_refusal_survives_a_nested_cancel(void) {
    g_nested_inner_reason = -1;
    g_nested_outer_after = -1;
    ui_prompt_open_secret_whole_async("Outer", 4, nested_outer_done, NULL);
    type_text("12345");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_nested_inner_reason == UI_PROMPT_WHOLE_SENT);
    assert(g_nested_outer_after == UI_PROMPT_WHOLE_TOO_LONG);
    assert(ui_prompt_whole_refusal() == UI_PROMPT_WHOLE_SENT);
}

/* A whole-value prompt whose allocation fails answers cancel at once; a plain prompt its callback opens takes neither
   mode: it is unmasked, and a full field still submits what fit. */
static void
open_plain_from_cancel(void* user, const char* text) {
    (void)user;
    assert(text == NULL);
    ui_prompt_open_string_async("Plain after", NULL, 4, capture_string_done, NULL);
}

static void
test_failed_whole_prompt_leaves_a_plain_one_plain(void) {
    reset_string_capture();
    ui_prompt_test_fail_next_alloc();
    ui_prompt_open_secret_whole_async("Whole", 8, open_plain_from_cancel, NULL);
    assert(ui_prompt_active() == 1);
    assert(ui_prompt_mask_active_for_test() == 0);
    type_text("12345");
    assert(ui_prompt_handle_key('\r') == 1);
    assert(g_string_was_null == 0 && g_string_overflow == UI_PROMPT_WHOLE_SENT);
    assert(strcmp(g_string_text, "123") == 0);
}

int
main(void) {
    test_secret_prompt_masks_display_but_not_payload();
    test_string_prompt_is_not_masked();
    test_plain_prompt_zeroes_on_every_close();
    test_secret_prompt_cancel_delivers_null();
    test_secret_prompt_force_close_cancels();
    test_secret_prompt_capacity_is_cap_minus_one();
    test_secret_prompt_keeps_unholdable_character_as_placeholder();
    test_display_text_hook_arguments();
    test_whole_prompt_delivers_what_fits();
    test_whole_prompt_keeps_tabs();
    test_whole_prompt_keeps_every_blank();
    test_whole_prompt_refuses_an_unkept_character();
    test_whole_prompt_is_ascii_only();
    test_whole_refusal_survives_a_nested_cancel();
    test_failed_whole_prompt_leaves_a_plain_one_plain();
    test_whole_prompt_refuses_typed_overflow();
    test_whole_prompt_refuses_pasted_overflow();
    test_whole_prompt_cancel_is_not_a_refusal();
    test_overflow_does_not_outlive_its_prompt();

    // The prompt widget never echoes typed text to the status line.
    assert(g_status_called == 0);
    assert(g_status_text[0] == '\0');

    printf("UI_PROMPT_SECRET: OK\n");
    return 0;
}
