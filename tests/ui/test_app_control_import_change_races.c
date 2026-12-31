// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * APP_CONTROL_IMPORT_CHANGE_* about what a change may touch, and about somebody who changes something at the worst
 * moment: while another import is moved, while a failure is undone, between the look of the user and the commit.
 */

#include <assert.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "file_system_probe.h"
#include "import_change_checks.h"
#include "second_process.h"

enum { path_size = 1200 };

/* ---- something that happens at a step ---- */

/* What is done once, right before the step @c at whose second path ends in @c to. Kept here: the hook outlives its
   caller. */
static struct {
    dsd_app_import_step at;
    char to[64];
    char path[path_size]; /* the file that is written then, */
    const char* text;     /* with this in it; NULL: it is removed */
    int fails;            /* and the step fails */
    int seen;             /* how often it came */
    int blinds;           /* and nobody can look at the path from then on */
    int links;            /* the path is a folder, and becomes a link to "elsewhere" */
    char forbidden[64];   /* a move to a path that ends in this one ends the test */
} g_moment;

/* Remove the link @p path to a folder. */
static void
managed_link_remove(const char* path) {
    assert(dsd_remove_file(path) == 0 || dsd_rmdir(path) == 0);
}

static int
ends_in(const char* path, const char* end) {
    const size_t len = strlen(path);
    const size_t n = strlen(end);
    return n > 0U && len >= n && strcmp(path + len - n, end) == 0;
}

static dsd_app_import_fate
at_moment(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    assert(step != DSD_APP_IMPORT_STEP_MOVE || !ends_in(to, g_moment.forbidden));
    if (step != g_moment.at || !ends_in(to, g_moment.to) || g_moment.seen++ > 0) {
        return DSD_APP_IMPORT_STEP_GO;
    }
    if (g_moment.links) {
        assert(dsd_rmdir(g_moment.path) == 0 && dsd_test_make_link(beside("elsewhere"), g_moment.path, 1));
    } else if (g_moment.path[0] != '\0') {
        /* Another file, not the same one written to: that is what most editors do. */
        assert(dsd_remove_file(g_moment.path) == 0 || !is_there(g_moment.path));
        if (g_moment.text != NULL) {
            put_file(g_moment.path, g_moment.text);
        }
    }
    if (g_moment.blinds) {
        fail_looks(0, g_moment.path);
    }
    errno = EIO;
    return g_moment.fails ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
}

/* Have @p text written to @p path right before the move to what ends in @p to, which @p fails. */
static void
at_move_to(const char* to, const char* path, const char* text, int fails) {
    DSD_MEMSET(&g_moment, 0, sizeof g_moment);
    g_moment.at = DSD_APP_IMPORT_STEP_MOVE;
    g_moment.text = text;
    g_moment.fails = fails;
    DSD_SNPRINTF(g_moment.to, sizeof g_moment.to, "%s", to);
    DSD_SNPRINTF(g_moment.path, sizeof g_moment.path, "%s", path);
    dsd_app_import_change_steps_for_test(at_moment);
}

static void
no_moment(void) {
    assert(g_moment.seen > 0);
    DSD_MEMSET(&g_moment, 0, sizeof g_moment);
    dsd_app_import_change_steps_for_test(NULL);
}

/* Commit @p change, whose last import is "imports/next.csv" and fails, and end it. What it says, and that it names the
   folder that is kept whenever something is not as it was, in @p left. */
static void
fail_and_end(dsd_app_import_change* change, dsd_app_import_left* left) {
    const dsd_app_import_outcome outcome = dsd_app_import_commit(change, left);
    assert(outcome == DSD_APP_IMPORT_CHANGE_FAILED || outcome == DSD_APP_IMPORT_CHANGE_TAKEN
           || outcome == DSD_APP_IMPORT_CHANGE_CHANGED);
    dsd_app_import_change_steps_for_test(NULL);
    fail_looks(0, "");
    fail_folder_looks(0);
    dsd_app_import_change_free(change);
    assert(import_is(here("imports/next.csv"), NULL, NULL));
    assert((left->count > 0U) == (left->path[0] != '\0') && changes_left() == (left->count > 0U));
    if (left->count > 0U) {
        char keep[path_size];
        DSD_SNPRINTF(keep, sizeof keep, "%s/" DSD_MANAGED_STAGING_KEEP, left->kept);
        assert(is_there(keep));
    }
}

/* Whether @p name in the folder that is kept is @p text. Then that folder is removed. */
static int
kept_is(const dsd_app_import_left* left, const char* name, const char* text) {
    char path[path_size];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", left->kept, name);
    const int is = file_is(path, text);
    assert(dsd_remove_tree(here("imports/.staging")) == 0);
    return is;
}

static void
put_next(dsd_app_import_change* change) {
    const dsd_app_import_seen none = nothing_seen();
    assert(put_in(change, here("imports/next.csv"), &none, "next\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
}

/* ---- where ---- */

static const char*
bundle_named(const char* name) {
    char below[256];
    DSD_SNPRINTF(below, sizeof below, "imports/%s", name);
    return here(below);
}

/* A bundle is a folder in imports/bundles, or one in such a one, and nothing else is taken for one. */
int
case_bundle_places(void) {
    static const char* const k_refused[] = {
        "sub/unrelated", "sub",           "bundles",     "bundles/b1/r1/deeper", "bundles/b1.rr", "a.csv",
        "bundles/.b",    "bundles/.b/r1", "bundles/b 1", "bundles/b1/r\xC3\xA4", "bundles/b1.",   "bundles/b1/.r"};
    char path[path_size]; /* too many paths are asked for below for here()'s to last */
    const dsd_app_import_seen none = nothing_seen();
    DSD_SNPRINTF(path, sizeof path, "%s", here("imports/a.csv"));
    share();
    make_folder(here("imports/sub/unrelated"));
    put_file(here("imports/sub/unrelated/mine.txt"), "mine\n");
    for (size_t i = 0; i < sizeof k_refused / sizeof k_refused[0]; i++) {
        dsd_app_import_change* change = begun();
        assert(put_in(change, here("imports/new.csv"), &none, "x", RECORD_OWN, bundle_named(k_refused[i]))
               == DSD_APP_IMPORT_CHANGE_FAILED);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED);
        put_import(path, "old\n", RECORD_OWN);
        dsd_app_import_seen seen = seen_at(path);
        (void)dsd_path_object(bundle_named(k_refused[i]), &seen.bundle);
        change = begun();
        assert(dsd_app_import_take_away(change, path, &seen, bundle_named(k_refused[i]))
               == DSD_APP_IMPORT_CHANGE_FAILED);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "old\n", RECORD_OWN));
        clear_import(path);
    }
    assert(file_is(here("imports/sub/unrelated/mine.txt"), "mine\n"));
    /* Two names that only some file systems take for one. */
    dsd_app_import_change* mixed = begun();
    assert(put_in(mixed, here("imports/bundles/B1/main.csv"), &none, "x", RECORD_OWN, here("imports/bundles/b1"))
           == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(finish(mixed) == DSD_APP_IMPORT_CHANGE_FAILED);
    /* The folder of the revisions goes with its last import, and none is made for a revision. */
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &none, "x", RECORD_OWN, here("imports/bundles/b7/r2")) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(!is_there(here("imports/bundles/b7")));
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, NULL, NULL));
    assert(!is_there(here("imports/bundles/b7")) && dsd_remove_tree(here("imports/sub/unrelated")) == 0);
    return 0;
}

/* Two imports of one change that touch one another's places. */
int
case_overlaps(void) {
    static const struct {
        const char* first;
        const char* first_bundle;
        const char* second;
        const char* second_bundle;
        int fits;
    } k_pairs[] = {
        {"imports/a.csv", NULL, "imports/A.csv", NULL, 0},
        {"imports/a.csv", NULL, "imports/a.csv/b", NULL, 0},
        {"imports/bundles/b1/extra.csv", NULL, "imports/bundles/b1/main.csv", "imports/bundles/b1", 0},
        {"imports/bundles/b1/main.csv", "imports/bundles/b1", "imports/bundles/B1/extra.csv", NULL, 0},
        {"imports/a.csv", "imports/bundles/b1", "imports/b.csv", "imports/bundles/b1", 0},
        {"imports/a.csv", "imports/bundles/b1", "imports/b.csv", "imports/bundles/b1/r2", 0},
        {"imports/a.csv", "imports/bundles/b1/r1", "imports/b.csv", "imports/bundles/b1/r2", 1},
        {"imports/a.csv", "imports/bundles/b1", "imports/b.csv", "imports/bundles/b10", 1},
        {"imports/bundles/b1/r1/x.csv", "imports/bundles/b1", "imports/b.csv", NULL, 0},
    };

    const dsd_app_import_seen none = nothing_seen();
    share();
    for (size_t i = 0; i < sizeof k_pairs / sizeof k_pairs[0]; i++) {
        dsd_app_import_change* change = begun();
        const char* first_bundle = k_pairs[i].first_bundle != NULL ? here(k_pairs[i].first_bundle) : NULL;
        const char* second_bundle = k_pairs[i].second_bundle != NULL ? here(k_pairs[i].second_bundle) : NULL;
        dsd_app_import_outcome outcome = put_in(change, here(k_pairs[i].first), &none, "1", RECORD_OWN, first_bundle);
        if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
            outcome = put_in(change, here(k_pairs[i].second), &none, "2", RECORD_OWN, second_bundle);
        }
        assert(outcome == (k_pairs[i].fits ? DSD_APP_IMPORT_CHANGE_DONE : DSD_APP_IMPORT_CHANGE_FAILED));
        dsd_app_import_change_free(change);
    }
    assert(import_is(here("imports/a.csv"), NULL, NULL) && import_is(here("imports/b.csv"), NULL, NULL));
    return 0;
}

#ifndef _WIN32
/* The folder of the first import is moved away, and a link to another folder is there, when the last one is reached. */
static dsd_app_import_fate
folder_becomes_link(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    if (step != DSD_APP_IMPORT_STEP_MOVE || !ends_in(to, "next.csv")) {
        return DSD_APP_IMPORT_STEP_GO;
    }
    assert(rename(here("imports/sub"), here("imports/moved")) == 0);
    assert(dsd_test_make_link(beside("elsewhere"), here("imports/sub"), 1));
    errno = EACCES;
    return DSD_APP_IMPORT_STEP_FAIL;
}

/* Nothing is put back through it, and nothing is taken for certain. */
static void
folder_moved_away(void) {
    const char* path = here("imports/sub/a.csv");
    dsd_app_import_left left;
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    put_next(change);
    dsd_app_import_change_steps_for_test(folder_becomes_link);
    assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
    dsd_app_import_change_free(change);
    dsd_app_import_change_steps_for_test(NULL);
    assert(!is_there(beside("elsewhere/a.csv")) && !is_there(beside("elsewhere/a.csv.rr")));
    assert(left.count == 2U && left.untold && kept_is(&left, "0.old", "old\n"));
    managed_link_remove(here("imports/sub"));
    clear_import(here("imports/moved/a.csv"));
    assert(dsd_remove_tree(here("imports/moved")) == 0);
    make_folder(here("imports/sub"));
}
#endif

/* A way to the imports through a link outside: what counts is the place it led to when it was given. */
int
case_moved_away(void) {
    char way[path_size];
    char path[path_size];
    const dsd_app_import_seen none = nothing_seen();
    DSD_SNPRINTF(way, sizeof way, "%s", beside("other-name"));
    DSD_SNPRINTF(path, sizeof path, "%s", beside("other-name/a.csv"));
    make_folder(beside("elsewhere"));
    if (!dsd_test_make_link(here("imports/sub"), way, 1)) {
        return dsd_test_not_checked("a link to a folder: there can be none here");
    }
    share();
    dsd_app_import_change* change = begun();
#ifdef _WIN32
    /* A path is taken as it is spelled there: this one is outside from the start. */
    assert(put_in(change, path, &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED);
#else
    assert(put_in(change, path, &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    managed_link_remove(way);
    assert(dsd_test_make_link(beside("elsewhere"), way, 1));
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(here("imports/sub/a.csv"), "x", RECORD_OWN));
    clear_import(here("imports/sub/a.csv"));
    folder_moved_away();
#endif
    managed_link_remove(way);
    assert(!is_there(beside("elsewhere/a.csv")));
    return 0;
}

/* ---- what was seen ---- */

/* The bundle is another one than the user saw, or there is one where none was. */
int
case_bundle_seen(void) {
    const char* path = here("imports/a.csv");
    const char* bundle = here("imports/bundles/b1");
    const char* inside = here("imports/bundles/b1/keys.csv");
    share();
    make_folder(here("imports/bundles"));
    for (int late = 0; late < 2; late++) {
        for (int was_there = 0; was_there < 2; was_there++) {
            put_import(path, "old\n", RECORD_OWN);
            make_folder(here("imports/bundles/b2"));
            if (was_there) {
                make_folder(bundle);
            }
            const dsd_app_import_seen seen = seen_with(path, bundle);
            assert((seen.bundle.kind != 0) == was_there);
            dsd_app_import_change* change = begun();
            if (late) {
                assert(dsd_app_import_take_away(change, path, &seen, bundle) == DSD_APP_IMPORT_CHANGE_DONE);
            }
            /* b2 is there already, so it cannot get the number of the one that goes. */
            assert(!was_there || dsd_rmdir(bundle) == 0);
            assert(dsd_move_to_free(here("imports/bundles/b2"), bundle, DSD_PATH_TYPE_DIR) == 0);
            put_file(inside, "another's\n");
            if (!late) {
                assert(dsd_app_import_take_away(change, path, &seen, bundle) == DSD_APP_IMPORT_CHANGE_DONE);
            }
            assert(finish(change) == DSD_APP_IMPORT_CHANGE_CHANGED);
            assert(import_is(path, "old\n", RECORD_OWN) && file_is(inside, "another's\n"));
            assert(dsd_remove_tree(bundle) == 0);
        }
    }
    clear_import(path);
    return 0;
}

/* The next import's file comes while this one is moved: its record must not go in over it. */
int
case_looked_at_whole(void) {
    const char* second = here("imports/b.csv");
    const dsd_app_import_seen none = nothing_seen();
    share();
    dsd_app_import_change* change = begun();
    assert(put_in(change, here("imports/a.csv"), &none, "a\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, second, &none, "b\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    at_move_to("a.csv", second, "mine\n", 0);
    DSD_SNPRINTF(g_moment.forbidden, sizeof g_moment.forbidden, "b.csv.rr");
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_TAKEN);
    no_moment();
    assert(import_is(here("imports/a.csv"), NULL, NULL) && import_is(second, "mine\n", NULL));

    /* And again before each of its own moves: it is replaced while its record goes in. */
    put_import(second, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(second);
    dsd_app_import_left left;
    change = begun();
    assert(put_in(change, second, &seen, "b\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    at_move_to("b.csv.rr", second, "mine\n", 0);
    fail_and_end(change, &left);
    assert(import_is(second, "mine\n", NULL) && left.count == 2U && kept_is(&left, "0.old", "old\n"));
    clear_import(second);
    return 0;
}

/* A record without a file is taken over, and right after the new record went in somebody puts a file there: the old
   one, from RadioReference, is not put back beside it. */
int
case_newcomer(void) {
    const char* path = here("imports/a.csv");
    dsd_app_import_left left;
    share();
    for (int had = 0; had < 2; had++) {
        put_file(here("imports/a.csv.rr"), RECORD_OLD);
        if (had) {
            put_file(path, "old\n");
        }
        const dsd_app_import_seen seen = seen_at(path);
        dsd_app_import_change* change = begun();
        assert(put_in(change, path, &seen, "new\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        at_move_to("a.csv", path, "somebody's own\n", 1);
        fail_and_end(change, &left);
        assert(import_is(path, "somebody's own\n", NULL) && left.count == 2U);
        assert(!had || kept_is(&left, "0.old", "old\n"));
        assert(had || dsd_remove_tree(here("imports/.staging")) == 0);
        clear_import(path);
    }
    return 0;
}

/* The record that is read is the one that was compared, whatever a '$' in the name could stand for. */
int
case_literal_record(void) {
    const char* path = here("imports/a$DSD_NEO_NOT_SET.csv");
    const char* expanded = here("imports/a.csv");
    share();
    put_import(path, "mine\n", RECORD_OWN);
    put_import(expanded, "old\n", RECORD_OLD);
    dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "mine\n", RECORD_OWN));
    put_import(path, "old\n", RECORD_OLD);
    put_import(expanded, "mine\n", RECORD_OWN);
    seen = seen_at(path);
    change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(path, "new\n", RECORD_NEW));
    clear_import(path);
    clear_import(expanded);
    return 0;
}

/* ---- an import that lies in its new bundle ---- */

/* Somebody replaces it, or its record, before a failure is undone: the bundle stays, and all of it is said. One in which
   something is only gone is taken back. */
int
case_whole_touched(void) {
    static const struct {
        const char* name;
        const char* text;
    } k_ways[] = {{"imports/bundles/b1/main.csv", "mine\n"},
                  {"imports/bundles/b1/main.csv.rr", "sid = 0\nname = mine\n"},
                  {"imports/bundles/b1/main.csv", NULL},
                  {"imports/bundles/b1/main.csv.rr", NULL}};

    const char* bundle = here("imports/bundles/b1");
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    share();
    for (size_t i = 0; i < sizeof k_ways / sizeof k_ways[0]; i++) {
        dsd_app_import_change* change = begun();
        assert(put_in(change, here("imports/bundles/b1/main.csv"), &none, "main\n", RECORD_OWN, bundle)
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(put_in(change, here("imports/next.csv"), &none, "next\n", RECORD_OWN, NULL)
               == DSD_APP_IMPORT_CHANGE_DONE);
        at_move_to("next.csv", here(k_ways[i].name), k_ways[i].text, 1);
        fail_and_end(change, &left);
        if (k_ways[i].text == NULL) {
            assert(left.count == 0U && !is_there(bundle));
            continue;
        }
        assert(left.count == 3U && is_there(bundle) && is_there(here("imports/bundles/b1/main.csv.rr")));
        assert(file_is(here(k_ways[i].name), k_ways[i].text));
        assert(dsd_remove_tree(here("imports/.staging")) == 0 && dsd_remove_tree(bundle) == 0);
    }
    return 0;
}

/* What is in it goes from the staging folder before the commit. */
int
case_whole_staged(void) {
    static const char* const k_names[] = {"main.csv", "main.csv.rr"};
    const char* bundle = here("imports/bundles/b1");
    const dsd_app_import_seen none = nothing_seen();
    share();
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        char built[path_size];
        dsd_app_import_change* change = begun();
        assert(put_in(change, here("imports/bundles/b1/main.csv"), &none, "main\n", RECORD_OWN, bundle)
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_bundle_dir(change, built, sizeof built - 16U) == 0);
        DSD_SNPRINTF(built + strlen(built), 16U, "/%s", k_names[i]);
        assert(dsd_remove_file(built) == 0);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && !is_there(bundle));
    }
    return 0;
}

/* Each file and folder of a bundle is synced before it goes in, and one that cannot be is a failure. */
int
case_bundle_synced(void) {
    const char* bundle = here("imports/bundles/b1");
    const dsd_app_import_seen none = nothing_seen();
    dsd_test_process* holder = start_waiting("hold-lock", "");
    share();
    for (int fails = 0; fails < 2; fails++) {
        char built[path_size];
        char inner[path_size + 16];
        dsd_app_import_change* change = begun();
        assert(put_in(change, here("imports/bundles/b1/main.csv"), &none, "main\n", RECORD_OWN, bundle)
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_bundle_dir(change, built, sizeof built) == 0);
        DSD_SNPRINTF(inner, sizeof inner, "%s/r1", built);
        make_folder(inner);
        DSD_SNPRINTF(inner, sizeof inner, "%s/r1/keys.csv", built);
        put_file(inner, "keys\n");
        (void)syncs_since(0);
        if (fails) {
            /* Whichever is the first: a file in it, its folder being the last. */
            (void)syncs_since(1);
            const int failed = dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_FAILED;
            (void)syncs_since(0);
            assert(failed && !is_there(bundle));
        } else {
            assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
            /* Three files, the one that would keep the change's folder, two folders, and the folders of the bundle and of
               the bundles. */
            assert(syncs_since(0) == 8 && file_is(here("imports/bundles/b1/r1/keys.csv"), "keys\n"));
            assert(dsd_remove_tree(bundle) == 0);
        }
        dsd_app_import_change_free(change);
        assert(changes_left() == 0);
    }
    /* Another program holds the lock. A change that was made ready is not synced again for the commit; one that was not is,
       each time, and so is one that was refused since: somebody can have written into the bundle. */
    go_on();
    for (int prepared = 0; prepared < 2; prepared++) {
        char built[path_size];
        char inner[path_size + 16];
        dsd_app_import_change* change = begun();
        assert(put_in(change, here("imports/bundles/b1/main.csv"), &none, "main\n", RECORD_OWN, bundle)
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_bundle_dir(change, built, sizeof built) == 0);
        DSD_SNPRINTF(inner, sizeof inner, "%s/keys.csv", built);
        put_file(inner, "keys\n");
        assert(!prepared || dsd_app_import_prepare(change) == DSD_APP_IMPORT_CHANGE_DONE);
        (void)syncs_since(0);
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
        assert((syncs_since(0) == 0) == prepared);
        put_file(inner, "other keys\n");
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW && syncs_since(0) >= 4);
        dsd_app_import_change_free(change);
    }
    let_go(holder);
    return 0;
}

/* ---- beside another program ---- */

/* This program's session has the record alone on its lease. */
int
case_records_in_use(void) {
    const char* path = here("imports/a.csv");
    dsd_file_lock* lock = NULL;
    share();
    put_import(path, "old\n", RECORD_OLD);
    dsd_managed_session_begin();
    assert(use_file("imports/a.csv.rr") == 1 && dsd_managed_session_narrow() == 0);
    const dsd_app_import_seen seen = seen_at(path);
    for (int way = 0; way < 2; way++) {
        dsd_app_import_change* change = begun();
        assert((way == 0 ? put_in(change, path, &seen, "new\n", RECORD_NEW, NULL)
                         : dsd_app_import_take_away(change, path, &seen, NULL))
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_managed_lock(0, dsd_time_monotonic_ns() + 1000000000U, &lock) == DSD_MANAGED_OK);
        assert(dsd_app_import_commit_locked(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
        dsd_file_lock_release(lock);
        dsd_app_import_change_free(change);
        assert(import_is(path, "old\n", RECORD_OLD));
    }
    dsd_managed_session_end();
    clear_import(path);
    return 0;
}

int
case_records_in_use_elsewhere(void) {
    const char* path = here("imports/a.csv");
    put_import(path, "old\n", RECORD_OLD);
    dsd_test_process* user = start_waiting("use", "imports/a.csv.rr");
    share();
    go_on();
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
    assert(import_is(path, "old\n", RECORD_OLD));
    let_go(user);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
    clear_import(path);
    return 0;
}

/* The other program adds to the file and lets it go: at the next try the import is another, however it was kept. */
int
case_changed_first(void) {
    const char* path = here("imports/a.csv");
    put_import(path, "old\n", RECORD_OLD);
    dsd_test_process* user = start_waiting("use", "imports/a.csv");
    share();
    go_on();
    dsd_app_import_change* changes[2];
    for (int copies = 0; copies < 2; copies++) {
        const dsd_app_import_seen seen = seen_at(path);
        dsd_app_import_change_copies_for_test(copies);
        changes[copies] = dsd_app_import_change_new();
        assert(changes[copies] != NULL);
        assert(put_in(changes[copies], path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_commit(changes[copies], NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
    }
    put_file(path, "old\nmore\n");
    let_go(user);
    for (int copies = 0; copies < 2; copies++) {
        assert(dsd_app_import_commit(changes[copies], NULL) == DSD_APP_IMPORT_CHANGE_CHANGED);
        dsd_app_import_change_free(changes[copies]);
    }
    assert(import_is(path, "old\nmore\n", RECORD_OLD) && changes_left() == 0);
    clear_import(path);
    return 0;
}

/* Its temporary files are gone, and it cannot be tried again; but if the import is another by then, that is the answer.
   */
int
case_staging_lost(void) {
    const char* path = here("imports/a.csv");
    const char* bundle = here("imports/bundles/b1");
    share();
    for (int edited = 0; edited < 2; edited++) {
        put_import(path, "old\n", RECORD_OLD);
        const dsd_app_import_seen seen = seen_at(path);
        dsd_app_import_change* change = begun();
        assert(put_in(change, path, &seen, "new\n", RECORD_OWN, bundle) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_remove_tree(here("imports/.staging")) == 0);
        if (edited) {
            put_file(path, "edited\n");
        }
        const dsd_app_import_outcome outcome = dsd_app_import_commit(change, NULL);
        assert(outcome == (edited ? DSD_APP_IMPORT_CHANGE_CHANGED : DSD_APP_IMPORT_CHANGE_FAILED));
        assert(import_is(path, edited ? "edited\n" : "old\n", RECORD_OLD) && !is_there(bundle));
        dsd_app_import_change_free(change);
        clear_import(path);
    }
    return 0;
}

/* ---- the rest ---- */

/* The move of a bundle fails, and it is gone from where it was, or nobody can look at the import's file afterwards. */
static dsd_app_import_fate
bundle_untold(dsd_app_import_step step, const char* from, const char* to) {
    if (step == DSD_APP_IMPORT_STEP_MOVE && ends_in(to, "b1")) {
        if (g_moment.path[0] != '\0') {
            fail_looks(0, g_moment.path);
        } else {
            assert(dsd_remove_tree(from) == 0);
        }
        errno = EIO;
        return DSD_APP_IMPORT_STEP_FAIL;
    }
    return DSD_APP_IMPORT_STEP_GO;
}

/* What never came is not said to stay. */
int
case_untold_bundles(void) {
    static const char* const k_paths[] = {"imports/bundles/b1/main.csv", "imports/a.csv"};
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    share();
    for (int flat = 0; flat < 2; flat++) {
        const char* path = here(k_paths[flat]);
        dsd_app_import_change* change = begun();
        assert(put_in(change, path, &none, "new\n", RECORD_OWN, here("imports/bundles/b1"))
               == DSD_APP_IMPORT_CHANGE_DONE);
        DSD_MEMSET(&g_moment, 0, sizeof g_moment);
        DSD_SNPRINTF(g_moment.path, sizeof g_moment.path, "%s", flat ? path : "");
        dsd_app_import_change_steps_for_test(bundle_untold);
        fail_and_end(change, &left);
        assert(!is_there(here("imports/bundles/b1")));
        assert(left.count == (flat ? 1U : 0U) && left.untold == flat && import_is(path, NULL, NULL));
        assert(!is_there(here("imports/.staging")) || dsd_remove_tree(here("imports/.staging")) == 0);
        clear_import(here("imports/a.csv"));
    }
    return 0;
}

/* ---- a failure while a failure is undone ---- */

static dsd_app_import_fate
blind_to_folder(dsd_app_import_step step, const char* from, const char* to) {
    if (step == DSD_APP_IMPORT_STEP_MOVE && ends_in(to, "next.csv")) {
        fail_folder_looks(1);
    }
    return at_moment(step, from, to);
}

/* Somebody replaces the import in its new bundle, and the bundle cannot be looked at for once. */
int
case_bundle_look_fails(void) {
    const char* path = here("imports/bundles/b1/main.csv");
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    share();
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &none, "main\n", RECORD_OWN, here("imports/bundles/b1")) == DSD_APP_IMPORT_CHANGE_DONE);
    put_next(change);
    at_move_to("next.csv", path, "mine\n", 1);
    dsd_app_import_change_steps_for_test(blind_to_folder);
    fail_and_end(change, &left);
    assert(import_is(path, "mine\n", RECORD_OWN) && left.count == 3U);
    assert(dsd_remove_tree(here("imports/.staging")) == 0);
    return 0;
}

/* The old file is removed by somebody after its new record went in: what was kept of it is not thrown away. */
int
case_old_vanished(void) {
    const char* path = here("imports/a.csv");
    dsd_app_import_left left;
    share();
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    at_move_to("a.csv.rr", path, NULL, 0);
    fail_and_end(change, &left);
    assert(import_is(path, "old\n", RECORD_OLD) && left.count == 0U);
    clear_import(path);
    return 0;
}

/* A new revision goes out again, and somebody else's file is where the import was: the bundle keeps its record. */
int
case_revision_undone(void) {
    const char* path = here("imports/bundles/b1/main.csv");
    dsd_app_import_left left;
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    make_folder(here("imports/bundles/b1/r1"));
    put_import(path, "old\n", RECORD_OWN_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_OWN, here("imports/bundles/b1/r2"))
           == DSD_APP_IMPORT_CHANGE_DONE);
    put_next(change);
    at_move_to("next.csv", path, "mine\n", 1);
    fail_and_end(change, &left);
    assert(import_is(path, "mine\n", RECORD_OWN_OLD) && !is_there(here("imports/bundles/b1/r2")));
    assert(left.count == 1U && !left.untold && ends_in(left.path, "main.csv") && kept_is(&left, "0.old", "old\n"));
    return 0;
}

/* While the user's own file is away, its record becomes one from RadioReference, or goes: the file does not come back
   beside that, nor a bundle without one. */
int
case_record_replaced(void) {
    static const char* const k_records[] = {RECORD_OLD, NULL};
    const char* path = here("imports/a.csv");
    const char* bundle = here("imports/bundles/b1");
    dsd_app_import_left left;
    share();
    for (int i = 0; i < 2; i++) {
        put_import(path, "mine\n", RECORD_OWN_OLD);
        make_folder(here("imports/bundles"));
        make_folder(bundle);
        const dsd_app_import_seen seen = seen_with(path, bundle);
        dsd_app_import_change* change = begun();
        assert(dsd_app_import_take_away(change, path, &seen, bundle) == DSD_APP_IMPORT_CHANGE_DONE);
        put_next(change);
        at_move_to("next.csv", here("imports/a.csv.rr"), k_records[i], 1);
        fail_and_end(change, &left);
        assert(import_is(path, NULL, k_records[i]) && !is_there(bundle));
        assert(left.count == 3U && kept_is(&left, "0.old", "mine\n"));
        clear_import(path);
    }

    /* One that was replaced does not come back beside it either. */
    put_import(path, "mine\n", RECORD_OWN_OLD);
    dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "newer\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    put_next(change);
    at_move_to("next.csv", here("imports/a.csv.rr"), RECORD_OLD, 1);
    fail_and_end(change, &left);
    assert(import_is(path, "newer\n", RECORD_OLD) && left.count == 2U && kept_is(&left, "0.old", "mine\n"));
    clear_import(path);

    /* Nothing from RadioReference has a bundle, so none goes with it. */
    put_import(path, "old\n", RECORD_OLD);
    make_folder(bundle);
    seen = seen_with(path, bundle);
    change = begun();
    assert(dsd_app_import_take_away(change, path, &seen, bundle) == DSD_APP_IMPORT_CHANGE_FAILED);
    dsd_app_import_change_free(change);
    assert(import_is(path, "old\n", RECORD_OLD) && is_there(bundle));
    clear_import(path);
    return 0;
}

static dsd_app_import_fate
record_out_untold(dsd_app_import_step step, const char* from, const char* to) {
    if (ends_in(from, "a.csv.rr")) {
        fail_looks(2, "");
        return DSD_APP_IMPORT_STEP_DONE_BUT_FAIL;
    }
    return at_moment(step, from, to);
}

/* The record of what was taken away is taken from somebody else's file, and nobody can tell whether that worked. */
int
case_record_out_untold(void) {
    const char* path = here("imports/a.csv");
    dsd_app_import_left left;
    share();
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(dsd_app_import_take_away(change, path, &seen, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    put_next(change);
    at_move_to("next.csv", path, "mine\n", 1);
    dsd_app_import_change_steps_for_test(record_out_untold);
    fail_and_end(change, &left);
    assert(import_is(path, "mine\n", NULL) && left.count == 2U && kept_is(&left, "0.old", "old\n"));
    clear_import(path);
    return 0;
}

/* Somebody's file comes right before the new one would go in, and then nobody can look at it. */
int
case_newcomer_untold(void) {
    const char* path = here("imports/a.csv");
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    share();
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &none, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    at_move_to("a.csv", path, "mine\n", 0);
    g_moment.blinds = 1;
    fail_and_end(change, &left);
    assert(import_is(path, "mine\n", NULL) && left.count == 1U && left.untold);
    assert(dsd_remove_tree(here("imports/.staging")) == 0);
    clear_import(path);
    return 0;
}

/* What is between the imports and a file is no link, when it is given and until it is moved. */
int
case_links_on_the_way(void) {
    char sub[path_size];
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    DSD_SNPRINTF(sub, sizeof sub, "%s", here("imports/sub"));
    make_folder(beside("elsewhere"));
    assert(dsd_rmdir(sub) == 0);
    if (!dsd_test_make_link(beside("elsewhere"), sub, 1)) {
        make_folder(sub);
        return dsd_test_not_checked("a link to a folder: there can be none here");
    }
    share();
    dsd_app_import_change* change = begun();
    assert(put_in(change, here("imports/sub/a.csv"), &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED);
    for (int late = 0; late < 2; late++) {
        managed_link_remove(sub);
        make_folder(sub);
        change = begun();
        assert(put_in(change, here("imports/first.csv"), &none, "1", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(put_in(change, here("imports/sub/a.csv"), &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        DSD_MEMSET(&g_moment, 0, sizeof g_moment);
        g_moment.at = DSD_APP_IMPORT_STEP_MOVE;
        g_moment.links = 1;
        DSD_SNPRINTF(g_moment.to, sizeof g_moment.to, "first.csv");
        DSD_SNPRINTF(g_moment.path, sizeof g_moment.path, "%s", sub);
        if (late) {
            dsd_app_import_change_steps_for_test(at_moment);
        } else {
            (void)at_moment(DSD_APP_IMPORT_STEP_MOVE, "", "first.csv");
        }
        assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_CHANGED && left.count == 0U);
        no_moment();
        dsd_app_import_change_free(change);
        assert(!is_there(beside("elsewhere/a.csv")) && import_is(here("imports/first.csv"), NULL, NULL));
    }
    managed_link_remove(sub);
    make_folder(sub);
    return 0;
}

int
case_most_imports(void) {
    enum { most = 4096 };

    dsd_app_import_seen seen;
    char name[64];
    share();
    dsd_app_import_change* change = begun();
    for (int i = 0; i <= most; i++) {
        DSD_SNPRINTF(name, sizeof name, "imports/%d.csv.rr", i);
        put_file(here(name), RECORD_OLD);
        DSD_SNPRINTF(name, sizeof name, "imports/%d.csv", i);
        seen = seen_at(here(name));
        assert(dsd_app_import_take_away(change, here(name), &seen, NULL)
               == (i < most ? DSD_APP_IMPORT_CHANGE_DONE : DSD_APP_IMPORT_CHANGE_FAILED));
        clear_import(here(name));
    }
    dsd_app_import_change_free(change);
    return 0;
}
