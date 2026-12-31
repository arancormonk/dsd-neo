// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * UI_SHARED_IMPORTS_*: the terminal's Imported Systems browser and its CSV picker when the files are shared with the
 * desktop window, driven by keys: what they list, what is said when nothing can be listed, and what is used or picked
 * while another real program changes or locks the files.
 * One case per run, named by the first argument.
 */

#include <assert.h>
#include <curses.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/control_pump.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/ui/menu_core.h>
#include <dsd-neo/ui/ui_prims.h>
#include <locale.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "csv_picker.h"
#include "managed_folder.h"
#include "managed_host.h"
#include "menu_prompts.h"
#include "rr_browse.h"
#include "rr_panel.h"
#include "rr_shared_library.h"
#include "second_process.h"
#include "shared_imports_host.h"
#include "test_env.h"
#include "test_support.h"
#include "ui_job.h"
#include "ui_text.h"

#define P25_RECIPE "protocol = p25\ntune_hz = 851012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 0\n"

static const char* const k_actions[] = {"Use this system", NULL};

/* The system "Metro", site "North", as the terminal imported it. */
static void
put_metro(void) {
    put_import("Metro - North group.csv", GROUPS, rr_record("group", 7, "Metro", "North", P25_RECIPE));
    put_import("Metro - North chan.csv", CHANS, rr_record("chan", 7, "Metro", "North", P25_RECIPE));
}

static void
open_browser(void) {
    rr_panel_open_library(g_opts, g_state);
    let_it_finish();
}

/* ---- The browser's list ---- */

static int
case_list(void) {
    put_metro();
    put_import("Metro \xE2\x80\x94 South chan.csv", CHANS, rr_record("chan", 7, "Metro", "South", ""));
    put_import("Metro group.csv", GROUPS, rr_record("group", 7, "Metro", "", ""));
    /* One name, but not one system. */
    put_import("Odd group.csv", GROUPS, rr_record("group", 8, "Odd", "", ""));
    put_import("Odd chan.csv", CHANS, rr_record("chan", 9, "Odd", "", ""));
    put_import("Mine.csv", GROUPS, "kind = group\nsid = 0\n");
    put_import("Newer.csv", GROUPS, "kind = hologram\nsid = 7\n");
    put(import_path("Nobody's.csv"), GROUPS);
    /* A file is half of a system by its ending only: "Lone.csv" is no half of what "Lone.csv chan.csv" is one of. */
    put_import("Lone.csv", GROUPS, rr_record("group", 7, "Lone", "", ""));
    put_import("Lone.csv chan.csv", CHANS, rr_record("chan", 7, "Lone", "", ""));
    /* Two that cannot be read and have one name. */
    make_bundle("a");
    make_bundle("b");
    put_import("bundles" SEP "a" SEP "map.csv", CHANS, "kind = hologram\n");
    put_import("bundles" SEP "b" SEP "map.csv", CHANS, "kind = hologram\n");
    terminal_begin();
    DSD_SNPRINTF(g_opts->group_in_file, sizeof g_opts->group_in_file, "%s", import_path("Metro - North group.csv"));
    open_browser();
    /* Where two rows would read the same their files tell them apart. */
    static const char* const rows[] = {
        "  Lone.csv -                -",
        "  Lone.csv chan.csv - -",
        "  Metro                     -                -",
        "* Metro         North       P25              851.0125",
        "  Metro         South       -                -",
        "  #6 Odd chan.csv           -                -",
        "  #7 Odd group.csv          -                -",
        "  Newer.csv cannot be read",
        "  #9 bundles" SEP "a" SEP "map.csv cannot be read",
        "  #10 bundles" SEP "b" SEP "map.csv cannot be read",
        NULL,
    };
    assert(ui_chooser_test_snapshot().count == 10);
    for (int i = 0; rows[i] != NULL; i++) {
        /* The words in their order: the widths are UI_RR_LIBRARY's. */
        char want[256];
        const char* at = ui_chooser_test_item(i);
        DSD_SNPRINTF(want, sizeof want, "%s", rows[i]);
        assert(at != NULL && at[0] == rows[i][0]);
        char* rest = NULL;
        for (const char* word = dsd_strtok_r(want, " ", &rest); word != NULL; word = dsd_strtok_r(NULL, " ", &rest)) {
            const char* found = strstr(at, word);
            if (found == NULL) {
                DSD_FPRINTF(stderr, "row %d: \"%s\" has no \"%s\"\n", i, ui_chooser_test_item(i), word);
                assert(0);
            }
            at = found + strlen(word);
        }
    }
    expect_text(ui_chooser_test_title(), "Imported Systems");
    /* There is nothing to do with a file that cannot be read. */
    pick(7);
    expect_status("Newer.csv cannot be read.");
    expect_nothing_open();
    /* The title tells them apart too. */
    open_browser();
    pick(6);
    expect_text(ui_chooser_test_title(), "#7 Odd [Odd group.csv]");
    assert(ui_chooser_handle_key(27) == 1);
    /* Settings that no session can take, and what helps: there is no Refresh here. */
    put_import("Metro group.csv", GROUPS,
               rr_record("group", 7, "Metro", "", "protocol = p25\ntune_hz = 9000000000\ntrunking = 1\n"));
    open_browser();
    pick(2);
    pick(0);
    expect_status("Its saved settings cannot be used. Import the system again.");
    expect_nothing_open();
    terminal_end();
    return 0;
}

/* As many systems as there are, those of one name and site told apart by the number their files have. */
static int
case_list_of_many(void) {
    enum { systems = 200 };

    char name[64];
    for (int i = 1; i <= systems; i++) {
        DSD_SNPRINTF(name, sizeof name, i == 1 ? "Metro - North group.csv" : "Metro - North (%d) group.csv", i);
        put_import(name, GROUPS, rr_record("group", 7, "Metro", "North", ""));
    }
    terminal_begin();
    open_browser();
    assert(ui_chooser_test_snapshot().count == systems);
    for (int i = 0; i < systems; i++) {
        const char* row = ui_chooser_test_item(i);
        for (int k = 0; k < i; k++) {
            assert(strcmp(row, ui_chooser_test_item(k)) != 0);
        }
    }
    /* The row that was picked is the one that is used. */
    pick(150);
    int number = 0;
    const char* title = ui_chooser_test_title();
    static const char begins[] = "#151 Metro - North [Metro - North (";
    assert(title != NULL && strncmp(title, begins, strlen(begins)) == 0);
    for (const char* c = title + strlen(begins); *c >= '0' && *c <= '9'; c++) {
        number = 10 * number + (*c - '0');
    }
    pick(0);
    let_it_finish();
    char lease[96];
    DSD_SNPRINTF(lease, sizeof lease, "imports/Metro - North (%d) group.csv|", number);
    assert(lease_is(1, lease));
    terminal_end();
    for (int i = 1; i <= systems; i++) {
        DSD_SNPRINTF(name, sizeof name, i == 1 ? "Metro - North group.csv" : "Metro - North (%d) group.csv", i);
        (void)dsd_remove_file(import_path(name));
    }
    return 0;
}

/* A folder that cannot be listed: a file is in its place. */
static void
break_imports_folder(void) {
    managed_folder_empty(in_dir("imports" SEP "sub"));
    managed_folder_empty(in_dir("imports" SEP ".staging"));
    managed_folder_empty(in_dir("imports"));
    put(in_dir("imports"), "no folder");
}

static int
case_no_list(void) {
    terminal_begin();
    open_browser();
    expect_status("No imported systems yet; use Import from RadioReference... first.");
    expect_nothing_open();
    dsd_test_process* other = start_holder();
    open_browser();
    expect_status("Another program is changing the imports. Open the list again.");
    expect_nothing_open();
    let_go(other);
    break_imports_folder();
    open_browser();
    expect_status("The imports folder could not be read, so nothing is shown.");
    expect_nothing_open();
    terminal_end();
    return 0;
}

/* ---- The picker ---- */

static int g_answers;
static char g_answer[DSD_TEST_PATH_MAX];

static int g_answer_is_sent; /* as the menu's callbacks do it */
static int g_send_result;

static void
take_answer(void* user, const char* text) {
    (void)user;
    g_answers++;
    if (g_answer_is_sent && text != NULL) {
        g_send_result = dsd_app_command_set_string(DSD_APP_CMD_IMPORT_GROUP_LIST, text);
    }
    DSD_SNPRINTF(g_answer, sizeof g_answer, "%s", text != NULL ? text : "(cancelled)");
}

static void
open_picker(const char* kind) {
    g_answers = 0;
    ui_csv_import_picker_open(kind, "A list", "typed", 1024, take_answer, NULL);
    let_it_finish();
}

static void
expect_answer(const char* want) {
    assert(g_answers == 1);
    expect_text(g_answer, want);
    expect_nothing_open();
}

static void
expect_picked(const char* path) {
    assert(g_answers == 1);
    expect_file(g_answer, path);
    expect_nothing_open();
}

static int
case_picker(void) {
    put_metro();
    put_import("list.csv", GROUPS, "kind = group\nsid = 0\n");
    put_import("list (2).csv", GROUPS, "kind = group\nsid = 0\nname = list.csv\n");
    put_import("radios.csv", "id,name\n1,One\n", "kind = src\nsid = 0\nname = M\xC3\xBCller's radios\n");
    put_import("Newer.csv", GROUPS, "kind = hologram\nsid = 7\n");
    terminal_begin();
    open_picker("group");
    static const char* const groups[] = {"Metro - North group.csv",  "#2 list (2).csv", "#3 list.csv",
                                         "Newer.csv cannot be read", "Enter a path...", NULL};
    expect_chooser("A list", groups);
    pick(1);
    let_it_finish();
    expect_picked(import_path("list (2).csv"));
    assert(lease_is(1, "")); /* the caller sent nothing, so nobody has it */

    open_picker("src");
    static const char* const radios[] = {"M?ller's radios", "Newer.csv cannot be read", "Enter a path...", NULL};
    expect_chooser("A list", radios);
    assert(ui_chooser_handle_key(27) == 1);
    expect_answer("(cancelled)");

    /* What cannot be read is said, and not taken. */
    open_picker("src");
    pick(1);
    let_it_finish();
    expect_status("Newer.csv cannot be read.");
    expect_answer("(cancelled)");

    /* A path is typed as before. */
    open_picker("src");
    pick(2);
    assert(ui_prompt_active());
    assert(ui_prompt_handle_key('x') == 1);
    assert(ui_prompt_handle_key('\n') == 1);
    let_it_finish();
    expect_answer("typedx");

    /* Two of one name in folders of their own. */
    make_bundle("a");
    make_bundle("b");
    put_import("bundles" SEP "a" SEP "map.csv", CHANS, "kind = chan\nsid = 0\nbundle = a\n");
    put_import("bundles" SEP "b" SEP "map.csv", CHANS, "kind = chan\nsid = 0\nbundle = b\n");
    open_picker("chan");
    static const char* const maps[] = {"Metro - North chan.csv",
                                       "#2 bundles" SEP "a" SEP "map.csv",
                                       "#3 bundles" SEP "b" SEP "map.csv",
                                       "Newer.csv cannot be read",
                                       "Enter a path...",
                                       NULL};
    expect_chooser("A list", maps);
    pick(2);
    let_it_finish();
    expect_picked(import_path("bundles" SEP "b" SEP "map.csv"));

    /* Another file in the place of the one that was listed. */
    open_picker("chan");
    put_new(import_path("Metro - North chan.csv"), "channel,frequency\n1,452000000\n");
    pick(0);
    let_it_finish();
    expect_status("Metro - North chan.csv changed meanwhile. Open the list again.");
    expect_answer("(cancelled)");
    terminal_end();
    return 0;
}

/* Whether no two rows of the chooser are the same as they are drawn. */
static void
expect_rows_differ(void) {
    const int rows = ui_chooser_test_snapshot().count;
    static char drawn[64][256];
    assert(rows > 1 && rows <= 64);
    for (int i = 0; i < rows; i++) {
        const char* item = ui_chooser_test_item(i);
        const int unicode = ui_text_unicode_output();
        const char* marker = NULL;
        const size_t len = ui_text_sanitize(unicode, item, strlen(item), drawn[i], sizeof drawn[i]);
        const size_t cut = ui_text_fit(unicode, drawn[i], len, COLS - 6, &marker);
        DSD_SNPRINTF(drawn[i] + cut, sizeof drawn[i] - cut, "%s", marker != NULL ? marker : "");
        for (int k = 0; k < i; k++) {
            if (strcmp(drawn[i], drawn[k]) == 0) {
                DSD_FPRINTF(stderr, "rows %d and %d: \"%s\"\n", k, i, drawn[i]);
                assert(0);
            }
        }
    }
}

#define LONG_SITE "North side of the harbour with the islands and all that is around them, second half, "

/* Names that are one on the screen, though they are not: too long for it, or with letters that it does not have. */
static int
case_names_alike(void) {
    static const char* const stems[] = {"Metro - " LONG_SITE "A",
                                        "Metro - " LONG_SITE "B",
                                        "Metro - part 1 " LONG_SITE "C",
                                        "Metro - part 2 " LONG_SITE "C",
                                        "Caf\xC3\xA9",
                                        "Caf\xC3\xA8",
                                        "Twin",
                                        "Twin (2)",
                                        "Trio",
                                        "Trio (2)",
                                        "Numbered"};
    static const char* const sites[] = {
        LONG_SITE "A", LONG_SITE "B", LONG_SITE "C", LONG_SITE "C", "", "", "", "", "", "", ""};
    static const char* const names[] = {"Metro",
                                        "Metro",
                                        "Metro",
                                        "Metro",
                                        "Caf\xC3\xA9",
                                        "Caf\xC3\xA9",
                                        "Twin",
                                        "Twin",
                                        "Trio",
                                        "Trio",
                                        "#11 Twin [Twin group.csv]"}; /* it says what a title does */
    /* The columns after the name tell these apart in the list, if the screen has them, and in no title. */
    static const char* const recipes[] = {
        "", "", "", "", "", "", "", P25_RECIPE, P25_RECIPE, "protocol = p25\ntune_hz = 851037500\ntrunking = 1\n", ""};

    enum { systems = 11 };

    char name[256];
    static char titles[systems][RR_SHARED_NAME_MAX];
    for (int i = 0; i < systems; i++) {
        DSD_SNPRINTF(name, sizeof name, "%s group.csv", stems[i]);
        put_import(name, GROUPS, rr_record("group", 7, names[i], sites[i], recipes[i]));
    }
    terminal_begin();
    static const int widths[] = {80, 45, 200};
    for (size_t w = 0; w < sizeof widths / sizeof widths[0]; w++) {
        COLS = widths[w];
        open_browser();
        expect_rows_differ();
        assert(ui_chooser_handle_key(27) == 1);
        for (int i = 0; i < systems; i++) {
            open_browser();
            pick(i);
            DSD_SNPRINTF(titles[i], sizeof titles[i], "%s", ui_chooser_test_title());
            for (int k = 0; k < i; k++) {
                assert(strcmp(titles[i], titles[k]) != 0);
            }
            assert(ui_chooser_handle_key(27) == 1);
        }
        open_picker("group");
        expect_rows_differ();
        assert(ui_chooser_handle_key(27) == 1);
    }
    COLS = 80;
    terminal_end();
    return 0;
}

/* A screen that has no room for what tells two rows apart shows them all the same: the list opens. */
static int
case_narrow(void) {
    put_import("Alpha.csv", GROUPS, "kind = hologram\n");
    put_import("Apple.csv", GROUPS, "kind = hologram\n");
    put_metro();
    terminal_begin();
    for (int cols = 0; cols <= 46; cols++) {
        COLS = cols + 6;
        open_browser();
        assert(ui_chooser_test_snapshot().count == 3);
        assert(ui_chooser_handle_key(27) == 1);
        open_picker("group");
        assert(ui_chooser_test_snapshot().count == 4);
        assert(ui_chooser_handle_key(27) == 1);
    }
    terminal_end();
    return 0;
}

/* Whether the screen shows all letters from here on. */
static int
use_utf8_locale(void) {
    static const char* const locales[] = {"C.UTF-8", "C.utf8", "en_US.UTF-8", ".UTF-8"};
    for (size_t i = 0; i < sizeof locales / sizeof locales[0] && setlocale(LC_CTYPE, locales[i]) == NULL; i++) {}
    return ui_text_unicode_output();
}

/* Whether @p text is letters of @p bytes bytes, each whole, and dots. */
static void
expect_letters(const char* text, const char* letter, size_t most) {
    const size_t bytes = strlen(letter);
    assert(strlen(text) <= most);
    for (const char* c = text; *c != '\0'; c += *c == '.' ? 1U : bytes) {
        assert(*c == '.' || strncmp(c, letter, bytes) == 0);
    }
}

/* A cut takes no more bytes than it was given, whatever these are, and no part of a letter. */
static int
case_cuts(void) {
    static const char* const letters[] = {"a", "\xC3\xA9", "\xE5\x8F\xB0", "\xF0\x9F\x98\x80"};
    char text[256];
    char out[256];
    for (size_t i = 0; i < sizeof letters / sizeof letters[0]; i++) {
        text[0] = '\0';
        for (int k = 0; k < 40; k++) {
            DSD_SNPRINTF(text + strlen(text), sizeof text - strlen(text), "%s", letters[i]);
        }
        for (int wide = 0; wide < 2; wide++) {
            assert((wide ? dsd_test_unsetenv("DSD_FORCE_ASCII") : dsd_test_setenv("DSD_FORCE_ASCII", "1", 1)) == 0);
            const int whole = wide && use_utf8_locale();
            const char* letter = whole || i == 0U ? letters[i] : "?";
            for (size_t bytes = 0; bytes <= 100U; bytes++) {
                expect_letters(rr_shared_short(text, bytes, out, sizeof out), letter, bytes);
                expect_letters(rr_shared_middle(text, bytes, out, sizeof out), letter, bytes);
                assert(bytes < 12U || strlen(out) + 6U >= bytes || strlen(out) == 40U * strlen(letter));
            }
        }
        (void)setlocale(LC_CTYPE, "C");
    }
    assert(dsd_test_setenv("DSD_FORCE_ASCII", "1", 1) == 0);
    expect_text(rr_shared_middle("abcdefghijklmnopqrstuvwxyz (2)", 16U, out, sizeof out), "abcdefg...yz (2)");
    expect_text(rr_shared_numbered(12U, "abcdefghijklmnopqrstuvwxyz (2)", 17U, out, sizeof out), "#12 abcde...z (2)");
    expect_text(rr_shared_numbered(12U, "abcdefghijklmnopqrstuvwxyz (2)", 15U, out, sizeof out), "#12 ");
    return 0;
}

static int
case_picker_of_many(void) {
    enum { lists = 200 };

    char name[64];
    for (int i = 0; i < lists; i++) {
        DSD_SNPRINTF(name, sizeof name, "list %03d.csv", i);
        put_import(name, GROUPS, "kind = group\nsid = 0\n");
    }
    terminal_begin();
    open_picker("group");
    assert(ui_chooser_test_snapshot().count == lists + 1);
    pick(lists - 1);
    let_it_finish();
    expect_picked(import_path("list 199.csv"));
    terminal_end();
    return 0;
}

static int
case_picker_no_list(void) {
    static const char* const path_alone[] = {"Enter a path...", NULL};
    terminal_begin();
    /* Nothing of the kind: the prompt, at once. */
    open_picker("group");
    assert(ui_prompt_active());
    assert(ui_prompt_handle_key(27) == 1);
    expect_answer("(cancelled)");
    dsd_test_process* other = start_holder();
    open_picker("group");
    expect_chooser("Another program is changing the imports. Open the list again.", path_alone);
    let_go(other);
    assert(ui_chooser_handle_key(27) == 1);
    break_imports_folder();
    open_picker("group");
    expect_chooser("The imports folder could not be read, so nothing is shown.", path_alone);
    pick(0);
    assert(ui_prompt_active());
    assert(ui_prompt_handle_key('\n') == 1);
    let_it_finish();
    expect_answer("typed");
    terminal_end();
    return 0;
}

/* ---- Using a system ---- */

static int
case_use(void) {
    put_metro();
    put_import("Plain group.csv", GROUPS, rr_record("group", 9, "Plain", "", ""));
    put_import("Quay group.csv", GROUPS, rr_record("group", 10, "Quay", "", ""));
    terminal_begin();
    open_browser();
    pick(0);
    expect_chooser("Metro - North", k_actions);
    pick(0);
    let_it_finish();
    expect_status("Applying Metro - North to this session.");
    assert(lease_is(1, "imports/Metro - North group.csv|imports/Metro - North chan.csv|"));
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path("Metro - North group.csv"));
    expect_file(g_opts->chan_in_file, import_path("Metro - North chan.csv"));

    open_browser();
    pick(1);
    pick(0);
    let_it_finish();
    expect_status("Loading Plain.");
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path("Plain group.csv"));

    /* The window put another list there meanwhile: that is not what was picked. */
    open_browser();
    pick(0);
    put_new(import_path("Metro - North group.csv"), "id,mode,name\n102,A,South\n");
    pick(0);
    let_it_finish();
    expect_status("Metro - North changed meanwhile. Open the list again.");
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path("Plain group.csv"));

    /* The session ends while the browser is open. */
    open_browser();
    pick(0);
    dsd_app_frontend_runtime_stop();
    pick(0);
    let_it_finish();
    expect_status("The decoder is not accepting commands; not everything was loaded.");
    dsd_app_frontend_runtime_start(g_opts, g_state);

    /* Another program holds the lock, so that nothing more can be protected. */
    open_browser();
    pick(2);
    dsd_test_process* other = start_holder();
    pick(0);
    let_it_finish();
    expect_status("Nothing was loaded: a file is locked by another program; try again.");
    let_go(other);
    terminal_end();
    return 0;
}

/* ---- Between the look, the lease and the command ---- */

/* Whatever puts files on the lease does it through this (tests/CMakeLists.txt), so that a file can change right before,
   and another program can take the lock right after. */
#undef dsd_managed_reserve
int dsd_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out);

static const char* g_changes_before_lease;
static int g_locked_after_lease;

int
test_managed_reserve(const char* const* paths, size_t count, const char* export_path, dsd_managed_command** out) {
    if (g_changes_before_lease != NULL) {
        put_new(g_changes_before_lease, "id,mode,name\n102,A,South\n");
        g_changes_before_lease = NULL;
    }
    const int rc = dsd_managed_reserve(paths, count, export_path, out);
    if (g_locked_after_lease) {
        g_locked_after_lease = 0;
        holder_takes_lock();
    }
    return rc;
}

/* A list that another program replaced after it was looked at is not loaded, however late that was. */
static int
case_use_late_change(void) {
    put_metro();
    terminal_begin();
    open_browser();
    pick(0);
    g_changes_before_lease = import_path("Metro - North group.csv");
    pick(0);
    let_it_finish();
    expect_status("Metro - North changed meanwhile. Open the list again.");
    dsd_runtime_pump_controls(g_opts, g_state);
    assert(g_opts->group_in_file[0] == '\0' && g_opts->chan_in_file[0] == '\0');
    terminal_end();
    return 0;
}

static int
case_picker_late_change(void) {
    put_import("list.csv", GROUPS, "kind = group\nsid = 0\n");
    dsd_test_process* other = start_waiting_holder();
    terminal_begin();
    g_answer_is_sent = 1;
    open_picker("group");
    g_changes_before_lease = import_path("list.csv");
    pick(0);
    let_it_finish();
    expect_status("list.csv changed meanwhile. Open the list again.");
    expect_answer("(cancelled)");

    /* Once it is held, the command waits for nobody, though another program has the lock by then. */
    open_picker("group");
    g_locked_after_lease = 1;
    pick(0);
    let_it_finish();
    expect_picked(import_path("list.csv"));
    assert(g_send_result > 0);
    dsd_runtime_pump_controls(g_opts, g_state);
    expect_file(g_opts->group_in_file, import_path("list.csv"));
    let_go(other);
    terminal_end();
    return 0;
}

/* What cannot be protected is not handed on, and the reason is said: for a listed file and for a typed path. */
static int
case_picker_refused(void) {
    put_import("list.csv", GROUPS, "kind = group\nsid = 0\n");
    terminal_begin();
    g_answer_is_sent = 1;
    for (int row = 0; row < 2; row++) {
        g_answers = 0;
        ui_csv_import_picker_open("group", "A list", import_path("list.csv"), 1024, take_answer, NULL);
        let_it_finish();
        dsd_test_process* other = start_holder();
        pick(row);
        if (row == 1) {
            assert(ui_prompt_active());
            assert(ui_prompt_handle_key('\n') == 1);
        }
        let_it_finish();
        expect_status("Nothing was imported: the file is locked by another program; try again.");
        expect_answer("(cancelled)");
        let_go(other);
    }
    terminal_end();
    return 0;
}

/* What the decoder says about a file that it cannot take stays on the status line. */
static int
case_use_answered(void) {
    put_import("Bare chan.csv", "channel,frequency\n", rr_record("chan", 7, "Bare", "", ""));
    terminal_begin();
    ui_menu_open_async(g_opts, g_state); /* its frames follow the decoder */
    open_browser();
    pick(0);
    const unsigned int before = g_state->ui_msg_seq;
    pick(0);
    const uint64_t until_ms = dsd_realtime_mono_ms() + DSD_TEST_TURN_LIMIT_MS;
    while (g_state->ui_msg_seq == before) { /* the decoder is done before the next frame */
        assert(dsd_realtime_mono_ms() < until_ms);
        dsd_runtime_pump_controls(g_opts, g_state);
        dsd_sleep_ms(1);
    }
    keep_toast();
    while (ui_job_active()) {
        assert(dsd_realtime_mono_ms() < until_ms);
        ui_menu_tick(g_opts, g_state);
        dsd_sleep_ms(1);
    }
    expect_toast();
    terminal_end();
    return 0;
}

/* ---- The jobs ---- */

/* While a job runs the menu takes no key, so that what comes of it meets the screen it was asked on. */
static int
case_keys_wait(void) {
    put_metro();
    terminal_begin();
    ui_menu_open_async(g_opts, g_state);
    dsd_test_process* other = start_holder(); /* so that the job takes its time */
    rr_panel_open_library(g_opts, g_state);
    assert(ui_job_active());
    assert(ui_menu_handle_key(27, g_opts, g_state) == 1);
    assert(ui_menu_handle_key('\n', g_opts, g_state) == 1);
    assert(ui_menu_is_open() && ui_job_active());
    let_go(other);
    let_it_finish();
    if (ui_chooser_active()) {
        assert(ui_menu_handle_key(27, g_opts, g_state) == 1);
    }
    assert(ui_menu_is_open());
    /* Now they are the menu's again. */
    assert(ui_menu_handle_key(27, g_opts, g_state) == 1);
    assert(!ui_menu_is_open());
    terminal_end();
    return 0;
}

/* The terminal ends while a job runs or its answer waits, and when a job cannot be started. */
static int
case_end_with_job(void) {
    put_metro();
    terminal_begin();
    rr_panel_open_library(g_opts, g_state);
    rr_panel_shutdown();
    ui_overlays_shutdown();
    expect_nothing_open();
    open_browser();
    pick(0);
    pick(0);
    assert(ui_job_active());
    rr_panel_shutdown();
    ui_overlays_shutdown();
    expect_nothing_open();
    g_answers = 0;
    ui_csv_import_picker_open("group", "A list", NULL, 1024, take_answer, NULL);
    ui_overlays_shutdown();
    expect_nothing_open();
    ui_job_fail_next_start_for_test();
    open_browser();
    expect_status("Out of memory");
    ui_job_fail_next_start_for_test();
    open_picker("group");
    expect_status("Out of memory");
    expect_answer("(cancelled)");
    /* No list for want of memory is not an empty one. */
    ui_csv_shared_picker_fail_next_for_test();
    open_picker("group");
    expect_status("Out of memory: the imports cannot be listed.");
    expect_answer("(cancelled)"); /* no prompt either: its path could not be held */
    terminal_end();
    return 0;
}

/* Where files cannot be locked nothing is shared either: the browser and the picker are those of before. */
static int
case_no_locks(void) {
    put_metro();
    assert(dsd_test_isolate_env(g_marks) == 0);
    g_no_locks = 1;
    session_open();
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_NO_LOCKS);
    rr_panel_open_library(g_opts, g_state);
    assert(!ui_job_active() && rr_shared_browse_live_contexts_for_test() == 0);
    ui_csv_import_picker_open("group", "A list", NULL, 1024, take_answer, NULL);
    assert(!ui_job_active() && ui_csv_shared_picker_live_contexts_for_test() == 0);
    rr_panel_shutdown();
    ui_overlays_shutdown();
    session_close();
    return 0;
}

/* Without dsd_managed_share() the browser and the picker are those of before, and the folder gets no file. */
static int
count_file(const char* name, void* user) {
    (void)name;
    ++*(int*)user;
    return 0;
}

static int
files_in(const char* dir) {
    int count = 0;
    assert(dsd_dir_list_all(dir, count_file, &count) == 0);
    return count;
}

static int
case_unshared(void) {
    char config[DSD_TEST_PATH_MAX];
    char imports[DSD_TEST_PATH_MAX];
    char list[DSD_TEST_PATH_MAX];
    char side[DSD_TEST_PATH_MAX + 4];
    session_open();
    assert(dsd_test_isolate_env(g_marks) == 0);
    assert(dsd_user_imports_dir() != NULL);
    DSD_SNPRINTF(imports, sizeof imports, "%s", dsd_user_imports_dir());
    assert(strncmp(imports, g_marks, strlen(g_marks)) == 0);
    assert(dsd_user_imports_dir_create() == 0);
    assert(dsd_test_path_join(config, sizeof config, g_marks, "dsd-neo") == 0);
    assert(dsd_test_path_join(list, sizeof list, imports, "Metro - North group.csv") == 0);
    DSD_SNPRINTF(side, sizeof side, "%s.rr", list);
    put(list, GROUPS);
    put(side, rr_record("group", 7, "Metro", "North", P25_RECIPE));

    rr_panel_open_library(g_opts, g_state);
    assert(!ui_job_active());
    static const char* const actions[] = {"Use this system", "Refresh from RadioReference", "Delete imported files",
                                          NULL};
    pick(0);
    expect_chooser("Metro - North", actions);
    assert(ui_chooser_handle_key(27) == 1);
    open_picker("group");
    static const char* const lists[] = {"Metro - North group.csv", "Enter a path...", NULL};
    expect_chooser("A list", lists);
    pick(0);
    expect_answer(list);
    rr_panel_shutdown();
    ui_overlays_shutdown();
    assert(files_in(imports) == 2 && files_in(config) == 1);
    assert(!is_there(in_dir("library.sessions")) && !is_there(in_dir("library.lock")));
    session_close();
    assert(dsd_remove_file(list) == 0 && dsd_remove_file(side) == 0);
    assert(dsd_rmdir(imports) == 0 && dsd_rmdir(config) == 0);
    return 0;
}

static const named_case*
test_cases(void) {
    static const named_case k_cases[] = {
        {"list", case_list},
        {"list_of_many", case_list_of_many},
        {"names_alike", case_names_alike},
        {"narrow", case_narrow},
        {"cuts", case_cuts},
        {"no_list", case_no_list},
        {"picker", case_picker},
        {"picker_of_many", case_picker_of_many},
        {"picker_no_list", case_picker_no_list},
        {"use", case_use},
        {"use_late_change", case_use_late_change},
        {"keys_wait", case_keys_wait},
        {"end_with_job", case_end_with_job},
        {"picker_late_change", case_picker_late_change},
        {"picker_refused", case_picker_refused},
        {"use_answered", case_use_answered},
        {"no_locks", case_no_locks},
        {"unshared", case_unshared},
        {NULL, NULL},
    };
    return k_cases;
}

static const named_case*
test_parts(void) {
    static const named_case k_parts[] = {{"hold-when-told", second_holds_when_told}, {NULL, NULL}};
    return k_parts;
}
