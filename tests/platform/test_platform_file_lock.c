// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The lock between programs (dsd-neo/platform/file_lock.h), between two real processes and between threads of one. One
 * case per run, named by the first argument; "--second <part> <folder>" is how a case starts this program again. A case
 * the file system or the system cannot show ends with 77, which CTest reports as skipped.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_probe.h"
#include "second_process.h"
#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define SECOND        "--second"
#define COUNT_THREADS 4
#define COUNT_ADDS    40
#define COUNT_MARKS   200

static char g_dir[DSD_TEST_PATH_MAX];
static char g_lock[DSD_TEST_PATH_MAX];

static void
path_in_dir(char* out, size_t out_size, const char* name) {
    assert(dsd_test_path_join(out, out_size, g_dir, name) == 0);
}

/* A deadline no waiting test should meet: what it waits for comes long before. */
static uint64_t
far_deadline(void) {
    return dsd_time_monotonic_ns() + ((uint64_t)DSD_TEST_TURN_LIMIT_MS * 1000000ULL);
}

static dsd_file_lock_status
try_lock(int shared, dsd_file_lock** out) {
    return dsd_file_lock_take(g_lock, shared, 0, out);
}

/* One try that is given back at once. */
static dsd_file_lock_status
probe(int shared) {
    dsd_file_lock* lock = NULL;
    const dsd_file_lock_status status = try_lock(shared, &lock);
    assert((status == DSD_FILE_LOCK_OK) == (lock != NULL));
    dsd_file_lock_release(lock);
    return status;
}

static int run(int argc, char** argv);

static dsd_test_process*
start_second(const char* part) {
    const char* const args[] = {SECOND, part, g_dir, NULL};
    dsd_test_process* second = dsd_test_process_start(run, args);
    assert(second != NULL);
    return second;
}

/* One try made by another process. */
static dsd_file_lock_status
second_probe(int shared) {
    const int code = dsd_test_process_wait(start_second(shared ? "probe-shared" : "probe-alone"));
    assert(code >= 0);
    return (dsd_file_lock_status)code;
}

static void
let_second_go(dsd_test_process* second) {
    assert(dsd_test_mark_set(g_dir, "let-go") == 0);
    assert(dsd_test_process_wait(second) == 0);
}

/* ---- the parts of the second process ---- */

/* Take the lock, say so, and keep it until told. */
static int
second_holds(int shared) {
    dsd_file_lock* lock = NULL;
    assert(try_lock(shared, &lock) == DSD_FILE_LOCK_OK);
    assert(dsd_test_mark_set(g_dir, "held") == 0);
    assert(dsd_test_mark_await(g_dir, "let-go") == 0);
    dsd_file_lock_release(lock);
    return 0;
}

static int
second_waits(void) {
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    assert(dsd_test_mark_set(g_dir, "waiting") == 0);
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(g_lock, 0, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    return 0;
}

/* Start a third program while the lock is held, which lives on when this one is killed. */
static int
second_holds_and_starts(void) {
    dsd_file_lock* lock = NULL;
    assert(try_lock(0, &lock) == DSD_FILE_LOCK_OK);
    dsd_test_process* third = start_second("live");
    assert(dsd_test_mark_await(g_dir, "third-lives") == 0);
    assert(dsd_test_mark_set(g_dir, "held") == 0);
    assert(dsd_test_mark_await(g_dir, "let-go") == 0);
    dsd_file_lock_release(lock);
    return dsd_test_process_wait(third);
}

static void
mark_name(char* out, size_t out_size, int i) {
    DSD_SNPRINTF(out, out_size, "mark%d", i);
}

static int
second_sets_marks(void) {
    for (int i = 0; i < COUNT_MARKS; i++) {
        char name[16];
        mark_name(name, sizeof name, i);
        assert(dsd_test_mark_set(g_dir, name) == 0);
    }
    return 0;
}

static int
second_lives(void) {
    assert(dsd_test_mark_set(g_dir, "third-lives") == 0);
    assert(dsd_test_mark_await(g_dir, "third-may-end") == 0);
    assert(dsd_test_mark_set(g_dir, "third-ended") == 0);
    return 0;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* The same with the lock on descriptor 0, or on one past 1023. */
static int
second_holds_and_starts_low(void) {
    assert(close(STDIN_FILENO) == 0);
    return second_holds_and_starts();
}

static int
second_holds_and_starts_high(void) {
    static int taken[1024]; /* every lower one, for as long as this process lives */
    size_t count = 0;
    do {
        assert(count < sizeof taken / sizeof taken[0]);
        taken[count] = dup(STDERR_FILENO);
        assert(taken[count] >= 0);
    } while (taken[count++] < 1023);
    return second_holds_and_starts();
}

/* Take the lock and split in two with fork(). The child holds the descriptor until told, and releases it itself first
   when @p child_releases. The parent releases when @p parent_releases, and otherwise ends with the lock taken. */
static int
second_forks(int parent_releases, int child_releases) {
    dsd_file_lock* lock = NULL;
    assert(try_lock(0, &lock) == DSD_FILE_LOCK_OK);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        if (child_releases) {
            dsd_file_lock_release(lock);
        }
        assert(dsd_test_mark_set(g_dir, "child-ready") == 0);
        assert(dsd_test_mark_await(g_dir, "child-may-end") == 0);
        _exit(0);
    }
    assert(dsd_test_mark_await(g_dir, "child-ready") == 0);
    if (!parent_releases && !child_releases) {
        _exit(0); /* the child is left behind with the descriptor */
    }
    if (parent_releases) {
        dsd_file_lock_release(lock);
        lock = NULL;
    }
    assert(dsd_test_mark_set(g_dir, "held") == 0);
    assert(dsd_test_mark_await(g_dir, "let-go") == 0);
    dsd_file_lock_release(lock);
    assert(dsd_test_mark_set(g_dir, "child-may-end") == 0);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
#endif

/* ---- adding to one counter ---- */

static int
read_number(const char* name) {
    char path[DSD_TEST_PATH_MAX];
    char text[32] = {0};
    path_in_dir(path, sizeof path, name);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    assert(fp != NULL);
    const size_t got = fread(text, 1, sizeof text - 1U, fp);
    assert(fclose(fp) == 0);
    int value = 0;
    assert(got > 0);
    for (size_t i = 0; i < got; i++) {
        assert(text[i] >= '0' && text[i] <= '9');
        value = (value * 10) + (text[i] - '0');
    }
    return value;
}

/* Emptied and written again: a reader without the lock can find nothing in it. */
static void
write_number(const char* name, int value) {
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, name);
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL);
    assert(DSD_FPRINTF(fp, "%d", value) > 0);
    assert(fclose(fp) == 0);
}

/* Adds alone; between two of them reads with the shared lock that both files say the same. */
static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    add_main(void* arg) {
    (void)arg;
    for (int i = 0; i < COUNT_ADDS; i++) {
        dsd_file_lock* lock = NULL;
        assert(dsd_file_lock_take(g_lock, 0, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
        const int value = read_number("count");
        write_number("count", value + 1);
        write_number("copy", value + 1);
        dsd_file_lock_release(lock);

        assert(dsd_file_lock_take(g_lock, 1, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
        assert(read_number("count") == read_number("copy"));
        dsd_file_lock_release(lock);
    }
    DSD_THREAD_RETURN;
}

static int
add_with_threads(void) {
    dsd_thread_t threads[COUNT_THREADS];
    for (size_t i = 0; i < COUNT_THREADS; i++) {
        assert(dsd_thread_create(&threads[i], add_main, NULL) == 0);
    }
    for (size_t i = 0; i < COUNT_THREADS; i++) {
        assert(dsd_thread_join(threads[i]) == 0);
    }
    return 0;
}

static int
second_probes_alone(void) {
    return (int)probe(0);
}

static int
second_probes_shared(void) {
    return (int)probe(1);
}

static int
second_holds_alone(void) {
    return second_holds(0);
}

static int
second_holds_shared(void) {
    return second_holds(1);
}

#if !DSD_PLATFORM_WIN_NATIVE
static int
second_forks_and_dies(void) {
    return second_forks(0, 0);
}

static int
second_forks_and_releases(void) {
    return second_forks(1, 0);
}

static int
second_forks_and_child_releases(void) {
    return second_forks(0, 1);
}
#endif

typedef struct {
    const char* name;
    int (*run)(void);
} named_run;

static const named_run k_parts[] = {
    {"probe-alone", second_probes_alone},
    {"probe-shared", second_probes_shared},
    {"hold-alone", second_holds_alone},
    {"hold-shared", second_holds_shared},
    {"wait", second_waits},
    {"hold-and-start", second_holds_and_starts},
    {"live", second_lives},
    {"marks", second_sets_marks},
    {"add", add_with_threads},
#if !DSD_PLATFORM_WIN_NATIVE
    {"hold-and-start-low", second_holds_and_starts_low},
    {"hold-and-start-high", second_holds_and_starts_high},
    {"fork-and-die", second_forks_and_dies},
    {"fork-and-release", second_forks_and_releases},
    {"fork-child-releases", second_forks_and_child_releases},
#endif
};

static int
second_main(const char* part) {
    for (size_t i = 0; i < sizeof k_parts / sizeof k_parts[0]; i++) {
        if (strcmp(part, k_parts[i].name) == 0) {
            return k_parts[i].run();
        }
    }
    return 99;
}

/* ---- the cases ---- */

static int
case_alone_against_all(void) {
    dsd_test_process* second = start_second("hold-alone");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    assert(probe(1) == DSD_FILE_LOCK_BUSY);
    let_second_go(second);

    dsd_file_lock* lock = NULL;
    assert(try_lock(0, &lock) == DSD_FILE_LOCK_OK);
    assert(second_probe(0) == DSD_FILE_LOCK_BUSY);
    assert(second_probe(1) == DSD_FILE_LOCK_BUSY);
    dsd_file_lock_release(lock);
    assert(second_probe(0) == DSD_FILE_LOCK_OK);
    return 0;
}

static int
case_shared_with_shared(void) {
    dsd_test_process* second = start_second("hold-shared");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    dsd_file_lock* lock = NULL;
    assert(try_lock(1, &lock) == DSD_FILE_LOCK_OK);
    assert(second_probe(1) == DSD_FILE_LOCK_OK);
    assert(second_probe(0) == DSD_FILE_LOCK_BUSY);
    let_second_go(second);
    assert(second_probe(0) == DSD_FILE_LOCK_BUSY); /* this process still holds its own */
    dsd_file_lock_release(lock);
    assert(second_probe(0) == DSD_FILE_LOCK_OK);
    return 0;
}

static int
case_deadline_ends(void) {
    dsd_test_process* second = start_second("hold-alone");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    /* The second one holds on until told, so to come back at all is to have given up; not before the time, though. */
    const uint64_t deadline_ns = dsd_time_monotonic_ns() + 100000000ULL;
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(g_lock, 0, deadline_ns, &lock) == DSD_FILE_LOCK_BUSY);
    assert(lock == NULL);
    assert(dsd_time_monotonic_ns() >= deadline_ns);
    /* A time gone by is one try. */
    assert(dsd_file_lock_take(g_lock, 1, 1, &lock) == DSD_FILE_LOCK_BUSY);
    let_second_go(second);
    assert(dsd_file_lock_take(g_lock, 0, 1, &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    return 0;
}

static int
case_deadline_succeeds(void) {
    dsd_file_lock* lock = NULL;
    assert(try_lock(0, &lock) == DSD_FILE_LOCK_OK);
    dsd_test_process* second = start_second("wait");
    assert(dsd_test_mark_await(g_dir, "waiting") == 0);
    dsd_file_lock_release(lock);
    assert(dsd_test_process_wait(second) == 0);
    return 0;
}

static int
case_holder_killed(void) {
    dsd_test_process* second = start_second("hold-alone");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    assert(dsd_test_process_kill(second) == 0);
    /* Windows promises no time for it, so this waits. */
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(g_lock, 0, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    return 0;
}

/* @p part takes the lock, starts a third program and is killed. */
static int
started_program_has_no_lock(const char* part) {
    dsd_test_process* second = start_second(part);
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    assert(dsd_test_process_kill(second) == 0);
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(g_lock, 0, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
    assert(!dsd_test_mark_is_set(g_dir, "third-ended")); /* the lock came free with the third program still there */
    dsd_file_lock_release(lock);
    assert(dsd_test_mark_set(g_dir, "third-may-end") == 0);
    assert(dsd_test_mark_await(g_dir, "third-ended") == 0);
    return 0;
}

static int
case_started_program(void) {
    return started_program_has_no_lock("hold-and-start");
}

/* A second process that is killed when it has ended leaves nothing behind here. */
static int
case_kill_after_end(void) {
#if DSD_PLATFORM_WIN_NATIVE
    DWORD before = 0;
    DWORD after = 0;
    for (int i = 0; i < 2; i++) { /* the first one also opens what this process keeps */
        assert(GetProcessHandleCount(GetCurrentProcess(), &before));
        dsd_test_process* second = start_second("probe-alone");
        Sleep(500); /* most likely ended by then; it is no fault if not */
        (void)dsd_test_process_kill(second);
        assert(GetProcessHandleCount(GetCurrentProcess(), &after));
    }
    assert(after == before);
#else
    int ends[2];
    char byte = 0;
    assert(pipe(ends) == 0);
    dsd_test_process* second = start_second("probe-alone");
    assert(close(ends[1]) == 0);
    assert(read(ends[0], &byte, 1) == 0); /* the end of the pipe: the second one has ended */
    assert(close(ends[0]) == 0);
    assert(dsd_test_process_kill(second) == -1);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
#endif
    return 0;
}

/* A mark that can be seen can be removed at once. Windows would not let go of a file its writer still has open. */
static int
case_marks(void) {
    const uint64_t give_up_ns = far_deadline();
    dsd_test_process* second = start_second("marks");
    for (int i = 0; i < COUNT_MARKS; i++) {
        char name[16];
        char path[DSD_TEST_PATH_MAX];
        mark_name(name, sizeof name, i);
        path_in_dir(path, sizeof path, name);
        while (!dsd_test_mark_is_set(g_dir, name)) {
            assert(dsd_time_monotonic_ns() < give_up_ns);
            dsd_thread_yield();
        }
        assert(dsd_remove_file(path) == 0);
    }
    assert(dsd_test_process_wait(second) == 0);
    return 0;
}

static int
case_threads(void) {
    /* Every acquisition has a handle of its own, so it makes no difference which thread asks. */
    dsd_file_lock* first = NULL;
    dsd_file_lock* other = NULL;
    assert(try_lock(0, &first) == DSD_FILE_LOCK_OK);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    assert(probe(1) == DSD_FILE_LOCK_BUSY);
    dsd_file_lock_release(first);

    assert(try_lock(1, &first) == DSD_FILE_LOCK_OK);
    assert(try_lock(1, &other) == DSD_FILE_LOCK_OK);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    dsd_file_lock_release(first);
    assert(probe(0) == DSD_FILE_LOCK_BUSY); /* releasing one leaves the other */
    assert(probe(1) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(other);
    assert(probe(0) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(NULL);
    return 0;
}

static int
case_counter(void) {
    write_number("count", 0);
    write_number("copy", 0);
    dsd_test_process* second = start_second("add");
    assert(add_with_threads() == 0);
    assert(dsd_test_process_wait(second) == 0);
    assert(read_number("count") == 2 * COUNT_THREADS * COUNT_ADDS);
    return 0;
}

static int
case_lock_file(void) {
    /* Made empty, with mode 0600, and left there. */
    assert(probe(0) == DSD_FILE_LOCK_OK);
    dsd_stat_t st;
    assert(dsd_stat_path(g_lock, &st) == 0);
    assert(dsd_stat_is_regular(&st) && st.st_size == 0);
#if !DSD_PLATFORM_WIN_NATIVE
    if (!dsd_test_fs_keeps_modes(g_dir)) {
        return dsd_test_not_checked("the lock file's mode: this file system keeps none");
    }
    assert((st.st_mode & 0777) == 0600);
#endif
    return 0;
}

/* Taking the lock on @p path is refused, with a reason and nothing to release. */
static void
expect_refused(const char* path, int shared) {
    dsd_file_lock* lock = NULL;
    errno = 0;
    assert(dsd_file_lock_take(path, shared, 0, &lock) == DSD_FILE_LOCK_FAILED);
    assert(lock == NULL);
    assert(errno != 0);
}

static int
case_refused_paths(void) {
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, "folder");
    assert(dsd_mkdir(path, 0700) == 0);
    expect_refused(path, 0);
    expect_refused(path, 1);
    path_in_dir(path, sizeof path, "missing/lock");
    expect_refused(path, 0);
    expect_refused("", 0);
    expect_refused(NULL, 0);
    assert(dsd_file_lock_take(g_lock, 0, 0, NULL) == DSD_FILE_LOCK_FAILED);
    assert(dsd_path_exists_nofollow(g_lock) == 0);
#if DSD_PLATFORM_WIN_NATIVE
    expect_refused("NUL", 0);
#endif
    return 0;
}

static int
case_link(void) {
    char target[DSD_TEST_PATH_MAX];
    path_in_dir(target, sizeof target, "target");
    if (!dsd_test_make_link(target, g_lock, 0)) {
        return dsd_test_not_checked("links: none can be made here");
    }
    expect_refused(g_lock, 0);
    assert(dsd_path_exists_nofollow(target) == 0); /* not made through the link */
    assert(dsd_test_mark_set(g_dir, "target") == 0);
    expect_refused(g_lock, 0);
    expect_refused(g_lock, 1);
    return 0;
}

#if DSD_PLATFORM_WIN_NATIVE
static int
case_held_file_stays(void) {
    char moved[DSD_TEST_PATH_MAX];
    path_in_dir(moved, sizeof moved, "moved");
    dsd_test_process* second = start_second("hold-shared");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(dsd_remove_file(g_lock) != 0);
    assert(dsd_rename_noreplace(g_lock, moved, NULL) != 0);
    assert(probe(0) == DSD_FILE_LOCK_BUSY);
    let_second_go(second);
    assert(dsd_remove_file(g_lock) == 0);
    return 0;
}
#else
static int
case_fifo(void) {
    if (mkfifo(g_lock, 0600) != 0) {
        assert(dsd_test_errno_is_unsupported(errno));
        return dsd_test_not_checked("a FIFO: none can be made here");
    }
    expect_refused(g_lock, 0);
    expect_refused(g_lock, 1);
    return 0;
}

static int
case_started_program_low(void) {
    return started_program_has_no_lock("hold-and-start-low");
}

static int
case_started_program_high(void) {
    struct rlimit limit;
    assert(getrlimit(RLIMIT_NOFILE, &limit) == 0);
    if (limit.rlim_cur < 1200U) {
        if (limit.rlim_max < 1200U) {
            return dsd_test_not_checked("descriptors past 1023: the limit is lower");
        }
        limit.rlim_cur = 1200U;
        assert(setrlimit(RLIMIT_NOFILE, &limit) == 0);
    }
    return started_program_has_no_lock("hold-and-start-high");
}

static int
case_holder_stopped(void) {
    dsd_test_process* second = start_second("hold-alone");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(dsd_test_process_stop(second) == 0);
    const dsd_file_lock_status stopped = probe(0);
    assert(dsd_test_process_continue(second) == 0); /* before anything can end this test */
    assert(stopped == DSD_FILE_LOCK_BUSY);
    let_second_go(second);
    assert(probe(0) == DSD_FILE_LOCK_OK);
    return 0;
}

static int
case_fork_parent_dies(void) {
    assert(dsd_test_process_wait(start_second("fork-and-die")) == 0);
    assert(probe(1) == DSD_FILE_LOCK_BUSY); /* the child left behind shares it */
    assert(dsd_test_mark_set(g_dir, "child-may-end") == 0);
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(g_lock, 0, far_deadline(), &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    return 0;
}

static int
case_fork_parent_releases(void) {
    dsd_test_process* second = start_second("fork-and-release");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(probe(0) == DSD_FILE_LOCK_OK); /* though the child still has the descriptor */
    let_second_go(second);
    return 0;
}

static int
case_fork_child_releases(void) {
    dsd_test_process* second = start_second("fork-child-releases");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(probe(0) == DSD_FILE_LOCK_BUSY); /* the parent's lock is not the child's to free */
    let_second_go(second);
    assert(probe(0) == DSD_FILE_LOCK_OK);
    return 0;
}

static int
case_deleted_by_hand(void) {
    dsd_test_process* second = start_second("hold-alone");
    assert(dsd_test_mark_await(g_dir, "held") == 0);
    assert(unlink(g_lock) == 0);
    /* The documented limit: a new file, and a second holder. Between those who come from here on it is a lock again. */
    dsd_file_lock* lock = NULL;
    assert(try_lock(0, &lock) == DSD_FILE_LOCK_OK);
    assert(second_probe(0) == DSD_FILE_LOCK_BUSY);
    let_second_go(second);
    assert(second_probe(0) == DSD_FILE_LOCK_BUSY); /* the old holder's release did not free this one */
    dsd_file_lock_release(lock);
    assert(second_probe(0) == DSD_FILE_LOCK_OK);
    return 0;
}
#endif

static const named_run k_cases[] = {
    {"alone_against_all", case_alone_against_all},
    {"shared_with_shared", case_shared_with_shared},
    {"deadline_ends", case_deadline_ends},
    {"deadline_succeeds", case_deadline_succeeds},
    {"holder_killed", case_holder_killed},
    {"started_program", case_started_program},
    {"kill_after_end", case_kill_after_end},
    {"marks", case_marks},
    {"threads", case_threads},
    {"counter", case_counter},
    {"lock_file", case_lock_file},
    {"refused_paths", case_refused_paths},
    {"link", case_link},
#if DSD_PLATFORM_WIN_NATIVE
    {"held_file_stays", case_held_file_stays},
#else
    {"fifo", case_fifo},
    {"started_program_low", case_started_program_low},
    {"started_program_high", case_started_program_high},
    {"holder_stopped", case_holder_stopped},
    {"fork_parent_dies", case_fork_parent_dies},
    {"fork_parent_releases", case_fork_parent_releases},
    {"fork_child_releases", case_fork_child_releases},
    {"deleted_by_hand", case_deleted_by_hand},
#endif
};

static int
run_case(const named_run* test) {
    assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_file_lock") != NULL);
    path_in_dir(g_lock, sizeof g_lock, "lock");
    const int has_locks = dsd_test_fs_has_locks(g_dir);
    assert((probe(0) == DSD_FILE_LOCK_UNSUPPORTED) == !has_locks);
    assert(dsd_remove_file(g_lock) == 0);
    const int rc = has_locks ? test->run() : dsd_test_not_checked("locks: this file system has none");
    static const char* const k_left[] = {"lock",    "moved",       "target",        "held",        "let-go",
                                         "waiting", "third-lives", "third-may-end", "third-ended", "count",
                                         "copy",    "child-ready", "child-may-end", NULL};
    char folder[DSD_TEST_PATH_MAX];
    path_in_dir(folder, sizeof folder, "folder");
    (void)dsd_test_rmdir(folder);
    assert(dsd_test_remove_temp_dir(g_dir, k_left) == 0);
    return rc;
}

/* main(), and what a second process comes to. */
static int
run(int argc, char** argv) {
    if (argc == 4 && strcmp(argv[1], SECOND) == 0) {
        DSD_SNPRINTF(g_dir, sizeof g_dir, "%s", argv[3]);
        path_in_dir(g_lock, sizeof g_lock, "lock");
        return second_main(argv[2]);
    }
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) == 0) {
            return run_case(&k_cases[i]);
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

int
main(int argc, char** argv) {
    return run(argc, argv);
}
