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
    char forbidden[64];   /* a move to a path that ends in this one ends the test */
} g_moment;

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
    if (g_moment.path[0] != '\0') {
        /* Another file, not the same one written to: that is what most editors do. */
        assert(dsd_remove_file(g_moment.path) == 0 || !is_there(g_moment.path));
        if (g_moment.text != NULL) {
            put_file(g_moment.path, g_moment.text);
        }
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
    static const char* const k_refused[] = {"sub/unrelated", "sub",   "bundles",    "bundles/b1/r1/deeper",
                                            "bundles/b1.rr", "a.csv", "bundles/.b", "bundles/.b/r1"};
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
        /* An old one can have a name that no new one gets. */
        const char* gone = strchr(k_refused[i], '.') != NULL && !ends_in(k_refused[i], ".rr")
                               ? here("imports/sub")
                               : bundle_named(k_refused[i]);
        assert(dsd_app_import_take_away(change, path, &seen, gone) == DSD_APP_IMPORT_CHANGE_FAILED);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "old\n", RECORD_OWN));
        clear_import(path);
    }
    assert(file_is(here("imports/sub/unrelated/mine.txt"), "mine\n"));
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

/* The folder of an import leads elsewhere by the time of the commit. */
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
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && dsd_rmdir(way) == 0);
#else
    assert(put_in(change, path, &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_remove_file(way) == 0 && dsd_test_make_link(beside("elsewhere"), way, 1));
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_CHANGED);
    /* Within the imports it is another place too, which nobody claimed. */
    assert(dsd_remove_file(way) == 0 && dsd_test_make_link(here("imports/sub"), way, 1));
    change = begun();
    assert(put_in(change, path, &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    make_folder(here("imports/bundles"));
    assert(dsd_remove_file(way) == 0 && dsd_test_make_link(here("imports/bundles"), way, 1));
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_CHANGED && !is_there(here("imports/bundles/a.csv")));
    assert(dsd_remove_file(way) == 0);
#endif
    assert(!is_there(beside("elsewhere/a.csv")) && !is_there(here("imports/sub/a.csv")));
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
    assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_CHANGED);
    no_moment();
    dsd_app_import_change_free(change);
    assert(import_is(second, "mine\n", NULL) && left.count == 2U && changes_left() == 0);
    assert(file_is(here("imports/b.csv.bak.1"), "old\n") && file_is(here("imports/b.csv.rr.bak.1"), RECORD_OLD));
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
        DSD_MEMSET(&g_moment, 0, sizeof g_moment);
        at_move_to("a.csv", path, "somebody's own\n", 1);
        assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
        no_moment();
        dsd_app_import_change_free(change);
        assert(import_is(path, "somebody's own\n", NULL) && changes_left() == 0);
        assert(file_is(here("imports/a.csv.rr.bak.1"), RECORD_OLD));
        assert(!had || file_is(here("imports/a.csv.bak.1"), "old\n"));
        assert(left.count == (had ? 2U : 1U));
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

/* Somebody replaces it, or its record, or removes it, before a failure is undone: the bundle stays, and all of it is
   said. */
int
case_whole_touched(void) {
    static const struct {
        const char* name;
        const char* text;
    } k_ways[] = {{"imports/bundles/b1/main.csv", "mine\n"},
                  {"imports/bundles/b1/main.csv.rr", "sid = 0\nname = mine\n"},
                  {"imports/bundles/b1/main.csv", NULL}};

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
        assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
        no_moment();
        dsd_app_import_change_free(change);
        assert(left.count == 3U && is_there(bundle) && is_there(here("imports/bundles/b1/main.csv.rr")));
        assert(k_ways[i].text != NULL ? file_is(here(k_ways[i].name), k_ways[i].text)
                                      : !is_there(here(k_ways[i].name)));
        assert(import_is(here("imports/next.csv"), NULL, NULL) && changes_left() == 0);
        assert(dsd_remove_tree(bundle) == 0);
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
            /* Three files, two folders, and the folders of the bundle and of the bundles. */
            assert(syncs_since(0) == 7 && file_is(here("imports/bundles/b1/r1/keys.csv"), "keys\n"));
            assert(dsd_remove_tree(bundle) == 0);
        }
        dsd_app_import_change_free(change);
        assert(changes_left() == 0);
    }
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

/* A kept copy gets a name of its own, that is reported as failed, and then nobody can look: both names are said. */
static dsd_app_import_fate
aside_untold(dsd_app_import_step step, const char* from, const char* to) {
    errno = EIO;
    if (step == DSD_APP_IMPORT_STEP_MOVE && ends_in(to, "next.csv")) {
        return DSD_APP_IMPORT_STEP_FAIL;
    }
    if (step == DSD_APP_IMPORT_STEP_BACK && ends_in(to, "a.csv")) {
        return DSD_APP_IMPORT_STEP_FAIL;
    }
    if (step == DSD_APP_IMPORT_STEP_ASIDE && ends_in(from, ".old")) {
        fail_looks(2, "");
        return DSD_APP_IMPORT_STEP_DONE_BUT_FAIL;
    }
    return DSD_APP_IMPORT_STEP_GO;
}

int
case_aside_untold(void) {
    const char* path = here("imports/a.csv");
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    share();
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, here("imports/next.csv"), &none, "x", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_steps_for_test(aside_untold);
    assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
    dsd_app_import_change_steps_for_test(NULL);
    fail_looks(0, "");
    dsd_app_import_change_free(change);
    assert(left.untold && strcmp(left.path, path) == 0 && strcmp(left.kept, here("imports/a.csv.bak.1")) == 0);
    assert(file_is(left.kept, "old\n") && import_is(path, "new\n", RECORD_NEW));
    assert(changes_left() == 1 && dsd_remove_tree(here("imports/.staging")) == 0); /* it could have been there */
    clear_import(path);
    return 0;
}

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
        assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
        dsd_app_import_change_steps_for_test(NULL);
        fail_looks(0, "");
        dsd_app_import_change_free(change);
        assert(!is_there(here("imports/bundles/b1")) && changes_left() == 0);
        /* The record stays with a file that nobody can tell of. */
        assert(left.count == (flat ? 2U : 0U) && left.untold == flat);
        assert(!flat || import_is(path, NULL, RECORD_OWN));
        clear_import(here("imports/a.csv"));
    }
    return 0;
}

int
case_most_imports(void) {
    enum { most = 4096 };

    dsd_app_import_seen seen = nothing_seen();
    char name[64];
    share();
    dsd_app_import_change* change = begun();
    seen.record.object.kind = 1;
    for (int i = 0; i < most; i++) {
        DSD_SNPRINTF(name, sizeof name, "imports/%d.csv", i);
        assert(dsd_app_import_take_away(change, here(name), &seen, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    }
    assert(dsd_app_import_take_away(change, here("imports/one more.csv"), &seen, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    dsd_app_import_change_free(change);
    return 0;
}
