// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * APP_CONTROL_IMPORT_CHANGE_* when something goes wrong half way: the program is stopped before each step of a change,
 * each step fails, or works and is reported as failed, and then the undoing fails too. Every way out of a failure has a
 * row in k_outcomes.
 */

#include <assert.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "import_change_checks.h"
#include "second_process.h"

/* ---- a set of imports, and one change of all of them ---- */

/* What a change does with the import @p i of a set of the kind @p kind: 'n' new, 'o' replaced, 't' taken away, 'm' each
   of them in turn. */
static char
kind_of(char kind, unsigned i) {
    return (char)(kind == 'm' ? "ont"[i % 3U] : kind);
}

static const char*
set_path(unsigned i) {
    char name[64];
    DSD_SNPRINTF(name, sizeof name, "imports/set-%u.csv", i);
    return here(name);
}

/* What the import @p i of a set holds, each its own: @p what is 'o' for its old bytes, 'w' for the new ones, 'O' and
   'W' for the records. Good for the next few calls. */
static const char*
set_text(unsigned i, char what) {
    static char texts[8][160];
    static unsigned next;
    char* text = texts[next++ % 8U];
    const char* when = what == 'o' || what == 'O' ? "old" : "new";
    DSD_SNPRINTF(text, sizeof texts[0], what == 'o' || what == 'w' ? "%s %u\n" : RECORD_SYSTEM "%s %u\n", when, i);
    return text;
}

static void
set_reset(char kind, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        clear_import(set_path(i));
        if (kind_of(kind, i) != 'n') {
            put_import(set_path(i), set_text(i, 'o'), set_text(i, 'O'));
        }
    }
}

/* What is at an import, for its file and its record: '-' nothing, 'o' the old, 'w' the new, 'x' something else. */
typedef struct {
    char file;
    char record;
} import_state;

static char
content_at(const char* path, const char* before, const char* after) {
    return (char)(!is_there(path) ? '-' : file_is(path, before) ? 'o' : file_is(path, after) ? 'w' : 'x');
}

static import_state
state_at(const char* path, const char* record_after) {
    char side[1200];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", path);
    return (import_state){.file = content_at(path, "old\n", "new\n"),
                          .record = content_at(side, RECORD_OLD, record_after)};
}

static import_state
set_state_at(unsigned i) {
    char side[1200];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", set_path(i));
    return (import_state){.file = content_at(set_path(i), set_text(i, 'o'), set_text(i, 'w')),
                          .record = content_at(side, set_text(i, 'O'), set_text(i, 'W'))};
}

/* How far the import @p i of a set has come: 0 not begun, 1 its record is in, or its file is gone, 2 done. Anything
   else fails the test. */
static int
set_progress(char kind, unsigned i) {
    const import_state now = set_state_at(i);
    const char each = kind_of(kind, i);
    const char before = (char)(each == 'n' ? '-' : 'o');
    const char after = (char)(each == 't' ? '-' : 'w');
    if (now.file == before && now.record == before) {
        return 0;
    }
    if (now.file == after && now.record == after) {
        return 2;
    }
    assert(each == 't' ? now.file == '-' && now.record == 'o' : now.file == before && now.record == 'w');
    return 1;
}

typedef enum { ALL_BEFORE, ALL_AFTER, HALF_WAY } set_state;

/* The imports of a set are done one after the other, and the records of what was taken away go last. */
static set_state
set_look(char kind, unsigned count) {
    int least = 2;
    int most = 0;
    int records_gone = 0;
    int halves = 0;
    for (unsigned i = 0; i < count; i++) {
        const int now = set_progress(kind, i);
        const int takes = kind_of(kind, i) == 't';
        const int in_order = takes && now == 1 ? 2 : now;
        assert(in_order <= least); /* none before the one ahead of it */
        halves += !takes && now == 1;
        records_gone += takes && now == 2;
        least = in_order;
        most = now > most ? now : most;
    }
    assert(halves <= 1);
    int records_left = 0;
    for (unsigned i = 0; i < count; i++) {
        records_left += set_progress(kind, i) == 1 && kind_of(kind, i) == 't';
    }
    assert(records_gone == 0 || least == 2);
    return most == 0 ? ALL_BEFORE : least == 2 && records_left == 0 ? ALL_AFTER : HALF_WAY;
}

static dsd_app_import_outcome
set_change(char kind, unsigned count, dsd_app_import_left* left) {
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL);
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    for (unsigned i = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && i < count; i++) {
        const dsd_app_import_seen seen = seen_at(set_path(i));
        outcome = kind_of(kind, i) == 't'
                      ? dsd_app_import_take_away(change, set_path(i), &seen, NULL)
                      : put_in(change, set_path(i), &seen, set_text(i, 'w'), set_text(i, 'W'), NULL);
    }
    DSD_MEMSET(left, 0, sizeof *left);
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        outcome = dsd_app_import_commit(change, left);
    }
    dsd_app_import_change_free(change);
    return outcome;
}

/* ---- the steps ---- */

/* What is to happen at which steps. Kept here, not with who asks for it: the code under test keeps the function. */
static struct {
    int count;   /* steps so far */
    int stop_at; /* the program ends before this one; -1: never */
    int fail_at; /* this one fails; -1: none */
    int back_at; /* so does this one of those that undo, counted for themselves; -1: none, -2: all */
    int backs;   /* those so far */
    int blind;   /* nobody can tell what became of the move that fails */
    int aside;   /* what gets a name of its own fails too */
    dsd_app_import_fate fate;
    dsd_app_import_step failed;
    char failed_path[1200]; /* what it was about */
} g_plan;

static void
plan_nothing(void) {
    DSD_MEMSET(&g_plan, 0, sizeof g_plan);
    g_plan.stop_at = -1;
    g_plan.fail_at = -1;
    g_plan.back_at = -1;
    g_plan.fate = DSD_APP_IMPORT_STEP_FAIL;
}

static dsd_app_import_fate
follow_plan(dsd_app_import_step step, const char* from, const char* to) {
    assert(mutex_held() == (step == DSD_APP_IMPORT_STEP_MOVE || step == DSD_APP_IMPORT_STEP_BACK));
    (void)to;
    const int number = g_plan.count++;
    if (number == g_plan.stop_at) {
        _Exit(STOPPED);
    }
    errno = EIO;
    if (number == g_plan.fail_at) {
        g_plan.failed = step;
        DSD_SNPRINTF(g_plan.failed_path, sizeof g_plan.failed_path, "%s", from);
        fail_looks(g_plan.blind && step == DSD_APP_IMPORT_STEP_MOVE ? 2 : 0, "");
        return g_plan.fate;
    }
    if (step == DSD_APP_IMPORT_STEP_BACK && (g_plan.back_at == -2 || g_plan.backs++ == g_plan.back_at)) {
        return DSD_APP_IMPORT_STEP_FAIL;
    }
    return step == DSD_APP_IMPORT_STEP_ASIDE && g_plan.aside ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
}

/* ---- stopped ---- */

/* The words of a part, "<kind><count> <copies> <step> <back> <aside>". */
typedef struct {
    char kind;
    unsigned count;
    int copies;
    int step;
    int back;
    int aside;
} part_words;

static void
words_write(char* out, size_t size, const part_words* words) {
    DSD_SNPRINTF(out, size, "%c%u %d %d %d %d", words->kind, words->count, words->copies, words->step, words->back,
                 words->aside);
}

static part_words
words_read(const char* text) {
    part_words words = {.kind = text[0], .count = 0U, .copies = 0, .step = 0, .back = 0, .aside = 0};
    char* at = NULL;
    words.count = (unsigned)strtoul(text + 1, &at, 10);
    int* const numbers[] = {&words.copies, &words.step, &words.back, &words.aside};
    for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; i++) {
        char* end = NULL;
        *numbers[i] = (int)strtol(at, &end, 10);
        assert(end != at);
        at = end;
    }
    return words;
}

/* A change of a set that is stopped before the step it is told. */
static int
part_change_until(const char* text) {
    const part_words words = words_read(text);
    share();
    dsd_app_import_change_copies_for_test(words.copies);
    plan_nothing();
    g_plan.stop_at = words.step;
    dsd_app_import_change_steps_for_test(follow_plan);
    dsd_app_import_left left;
    assert(set_change(words.kind, words.count, &left) == DSD_APP_IMPORT_CHANGE_DONE);
    return 0;
}

/* The next program, alone: it clears what is left and touches nothing else. */
static void
start_alone(void) {
    await_slots();
    assert(run_part("start", "") == 0);
    await_slots();
    assert(changes_left() == 0);
}

/* Each import of a set, as it is now. */
enum { most_in_set = 50 };

typedef struct {
    import_state at[most_in_set];
} set_snapshot;

static set_snapshot
set_snap(unsigned count) {
    set_snapshot out;
    DSD_MEMSET(&out, 0, sizeof out);
    assert(count <= most_in_set);
    for (unsigned i = 0; i < count; i++) {
        out.at[i] = set_state_at(i);
    }
    return out;
}

/* Stop a change of @p count imports before each step; before the first and last ones and some in between when there are
   many. */
static void
stop_set(char kind, unsigned count, int copies) {
    unsigned seen[3] = {0U, 0U, 0U};
    int code = STOPPED;
    int step = 0;
    int last = 0;
    while (code == STOPPED) {
        char text[64];
        const part_words words = {.kind = kind, .count = count, .copies = copies, .step = step, .back = 0, .aside = 0};
        words_write(text, sizeof text, &words);
        set_reset(kind, count);
        code = run_part("change-until", text);
        assert(code == STOPPED || code == 0);
        const set_state state = set_look(kind, count);
        assert(code == STOPPED || (state == ALL_AFTER && changes_left() == 0));
        int progress = 0;
        for (unsigned i = 0; i < count; i++) {
            progress += set_progress(kind, i);
        }
        assert(progress >= last && progress <= last + 2 * (step > 0 && count > 2U ? 9 : 1)); /* it only goes on */
        const set_snapshot before = set_snap(count);
        start_alone();
        const set_snapshot after = set_snap(count);
        assert(memcmp(&before, &after, sizeof before) == 0);
        seen[state]++;
        last = progress;
        step += count > 2U && step % 41 > 2 ? 9 : 1;
    }
    assert(seen[ALL_BEFORE] > 1U && seen[ALL_AFTER] > 0U && seen[HALF_WAY] > 0U);
    set_reset('n', count);
}

static int
stop_sets(unsigned count) {
    for (int copies = 0; copies < 2; copies++) {
        stop_set('n', count, copies);
        stop_set('o', count, copies);
        stop_set('t', count, copies);
        stop_set('m', count, copies);
    }
    return 0;
}

int
case_stops_one(void) {
    return stop_sets(1U);
}

int
case_stops_two(void) {
    return stop_sets(2U);
}

int
case_stops_many(void) {
    stop_set('m', 50U, 0);
    stop_set('o', 50U, 1);
    return 0;
}

/* The bundles: 'b' a flat import gets one, 'w' one with its import in it is new, 'T' a flat import goes with its
   bundle, 'W' one with its import in it goes. */
static const char*
bundle_import(char kind) {
    return here(kind == 'w' || kind == 'W' ? "imports/bundles/b1/main.csv" : "imports/flat.csv");
}

static void
bundle_reset(char kind) {
    const char* b1 = here("imports/bundles/b1");
    clear_import(here("imports/flat.csv"));
    assert(!is_there(b1) || dsd_remove_tree(b1) == 0);
    make_folder(here("imports/bundles"));
    if (kind == 'T' || kind == 'W') {
        make_folder(b1);
        put_file(here("imports/bundles/b1/keys.csv"), "keys\n");
    }
    if (kind != 'w') {
        put_import(bundle_import(kind), "old\n", RECORD_OLD);
    }
}

static dsd_app_import_outcome
bundle_change(char kind, dsd_app_import_left* left) {
    const char* path = bundle_import(kind);
    const char* bundle = here("imports/bundles/b1");
    const dsd_app_import_seen seen = seen_with(path, bundle);
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL);
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_FAILED;
    if (kind == 'T' || kind == 'W') {
        outcome = dsd_app_import_take_away(change, path, &seen, bundle);
    } else {
        char keys[1200];
        outcome = put_in(change, path, &seen, "new\n", RECORD_OWN, bundle);
        if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
            assert(dsd_app_import_bundle_dir(change, keys, sizeof keys - 16U) == 0);
            DSD_SNPRINTF(keys + strlen(keys), 16U, "/keys.csv");
            put_file(keys, "keys\n");
        }
    }
    DSD_MEMSET(left, 0, sizeof *left);
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        outcome = dsd_app_import_commit(change, left);
    }
    dsd_app_import_change_free(change);
    return outcome;
}

static int
part_bundle_until(const char* text) {
    const part_words words = words_read(text);
    share();
    plan_nothing();
    g_plan.stop_at = words.step;
    dsd_app_import_change_steps_for_test(follow_plan);
    dsd_app_import_left left;
    assert(bundle_change(words.kind, &left) == DSD_APP_IMPORT_CHANGE_DONE);
    return 0;
}

/* What is there: file, record, bundle. The bundle is whole, and never without a record. */
static const char*
bundle_state(char kind) {
    static char state[4];
    const int bundle = is_there(here("imports/bundles/b1"));
    const import_state now = state_at(bundle_import(kind), RECORD_OWN);
    assert(!bundle || (file_is(here("imports/bundles/b1/keys.csv"), "keys\n") && now.record != '-'));
    DSD_SNPRINTF(state, sizeof state, "%c%c%c", now.file, now.record, bundle ? '+' : '-');
    return state;
}

int
case_stops_bundle(void) {
    /* Everything that can be found, in the order in which it comes about. */
    static const struct {
        char kind;
        const char* states[5];
    } k_ways[] = {{'b', {"oo-", "ow-", "ow+", "ww+", NULL}},
                  {'w', {"---", "ww+", NULL}},
                  {'T', {"oo+", "-o+", "-o-", "---", NULL}},
                  {'W', {"oo+", "---", NULL}}};

    for (size_t i = 0; i < sizeof k_ways / sizeof k_ways[0]; i++) {
        size_t at = 0;
        int code = STOPPED;
        for (int step = 0; code == STOPPED; step++) {
            char text[64];
            const part_words words = {
                .kind = k_ways[i].kind, .count = 1U, .copies = 0, .step = step, .back = 0, .aside = 0};
            words_write(text, sizeof text, &words);
            bundle_reset(k_ways[i].kind);
            code = run_part("bundle-until", text);
            char state[4];
            DSD_SNPRINTF(state, sizeof state, "%s", bundle_state(k_ways[i].kind));
            at += strcmp(state, k_ways[i].states[at]) != 0 ? 1U : 0U;
            assert(k_ways[i].states[at] != NULL && strcmp(state, k_ways[i].states[at]) == 0);
            start_alone();
            assert(strcmp(bundle_state(k_ways[i].kind), state) == 0);
        }
        assert(code == 0 && k_ways[i].states[at + 1U] == NULL);
    }
    bundle_reset('n');
    clear_import(here("imports/flat.csv"));
    return 0;
}

static dsd_app_import_fate
wait_to_be_killed(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    (void)to;
    if (step == DSD_APP_IMPORT_STEP_MOVE && g_plan.count++ == 3) {
        assert(dsd_test_mark_set(marks(), "done") == 0);
        (void)dsd_test_mark_await(marks(), "never");
    }
    return DSD_APP_IMPORT_STEP_GO;
}

static int
part_change_and_wait(void) {
    dsd_app_import_left left;
    share();
    dsd_app_import_change_steps_for_test(wait_to_be_killed);
    (void)set_change('o', 2U, &left);
    return 0;
}

/* By the system, with the lock between the programs held. */
int
case_killed(void) {
    set_reset('o', 2U);
    dsd_test_process* other = start_part("change-and-wait", "");
    assert(dsd_test_mark_await(marks(), "done") == 0);
    assert(dsd_test_process_kill(other) == 0);
    assert(set_look('o', 2U) == HALF_WAY && set_progress('o', 0U) == 2 && set_progress('o', 1U) == 1);
    assert(changes_left() == 1);
    start_alone();
    assert(set_look('o', 2U) == HALF_WAY);
    set_reset('n', 2U);
    return 0;
}

/* ---- failing ---- */

/* A change with the step @p number failing as @p fate says, and, @p blind, nobody able to tell at first what became of
   it if it was a move: all of it or nothing. @return Whether there was such a step. */
static int
fail_step(char kind, unsigned count, int number, dsd_app_import_fate fate, int blind) {
    dsd_app_import_left left;
    set_reset(kind, count);
    const dsd_app_import_seen before = seen_at(set_path(0U));
    plan_nothing();
    g_plan.fail_at = number;
    g_plan.fate = fate;
    g_plan.blind = blind;
    dsd_app_import_change_steps_for_test(follow_plan);
    const dsd_app_import_outcome outcome = set_change(kind, count, &left);
    dsd_app_import_change_steps_for_test(NULL);
    const int reached = g_plan.count > number;
    const int moved = reached && g_plan.failed == DSD_APP_IMPORT_STEP_MOVE;
    /* The record of what was taken away can stay: it is no import. That one alone, and all else is done. */
    int record_left = -1;
    for (unsigned i = 0; moved && fate == DSD_APP_IMPORT_STEP_FAIL && i < count; i++) {
        const size_t len = strlen(set_path(i));
        const int is_record =
            strncmp(g_plan.failed_path, set_path(i), len) == 0 && strcmp(g_plan.failed_path + len, ".rr") == 0;
        record_left = is_record && kind_of(kind, i) == 't' ? (int)i : record_left;
    }
    const set_state state = set_look(kind, count);
    if (reached && g_plan.failed == DSD_APP_IMPORT_STEP_LOCK) {
        assert(outcome == DSD_APP_IMPORT_CHANGE_NOT_NOW && state == ALL_BEFORE);
    } else if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        for (unsigned i = 0; i < count; i++) {
            assert(set_progress(kind, i) == ((int)i == record_left ? 1 : 2));
        }
    } else {
        assert(outcome == DSD_APP_IMPORT_CHANGE_FAILED && state == ALL_BEFORE && record_left < 0);
    }
    assert(left.count == 0U);
    if (moved && fate == DSD_APP_IMPORT_STEP_DONE_BUT_FAIL && !blind) {
        assert(outcome == DSD_APP_IMPORT_CHANGE_DONE); /* done is done, whatever is reported */
    }
    if (state == ALL_BEFORE && kind_of(kind, 0U) == 'o' && !g_plan.aside) {
        const dsd_app_import_seen now = seen_at(set_path(0U));
        assert(now.file.identity.size == before.file.identity.size);
    }
    if (reached && g_plan.failed == DSD_APP_IMPORT_STEP_REMOVE && fate == DSD_APP_IMPORT_STEP_FAIL) {
        assert(dsd_remove_tree(here("imports/.staging")) == 0);
    }
    assert(changes_left() == 0);
    return reached;
}

int
case_failures(void) {
    static const char k_kinds[] = "notm";
    share();
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_change_copies_for_test(copies);
        for (const char* kind = k_kinds; *kind != '\0'; kind++) {
            for (unsigned count = 1; count <= 4U; count++) {
                for (int fate = DSD_APP_IMPORT_STEP_FAIL; fate <= DSD_APP_IMPORT_STEP_DONE_BUT_FAIL; fate++) {
                    int number = 0;
                    while (fail_step(*kind, count, number, (dsd_app_import_fate)fate, 0)) {
                        number++;
                    }
                    assert(number > 3);
                }
            }
        }
    }
    set_reset('n', 4U);
    return 0;
}

int
case_failures_many(void) {
    share();
    int number = 0;
    while (fail_step('m', 50U, number, DSD_APP_IMPORT_STEP_FAIL, 0)) {
        number += number % 41 > 2 ? 9 : 1;
    }
    set_reset('n', 50U);
    return 0;
}

/* A move that failed, or did not, and nobody can tell: it is found out when it is undone. */
int
case_untold(void) {
    static const char k_kinds[] = "notm";
    share();
    for (const char* kind = k_kinds; *kind != '\0'; kind++) {
        for (int fate = DSD_APP_IMPORT_STEP_FAIL; fate <= DSD_APP_IMPORT_STEP_DONE_BUT_FAIL; fate++) {
            int number = 0;
            while (fail_step(*kind, 3U, number, (dsd_app_import_fate)fate, 1)) {
                number++;
            }
        }
    }
    set_reset('n', 3U);
    return 0;
}

/* ---- failing twice ---- */

/* What an import is before, and what the change does with it. */
typedef enum {
    DO_NEW,         /* a list from RadioReference where nothing is */
    DO_REFRESH,     /* one over one */
    DO_OWN,         /* the user's file over one from RadioReference */
    DO_TAKE,        /* one from RadioReference taken away */
    DO_BUNDLE,      /* the user's file with a new bundle over one from RadioReference */
    DO_WHOLE,       /* a new bundle with its import in it */
    DO_TAKE_BUNDLE, /* a file taken away with its bundle */
    DO_TAKE_WHOLE,  /* a bundle taken away with its import in it */
} what_to_do;

/* What happens when the import after it fails, before it is undone, or while it is. */
enum {
    AND_NOTHING = 0,
    AND_FILE_STUCK = 1,     /* its file cannot be put back, or taken out */
    AND_RECORD_STUCK = 2,   /* its record */
    AND_BUNDLE_STUCK = 4,   /* its bundle */
    AND_FILE_OTHERS = 8,    /* somebody has put a file of theirs in its place */
    AND_FILE_GONE = 16,     /* somebody has removed the new file, and it cannot be put back */
    AND_NO_NAME = 32,       /* what is kept gets no name of its own */
    AND_RECORD_OTHERS = 64, /* somebody has written the record anew */
    AND_FILE_UNTOLD = 128,  /* nobody can tell any more what is in its place */
};

/* The places: '-' nothing, 'o' the old thing, 'w' the new one, 'x' somebody else's; for the bundle '+' or '-'. Where
   what was at the first place that is said is: '-' nowhere else, 'b' in "<file>.bak.1", 'r' in "<record>.bak.1", 'B' in
   "<bundle>.bak.1", 's' and 'S' in the staging folder, which stays then. */
static const struct {
    const char* name;
    what_to_do what;
    int event;
    const char* there; /* file, record, bundle */
    char kept;
    unsigned left; /* how many files, records and folders are not as they were */
} k_outcomes[] = {
    {"new", DO_NEW, AND_NOTHING, "---", '-', 0},
    {"new, stays: with its record", DO_NEW, AND_FILE_STUCK, "ww-", '-', 2},
    {"new, record stays: it names nothing", DO_NEW, AND_RECORD_STUCK, "-w-", '-', 1},
    {"new, another there: that has no record", DO_NEW, AND_FILE_OTHERS, "x--", '-', 1},
    {"new, another there, record stays", DO_NEW, AND_FILE_OTHERS | AND_RECORD_STUCK, "xw-", '-', 2},
    {"new, removed by somebody", DO_NEW, AND_FILE_GONE, "---", '-', 0},
    {"new, record written by somebody", DO_NEW, AND_RECORD_OTHERS, "-x-", '-', 1},
    {"refreshed", DO_REFRESH, AND_NOTHING, "oo-", '-', 0},
    {"refreshed, stays: with its record", DO_REFRESH, AND_FILE_STUCK, "ww-", 'b', 2},
    {"refreshed, stays, no name", DO_REFRESH, AND_FILE_STUCK | AND_NO_NAME, "ww-", 's', 2},
    {"refreshed, record stays", DO_REFRESH, AND_RECORD_STUCK, "ow-", 'r', 1},
    {"refreshed, another there: that has no record", DO_REFRESH, AND_FILE_OTHERS, "x--", 'b', 2},
    {"refreshed, another there, no name", DO_REFRESH, AND_FILE_OTHERS | AND_NO_NAME, "x--", 's', 2},
    {"refreshed, removed by somebody", DO_REFRESH, AND_FILE_GONE, "-o-", 'b', 1},
    {"refreshed, removed by somebody, no name", DO_REFRESH, AND_FILE_GONE | AND_NO_NAME, "-o-", 's', 1},
    {"refreshed, nobody can tell: like one that stays", DO_REFRESH, AND_FILE_UNTOLD, "ww-", 'b', 2},
    {"refreshed, record written by somebody", DO_REFRESH, AND_RECORD_OTHERS, "ox-", 'r', 1},
    {"own over a refreshed one", DO_OWN, AND_NOTHING, "oo-", '-', 0},
    {"own, stays: with its own record", DO_OWN, AND_FILE_STUCK, "ww-", 'b', 2},
    {"own, record stays", DO_OWN, AND_RECORD_STUCK, "ow-", 'r', 1},
    {"own, another there: that has no record", DO_OWN, AND_FILE_OTHERS, "x--", 'b', 2},
    {"taken", DO_TAKE, AND_NOTHING, "oo-", '-', 0},
    {"taken, does not come back: its record goes with the next change", DO_TAKE, AND_FILE_STUCK, "-o-", 'b', 1},
    {"taken, does not come back, no name", DO_TAKE, AND_FILE_STUCK | AND_NO_NAME, "-o-", 's', 1},
    {"taken, another there: that has no record", DO_TAKE, AND_FILE_OTHERS, "x--", 'b', 2},
    {"bundle", DO_BUNDLE, AND_NOTHING, "oo-", '-', 0},
    {"bundle, stays: its record too", DO_BUNDLE, AND_BUNDLE_STUCK, "ow+", '-', 2},
    {"bundle, file stays: all of it does", DO_BUNDLE, AND_FILE_STUCK, "ww+", 'b', 3},
    {"bundle, another there: that has no record", DO_BUNDLE, AND_FILE_OTHERS, "x--", 'b', 2},
    {"bundle and another there, bundle stays: its record too", DO_BUNDLE, AND_FILE_OTHERS | AND_BUNDLE_STUCK, "xw+",
     'b', 3},
    {"bundle, record stays", DO_BUNDLE, AND_RECORD_STUCK, "ow-", 'r', 1},
    {"whole", DO_WHOLE, AND_NOTHING, "---", '-', 0},
    {"whole, stays", DO_WHOLE, AND_BUNDLE_STUCK, "ww+", '-', 3},
    {"whole, another in it: it stays, with its record", DO_WHOLE, AND_FILE_OTHERS, "xw+", '-', 3},
    {"whole, its record written by somebody: it stays", DO_WHOLE, AND_RECORD_OTHERS, "wx+", '-', 3},
    {"bundle taken", DO_TAKE_BUNDLE, AND_NOTHING, "oo+", '-', 0},
    {"bundle taken, does not come back", DO_TAKE_BUNDLE, AND_BUNDLE_STUCK, "oo-", 'B', 1},
    {"bundle taken, does not come back, no name", DO_TAKE_BUNDLE, AND_BUNDLE_STUCK | AND_NO_NAME, "oo-", 'S', 1},
    {"bundle taken, file does not come back", DO_TAKE_BUNDLE, AND_FILE_STUCK, "-o+", 'b', 1},
    {"bundle taken, another there: the bundle needs its record", DO_TAKE_BUNDLE, AND_FILE_OTHERS, "xo+", 'b', 1},
    {"whole taken", DO_TAKE_WHOLE, AND_NOTHING, "oo+", '-', 0},
    {"whole taken, does not come back", DO_TAKE_WHOLE, AND_BUNDLE_STUCK, "---", 'B', 3},
};

static struct {
    int event;
    char path[1200];
    char record[1200];
    char bundle[1200];
} g_case;

/* The import after the one a row is about fails, and what the row says happens. */
static dsd_app_import_fate
follow_row(dsd_app_import_step step, const char* from, const char* to) {
    assert(mutex_held() == (step == DSD_APP_IMPORT_STEP_MOVE || step == DSD_APP_IMPORT_STEP_BACK));
    errno = EACCES;
    if (step == DSD_APP_IMPORT_STEP_MOVE && strcmp(to, here("imports/next.csv.rr")) == 0) {
        if ((g_case.event & (AND_FILE_OTHERS | AND_FILE_GONE)) != 0) {
            (void)dsd_remove_file(g_case.path);
        }
        if ((g_case.event & AND_FILE_OTHERS) != 0) {
            put_file(g_case.path, "somebody else's\n");
        }
        if ((g_case.event & AND_FILE_UNTOLD) != 0) {
            fail_looks(0, g_case.path);
        }
        if ((g_case.event & AND_RECORD_OTHERS) != 0) {
            put_file(g_case.record, "sid = 0\nsystem_name = somebody\n");
        }
        errno = EACCES;
        return DSD_APP_IMPORT_STEP_FAIL;
    }
    if (step == DSD_APP_IMPORT_STEP_ASIDE) {
        return (g_case.event & AND_NO_NAME) != 0 ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
    }
    if (step == DSD_APP_IMPORT_STEP_BACK) {
        const char* const places[] = {g_case.path, g_case.record, g_case.bundle, g_case.path};
        const int stuck[] = {AND_FILE_STUCK, AND_RECORD_STUCK, AND_BUNDLE_STUCK, AND_FILE_GONE};
        for (size_t i = 0; i < sizeof stuck / sizeof stuck[0]; i++) {
            if ((g_case.event & stuck[i]) != 0 && (strcmp(from, places[i]) == 0 || strcmp(to, places[i]) == 0)) {
                return DSD_APP_IMPORT_STEP_FAIL;
            }
        }
    }
    return DSD_APP_IMPORT_STEP_GO;
}

/* Whether what the row's import was before is where @p kept says, and @p left names it. */
static int
kept_is_at(char kept, const char* path, const char* bundle, const dsd_app_import_left* left) {
    char at[1200];
    if (kept == '-') {
        return left->kept[0] == '\0' && changes_left() == 0;
    }
    const char* what = kept == 'B' || kept == 'S' ? bundle : path;
    DSD_SNPRINTF(at, sizeof at, "%s%s.bak.1", what, kept == 'r' ? ".rr" : "");
    if (kept == 's' || kept == 'S') {
        assert(!is_there(at) && changes_left() == 1 && strstr(left->kept, ".staging") != NULL);
    } else {
        assert(strcmp(left->kept, at) == 0 && changes_left() == 0);
    }
    DSD_SNPRINTF(at, sizeof at, "%s%s", left->kept, kept == 'B' || kept == 'S' ? "/keys.csv" : "");
    return file_is(at, kept == 'r' ? RECORD_OLD : kept == 'B' || kept == 'S' ? "keys\n" : "old\n");
}

static void
outcome_row(size_t row) {
    const what_to_do what = k_outcomes[row].what;
    const int whole = what == DO_WHOLE || what == DO_TAKE_WHOLE;
    const int has_bundle = what >= DO_BUNDLE;
    const int takes = what == DO_TAKE || what == DO_TAKE_BUNDLE || what == DO_TAKE_WHOLE;
    const char* record = what == DO_NEW || what == DO_REFRESH ? RECORD_NEW : RECORD_OWN;
    bundle_reset(what == DO_TAKE_BUNDLE ? 'T' : what == DO_TAKE_WHOLE ? 'W' : what == DO_WHOLE ? 'w' : 'b');
    DSD_SNPRINTF(g_case.path, sizeof g_case.path, "%s", bundle_import(whole ? 'w' : 'b'));
    DSD_SNPRINTF(g_case.record, sizeof g_case.record, "%s.rr", g_case.path);
    DSD_SNPRINTF(g_case.bundle, sizeof g_case.bundle, "%s", here("imports/bundles/b1"));
    g_case.event = k_outcomes[row].event;
    if (what == DO_NEW) {
        clear_import(g_case.path);
    }
    const dsd_app_import_seen seen = seen_with(g_case.path, has_bundle ? g_case.bundle : NULL);
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_left left;
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL);
    const char* bundle = has_bundle ? g_case.bundle : NULL;
    assert((takes ? dsd_app_import_take_away(change, g_case.path, &seen, bundle)
                  : put_in(change, g_case.path, &seen, "new\n", record, bundle))
           == DSD_APP_IMPORT_CHANGE_DONE);
    if (has_bundle && !takes) {
        char keys[1200];
        assert(dsd_app_import_bundle_dir(change, keys, sizeof keys - 16U) == 0);
        DSD_SNPRINTF(keys + strlen(keys), 16U, "/keys.csv");
        put_file(keys, "keys\n");
    }
    assert(put_in(change, here("imports/next.csv"), &none, "next\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_steps_for_test(follow_row);
    assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_FAILED);
    dsd_app_import_change_free(change);
    dsd_app_import_change_steps_for_test(NULL);
    fail_looks(0, "");

    const import_state now = state_at(g_case.path, record);
    char there[4];
    DSD_SNPRINTF(there, sizeof there, "%c%c%c", now.file, now.record, is_there(g_case.bundle) ? '+' : '-');
    if (strcmp(there, k_outcomes[row].there) != 0 || left.count != k_outcomes[row].left
        || !kept_is_at(k_outcomes[row].kept, g_case.path, g_case.bundle, &left)) {
        DSD_FPRINTF(stderr, "%s: %s, %u left, the first \"%s\" with \"%s\"\n", k_outcomes[row].name, there,
                    (unsigned)left.count, left.path, left.kept);
        assert(0);
    }
    assert(import_is(here("imports/next.csv"), NULL, NULL));
    assert(left.untold == ((g_case.event & AND_FILE_UNTOLD) != 0));
    if (left.kept[0] != '\0') {
        const int gone = dsd_remove_file(left.kept) == 0 || dsd_remove_tree(left.kept) == 0;
        assert(gone);
    }
    assert(!is_there(here("imports/.staging")) || dsd_remove_tree(here("imports/.staging")) == 0);
}

/* What the first move of a change comes to when it fails for a reason of its own. */
static int g_first_error;

static dsd_app_import_fate
fail_with(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    (void)to;
    errno = g_first_error;
    return step == DSD_APP_IMPORT_STEP_MOVE ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
}

int
case_outcomes(void) {
    static const struct {
        int error;
        dsd_app_import_outcome outcome;
    } k_errors[] = {{ENOTSUP, DSD_APP_IMPORT_CHANGE_FAILED},
                    {EEXIST, DSD_APP_IMPORT_CHANGE_TAKEN},
                    {EXDEV, DSD_APP_IMPORT_CHANGE_FAILED},
                    {ENOSPC, DSD_APP_IMPORT_CHANGE_FAILED}};

    share();
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_change_copies_for_test(copies);
        for (size_t row = 0; row < sizeof k_outcomes / sizeof k_outcomes[0]; row++) {
            outcome_row(row);
        }
    }
    bundle_reset('w');
    for (size_t i = 0; i < sizeof k_errors / sizeof k_errors[0]; i++) {
        dsd_app_import_left left;
        set_reset('n', 1U);
        g_first_error = k_errors[i].error;
        dsd_app_import_change_steps_for_test(fail_with);
        assert(set_change('n', 1U, &left) == k_errors[i].outcome && left.count == 0U);
        assert(set_look('n', 1U) == ALL_BEFORE && changes_left() == 0);
    }
    dsd_app_import_change_steps_for_test(NULL);
    return 0;
}

/* Which import's old bytes are looked for in the staging folder, and how often they were found. */
static struct {
    char text[160];
    int found;
} g_kept;

static int
count_kept(const char* name, void* user) {
    char path[1200];
    const size_t len = strlen(name);
    DSD_SNPRINTF(path, sizeof path, "%s/%s", (const char*)user, name);
    g_kept.found += len > 4U && strcmp(name + len - 4U, ".old") == 0 && file_is(path, g_kept.text);
    return 0;
}

static int
look_in_change(const char* name, void* user) {
    char path[1200];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", (const char*)user, name);
    assert(dsd_dir_list(path, count_kept, path) == 0);
    return 0;
}

/* What each import was before is at its place, or beside it, or in a folder that stays. */
static void
check_nothing_lost(char kind, unsigned count) {
    char staging[1200];
    DSD_SNPRINTF(staging, sizeof staging, "%s", here("imports/.staging"));
    for (unsigned i = 0; i < count; i++) {
        char kept[1200];
        const import_state now = set_state_at(i);
        DSD_SNPRINTF(kept, sizeof kept, "%s.bak.1", set_path(i));
        assert(now.file != 'x' && now.record != 'x');
        /* A file that is there has a record: the new one says no less than the old one of the same list. */
        assert(now.file != 'w' || now.record == 'w');
        assert(now.file != 'o' || now.record != '-');
        if (kind_of(kind, i) != 'n' && now.file != 'o' && !file_is(kept, set_text(i, 'o'))) {
            DSD_SNPRINTF(g_kept.text, sizeof g_kept.text, "%s", set_text(i, 'o'));
            g_kept.found = 0;
            assert(dsd_dir_list_all(staging, look_in_change, staging) == 0 && g_kept.found == 1);
        }
    }
}

/* Whether an import of a set is not as it was. */
static int
set_is_touched(char kind, unsigned count) {
    int touched = 0;
    for (unsigned i = 0; i < count; i++) {
        const import_state now = set_state_at(i);
        const char before = (char)(kind_of(kind, i) == 'n' ? '-' : 'o');
        touched |= now.file != before || now.record != before;
    }
    return touched;
}

/* A change whose move @p step fails, and whose undoing fails too. */
static int
part_fail_twice(const char* text) {
    const part_words words = words_read(text);
    dsd_app_import_left left;
    share();
    dsd_app_import_change_copies_for_test(words.copies);
    plan_nothing();
    g_plan.fail_at = words.step;
    g_plan.back_at = words.back;
    g_plan.aside = words.aside;
    dsd_app_import_change_steps_for_test(follow_plan);
    const dsd_app_import_outcome outcome = set_change(words.kind, words.count, &left);
    if (g_plan.count <= words.step) {
        return 3; /* there is no such step */
    }
    assert(outcome == DSD_APP_IMPORT_CHANGE_DONE || (left.count > 0U) == set_is_touched(words.kind, words.count));
    return outcome == DSD_APP_IMPORT_CHANGE_DONE ? 0 : g_plan.backs > words.back || words.back == -2 ? 1 : 2;
}

/* Every pair of a failure and a failure of its undoing, and then a program that starts alone and clears up. */
static void
fail_twice(char kind, unsigned count, int copies, int aside) {
    int kept = 0;
    int code = 0;
    for (int step = 0; code != 3; step += count > 4U ? 17 : 1) {
        code = 1;
        for (int back = -2; code == 1; back = back == -2 ? 0 : back + (count > 4U ? 13 : 1)) {
            char text[64];
            const part_words words = {
                .kind = kind, .count = count, .copies = copies, .step = step, .back = back, .aside = aside};
            words_write(text, sizeof text, &words);
            set_reset(kind, count);
            code = run_part("fail-twice", text);
            assert(code >= 0 && code <= 3);
            if (code == 0 || code == 3) {
                assert(set_look(kind, count) != ALL_BEFORE); /* it was done all the same */
                break;
            }
            check_nothing_lost(kind, count);
            const set_snapshot before = set_snap(count);
            await_slots();
            assert(run_part("start", "") == 0);
            await_slots();
            check_nothing_lost(kind, count);
            const set_snapshot after = set_snap(count);
            assert(memcmp(&before, &after, sizeof before) == 0);
            kept += changes_left();
            assert(!is_there(here("imports/.staging")) || dsd_remove_tree(here("imports/.staging")) == 0);
        }
    }
    assert((kept > 0) == (aside && kind != 'n'));
    set_reset('n', count);
}

int
case_undo_failures(void) {
    for (int aside = 0; aside < 2; aside++) {
        fail_twice('n', 2U, 0, aside);
        fail_twice('o', 2U, 0, aside);
        fail_twice('o', 2U, 1, aside);
        fail_twice('t', 2U, 0, aside);
        fail_twice('m', 4U, 1, aside);
    }
    fail_twice('m', 50U, 0, 1);
    return 0;
}

int
faults_part(const char* part, const char* word) {
    if (strcmp(part, "change-until") == 0) {
        return part_change_until(word);
    }
    if (strcmp(part, "bundle-until") == 0) {
        return part_bundle_until(word);
    }
    if (strcmp(part, "change-and-wait") == 0) {
        return part_change_and_wait();
    }
    return strcmp(part, "fail-twice") == 0 ? part_fail_twice(word) : 4;
}
