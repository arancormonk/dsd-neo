// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The cases of APP_CONTROL_IMPORT_LIST_* about free names (dsd-neo/app_control/import_naming.h). See
   test_app_control_import_list.c. */

#include <assert.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "import_list_checks.h"
#include "test_env.h"
#include "test_support.h"

static int g_folds;    /* the file system takes K, which is a letter of its own, for a k, and \xC3\x89 for \xC3\xA9 */
static int g_no_opens; /* the errno with which no file can be made; 0 for none */

/* @p path as a file system knows it that takes these letters for one. */
static const char*
folded(const char* path, char* out, size_t size) {
    size_t len = 0;
    for (const char* p = path; *p != '\0'; p++) {
        assert(len + 2U < size);
        if (g_folds && strncmp(p, "\xE2\x84\xAA", 3U) == 0) {
            out[len++] = 'k';
            p += 2;
        } else {
            out[len++] = g_folds && *p == '\x89' && p > path && p[-1] == '\xC3' ? '\xA9' : *p;
        }
    }
    out[len] = '\0';
    return out;
}

int
test_path_exists_nofollow(const char* path) {
    char at[2 * DSD_TEST_PATH_MAX];
    return dsd_path_exists_nofollow(folded(path, at, sizeof at));
}

FILE*
test_fopen_private(const char* path, const char* mode) {
    char at[2 * DSD_TEST_PATH_MAX];
    if (g_no_opens != 0) {
        errno = g_no_opens;
        return NULL;
    }
    return dsd_fopen_private(folded(path, at, sizeof at), mode);
}

static dsd_app_import_names*
names_now(void) {
    dsd_app_import_names* names = NULL;
    assert(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_READ && names != NULL);
    return names;
}

/* What follows the folder of the imports in @p path. */
static const char*
name_in(const char* path) {
    const char* const root = here("imports/");
    const char* leaf = strrchr(path, root[strlen(root) - 1U]);
    assert(leaf != NULL && strlen(path) < DSD_APP_IMPORT_PATH_MAX);
    return leaf + 1;
}

/* The name that is given for @p wanted, good until the next call. */
static const char*
file_name(dsd_app_import_names* names, const char* wanted, int file_first) {
    static char path[DSD_APP_IMPORT_PATH_MAX];
    assert(dsd_app_import_names_file(names, wanted, file_first, path) == 0);
    return name_in(path);
}

static int
gives(dsd_app_import_names* names, const char* wanted, const char* name) {
    const char* given = file_name(names, wanted, 0);
    if (strcmp(given, name) != 0) {
        DSD_FPRINTF(stderr, "%s became %s, not %s\n", wanted, given, name);
        return 0;
    }
    return 1;
}

int
case_names_free(void) {
    share();
    put_import("imports/record.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/own.csv", "1\n", NULL);
    put_import("imports/broken.csv", NULL, "kind = newer\n");
    make_folder(here("imports/folder.csv"));
    make_folder(here("imports/folder2.csv.rr"));
    dsd_app_import_names* names = names_now();
    assert(gives(names, "new.csv", "new.csv") && gives(names, "new.csv", "new (2).csv")
           && gives(names, "NEW.CSV", "NEW (3).CSV"));
    assert(gives(names, "record.csv", "record (2).csv") && gives(names, "own.csv", "own (2).csv"));
    assert(gives(names, "broken.csv", "broken (2).csv") && gives(names, "folder.csv", "folder (2).csv")
           && gives(names, "folder2.csv", "folder2 (2).csv"));
    assert(gives(names, "a.b.csv", "a.b.csv") && gives(names, "a.b.csv", "a.b (2).csv"));
    assert(gives(names, "no ending", "no ending") && gives(names, "no ending", "no ending (2)"));
    assert(gives(names, "x", "x"));
    /* Named by a system, its file there or not; one elsewhere, or in a folder below, takes nothing here. */
    assert(dsd_app_import_names_add(names, here("imports/named.csv")) == 0);
    assert(dsd_app_import_names_add(names, here("imports/half (2) chan.csv")) == 0);
    assert(dsd_app_import_names_add(names, beside("elsewhere.csv")) == 0);
    assert(dsd_app_import_names_add(names, here("imports/sub/deep.csv")) == 0);
    assert(dsd_app_import_names_add(names, "") == 0);
    assert(gives(names, "Named.csv", "Named (2).csv") && gives(names, "elsewhere.csv", "elsewhere.csv")
           && gives(names, "deep.csv", "deep.csv") && gives(names, "half (2) chan.csv", "half (2) chan (2).csv"));
    /* What came since the names were read. */
    put_import("imports/late.csv", "1\n", NULL);
    put_import("imports/late2.csv", "1\n", RECORD_SYSTEM);
    assert(gives(names, "late.csv", "late (2).csv") && gives(names, "late2.csv", "late2 (2).csv"));
    dsd_app_import_names_free(names);
    dsd_app_import_names_free(NULL);

    names = names_now();
    assert(gives(names, "new.csv", "new.csv")); /* nothing was reserved */
    dsd_app_import_names_free(names);
    return 0;
}

int
case_names_pairs(void) {
    static const char* const k_taken[] = {"imports/A group.csv", "imports/A (2) chan.csv", "imports/A (4) chan.csv"};
    char group[DSD_APP_IMPORT_PATH_MAX];
    char chan[DSD_APP_IMPORT_PATH_MAX];
    share();
    put_import(k_taken[0], "1\n", RECORD_SYSTEM);
    put_import(k_taken[1], "1\n", NULL);
    dsd_app_import_names* names = names_now();
    assert(dsd_app_import_names_add(names, here(k_taken[2])) == 0);
    static const char* const k_given[] = {"A (3)", "A (5)", "A (6)"};
    for (size_t i = 0; i < sizeof k_given / sizeof k_given[0]; i++) {
        char name[64];
        assert(dsd_app_import_names_pair(names, "A", group, chan) == 0);
        DSD_SNPRINTF(name, sizeof name, "%s group.csv", k_given[i]);
        assert(strcmp(name_in(group), name) == 0);
        DSD_SNPRINTF(name, sizeof name, "%s chan.csv", k_given[i]);
        assert(strcmp(name_in(chan), name) == 0);
    }
    dsd_app_import_names_free(names);
    return 0;
}

/* The record of an import whose file is gone takes no name, but for a file that comes before its record. */
int
case_names_left_records(void) {
    share();
    put_import("imports/bundled.csv", NULL, RECORD_OWN "bundle = b1\n");
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    dsd_app_import_names* names = names_now(); /* takes what is left away, if it can */
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    assert(strcmp(file_name(names, "gone.csv", 1), "gone (2).csv") == 0);
    char path[DSD_APP_IMPORT_PATH_MAX];
    assert(dsd_app_import_names_file(names, "gone.csv", 0, path) == 0 && strcmp(name_in(path), "gone.csv") == 0);
    /* Not this one: its bundle is there, and the new import would have to be of it. */
    assert(gives(names, "bundled.csv", "bundled (2).csv"));

    /* The new import takes the place of the record, which never describes its file. */
    dsd_app_import_entry entry;
    dsd_import_record record = record_from(RECORD_OWN);
    assert(dsd_app_import_read(path, &entry) == DSD_APP_IMPORT_FILE_GONE);
    assert(put_alone(path, &entry, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_read(path, &entry) == DSD_APP_IMPORT_VALID && entry.record.rr.sid == 0);
    dsd_app_import_names_free(names);

    put_import("imports/gone2.csv", NULL, RECORD_SYSTEM);
    names = names_now();
    assert(!is_there(here("imports/gone2.csv.rr")));
    assert(strcmp(file_name(names, "gone2.csv", 1), "gone2.csv") == 0);
    dsd_app_import_names_free(names);
    return 0;
}

/* Fills @p out with @p letter up to @p len bytes, or one letter less. */
static void
fill_with(const char* letter, size_t len, char* out, size_t size) {
    const size_t n = strlen(letter);
    size_t at = 0;
    while (at + n <= len) {
        assert(at + n < size);
        DSD_MEMCPY(out + at, letter, n);
        at += n;
    }
    out[at] = '\0';
}

/* The longest names, in letters of one to four bytes, can be put in, listed and taken away. */
int
case_names_limits(void) {
    static const char* const k_letters[] = {"a", "\xC3\xAB", "\xE5\x8C\x97", "\xF0\x9F\x93\xBB"};
    const dsd_import_record record = record_from(RECORD_OWN);
    char wanted[512];
    share();
    for (size_t i = 0; i < sizeof k_letters / sizeof k_letters[0]; i++) {
        const size_t n = strlen(k_letters[i]);
        dsd_app_import_names* names = names_now();
        fill_with(k_letters[i], 300, wanted, sizeof wanted - 4U);
        const size_t len = strlen(wanted);
        DSD_SNPRINTF(wanted + len, sizeof wanted - len, ".csv");
        for (int number = 1; number <= 11; number++) {
            char path[DSD_APP_IMPORT_PATH_MAX];
            char tail[16];
            DSD_SNPRINTF(tail, sizeof tail, number > 1 ? " (%d).csv" : ".csv", number);
            assert(dsd_app_import_names_file(names, wanted, 0, path) == 0);
            const char* name = name_in(path);
            const size_t stem = strlen(name) - strlen(tail);
            assert(strcmp(name + stem, tail) == 0 && strncmp(name, wanted, stem) == 0 && stem % n == 0U);
            assert(strlen(name) <= DSD_APP_IMPORT_NAME_MAX && strlen(name) + n > DSD_APP_IMPORT_NAME_MAX);
            assert(put_alone(path, NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
            dsd_app_import_entry entry;
            assert(dsd_app_import_read(path, &entry) == DSD_APP_IMPORT_VALID);
        }
        dsd_app_import_names_free(names);
        dsd_app_import_list list = listed();
        assert(list.count == 11U && list.gone == 0U);
        dsd_app_import_change* change = dsd_app_import_change_new();
        assert(change != NULL);
        for (size_t k = 0; k < list.count; k++) {
            assert(dsd_app_import_take_away_entry(change, &list.entries[k]) == DSD_APP_IMPORT_CHANGE_DONE);
        }
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        dsd_app_import_change_free(change);
        dsd_app_import_list_free(&list);
    }
    /* One of 237 bytes stays whole, and makes room only for a number. A pair has room for both of its endings. */
    dsd_app_import_names* names = names_now();
    fill_with("b", 233, wanted, sizeof wanted);
    DSD_SNPRINTF(wanted + 233, sizeof wanted - 233, ".csv");
    assert(gives(names, wanted, wanted) && strlen(file_name(names, wanted, 0)) == DSD_APP_IMPORT_NAME_MAX);
    char group[DSD_APP_IMPORT_PATH_MAX];
    char chan[DSD_APP_IMPORT_PATH_MAX];
    assert(dsd_app_import_names_pair(names, wanted, group, chan) == 0);
    assert(strlen(name_in(group)) == DSD_APP_IMPORT_NAME_MAX && strlen(name_in(chan)) == DSD_APP_IMPORT_NAME_MAX - 1U);
    /* A cut leaves no blank or dot at the end. */
    fill_with("c", 200, wanted, sizeof wanted);
    fill_with(" .", 60, wanted + 200, sizeof wanted - 200);
    DSD_SNPRINTF(wanted + 260, sizeof wanted - 260, "%s", "ddddddddddddddddddddddddddddddddddddddddddd");
    assert(strlen(file_name(names, wanted, 0)) == 200U);
    /* What it is cut to can be a device's name. The number after it helps. */
    DSD_SNPRINTF(wanted, sizeof wanted, "CON%235sx.csv", "");
    assert(gives(names, wanted, "CON (2).csv"));
    /* The ending is that of the whole wish: 32 bytes and its dot, or one more, which is none. */
    char most[1300];
    fill_with("e", 1100, most, sizeof most);
    DSD_SNPRINTF(most + 1100, sizeof most - 1100, ".csv");
    const char* name = file_name(names, most, 0);
    assert(strlen(name) == DSD_APP_IMPORT_NAME_MAX && strcmp(name + strlen(name) - 5U, "e.csv") == 0);
    assert(gives(names, "f.12345678901234567890123456789012", "f.12345678901234567890123456789012")
           && gives(names, "f.12345678901234567890123456789012", "f (2).12345678901234567890123456789012")
           && gives(names, "g.123456789012345678901234567890123", "g.123456789012345678901234567890123")
           && gives(names, "g.123456789012345678901234567890123", "g.123456789012345678901234567890123 (2)"));
    dsd_app_import_names_free(names);
    return 0;
}

int
case_names_cleaned(void) {
    static const char* const k_names[][2] = {
        {"a/b\\c:d*e?f\"g<h>i|j.csv", "a_b_c_d_e_f_g_h_i_j.csv"},
        {"$HOME.csv", "_HOME.csv"},
        {"tab\there\n\x7F.csv", "tab_here__.csv"},
        {"bad\xFF\xC3.csv", "bad__.csv"},
        {".hidden.csv", "_hidden.csv"},
        {"..", "import"},
        {".", "import (2)"},
        {"", "import (3)"},
        {"   ", "import (4)"},
        {".csv", "_csv"},
        {"  list.csv . ", "list.csv"},
        {"~.csv", "~.csv"},
        {"CON", "_CON"},
        {"con.csv", "_con.csv"},
        {"Nul .tar.csv", "_Nul .tar.csv"},
        {"com1.csv", "_com1.csv"},
        {"LPT\xC2\xB2.csv", "_LPT\xC2\xB2.csv"},
        {"console.csv", "console.csv"},
        {"COM10.csv", "COM10.csv"},
        {"com.csv", "com.csv"},
        {"record.rr", "record.rr.csv"},
        {"record.RR", "record.RR (2).csv"},
        {"rr", "rr"},
        {"~", "_~"},
        {" ~ ", "_~ (2)"},
        {"bundles", "bundles (2)"},
        {"Bundles", "Bundles (3)"},
        {"a.this ending is far too long for one, it is a sentence",
         "a.this ending is far too long for one, it is a sentence"},
    };
    share();
    dsd_app_import_names* names = names_now();
    const dsd_import_record record = record_from(RECORD_OWN);
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        assert(gives(names, k_names[i][0], k_names[i][1]));
        dsd_app_import_entry entry;
        char name[128];
        DSD_SNPRINTF(name, sizeof name, "imports/%s", k_names[i][1]);
        assert(put_alone(here(name), NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_read(here(name), &entry) == DSD_APP_IMPORT_VALID);
    }
    dsd_app_import_list list = listed();
    assert(list.count == sizeof k_names / sizeof k_names[0]);
    dsd_app_import_list_free(&list);
    char group[DSD_APP_IMPORT_PATH_MAX];
    char chan[DSD_APP_IMPORT_PATH_MAX];
    assert(dsd_app_import_names_pair(names, "Site 1/2: \"North\".", group, chan) == 0);
    assert(strcmp(name_in(group), "Site 1_2_ _North_ group.csv") == 0);
    dsd_app_import_names_free(names);
    return 0;
}

/* Whether the file system takes @p a and @p b for one name. */
static int
is_one_name(const char* a, const char* b) {
    char first[64];
    char second[64];
    DSD_SNPRINTF(first, sizeof first, "imports/sub/%s", a);
    DSD_SNPRINTF(second, sizeof second, "imports/sub/%s", b);
    put_file(here(first), "");
    const int one = is_there(here(second));
    assert(dsd_remove_file(here(first)) == 0);
    return one;
}

/* Two names with letters that this file system takes for the same are one, whether or not one has a file yet. */
int
case_names_letters(void) {
    static const char* const k_pairs[][2] = {
        {"\xC3\x89t\xC3\xA9.csv", "\xC3\xA9t\xC3\xA9.csv"}, /* É and é */
        {"Caf\xC3\xA9.csv", "Cafe\xCC\x81.csv"},            /* é as one letter, and with an accent of its own */
        {"\xD0\x96.csv", "\xD0\xB6.csv"},                   /* Ж and ж */
        {"\xE5\x8C\x97.csv", "\xE4\xBA\xAC.csv"},           /* two that are never one */
    };
    share();
    for (size_t i = 0; i < sizeof k_pairs / sizeof k_pairs[0]; i++) {
        const int one = is_one_name(k_pairs[i][0], k_pairs[i][1]);
        for (int named = 0; named < 2; named++) {
            char path[64];
            dsd_app_import_names* names = names_now();
            DSD_SNPRINTF(path, sizeof path, "imports/%s", k_pairs[i][0]);
            assert(named ? dsd_app_import_names_add(names, here(path)) == 0
                         : strcmp(file_name(names, k_pairs[i][0], 0), k_pairs[i][0]) == 0);
            assert((strcmp(file_name(names, k_pairs[i][1], 0), k_pairs[i][1]) == 0) == !one);
            assert(strcmp(file_name(names, k_pairs[i][0], 0), k_pairs[i][0]) != 0);
            dsd_app_import_names_free(names);
        }
    }
    assert(!is_there(here("imports/.staging")) || dsd_rmdir(here("imports/.staging")) == 0); /* empty */
    return 0;
}

int
case_names_all_taken(void) {
    char path[DSD_APP_IMPORT_PATH_MAX];
    share();
    dsd_app_import_names* names = names_now();
    assert(dsd_app_import_names_add(names, here("imports/a.csv")) == 0);
    for (int number = 2; number <= 9998; number++) {
        char name[64];
        DSD_SNPRINTF(name, sizeof name, "imports/a (%d).csv", number);
        assert(dsd_app_import_names_add(names, here(name)) == 0);
    }
    assert(gives(names, "a.csv", "a (9999).csv"));
    assert(dsd_app_import_names_file(names, "a.csv", 0, path) == -1);
    assert(gives(names, "b.csv", "b.csv"));
    dsd_app_import_names_free(names);
    return 0;
}

/* Another program that was faster is met by the change, and the next number is free then. */
int
case_names_refused(void) {
    const dsd_import_record record = record_from(RECORD_OWN);
    char path[DSD_APP_IMPORT_PATH_MAX];
    share();
    dsd_app_import_names* names = names_now();
    assert(dsd_app_import_names_file(names, "a.csv", 0, path) == 0);
    dsd_app_import_names_free(names);
    put_import("imports/a.csv", "faster\n", RECORD_SYSTEM);
    assert(put_alone(path, NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    names = names_now();
    assert(dsd_app_import_names_file(names, "a.csv", 0, path) == 0 && strcmp(name_in(path), "a (2).csv") == 0);
    dsd_app_import_names_free(names);
    assert(put_alone(path, NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(file_is(here("imports/a.csv"), "faster\n"));
    return 0;
}

/* A system names its file as a function that opens one for the user takes it, which fills in what a "$" stands for. */
int
case_names_opened(void) {
    share();
    assert(dsd_test_setenv("DSD_NEO_TEST_IMPORT", "Metro", 1) == 0);
    dsd_app_import_names* names = names_now();
    /* Named from the config folder, whose own name is not to be expanded. */
    char before[DSD_TEST_PATH_MAX];
    assert(dsd_test_getcwd(before, sizeof before) != NULL && dsd_test_chdir(here("imports")) == 0);
    assert(dsd_app_import_names_add(names, "$DSD_NEO_TEST_IMPORT group.csv") == 0);
    assert(dsd_test_chdir(before) == 0);
    assert(gives(names, "Metro group.csv", "Metro group (2).csv"));
    dsd_app_import_names_free(names);
    assert(dsd_test_unsetenv("DSD_NEO_TEST_IMPORT") == 0);
    return 0;
}

/* Every name without a file is in the folder where the file system compares them, and is asked for as a file and as a
   record. */
int
case_names_one_folder(void) {
    share();
    g_folds = 1;
    dsd_app_import_names* names = names_now();
    assert(dsd_app_import_names_add(names, here("imports/K.csv")) == 0);
    assert(gives(names, "\xE2\x84\xAA.csv", "\xE2\x84\xAA (2).csv"));
    assert(dsd_app_import_names_add(names, here("imports/\xC3\x89t\xC3\xA9.csv.rr")) == 0);
    assert(gives(names, "\xC3\xA9t\xC3\xA9.csv", "\xC3\xA9t\xC3\xA9 (2).csv"));
    g_folds = 0;
    dsd_app_import_names_free(names);
    return 0;
}

/* Without that folder, or a file in it, no name is given: it could be one that a saved system has. */
int
case_names_no_folder(void) {
    char path[DSD_APP_IMPORT_PATH_MAX];
    struct dsd_test_process* second = start_lock("shared");
    share();
    dsd_app_import_names* names = names_now();
    /* A name that no file can have here is nobody's. */
    g_no_opens = ENAMETOOLONG;
    assert(dsd_app_import_names_add(names, here("imports/long.csv")) == 0);
    g_no_opens = EACCES;
    assert(dsd_app_import_names_add(names, here("imports/a.csv")) == -1);
    g_no_opens = 0;
    assert(dsd_app_import_names_file(names, "b.csv", 0, path) == -1);
    dsd_app_import_names_free(names);

    lose_slot();
    go_on();
    assert(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_BUSY && names == NULL);
    let_go(second);
    names = names_now(); /* takes a slot */
    assert(gives(names, "a.csv", "a.csv"));
    dsd_app_import_names_free(names);

    assert(dsd_rmdir(here("imports/.staging")) == 0);
    put_file(here("imports/.staging"), "");
    assert(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_FAILED && names == NULL);
    assert(dsd_remove_file(here("imports/.staging")) == 0);
    return 0;
}
