// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * UI_SHARED_SYSTEMS_*: the terminal's "Systems..." on the shared library, driven by keys: what it lists, the line that
 * starts one, and the removal with its question, while another real program changes or locks the library.
 * One case per run, named by the first argument.
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/library_imports.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ui_async.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "managed_host.h"
#include "menu_prompts.h"
#include "second_process.h"
#include "shared_imports_host.h"
#include "systems_menu.h"
#include "ui_job.h"
#include "ui_text.h"

#define UID(n) "0a0b0c0d-0000-4000-8000-00000000000" #n

#define SITE_A                                                                                                         \
    "{\"uid\":\"" UID(1) "\",\"name\":\"County - Site A\",\"sourceType\":\"usb\",\"rtlSerial\":\"00000001\","          \
                         "\"freqMhz\":\"851.0125\",\"decodeFlag\":\"-ft\",\"lastHeard\":%lld}"
#define SITE_B                                                                                                         \
    "{\"uid\":\"" UID(2) "\",\"name\":\"County - Site B\",\"sourceType\":\"rtltcp\",\"host\":\"192.0.2.1\","           \
                         "\"port\":1234,\"freqMhz\":\"852.5\",\"decodeFlag\":\"-mq\"}"
#define TOWER                                                                                                          \
    "{\"uid\":\"" UID(3) "\",\"name\":\"Tower (west)\",\"sourceType\":\"airspy\",\"freqMhz\":\"118.1\","               \
                         "\"decodeFlag\":\"-fM\",\"encKeyType\":\"hex\",\"encKeyValue\":\"0123456789\"}"

/* What reserves files for a command does it through this (tests/CMakeLists.txt); nothing here sends one. */
#undef dsd_managed_reserve
int dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);
int test_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);

int
test_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out) {
    return dsd_managed_reserve(paths, count, export_path, out);
}

static char g_last_line[512];

void
ui_say_at_end(const char* line) {
    DSD_SNPRINTF(g_last_line, sizeof g_last_line, "%s", line);
}

static void
put_store(const char* name, const char* text) {
    put_new(store_path(name), text);
}

/* The three systems, the first heard @p ago seconds ago. */
static void
put_systems(int64_t ago) {
    char text[2048];
    DSD_SNPRINTF(text, sizeof text, "[" SITE_A "," SITE_B "," TOWER "]", (long long)(dsd_realtime_time() - ago));
    put_store("saved_systems.json", text);
}

static const char*
scan_list(const char* uid, const char* name, const char* system) {
    static char text[512];
    DSD_SNPRINTF(
        text, sizeof text,
        "{\"uid\":\"%s\",\"name\":\"%s\",\"entries\":[{\"uid\":\"e%s\",\"kind\":\"system\",\"systemUid\":\"%s\"}]}",
        uid, name, uid, system);
    return text;
}

static void
open_list(void) {
    act_systems(NULL);
    let_it_finish();
}

static void
press(int key) {
    ui_chooser_test_drawn(); /* there is no screen */
    assert(ui_chooser_handle_key(key) == 1);
    let_it_finish();
}

/* Pick row @p row, wherever the bar is. */
static void
pick_row(int row) {
    assert(ui_chooser_handle_key(KEY_HOME) == 1);
    pick(row);
    let_it_finish();
}

static void
expect_closed(void) {
    expect_nothing_open();
    assert(ui_systems_live_contexts_for_test() == 0);
}

static void
begin(void) {
    make_library();
    terminal_begin();
}

static int
finish(void) {
    press(27);
    expect_closed();
    terminal_end();
    return 0;
}

static const char* const k_actions[] = {"Start...", "Remove...", NULL};
static const char* const k_answers[] = {"Cancel", "Remove", NULL};

/* ---- The list ---- */

/* The receiver of each row stands before the last column. */
static void
expect_receivers(const char* first, const char* second, const char* third) {
    const char* const wanted[] = {first, second, third};
    for (int i = 0; i < 3; i++) {
        if (strstr(ui_chooser_test_item(i), wanted[i]) == NULL) {
            DSD_FPRINTF(stderr, "row: \"%s\"\n not: \"%s\"\n", ui_chooser_test_item(i), wanted[i]);
            assert(0);
        }
    }
}

static int
case_list(void) {
    begin();
    /* Nothing there, and nothing that can be read, are told apart. */
    open_list();
    expect_status("No saved systems yet. Add them in the desktop window.");
    expect_closed();
    put_store("saved_systems.json", "{");
    open_list();
    expect_status("The store of the saved systems is damaged. What could be read of it is listed.");
    expect_closed();
    assert(dsd_remove_file(store_path("saved_systems.json")) == 0);
    assert(dsd_mkdir(store_path("saved_systems.json"), 0700) == 0);
    open_list();
    expect_status("Your lists cannot be read now. Nothing was changed.");
    expect_closed();
    assert(dsd_rmdir(store_path("saved_systems.json")) == 0);

    put_systems(2 * 86400 + 60);
    open_list();
    expect_status("");
    static const char* const rows[] = {"County - Site A      P25      851.0125  USB 00000001            2 days ago",
                                       "County - Site B      P25 LSM  852.5     RTL-TCP 192.0.2.1:1234  never     ",
                                       "Tower (west)         AM       118.1     Airspy                  never     ",
                                       NULL};
    expect_chooser("Systems", rows);
    /* What is set for all systems is what a start would use. */
    press(27);
    put_store("settings.json", "{\"receiver/choice\":\"{\\\"kind\\\":\\\"usb\\\",\\\"rtlSerial\\\":\\\"7\\\"}\"}");
    open_list();
    expect_receivers("USB 7", "USB 7", "USB 7");
    press(27);
    put_store("settings.json", "{\"receiver/choice\":\"{\"}"); /* a start is refused */
    open_list();
    expect_receivers("not known", "not known", "not known");
    press(27);
    put_store("settings.json", "no store");
    open_list();
    expect_receivers("not known", "not known", "not known");
    press(27);
    put_store("settings.json", "{\"decode/extraArgs\":\"-i rtl:0\"}");
    open_list();
    expect_receivers("by its options", "by its options", "by its options");
    assert(strstr(ui_chooser_test_item(0), "851.0125") == NULL);
    press(27);
    /* What is no radio is not tuned. An option can choose another mode, and what was confirmed while listening wins. */
    put_store("settings.json", "{\"receiver/choice\":\"{\\\"kind\\\":\\\"usb\\\"}\"}");
    put_store("saved_systems.json",
              "[{\"uid\":\"" UID(
                  1) "\",\"name\":\"Tape\",\"sourceType\":\"file\",\"filePath\":\"/r/old/tape.wav\","
                     "\"freqMhz\":\"851.0125\",\"extraArgs\":\"-fs\"},"
                     "{\"uid\":\"" UID(
                         2) "\",\"sourceType\":\"tcp\",\"host\":\"192.0.2.7\",\"port\":7355,"
                            "\"decodeFlag\":\"-fi\",\"extraArgs\":\"-fs\",\"radioSettings\":{\"decodeFlag\":\"-fi\"}},"
                            "{\"uid\":\"" UID(
                                3) "\",\"name\":\"Odd\",\"sourceType\":\"udp\",\"port\":7355,\"decodeFlag\":\"-fh\"}]");
    open_list();
    static const char* const others[] = {"Tape                                     custom  tape.wav            never",
                                         "(no name)                                NXDN48  TCP 192.0.2.7:7355  never",
                                         "Odd                                      custom  UDP 7355            never",
                                         NULL};
    expect_chooser("Systems", others);
    return finish();
}

/* What is shown of a receiver holds no key or password, and is what a start opens. */
static int
case_receivers(void) {
#define ON(n, source, more)                                                                                            \
    "{\"uid\":\"" UID(n) "\",\"name\":\"One\",\"freqMhz\":\"851.0125\",\"sourceType\":\"" source "\"," more "}"
    static const char* const systems[][2] = {
        {ON(1, "rtltcp", "\"host\":\"user:secret@192.0.2.1\",\"port\":1234"), "  not known "},
        {ON(1, "tcp", "\"host\":\"192.0.2.1/?secret\",\"port\":1234"), "  not known "},
        {ON(1, "usb", "\"rtlSerial\":\"a:secret\""), "  not known "},
        {ON(1, "airspy", "\"airspy\":{\"serial\":\"secret\"}"), "  not known "},
        {ON(1, "file", "\"filePath\":\"http://192.0.2.1/clip.wav?key=/secret\""), "  not known "},
        {ON(1, "file", "\"filePath\":\"https://user:secret@h?stream=1\""), "  not known "},
        {ON(1, "file", "\"filePath\":\"/r/clip.wav?key=/secret\""), "  clip.wav "},
        {ON(1, "usb", "\"decodeFlag\":\"\\u00a0-fi\\u00a0\""), "  NXDN48  851.0125 "},
        {ON(1, "airspy", "\"airspy\":{\"serial\":\"0000000000000001\"}"), "  Airspy 0000000000000001 "},
        {ON(1, "airspy",
            "\"airspy\":{\"serial\":\"0000000000000001\"},\"extraArgs\":\"--airspy-serial 0000000000000002\""),
         "  by its options "},
        /* A start takes a space that is none of ASCII off both ends. */
        {ON(1, "usb", "\"extraArgs\":\"\\u00a0-i rtl:0:855M\\u00a0\""), "  by its options "},
        {ON(1, "usb", "\"lastHeard\":-9223372036854775808"), "  never"},
    };
    begin();
    for (size_t i = 0; i < sizeof systems / sizeof systems[0]; i++) {
        char text[512];
        DSD_SNPRINTF(text, sizeof text, "[%s]", systems[i][0]);
        put_store("saved_systems.json", text);
        open_list();
        const char* row = ui_chooser_test_item(0);
        if (strstr(row, systems[i][1]) == NULL || strstr(row, "secret") != NULL) {
            DSD_FPRINTF(stderr, "row: \"%s\"\n not: \"%s\"\n", row, systems[i][1]);
            assert(0);
        }
        press(27);
    }
    open_list();
    return finish();
}

/* Each mode that the window's picker has (capture_decode_flags()) is called by its name. */
static int
case_modes(void) {
    static const char* const flags[] = {"",    "-ft", "-mq", "-fs", "-fi", "-fn", "-fm",
                                        "-fd", "-fy", "-fz", "-fT", "-fA", "-fM"};
    static const char* const names[] = {"Auto",   "P25", "P25 LSM", "DMR",   "NXDN48", "NXDN96", "dPMR",
                                        "D-STAR", "YSF", "M17",     "TETRA", "NFM",    "AM"};
    const size_t count = sizeof flags / sizeof flags[0];
    char text[4096] = "[";
    begin();
    for (size_t i = 0; i < count; i++) {
        DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text),
                     "%s{\"uid\":\"0a0b0c0d-0000-4000-8000-%012zu\",\"name\":\"One\",\"decodeFlag\":\"%s\"}",
                     i > 0U ? "," : "", i + 1U, flags[i]);
    }
    DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), "]");
    put_store("saved_systems.json", text);
    open_list();
    assert((size_t)ui_chooser_test_snapshot().count == count);
    for (size_t i = 0; i < count; i++) {
        char cell[32];
        DSD_SNPRINTF(cell, sizeof cell, "  %s ", names[i]);
        assert(strstr(ui_chooser_test_item((int)i), cell) != NULL);
    }
    return finish();
}

/* Whether no two rows, and no two titles, are the same as they are drawn. */
static void
expect_all_differ(int count) {
    static char rows[8][256];
    static char titles[8][256];
    assert(count <= 8 && ui_chooser_test_snapshot().count == count);
    for (int i = 0; i < count; i++) {
        const int unicode = ui_text_unicode_output();
        DSD_SNPRINTF(rows[i], sizeof rows[i], "%s", ui_chooser_test_item(i));
        assert(ui_text_cells(unicode, rows[i], strlen(rows[i])) <= COLS - 6);
    }
    for (int i = 0; i < count; i++) {
        pick_row(i);
        DSD_SNPRINTF(titles[i], sizeof titles[i], "%s", ui_chooser_test_title());
        press(27);
        assert(ui_chooser_test_snapshot().sel == i); /* it stays where it was */
        for (int k = 0; k < i; k++) {
            assert(strcmp(rows[i], rows[k]) != 0 && strcmp(titles[i], titles[k]) != 0);
        }
    }
}

#define LONG "a very long name that goes on and on and on and on until the end of the row"

/* Names that are one on the screen though they are not, and some that are one. */
static int
case_names_alike(void) {
    begin();
    put_store("saved_systems.json",
              "[{\"uid\":\"" UID(
                  1) "\",\"name\":\"First " LONG " A\"},"
                     "{\"uid\":\"" UID(2) "\",\"name\":\"First " LONG " B\"},"
                                          "{\"uid\":\"" UID(
                                              3) "\",\"name\":\"First " LONG " and then " LONG " B\"},"
                                                 "{\"uid\":\"" UID(4) "\",\"name\":\"Twin\"},{\"uid\":\"" UID(
                                                     5) "\",\"name\":\"Twin\"},"
                                                        "{\"uid\":\"" UID(6) "\",\"name\":\"#4 Twin\"},{\"uid\":\"" UID(
                                                            7) "\"},"
                                                               "{\"uid\":\"" UID(8) "\",\"name\":\"Caf\xC3\xA9\"}]");
    static const int widths[] = {80, 40, 200};
    for (size_t i = 0; i < sizeof widths / sizeof widths[0]; i++) {
        COLS = widths[i];
        open_list();
        expect_all_differ(8);
        press(27);
    }
    COLS = 80;
    open_list();
    assert(strncmp(ui_chooser_test_item(6), "(no name) ", 10U) == 0);
    return finish();
}

/* From the least width that a chooser opens at, and on one that is wider than a row can be: all that is shown of a row
   is its own, the frequency first. */
static int
case_narrow(void) {
    begin();
    put_systems(60);
    for (int cols = 7; cols <= 400; cols += cols < 90 ? 1 : 155) {
        COLS = cols;
        open_list();
        const char* const row = ui_chooser_test_item(0);
        int at[4];
        const int stays =
            ui_chooser_layout_for_test("Systems", "", ui_text_cells(ui_text_unicode_output(), row, strlen(row)), 3, 24,
                                       cols, &at[0], &at[1], &at[2], &at[3]);
        assert(stays == (cols >= 12) && ui_chooser_test_snapshot().count == 3);
        assert(cols < 20
               || (strstr(row, "  851.0125") != NULL
                   && at[1] - 4 >= ui_text_cells(ui_text_unicode_output(), row, strlen(row))));
        assert(cols < 80 || strstr(row, "min ago") != NULL);
        press(27);
    }
    COLS = 80;
    /* A frequency is trimmed as a start does it, and never takes the room of the names. */
    static char long_ones[512];
    DSD_SNPRINTF(
        long_ones, sizeof long_ones,
        "[{\"uid\":\"" UID(1) "\",\"name\":\"A name of its own\",\"sourceType\":\"usb\",\"freqMhz\":\"%70s851.0125\"},"
                              "{\"uid\":\"" UID(
                                  2) "\",\"name\":\"Another one\",\"sourceType\":\"usb\",\"freqMhz\":\"851.0%070d\"}]",
        "", 1);
    put_store("saved_systems.json", long_ones);
    open_list();
    assert(strstr(ui_chooser_test_item(0), "A name of its own  ") != NULL);
    assert(strstr(ui_chooser_test_item(0), "  851.0125 ") != NULL && strstr(ui_chooser_test_item(0), "never") != NULL);
    return finish();
}

/* ---- Starting one ---- */

static void
expect_line(int row, const char* line) {
    pick_row(row);
    expect_chooser(ui_chooser_test_title(), k_actions);
    pick_row(0);
    assert(ui_chooser_test_snapshot().count == 1 && strcmp(ui_chooser_test_item(0), "Close") == 0);
    assert(strstr(ui_chooser_test_title(), line) != NULL);
    expect_text(g_last_line, line);
    press('\n');
    expect_text(ui_chooser_test_title(), "Systems");
    assert(ui_chooser_test_snapshot().sel == row);
}

static int
case_start(void) {
    begin();
    put_systems(60);
    open_list();
    pick_row(0);
    pick_row(0);
    expect_text(ui_chooser_test_title(),
                "To start County - Site A, end this session with q on the main screen and type this line, which is "
                "printed again then: dsd-neo --system \"County - Site A\"");
    press(27);
    expect_line(1, "dsd-neo --system \"County - Site B\"");
    expect_line(2, "dsd-neo --system system:" UID(3)); /* a shell would read the brackets */
    press(27);
    /* A name that is not one system's alone. */
    char lists[1024];
    DSD_SNPRINTF(lists, sizeof lists, "[%s]", scan_list(UID(2), "county - site a", UID(2)));
    put_store("scan_lists.json", lists);
    open_list();
    expect_line(0, "dsd-neo --system system:" UID(1));
    expect_line(2, "dsd-neo --system system:" UID(3));
    expect_line(1, "dsd-neo --system \"County - Site B\"");
    press(27);
    DSD_SNPRINTF(lists, sizeof lists, "[%s]", scan_list(UID(2), "County - Site B", UID(2)));
    put_store("scan_lists.json", lists);
    open_list();
    expect_line(1, "dsd-neo --system system:" UID(2)); /* the list has that id too */
    press(27);
    put_store("scan_lists.json", "{"); /* nobody knows what it had */
    open_list();
    expect_line(0, "dsd-neo --system system:" UID(1));
    press(27);
    /* Two systems can have one name. The name of the file with the terminal's own settings is no system's. */
    put_store("scan_lists.json", "[]");
    put_store("saved_systems.json", "[{\"uid\":\"" UID(1) "\",\"name\":\"Tower\"},{\"uid\":\"" UID(
                                        2) "\",\"name\":\"TOWER\"},{\"uid\":\"" UID(3) "\",\"name\":\"config.ini\"}]");
    open_list();
    expect_line(0, "dsd-neo --system system:" UID(1));
    expect_line(1, "dsd-neo --system system:" UID(2));
    expect_line(2, "dsd-neo --system system:" UID(3));
    press(27);
    /* Nor can a name be another one's id, or one that is another one's but for what no command line can hold. One that is
       long goes by its id too. */
#define SIXTY           "sixty letters are what the line takes as a name and no more "
#define CALLED(n, name) "{\"uid\":\"" UID(n) "\",\"name\":\"" name "\"}"
    put_store("saved_systems.json", "[" CALLED(1, UID(2)) "," CALLED(2, "Hill") "," CALLED(3, "Town") "," CALLED(
                                        4, "Town\\ud800") "," CALLED(5, SIXTY "1") "]");
    open_list();
    expect_line(0, "dsd-neo --system system:" UID(1));
    expect_line(1, "dsd-neo --system \"Hill\"");
    expect_line(2, "dsd-neo --system system:" UID(3));
    expect_line(3, "dsd-neo --system system:" UID(4));
    expect_line(4, "dsd-neo --system system:" UID(5));
    return finish();
}

/* ---- Removing one ---- */

/* The question about row @p row, or what is said in its place. */
static void
ask_to_remove(int row) {
    pick_row(row);
    pick_row(1);
}

#define QUESTION(name) "Remove " name "? This deletes the saved system and its settings. Imported files stay."

static int
case_remove(void) {
    begin();
    put_systems(60);
    open_list();
    ask_to_remove(1);
    expect_chooser(QUESTION("County - Site B"), k_answers);
    press('\n'); /* Cancel is under the bar */
    assert(ui_chooser_test_snapshot().count == 3 && ui_chooser_test_snapshot().sel == 1);
    ask_to_remove(1);
    press(27);
    assert(ui_chooser_test_snapshot().count == 3);
    expect_line(0, "dsd-neo --system \"County - Site A\"");
    ask_to_remove(1);
    pick_row(1);
    expect_status("Removed County - Site B.");
    expect_text(g_last_line, "dsd-neo --system \"County - Site A\""); /* of one that is still there */
    assert(ui_chooser_test_snapshot().count == 2 && ui_chooser_test_snapshot().sel == 1);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(2)) == NULL);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(3)) != NULL);
    /* The last ones: the bar goes up, and then there is no list. */
    ask_to_remove(1);
    pick_row(1);
    assert(ui_chooser_test_snapshot().count == 1 && ui_chooser_test_snapshot().sel == 0);
    ask_to_remove(0);
    pick_row(1);
    expect_status("Removed County - Site A.");
    expect_closed();
    expect_text(g_last_line, ""); /* that one is gone as well */
    terminal_end();
    return 0;
}

/* Who needs it is in the question, and asked for again when it is another one by then. */
static int
case_remove_needed(void) {
    char lists[1024];
    begin();
    put_systems(60);
    DSD_SNPRINTF(lists, sizeof lists, "[%s", scan_list("a", "Nights", UID(1)));
    DSD_SNPRINTF(lists + strlen(lists), sizeof lists - strlen(lists), "]");
    put_store("scan_lists.json", lists);
    open_list();
    ask_to_remove(0);
    expect_chooser(QUESTION("County - Site A") " The scan list Nights uses County - Site A. It cannot start until "
                                               "County - Site A is taken out of it or switched off there.",
                   k_answers);
    lists[strlen(lists) - 1U] = '\0';
    DSD_SNPRINTF(lists + strlen(lists), sizeof lists - strlen(lists), ",%s]", scan_list("b", "Days", UID(1)));
    other_program_saves("scan_lists.json", lists);
    pick_row(1);
    expect_chooser(QUESTION("County - Site A") " 2 scan lists use County - Site A. They cannot start until County - "
                                               "Site A is taken out of them or switched off there.",
                   k_answers);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(1)) != NULL);
    pick_row(1);
    expect_status("Removed County - Site A.");
    assert(strstr(text_of_file(store_path("scan_lists.json")), UID(1)) != NULL);
    press(27);
    /* The name of a list is never so long that the end of the sentence is not read. */
    static char long_list[4096];
    static char name[2100];
    for (size_t i = 0; i + 1U < sizeof name; i++) {
        name[i] = (char)('a' + (int)(i % 26U));
    }
    DSD_MEMCPY(name + 3, "\\u0000", 6U);
    DSD_SNPRINTF(long_list, sizeof long_list,
                 "[{\"uid\":\"a\",\"name\":\"%s\",\"entries\":[{\"uid\":\"e\",\"kind\":\"system\",\"systemUid\":\"" UID(
                     2) "\"}]}]",
                 name);
    put_store("scan_lists.json", long_list);
    open_list();
    ask_to_remove(0);
    const char* const asked = ui_chooser_test_title();
    const char end[] = "is taken out of it or switched off there.";
    assert(strlen(asked) > sizeof end && strlen(asked) < 400 && strstr(asked, "The scan list abc?jkl") != NULL);
    expect_text(asked + strlen(asked) - strlen(end), end);
    press(27);
    /* Nobody can tell who needs one. */
    assert(dsd_remove_file(store_path("scan_lists.json")) == 0);
    assert(dsd_mkdir(store_path("scan_lists.json"), 0700) == 0);
    ask_to_remove(0);
    expect_status("Your lists cannot be read now. Nothing was changed.");
    assert(dsd_rmdir(store_path("scan_lists.json")) == 0);
    return finish();
}

/* Another program changes it, removes it, or holds the lock. */
static int
case_remove_beside(void) {
    char text[2048];
    begin();
    put_systems(60);
    open_list();
    ask_to_remove(1);
    DSD_SNPRINTF(text, sizeof text, "[" SITE_A "," SITE_B "]", 1LL);
    char* const name = strstr(text, "Site B");
    assert(name != NULL);
    name[5] = 'C';
    other_program_saves("saved_systems.json", text);
    pick_row(1);
    expect_status("Another program changed this too. Nothing was changed here.");
    assert(strstr(ui_chooser_test_item(1), "County - Site C") == ui_chooser_test_item(1));
    /* The bar stays on the system, wherever that is now. */
    pick_row(1);
    DSD_SNPRINTF(text, sizeof text, "[" TOWER "," SITE_B "," SITE_A "]", 1LL);
    other_program_saves("saved_systems.json", text);
    press(27);
    assert(ui_chooser_test_snapshot().sel == 1);
    pick_row(2);
    DSD_SNPRINTF(text, sizeof text, "[" SITE_A "," SITE_B "]", 1LL);
    other_program_saves("saved_systems.json", text);
    press(27);
    assert(ui_chooser_test_snapshot().sel == 0);
    /* What the list has to say does not take the place of what became of the removal. */
    ask_to_remove(1);
    DSD_SNPRINTF(text, sizeof text, "[" SITE_A ",3]", 1LL);
    other_program_saves("saved_systems.json", text);
    pick_row(1);
    expect_status("Your lists cannot be read now. Nothing was changed.");
    press(27);
    put_systems(60);
    open_list();
    /* Gone already is gone. */
    ask_to_remove(1);
    DSD_SNPRINTF(text, sizeof text, "[" SITE_A "]", 1LL);
    other_program_saves("saved_systems.json", text);
    pick_row(1);
    expect_status("Removed County - Site B.");
    assert(ui_chooser_test_snapshot().count == 1);
    press(27);
    dsd_app_library_wait_for_test(0);
    open_list();
    ask_to_remove(0);
    dsd_test_process* other = start_holder();
    pick_row(1);
    expect_status("Another program is using your lists right now. Nothing was changed. Try again.");
    expect_closed(); /* nor can they be listed now */
    let_go(other);
    dsd_app_library_wait_for_test(DSD_TEST_TURN_LIMIT_MS);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(1)) != NULL);
    open_list();
    return finish();
}

/* The terminal closes while the list is read, and while it is shown. */
static int
case_end(void) {
    begin();
    put_systems(60);
    act_systems(NULL);
    assert(ui_job_active());
    ui_overlays_shutdown();
    expect_closed();
    open_list();
    ask_to_remove(0);
    ui_overlays_shutdown();
    expect_closed();
    ui_job_fail_next_start_for_test();
    open_list();
    expect_status("Out of memory");
    expect_closed();
    terminal_end();
    return 0;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"list", case_list},
        {"modes", case_modes},
        {"receivers", case_receivers},
        {"names_alike", case_names_alike},
        {"narrow", case_narrow},
        {"start", case_start},
        {"remove", case_remove},
        {"remove_needed", case_remove_needed},
        {"remove_beside", case_remove_beside},
        {"end", case_end},
        {NULL, NULL},
    };
    return k_cases;
}

static const named_case*
test_parts(void) {
    static const named_case k_parts[] = {
        {"hold-when-told", second_holds_when_told}, {"save", second_saves}, {NULL, NULL}};
    return k_parts;
}
