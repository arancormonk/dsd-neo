// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Two programs of one user on the managed files (dsd-neo/core/managed_share.h), as real processes. One case per run,
 * named by the first argument; "--second <part> <folder> <word>" is how a case starts this program again. A case the
 * file system cannot show ends with 77, which CTest reports as skipped.
 *
 * managed_share.c is built for this test to call test_lock_take() for dsd_file_lock_take() (tests/CMakeLists.txt), so
 * that each try for a lock is seen with how long it may take: that the thread that decodes never waits is told by that,
 * not by a clock.
 */

#include <assert.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif

#include "file_system_probe.h"
#include "managed_folder.h"
#include "managed_lock_seam.h"
#include "second_process.h"
#include "test_env.h"
#include "test_support.h"

#undef dsd_file_lock_take
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

#define SECOND "--second"

enum { k_slots = 64 };

static atomic_int g_waits; /* how often a lock was asked for with a deadline */
static int g_no_locks;     /* the file system has none */
static int g_lock_error;   /* a lock fails with this */

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (deadline_ns != 0U) {
        (void)atomic_fetch_add(&g_waits, 1);
    }
    if (g_no_locks) {
        *out = NULL;
        errno = ENOTSUP;
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
    if (g_lock_error != 0) {
        *out = NULL;
        errno = g_lock_error;
        return DSD_FILE_LOCK_FAILED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

/* Whether nobody holds slot @p number. */
static int
slot_is_free(int number) {
    char name[64];
    dsd_file_lock* lock = NULL;
    DSD_SNPRINTF(name, sizeof name, "library.sessions" SEP "%02d.lock", number);
    const dsd_file_lock_status status = dsd_file_lock_take(in_dir(name), 0, 0U, &lock);
    dsd_file_lock_release(lock);
    assert(status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY);
    return status == DSD_FILE_LOCK_OK;
}

/* Wait until the slots of the programs that have ended are free: Windows lets go of them only some time after. */
static void
await_slots(void) {
    const uint64_t limit_ns = dsd_realtime_mono_ns() + UINT64_C(60000000000);
    for (int number = 1; number <= 2; number++) {
        char name[64];
        dsd_file_lock* lock = NULL;
        DSD_SNPRINTF(name, sizeof name, "library.sessions" SEP "%02d.lock", number);
        assert(dsd_file_lock_take(in_dir(name), 0, limit_ns, &lock) == DSD_FILE_LOCK_OK);
        dsd_file_lock_release(lock);
    }
}

static dsd_managed_status
claim(const char* path) {
    dsd_file_lock* lock = NULL;
    const dsd_managed_status status = dsd_managed_claim(&path, 1U, &lock);
    assert((status == DSD_MANAGED_OK) || lock == NULL);
    dsd_file_lock_release(lock);
    return status;
}

/* Whether @p paths are taken for a command, @p command then. */
static int
reserve(const char* const* paths, size_t count, dsd_managed_command** command) {
    const int rc = dsd_managed_reserve(paths, count, NULL, command);
    assert(rc == 0 || (rc == -1 && *command == NULL && dsd_managed_refusal()[0] != '\0'));
    return rc == 0;
}

/* The same for one that is given up at once. */
static int
reserved(const char* const* paths, size_t count) {
    dsd_managed_command* command = NULL;
    const int yes = reserve(paths, count, &command);
    dsd_managed_unreserve(command);
    return yes;
}

static int run(int argc, char** argv);

static dsd_test_process*
start_second(const char* part, const char* word) {
    const char* const args[] = {SECOND, part, g_marks, word, NULL};
    dsd_test_process* second = dsd_test_process_start(run, args);
    assert(second != NULL);
    return second;
}

static void
let_go(dsd_test_process* second) {
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    assert(dsd_test_process_wait(second) == 0);
    dsd_test_mark_clear(g_marks, "let-go");
}

/* Hold the lock between the programs in another process until let_go(). */
static dsd_test_process*
start_holder(void) {
    dsd_test_mark_clear(g_marks, "held");
    dsd_test_process* second = start_second("hold-lock", "");
    assert(dsd_test_mark_await(g_marks, "held") == 0);
    return second;
}

/* ---- the parts of the second process ---- */

static int
second_holds_lock(void) {
    dsd_file_lock* lock = NULL;
    assert(dsd_file_lock_take(in_dir("library.lock"), 0, dsd_time_monotonic_ns() + 60000000000ULL, &lock)
           == DSD_FILE_LOCK_OK);
    assert(dsd_test_mark_set(g_marks, "held") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    dsd_file_lock_release(lock);
    return 0;
}

/* A session that uses the file @p word and has narrowed its lease. */
static int
second_uses(const char* word) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(in_dir(word)) == 1);
    assert(dsd_managed_use_profile("prof_2") == 1);
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_test_mark_set(g_marks, "uses") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    dsd_managed_session_end();
    return 0;
}

/* Whether anybody uses anything, asked as it has to be. */
static int
anybody_uses(void) {
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_lock(0, dsd_time_monotonic_ns() + 60000000000ULL, &lock) == DSD_MANAGED_OK);
    const int uses = dsd_managed_anybody_uses();
    dsd_file_lock_release(lock);
    assert(uses == (dsd_managed_refusal()[0] != '\0'));
    return uses;
}

static int
second_asks(void) {
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED && anybody_uses());
    assert(strncmp(dsd_managed_refusal(), "in use by the terminal program", 30U) == 0 && !dsd_managed_refused_by_own());
    return 0;
}

/* A session with a decryption profile and no file. */
static int
second_uses_profile(void) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use_profile("prof_2") == 1 && dsd_managed_session_narrow() == 0);
    assert(dsd_test_mark_set(g_marks, "uses") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    dsd_managed_session_end();
    return 0;
}

static int
second_starts(void) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_test_mark_set(g_marks, "uses") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
    return 0; /* without a word: its slot is free then */
}

/* One of many programs: take a slot, say so, and keep it. */
static int
second_runs(const char* word) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    char* end = NULL;
    assert(!slot_is_free((int)strtol(word + 3, &end, 10)) && *end == '\0');
    assert(dsd_test_mark_set(g_marks, word) == 0);
    assert(dsd_test_mark_await(g_marks, strcmp(word, "up-1") == 0 ? "first-may-end" : "let-go") == 0);
    return 0;
}

/* Make a folder of generated files and use one, then say so with the folder's name and wait to be killed. */
static int
second_generates(void) {
    char dir[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED && lease_is(1, ""));
    dsd_managed_session_begin();
    for (int i = 0; i < 2; i++) {
        assert(dsd_managed_session_dir(dir, sizeof dir) == 0);
        assert(dsd_test_path_join(path, sizeof path, dir, "targets.csv") == 0);
        put(path, i == 0 ? "one\n" : "two\n");
        assert(dsd_managed_use(path) == 1);
    }
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_test_mark_set(g_marks, "generated") == 0);
    (void)dsd_test_mark_await(g_marks, "never");
    return 1;
}

static void check_read_only(const char* why);

/* A program whose lock fails with the error @p word. */
static int
second_has_no_right(const char* word) {
    static const struct {
        const char* name;
        int error;
    } k_errors[] = {{"EACCES", EACCES}, {"EPERM", EPERM}, {"EROFS", EROFS}};

    g_lock_error = EIO;
    for (size_t i = 0; i < sizeof k_errors / sizeof k_errors[0]; i++) {
        g_lock_error = strcmp(word, k_errors[i].name) == 0 ? k_errors[i].error : g_lock_error;
    }
    if (g_lock_error == EIO) {
        assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_BROKEN);
    } else {
        check_read_only("read-only: this user may not write there (");
    }
    return 0;
}

static int
second_main(const char* part, const char* word) {
    if (strcmp(part, "hold-lock") == 0) {
        return second_holds_lock();
    }
    if (strcmp(part, "use") == 0) {
        return second_uses(word);
    }
    if (strcmp(part, "use-later") == 0) {
        assert(dsd_test_mark_await(g_marks, "use") == 0);
        return second_uses(word);
    }
    if (strcmp(part, "use-profile") == 0) {
        return second_uses_profile();
    }
    if (strcmp(part, "ask") == 0) {
        return second_asks();
    }
    if (strcmp(part, "start") == 0) {
        return second_starts();
    }
    if (strcmp(part, "run") == 0) {
        return second_runs(word);
    }
    if (strcmp(part, "no-right") == 0) {
        return second_has_no_right(word);
    }
    return strcmp(part, "generate") == 0 ? second_generates() : 2;
}

/* ---- the cases ---- */

/* Nothing is asked, noted, written or waited for before dsd_managed_share(). */
static int
case_unshared(void) {
    const char* path = in_dir("imports" SEP "a.csv");
    char dir[DSD_TEST_PATH_MAX];
    put(path, "a\n");
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_is_shared() == 0);
    assert(dsd_managed_claim(&path, 1U, &lock) == DSD_MANAGED_OK && lock == NULL);
    dsd_managed_session_begin();
    assert(dsd_managed_use(path) == 0 && dsd_managed_use_profile("prof_1") == 0);
    dsd_managed_command* command = NULL;
    assert(dsd_managed_reserve(&path, 1U, path, &command) == 0 && command == NULL);
    assert(dsd_managed_command_holds(command) == 1);
    dsd_managed_command_runs(command);
    dsd_managed_unreserve(command);
    dsd_managed_tidy();
    dsd_managed_session_running(1);
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_managed_session_dir(dir, sizeof dir) == -1);
    assert(dsd_managed_is_session_file(path) == 0);
    /* Chosen while it was absent, and there now: replaced all the same. */
    const char* fresh = in_dir("imports" SEP "new.csv");
    dsd_managed_choose(fresh);
    put(fresh, "somebody else's\n");
    put(in_dir("imports" SEP "tmp"), "mine\n");
    assert(dsd_managed_replace_chosen(in_dir("imports" SEP "tmp"), fresh) == 0 && holds(fresh, "mine\n"));
    dsd_managed_session_end();
    assert(atomic_load(&g_waits) == 0);
    assert(dsd_path_exists_nofollow(in_dir("library.lock")) == 0);
    assert(dsd_path_exists_nofollow(in_dir("library.sessions")) == 0);
    return 0;
}

typedef struct {
    const char* path;
    int answer;
} other_thread;

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    other_thread_uses(void* arg) {
    other_thread* other = (other_thread*)arg;
    other->answer = dsd_managed_use(other->path);
    DSD_THREAD_RETURN;
}

/* What the lease reads at each step of a session, however a path is spelled. */
static int
case_lease(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    put(a, "a\n");
    put(in_dir("imports" SEP "sub" SEP "b.csv"), "b\n");
    put(in_dir("outside.csv"), "o\n");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    assert(lease_is(1, ""));
    dsd_managed_session_begin();
    assert(lease_is(1, "*|"));
    assert(dsd_managed_use(a) == 1);
    assert(dsd_managed_use(in_dir("outside.csv")) == 0);
    assert(dsd_managed_use(in_dir("no-folder" SEP "x.csv")) == 0);
    /* Another thread's check is no use of the session's. */
    other_thread other = {in_dir("imports" SEP "sub" SEP "b.csv"), 7};
    dsd_thread_t thread;
    assert(dsd_thread_create(&thread, other_thread_uses, &other) == 0);
    assert(dsd_thread_join(thread) == 0);
    assert(other.answer == 0);
    /* A file a start's builder only looked up is on the narrowed lease too, there or not. */
    assert(dsd_managed_use(in_dir("library" SEP "decryption" SEP "missing.csv")) == 1);
    assert(lease_is(1, "*|"));
    assert(dsd_managed_session_narrow() == 0);
    assert(lease_is(1, "imports/a.csv|library/decryption/missing.csv|"));
    /* One more, and the others in other words. */
    assert(dsd_managed_use(in_dir("library" SEP ".." SEP "imports" SEP "." SEP "sub" SEP "b.csv")) == 1);
    assert(dsd_managed_use(in_dir("imports" SEP "sub" SEP ".." SEP "a.csv")) == 1);
    assert(dsd_managed_use_profile("prof_1") == 1);
    assert(lease_is(1, "imports/a.csv|library/decryption/missing.csv|imports/sub/b.csv|//profile/prof_1|"));
    dsd_managed_session_end();
    assert(lease_is(1, ""));
    assert(dsd_managed_use(a) == 0);
    return 0;
}

/* A config folder and an imports folder that are links, and another name for the first. */
static int
case_links(void) {
    char real[DSD_TEST_PATH_MAX];
    char other[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(real, sizeof real, g_marks, "elsewhere") == 0);
    assert(dsd_test_path_join(other, sizeof other, g_marks, "other-name") == 0);
    assert(dsd_mkdir(real, 0700) == 0);
    assert(dsd_test_rmdir(in_dir("imports" SEP "sub")) == 0 && dsd_test_rmdir(in_dir("imports")) == 0);
    if (!dsd_test_make_link(real, in_dir("imports"), 1) || !dsd_test_make_link(g_dir, other, 1)) {
        return dsd_test_not_checked("a folder behind a link: none can be made here");
    }
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, real, "a.csv") == 0);
    put(path, "a\n");
    assert(dsd_managed_share(other, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_managed_use(path) == 1);
    assert(dsd_managed_use(in_dir("imports" SEP "a.csv")) == 1);
    assert(lease_is(1, "imports/a.csv|"));
    /* The folder the link leads to is the managed one: asking for it takes the lock. */
    const char* folder = real;
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_claim(&folder, 1U, &lock) == DSD_MANAGED_OK && lock != NULL);
    dsd_file_lock_release(lock);
    return 0;
}

/* A link outside the managed folders to a file in them: opened, it is that file; written, it is a file of its own. */
static int
case_link_to_file(void) {
#ifdef _WIN32
    return dsd_test_not_checked("a link elsewhere to a managed file: it is not followed on Windows");
#else
    char name[DSD_TEST_PATH_MAX];
    char nowhere[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(name, sizeof name, g_marks, "link.csv") == 0);
    assert(dsd_test_path_join(nowhere, sizeof nowhere, g_marks, "nowhere.csv") == 0);
    put(in_dir("imports" SEP "a.csv"), "a\n");
    if (!dsd_test_make_link(in_dir("imports" SEP "a.csv"), name, 0)) {
        return dsd_test_not_checked("a link to a managed file: none can be made here");
    }
    assert(dsd_test_make_link(in_dir("gone.csv"), nowhere, 0));
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_managed_use(nowhere) == 0);
    assert(dsd_managed_use(name) == 1);
    assert(lease_is(1, "imports/a.csv|"));
    const char* link = name;
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_claim(&link, 1U, &lock) == DSD_MANAGED_OK && lock == NULL);
    return 0;
#endif
}

/* A file another program uses is not changed; one it does not use is. */
static int
case_in_use(void) {
    put(in_dir("imports" SEP "sub" SEP "a.csv"), "a\n");
    put(in_dir("imports" SEP "b.csv"), "b\n");
    dsd_test_process* second = start_second("use", "imports" SEP "sub" SEP "a.csv");
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    assert(claim(in_dir("imports" SEP "sub" SEP "a.csv")) == DSD_MANAGED_IN_USE);
    assert(strcmp(dsd_managed_refusal(), "in use by the terminal program") == 0);
    assert(claim(in_dir("imports" SEP "b.csv")) == DSD_MANAGED_OK && dsd_managed_refusal()[0] == '\0');
    assert(claim(in_dir("imports" SEP "sub")) == DSD_MANAGED_IN_USE); /* a folder with it inside */
    assert(claim(in_dir("imports" SEP "su")) == DSD_MANAGED_OK);
    assert(claim(DSD_MANAGED_PROFILE "prof_2") == DSD_MANAGED_IN_USE);
    assert(claim(DSD_MANAGED_PROFILE "prof_") == DSD_MANAGED_OK);
    assert(claim(in_dir("elsewhere.csv")) == DSD_MANAGED_OK);
    /* All or none. */
    const char* both[] = {in_dir("imports" SEP "b.csv"), in_dir("imports" SEP "sub" SEP "a.csv")};
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_claim(both, 2U, &lock) == DSD_MANAGED_IN_USE && lock == NULL);
    /* A second name for the file is the file. */
    if (dsd_hard_link(in_dir("imports" SEP "sub" SEP "a.csv"), in_dir("imports" SEP "twin.csv")) == 0) {
        assert(claim(in_dir("imports" SEP "twin.csv")) == DSD_MANAGED_IN_USE);
    }
    /* Gone, it is still told by its name, whatever its case; another name that is not there is not it. */
    assert(dsd_remove_file(in_dir("imports" SEP "sub" SEP "a.csv")) == 0);
    assert(claim(in_dir("imports" SEP "sub" SEP "A.csv")) == DSD_MANAGED_IN_USE);
    assert(claim(in_dir("imports" SEP "sub" SEP "c.csv")) == DSD_MANAGED_OK);
    assert(claim(in_dir("imports" SEP "b.csv")) == DSD_MANAGED_OK);
    let_go(second);
    assert(claim(in_dir("imports" SEP "sub" SEP "a.csv")) == DSD_MANAGED_OK);
    return 0;
}

/* A program that runs and uses nothing is not in the way; a session of either with one file, a profile alone, or a
   start is. */
static int
case_anybody_uses(void) {
    static const char* const k_parts[] = {"use", "use-profile", "start"};
    assert(dsd_managed_anybody_uses() == 1); /* nobody can tell yet */
    for (size_t i = 0; i < 3U; i++) {
        dsd_test_mark_clear(g_marks, "uses");
        dsd_test_process* second = start_second(k_parts[i], "imports" SEP "a.csv");
        assert(dsd_test_mark_await(g_marks, "uses") == 0);
        dsd_test_process* asks = start_second("ask", "");
        assert(dsd_test_process_wait(asks) == 0);
        let_go(second);
    }
    await_slots();
    dsd_test_process* idle = start_second("run", "up-1");
    assert(dsd_test_mark_await(g_marks, "up-1") == 0);
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED && !anybody_uses());
    assert(dsd_test_mark_set(g_marks, "first-may-end") == 0 && dsd_test_process_wait(idle) == 0);
    dsd_test_mark_clear(g_marks, "first-may-end");
    dsd_managed_session_begin();
    assert(anybody_uses() && dsd_managed_refused_by_own());
    assert(dsd_managed_session_narrow() == 0 && !anybody_uses());
    assert(dsd_managed_use_profile("prof_1") == 1 && anybody_uses());
    assert(strcmp(dsd_managed_refusal(), "in use by the desktop window") == 0);
    dsd_managed_session_end();
    assert(!anybody_uses());
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0 && dsd_managed_use(in_dir("imports" SEP "a.csv")) == 1 && anybody_uses());
    dsd_managed_session_end();
    /* A try that the other programs leave no room for has begun nothing, and the next one is a session like any. */
    dsd_file_lock* theirs = NULL;
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_managed_lock(0, UINT64_MAX, &theirs) == DSD_MANAGED_OK);
    assert(dsd_managed_session_try_begin(0) == -1 && dsd_managed_refusal()[0] != '\0');
    assert(dsd_managed_session_dir(dir, sizeof dir) == -1);
    dsd_file_lock_release(theirs);
    assert(!anybody_uses() && dsd_managed_session_try_begin(0) == 0 && anybody_uses());
    dsd_managed_session_end();
    assert(!anybody_uses());
    return 0;
}

/* While a program starts, every file is its; one whose lease cannot be read counts so as well. */
static int
case_starting(void) {
    dsd_test_process* second = start_second("start", "");
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED && lease_is(2, ""));
    const char* path = in_dir("imports" SEP "a.csv");
    assert(claim(path) == DSD_MANAGED_IN_USE);
    assert(strcmp(dsd_managed_refusal(), "in use by the terminal program, which is starting; try again") == 0);
    assert(claim(DSD_MANAGED_PROFILE "any") == DSD_MANAGED_IN_USE);
    const char* lease = in_dir("library.sessions" SEP "01" SEP "files");
    FILE* fp = dsd_fopen_private(lease, "wb");
    assert(fp != NULL && fwrite("terminal program\0imports/b.c", 1U, 28U, fp) == 28U && fclose(fp) == 0);
    assert(claim(path) == DSD_MANAGED_IN_USE); /* cut short */
    assert(strcmp(dsd_managed_refusal(), "in use by another program") == 0);
    assert(dsd_remove_file(lease) == 0);
    assert(claim(path) == DSD_MANAGED_IN_USE); /* gone */
    let_go(second);
    assert(claim(path) == DSD_MANAGED_OK);
    return 0;
}

/* A killed program uses nothing. What it generated stays while a third program reads from it, though the slot has a new
   owner by then, and goes when nobody does. */
static int
case_generated(void) {
    dsd_test_process* maker = start_second("generate", "");
    assert(dsd_test_mark_await(g_marks, "generated") == 0);
    const char* one = in_dir("library.sessions" SEP "01" SEP "1" SEP "targets.csv");
    const char* two = in_dir("library.sessions" SEP "01" SEP "2" SEP "targets.csv");
    assert(holds(one, "one\n") && holds(two, "two\n"));
    dsd_test_process* reader = start_second("use", "library.sessions" SEP "01" SEP "1" SEP "targets.csv");
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
    assert(dsd_test_process_kill(maker) == 0);
    /* The killed program's lease is worth nothing, and its slot goes to the next one. */
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED && lease_is(1, ""));
    assert(holds(one, "one\n"));
    assert(dsd_path_exists_nofollow(in_dir("library.sessions" SEP "01" SEP "2")) == 0);
    dsd_managed_session_begin();
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_managed_session_dir(dir, sizeof dir) == 0);
    assert(dsd_managed_is_session_file(one) && !dsd_managed_is_session_file(in_dir("imports" SEP "a.csv")));
    assert(strcmp(dir + strlen(dir) - 1, "2") == 0); /* never the one still read from */
    dsd_managed_session_end();
    assert(holds(one, "one\n") && dsd_path_exists_nofollow(dir) == 0);
    let_go(reader);
    dsd_managed_session_begin();
    dsd_managed_session_end();
    assert(dsd_path_exists_nofollow(in_dir("library.sessions" SEP "01" SEP "1")) == 0);
    return 0;
}

/* 64 programs have a slot. The 65th runs, but uses no managed file, until one has ended. */
static int
case_many(void) {
    dsd_test_process* others[k_slots];
    char name[16];
    for (int i = 0; i < k_slots; i++) {
        DSD_SNPRINTF(name, sizeof name, "up-%d", i + 1);
        others[i] = start_second("run", name);
        assert(dsd_test_mark_await(g_marks, name) == 0); /* one after another: at once, some would wait too long */
        dsd_test_mark_clear(g_marks, name);
    }
    const char* a = in_dir("imports" SEP "a.csv");
    put(a, "a\n");
    put(in_dir("outside.csv"), "o\n");
    char dir[DSD_TEST_PATH_MAX];
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    errno = 0;
    assert(dsd_managed_use(a) == -1 && errno == EBUSY);
    assert(strcmp(dsd_managed_refusal(), "not protected: 64 programs run already") == 0);
    assert(dsd_managed_use(in_dir("outside.csv")) == 0);
    assert(!reserved(&a, 1U) && dsd_managed_session_dir(dir, sizeof dir) == -1);
    assert(dsd_managed_session_narrow() == 0);
    dsd_managed_session_end();
    assert(claim(a) == DSD_MANAGED_OK); /* it still sees that nobody uses it */
    assert(dsd_test_mark_set(g_marks, "first-may-end") == 0);
    assert(dsd_test_process_wait(others[0]) == 0);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1);
    dsd_managed_session_end();
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    for (int i = 1; i < k_slots; i++) {
        assert(dsd_test_process_wait(others[i]) == 0);
    }
    return 0;
}

/* The thread that decodes tries once, whatever it asks. Everybody else may wait. */
static int
case_decoding(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    const char* b = in_dir("imports" SEP "b.csv");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1 && dsd_managed_session_narrow() == 0);
    dsd_managed_session_running(1);
    dsd_test_process* holder = start_holder();
    atomic_store(&g_waits, 0);
    assert(dsd_managed_use(a) == 1); /* on the lease already: nothing to ask for */
    errno = 0;
    assert(dsd_managed_use(b) == -1 && errno == EBUSY);
    assert(strcmp(dsd_managed_refusal(), "locked by another program; try again") == 0);
    assert(claim(b) == DSD_MANAGED_BUSY);
    assert(atomic_load(&g_waits) == 0);
    let_go(holder);
    assert(lease_is(1, "imports/a.csv|"));
    assert(dsd_managed_use(b) == 1 && lease_is(1, "imports/a.csv|imports/b.csv|"));
    assert(atomic_load(&g_waits) == 0);
    dsd_managed_session_running(0);
    assert(claim(b) == DSD_MANAGED_OK && atomic_load(&g_waits) == 1);
    return 0;
}

/* "*" does not outlive a start that cannot narrow it: the start is refused, and refused it uses nothing. */
static int
case_not_narrowed(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1);
    dsd_test_process* holder = start_holder();
    assert(dsd_managed_session_narrow() == -1);
    assert(lease_is(1, "*|"));
    let_go(holder);
    dsd_managed_session_end();
    assert(lease_is(1, ""));
    /* A lock that was busy at the beginning: each file asks for itself. */
    holder = start_holder();
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == -1);
    let_go(holder);
    assert(lease_is(1, ""));
    assert(dsd_managed_use(a) == 1 && lease_is(1, "imports/a.csv|"));
    assert(dsd_managed_session_narrow() == 0);
    return 0;
}

/* A session knows from its beginning whether every file counts as used, and if not why. */
static int
case_begin_told(void) {
    char moved[DSD_TEST_PATH_MAX];
    const char* slot = in_dir("library.sessions" SEP "01");
    DSD_SNPRINTF(moved, sizeof moved, "%s.moved", slot);
    assert(dsd_managed_session_begin() == 0); /* nothing is shared */
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_test_process* holder = start_holder();
    assert(dsd_managed_session_begin() == -1);
    assert(strcmp(dsd_managed_refusal(), "locked by another program; try again") == 0);
    let_go(holder);
    assert(dsd_managed_session_begin() == -1); /* it goes on as it is */
    assert(strcmp(dsd_managed_refusal(), "not protected as a whole") == 0 && lease_is(1, ""));
    dsd_managed_session_end();
    assert(rename(slot, moved) == 0); /* nothing can be put in it now */
    assert(dsd_managed_session_begin() == -1);
    assert(strstr(dsd_managed_refusal(), "not protected: what is used cannot be written (") == dsd_managed_refusal());
    dsd_managed_session_end();
    assert(rename(moved, slot) == 0);
    assert(dsd_managed_session_begin() == 0 && lease_is(1, "*|"));
    assert(dsd_managed_session_begin() == 0 && dsd_managed_refusal()[0] == '\0');
    assert(dsd_managed_session_narrow() == 0 && dsd_managed_session_begin() == -1);
    return 0;
}

/* The session ended while the lock was busy: the slot is let go, so nobody is kept out, though the lease still names
   its files; and the next session takes a slot again. */
static int
case_idle(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    /* Started before this one shares: fork() would hand that on. */
    dsd_test_process* second = start_second("use-later", "imports" SEP "b.csv");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1 && dsd_managed_session_narrow() == 0);
    assert(!slot_is_free(1));
    dsd_test_process* holder = start_holder();
    dsd_managed_session_end();
    assert(slot_is_free(1) && lease_is(1, "imports/a.csv|"));
    let_go(holder);
    assert(dsd_test_mark_set(g_marks, "use") == 0); /* it takes the free slot */
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
    assert(lease_is(1, "imports/b.csv|//profile/prof_2|"));
    dsd_managed_session_begin();
    assert(!slot_is_free(2) && lease_is(2, "*|"));
    let_go(second);
    return 0;
}

/* A lease that cannot be written, once with files on it and once with "*". */
static int
case_not_written(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    const char* b = in_dir("imports" SEP "b.csv");
    const char* slot = in_dir("library.sessions" SEP "01");
    char moved[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(moved, sizeof moved, "%s.moved", slot);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1 && dsd_managed_session_narrow() == 0);
    assert(rename(slot, moved) == 0); /* nothing can be put in it now */
    assert(dsd_managed_use(b) == -1 && dsd_managed_use(a) == 1);
    assert(strstr(dsd_managed_refusal(), "cannot be written") == NULL); /* a's answer was yes */
    assert(!reserved(&b, 1U) && strstr(dsd_managed_refusal(), "cannot be written") != NULL);
    assert(rename(moved, slot) == 0);
    assert(lease_is(1, "imports/a.csv|"));
    assert(dsd_managed_use(b) == 1 && lease_is(1, "imports/a.csv|imports/b.csv|"));
    dsd_managed_session_end();
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == 1);
    assert(rename(slot, moved) == 0);
    assert(dsd_managed_session_narrow() == -1);
    assert(dsd_managed_use(b) == 1); /* still "*" */
    dsd_managed_session_end();
    assert(slot_is_free(1));
    assert(rename(moved, slot) == 0);
    return 0;
}

/* A reservation lasts as long as its command, unless the file was used. */
static int
case_reserve(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    const char* b = in_dir("imports" SEP "b.csv");
    const char* pair[] = {a, b};
    dsd_managed_command* first = NULL;
    dsd_managed_command* second = NULL;
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    assert(reserve(pair, 2U, &first) && lease_is(1, "")); /* no session: nothing runs that could use it */
    assert(dsd_managed_command_holds(first) == 1);
    dsd_managed_session_begin();
    assert(dsd_managed_command_holds(first) == 0); /* it was not given to this session, and has nothing here */
    assert(reserve(&b, 1U, &second) && lease_is(1, "*|"));
    dsd_managed_unreserve(first);
    assert(dsd_managed_session_narrow() == 0 && lease_is(1, "imports/b.csv|"));
    dsd_managed_unreserve(second);
    dsd_managed_tidy();
    assert(lease_is(1, ""));
    assert(reserve(pair, 2U, &first) && reserve(&b, 1U, &second));
    assert(lease_is(1, "imports/a.csv|imports/b.csv|"));
    assert(dsd_managed_use(a) == 1);
    dsd_managed_unreserve(first);
    dsd_managed_tidy();
    assert(lease_is(1, "imports/a.csv|imports/b.csv|")); /* b's other command is still on its way */
    dsd_test_process* holder = start_holder();
    dsd_managed_unreserve(second);
    dsd_managed_tidy();
    let_go(holder);
    assert(lease_is(1, "imports/a.csv|imports/b.csv|")); /* not now; the next one does it */
    dsd_managed_tidy();
    assert(lease_is(1, "imports/a.csv|"));
    /* A command of the last session lets go of nothing in this one. */
    assert(reserve(&b, 1U, &first));
    dsd_managed_session_end();
    assert(dsd_managed_command_holds(first) == 0);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0 && reserve(&b, 1U, &second));
    assert(dsd_managed_command_holds(first) == 0 && dsd_managed_command_holds(second) == 1);
    dsd_managed_unreserve(first);
    dsd_managed_tidy();
    assert(lease_is(1, "imports/b.csv|"));
    dsd_managed_unreserve(second);
    dsd_managed_tidy();
    assert(lease_is(1, ""));
    return 0;
}

/* What a command holds is what its paths led to when it was given, wherever they lead when it lets go. */
static int
case_reserve_moved(void) {
    char other[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    const char* one = in_dir("imports" SEP "a.csv");
    const char* two = in_dir("library" SEP "a.csv");
    const char* named = path;
    put(one, "a\n");
    put(two, "a\n");
    assert(dsd_test_path_join(other, sizeof other, g_marks, "other-name") == 0);
    assert(dsd_test_path_join(path, sizeof path, other, "a.csv") == 0);
    if (!dsd_test_make_link(in_dir("imports"), other, 1)) {
        return dsd_test_not_checked("a path that leads elsewhere: no link can be made here");
    }
    dsd_managed_command* first = NULL;
    dsd_managed_command* second = NULL;
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    assert(reserve(&named, 1U, &first) && reserve(&two, 1U, &second));
    assert(lease_is(1, "imports/a.csv|library/a.csv|"));
    managed_folder_empty(other);
    assert(dsd_test_make_link(in_dir("library"), other, 1));
    dsd_managed_unreserve(first);
    dsd_managed_tidy();
    assert(lease_is(1, "library/a.csv|"));
    dsd_managed_unreserve(second);
    return 0;
}

/* What a folder of generated files is only by name is left alone, with all it leads to. */
static int
case_slot_link(void) {
    const char* kept = in_dir("imports" SEP "sub" SEP "a.csv");
    const char* link = in_dir("library.sessions" SEP "01" SEP "1");
    put(kept, "a\n");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    if (!dsd_test_make_link(in_dir("imports" SEP "sub"), link, 1)) {
        return dsd_test_not_checked("a link among the generated folders: none can be made here");
    }
    dsd_managed_session_begin();
    dsd_managed_session_end();
    assert(holds(kept, "a\n") && dsd_path_exists_nofollow(link) == 1);
    return 0;
}

/* Where a path leads when not all of it is there, and when nobody can tell. */
static int
case_places(void) {
    static char endless[3000];
    DSD_MEMSET(endless, 'x', sizeof endless - 1U);
    const char* missing = in_dir("imports" SEP "new" SEP "deep" SEP "a.csv");
    dsd_test_process* second = start_second("use", "imports" SEP "new" SEP "deep" SEP "a.csv");
    assert(dsd_test_mark_await(g_marks, "uses") == 0);
    assert(dsd_test_rmdir(in_dir("library" SEP "decryption")) == 0 && dsd_test_rmdir(in_dir("library")) == 0);
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    assert(lease_is(1, "imports/new/deep/a.csv|//profile/prof_2|"));
    assert(claim(missing) == DSD_MANAGED_IN_USE && claim(in_dir("imports" SEP "new")) == DSD_MANAGED_IN_USE);
    /* The managed folders themselves. */
    assert(claim(in_dir("imports")) == DSD_MANAGED_IN_USE);
    assert(claim(in_dir("imports" SEP "sub" SEP "..")) == DSD_MANAGED_IN_USE);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    assert(dsd_managed_use(in_dir("library" SEP "a.csv")) == 1); /* its folder is not there yet */
    assert(dsd_managed_use(in_dir("no-folder" SEP "x.csv")) == 0);
    assert(lease_is(2, "library/a.csv|"));
    /* Too long to be looked at, and behind a link that leads round in a circle. */
    assert(claim(endless) == DSD_MANAGED_REFUSED && strstr(dsd_managed_refusal(), "not to be told") != NULL);
    errno = 0;
    assert(dsd_managed_use(endless) == -1 && errno == EBUSY);
    const char* const too_long = endless;
    assert(!reserved(&too_long, 1U));
    const char* round = in_dir("no-folder");
    if (dsd_test_make_link(round, round, 1)) {
        assert(claim(in_dir("no-folder" SEP "x.csv")) == DSD_MANAGED_REFUSED);
        assert(dsd_managed_use(in_dir("no-folder" SEP "x.csv")) == -1);
        managed_folder_empty(round);
    }
    let_go(second);
    assert(claim(missing) == DSD_MANAGED_OK && claim(in_dir("imports")) == DSD_MANAGED_OK);
    return 0;
}

/* The programs' own files are nobody's to change: their folders, a lease, what one generated, the lock. */
static int
case_kept(void) {
    static const char* const k_kept[] = {
        "library.lock",
        "library.sessions",
        "library.sessions" SEP "01",
        "library.sessions" SEP "01.lock",
        "library.sessions" SEP "01" SEP "files",
        "library.sessions" SEP "07" SEP "1" SEP "targets.csv",
    };
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    for (size_t i = 0; i < sizeof k_kept / sizeof k_kept[0]; i++) {
        assert(claim(in_dir(k_kept[i])) == DSD_MANAGED_REFUSED);
        assert(strcmp(dsd_managed_refusal(), "not to be changed: programs that run keep their files there") == 0);
    }
    return 0;
}

/* A lease names files with '/', and is understood with either separator. */
static int
case_separators(void) {
    static const char lease[] = "terminal program\0imports\\sub\\a.csv\0imports/b.csv\0";
    dsd_file_lock* slot = NULL;
    assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
    assert(dsd_file_lock_take(in_dir("library.sessions" SEP "02.lock"), 0, 0U, &slot) == DSD_FILE_LOCK_OK);
    assert(dsd_mkdir(in_dir("library.sessions" SEP "02"), 0700) == 0);
    FILE* fp = dsd_fopen_private(in_dir("library.sessions" SEP "02" SEP "files"), "wb");
    assert(fp != NULL && fwrite(lease, 1U, sizeof lease, fp) == sizeof lease && fclose(fp) == 0);
    assert(claim(in_dir("imports" SEP "sub" SEP "a.csv")) == DSD_MANAGED_IN_USE);
    assert(claim(in_dir("imports" SEP "sub")) == DSD_MANAGED_IN_USE);
    assert(claim(in_dir("imports" SEP "b.csv")) == DSD_MANAGED_IN_USE);
    assert(claim(in_dir("imports" SEP "sub\\a.csv"))
           == DSD_MANAGED_IN_USE); /* on POSIX another file: refused too much */
    assert(claim(in_dir("imports" SEP "sub" SEP "b.csv")) == DSD_MANAGED_OK);
    dsd_file_lock_release(slot);
    dsd_managed_session_begin();
    assert(dsd_managed_use(in_dir("imports" SEP "sub" SEP "a.csv")) == 1 && dsd_managed_session_narrow() == 0);
    assert(lease_is(1, "imports/sub/a.csv|"));
    return 0;
}

/* A path is a file's name as it stands where a file is written, and expanded only where one is opened. */
static int
case_as_written(void) {
    const char* path = in_dir("imports" SEP "$DSD_TEST_PLACE.csv");
    const char* tmp = in_dir("imports" SEP "tmp");
    assert(dsd_test_setenv("DSD_TEST_PLACE", ".." SEP ".." SEP "outside", 1) == 0);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_claim(&path, 1U, &lock) == DSD_MANAGED_OK && lock != NULL);
    dsd_file_lock_release(lock);
    dsd_managed_choose(path);
    put(path, "somebody else's\n");
    put(tmp, "mine\n");
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "somebody else's\n"));
    assert(dsd_managed_use(path) == 0); /* what is opened lies elsewhere */
    assert(dsd_test_setenv("DSD_TEST_PLACE", in_dir("imports"), 1) == 0);
    assert(dsd_managed_use("$DSD_TEST_PLACE" SEP "a.csv") == 1);
    assert(dsd_managed_session_narrow() == 0 && lease_is(1, "imports/a.csv|"));
    return 0;
}

enum { k_threads = 3, k_rounds = 30 };

/* A producer's thread: files put on the lease for commands and let go again, over and over. */
static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    reserves(void* arg) {
    const char* const* mine = (const char* const*)arg;
    for (int i = 0; i < k_rounds; i++) {
        dsd_managed_command* command = NULL;
        while (!reserve(mine, 2U, &command)) { /* the others were quicker for a whole second */
        }
        dsd_managed_unreserve(command);
        dsd_managed_tidy();
    }
    DSD_THREAD_RETURN;
}

/* Threads of one program on its lease: in the end it has what the session used, and nothing else. */
static int
case_threads(void) {
    const char* files[k_threads][2];
    dsd_thread_t threads[k_threads];
    char name[64];
    const char* shared = in_dir("imports" SEP "shared.csv");
    for (int i = 0; i < k_threads; i++) {
        DSD_SNPRINTF(name, sizeof name, "imports" SEP "own-%d.csv", i);
        files[i][0] = in_dir(name);
        files[i][1] = shared;
    }
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    for (int i = 0; i < k_threads; i++) {
        assert(dsd_thread_create(&threads[i], reserves, (void*)files[i]) == 0);
    }
    while (dsd_managed_session_narrow() != 0) {}
    for (int i = 0; i < 5; i++) {
        DSD_SNPRINTF(name, sizeof name, "imports" SEP "used-%d.csv", i);
        const char* path = in_dir(name);
        while (dsd_managed_use(path) != 1) {}
    }
    for (int i = 0; i < k_threads; i++) {
        assert(dsd_thread_join(threads[i]) == 0);
    }
    dsd_managed_tidy();
    assert(lease_is(1, "imports/used-0.csv|imports/used-1.csv|imports/used-2.csv|imports/used-3.csv|"
                       "imports/used-4.csv|"));
    return 0;
}

/* What was chosen for an export is all it may go over. */
static int
case_chosen(void) {
    const char* path = in_dir("imports" SEP "out.csv");
    const char* tmp = in_dir("imports" SEP "tmp");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    dsd_managed_choose(path);
    put(path, "somebody else's\n");
    put(tmp, "mine\n");
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "somebody else's\n") && holds(tmp, "mine\n"));
    dsd_managed_choose(path);
    assert(dsd_managed_replace_chosen(tmp, path) == 0 && holds(path, "mine\n"));
    /* Its own file is what it may go over the next time. */
    put(tmp, "again\n");
    assert(dsd_managed_replace_chosen(tmp, path) == 0 && holds(path, "again\n"));
    put(tmp, "somebody else's\n");
    assert(dsd_replace_file_with_temp(tmp, path) == 0);
    put(tmp, "mine\n");
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "somebody else's\n"));
    assert(dsd_remove_file(path) == 0);
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && dsd_path_exists_nofollow(path) == 0);
    /* Chosen while nothing is there. */
    dsd_managed_choose(path);
    assert(dsd_managed_replace_chosen(tmp, path) == 0 && holds(path, "mine\n"));
    assert(dsd_path_exists_nofollow(tmp) == 0);
    return 0;
}

/* The same for a file that is there still, but was written to; for one of which nobody could tell; and for one that was
   not chosen, or by a name that cannot be placed. */
static int
case_chosen_changed(void) {
    const char* path = in_dir("imports" SEP "out.csv");
    const char* tmp = in_dir("imports" SEP "tmp");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    put(path, "as chosen\n");
    dsd_managed_choose(path);
    FILE* fp = dsd_fopen_private(path, "ab");
    assert(fp != NULL && fputs("and more\n", fp) >= 0 && fclose(fp) == 0);
    put(tmp, "mine\n");
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "as chosen\nand more\n"));
    assert(dsd_remove_file(path) == 0);
    assert(dsd_mkdir(path, 0700) == 0); /* no file: what an export may go over cannot be told */
    dsd_managed_choose(path);
    assert(dsd_test_rmdir(path) == 0);
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && dsd_path_exists_nofollow(path) == 0);
    static char endless[3000];
    DSD_MEMSET(endless, 'x', sizeof endless - 1U);
    const char* other = in_dir("imports" SEP "other.csv");
    /* Never chosen: it goes where nothing is, and over its own file after that. */
    assert(dsd_managed_replace_chosen(tmp, other) == 0 && holds(other, "mine\n"));
    put(tmp, "again\n");
    assert(dsd_managed_replace_chosen(tmp, other) == 0 && holds(other, "again\n"));
    const char* theirs = in_dir("imports" SEP "theirs.csv");
    put(theirs, "somebody else's\n");
    put(tmp, "mine\n");
    assert(dsd_managed_replace_chosen(tmp, theirs) == 1 && holds(theirs, "somebody else's\n"));
    dsd_managed_choose(endless);
    dsd_managed_command* command = NULL;
    assert(dsd_managed_reserve(NULL, 0U, endless, &command) == -1 && command == NULL);
    /* Chosen through a link that leads elsewhere by now. */
    char there[DSD_TEST_PATH_MAX];
    char out[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(there, sizeof there, g_marks, "there") == 0);
    assert(dsd_test_path_join(out, sizeof out, there, "theirs.csv") == 0);
    if (dsd_test_make_link(in_dir("library"), there, 1)) {
        dsd_managed_choose(out);
        managed_folder_empty(there);
        assert(dsd_test_make_link(in_dir("imports"), there, 1));
        assert(dsd_managed_replace_chosen(tmp, out) == 1 && holds(theirs, "somebody else's\n"));
    }
    return 0;
}

/* An export's command sees what is there when it is given, and that counts when it runs: not before, and not when it
   never does. */
static int
case_chosen_by_command(void) {
    const char* path = in_dir("imports" SEP "out.csv");
    const char* tmp = in_dir("imports" SEP "tmp");
    dsd_managed_command* commands[2] = {NULL, NULL};
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    dsd_managed_choose(path); /* as for the end of the run */
    assert(dsd_managed_reserve(NULL, 0U, path, &commands[0]) == 0 && commands[0] != NULL);
    put(path, "somebody else's\n");
    put(tmp, "mine\n");
    assert(dsd_managed_reserve(NULL, 0U, path, &commands[1]) == 0); /* sees it, and never runs */
    dsd_managed_unreserve(commands[1]);
    assert(lease_is(1, ""));
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "somebody else's\n"));
    dsd_managed_command_runs(commands[0]);
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "somebody else's\n"));
    dsd_managed_unreserve(commands[0]);
    /* Two given at once: the second did not see what the first one wrote, and is refused. */
    assert(dsd_remove_file(path) == 0);
    assert(dsd_managed_reserve(NULL, 0U, path, &commands[0]) == 0);
    assert(dsd_managed_reserve(NULL, 0U, path, &commands[1]) == 0);
    dsd_managed_command_runs(commands[0]);
    assert(dsd_managed_replace_chosen(tmp, path) == 0 && holds(path, "mine\n"));
    put(tmp, "second\n");
    dsd_managed_command_runs(commands[1]);
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "mine\n"));
    dsd_managed_unreserve(commands[0]);
    dsd_managed_unreserve(commands[1]);
    /* One from the session before chooses nothing for this one. */
    assert(dsd_managed_reserve(NULL, 0U, path, &commands[0]) == 0);
    dsd_managed_session_end();
    dsd_managed_session_begin();
    assert(!dsd_managed_command_holds(commands[0]));
    dsd_managed_command_runs(commands[0]);
    assert(dsd_managed_replace_chosen(tmp, path) == 1 && holds(path, "mine\n"));
    dsd_managed_unreserve(commands[0]);
    return 0;
}

/* The lock fails for another reason than a missing feature: no managed file is changed or used. */
static int
case_broken(void) {
    const char* a = in_dir("imports" SEP "a.csv");
    put(a, "a\n");
    assert(dsd_mkdir(in_dir("library.lock"), 0700) == 0);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_BROKEN);
    assert(claim(a) == DSD_MANAGED_REFUSED && strstr(dsd_managed_refusal(), "the lock between programs failed"));
    assert(claim(in_dir("outside.csv")) == DSD_MANAGED_OK);
    dsd_managed_session_begin();
    assert(dsd_managed_use(a) == -1 && dsd_managed_use(in_dir("outside.csv")) == 0);
    const char* outside = in_dir("outside.csv");
    assert(!reserved(&a, 1U) && strstr(dsd_managed_refusal(), "the lock between programs failed") != NULL);
    assert(reserved(&outside, 1U));
    assert(dsd_managed_session_narrow() == 0);
    dsd_managed_session_end();
    assert(dsd_managed_use(a) == 0);
    assert(dsd_test_rmdir(in_dir("library.lock")) == 0);
    return 0;
}

/* Shared without a lock that works: the managed files are read, none is changed, and each refusal says @p why. */
static void
check_read_only(const char* why) {
    static const char* const k_files[] = {"imports" SEP "a.csv", "library" SEP "decryption" SEP "k.csv"};
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_NO_LOCKS);
    assert(dsd_path_exists_nofollow(in_dir("library.sessions")) == 0);
    dsd_managed_session_begin();
    for (size_t i = 0; i < sizeof k_files / sizeof k_files[0]; i++) {
        const char* path = in_dir(k_files[i]);
        assert(claim(path) == DSD_MANAGED_REFUSED && strstr(dsd_managed_refusal(), why) == dsd_managed_refusal());
        assert(dsd_managed_forbids(path) == 1 && strstr(dsd_managed_refusal(), why) == dsd_managed_refusal());
        assert(dsd_managed_use(path) == 0);
    }
    dsd_file_lock* lock = NULL;
    assert(dsd_managed_lock(1, 0U, &lock) == DSD_MANAGED_OK && lock == NULL);
    assert(dsd_managed_lock(0, 0U, &lock) == DSD_MANAGED_REFUSED && lock == NULL);
    assert(claim(in_dir("outside.csv")) == DSD_MANAGED_OK && dsd_managed_forbids(in_dir("outside.csv")) == 0);
    assert(!dsd_managed_take_slot(0U) && strstr(dsd_managed_refusal(), why) == dsd_managed_refusal());
}

static int
case_no_locks(void) {
    g_no_locks = 1;
    check_read_only("read-only: its file system has no locks between programs");
    return 0;
}

/* What a system says where this user may not write is the same; any other failure is a broken lock. */
static int
case_no_right(void) {
    static const char* const k_errors[] = {"EACCES", "EPERM", "EROFS", "EIO"};
    for (size_t i = 0; i < sizeof k_errors / sizeof k_errors[0]; i++) {
        assert(dsd_test_process_wait(start_second("no-right", k_errors[i])) == 0);
    }
    return 0;
}

/* The same by a folder that really takes no new file. */
static int
case_read_only_folder(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return dsd_test_not_checked("a read-only folder: Windows takes new files in one");
#else
    assert(chmod(g_dir, 0500) == 0);
    if (dsd_test_fs_takes_files(g_dir)) {
        assert(chmod(g_dir, 0700) == 0);
        return dsd_test_not_checked("a read-only folder: this one takes files whatever its mode");
    }
    check_read_only("read-only: this user may not write there (");
    assert(chmod(g_dir, 0700) == 0);
    return 0;
#endif
}

typedef struct {
    const char* name;
    int (*run)(void);
} named_case;

static const named_case k_cases[] = {
    {"unshared", case_unshared},
    {"lease", case_lease},
    {"links", case_links},
    {"link_to_file", case_link_to_file},
    {"in_use", case_in_use},
    {"anybody_uses", case_anybody_uses},
    {"starting", case_starting},
    {"generated", case_generated},
    {"many", case_many},
    {"decoding", case_decoding},
    {"not_narrowed", case_not_narrowed},
    {"begin_told", case_begin_told},
    {"idle", case_idle},
    {"not_written", case_not_written},
    {"reserve", case_reserve},
    {"reserve_moved", case_reserve_moved},
    {"slot_link", case_slot_link},
    {"places", case_places},
    {"kept", case_kept},
    {"separators", case_separators},
    {"as_written", case_as_written},
    {"threads", case_threads},
    {"chosen", case_chosen},
    {"chosen_changed", case_chosen_changed},
    {"chosen_by_command", case_chosen_by_command},
    {"broken", case_broken},
    {"no_locks", case_no_locks},
    {"no_right", case_no_right},
    {"read_only_folder", case_read_only_folder},
};

/* main(), and what a second process comes to. */
static int
run(int argc, char** argv) {
    if (argc == 5 && strcmp(argv[1], SECOND) == 0) {
        managed_folder_in(argv[3]);
        return second_main(argv[2], argv[4]);
    }
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) == 0) {
            managed_folder_make("dsd_neo_managed_share");
            const int rc = dsd_test_fs_has_locks(g_marks) ? k_cases[i].run()
                                                          : dsd_test_not_checked("locks: this file system has none");
            managed_folder_wipe();
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

int
main(int argc, char** argv) {
    return run(argc, argv);
}
