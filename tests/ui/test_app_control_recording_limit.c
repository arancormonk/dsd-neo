// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which call recordings go when they take more than their storage limit (recording_limit.h), for made-up recordings: no
 * file is read or removed here. */

#include <dsd-neo/app_control/recording_limit.h>
#include <dsd-neo/core/safe_api.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { MOST_ITEMS = 24, ROW_ITEMS = 4, PATH_SIZE = 8, GENERATED_SETS = 20000 };

/* The time of every walk, and the last second in which a recording was written that is an hour old by then. */
#define NOW      INT64_C(1754800000)
#define HOUR_AGO INT64_C(1754796400)

static int failures = 0;

static void
expect(const char* what, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* A recording, and what its removal comes to. */
typedef struct {
    char path[PATH_SIZE];
    int64_t bytes;
    int64_t start;
    int64_t written;
    int64_t found;
    dsd_app_limit_outcome outcome;
    uint8_t stays;
    uint8_t elsewhere;
    uint8_t held;
} item;

/* What a walk came to: the numbers of the recordings it chose, in their order, and where it ended. */
typedef struct {
    uint32_t chosen[MOST_ITEMS];
    size_t count;
    dsd_app_limit_walk walk;
} answer;

static int
path_order(void* user, uint32_t a, uint32_t b) {
    const item* items = (const item*)user;
    return strcmp(items[a].path, items[b].path);
}

/* The walk a caller makes over the @p count @p items, listed from the one at @p first on. */
static void
walk_items(int64_t limit, item* items, size_t count, size_t first, answer* out) {
    dsd_app_limit_recording list[MOST_ITEMS];
    DSD_MEMSET(list, 0, sizeof list);
    DSD_MEMSET(out, 0, sizeof *out);
    for (size_t i = 0; i < count; i++) {
        const size_t from = (first + i) % count;
        list[i].bytes = items[from].bytes;
        list[i].start = items[from].start;
        list[i].written = items[from].written;
        list[i].id = (uint32_t)from;
        list[i].stays = items[from].stays;
        list[i].held = items[from].held;
        list[i].elsewhere = items[from].elsewhere;
    }
    const size_t going = dsd_app_recording_limit_begin(&out->walk, limit, list, count, NOW, path_order, items);
    expect("no more go than there are", going <= count);
    for (size_t i = 0; i < going && dsd_app_recording_limit_next(&out->walk) != 0; i++) {
        const item* tried = &items[list[i].id];
        out->chosen[out->count++] = list[i].id;
        dsd_app_recording_limit_note(&out->walk, &list[i], tried->outcome, tried->found);
    }
}

/* One case: the recordings, the last letters of the paths chosen in their order, and what counts at the end. */
typedef struct {
    const char* what;
    int64_t limit;
    item items[ROW_ITEMS];
    const char* chosen;
    int64_t usage;
    int retry;
} row;

#define GOES(path, bytes, start)      {path, bytes, start, 0, -1, DSD_APP_LIMIT_REMOVED, 0U, 0U, 0U}
#define STAYS(path, bytes, start)     {path, bytes, start, 0, -1, DSD_APP_LIMIT_REMOVED, 1U, 0U, 0U}
#define WRITTEN(at, stays, elsewhere) {"a", 400, 1, at, -1, DSD_APP_LIMIT_REMOVED, stays, elsewhere, 0U}
#define COMES_TO(bytes, what, found)  {"a", bytes, 1, 0, found, what, 0U, 0U, 0U}
#define HELD(path, bytes, start)      {path, bytes, start, 0, -1, DSD_APP_LIMIT_HELD, 0U, 0U, 1U}
#define B_AND_C                       GOES("b", 400, 2), GOES("c", 400, 3)

static const row ROWS[] = {
    // The limit itself, and the 95% it comes down to: 199 / 100 * 95 is 95, not 189.
    {"none", 0, {GOES("a", 500, 1)}, "", 500, 0},
    {"less than none", -1000, {GOES("a", 500, 1)}, "", 500, 0},
    {"no recordings", 1000, {GOES("", 0, 0)}, "", 0, 0},
    {"below the limit", 1000, {GOES("a", 499, 1), GOES("b", 500, 2)}, "", 999, 0},
    {"at the limit", 1000, {GOES("a", 500, 1), GOES("b", 500, 2)}, "", 1000, 0},
    {"above the limit", 1000, {GOES("a", 501, 1), GOES("b", 500, 2)}, "a", 500, 0},
    {"below the target", 1000, {GOES("a", 100, 1), GOES("b", 449, 2), GOES("c", 500, 3)}, "a", 949, 0},
    {"at the target", 1000, {GOES("a", 100, 1), GOES("b", 450, 2), GOES("c", 500, 3)}, "a", 950, 0},
    {"above the target", 1000, {GOES("a", 100, 1), GOES("b", 451, 2), GOES("c", 500, 3)}, "ab", 500, 0},
    {"at a rounded target", 199, {GOES("a", 105, 1), GOES("b", 95, 2)}, "a", 95, 0},
    {"above a rounded target", 199, {GOES("a", 104, 1), GOES("b", 96, 2)}, "ab", 0, 0},
    {"a limit below 100", 99, {GOES("a", 99, 1), GOES("b", 1, 2)}, "ab", 0, 0},
    {"more than 32 bits",
     INT64_C(5000000000),
     {GOES("a", INT64_C(4700000000), 1), GOES("b", INT64_C(4750000000), 2)},
     "a",
     INT64_C(4750000000),
     0},

    // The order: time, then path.
    {"the oldest first", 100, {GOES("a", 60, 3), GOES("b", 60, 1), GOES("c", 60, 2)}, "bc", 60, 0},
    {"before 1970", 100, {GOES("a", 60, 0), GOES("b", 60, -1)}, "b", 60, 0},
    {"one second", 100, {GOES("/r/c", 60, 7), GOES("/r/a", 60, 7), GOES("/r/b", 60, 7)}, "ab", 60, 0},
    {"the folder first", 100, {GOES("/r/x/a", 60, 7), GOES("/r/w/b", 60, 7)}, "b", 60, 0},
    {"no letter case", 100, {GOES("/r/a", 60, 7), GOES("/r/B", 60, 7)}, "B", 60, 0},

    // What stays counts, unless it is over the target by itself.
    {"one stays", 1000, {STAYS("a", 400, 1), B_AND_C}, "b", 800, 0},
    {"stays at the target", 1000, {STAYS("a", 950, 1), GOES("b", 40, 2), GOES("c", 11, 3)}, "bc", 950, 0},
    {"stays above the target", 1000, {STAYS("a", 951, 1), GOES("b", 40, 2), GOES("c", 10, 3)}, "", 50, 0},
    {"the others at the limit", 1000, {STAYS("a", 951, 1), GOES("b", 600, 2), GOES("c", 400, 3)}, "", 1000, 0},
    {"the others above it", 1000, {STAYS("a", 951, 1), GOES("b", 601, 2), GOES("c", 400, 3)}, "b", 400, 0},
    {"all stay", 1000, {STAYS("a", 900, 1), STAYS("b", 900, 2)}, "", 0, 0},

    // In a folder another program holds, until an hour after the file was written, however long ago the call began.
    {"not an hour old", 1000, {WRITTEN(HOUR_AGO + 1, 0U, 1U), B_AND_C}, "b", 800, 0},
    {"an hour old", 1000, {WRITTEN(HOUR_AGO, 0U, 1U), B_AND_C}, "a", 800, 0},
    {"written later than now", 1000, {WRITTEN(INT64_MAX, 0U, 1U), B_AND_C}, "b", 800, 0},
    {"in a folder nobody else holds", 1000, {WRITTEN(NOW, 0U, 0U), B_AND_C}, "a", 800, 0},
    {"an hour old and played", 1000, {WRITTEN(HOUR_AGO, 1U, 1U), B_AND_C}, "b", 800, 0},

    // What a removal came to.
    {"gone", 1000, {COMES_TO(400, DSD_APP_LIMIT_GONE, -1), B_AND_C}, "a", 800, 0},
    {"no recording", 1000, {COMES_TO(400, DSD_APP_LIMIT_NOT_RECORDING, -1), B_AND_C}, "a", 800, 0},
    {"not readable", 1000, {COMES_TO(400, DSD_APP_LIMIT_UNREADABLE, -1), B_AND_C}, "a", 800, 0},
    {"held", 1000, {COMES_TO(400, DSD_APP_LIMIT_HELD, -1), B_AND_C}, "ab", 800, 0},
    {"held, at the edge", 1000, {COMES_TO(950, DSD_APP_LIMIT_HELD, -1), B_AND_C}, "abc", 950, 0},
    {"held before, the newest and too much by itself",
     1000,
     {GOES("a", 400, 1), GOES("b", 400, 2), HELD("c", 951, 3)},
     "",
     800,
     1},
    {"held before, and the others go", 1000, {HELD("a", 300, 1), GOES("b", 400, 2), GOES("c", 400, 3)}, "b", 700, 0},
    {"held before, beside one that stays",
     1000,
     {STAYS("a", 500, 1), HELD("b", 451, 2), GOES("c", 400, 3)},
     "",
     400,
     1},
    {"held, and the rest is within the limit",
     1000,
     {COMES_TO(951, DSD_APP_LIMIT_HELD, -1), GOES("b", 980, 2)},
     "a",
     980,
     1},
    {"held beside what stays, and the rest is within the limit",
     1000,
     {STAYS("a", 951, 1), {"b", 100, 2, 0, -1, DSD_APP_LIMIT_HELD, 0U, 0U, 0U}, GOES("c", 980, 3)},
     "b",
     980,
     1},
    {"stays, larger than any number",
     1000,
     {STAYS("a", INT64_MAX, 1), GOES("b", 600, 2), GOES("c", 600, 3)},
     "b",
     600,
     0},
    {"larger than any number",
     1000,
     {COMES_TO(600, DSD_APP_LIMIT_CHANGED, INT64_MAX), GOES("b", 600, 2)},
     "ab",
     INT64_MAX - 600,
     0},
    {"more than any number", 1000, {GOES("a", INT64_MAX, 1), GOES("b", 600, 2)}, "a", 0, 0},
    {"held, too much by itself", 1000, {COMES_TO(951, DSD_APP_LIMIT_HELD, -1), B_AND_C}, "a", 800, 1},
    {"refused, and still over", 1000, {COMES_TO(951, DSD_APP_LIMIT_FAILED, -1), B_AND_C}, "abc", 951, 0},
    {"smaller, and enough", 1000, {COMES_TO(400, DSD_APP_LIMIT_CHANGED, 150), B_AND_C}, "a", 950, 0},
    {"smaller, not enough", 1000, {COMES_TO(400, DSD_APP_LIMIT_CHANGED, 151), B_AND_C}, "ab", 551, 0},
    {"larger", 1000, {COMES_TO(400, DSD_APP_LIMIT_CHANGED, 600), B_AND_C}, "abc", 600, 0},
    {"empty", 1000, {COMES_TO(400, DSD_APP_LIMIT_CHANGED, 0), B_AND_C}, "a", 800, 0},
    {"another file of unknown size", 1000, {COMES_TO(400, DSD_APP_LIMIT_CHANGED, -1), B_AND_C}, "ab", 800, 0},
};

/* Every case, with the recordings listed from each of them on: the caller's order does not matter. */
static void
test_rows(void) {
    for (size_t r = 0; r < sizeof ROWS / sizeof ROWS[0]; r++) {
        item items[ROW_ITEMS];
        DSD_MEMCPY(items, ROWS[r].items, sizeof items);
        size_t count = 0;
        while (count < ROW_ITEMS && items[count].path[0] != '\0') {
            count++;
        }
        for (size_t first = 0; first == 0 || first < count; first++) {
            answer got;
            walk_items(ROWS[r].limit, items, count, first, &got);
            char chosen[MOST_ITEMS + 1];
            DSD_MEMSET(chosen, 0, sizeof chosen);
            for (size_t i = 0; i < got.count; i++) {
                const char* path = items[got.chosen[i]].path;
                chosen[i] = path[strlen(path) - 1];
            }
            const int retry = dsd_app_recording_limit_retry(&got.walk);
            if (strcmp(chosen, ROWS[r].chosen) != 0 || got.walk.usage != ROWS[r].usage || retry != ROWS[r].retry) {
                DSD_FPRINTF(stderr, "FAIL: %s, from %zu on: \"%s\", %" PRId64 " left, retry %d\n", ROWS[r].what, first,
                            chosen, got.walk.usage, retry);
                failures++;
            }
        }
    }
}

/* A caller asks this before it makes a list. */
static void
test_exceeded(void) {
    expect("below, at and above", dsd_app_recording_limit_exceeded(1000, 999) == 0
                                      && dsd_app_recording_limit_exceeded(1000, 1000) == 0
                                      && dsd_app_recording_limit_exceeded(1000, 1001) == 1);
    expect("no limit", dsd_app_recording_limit_exceeded(0, 1) == 0 && dsd_app_recording_limit_exceeded(-1, 0) == 0);
}

static int
path_order_in_one_second(void* user, uint32_t a, uint32_t b) {
    /* A sort may compare one with itself. */
    expect("the paths are compared only where the time does not decide",
           a == b || ((a == 1U || a == 3U) && (b == 1U || b == 3U)));
    return path_order(user, a, b);
}

/* The caller compares paths, which can cost it something, only for recordings of one second that may go. */
static void
test_paths_compared(void) {
    item items[ROW_ITEMS] = {GOES("a", 60, 1), GOES("c", 60, 2), STAYS("b", 60, 2), GOES("b", 60, 2)};
    dsd_app_limit_recording list[ROW_ITEMS];
    DSD_MEMSET(list, 0, sizeof list);
    for (uint32_t i = 0; i < ROW_ITEMS; i++) {
        list[i].bytes = items[i].bytes;
        list[i].start = items[i].start;
        list[i].id = i;
        list[i].stays = items[i].stays;
    }
    dsd_app_limit_walk walk;
    expect("all but the one that stays may go",
           dsd_app_recording_limit_begin(&walk, 100, list, ROW_ITEMS, NOW, path_order_in_one_second, items) == 3U);
    expect("in their order", list[0].id == 0U && list[1].id == 3U && list[2].id == 1U);
}

/* A number below @p below, the same ones in every run (SplitMix64). */
static uint32_t
drawn(uint64_t* state, uint32_t below) {
    *state += UINT64_C(0x9E3779B97F4A7C15);
    uint64_t z = *state;
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return (uint32_t)((z ^ (z >> 31)) % below);
}

/* Up to MOST_ITEMS recordings around the edges of a small limit, which is returned: many of one second, some that stay,
 * some in a folder another program holds that are about an hour old, some whose removal comes to something else. */
static int64_t
draw_items(uint64_t* state, item* items, size_t* count) {
    *count = drawn(state, MOST_ITEMS + 1);
    const uint32_t largest = 1U + drawn(state, 200U);
    int64_t total = 0;
    for (size_t i = 0; i < *count; i++) {
        item* one = &items[i];
        DSD_MEMSET(one, 0, sizeof *one);
        // A letter drawn, then one of its own: no two are the same.
        one->path[0] = (char)('a' + (int)drawn(state, 26U));
        one->path[1] = (char)('a' + (int)i);
        one->bytes = drawn(state, largest);
        one->start = drawn(state, 12U);
        one->stays = drawn(state, 6U) == 0U ? 1U : 0U;
        one->elsewhere = drawn(state, 6U) == 0U ? 1U : 0U;
        one->written = HOUR_AGO - 2 + drawn(state, 5U);
        const uint32_t outcome = drawn(state, 14U);
        one->outcome = outcome <= DSD_APP_LIMIT_FAILED ? (dsd_app_limit_outcome)outcome : DSD_APP_LIMIT_REMOVED;
        one->found = (int64_t)drawn(state, largest + 1U) - 1;
        total += one->bytes;
    }
    // From well below what they take to just above it, so the limit, its target and what stays meet often.
    const int64_t percent = drawn(state, 101U);
    return total * percent / 100 + drawn(state, 5U) - 2;
}

static void
add_to_sum(uint64_t* sum, int64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        *sum = (*sum ^ (((uint64_t)value >> shift) & 0xFFU)) * UINT64_C(0x100000001B3); // FNV-1a
    }
}

/* What an answer adds to the checksum of the generated ones. */
static void
add_answer(uint64_t* sum, const answer* got) {
    add_to_sum(sum, (int64_t)got->count);
    for (size_t i = 0; i < got->count; i++) {
        add_to_sum(sum, (int64_t)got->chosen[i]);
    }
    add_to_sum(sum, got->count != 0 ? got->walk.usage : 0); // the window did not say what counts when nothing went
    add_to_sum(sum, dsd_app_recording_limit_retry(&got->walk));
}

/* The answers for the generated sets are those the window gave with its own arithmetic and order, by their checksum:
 * what stayed for its age was handed to it as played, since it had no such rule. Left out are the sets in which what is
 * held takes too much by itself: there the window went on to remove all others, for nothing. */
static void
test_answers_as_the_window_gave_them(void) {
    uint64_t state = 1U;
    uint64_t sum = UINT64_C(0xCBF29CE484222325);
    for (int set = 0; set < GENERATED_SETS; set++) {
        item items[MOST_ITEMS];
        size_t count = 0;
        const int64_t limit = draw_items(&state, items, &count);
        answer got;
        walk_items(limit, items, count, 0, &got);
        if (got.walk.held == 0U || got.walk.aside == 0U) {
            add_answer(&sum, &got);
        }
    }
    if (sum != UINT64_C(0x125E41AD7C4BFDF2)) {
        DSD_FPRINTF(stderr, "FAIL: the generated sets give %016" PRIX64 "\n", sum);
        failures++;
    }
}

int
main(void) {
    test_rows();
    test_exceeded();
    test_paths_compared();
    test_answers_as_the_window_gave_them();
    if (failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
