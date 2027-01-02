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
#include <stdlib.h>
#include <string.h>

#include "managed_host.h"
#include "menu_prompts.h"
#include "second_process.h"
#include "shared_imports_host.h"
#include "systems_menu.h"
#include "test_support.h"
#include "ui_job.h"
#include "ui_keys.h"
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
static char g_line_before[512];

void
ui_say_at_end(const char* line) {
    DSD_SNPRINTF(g_line_before, sizeof g_line_before, "%s", g_last_line);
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
    assert(ui_systems_live_contexts_for_test() == 0 && ui_systems_live_forms_for_test() == 0);
    assert(ui_systems_live_left_for_test() == 0);
}

static void
begin(void) {
    make_library();
    terminal_begin();
}

/* terminal_end(), and the data folder goes. */
static void
systems_end(void) {
    char data[DSD_TEST_PATH_MAX];
    assert(test_user_data_dir(data, sizeof data) == 0);
    (void)dsd_remove_tree(data);
    terminal_end();
}

static int finish(void);

/* The same with a form that says something else than what was opened. */
static int
finish_changed(void) {
    press(27);
    press('\n'); /* goes on editing */
    press(27);
    pick_row(1);
    return finish();
}

static int
finish(void) {
    press(27);
    expect_closed();
    systems_end();
    return 0;
}

static const char* const k_actions[] = {"Edit...", "Start...", "Remove...", NULL};
static const char* const k_answers[] = {"Cancel", "Remove", NULL};

#define SYSTEMS "saved_systems.json"

static const char k_saved[] = "Saved. It counts from the next start on.";

static const char*
field_row(const char* label) {
    for (int i = 0; i < ui_chooser_test_snapshot().count; i++) {
        const char* text = ui_chooser_test_item(i);
        if (strncmp(text, label, strlen(label)) == 0 && (text[strlen(label)] == ' ' || text[strlen(label)] == '\0')) {
            return text;
        }
    }
    return NULL;
}

/* Pick the row that begins with @p label. */
static void
pick_field(const char* label) {
    const char* const wanted = field_row(label);
    assert(wanted != NULL);
    int row = 0;
    while (ui_chooser_test_item(row) != wanted) {
        row++;
    }
    pick_row(row);
}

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
    /* Nothing there, and nothing that can be read, are told apart. What is set for all counts for a scan list too. */
    static const char* const no_systems[] = {"For all systems...", NULL};
    open_list();
    expect_status("No saved systems yet. Add them in the desktop window.");
    expect_chooser("Systems", no_systems);
    pick_row(0);
    pick_field("Record calls");
    pick_row(1);
    pick_field("Save");
    expect_status(k_saved);
    expect_chooser("Systems", no_systems);
    press(27);
    expect_closed();
    put_store("saved_systems.json", "{");
    open_list();
    expect_status("The store of the saved systems is damaged. What could be read of it is listed.");
    static const char* const lost_systems[] = {"For all systems...", "What was left out...", NULL};
    expect_chooser("Systems", lost_systems);
    press(27);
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
                                       "For all systems...", NULL};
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
                                         "For all systems...", NULL};
    expect_chooser("Systems", others);
    return finish();
}

/* Two of one name have behind it what tells them apart, in the list and in what is asked about one. */
static int
case_list_told_apart(void) {
    begin();
    put_store(SYSTEMS, "[{\"uid\":\"" UID(
                           1) "\",\"name\":\"County\",\"sourceType\":\"usb\",\"freqMhz\":\"450\"},"
                              "{\"uid\":\"" UID(
                                  2) "\",\"name\":\"County\",\"sourceType\":\"usb\",\"freqMhz\":\"450\","
                                     "\"addedBy\":\"terminal\"},"
                                     "{\"uid\":\"" UID(
                                         3) "\",\"name\":\"County\",\"sourceType\":\"rtltcp\",\"host\":\"192.0.2.1\","
                                            "\"port\":1234,\"freqMhz\":\"450\"}]");
    open_list();
    static const char* const names[] = {"County (USB) ", "County (USB, from the terminal) ",
                                        "County (RTL-TCP 192.0.2.1:1234) "};
    for (int i = 0; i < 3; i++) {
        if (strncmp(ui_chooser_test_item(i), names[i], strlen(names[i])) != 0) {
            DSD_FPRINTF(stderr, "row: \"%s\"\n not: \"%s\"\n", ui_chooser_test_item(i), names[i]);
            assert(0);
        }
    }
    pick_row(1);
    pick_row(2);
    if (strstr(ui_chooser_test_title(), "Remove County (USB, from the terminal)? ") != ui_chooser_test_title()) {
        DSD_FPRINTF(stderr, "title: \"%s\"\n", ui_chooser_test_title());
        assert(0);
    }
    press(27);
    return finish();
}

/* What the library lost, or shares with others, is in the last row until the user goes on with what is here. */
static int
case_left(void) {
    static const char k_row[] = "What was left out...";
    static const char k_go_on[] = "Go on with what is here...";
    static const char k_kept[] =
        "Saved systems: could not be read; the file is kept as saved_systems.json.unreadable-1";
    static const char* const answers[] = {"Cancel", "Go on", NULL};
    static const char k_cleaned[] =
        "Old recordings, copies and talkgroups of systems that are not here will be cleaned up again.";
    static const char* const close[] = {"Close", NULL};
    char asked[512];
    begin();
    put_systems(0);
    open_list();
    assert(ui_chooser_test_snapshot().count == 4);
    press(27);
    put_store("incomplete", "{\"id\":\"1\",\"lost\":[{\"id\":\"2\",\"kept\":\"saved_systems.json.unreadable-1\","
                            "\"store\":\"systems\",\"why\":\"damaged\"}]}");
    open_list();
    assert(ui_chooser_test_snapshot().count == 5);
    pick_field(k_row);
    expect_text(ui_chooser_test_title(), "What was left out");
    assert(ui_chooser_test_snapshot().count == 2);
    expect_text(ui_chooser_test_item(1), k_go_on);
    pick_row(0); /* the row can be cut: all of it */
    expect_chooser(k_kept, close);
    press('\n');
    pick_field(k_go_on);
    (void)DSD_SNPRINTF(asked, sizeof asked, "%s\n%s", k_kept, k_cleaned);
    expect_chooser(asked, answers);
    /* It has to be read whole: no answer before it was drawn, or where it has no room. */
    assert(ui_chooser_handle_key(KEY_DOWN) == 1 && ui_chooser_handle_key('\n') == 1);
    expect_chooser(asked, answers);
    assert(ui_chooser_handle_key(KEY_UP) == 1);
    press('\n'); /* Cancel */
    expect_text(ui_chooser_test_title(), "What was left out");
    /* Something else was lost while the user read the question: nothing is agreed to, and the list has both. */
    pick_field(k_go_on);
    put_store("incomplete", "{\"id\":\"3\",\"lost\":[{\"id\":\"2\",\"store\":\"systems\",\"why\":\"gone\"},"
                            "{\"id\":\"4\",\"store\":\"profiles\",\"why\":\"gone\"}]}");
    pick_row(1);
    expect_text(ui_chooser_test_title(), "What was left out");
    assert(ui_chooser_test_snapshot().count == 3 && g_status[0] != '\0');
    /* Back in the list the bar is on the row that it came from. */
    press(27);
    assert(ui_chooser_test_snapshot().count == 5 && ui_chooser_test_snapshot().sel == 4);
    /* What the decoder says while the list is read stays. */
    ui_chooser_test_drawn();
    assert(ui_chooser_handle_key('\n') == 1);
    ui_statusf("Imported");
    let_it_finish();
    expect_text(ui_chooser_test_title(), "What was left out");
    expect_status("Imported");
    pick_field(k_go_on);
    (void)DSD_SNPRINTF(asked, sizeof asked,
                       "Saved systems: could not be found\nDecryption profiles: could not be found\n%s", k_cleaned);
    expect_text(ui_chooser_test_title(), asked);
    pick_row(1);
    expect_status("Your lists are settled.");
    expect_text(ui_chooser_test_title(), "Systems");
    assert(ui_chooser_test_snapshot().count == 4);
    press(27);
    /* Other lists use the folder with the recordings too: the question names them. */
    char note[DSD_TEST_PATH_MAX];
    assert(test_user_data_dir(note, sizeof note) == 0);
    DSD_SNPRINTF(note + strlen(note), sizeof note - strlen(note), "%s", "/shared-with");
    FILE* const fp = dsd_fopen_private(note, "wb");
    assert(fp != NULL && fputs("{\"folders\":[\"/else/dsd-neo\"]}", fp) >= 0 && fclose(fp) == 0);
    open_list();
    pick_field(k_row);
    pick_field(k_go_on);
    assert(strstr(ui_chooser_test_title(), "no more for those in /else/dsd-neo.") != NULL);
    pick_row(1);
    expect_status("Your lists are settled.");
    assert(ui_chooser_test_snapshot().count == 4);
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
        {ON(1, "file", "\"filePath\":\" //user:secret@h\""), "  not known "},
        {ON(1, "file", "\"filePath\":\"/r//user:secret@h\""), "  not known "},
        {ON(1, "file", "\"filePath\":\"/r/clip.wav?key=/secret\""), "  clip.wav "},
        /* So it is behind the names of two that are called the same. */
        {ON(1, "file", "\"filePath\":\" //user:secret@h\"") "," ON(2, "usb", "\"trunking\":true"), "One (not known)"},
        {ON(1, "tcp", "\"host\":\"user:secret@h\",\"port\":1") "," ON(2, "usb", "\"trunking\":true"),
         "One (not known)"},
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
    assert((size_t)ui_chooser_test_snapshot().count == count + 1U);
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
    assert(count <= 8 && ui_chooser_test_snapshot().count == count + 1);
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
            ui_chooser_layout_for_test("Systems", "", ui_text_cells(ui_text_unicode_output(), row, strlen(row)), 4, 24,
                                       cols, &at[0], &at[1], &at[2], &at[3]);
        assert(stays == (cols >= 12) && ui_chooser_test_snapshot().count == 4);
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
    pick_row(1);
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
    pick_row(1);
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
    pick_row(2);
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
    assert(ui_chooser_test_snapshot().count == 4 && ui_chooser_test_snapshot().sel == 1);
    ask_to_remove(1);
    press(27);
    assert(ui_chooser_test_snapshot().count == 4);
    expect_line(0, "dsd-neo --system \"County - Site A\"");
    ask_to_remove(1);
    pick_row(1);
    expect_status("Removed County - Site B.");
    expect_text(g_last_line, "dsd-neo --system \"County - Site A\""); /* of one that is still there */
    assert(ui_chooser_test_snapshot().count == 3 && ui_chooser_test_snapshot().sel == 1);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(2)) == NULL);
    assert(strstr(text_of_file(store_path("saved_systems.json")), UID(3)) != NULL);
    /* The last ones: the bar goes up, and then there is no system. */
    ask_to_remove(1);
    pick_row(1);
    assert(ui_chooser_test_snapshot().count == 2 && ui_chooser_test_snapshot().sel == 0);
    ask_to_remove(0);
    pick_row(1);
    expect_status("Removed County - Site A.");
    assert(ui_chooser_test_snapshot().count == 1);
    press(27);
    expect_closed();
    expect_text(g_last_line, ""); /* that one is gone as well */
    systems_end();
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
    assert(ui_chooser_test_snapshot().count == 2);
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

/* ---- The form ---- */

static void
expect_field(const char* label, const char* value) {
    char want[256];
    DSD_SNPRINTF(want, sizeof want, "%-14s  %s", label, value);
    expect_text(field_row(label), want);
}

/* Type @p text in the place of what the prompt has. */
static void
type_text(const char* text) {
    assert(ui_prompt_active());
    assert(ui_prompt_handle_key(KEY_END) == 1);
    for (int i = 0; i < 64; i++) {
        (void)ui_prompt_handle_key(KEY_BACKSPACE);
    }
    for (const char* c = text; *c != '\0'; c++) {
        assert(ui_prompt_handle_key((unsigned char)*c) == 1);
    }
    assert(ui_prompt_handle_key('\n') == 1);
    let_it_finish();
}

/* What is said in the place of the form, which comes back. */
static void
expect_told(const char* text) {
    static const char* const answer[] = {"Go on editing", NULL};
    expect_chooser(text, answer);
    press(27);
    assert(field_row("Save") != NULL);
}

static void
change(const char* label, const char* text) {
    pick_field(label);
    type_text(text);
}

static void
edit(int row) {
    open_list();
    pick_row(row);
    pick_row(0);
}

static int
in_store(const char* store, const char* text) {
    return strstr(text_of_file(store_path(store)), text) != NULL;
}

static int
case_form(void) {
    begin();
    put_systems(60);
    edit(0);
    static const char* const rows[] = {"Name            County - Site A",
                                       "Receiver        RTL-SDR (USB)",
                                       "Serial          00000001",
                                       "Frequency       851.0125 MHz",
                                       "Mode            P25",
                                       "Follow calls    Off",
                                       "Gain            as set for all systems",
                                       "PPM correction  as set for all systems",
                                       "Bandwidth       as set for all systems",
                                       "Bias tee        as set for all systems",
                                       "Hang time       as set for all systems",
                                       "Channel map     none",
                                       "Talkgroup list  none",
                                       "Heard groups    Remembered",
                                       "Band plan       none",
                                       "Radio IDs       none",
                                       "Decryption      None",
                                       "Extra options   none",
                                       "Save",
                                       "More in the desktop window",
                                       NULL};
    expect_chooser("County - Site A", rows);
    /* What is refused stays in the prompt, and is not in the form. */
    change("Frequency", "0");
    expect_status("Enter a frequency from 0.000001 to 4294.967295 MHz");
    assert(ui_prompt_active());
    type_text("851.5");
    expect_field("Frequency", "851.5 MHz");
    assert(ui_chooser_test_snapshot().sel == 3);
    static const char* const refused[][2] = {{"Name", " "},       {"Serial", "a:b"},         {"Gain", "50"},
                                             {"Gain", "-1"},      {"PPM correction", "201"}, {"PPM correction", "1.5"},
                                             {"Hang time", "31"}, {"Hang time", "1.25"}};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        change(refused[i][0], refused[i][1]);
        assert(ui_prompt_active());
        assert(ui_prompt_handle_key(27) == 1);
    }
    change("Gain", "0");
    expect_field("Gain", "automatic");
    change("PPM correction", "-12");
    change("Hang time", "2.5");
    pick_field("Follow calls");
    pick_row(1);
    pick_field("Bandwidth");
    pick_row(6);
    expect_field("Bandwidth", "24 kHz");
    pick_field("More");
    expect_told("In the desktop window: place, avoided sites, roaming, DMR channels, Airspy settings, recordings, new "
                "keys and profiles.");
    assert(ui_chooser_test_snapshot().count == 20 && ui_chooser_test_snapshot().sel == 19);
    assert(!in_store(SYSTEMS, "851.5"));
    pick_field("Save");
    expect_status(k_saved);
    assert(ui_chooser_test_snapshot().count == 4 && ui_chooser_test_snapshot().sel == 0);
    static const char* const stored[] = {"\"freqMhz\":\"851.5\"",     "\"gainDb\":0",      "\"ppm\":\"-12\"",
                                         "\"hangtime\":\"2.5\"",      "\"trunking\":true", "\"bandwidthKhz\":24",
                                         "\"rtlSerial\":\"00000001\""};
    for (size_t i = 0; i < sizeof stored / sizeof stored[0]; i++) {
        assert(in_store(SYSTEMS, stored[i]));
    }
    return finish();
}

/* Another receiver has other fields, and the form is not saved until it has what a start needs. */
static int
case_form_receiver(void) {
    begin();
    put_systems(60);
    edit(0);
    pick_field("Receiver");
    static const char* const receivers[] = {"RTL-SDR (USB)", "RTL-TCP server", "Airspy",
                                            "TCP audio",     "UDP audio",      NULL};
    expect_chooser("Receiver of this system", receivers);
    pick_row(1);
    assert(field_row("Serial") == NULL);
    expect_field("Host", "missing");
    pick_field("Save");
    expect_told("Enter a host name or IPv4 address, and a port from 1 to 65535.");
    change("Host", "not a host");
    expect_status("Enter a host name or IPv4 address.");
    type_text("192.0.2.7");
    change("Port", "70000");
    expect_status("Enter a port from 1 to 65535.");
    type_text("1234");
    pick_field("Save");
    expect_status(k_saved);
    assert(strstr(ui_chooser_test_item(0), "RTL-TCP 192.0.2.7:1234") != NULL);
    press(27);
    /* A recording is the window's to pick; it stays when something else changes. */
    put_store(SYSTEMS,
              "[{\"uid\":\"" UID(1) "\",\"name\":\"Old\",\"sourceType\":\"file\",\"filePath\":\"/r/one.wav\"}]");
    edit(0);
    expect_field("Receiver", "Recording");
    assert(field_row("Frequency") == NULL);
    change("Name", "New");
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"filePath\":\"/r/one.wav\""));
    return finish();
}

#define ONE(more) "[{\"uid\":\"" UID(1) "\",\"name\":\"One\"," more "}]"
#define RADIO     "\"sourceType\":\"usb\",\"freqMhz\":\"851.0125\""

static void
save_form(void) {
    pick_field("Save");
    expect_status(k_saved);
}

/* A host or a serial that no start takes can be a password: neither the form nor the prompt has it. It stays unless another
   one is typed or it is taken away. */
static int
case_form_withheld(void) {
    static const char* const answers[] = {"Leave it as it is", "Type it anew...", "Take it away", NULL};
    begin();
    put_store(
        SYSTEMS,
        ONE("\"sourceType\":\"rtltcp\",\"host\":\"user:secret@192.0.2.1\",\"port\":1234,\"freqMhz\":\"851.0125\""));
    edit(0);
    expect_field("Host", "cannot be used");
    pick_field("Host");
    expect_chooser("Host name or IPv4 address", answers);
    pick_row(1);
    char text[64];
    assert(ui_prompt_display_text_for_test(text, sizeof text) && text[0] == '\0');
    assert(ui_prompt_handle_key('\n') == 1);
    expect_field("Host", "cannot be used");
    pick_field("Host");
    pick_row(2);
    expect_told("Enter a host name or IPv4 address.");
    pick_field("Host");
    pick_row(1);
    type_text("192.0.2.1");
    save_form();
    press(27);
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"a:secret\""));
    edit(0);
    pick_field("Serial");
    pick_row(1);
    assert(ui_prompt_handle_key('\n') == 1);
    change("Name", "Two");
    save_form();
    assert(in_store(SYSTEMS, "a:secret") && in_store(SYSTEMS, "Two"));
    pick_row(0);
    pick_row(0);
    pick_field("Serial");
    pick_row(2);
    expect_field("Serial", "the first one");
    save_form();
    assert(!in_store(SYSTEMS, "a:secret"));
    return finish();
}

/* What is saved is what the form says otherwise in the end. What was typed on the way, or is as the form had it, is
   another program's to change. */
static int
case_form_net(void) {
    begin();
    put_store(SYSTEMS, ONE(RADIO ",\"gainDb\":5"));
    edit(0);
    change("Name", "Two");
    change("Gain", "6");
    change("Gain", "5");
    other_program_saves(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\"Three\"," RADIO ",\"gainDb\":9}]");
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: name (now Three).");
    pick_row(2);
    assert(in_store(SYSTEMS, "Two") && in_store(SYSTEMS, "\"gainDb\":9"));
    press(27);
    put_store(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\" One\"," RADIO "}]");
    edit(0);
    pick_field("Name");
    assert(ui_prompt_handle_key('\n') == 1);
    change("Gain", "5");
    save_form();
    assert(in_store(SYSTEMS, "\" One\""));
    press(27);
    /* One that reads as another number than it is stays, when what the prompt shows is taken. */
    put_store(SYSTEMS, ONE(RADIO ",\"gainDb\":60"));
    edit(0);
    pick_field("Gain");
    assert(ui_prompt_handle_key('\n') == 1);
    change("Name", "Two");
    save_form();
    assert(in_store(SYSTEMS, "\"gainDb\":60") && in_store(SYSTEMS, "Two"));
    pick_row(0);
    pick_row(0);
    change("Gain", "7");
    change("Gain", "49");
    press(27); /* nothing to ask about */
    assert(ui_chooser_test_snapshot().count == 2);
    press(27);

    /* Back to what was opened is the stored value itself, in its own form. */
    static const struct {
        const char* stored;
        const char* label;
        const char* other;
        const char* typed;
        int choice;
        int back;
    } turns[] = {
        {"\"name\":\" One\"," RADIO, "Name", "Two", " One", -1, -1},
        {"\"name\":\" One\"," RADIO, "Name", "Two", "One", -1, -1},
        {"\"name\":\"One\"," RADIO ",\"bandwidthKhz\":0", "Bandwidth", NULL, NULL, 6, 0},
        {"\"name\":\"One\"," RADIO ",\"bandwidthKhz\":5", "Bandwidth", NULL, NULL, 5, 0},
        {"\"name\":\"One\"," RADIO ",\"decodeFlag\":\"-f1 -mc\"", "Mode", NULL, NULL, 4, 0},
        {"\"name\":\"One\"," RADIO ",\"decryptionProfileUid\":\"gone\"", "Decryption", NULL, NULL, 1, 0},
        {"\"name\":\"One\",\"sourceType\":\"file\",\"filePath\":\"/r/a.wav\",\"host\":\"192.168.1.10\",\"port\":1234",
         "Receiver", NULL, NULL, 4, 0},
        {"\"name\":\"One\",\"sourceType\":\"odd\"", "Receiver", NULL, NULL, 1, 0},
    };

    for (size_t i = 0; i < sizeof turns / sizeof turns[0]; i++) {
        char text[512];
        DSD_SNPRINTF(text, sizeof text, "[{\"uid\":\"" UID(1) "\",%s}]", turns[i].stored);
        put_store(SYSTEMS, text);
        edit(0);
        for (int turn = 0; turn < 2; turn++) {
            pick_field(turns[i].label);
            if (turns[i].typed != NULL) {
                type_text(turn == 0 ? turns[i].other : turns[i].typed);
            } else {
                pick_row(turn == 0 ? turns[i].choice : turns[i].back);
            }
        }
        press(27); /* nothing to ask about */
        expect_text(ui_chooser_test_title(), "Systems");
        press(27);
    }
    open_list();
    return finish();
}

/* A text counts whole, as it was typed, or not at all. */
static int
case_form_typed(void) {
    begin();
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"77\""));
    edit(0);
    pick_field("Name");
    for (int i = 0; i < 300; i++) {
        assert(ui_prompt_handle_key('x') == 1);
    }
    assert(ui_prompt_handle_key('\n') == 1);
    expect_told("That is longer than can be typed here. The field stays as it was.");
    expect_field("Name", "One");
    pick_field("Name");
    assert(ui_prompt_handle_key(UI_KEY_WIDE_CHAR) == 1 && ui_prompt_handle_key('\n') == 1);
    expect_told("Only plain letters, digits and signs can be typed here. The field stays as it was.");
    expect_field("Name", "One");
    change("Name", "North\tTower"); /* it could not be typed over again */
    expect_status("Only plain letters, digits and signs can be typed here.");
    assert(ui_prompt_handle_key(27) == 1);
    expect_field("Name", "One");
    /* Another dongle than the one with that serial. */
    static const char* const refused[][2] = {{"Serial", " 77"},      {"Serial", "77 "},   {"Serial", "  "},
                                             {"Hang time", "001.5"}, {"Hang time", "1."}, {"Hang time", ".5"},
                                             {"Hang time", "1.5 "},  {"Gain", " 5"},      {"PPM correction", "5 "}};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        change(refused[i][0], refused[i][1]);
        assert(ui_prompt_active() && ui_prompt_handle_key(27) == 1);
    }
    expect_field("Serial", "77");
    change("Name", "  Two  "); /* the window trims a name as well */
    expect_field("Name", "Two");
    return finish_changed();
}

/* A mode that was confirmed while listening goes when another one is saved, and only then. */
static int
case_form_mode(void) {
#define CONFIRMED(squelch)                                                                                             \
    ONE(RADIO                                                                                                          \
        ",\"decodeFlag\":\"-ft\",\"radioSettings\":{\"decodeFlag\":\"-ft\",\"modulation\":1,\"squelch\":\"" squelch    \
        "\"}")
    begin();
    put_store(SYSTEMS, CONFIRMED("-50"));
    edit(0);
    expect_field("Mode", "P25");
    pick_field("Mode");
    assert(ui_chooser_test_snapshot().count == 13 && ui_chooser_test_snapshot().sel == 1);
    pick_row(3);
    expect_field("Mode", "DMR");
    pick_field("Mode");
    pick_row(1);
    change("Name", "Two");
    save_form();
    assert(in_store(SYSTEMS, "{\"decodeFlag\":\"-ft\",\"modulation\":1,\"squelch\":\"-50\"}"));
    press(27);
    /* Mine over theirs is the mode alone: the squelch that another program set meanwhile stays. */
    put_store(SYSTEMS, CONFIRMED("-50"));
    edit(0);
    pick_field("Mode");
    pick_row(3);
    other_program_saves(SYSTEMS, CONFIRMED("-40"));
    pick_field("Save");
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "-40") && in_store(SYSTEMS, "-fs") && !in_store(SYSTEMS, "modulation"));
    press(27);
    put_store(SYSTEMS, ONE(RADIO ",\"decodeFlag\":\"-f1 -mc\""));
    edit(0);
    expect_field("Mode", "custom");
    change("Name", "Two");
    save_form();
    assert(in_store(SYSTEMS, "-f1 -mc") && in_store(SYSTEMS, "Two"));
    return finish();
}

/* What another receiver changes with it, as the window does it (WizardScreen.qml, the function beside each). */
static int
case_form_wizard(void) {
    static const struct {
        const char* stored;
        int receiver;
        const char* has[2];
    } turns[] = {
        /* defaultHostFor(), defaultPortFor(): what was the usual address becomes that of the new receiver. */
        {"\"sourceType\":\"rtltcp\",\"host\":\"192.168.1.10\",\"port\":1234",
         3,
         {"Host            127.0.0.1", "Port            7355"}},
        {"\"sourceType\":\"tcp\",\"host\":\"127.0.0.1\",\"port\":7355",
         1,
         {"Host            192.168.1.10", "Port            1234"}},
        {"\"sourceType\":\"usb\",\"host\":\"192.168.1.10\",\"port\":1234", 4, {"Port            7355", NULL}},
        /* applySourceDefaults(): any other address is the user's. */
        {"\"sourceType\":\"rtltcp\",\"host\":\"192.0.2.1\",\"port\":4321",
         3,
         {"Host            192.0.2.1", "Port            4321"}},
        /* dropRadioOnlyDecodeFlag(): AM and TETRA take a radio. */
        {"\"sourceType\":\"usb\",\"decodeFlag\":\"-fM\"", 4, {"Mode            Auto", NULL}},
        {"\"sourceType\":\"usb\",\"decodeFlag\":\"-fT\"", 3, {"Mode            Auto", NULL}},
        {"\"sourceType\":\"usb\",\"decodeFlag\":\"-fT\"", 2, {"Mode            TETRA", NULL}},
        {"\"sourceType\":\"usb\",\"decodeFlag\":\"-fs\"", 4, {"Mode            DMR", NULL}},
    };

    begin();
    for (size_t i = 0; i < sizeof turns / sizeof turns[0]; i++) {
        char text[512];
        DSD_SNPRINTF(text, sizeof text, "[{\"uid\":\"" UID(1) "\",\"name\":\"One\",\"freqMhz\":\"100\",%s}]",
                     turns[i].stored);
        put_store(SYSTEMS, text);
        edit(0);
        pick_field("Receiver");
        pick_row(turns[i].receiver);
        for (size_t k = 0; k < 2U && turns[i].has[k] != NULL; k++) {
            char label[16];
            DSD_SNPRINTF(label, sizeof label, "%.4s", turns[i].has[k]);
            expect_text(field_row(label), turns[i].has[k]);
        }
        press(27);
        pick_row(1);
        press(27);
    }

    /* decodeFlagRunsHere(): what the receiver cannot have is not offered, but for a capture of symbols. */
    static const struct {
        const char* stored;
        int modes;
    } offers[] = {{"\"sourceType\":\"udp\",\"port\":7355", 11},
                  {"\"sourceType\":\"file\",\"filePath\":\"/r/a.wav\"", 11},
                  {"\"sourceType\":\"file\",\"filePath\":\"/r/a.bin\"", 12},
                  {"\"sourceType\":\"airspy\"", 13}};

    for (size_t i = 0; i < sizeof offers / sizeof offers[0]; i++) {
        char text[512];
        DSD_SNPRINTF(text, sizeof text, "[{\"uid\":\"" UID(1) "\",\"name\":\"One\",%s}]", offers[i].stored);
        put_store(SYSTEMS, text);
        edit(0);
        pick_field("Mode");
        assert(ui_chooser_test_snapshot().count == offers[i].modes);
        press(27);
        press(27);
        press(27);
    }
    /* commit(): a serial is an RTL-SDR's alone. */
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"77\",\"host\":\"192.0.2.1\",\"port\":1"));
    edit(0);
    pick_field("Receiver");
    pick_row(1);
    pick_field("Receiver");
    pick_row(0);
    expect_field("Serial", "77");
    pick_field("Receiver");
    pick_row(1);
    save_form();
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"\""));
    press(27);
    /* So is one that was typed before the receiver was changed, or while it was another one. */
    put_store(SYSTEMS, ONE(RADIO));
    edit(0);
    change("Serial", "77");
    pick_field("Receiver");
    pick_row(2);
    pick_field("Receiver");
    pick_row(0);
    expect_field("Serial", "77"); /* what was typed is still there */
    pick_field("Receiver");
    pick_row(2);
    save_form();
    assert(in_store(SYSTEMS, "airspy") && !in_store(SYSTEMS, "77"));
    pick_row(0);
    pick_row(0);
    pick_field("Receiver");
    pick_row(0);
    change("Serial", "77");
    pick_field("Receiver");
    pick_row(2);
    press(27); /* nothing to ask about */
    expect_text(ui_chooser_test_title(), "Systems");
    press(27);
    /* gainShown: a receiver that is set for all systems takes the gain of each, PPM only its own. */
    put_store(SYSTEMS, ONE("\"sourceType\":\"airspy\",\"freqMhz\":\"100\",\"gainDb\":20"));
    edit(0);
    assert(field_row("Gain") == NULL);
    press(27);
    press(27);
    put_store("settings.json", "{\"receiver/choice\":\"{\\\"kind\\\":\\\"usb\\\"}\"}");
    edit(0);
    expect_field("Gain", "20 dB");
    assert(field_row("PPM correction") == NULL);
    press(27);
    /* The receiver of the form is saved whole, also when another program changed it to one without a serial. */
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"77\""));
    edit(0);
    change("Serial", "88");
    other_program_saves(SYSTEMS, ONE("\"sourceType\":\"airspy\",\"freqMhz\":\"100\""));
    pick_field("Save");
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"88\"") && in_store(SYSTEMS, "\"sourceType\":\"usb\""));
    return finish();
}

#define PROFILE(uid, label, protocol)                                                                                  \
    "{\"uid\":\"" uid "\",\"label\":\"" label "\",\"protocol\":\"" protocol "\",\"runtimeRef\":\"r" uid                \
    "\",\"compiled\":{\"decryptionLegacy\":false,\"decryptionProfileRef\":\"r" uid                                     \
    "\",\"decryptionProtocol\":\"" protocol "\"}}"
#define KEYED                                                                                                          \
    "[{\"uid\":\"" UID(                                                                                                \
        1) "\",\"name\":\"One\",\"sourceType\":\"usb\",\"freqMhz\":\"851.0125\",\"decodeFlag\":\"-ft\","               \
           "\"encKeyType\":\"hex\",\"encKeyValue\":\"0123456789\"}]"

static void
expect_no_key(void) {
    for (int i = 0; i < ui_chooser_test_snapshot().count; i++) {
        assert(strstr(ui_chooser_test_item(i), "0123456789") == NULL);
    }
}

static int
case_form_keys(void) {
    begin();
    put_store("decryption_profiles.json", "[" PROFILE("p1", "Blue", "p25") "," PROFILE("p2", "Red", "dmr") "]");
    put_store(SYSTEMS, KEYED);
    edit(0);
    expect_field("Decryption", "The key that it has");
    expect_no_key();
    pick_field("Decryption");
    expect_no_key();
    static const char* const fits[] = {"None", "Profile Blue", "The key that it has", NULL};
    expect_chooser("Decryption: \"None\" also takes away the key or key file that the system has", fits);
    pick_row(1);
    expect_field("Decryption", "Profile Blue");
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"decryptionProfileUid\":\"p1\"") && !in_store(SYSTEMS, "0123456789")
           && !in_store(SYSTEMS, "\"hex\""));
    press(27);
    put_store(SYSTEMS, KEYED);
    open_list();
    pick_row(0);
    pick_row(0);
    pick_field("Decryption");
    pick_row(0);
    /* It is the form's alone until it is saved, and can be taken back. */
    expect_field("Decryption", "None");
    pick_field("Decryption");
    pick_row(2);
    expect_field("Decryption", "The key that it has");
    pick_field("Decryption");
    pick_row(0);
    pick_field("Save");
    expect_status(k_saved);
    assert(!in_store(SYSTEMS, "p1") && !in_store(SYSTEMS, "0123456789") && !in_store(SYSTEMS, "\"hex\""));
    /* Of a key that another program gave it meanwhile only that is said. */
    pick_row(0);
    pick_row(0);
    pick_field("Decryption");
    pick_row(1);
    other_program_saves(SYSTEMS, KEYED);
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: keys.");
    pick_row(2); /* a profile is instead of it there as well */
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"decryptionProfileUid\":\"p1\"") && !in_store(SYSTEMS, "0123456789"));
    press(27);
    /* What is left of a key goes too. */
    static const char* const rests[] = {ONE(RADIO ",\"encKeyValue\":\"0123456789\""), ONE(RADIO ",\"encForceKey\":1")};
    for (size_t i = 0; i < 2U; i++) {
        put_store(SYSTEMS, rests[i]);
        edit(0);
        expect_field("Decryption", "Settings of a key that is not there");
        pick_field("Decryption");
        pick_row(0);
        expect_field("Decryption", "None");
        save_form();
        assert(!in_store(SYSTEMS, "0123456789") && !in_store(SYSTEMS, "\"encForceKey\":1"));
        press(27);
    }
    open_list();
    press(27);
    /* Two profiles of one name are two. */
    put_store("decryption_profiles.json", "[" PROFILE("p1", "Blue", "p25") "," PROFILE("p2", "Blue", "dmr") "]");
    put_store(SYSTEMS, ONE(RADIO ",\"decodeFlag\":\"-ft\",\"decryptionProfileUid\":\"p1\""));
    edit(0);
    pick_field("Mode");
    pick_row(3);
    pick_field("Decryption");
    static const char* const two[] = {"A profile that does not fit (as it is)", "None", "Profile Blue", NULL};
    expect_chooser("Decryption: \"None\" also takes away the key or key file that the system has", two);
    pick_row(2);
    pick_field("Decryption");
    pick_row(1);
    expect_field("Decryption", "None");
    pick_field("Decryption");
    static const char* const other[] = {"Profile Blue (as it is)", "None", "Profile Blue", NULL};
    expect_chooser(ui_chooser_test_title(), other); /* the one that it had, and the one for DMR */
    pick_row(2);
    save_form();
    assert(in_store(SYSTEMS, "\"decryptionProfileUid\":\"p2\""));
    return finish();
}

/* Options can hold keys: their names are shown, and they are replaced whole or stay. */
static int
case_form_options(void) {
    begin();
    put_store(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\"One\",\"sourceType\":\"usb\",\"freqMhz\":\"851.0125\","
                                             "\"extraArgs\":\"-l -H 0123456789 --rdio-api-key=0123456789\"}]");
    edit(0);
    expect_field("Extra options", "-l, -H, --rdio-api-key (values hidden)");
    pick_field("Extra options");
    static const char* const answers[] = {"Leave it as it is", "Type it anew...", "Take it away", NULL};
    expect_chooser("All extra options, in place of those that it has: empty for none", answers);
    pick_row(1);
    assert(ui_prompt_active() && ui_prompt_handle_key('\n') == 1); /* nothing typed */
    pick_field("Extra options");
    pick_row(1);
    type_text("   ");
    expect_field("Extra options", "-l, -H, --rdio-api-key (values hidden)");
    pick_field("Extra options");
    pick_row(1);
    type_text("-7 /calls"); /* a start refuses what the form of a system says itself */
    expect_field("Extra options", "-7 (values hidden)");
    pick_field("Save");
    expect_told("The app decides where call recordings are saved and when they are deleted. Remove -7, --wav-journal "
                "and --rdio-api-delete-after-upload from the extra decoder arguments.");
    assert(in_store(SYSTEMS, "0123456789"));
    pick_field("Extra options");
    pick_row(2);
    expect_field("Extra options", "none");
    pick_field("Save");
    expect_status(k_saved);
    assert(!in_store(SYSTEMS, "0123456789"));
    press(27);
    /* What is wrong is not shown either, and what the window decides itself is refused here too. */
    static const char* const wrong[][2] = {
        {"--rdio-api-key secret\\ud800", "--rdio-api-key (values hidden)"},
        {"--rdio-api-key:secret", "others"},
        {"-l --rdio-api-keysecret -Z", "-l, others (values hidden)"},
        {"secret", "others (values hidden)"},
    };
    for (size_t i = 0; i < sizeof wrong / sizeof wrong[0]; i++) {
        char text[256];
        DSD_SNPRINTF(text, sizeof text, ONE(RADIO ",\"extraArgs\":\"%s\""), wrong[i][0]);
        put_store(SYSTEMS, text);
        edit(0);
        expect_field("Extra options", wrong[i][1]);
        press(27);
        press(27);
    }
    put_store(SYSTEMS, ONE(RADIO));
    static const char* const decided[] = {"--config other.ini", "-N", "--api 9"};
    for (size_t i = 0; i < sizeof decided / sizeof decided[0]; i++) {
        edit(0);
        change("Extra options", decided[i]);
        pick_field("Save");
        assert(strncmp(ui_chooser_test_title(), "The program sets the display", 28U) == 0);
        press(27);
        press(27);
        pick_row(1);
        press(27);
    }
    open_list();
    return finish();
}

/* What a prompt cannot show whole is not its to change, and what could not start before may still be saved. */
static int
case_form_locked(void) {
    begin();
    put_store(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\"Caf\xC3\xA9\",\"sourceType\":\"usb\",\"freqMhz\":\"none\","
                                             "\"mine\":{\"a\":1}}]");
    edit(0);
    pick_field("Name");
    expect_told("This cannot be shown whole here. Change it in the desktop window.");
    change("Gain", "7");
    pick_field("Save");
    assert(in_store(SYSTEMS, "\"gainDb\":7") && in_store(SYSTEMS, "Caf\xC3\xA9")
           && in_store(SYSTEMS, "\"mine\":{\"a\":1}"));
    return finish();
}

/* A fault from before neither hides a new one nor keeps another field from being saved. */
static int
case_form_faults(void) {
    begin();
    /* The same sentence for both: settings that nobody knows, and an option that shows keys. */
    put_store(SYSTEMS, ONE(RADIO ",\"radioSettings\":{\"odd\":1}"));
    edit(0);
    change("Extra options", "--show-keys");
    pick_field("Save");
    assert(strcmp(ui_chooser_test_item(0), "Go on editing") == 0 && !in_store(SYSTEMS, "show-keys"));
    press(27);
    change("Gain", "7");
    pick_field("Extra options");
    pick_row(2);
    save_form();
    assert(in_store(SYSTEMS, "\"gainDb\":7"));
    press(27);
    /* One without a receiver cannot start, and has another name all the same. */
    put_store(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\"One\"}]");
    edit(0);
    change("Name", "Two");
    save_form();
    press(27);
    /* A repair uncovers the next fault. */
    put_store(SYSTEMS, ONE("\"sourceType\":\"usb\",\"freqMhz\":\"none\",\"extraArgs\":\"-7 /calls\""));
    edit(0);
    pick_field("Extra options");
    pick_row(2);
    save_form();
    assert(!in_store(SYSTEMS, "/calls"));
    press(27);
    /* Nor do the options that are set for all systems. */
    put_store("settings.json", "{\"decode/extraArgs\":\"-N\",\"tuner/bandwidthKhz\":4}");
    put_store(SYSTEMS, ONE(RADIO));
    edit(0);
    change("Name", "Two");
    save_form();
    press(27);
    /* What goes together is looked at together: AM takes more than the bandwidth of all, and has its own here. */
    put_store(SYSTEMS, ONE(RADIO ",\"bandwidthKhz\":24"));
    edit(0);
    pick_field("Mode");
    pick_row(12);
    expect_field("Mode", "AM");
    save_form();
    pick_row(0);
    pick_row(0);
    pick_field("Bandwidth");
    pick_row(0);
    pick_field("Save");
    assert(strcmp(ui_chooser_test_item(0), "Go on editing") == 0);
    press(27);
    press(27);
    pick_row(1);
    press(27);
    /* What is chosen anew is not excused by what was wrong before. */
    put_store("settings.json", "{}");
    put_store(SYSTEMS, ONE(RADIO ",\"decodeFlag\":\"-fT\",\"bandwidthKhz\":24"));
    edit(0);
    pick_field("Bandwidth");
    pick_row(7);
    expect_field("Bandwidth", "48 kHz");
    pick_field("Save");
    assert(strcmp(ui_chooser_test_item(0), "Go on editing") == 0 && in_store(SYSTEMS, "\"bandwidthKhz\":24"));
    press(27);
    press(27);
    pick_row(1);
    press(27);
    /* A recording that no start plays has another name all the same. */
    put_store(SYSTEMS, ONE("\"sourceType\":\"file\",\"filePath\":\"/r/capture.iq\""));
    edit(0);
    change("Name", "Two");
    save_form();
    press(27);
    /* A capture of symbols has TETRA. */
    put_store(SYSTEMS, ONE("\"sourceType\":\"file\",\"filePath\":\"/r/a.bin\""));
    edit(0);
    pick_field("Mode");
    pick_row(10);
    expect_field("Mode", "TETRA");
    save_form();
    press(27);
    put_store(SYSTEMS, ONE(RADIO ",\"decodeFlag\":\"-fT\""));
    edit(0);
    pick_field("Bandwidth");
    pick_row(7);
    pick_field("Save");
    assert(strcmp(ui_chooser_test_item(0), "Go on editing") == 0);
    press(27);
    return finish_changed();
}

static int
case_form_files(void) {
    begin();
    put_systems(60);
    put_import("list.csv", GROUPS, "kind = group\nsid = 0\n");
    edit(0);
    pick_field("Talkgroup list");
    static const char* const lists[] = {"list.csv", "None", NULL};
    expect_chooser("Talkgroup list", lists);
    pick_row(0);
    expect_field("Talkgroup list", "list.csv");
    put_import("list.csv", CHANS, "kind = group\nsid = 0\n"); /* another one by now */
    pick_field("Save");
    expect_told("A file is not as it was when it was picked. Nothing was changed. Pick it again.");
    assert(!in_store(SYSTEMS, "list.csv"));
    pick_field("Talkgroup list");
    pick_row(0);
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "list.csv"));
    pick_row(0);
    pick_row(0);
    pick_field("Talkgroup list");
    press(27);
    expect_field("Talkgroup list", "list.csv");
    pick_field("Talkgroup list");
    pick_row(1);
    pick_field("Save");
    assert(!in_store(SYSTEMS, "list.csv"));
    press(27);
    /* A path can have a password or a key in it. */
    put_store(SYSTEMS, ONE(RADIO ",\"chanCsvPath\":\"https://user:secret@h\",\"groupCsvPath\":\"/r/"
                                 "list.csv?key=secret\",\"srcCsvPath\":\"//user:secret@h\""));
    edit(0);
    expect_field("Channel map", "not known");
    expect_field("Talkgroup list", "list.csv");
    expect_field("Radio IDs", "not known");
    press(27);
    return finish();
}

#define SITE(freq)                                                                                                     \
    "[{\"uid\":\"" UID(                                                                                                \
        1) "\",\"name\":\"One\",\"sourceType\":\"usb\",\"freqMhz\":\"" freq "\",\"decodeFlag\":\"-ft\","               \
           "\"rrSid\":7,\"rrSiteId\":9,\"siteName\":\"North\",\"rrSiteFreqsHz\":[851012500,852012500]}]"

/* A system tuned to what its site does not have is not that site. */
static int
case_form_site(void) {
    begin();
    put_store(SYSTEMS, SITE("851.0125"));
    edit(0);
    change("Frequency", "852.0125");
    pick_field("Save");
    assert(in_store(SYSTEMS, "North"));
    pick_row(0);
    pick_row(0);
    change("Frequency", "853");
    pick_field("Save");
    expect_status(k_saved);
    assert(!in_store(SYSTEMS, "North") && in_store(SYSTEMS, "\"rrSiteId\":0"));
    return finish();
}

static const char* const k_clash[] = {"Go on editing", "Open theirs", "Save mine anyway", NULL};

static int
case_form_clash(void) {
    begin();
    put_store(SYSTEMS, SITE("851.0125"));
    edit(0);
    change("Frequency", "853");
    change("Gain", "5");
    other_program_saves(SYSTEMS,
                        "[{\"uid\":\"" UID(1) "\",\"name\":\"Theirs\",\"sourceType\":\"usb\",\"freqMhz\":\"854\","
                                              "\"decodeFlag\":\"-ft\",\"gainDb\":9}]");
    pick_field("Save");
    expect_chooser("Another program changed this too: frequency (now 854 MHz), gain (now 9 dB), site.", k_clash);
    pick_row(0);
    expect_field("Frequency", "853 MHz");
    pick_field("Save");
    pick_row(1);
    static const char* const sure[] = {"Cancel", "Open theirs", NULL};
    expect_chooser("Open what the other program saved? What you changed here is lost.", sure);
    pick_row(0);
    expect_field("Gain", "5 dB");
    pick_field("Save");
    pick_row(2); /* mine over theirs, and what only they changed stays */
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"853\"") && in_store(SYSTEMS, "\"gainDb\":5") && in_store(SYSTEMS, "Theirs"));
    pick_row(0);
    pick_row(0);
    change("Gain", "6");
    other_program_saves(SYSTEMS,
                        "[{\"uid\":\"" UID(1) "\",\"name\":\"Third\",\"sourceType\":\"usb\",\"freqMhz\":\"855\","
                                              "\"decodeFlag\":\"-ft\",\"gainDb\":8}]");
    pick_field("Save");
    pick_row(1);
    pick_row(1);
    expect_field("Name", "Third");
    expect_field("Gain", "8 dB");
    press(27); /* it is as it was opened: nothing to ask */
    assert(ui_chooser_test_snapshot().count == 2);
    press(27);
    /* The question can be answered on a small screen, whatever the names are. */
    static char theirs[1024];
    static char long_name[201];
    for (size_t i = 0; i + 1U < sizeof long_name; i++) {
        long_name[i] = (char)('a' + (int)(i % 26U));
    }
    DSD_SNPRINTF(theirs, sizeof theirs,
                 "[{\"uid\":\"" UID(
                     1) "\",\"name\":\"%s\",\"sourceType\":\"usb\",\"freqMhz\":\"854.000000000000000000000000000001\","
                        "\"gainDb\":9,"
                        "\"ppm\":\"9\",\"hangtime\":\"9\",\"trunking\":true,\"bandwidthKhz\":24,\"extraArgs\":\"-l\","
                        "\"decryptionProfileUid\":\"p1\"}]",
                 long_name);
    for (int many = 0; many < 6; many++) {
        put_store("decryption_profiles.json", "[]");
        put_store(SYSTEMS, ONE(RADIO));
        edit(0);
        change("Name", "Two");
        static const char* const typed[][2] = {
            {"Frequency", "853"}, {"Gain", "5"}, {"Hang time", "5"}, {"PPM correction", "5"}, {"Extra options", "-Z"}};
        for (int i = 0; i < many; i++) {
            change(typed[i][0], typed[i][1]);
        }
        put_store("decryption_profiles.json", "[" PROFILE("p1", "Blue", "p25") "]");
        other_program_saves(SYSTEMS, theirs);
        pick_field("Save");
        const char* const asks = ui_chooser_test_title();
        /* As the chooser counts on 40 columns and 12 lines: what the title has beside one answer. */
        int at[4];
        assert(ui_chooser_layout_for_test(asks, "", 20, 3 + 4, 12, 40, &at[0], &at[1], &at[2], &at[3]) == 1);
        assert(ui_text_rows(ui_text_unicode_output(), asks, at[1] - 4) <= at[0] - 6 + 1);
        assert(strstr(asks, many > 0 ? "frequency" : "name (now abcdefghijklmnopqrst...") != NULL);
        /* What belongs to their record comes with it. */
        pick_row(1);
        pick_row(1);
        expect_field("Decryption", "Profile Blue");
        press(27);
        press(27);
    }
    open_list();
    press(27);
    /* What is set for all systems is told as it is now. */
    put_store("settings.json", "{\"receiver/choice\":\"{\\\"kind\\\":\\\"usb\\\"}\"}");
    put_store(SYSTEMS, ONE(RADIO ",\"port\":7355"));
    edit(0);
    expect_field("Receiver", "RTL-SDR (USB), not used: one is set for all");
    pick_field("Receiver");
    pick_row(4);
    put_store("settings.json", "{}");
    other_program_saves(SYSTEMS, ONE("\"sourceType\":\"airspy\",\"freqMhz\":\"851.0125\",\"port\":7355"));
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: receiver (now Airspy).");
    pick_row(1);
    pick_row(1);
    press(27);
    /* Nobody here knows how wide other letters are. */
    put_store(SYSTEMS, ONE(RADIO));
    edit(0);
    change("Name", "Two");
    other_program_saves(SYSTEMS, "[{\"uid\":\"" UID(1) "\",\"name\":\"\\u6771\\u4eac\"," RADIO "}]");
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: name.");
    pick_row(1);
    pick_row(1);
    press(27);
    return finish();
}

static int
case_form_gone(void) {
    begin();
    put_systems(60);
    put_import("list.csv", GROUPS, "kind = group\nsid = 0\n");
    edit(1);
    pick_field("Talkgroup list");
    pick_row(0);
    pick_field("Save");
    pick_row(1);
    pick_row(0);
    change("Gain", "5");
    other_program_saves(SYSTEMS, "[]");
    pick_field("Save");
    static const char* const answers[] = {"Go on editing", "Save as a new one", "Discard", NULL};
    expect_chooser("Another program removed this system.", answers);
    pick_row(0);
    expect_field("Gain", "5 dB");
    pick_field("Save");
    pick_row(1);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, UID(2)) && in_store(SYSTEMS, "\"gainDb\":5") && in_store(SYSTEMS, "192.0.2.1")
           && in_store(SYSTEMS, "list.csv"));
    pick_row(0);
    pick_row(0);
    change("Gain", "6");
    other_program_saves(SYSTEMS, "[" TOWER "]");
    pick_field("Save");
    pick_row(2);
    assert(ui_chooser_test_snapshot().count == 2 && !in_store(SYSTEMS, UID(2)));
    press(27);
    /* A file that took the place of one of its own meanwhile does not go in with it. */
    put_systems(60);
    edit(1);
    pick_field("Talkgroup list");
    pick_row(0);
    pick_field("Save");
    pick_row(1);
    pick_row(0);
    change("Gain", "6");
    put_import("list.csv", CHANS, "kind = group\nsid = 0\n");
    other_program_saves(SYSTEMS, "[" TOWER "]");
    pick_field("Save");
    pick_row(1);
    expect_told("A file is not as it was when it was picked. Nothing was changed. Pick it again.");
    press(27);
    pick_row(1);
    return finish();
}

static int
case_form_leave(void) {
    begin();
    put_systems(60);
    edit(1);
    press(27);
    assert(ui_chooser_test_snapshot().count == 4 && ui_chooser_test_snapshot().sel == 1);
    pick_row(1);
    pick_row(0);
    change("Gain", "5");
    press(27);
    static const char* const answers[] = {"Go on editing", "Discard", NULL};
    expect_chooser("Discard what you changed?", answers);
    press(27);
    expect_field("Gain", "5 dB");
    press(27);
    pick_row(1);
    assert(ui_chooser_test_snapshot().count == 4 && !in_store(SYSTEMS, "gainDb"));
    /* The terminal closes with a question, a prompt, a chooser of files and a save open. */
    for (int i = 0; i < 4; i++) {
        pick_row(1);
        pick_row(0);
        if (i == 0) {
            pick_field("Mode");
        } else if (i == 1) {
            pick_field("Gain");
        } else if (i == 2) {
            pick_field("Talkgroup list");
        } else {
            change("Gain", "5");
            const int last = ui_chooser_test_snapshot().count - 2;
            assert(ui_chooser_handle_key(KEY_HOME) == 1);
            pick(last);
            assert(ui_job_active());
        }
        ui_overlays_shutdown();
        expect_closed();
        open_list();
    }
    return finish();
}

/* The line for the end is the system's, by the name that it has then, and goes with it. */
static int
case_form_renamed(void) {
    begin();
    put_systems(60);
    open_list();
    expect_line(0, "dsd-neo --system \"County - Site A\"");
    pick_row(0);
    pick_row(0);
    change("Name", "Hill");
    pick_field("Save");
    expect_text(g_last_line, "dsd-neo --system \"Hill\"");
    expect_text(g_line_before, ""); /* as long as nobody had read the list again */
    other_program_saves("saved_systems.json", "[]");
    press(27);
    open_list();
    expect_text(g_last_line, "");
    put_systems(60);
    open_list();
    /* Another one can have got the name of it. */
    expect_line(0, "dsd-neo --system \"County - Site A\"");
    pick_row(1);
    pick_row(0);
    change("Name", "County - Site A");
    pick_field("Save");
    expect_text(g_line_before, "");
    expect_text(g_last_line, "dsd-neo --system system:" UID(1));
    return finish();
}

#define SETTINGS "settings.json"

static void
expect_no_secret(void) {
    assert(strstr(ui_chooser_test_title(), "secret") == NULL && strstr(ui_chooser_test_title(), "5ec2e7") == NULL);
    for (int i = 0; i < ui_chooser_test_snapshot().count; i++) {
        assert(strstr(ui_chooser_test_item(i), "secret") == NULL && strstr(ui_chooser_test_item(i), "5ec2e7") == NULL);
    }
}

static int
case_form_for_all(void) {
    begin();
    put_systems(60);
    put_store(SETTINGS,
              "{\"receiver/choice\":\"{\\\"kind\\\":\\\"\\\",\\\"rtlSerial\\\":\\\"77\\\"}\",\"tuner/gainDb\":20}");
    open_list();
    pick_row(3);
    static const char* const rows[] = {"Receiver        As saved in each system",
                                       "RTL bias tee    Off",
                                       "Record calls    Off",
                                       "Save",
                                       "More in the desktop window",
                                       NULL};
    expect_chooser("For all systems", rows);
    pick_field("Receiver");
    static const char* const receivers[] = {"As saved in each system", "RTL-SDR (USB)", "RTL-TCP server", "Airspy",
                                            NULL};
    expect_chooser("Receiver that every start uses", receivers);
    pick_row(1);
    expect_field("Receiver", "RTL-SDR (USB)");
    expect_field("Serial", "77");
    change("Serial", "78");
    pick_field("Save");
    expect_status(k_saved);
    expect_receivers("USB 78", "USB 78", "USB 78");
    pick_row(3);
    pick_field("Receiver");
    pick_row(2);
    expect_field("Receiver", "RTL-TCP server");
    expect_field("Host", "missing");
    pick_field("Save");
    expect_told("Enter a host name or IPv4 address.");
    change("Host", "192.0.2.9");
    change("Port", "+4321");
    expect_status("Enter a port from 1 to 65535.");
    type_text("4321");
    pick_field("RTL bias tee");
    pick_row(1);
    pick_field("Record calls");
    pick_row(1);
    pick_field("Save");
    expect_status(k_saved);
    assert(ui_chooser_test_snapshot().sel == 3);
    expect_receivers("RTL-TCP 192.0.2.9:4321", "RTL-TCP 192.0.2.9:4321", "RTL-TCP 192.0.2.9:4321");
    assert(in_store(SETTINGS, "\"tuner/biasTee\":true") && in_store(SETTINGS, "\"recording/recordCalls\":true")
           && in_store(SETTINGS, "\"tuner/gainDb\":20") && in_store(SETTINGS, "78"));
    /* Set back, each start has its own again. What was set is kept for the next time. */
    pick_row(3);
    pick_field("Receiver");
    pick_row(1);
    pick_field("Receiver");
    pick_row(2);
    change("Port", "5555");
    change("Host", "192.0.2.8");
    pick_field("Receiver");
    pick_row(1);
    pick_field("Receiver");
    pick_row(2); /* the one that was opened, with what was typed for it since */
    expect_field("Host", "192.0.2.8");
    change("Host", "192.0.2.9"); /* back to the host alone */
    expect_field("Receiver", "RTL-TCP server");
    expect_field("Port", "5555");
    change("Port", "4321");
    press(27); /* it is as it was opened: nothing to ask */
    expect_text(ui_chooser_test_title(), "Systems");
    pick_row(3);
    pick_field("Receiver");
    pick_row(0);
    pick_field("Save");
    expect_receivers("USB 00000001", "RTL-TCP 192.0.2.1:1234", "Airspy");
    pick_row(3);
    pick_field("Receiver");
    pick_row(2);
    expect_field("Host", "192.0.2.9");
    change("Host", "192.0.2.7");
    pick_field("Receiver");
    pick_row(0);
    pick_field("Receiver");
    pick_row(2);
    expect_field("Host", "192.0.2.7"); /* also when it was as opened in between */
    change("Host", "192.0.2.9");
    pick_field("Save");
    expect_receivers("RTL-TCP 192.0.2.9:4321", "RTL-TCP 192.0.2.9:4321", "RTL-TCP 192.0.2.9:4321");
    /* A system's own receiver is not the one that runs then. */
    pick_row(0);
    pick_row(0);
    expect_field("Receiver", "RTL-SDR (USB), not used: one is set for all");
    press(27);
    /* An Airspy has an antenna power of its own, and the form says nothing of that of an RTL-SDR then. */
    put_store(SETTINGS, "{\"receiver/choice\":\"{\\\"kind\\\":\\\"airspy\\\",\\\"airspy\\\":{\\\"bias_tee\\\":"
                        "\\\"1\\\"}}\",\"tuner/biasTee\":false}");
    press(27);
    open_list();
    pick_row(3);
    expect_field("Bias tee", "in the desktop window");
    assert(field_row("RTL bias tee") == NULL);
    pick_field("Bias tee");
    expect_told("The antenna power of an Airspy is set in the desktop window.");
    pick_field("Receiver");
    pick_row(1);
    assert(field_row("Bias tee") == NULL);
    pick_field("RTL bias tee");
    pick_row(1);
    pick_field("Receiver");
    pick_row(3);
    pick_field("Record calls");
    pick_row(1);
    pick_field("Save"); /* nor is it saved when it is not there */
    expect_status(k_saved);
    assert(in_store(SETTINGS, "\"tuner/biasTee\":false") && in_store(SETTINGS, "\"recording/recordCalls\":true"));
    put_store(SETTINGS, "{");
    press(27);
    open_list();
    pick_row(3);
    expect_status("What is set for all systems cannot be read. See to it in the desktop window.");
    return finish();
}

/* The receiver is one thing to both programs. One that cannot be used is chosen anew. */
static int
case_form_for_all_clash(void) {
    begin();
    put_systems(60);
    put_store(SETTINGS, "{\"receiver/choice\":\"{\\\"kind\\\":\\\"radio\\\",\\\"airspy\\\":{\\\"serial\\\":"
                        "\\\"0000000000000001\\\"}}\",\"rr/appKey\":\"secret\"}");
    open_list();
    pick_row(3);
    expect_no_secret();
    expect_field("Receiver", "Cannot be used");
    pick_field("Record calls");
    pick_row(1);
    pick_field("Save");
    expect_status(k_saved); /* what was damaged before keeps nothing else from being saved */
    assert(in_store(SETTINGS, "\"recording/recordCalls\":true") && in_store(SETTINGS, "0000000000000001")
           && in_store(SETTINGS, "\"rr/appKey\":\"secret\""));
    pick_row(3);
    pick_field("Record calls");
    pick_row(0);
    pick_field("Receiver");
    pick_row(4); /* behind the one that it has */
    expect_field("Receiver", "Airspy");
    other_program_saves(SETTINGS, "{\"receiver/choice\":\"{\\\"kind\\\":\\\"usb\\\",\\\"rtlSerial\\\":\\\"5\\\"}\","
                                  "\"tuner/gainDb\":7,\"recording/recordCalls\":true}");
    pick_field("Save");
    expect_chooser("Another program changed this too: receiver.", k_clash);
    pick_row(2);
    expect_status(k_saved);
    expect_receivers("Airspy 0000000000000001", "Airspy 0000000000000001", "Airspy 0000000000000001");
    assert(in_store(SETTINGS, "\"tuner/gainDb\":7") && in_store(SETTINGS, "\"recording/recordCalls\":false"));
    return finish();
}

/* A choice of the receiver, as the settings store it. */
#define CHOICE(kind, more) "\"receiver/choice\":\"{\\\"kind\\\":\\\"" kind "\\\"" more "}\""
#define SERIAL(serial)     ",\\\"rtlSerial\\\":\\\"" serial "\\\""

static void
edit_for_all(const char* settings) {
    put_store(SETTINGS, settings);
    open_list();
    pick_row(3);
}

/* No receiver gets the antenna power that was meant for another one: both are one choice, with one question. */
static int
case_form_for_all_power(void) {
    static const char both[] = "Another program changed this too: receiver, rtl bias tee (now On).";
    begin();
    put_systems(60);
    edit_for_all("{" CHOICE("usb", SERIAL("1")) "}");
    change("Serial", "2");
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("1")) ",\"tuner/biasTee\":true}");
    pick_field("Save");
    expect_chooser(both, k_clash);
    pick_row(2);
    expect_status(k_saved);
    expect_receivers("USB 2", "USB 2", "USB 2");
    assert(in_store(SETTINGS, "\"tuner/biasTee\":false"));
    press(27);
    edit_for_all("{" CHOICE("usb", SERIAL("1")) "}");
    pick_field("RTL bias tee");
    pick_row(1);
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("3")) ",\"tuner/biasTee\":false}");
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: receiver, rtl bias tee (now Off).");
    pick_row(2);
    expect_status(k_saved);
    expect_receivers("USB 1", "USB 1", "USB 1");
    assert(in_store(SETTINGS, "\"tuner/biasTee\":true"));
    press(27);
    /* Theirs has no use for it. What another program changes of the two after the question is asked for again. */
    edit_for_all("{" CHOICE("usb", SERIAL("1")) "}");
    change("Serial", "2");
    other_program_saves(SETTINGS, "{" CHOICE("airspy", "") "}");
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: receiver, rtl bias tee.");
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("2")) ",\"tuner/biasTee\":true}");
    pick_row(2);
    expect_chooser(both, k_clash);
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SETTINGS, "\"tuner/biasTee\":false"));
    return finish();
}

/* The same in the form of one system. */
static int
case_form_power(void) {
    begin();
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"1\""));
    edit(0);
    pick_field("Bias tee");
    pick_row(1);
    other_program_saves(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"2\""));
    pick_field("Save");
    expect_chooser("Another program changed this too: serial, bias tee (now as set for all systems).", k_clash);
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"1\"") && in_store(SYSTEMS, "\"biasTee\":1"));
    press(27);
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"1\",\"biasTee\":0"));
    edit(0);
    change("Serial", "3");
    other_program_saves(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"1\",\"biasTee\":1"));
    pick_field("Save");
    expect_chooser("Another program changed this too: receiver (now RTL-SDR (USB)), bias tee (now On).", k_clash);
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"3\"") && in_store(SYSTEMS, "\"biasTee\":0"));
    press(27);
    /* A server is one by its address. */
    put_store(SYSTEMS, ONE("\"sourceType\":\"rtltcp\",\"host\":\"192.0.2.1\",\"port\":1234,\"freqMhz\":\"100\""));
    edit(0);
    pick_field("Bias tee");
    pick_row(1);
    other_program_saves(SYSTEMS,
                        ONE("\"sourceType\":\"rtltcp\",\"host\":\"192.0.2.2\",\"port\":1235,\"freqMhz\":\"100\""));
    pick_field("Save");
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "192.0.2.1") && in_store(SYSTEMS, "\"port\":1234") && in_store(SYSTEMS, "\"biasTee\":1"));
    press(27);
    /* Another frequency is no choice of a receiver, and a serial that was wrong before keeps no switch from being saved. */
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"1\""));
    edit(0);
    change("Frequency", "852.5");
    other_program_saves(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"2\""));
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: serial.");
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"2\"") && in_store(SYSTEMS, "852.5"));
    press(27);
    put_store(SYSTEMS, ONE(RADIO ",\"rtlSerial\":\"a:b\""));
    edit(0);
    pick_field("Bias tee");
    pick_row(2);
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"rtlSerial\":\"a:b\"") && in_store(SYSTEMS, "\"biasTee\":0"));
    return finish();
}

/* What cannot be used stays as it is until somebody chooses, also when its prompt was open. */
static int
case_form_for_all_damaged(void) {
    static const char choice[] = CHOICE("usb", SERIAL("77") ",\\\"port\\\":\\\"x\\\"");
    char text[256];
    begin();
    put_systems(60);
    DSD_SNPRINTF(text, sizeof text, "{%s}", choice);
    edit_for_all(text);
    expect_field("Receiver", "Cannot be used");
    change("Serial", "77");
    expect_field("Receiver", "Cannot be used");
    change("Serial", "78");
    expect_field("Receiver", "RTL-SDR (USB)");
    change("Serial", "77"); /* as it was opened */
    expect_field("Receiver", "Cannot be used");
    pick_field("RTL bias tee");
    pick_row(1);
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SETTINGS, choice) && in_store(SETTINGS, "\"tuner/biasTee\":true"));
    /* Nor does it go over one that another program made of it. */
    pick_row(3);
    pick_field("RTL bias tee");
    pick_row(0);
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("3")) ",\"tuner/biasTee\":true}");
    pick_field("Save");
    pick_row(2);
    expect_told("Choose the receiver first.");
    assert(in_store(SETTINGS, CHOICE("usb", SERIAL("3"))));
    change("Serial", "78");
    pick_field("Save");
    pick_row(2);
    expect_status(k_saved);
    expect_receivers("USB 78", "USB 78", "USB 78");
    press(27);
    /* Settings that were all set back are there, without a field. */
    edit_for_all("{" CHOICE("usb", SERIAL("1")) "}");
    pick_field("Receiver");
    pick_row(3);
    other_program_saves(SETTINGS, "{}");
    pick_field("Save");
    expect_chooser("Another program changed this too: receiver.", k_clash);
    pick_row(2);
    expect_status(k_saved);
    expect_receivers("Airspy", "Airspy", "Airspy");
    return finish();
}

/* "Save mine anyway" is all of mine, also what both had the same when it was asked. */
static int
case_form_mine_whole(void) {
    begin();
    put_systems(60);
    edit_for_all("{" CHOICE("usb", SERIAL("1")) "}");
    change("Serial", "2");
    pick_field("Record calls");
    pick_row(1);
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("3")) ",\"recording/recordCalls\":true}");
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: receiver, rtl bias tee (now Off).");
    other_program_saves(SETTINGS, "{" CHOICE("usb", SERIAL("3")) ",\"recording/recordCalls\":false}");
    pick_row(2);
    expect_chooser("Another program changed this too: record calls (now Off).", k_clash);
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SETTINGS, "\"recording/recordCalls\":true"));
    expect_receivers("USB 2", "USB 2", "USB 2");
    press(27);
    put_store(SYSTEMS, ONE(RADIO));
    edit(0);
    change("Gain", "5");
    change("Hang time", "3");
    other_program_saves(SYSTEMS, ONE(RADIO ",\"gainDb\":9,\"hangtime\":\"3\""));
    pick_field("Save");
    expect_text(ui_chooser_test_title(), "Another program changed this too: gain (now 9 dB).");
    other_program_saves(SYSTEMS, ONE(RADIO ",\"gainDb\":9,\"hangtime\":\"4\""));
    pick_row(2);
    expect_chooser("Another program changed this too: hang time (now 4 s).", k_clash);
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, "\"gainDb\":5") && in_store(SYSTEMS, "\"hangtime\":\"3\""));
    return finish();
}

/* ---- Each field: saved, left alone, and changed by both programs ---- */

typedef struct {
    const char* label;
    const char* key;
    const char* source;
    /* What is typed, or the choice that is made where this is NULL. */
    const char* typed;
    int choice;
    const char* saved;
    /* What the form cannot change as it is, and what it says of that. */
    const char* kept;
    const char* says;
    /* What another program saves meanwhile, and what the question calls it; NULL for a field with two values. */
    const char* theirs;
    const char* asks;
} SavedField;

static const SavedField k_fields[] = {
    {"Name", "name", "usb", "Two", -1, "\"name\":\"Two\"", "\"name\":\"Caf\\u00e9\"", "in the desktop window: Caf?",
     "\"name\":\"Three\"", "name (now Three)"},
    {"Receiver", "sourceType", "usb", NULL, 2, "\"sourceType\":\"airspy\"", "\"sourceType\":\"file\"", "Recording",
     "\"sourceType\":\"udp\"", "receiver (now UDP audio)"},
    {"Serial", "rtlSerial", "usb", "77", -1, "\"rtlSerial\":\"77\"", "\"rtlSerial\":\"a:secret\"", "cannot be used",
     "\"rtlSerial\":\"88\"", "serial, bias tee (now as set for all systems)"},
    {"Host", "host", "rtltcp", "192.0.2.7", -1, "\"host\":\"192.0.2.7\"", "\"host\":\"user:secret@h\"",
     "cannot be used", "\"host\":\"192.0.2.8\"", "host, bias tee (now as set for all systems)"},
    {"Port", "port", "rtltcp", "4321", -1, "\"port\":4321", "\"port\":70000", "70000", "\"port\":5555",
     "port (now 5555), bias tee (now as set for all systems)"},
    {"Frequency", "freqMhz", "usb", "852.5", -1, "\"freqMhz\":\"852.5\"", "\"freqMhz\":\"851\\u00b70\"",
     "in the desktop window: 851?0", "\"freqMhz\":\"853.5\"", "frequency (now 853.5 MHz)"},
    {"Mode", "decodeFlag", "usb", NULL, 3, "\"decodeFlag\":\"-fs\"", "\"decodeFlag\":\"-f1 -mc\"", "custom",
     "\"decodeFlag\":\"-fn\"", "mode"},
    {"Follow calls", "trunking", "usb", NULL, 0, "\"trunking\":false", "\"trunking\":\"yes\"", "On", NULL, NULL},
    {"Gain", "gainDb", "usb", "20", -1, "\"gainDb\":20", "\"gainDb\":60", "49 dB", "\"gainDb\":30", "gain (now 30 dB)"},
    {"PPM correction", "ppm", "usb", "3", -1, "\"ppm\":\"3\"", "\"ppm\":\"1\\u00b7\"", "in the desktop window: 1?",
     "\"ppm\":\"4\"", "ppm correction"},
    {"Bandwidth", "bandwidthKhz", "usb", NULL, 3, "\"bandwidthKhz\":8", "\"bandwidthKhz\":5", "5 kHz",
     "\"bandwidthKhz\":12", "bandwidth"},
    {"Bias tee", "biasTee", "usb", NULL, 1, "\"biasTee\":1", "\"biasTee\":7", "as set for all systems", "\"biasTee\":0",
     "receiver (now RTL-SDR (USB)), bias tee (now Off)"},
    {"Hang time", "hangtime", "usb", "1.5", -1, "\"hangtime\":\"1.5\"", "\"hangtime\":\"1\\u00b75\"",
     "in the desktop window: 1?5", "\"hangtime\":\"3\"", "hang time (now 3 s)"},
    {"Channel map", "chanCsvPath", "usb", NULL, 0, "one-chan.csv", "\"chanCsvPath\":\"/own/caf\\u00e9.csv\"",
     "caf?.csv", "\"chanCsvPath\":\"/own/b.csv\"", "channel map"},
    {"Talkgroup list", "groupCsvPath", "usb", NULL, 0, "one-group.csv", "\"groupCsvPath\":\"/own/caf\\u00e9.csv\"",
     "caf?.csv", "\"groupCsvPath\":\"/own/b.csv\"", "talkgroup list"},
    {"Heard groups", "rememberTalkgroups", "usb", NULL, 1, "\"rememberTalkgroups\":false",
     "\"rememberTalkgroups\":\"yes\"", "Remembered", NULL, NULL},
    {"Band plan", "p25BandplanCsvPath", "usb", NULL, 0, "one-iden.csv",
     "\"p25BandplanCsvPath\":\"/own/caf\\u00e9.csv\"", "caf?.csv", "\"p25BandplanCsvPath\":\"/own/b.csv\"",
     "band plan"},
    {"Radio IDs", "srcCsvPath", "usb", NULL, 0, "one-src.csv", "\"srcCsvPath\":\"/own/caf\\u00e9.csv\"", "caf?.csv",
     "\"srcCsvPath\":\"/own/b.csv\"", "radio ids"},
    {"Decryption", "decryptionProfileUid", "usb", NULL, 1, "\"decryptionProfileUid\":\"p1\"",
     "\"decryptionProfileUid\":\"gone\"", "A profile that does not fit", "\"decryptionProfileUid\":\"p2\"",
     "decryption"},
    {"Extra options", "extraArgs", "usb", "-l", -1, "\"extraArgs\":\"-l\"", "\"extraArgs\":\"-Z -H secret\\u00b7\"",
     "-Z, -H (values hidden)", "\"extraArgs\":\"-H secret\"", "extra options"},
};

/* A system with @p value for the field of @p field, or without it. */
static const char*
system_with(const SavedField* field, const char* value) {
    static const char* const others[][2] = {{"name", "\"name\":\"One\""},
                                            {"freqMhz", "\"freqMhz\":\"851.0125\""},
                                            {"decodeFlag", "\"decodeFlag\":\"-ft\""},
                                            {"host", "\"host\":\"192.0.2.1\""},
                                            {"port", "\"port\":1234"}};
    static char text[1024];
    DSD_SNPRINTF(text, sizeof text, "[{\"uid\":\"" UID(1) "\",\"unknown\":{\"a\":[1]}");
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        if (strcmp(others[i][0], field->key) != 0) {
            DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), ",%s", others[i][1]);
        }
    }
    if (strstr(value, "sourceType") == NULL) {
        DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), ",\"sourceType\":\"%s\"", field->source);
    }
    DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), ",%s}]", value);
    return text;
}

static void
change_field(const SavedField* field) {
    pick_field(field->label);
    if (ui_chooser_active() && field->typed != NULL) {
        pick_row(1); /* others in the place of those that it has */
    }
    if (field->typed != NULL) {
        type_text(field->typed);
    } else {
        pick_row(field->choice);
    }
}

/* The value as the store has it: an escape there is a letter here. */
static int
is_stored(const char* value) {
    char text[128];
    size_t used = 0U;
    const char* c = value;
    while (*c != '\0' && used + 3U < sizeof text) {
        if (strncmp(c, "\\u00", 4U) == 0 && strlen(c) >= 6U) {
            const char hex[] = {c[4], c[5], '\0'};
            char* end = NULL;
            const unsigned long letter = strtoul(hex, &end, 16);
            assert(end == hex + 2);
            text[used++] = (char)(0xC0 | (letter >> 6));
            text[used++] = (char)(0x80 | (letter & 0x3F));
            c += 6;
        } else {
            text[used++] = *c++;
        }
    }
    text[used] = '\0';
    return in_store(SYSTEMS, text);
}

static int
field_case(const SavedField* field) {
    static const char* const kinds[][2] = {
        {"chan", CHANS}, {"group", GROUPS}, {"iden", "iden\n1\n"}, {"src", "id,name\n1,One\n"}};
    begin();
    put_store("decryption_profiles.json", "[" PROFILE("p1", "Blue", "p25") "]");
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        char name[32];
        char record[32];
        DSD_SNPRINTF(name, sizeof name, "one-%s.csv", kinds[i][0]);
        DSD_SNPRINTF(record, sizeof record, "kind = %s\nsid = 0\n", kinds[i][0]);
        put_import(name, kinds[i][1], record);
    }
    /* What it cannot show whole, or not at all, stays as it is stored when another field changes. */
    put_store(SYSTEMS, system_with(field, field->kept));
    edit(0);
    expect_field(field->label, field->says);
    expect_no_secret();
    if (strcmp(field->key, "name") == 0) {
        change("Hang time", "9");
    } else {
        change("Name", "Other");
    }
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, strcmp(field->key, "name") == 0 ? "\"hangtime\":\"9\"" : "\"name\":\"Other\""));
    assert(is_stored(field->kept) && in_store(SYSTEMS, "\"unknown\":{\"a\":[1]}"));
    press(27);
    /* Saved, with all else as it was. */
    const char* const before = field->theirs != NULL ? "\"lastHeard\":1" : "\"trunking\":true";
    put_store(SYSTEMS, system_with(field, before));
    edit(0);
    change_field(field);
    pick_field("Save");
    expect_status(k_saved);
    assert(in_store(SYSTEMS, field->saved) && in_store(SYSTEMS, "\"unknown\":{\"a\":[1]}"));
    press(27);
    if (field->theirs == NULL) {
        systems_end();
        return 0;
    }
    /* Another program changes it between the form and the save. */
    put_store(SYSTEMS, system_with(field, before));
    edit(0);
    change_field(field);
    other_program_saves(SYSTEMS, system_with(field, field->theirs));
    pick_field("Save");
    expect_no_secret();
    char asks[128];
    DSD_SNPRINTF(asks, sizeof asks, "Another program changed this too: %s.", field->asks);
    expect_text(ui_chooser_test_title(), asks);
    assert(in_store(SYSTEMS, field->theirs) && !in_store(SYSTEMS, field->saved));
    pick_row(2);
    expect_status(k_saved);
    assert(in_store(SYSTEMS, field->saved) && !in_store(SYSTEMS, field->theirs));
    return finish();
}

#define EACH_FIELD(X)                                                                                                  \
    X(name)                                                                                                            \
    X(receiver)                                                                                                        \
    X(serial)                                                                                                          \
    X(host)                                                                                                            \
    X(port)                                                                                                            \
    X(frequency)                                                                                                       \
    X(mode)                                                                                                            \
    X(follow_calls)                                                                                                    \
    X(gain)                                                                                                            \
    X(ppm)                                                                                                             \
    X(bandwidth)                                                                                                       \
    X(bias_tee)                                                                                                        \
    X(hang_time) X(channel_map) X(talkgroups) X(heard_groups) X(band_plan) X(radio_ids) X(decryption) X(options)

enum {

#define X(name) FIELD_##name,
    EACH_FIELD(X)
#undef X
};

#define X(name)                                                                                                        \
    static int case_field_##name(void) { return field_case(&k_fields[FIELD_##name]); }
EACH_FIELD(X)
#undef X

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
    systems_end();
    return 0;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"list", case_list},
        {"list_told_apart", case_list_told_apart},
        {"left", case_left},
        {"modes", case_modes},
        {"receivers", case_receivers},
        {"names_alike", case_names_alike},
        {"narrow", case_narrow},
        {"start", case_start},
        {"remove", case_remove},
        {"remove_needed", case_remove_needed},
        {"remove_beside", case_remove_beside},
        {"form", case_form},
        {"form_receiver", case_form_receiver},
        {"form_withheld", case_form_withheld},
        {"form_net", case_form_net},
        {"form_typed", case_form_typed},
        {"form_mode", case_form_mode},
        {"form_wizard", case_form_wizard},
        {"form_keys", case_form_keys},
        {"form_options", case_form_options},
        {"form_locked", case_form_locked},
        {"form_faults", case_form_faults},
        {"form_files", case_form_files},
        {"form_site", case_form_site},
        {"form_clash", case_form_clash},
        {"form_gone", case_form_gone},
        {"form_leave", case_form_leave},
        {"form_renamed", case_form_renamed},
        {"form_for_all", case_form_for_all},
        {"form_for_all_clash", case_form_for_all_clash},
        {"form_for_all_power", case_form_for_all_power},
        {"form_for_all_damaged", case_form_for_all_damaged},
        {"form_power", case_form_power},
        {"form_mine_whole", case_form_mine_whole},
#define X(name) {"field_" #name, case_field_##name},
        EACH_FIELD(X)
#undef X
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
