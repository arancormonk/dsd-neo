// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #672 (B18): the imports directory services the terminal's CSV picker, Imported Systems browser and RadioReference
 * import wizard call instead of doing the file I/O themselves, on a real scratch directory.
 */

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "managed_file_test_support.h"
#include "test_env.h"
#include "test_support.h"
#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

/* The two sources under test are built to call these for dsd_remove_file(), dsd_fsync() and dsd_path_file_mark()
   (tests/CMakeLists.txt): a file that will not go, a disk that takes no more and a name that cannot be looked at, on every
   system alike. */
#undef dsd_remove_file
int dsd_remove_file(const char* path);
#undef dsd_path_file_mark
int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);

static const char* g_unseen; /* a path whose file cannot be told */
static const char* g_looked; /* a path something happens to right after it was looked at: @c g_after_look, once */
static void (*g_after_look)(const char* path);

int
import_test_path_file_mark(const char* path, dsd_file_mark_t* out) {
    if (g_unseen != NULL && strcmp(path, g_unseen) == 0) {
        DSD_MEMSET(out, 0, sizeof *out);
        errno = EIO;
        return -1;
    }
    const int rc = dsd_path_file_mark(path, out);
    if (g_looked != NULL && strcmp(path, g_looked) == 0) {
        g_looked = NULL;
        g_after_look(path);
    }
    return rc;
}

static const char* g_absent; /* a path nobody may remove */
static int g_absent_removed;
static const char* g_stuck;          /* this path is not removed; from a dot on, no path with it in it */
static int g_stuck_times;            /* that many times; -1: always */
static const char* g_stuck_paths[2]; /* nor are these, ever */
static int g_remove_lies;            /* every removal works and is reported as failed */
static int g_fsync_fails;            /* the call that fails, counted from 1; 0: none */

int
import_test_remove_file(const char* path) {
    g_absent_removed += g_absent != NULL && strcmp(path, g_absent) == 0;
    for (int i = 0; i < 2; i++) {
        if (g_stuck_paths[i] != NULL && strcmp(path, g_stuck_paths[i]) == 0) {
            errno = EACCES;
            return -1;
        }
    }
    if (g_stuck != NULL && g_stuck_times != 0
        && (g_stuck[0] == '.' ? strstr(path, g_stuck) != NULL : strcmp(path, g_stuck) == 0)) {
        g_stuck_times -= g_stuck_times > 0;
        errno = EACCES;
        return -1;
    }
    const int rc = dsd_remove_file(path);
    if (g_remove_lies) {
        errno = EIO;
        return -1;
    }
    return rc;
}

int
import_test_fsync(int fd) {
    (void)fd;
    if (g_fsync_fails == 0) {
        return 0;
    }
    g_fsync_fails--;
    if (g_fsync_fails > 0) {
        return 0;
    }
    errno = ENOSPC;
    return -1;
}

static void
stick(const char* what, int times) {
    g_stuck = what;
    g_stuck_times = times;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got \"%s\" want \"%s\"\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
write_file(const char* path, const char* body) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    int rc = fputs(body, fp) < 0 ? -1 : 0;
    rc |= fclose(fp) != 0 ? -1 : 0;
    return rc;
}

/* Whether @p path holds exactly @p want. */
static int
file_is(const char* path, const char* want) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return 0;
    }
    char buf[256];
    const size_t n = fread(buf, 1U, sizeof buf, fp);
    (void)fclose(fp);
    return n == strlen(want) && memcmp(buf, want, n) == 0;
}

static int
exists(const char* path) {
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0;
}

static void
fill_prov(dsd_rr_provenance* p, const char* kind, int sid, const char* site_ids) {
    DSD_MEMSET(p, 0, sizeof(*p));
    DSD_SNPRINTF(p->kind, sizeof p->kind, "%s", kind);
    p->sid = sid;
    DSD_SNPRINTF(p->site_ids, sizeof p->site_ids, "%s", site_ids);
    DSD_SNPRINTF(p->system_name, sizeof p->system_name, "%s", "SARA");
    p->imported_at = 1700000000LL;
}

typedef struct {
    int visits;
    int unmarked; /* visits that did not say which files it was about */
    int stop_after;
    char names[4][64];
    char kinds[4][16];
    char paths[4][DSD_TEST_PATH_MAX];
} list_seen;

static int
record_visit(const char* path, const char* name, const dsd_rr_provenance* prov, const dsd_app_import_marks* marks,
             void* user) {
    list_seen* seen = (list_seen*)user;
    dsd_file_mark_t now;
    seen->unmarked += dsd_path_file_mark(path, &now) != 0 || !dsd_file_mark_same(&now, &marks->csv)
                      || marks->sidecar.identity.kind == 0;
    if (seen->visits < 4) {
        DSD_SNPRINTF(seen->names[seen->visits], sizeof seen->names[0], "%s", name);
        DSD_SNPRINTF(seen->kinds[seen->visits], sizeof seen->kinds[0], "%s", prov->kind);
        DSD_SNPRINTF(seen->paths[seen->visits], sizeof seen->paths[0], "%s", path);
    }
    seen->visits++;
    return (seen->stop_after > 0 && seen->visits >= seen->stop_after) ? 1 : 0;
}

/* The listing hands over each ".csv" with a readable sidecar, with its path, name and provenance, and skips the rest;
   a visitor can stop it; a missing directory is the first-run state, told apart from a bad call. */
static int
test_list(const char* dir) {
    int rc = 0;
    char group_csv[DSD_TEST_PATH_MAX];
    char chan_csv[DSD_TEST_PATH_MAX];
    char handmade[DSD_TEST_PATH_MAX];
    char notes[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(group_csv, sizeof group_csv, dir, "SARA group.csv");
    (void)dsd_test_path_join(chan_csv, sizeof chan_csv, dir, "SARA chan.csv");
    (void)dsd_test_path_join(handmade, sizeof handmade, dir, "handmade.csv");
    (void)dsd_test_path_join(notes, sizeof notes, dir, "notes.txt");
    rc |= expect_int("list: files written",
                     write_file(group_csv, "1,A,One,T\n") | write_file(chan_csv, "1,770000000\n")
                         | write_file(handmade, "1,771000000\n") | write_file(notes, "x\n"),
                     0);
    dsd_rr_provenance prov;
    fill_prov(&prov, "group", 6673, "11");
    rc |= expect_int("list: group sidecar", dsd_app_import_provenance_write(group_csv, &prov), 0);
    fill_prov(&prov, "chan", 6673, "11");
    rc |= expect_int("list: chan sidecar", dsd_app_import_provenance_write(chan_csv, &prov), 0);

    list_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    rc |= expect_int("list: walked", dsd_app_imports_list(dir, record_visit, &seen), 0);
    rc |= expect_int("list: the two sidecar'd CSVs alone", seen.visits, 2);
    rc |= expect_int("list: with which files they are", seen.unmarked, 0);
    const int group_first = strcmp(seen.names[0], "SARA group.csv") == 0;
    const int g = group_first ? 0 : 1;
    rc |= expect_str("list: group name", seen.names[g], "SARA group.csv");
    rc |= expect_str("list: group kind", seen.kinds[g], "group");
    rc |= expect_str("list: group path", seen.paths[g], group_csv);
    rc |= expect_str("list: chan name", seen.names[1 - g], "SARA chan.csv");
    rc |= expect_str("list: chan kind", seen.kinds[1 - g], "chan");
    rc |= expect_str("list: chan path", seen.paths[1 - g], chan_csv);

    DSD_MEMSET(&seen, 0, sizeof seen);
    seen.stop_after = 1;
    rc |= expect_int("list: a stopped walk is no failure", dsd_app_imports_list(dir, record_visit, &seen), 0);
    rc |= expect_int("list: stopped after one", seen.visits, 1);

    char missing[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(missing, sizeof missing, dir, "not-yet");
    DSD_MEMSET(&seen, 0, sizeof seen);
    rc |= expect_int("list: missing directory", dsd_app_imports_list(missing, record_visit, &seen), 1);
    rc |= expect_int("list: missing directory visits nothing", seen.visits, 0);
    rc |= expect_int("list: a file is not a directory", dsd_app_imports_list(notes, record_visit, &seen), -1);
    rc |= expect_int("list: no directory", dsd_app_imports_list("", record_visit, &seen), -1);
    rc |= expect_int("list: no visitor", dsd_app_imports_list(dir, NULL, NULL), -1);

    (void)remove(handmade);
    (void)remove(notes);
    return rc;
}

/* Delete takes the CSV and its sidecar, and says whether the CSV went. */
static int
test_remove(const char* dir) {
    int rc = 0;
    char group_csv[DSD_TEST_PATH_MAX];
    char side[DSD_TEST_PATH_MAX + 4];
    (void)dsd_test_path_join(group_csv, sizeof group_csv, dir, "SARA group.csv");
    DSD_SNPRINTF(side, sizeof side, "%s.rr", group_csv);
    rc |= expect_int("remove: sidecar there", exists(side), 1);
    rc |= expect_int("remove: the CSV went", dsd_app_import_remove(group_csv), 1);
    rc |= expect_int("remove: CSV gone", exists(group_csv), 0);
    rc |= expect_int("remove: sidecar gone", exists(side), 0);
    rc |= expect_int("remove: again removes nothing", dsd_app_import_remove(group_csv), 0);
    rc |= expect_int("remove: no path", dsd_app_import_remove(""), 0);
    rc |= expect_int("remove: NULL path", dsd_app_import_remove(NULL), 0);
    char chan_csv[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(chan_csv, sizeof chan_csv, dir, "SARA chan.csv");
    rc |= expect_int("remove: the other half", dsd_app_import_remove(chan_csv), 1);
    return rc;
}

/* dsd_dir_list() callback: count every file. */
static int
count_entry(const char* name, void* user) {
    (void)name;
    (*(int*)user)++;
    return 0;
}

#if DSD_PLATFORM_WIN_NATIVE
/* A file named by @p path read in the ANSI code page, as a command line names it: the decoy a UTF-8 path's bytes name
   there. */
static int
ansi_file_make(const char* path) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    return CloseHandle(h) ? 0 : -1;
}

static int
ansi_file_exists(const char* path) {
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}
#endif

/* An import named outside ASCII: the listing reports it by its UTF-8 name, and a refused replace and the delete reach
   the same file the writes made, wide on Windows, leaving no temp behind. On code page 1252 the same bytes read in the
   ANSI code page name another file (an A-tilde and a copyright sign for the e-acute), which must survive. */
static int
test_remove_non_ascii(const char* dir) {
    int rc = 0;
    static const char k_name[] = "Caf\xC3\xA9 group.csv";
    char csv[DSD_TEST_PATH_MAX];
    char side[DSD_TEST_PATH_MAX + 4];
    (void)dsd_test_path_join(csv, sizeof csv, dir, k_name);
    DSD_SNPRINTF(side, sizeof side, "%s.rr", csv);
    rc |= expect_int("non-ASCII: CSV written", write_file(csv, "1,A,One,T\n"), 0);
    dsd_rr_provenance prov;
    fill_prov(&prov, "group", 6673, "11");
    rc |= expect_int("non-ASCII: sidecar written", dsd_app_import_provenance_write(csv, &prov), 0);
    static const char k_header_only[] = "DEC,Mode,Name,Tag\n";
    rc |= expect_int("non-ASCII: a list with no rows is refused",
                     dsd_app_import_replace_checked(csv, k_header_only, strlen(k_header_only), 0, NULL), -2);

    list_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    rc |= expect_int("non-ASCII: walked", dsd_app_imports_list(dir, record_visit, &seen), 0);
    rc |= expect_int("non-ASCII: listed alone", seen.visits, 1);
    rc |= expect_str("non-ASCII: listed by its UTF-8 name", seen.names[0], k_name);
    rc |= expect_str("non-ASCII: listed path", seen.paths[0], csv);

#if DSD_PLATFORM_WIN_NATIVE
    const int decoys = GetACP() == 1252U;
    if (decoys) {
        rc |= expect_int("non-ASCII: ANSI decoys made", ansi_file_make(csv) | ansi_file_make(side), 0);
    }
#endif

    rc |= expect_int("non-ASCII: the CSV went", dsd_app_import_remove(seen.paths[0]), 1);
    rc |= expect_int("non-ASCII: CSV gone", exists(csv), 0);
    rc |= expect_int("non-ASCII: sidecar gone", exists(side), 0);

#if DSD_PLATFORM_WIN_NATIVE
    if (decoys) {
        rc |= expect_int("non-ASCII: ANSI CSV kept", ansi_file_exists(csv), 1);
        rc |= expect_int("non-ASCII: ANSI sidecar kept", ansi_file_exists(side), 1);
        (void)DeleteFileA(csv);
        (void)DeleteFileA(side);
    }
#endif
    int left = 0;
    rc |= expect_int("non-ASCII: folder walked", dsd_dir_list(dir, count_entry, &left), 0);
    rc |= expect_int("non-ASCII: nothing left, no temp", left, 0);
    return rc;
}

/* A checked replace keeps the stored file when the new text is not a valid list, and swaps it in when it is. */
static int
test_replace(const char* dir) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(path, sizeof path, dir, "Fire group.csv");
    static const char k_group[] = "DEC,Mode,Name,Tag\n1449,A,Fire Dispatch,Fire\n";
    static const char k_group2[] = "DEC,Mode,Name,Tag\n1450,A,Fire Ops,Fire\n";
    rc |= expect_int("replace: seeded", write_file(path, k_group2), 0);

    static const char k_header_only[] = "DEC,Mode,Name,Tag\n";
    rc |= expect_int("replace: a list with no rows is refused",
                     dsd_app_import_replace_checked(path, k_header_only, strlen(k_header_only), 0, NULL), -2);
    rc |= expect_int("replace: refused keeps the stored file", file_is(path, k_group2), 1);
    rc |=
        expect_int("replace: a real list", dsd_app_import_replace_checked(path, k_group, strlen(k_group), 0, NULL), 0);
    rc |= expect_int("replace: swapped in", file_is(path, k_group), 1);
    rc |= expect_int("replace: no text", dsd_app_import_replace_checked(path, NULL, 0U, 0, NULL), -1);

    char chan[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(chan, sizeof chan, dir, "Fire chan.csv");
    static const char k_chan[] = "channel(dec), freq(Hz)\n141,423862500\n";
    static const char k_chan_header[] = "channel(dec), freq(Hz)\n";
    rc |= expect_int("replace: chan written", write_file(chan, k_chan), 0);
    rc |= expect_int("replace: a map with no rows is refused",
                     dsd_app_import_replace_checked(chan, k_chan_header, strlen(k_chan_header), 1, NULL), -2);
    rc |= expect_int("replace: the map kept", file_is(chan, k_chan), 1);
    (void)remove(path);
    (void)remove(chan);
    return rc;
}

/* A refresh fetches for a while. The file it replaces must still be the one it began with: an edit that kept the size, a
   removal, and another file under the name each refuse, and leave what is there. */
static int
test_replace_refuses_a_changed_file(const char* dir) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(path, sizeof path, dir, "Edited group.csv");
    static const char k_stored[] = "id,mode,name\n100,A,Dispatch\n";
    static const char k_edited[] = "id,mode,name\n100,B,Dispatch\n"; /* a lockout: the same size */
    static const char k_refresh[] = "id,mode,name\n100,A,Dispatch\n200,A,Fire\n";
    dsd_app_import_identity seen;
    rc |= expect_int("changed: no file has no identity", dsd_app_import_identity_read(path, &seen), -1);
    rc |= expect_int("changed: and says so", seen.read, 0);
    rc |= expect_int("changed: a folder has no identity", dsd_app_import_identity_read(dir, &seen), -1);
    rc |= expect_int("changed: no path", dsd_app_import_identity_read(NULL, &seen), -1);
    rc |= expect_int("changed: no out", dsd_app_import_identity_read(path, NULL), -1);
    rc |= expect_int("changed: seeded", write_file(path, k_stored), 0);
    rc |= expect_int("changed: identity", dsd_app_import_identity_read(path, &seen), 0);

    rc |= expect_int("changed: edited", write_file(path, k_edited), 0);
    /* The digest alone must tell them apart: a file system can keep times too coarse to. */
    dsd_app_import_identity now;
    rc |= expect_int("changed: identity of the edit", dsd_app_import_identity_read(path, &now), 0);
    now.digest = seen.digest;
    rc |= expect_int("changed: an edit of the same size and time is refused",
                     dsd_app_import_replace_checked(path, k_refresh, strlen(k_refresh), 0, &now), -3);
    rc |= expect_int("changed: an edit is refused",
                     dsd_app_import_replace_checked(path, k_refresh, strlen(k_refresh), 0, &seen), -3);
    rc |= expect_int("changed: the edit stays", file_is(path, k_edited), 1);

    (void)remove(path);
    rc |= expect_int("changed: a removal is refused",
                     dsd_app_import_replace_checked(path, k_refresh, strlen(k_refresh), 0, &seen), -3);
    rc |= expect_int("changed: the file does not come back", exists(path), 0);

    rc |= expect_int("changed: seeded again", write_file(path, k_stored), 0);
    rc |= expect_int("changed: identity again", dsd_app_import_identity_read(path, &seen), 0);
    rc |= expect_int("changed: the same file is replaced",
                     dsd_app_import_replace_checked(path, k_refresh, strlen(k_refresh), 0, &seen), 0);
    rc |= expect_int("changed: the refresh is on disk", file_is(path, k_refresh), 1);
    (void)remove(path);
    return rc;
}

/* The two files of one import with their sidecars, and what the tests expect of them. */
typedef struct {
    char csv[2][DSD_TEST_PATH_MAX];
    char side[2][DSD_TEST_PATH_MAX + 4];
    dsd_rr_provenance prov[2];
    dsd_app_import_file files[2];
} install_case;

static const char k_new_group[] = "DEC,Mode,Name,Tag\n1450,A,Fire Ops,Fire\n";
static const char k_new_chan[] = "channel(dec), freq(Hz)\n142,423887500\n";

static void
install_case_init(install_case* ic, const char* dir) {
    static const char* const names[2] = {"Fire group.csv", "Fire chan.csv"};
    static const char* const kinds[2] = {"group", "chan"};
    static const char* const texts[2] = {k_new_group, k_new_chan};
    DSD_MEMSET(ic, 0, sizeof *ic);
    for (int i = 0; i < 2; i++) {
        (void)dsd_test_path_join(ic->csv[i], sizeof ic->csv[i], dir, names[i]);
        DSD_SNPRINTF(ic->side[i], sizeof ic->side[i], "%s.rr", ic->csv[i]);
        fill_prov(&ic->prov[i], kinds[i], 6673, "11");
        ic->files[i].path = ic->csv[i];
        ic->files[i].text = texts[i];
        ic->files[i].len = strlen(texts[i]);
        ic->files[i].prov = &ic->prov[i];
    }
}

static void
install_case_remove(const install_case* ic) {
    for (int i = 0; i < 2; i++) {
        (void)remove(ic->csv[i]);
        (void)remove(ic->side[i]);
    }
}

static int
entries(const char* dir) {
    int n = 0;
    return dsd_dir_list(dir, count_entry, &n) == 0 ? n : -1;
}

/* An earlier import's file @p i of @p ic: @p text and a sidecar. */
static int
seed_import(const install_case* ic, int i, const char* text) {
    return write_file(ic->csv[i], text) | write_file(ic->side[i], "kind = group\nsid = 6673\nsite_ids = 11\n");
}

/* An install lands the exact bytes with their sidecars, over an earlier import too, and leaves nothing else. */
static int
test_install(const char* dir) {
    int rc = 0;
    static install_case ic;
    install_case_init(&ic, dir);
    rc |= expect_int("install: fresh", dsd_app_import_install(ic.files, 2U, NULL), 0);
    rc |= expect_int("install: group bytes", file_is(ic.csv[0], k_new_group), 1);
    rc |= expect_int("install: chan bytes", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: nothing else in the folder", entries(dir), 4);

    static const char k_again[] = "DEC,Mode,Name,Tag\n1451,A,Fire Tac,Fire\n";
    ic.files[0].text = k_again;
    ic.files[0].len = strlen(k_again);
    DSD_SNPRINTF(ic.prov[0].system_name, sizeof ic.prov[0].system_name, "%s", "SARA renamed");
    rc |= expect_int("install: over an earlier import", dsd_app_import_install(ic.files, 1U, NULL), 0);
    rc |= expect_int("install: the new bytes", file_is(ic.csv[0], k_again), 1);
    dsd_rr_provenance back;
    DSD_MEMSET(&back, 0, sizeof back);
    rc |= expect_int("install: sidecar read", dsd_app_import_provenance_read(ic.csv[0], &back), 0);
    rc |= expect_str("install: the new sidecar", back.system_name, "SARA renamed");
    rc |= expect_int("install: the other file untouched", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: no copy left", entries(dir), 4);

    rc |= expect_int("install: no files", dsd_app_import_install(NULL, 1U, NULL), -1);
    rc |= expect_int("install: none asked", dsd_app_import_install(ic.files, 0U, NULL), -1);
    rc |= expect_int("install: too many", dsd_app_import_install(ic.files, DSD_APP_IMPORT_INSTALL_MAX + 1U, NULL), -1);
    ic.files[1].prov = NULL;
    rc |= expect_int("install: a file with no sidecar", dsd_app_import_install(ic.files, 2U, NULL), -1);
    ic.files[1].prov = &ic.prov[1];
    ic.files[1].path = ic.csv[0];
    rc |= expect_int("install: one path twice", dsd_app_import_install(ic.files, 2U, NULL), -1);
    ic.files[1].path = ic.csv[1];
    ic.files[1].text = NULL;
    rc |= expect_int("install: a file with no text", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("install: the map not emptied", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: refused whole", file_is(ic.csv[0], k_again), 1);
    install_case_remove(&ic);

    /* A file someone put there since the caller chose the name, or another import's, is not this import's to replace. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a hand-made file: made", write_file(ic.csv[1], "1,771000000\n"), 0);
    rc |= expect_int("install over a hand-made file: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("install over a hand-made file: untouched", file_is(ic.csv[1], "1,771000000\n"), 1);
    rc |= expect_int("install over a hand-made file: nothing else", entries(dir), 1);
    dsd_rr_provenance other;
    fill_prov(&other, "chan", 7, "3");
    rc |= expect_int("install over another import: made", dsd_app_import_provenance_write(ic.csv[1], &other), 0);
    rc |= expect_int("install over another import: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("install over another import: untouched", file_is(ic.csv[1], "1,771000000\n"), 1);
    rc |= expect_int("install over another import: nothing else", entries(dir), 2);
    install_case_remove(&ic);
    return rc;
}

/* Whether an install in @p dir keeps a file under a second name: not on Windows, nor where the file system has none. */
static int
takes_hard_links(const char* dir) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)dir;
    return 0;
#else
    char a[DSD_TEST_PATH_MAX];
    char b[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(a, sizeof a, dir, "link_probe.a");
    (void)dsd_test_path_join(b, sizeof b, dir, "link_probe.b");
    const int takes = write_file(a, "x") == 0 && dsd_hard_link(a, b) == 0;
    (void)remove(b);
    (void)remove(a);
    return takes;
#endif
}

/* A re-import that fails at any step leaves the import it would have replaced, byte for byte, sidecars included; over
   nothing, it leaves nothing. The channel map of the earlier import is missing in the third round. Every step fails over a
   whole earlier import; over none or half of one, only the moves (the last four) tell anything more. */
static int
test_install_failure_keeps_what_was_there(const char* dir) {
    int rc = 0;
    static install_case ic;
    static const char k_old_group[] = "id,mode,name\n100,B,Edited by hand\n";
    static const char k_old_chan[] = "channel(dec), freq(Hz)\n1,851012500\n";
    static const char k_old_side[] = "kind = group\nsid = 6673\nsite_ids = 11\n";
    for (int round = 0; round < 3; round++) {
        for (int step = (round == 0) ? 0 : 8; step < 12; step++) {
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "install fails: round %d step %d", round, step);
            install_case_init(&ic, dir);
            const int had_group = round != 1;
            const int had_chan = round == 0;
            if (had_group) {
                rc |= expect_int(tag, write_file(ic.csv[0], k_old_group) | write_file(ic.side[0], k_old_side), 0);
            }
            if (had_chan) {
                rc |= expect_int(tag, write_file(ic.csv[1], k_old_chan) | write_file(ic.side[1], k_old_side), 0);
            }
            dsd_app_import_fail_step_for_test(step);
            rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, NULL), -1);
            dsd_app_import_fail_step_for_test(-1);
            rc |= expect_int(tag, had_group ? file_is(ic.csv[0], k_old_group) : !exists(ic.csv[0]), 1);
            rc |= expect_int(tag, had_group ? file_is(ic.side[0], k_old_side) : !exists(ic.side[0]), 1);
            rc |= expect_int(tag, had_chan ? file_is(ic.csv[1], k_old_chan) : !exists(ic.csv[1]), 1);
            rc |= expect_int(tag, had_chan ? file_is(ic.side[1], k_old_side) : !exists(ic.side[1]), 1);
            rc |= expect_int(tag, entries(dir), 2 * (had_group + had_chan));
            install_case_remove(&ic);
        }
    }
    /* Put back, a file is the one it was, its time too; by copies, its bytes and permissions. */
    const int links = takes_hard_links(dir);
    for (int copies = 0; copies < 2; copies++) {
        install_case_init(&ic, dir);
        rc |= expect_int("install put back: seeded", seed_import(&ic, 0, k_old_group), 0);
        dsd_file_identity_t before;
        dsd_file_identity_t after;
        rc |= expect_int("install put back: identity", dsd_path_file_identity(ic.csv[0], &before), 0);
#if !DSD_PLATFORM_WIN_NATIVE
        struct stat st;
        rc |= expect_int("install put back: read-only", chmod(ic.csv[0], 0440), 0);
#endif
        dsd_app_import_without_links_for_test(copies);
        dsd_app_import_fail_step_for_test(11);
        rc |= expect_int("install put back: failed", dsd_app_import_install(ic.files, 2U, NULL), -1);
        dsd_app_import_fail_step_for_test(-1);
        rc |= expect_int("install put back: the bytes", file_is(ic.csv[0], k_old_group), 1);
#if !DSD_PLATFORM_WIN_NATIVE
        rc |= expect_int("install put back: its permissions", stat(ic.csv[0], &st) == 0 ? (int)(st.st_mode & 0777) : -1,
                         0440);
#endif
        if (!copies && links) {
            rc |= expect_int("install put back: identity again", dsd_path_file_identity(ic.csv[0], &after), 0);
            rc |= expect_int("install put back: the same file", dsd_file_identity_equal(&before, &after), 1);
        }
        rc |= expect_int("install put back: nothing else", entries(dir), 2);
        /* And an install that succeeds leaves neither. */
        rc |= expect_int("install put back: installed", dsd_app_import_install(ic.files, 2U, NULL), 0);
        rc |= expect_int("install put back: the new bytes", file_is(ic.csv[0], k_new_group), 1);
        rc |= expect_int("install put back: only the import", entries(dir), 4);
        dsd_app_import_without_links_for_test(0);
        install_case_remove(&ic);
    }
#if DSD_PLATFORM_WIN_NATIVE
    /* A read-only file cannot be replaced: refused before it gets a second name, which could not be removed. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a read-only file: seeded", seed_import(&ic, 0, k_old_group), 0);
    rc |= expect_int("install over a read-only file: made so",
                     SetFileAttributesA(ic.csv[0], FILE_ATTRIBUTE_READONLY) != 0, 1);
    rc |= expect_int("install over a read-only file: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("install over a read-only file: untouched", file_is(ic.csv[0], k_old_group), 1);
    rc |= expect_int("install over a read-only file: nothing else", entries(dir), 2);
    (void)SetFileAttributesA(ic.csv[0], FILE_ATTRIBUTE_NORMAL);
    install_case_remove(&ic);
#endif
    /* A second name someone else has is not taken; with none left, nothing is moved. */
    install_case_init(&ic, dir);
    char taken[DSD_TEST_PATH_MAX + 8];
    DSD_SNPRINTF(taken, sizeof taken, "%s.bak.1", ic.csv[0]);
    rc |=
        expect_int("install beside a .bak: seeded", seed_import(&ic, 0, k_old_group) | write_file(taken, "mine\n"), 0);
    rc |= expect_int("install beside a .bak: installed", dsd_app_import_install(ic.files, 2U, NULL), 0);
    rc |= expect_int("install beside a .bak: untouched", file_is(taken, "mine\n"), 1);
    (void)remove(taken);
    if (links) {
        for (int i = 1; i <= 99; i++) {
            DSD_SNPRINTF(taken, sizeof taken, "%s.bak.%d", ic.csv[0], i);
            rc |= write_file(taken, "mine\n") != 0;
        }
        ic.files[0].text = k_new_chan; /* anything but what is there */
        ic.files[0].len = strlen(k_new_chan);
        rc |= expect_int("install with no name left: refused", dsd_app_import_install(ic.files, 1U, NULL), -1);
        rc |= expect_int("install with no name left: untouched", file_is(ic.csv[0], k_new_group), 1);
        for (int i = 1; i <= 99; i++) {
            DSD_SNPRINTF(taken, sizeof taken, "%s.bak.%d", ic.csv[0], i);
            rc |= expect_int("install with no name left: theirs", file_is(taken, "mine\n"), 1);
            (void)remove(taken);
        }
    }
    install_case_remove(&ic);

    /* Without the hook: a folder where the last sidecar goes refuses it, after the others could have moved in. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a folder: seeded", seed_import(&ic, 0, k_old_group), 0);
    rc |= expect_int("install over a folder: made", dsd_mkdir(ic.side[1], 0700), 0);
    rc |= expect_int("install over a folder: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("install over a folder: the list stays", file_is(ic.csv[0], k_old_group), 1);
    rc |= expect_int("install over a folder: no channel map", exists(ic.csv[1]), 0);
    (void)dsd_test_rmdir(ic.side[1]);
    rc |= expect_int("install over a folder: nothing else", entries(dir), 2);
    install_case_remove(&ic);

#if !DSD_PLATFORM_WIN_NATIVE
    /* A link that names nothing is not a free path: it could not be put back, so nothing is moved over it. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a dangling link: made", symlink("nowhere", ic.csv[1]), 0);
    rc |= expect_int("install over a dangling link: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    rc |= expect_int("install over a dangling link: still there", dsd_path_type_nofollow(ic.csv[1], &type), 1);
    rc |= expect_int("install over a dangling link: still a link", type == DSD_PATH_TYPE_LINK, 1);
    rc |= expect_int("install over a dangling link: no file left", entries(dir), 0); /* the walk passes links over */
    install_case_remove(&ic);
#endif
    return rc;
}

/* ---- A file changed at one moment of an install ---- */

/* What a test does to the file of one path the @c nth time an install stops there (from 1). */
typedef struct {
    dsd_app_import_stop at;
    const char* path; /* the stop's first path, or its second at DSD_APP_IMPORT_STOP_RENAME */
    int nth;
    int (*act)(const char* from, const char* to);
    int fired; /* it was done, and worked */
    int renames;
} stop_plan;

static stop_plan g_plan;                     /* the hook takes no context pointer */
static char g_other[DSD_TEST_PATH_MAX + 32]; /* what some of the actions change: another file than the stop's */

static void
stop_reached(dsd_app_import_stop stop, const char* from, const char* to) {
    g_plan.renames += stop == DSD_APP_IMPORT_STOP_RENAME;
    const char* path = stop == DSD_APP_IMPORT_STOP_RENAME ? to : from;
    if (stop != g_plan.at || strcmp(path, g_plan.path) != 0 || g_plan.nth == 0) {
        return;
    }
    g_plan.nth--;
    if (g_plan.nth == 0) {
        g_plan.fired = g_plan.act(from, to) == 0;
    }
}

static void
stop_at(dsd_app_import_stop at, const char* path, int nth, int (*act)(const char*, const char*)) {
    g_plan = (stop_plan){at, path, nth, act, 0, 0};
    dsd_app_import_stop_for_test(stop_reached);
}

/* Give @p path the modification time of @p id. */
static int
set_time_of(const char* path, const dsd_file_identity_t* id) {
#if DSD_PLATFORM_WIN_NATIVE
    HANDLE h = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    const ULONGLONG ticks = ((ULONGLONG)(id->mtime_s + 11644473600LL) * 10000000ULL) + (ULONGLONG)(id->mtime_ns / 100);
    FILETIME when;
    when.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFULL);
    when.dwHighDateTime = (DWORD)(ticks >> 32);
    const int ok = SetFileTime(h, NULL, NULL, &when) != 0;
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    struct timespec times[2];
    times[0].tv_sec = (time_t)id->mtime_s;
    times[0].tv_nsec = (long)id->mtime_ns;
    times[1] = times[0];
    return utimensat(AT_FDCWD, path, times, 0);
#endif
}

/* The bytes of @p path, ended by a NUL: how many, or -1. */
static int
read_bytes(const char* path, char* buf, size_t size) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return -1;
    }
    const size_t n = fread(buf, 1U, size - 1U, fp);
    buf[n] = '\0';
    return fclose(fp) == 0 ? (int)n : -1;
}

/* An editor that writes into the file itself. */
static int
act_append(const char* path, const char* to) {
    (void)to;
    FILE* fp = dsd_fopen_append_existing_regular(path);
    if (!fp) {
        return -1;
    }
    const int rc = fputs("9,A,Mine,Mine\n", fp) < 0 ? -1 : 0;
    return fclose(fp) == 0 ? rc : -1;
}

/* An editor that puts another file at the path. Written beside it first, so that it is not given the old one's number. */
static int
act_replace(const char* path, const char* to) {
    (void)to;
    char beside[DSD_TEST_PATH_MAX + 32];
    DSD_SNPRINTF(beside, sizeof beside, "%s.new", path);
    return (write_file(beside, "mine\n") == 0 && dsd_replace_file_with_temp(beside, path) == 0) ? 0 : -1;
}

/* The same done to the stop's second path. */
static int
act_replace_second(const char* from, const char* to) {
    (void)from;
    return act_replace(to, "");
}

/* Put another file there with the same size and time, and the first byte @p first (0: the one it had). */
static int
put_twin(const char* path, int first) {
    static char bytes[1024];
    char twin[DSD_TEST_PATH_MAX + 16];
    dsd_file_identity_t id;
    dsd_file_identity_t now;
    DSD_SNPRINTF(twin, sizeof twin, "%s.twin", path);
    if (read_bytes(path, bytes, sizeof bytes) <= 0 || dsd_path_file_identity(path, &id) != 0) {
        return -1;
    }
    bytes[0] = first != 0 ? (char)first : bytes[0];
    if (write_file(twin, bytes) != 0 || set_time_of(twin, &id) != 0 || dsd_replace_file_with_temp(twin, path) != 0) {
        (void)remove(twin);
        return -1;
    }
    return (dsd_path_file_identity(path, &now) == 0 && dsd_file_identity_equal(&id, &now)) ? 0 : -1;
}

static int
act_twin(const char* path, const char* to) {
    (void)to;
    return put_twin(path, 0);
}

static int
act_twin_edited(const char* path, const char* to) {
    (void)to;
    return put_twin(path, '~');
}

/* Another first byte in the file itself, its size and time as they were: only the bytes tell. */
static int
act_edit_unseen(const char* path, const char* to) {
    (void)to;
    static char bytes[1024];
    dsd_file_identity_t id;
    if (read_bytes(path, bytes, sizeof bytes) <= 0 || dsd_path_file_identity(path, &id) != 0) {
        return -1;
    }
    bytes[0] = '~';
    return (write_file(path, bytes) == 0 && set_time_of(path, &id) == 0) ? 0 : -1;
}

/* The same bytes written again an hour later: someone saved the file. */
static int
act_save_again(const char* path, const char* to) {
    (void)to;
    dsd_file_identity_t id;
    if (dsd_path_file_identity(path, &id) != 0) {
        return -1;
    }
    id.mtime_s += 3600;
    return set_time_of(path, &id);
}

/* A rename that works and is reported as failed: done here first, so the one that follows finds no file to move. */
static int
act_rename_first(const char* from, const char* to) {
    return dsd_replace_file_with_temp(from, to);
}

/* And someone writes to the file before it is looked at: with its size and time as they were, only the bytes tell. */
static int
act_rename_then_edit(const char* from, const char* to) {
    return (dsd_replace_file_with_temp(from, to) == 0 && act_edit_unseen(to, "") == 0) ? 0 : -1;
}

/* And the file cannot be looked at afterwards. */
static int
act_rename_unseen(const char* from, const char* to) {
    g_unseen = g_plan.path;
    return dsd_replace_file_with_temp(from, to);
}

/* A rename that works and is reported as failed frees its old name: someone takes that at the next stop, a move to or an
   undo of @c g_next. */
static const char* g_next;
static dsd_app_import_stop g_next_at;

static int
act_take_other(const char* from, const char* to) {
    (void)from;
    (void)to;
    return write_file(g_other, "mine\n");
}

static int
act_rename_then_take(const char* from, const char* to) {
    DSD_SNPRINTF(g_other, sizeof g_other, "%s", from);
    const int rc = dsd_replace_file_with_temp(from, to);
    g_plan = (stop_plan){g_next_at, g_next, 1, act_take_other, 0, 0};
    return rc;
}

/* Someone takes the free name first. */
static int
act_take_name(const char* from, const char* to) {
    (void)from;
    return write_file(to, "mine\n");
}

/* The same where the new name is made before the old one goes, and the old one stays. */
static int
act_link_first(const char* from, const char* to) {
    return dsd_hard_link(from, to);
}

/* The move cannot work, and someone puts a file of theirs at the path meanwhile. */
static int
act_spoil_and_replace(const char* from, const char* to) {
    return (remove(from) == 0 && remove(to) == 0 && write_file(to, "mine\n") == 0) ? 0 : -1;
}

static int
act_replace_other(const char* from, const char* to) {
    (void)from;
    (void)to;
    return act_replace(g_other, "");
}

/* A kept copy that something writes to. */
static int
act_append_second(const char* from, const char* to) {
    (void)from;
    return act_append(to, "");
}

#if !DSD_PLATFORM_WIN_NATIVE
static void
restrict_file(const char* path) {
    (void)chmod(path, 0400);
}

/* A link at the stop's first path, to its second. */
static int
act_link_to_second(const char* from, const char* to) {
    return (remove(from) == 0 && symlink(to, from) == 0) ? 0 : -1;
}
#endif

/* The file that is at @p path once @p act is done to one that holds @p text. */
static int
act_result(const char* dir, int (*act)(const char*, const char*), const char* text, char* out, size_t size) {
    char path[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(path, sizeof path, dir, "model.txt");
    const int ok = write_file(path, text) == 0 && act(path, "") == 0 && read_bytes(path, out, size) >= 0;
    (void)remove(path);
    return ok ? 0 : -1;
}

static const char k_kept_group[] = "id,mode,name\n100,B,Edited by hand\n";
static const char k_kept_chan[] = "channel(dec), freq(Hz)\n1,851012500\n";
static const char k_kept_side[] = "kind = group\nsid = 6673\nsite_ids = 11\n";

/* The last file in a folder that is a sidecar kept aside, by its name. */
static int
find_kept_side(const char* name, void* user) {
    static const char k_begin[] = "Fire group.csv.rr.";
    if (strncmp(name, k_begin, strlen(k_begin)) == 0) {
        DSD_SNPRINTF((char*)user, 128U, "%s", name);
    }
    return 0;
}

/* The earlier group list was not put back: the sidecar it had is beside it, and not over the file that is there. Takes
   the kept one away. */
static int
expect_side_kept(const char* dir, const install_case* ic) {
    char name[128] = "";
    char path[DSD_TEST_PATH_MAX];
    int rc = expect_int("kept sidecar: walked", dsd_dir_list(dir, find_kept_side, name), 0);
    (void)dsd_test_path_join(path, sizeof path, dir, name);
    rc |= expect_int("kept sidecar: what it held", file_is(path, k_kept_side), 1);
    rc |= expect_int("kept sidecar: not put back", file_is(ic->side[0], k_kept_side), 0);
    if (name[0] != '\0') {
        (void)remove(path);
    }
    return rc;
}

/* An install that fails at its last step, over an earlier import of the group list alone, while @p act is done to the
   file of @p path (@p text once installed) just before it is put back: that file stays, what the path held before is in
   the kept one, both are named, and every other path is as it was, but for the sidecar of a changed CSV: someone's own
   bytes have none. The last step moves a CSV, which is then the one of the other half: a path of the channel map, where
   nothing was (@p held NULL), is installed first. */
static int
undo_keeps_a_changed_file(const char* dir, const char* tag, const char* path, const char* text, const char* held,
                          int (*act)(const char*, const char*)) {
    int rc = 0;
    static install_case ic;
    static char want[1024];
    static char got[1024];
    static char error[4096];
    static dsd_app_import_left left;
    install_case_init(&ic, dir);
    if (held == NULL) {
        const dsd_app_import_file group = ic.files[0];
        ic.files[0] = ic.files[1];
        ic.files[1] = group;
    }
    rc |= expect_int(tag, write_file(ic.csv[0], k_kept_group) | write_file(ic.side[0], k_kept_side), 0);
    rc |= expect_int(tag, act_result(dir, act, text, want, sizeof want), 0);
    stop_at(DSD_APP_IMPORT_STOP_UNDO, path, 1, act);
    dsd_app_import_fail_step_for_test(11);
    dsd_neo_log_capture_error(error, sizeof error);
    rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_neo_log_capture_error(NULL, 0);
    dsd_app_import_fail_step_for_test(-1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("undo: the file was changed", g_plan.fired, 1);
    rc |= expect_int("undo: the changed file is there", read_bytes(path, got, sizeof got) >= 0, 1);
    rc |= expect_str(tag, got, want);
    const int list_changed = strcmp(path, ic.csv[0]) == 0;
    rc |= expect_int("undo: the path is reported, and the list's sidecar", (int)left.count, 1 + list_changed);
    rc |= expect_str("undo: the path", left.path, path);
    rc |= expect_int("undo: the log names it", strstr(error, path) != NULL, 1);
    if (held != NULL) {
        rc |= expect_int("undo: a kept file is reported", left.kept[0] != '\0', 1);
        rc |= expect_int("undo: the kept file has what the path held", file_is(left.kept, held), 1);
        rc |= expect_int("undo: the log names the kept file", strstr(error, left.kept) != NULL, 1);
        (void)remove(left.kept);
    } else {
        rc |= expect_str("undo: nothing was kept", left.kept, "");
    }
    if (list_changed) {
        rc |= expect_side_kept(dir, &ic);
        rc |= expect_int("undo: the changed list has no sidecar", exists(ic.side[0]), 0);
    } else {
        rc |= expect_int("undo: the group list is back", file_is(ic.csv[0], k_kept_group), 1);
        rc |= expect_int("undo: its sidecar is back", file_is(ic.side[0], k_kept_side), strcmp(path, ic.side[0]) != 0);
    }
    rc |= expect_int("undo: nothing else", entries(dir), (held == NULL) ? 3 : (list_changed ? 1 : 2));
    install_case_remove(&ic);
    return rc;
}

static int
test_undo_touches_only_what_was_installed(const char* dir) {
    int rc = 0;
    static install_case ic;
    static char side_text[2][1024];
    install_case_init(&ic, dir);
    for (int i = 0; i < 2; i++) {
        rc |= expect_int("undo: a sidecar's text", dsd_app_import_provenance_write(ic.csv[i], &ic.prov[i]), 0);
        rc |=
            expect_int("undo: a sidecar's text read", read_bytes(ic.side[i], side_text[i], sizeof side_text[i]) > 0, 1);
        (void)remove(ic.side[i]);
    }

    static const struct {
        const char* tag;
        int (*act)(const char*, const char*);
    } k_acts[] = {
        {"undo: appended to", act_append},      {"undo: replaced", act_replace},
        {"undo: replaced by a twin", act_twin}, {"undo: edited unseen", act_edit_unseen},
        {"undo: saved again", act_save_again},
    };

    for (size_t i = 0; i < sizeof k_acts / sizeof k_acts[0]; i++) {
        for (int copies = 0; copies < 2; copies++) {
            dsd_app_import_without_links_for_test(copies);
            rc |= undo_keeps_a_changed_file(dir, k_acts[i].tag, ic.csv[0], k_new_group, k_kept_group, k_acts[i].act);
            rc |= undo_keeps_a_changed_file(dir, k_acts[i].tag, ic.side[0], side_text[0], k_kept_side, k_acts[i].act);
        }
        dsd_app_import_without_links_for_test(0);
        rc |= undo_keeps_a_changed_file(dir, k_acts[i].tag, ic.csv[1], k_new_chan, NULL, k_acts[i].act);
        rc |= undo_keeps_a_changed_file(dir, k_acts[i].tag, ic.side[1], side_text[1], NULL, k_acts[i].act);
    }
    return rc;
}

/* A file that changes while it is kept aside is not what the kept one would put back: refused before anything moves,
   the changed file as it is. */
static int
keeping_a_changing_file_is_refused(const char* dir, const char* tag, dsd_app_import_stop at,
                                   int (*act)(const char*, const char*)) {
    int rc = 0;
    static install_case ic;
    static char want[1024];
    static char got[1024];
    static dsd_app_import_left left;
    install_case_init(&ic, dir);
    rc |= expect_int(tag, seed_import(&ic, 0, k_kept_group), 0);
    rc |= expect_int(tag, act_result(dir, act, k_kept_group, want, sizeof want), 0);
    stop_at(at, ic.csv[0], 1, act);
    rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("keep: the file was changed", g_plan.fired, 1);
    rc |= expect_int("keep: nothing was moved", g_plan.renames, 0);
    rc |= expect_int("keep: nothing to report", (int)left.count, 0);
    rc |= expect_int("keep: the changed file is there", read_bytes(ic.csv[0], got, sizeof got) >= 0, 1);
    rc |= expect_str(tag, got, want);
    rc |= expect_int("keep: its sidecar too", file_is(ic.side[0], k_kept_side), 1);
    rc |= expect_int("keep: nothing else", entries(dir), 2);
    install_case_remove(&ic);
    return rc;
}

static int
test_a_file_changed_while_kept(const char* dir) {
    int rc = 0;
    dsd_app_import_without_links_for_test(1);
    rc |= keeping_a_changing_file_is_refused(dir, "copy: appended to", DSD_APP_IMPORT_STOP_COPYING, act_append);
    rc |= keeping_a_changing_file_is_refused(dir, "copy: appended to after", DSD_APP_IMPORT_STOP_KEPT, act_append);
    rc |= keeping_a_changing_file_is_refused(dir, "copy: replaced", DSD_APP_IMPORT_STOP_KEPT, act_replace);
    rc |=
        keeping_a_changing_file_is_refused(dir, "copy: replaced by a twin", DSD_APP_IMPORT_STOP_KEPT, act_twin_edited);
    dsd_app_import_without_links_for_test(0);
    /* A second name is the file itself, so an edit reaches both: the import would throw it away. */
    rc |= keeping_a_changing_file_is_refused(dir, "link: appended to", DSD_APP_IMPORT_STOP_KEPT, act_append);
    rc |= keeping_a_changing_file_is_refused(dir, "link: replaced", DSD_APP_IMPORT_STOP_KEPT, act_replace);
    rc |=
        keeping_a_changing_file_is_refused(dir, "link: replaced by a twin", DSD_APP_IMPORT_STOP_KEPT, act_twin_edited);
    return rc;
}

/* A file replaced while its digest was taken, by one of the same size and time: the digest is the old file's. Windows
   replaces no file that is open, and there the read stands. */
static int
test_identity_is_of_the_file_at_the_path(const char* dir) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    char want[64];
    static const char k_stored[] = "id,mode,name\n100,A,Dispatch\n";
    static const char k_refresh[] = "id,mode,name\n100,A,Dispatch\n200,A,Fire\n";
    (void)dsd_test_path_join(path, sizeof path, dir, "Twin group.csv");
    DSD_SNPRINTF(want, sizeof want, "~%s", k_stored + 1);
    rc |= expect_int("twin: seeded", write_file(path, k_stored), 0);
    dsd_app_import_identity seen;
    stop_at(DSD_APP_IMPORT_STOP_READ, path, 1, act_twin_edited);
    int got = dsd_app_import_identity_read(path, &seen);
    dsd_app_import_stop_for_test(NULL);
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= expect_int("twin: the file was replaced", g_plan.fired, 1);
#endif
    rc |= expect_int("twin: no identity", got, g_plan.fired ? -1 : 0);
    rc |= expect_int("twin: and says so", seen.read, !g_plan.fired);

    rc |= expect_int("twin: seeded again", write_file(path, k_stored), 0);
    rc |= expect_int("twin: identity", dsd_app_import_identity_read(path, &seen), 0);
    stop_at(DSD_APP_IMPORT_STOP_READ, path, 1, act_twin_edited);
    got = dsd_app_import_replace_checked(path, k_refresh, strlen(k_refresh), 0, &seen);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("twin: the refresh is refused", got, g_plan.fired ? -3 : 0);
    rc |= expect_int("twin: the file put there stays", file_is(path, g_plan.fired ? want : k_refresh), 1);
    (void)remove(path);
    rc |= expect_int("twin: nothing else", entries(dir), 0);
    return rc;
}

/* A rename that happened is found out, however it was reported: what it moved is in place, not undone by halves, and the
   user's file is never taken for the staged one. */
static int
test_rename_reported_as_failed(const char* dir) {
    int rc = 0;
    static install_case ic;
    static dsd_app_import_left left;
    const int links = takes_hard_links(dir);
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_without_links_for_test(copies);
        /* Over an earlier file, and where nothing was. */
        for (int i = 0; i < 2; i++) {
            install_case_init(&ic, dir);
            rc |= expect_int("lost reply: seeded", seed_import(&ic, 0, k_kept_group), 0);
            stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[i], 1, act_rename_first);
            rc |= expect_int("lost reply: installed", dsd_app_import_install(ic.files, 2U, &left), 0);
            rc |= expect_int("lost reply: the rename was made", g_plan.fired, 1);
            rc |= expect_int("lost reply: the group list", file_is(ic.csv[0], k_new_group), 1);
            rc |= expect_int("lost reply: the channel map", file_is(ic.csv[1], k_new_chan), 1);
            rc |= expect_int("lost reply: nothing else", entries(dir), 4);
            install_case_remove(&ic);
        }
        /* The same, and a later step fails: undone like any other. */
        for (int i = 0; i < 2; i++) {
            install_case_init(&ic, dir);
            rc |= expect_int("lost reply, undone: seeded", seed_import(&ic, 0, k_kept_group), 0);
            stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[i], 1, act_rename_first);
            dsd_app_import_fail_step_for_test(11);
            rc |= expect_int("lost reply, undone: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
            dsd_app_import_fail_step_for_test(-1);
            rc |= expect_int("lost reply, undone: nothing to report", (int)left.count, 0);
            rc |= expect_int("lost reply, undone: the group list is back", file_is(ic.csv[0], k_kept_group), 1);
            rc |= expect_int("lost reply, undone: nothing else", entries(dir), 2);
            install_case_remove(&ic);
        }
        /* The rename that puts the group list back. */
        install_case_init(&ic, dir);
        rc |= expect_int("lost reply of an undo: seeded", seed_import(&ic, 0, k_kept_group), 0);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 2, act_rename_first);
        dsd_app_import_fail_step_for_test(11);
        rc |= expect_int("lost reply of an undo: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
        dsd_app_import_fail_step_for_test(-1);
        rc |= expect_int("lost reply of an undo: the rename was made", g_plan.fired, 1);
        rc |= expect_int("lost reply of an undo: nothing to report", (int)left.count, 0);
        rc |= expect_int("lost reply of an undo: the group list is back", file_is(ic.csv[0], k_kept_group), 1);
        rc |= expect_int("lost reply of an undo: nothing else", entries(dir), 2);
        install_case_remove(&ic);

        /* A rename that did fail, over a file that is no longer the one kept: that one is not thrown away. */
        install_case_init(&ic, dir);
        rc |= expect_int("failed over another file: seeded", seed_import(&ic, 0, k_kept_group), 0);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_spoil_and_replace);
        rc |= expect_int("failed over another file: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
        rc |= expect_int("failed over another file: made", g_plan.fired, 1);
        rc |= expect_int("failed over another file: theirs stays", file_is(ic.csv[0], "mine\n"), 1);
        rc |= expect_int("failed over another file: reported", (int)left.count, 2);
        rc |= expect_int("failed over another file: the kept one", file_is(left.kept, k_kept_group), 1);
        rc |= expect_int("failed over another file: no sidecar of theirs", exists(ic.side[0]), 0);
        (void)remove(left.kept);
        rc |= expect_side_kept(dir, &ic);
        rc |= expect_int("failed over another file: nothing else", entries(dir), 1);
        install_case_remove(&ic);
    }
    dsd_app_import_without_links_for_test(0);
    if (links) {
        install_case_init(&ic, dir);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_link_first);
        rc |= expect_int("lost reply, both names: installed", dsd_app_import_install(ic.files, 2U, &left), 0);
        rc |= expect_int("lost reply, both names: made", g_plan.fired, 1);
        rc |= expect_int("lost reply, both names: the group list", file_is(ic.csv[0], k_new_group), 1);
        rc |= expect_int("lost reply, both names: nothing else", entries(dir), 4);
        install_case_remove(&ic);
    }

    /* A refresh: the user would be told to try again over a file that is already the new one. */
    install_case_init(&ic, dir);
    rc |= expect_int("lost reply of a refresh: seeded", write_file(ic.csv[0], k_kept_group), 0);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_rename_first);
    rc |= expect_int("lost reply of a refresh: replaced",
                     dsd_app_import_replace_checked(ic.csv[0], k_new_group, strlen(k_new_group), 0, NULL), 0);
    rc |= expect_int("lost reply of a refresh: made", g_plan.fired, 1);
    rc |= expect_int("lost reply of a refresh: the new list", file_is(ic.csv[0], k_new_group), 1);
    rc |= expect_int("lost reply of a refresh: nothing else", entries(dir), 1);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_rename_unseen);
    rc |= expect_int("untold refresh: said so",
                     dsd_app_import_replace_checked(ic.csv[0], k_kept_group, strlen(k_kept_group), 0, NULL), -4);
    g_unseen = NULL;
    rc |= expect_int("untold refresh: nothing else", entries(dir), 1);
    dsd_app_import_stop_for_test(NULL);
    install_case_remove(&ic);
    return rc;
}

/* What a program killed at any stop of an install would leave: each CSV that is there with its record. */
static const install_case* g_recorded;
static int g_recorded_stops;
static int g_unrecorded; /* CSVs seen without one: no list shows such a file, and no import takes its name again */

static void
count_unrecorded(dsd_app_import_stop stop, const char* from, const char* to) {
    (void)from;
    (void)to;
    if (stop != DSD_APP_IMPORT_STOP_RENAME && stop != DSD_APP_IMPORT_STOP_UNDO) {
        return;
    }
    g_recorded_stops++;
    for (int i = 0; i < 2; i++) {
        g_unrecorded += exists(g_recorded->csv[i]) && !exists(g_recorded->side[i]);
    }
}

static int
test_a_csv_is_never_without_its_record(const char* dir) {
    int rc = 0;
    static install_case ic;
    static const char k_other[] = "kind = group\nsid = 7\nsite_ids = 3\n";
    g_recorded = &ic;
    for (int had_group = 0; had_group < 2; had_group++) {
        for (int step = 8; step <= 12; step++) { /* each of the four moves fails, and none */
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "recorded: over %d, step %d", had_group, step);
            install_case_init(&ic, dir);
            rc |= expect_int(tag, had_group ? seed_import(&ic, 0, k_kept_group) : 0, 0);
            g_recorded_stops = 0;
            g_unrecorded = 0;
            dsd_app_import_stop_for_test(count_unrecorded);
            dsd_app_import_fail_step_for_test(step);
            rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, NULL), step < 12 ? -1 : 0);
            dsd_app_import_fail_step_for_test(-1);
            dsd_app_import_stop_for_test(NULL);
            rc |= expect_int(tag, step == 8 || g_recorded_stops > 0, 1);
            rc |= expect_int(tag, g_unrecorded, 0);
            install_case_remove(&ic);
        }
    }
    g_recorded = NULL;
    /* What the kill does leave, a record alone, takes no name, whosever it is. */
    install_case_init(&ic, dir);
    rc |= expect_int("record alone: seeded", write_file(ic.side[0], k_other), 0);
    rc |= expect_int("record alone: installed", dsd_app_import_install(ic.files, 2U, NULL), 0);
    rc |= expect_int("record alone: nothing else", entries(dir), 4);
    install_case_remove(&ic);
    return rc;
}

/* An earlier import's two halves, whole. */
static int
seed_both(const install_case* ic) {
    return seed_import(ic, 0, k_kept_group) | seed_import(ic, 1, k_kept_chan);
}

typedef struct {
    size_t count;
    char names[16][128];
} folder_names;

static int
note_name(const char* name, void* user) {
    folder_names* all = (folder_names*)user;
    if (all->count < sizeof all->names / sizeof all->names[0]) {
        DSD_SNPRINTF(all->names[all->count++], sizeof all->names[0], "%s", name);
    }
    return 0;
}

static void
empty_folder(const char* dir) {
    static folder_names all;
    char path[DSD_TEST_PATH_MAX];
    all.count = 0U;
    (void)dsd_dir_list(dir, note_name, &all);
    for (size_t i = 0; i < all.count; i++) {
        (void)dsd_test_path_join(path, sizeof path, dir, all.names[i]);
        (void)remove(path);
    }
}

static int
act_remove(const char* path, const char* to) {
    (void)to;
    return remove(path);
}

/* An empty folder in the file's place, which a removal takes as it takes a file. */
static int
act_make_folder(const char* path, const char* to) {
    (void)to;
    return (remove(path) == 0 && dsd_mkdir(path, 0700) == 0) ? 0 : -1;
}

#if !DSD_PLATFORM_WIN_NATIVE
static int
act_make_link(const char* path, const char* to) {
    (void)to;
    return (remove(path) == 0 && symlink("nowhere", path) == 0) ? 0 : -1;
}
#endif

/* Another file, and one that cannot be looked at. */
static int
act_hide(const char* path, const char* to) {
    g_unseen = path;
    return act_replace(path, to);
}

/* Do g_act to g_act_on, whatever file the stop is about. */
static const char* g_act_on;
static int (*g_act)(const char*, const char*);

static int
act_elsewhere(const char* from, const char* to) {
    (void)from;
    (void)to;
    return g_act(g_act_on, "");
}

/* The restore of a file works and is reported as failed, and someone puts a file of theirs there before it is looked
   at. */
static int
act_rename_then_replace(const char* from, const char* to) {
    return (dsd_replace_file_with_temp(from, to) == 0 && act_replace(to, "") == 0) ? 0 : -1;
}

/* Someone's file that comes to the map's path at one stop of an install that has already begun: it never gets a record,
   not even while the install goes on, and what the path held before is not thrown away. */
static int
test_a_file_that_comes_during_the_moves_gets_no_record(const char* dir) {
    int rc = 0;
    static install_case ic;
    static dsd_app_import_left left;
    for (int over = 0; over < 2; over++) {
        int (*const act)(const char*, const char*) = over ? act_replace_other : act_take_other;
        /* While the list moves in: the map's pair is left as it is. */
        install_case_init(&ic, dir);
        rc |= expect_int("comes early: seeded", over ? seed_both(&ic) : 0, 0);
        DSD_SNPRINTF(g_other, sizeof g_other, "%s", ic.csv[1]);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act);
        rc |= expect_int("comes early: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
        rc |= expect_int("comes early: made", g_plan.fired, 1);
        /* The list's two, and putting those back; none of the map's. */
        rc |= expect_int("comes early: the map's record was not moved", g_plan.renames, over ? 4 : 2);
        rc |= expect_int("comes early: theirs stays", file_is(ic.csv[1], "mine\n"), 1);
        rc |= expect_int("comes early: its record is as it was", file_is(ic.side[1], k_kept_side), over);
        rc |= expect_int("comes early: nothing to report", (int)left.count, 0);
        rc |= expect_int("comes early: nothing else", entries(dir), over ? 4 : 1);
        empty_folder(dir);
        /* While the map's record moves in, right before the map. */
        install_case_init(&ic, dir);
        rc |= expect_int("comes late: seeded", over ? seed_both(&ic) : 0, 0);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.side[1], 1, act);
        rc |= expect_int("comes late: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
        dsd_app_import_stop_for_test(NULL);
        rc |= expect_int("comes late: made", g_plan.fired, 1);
        rc |= expect_int("comes late: theirs stays", file_is(ic.csv[1], "mine\n"), 1);
        rc |= expect_int("comes late: with no record", exists(ic.side[1]), 0);
        rc |= expect_int("comes late: the pair before is reported", (int)left.count, over ? 2 : 0);
        rc |= expect_int("comes late: and kept", !over || file_is(left.kept, k_kept_chan), 1);
        rc |= expect_int("comes late: nothing else", entries(dir), over ? 5 : 1);
        empty_folder(dir);
    }
    /* A restore that is not to be believed: what is there now decides. */
    install_case_init(&ic, dir);
    rc |= expect_int("restored, replaced: seeded", seed_import(&ic, 0, k_kept_group), 0);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 2, act_rename_then_replace);
    dsd_app_import_fail_step_for_test(11);
    rc |= expect_int("restored, replaced: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_fail_step_for_test(-1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("restored, replaced: made", g_plan.fired, 1);
    rc |= expect_int("restored, replaced: theirs stays", file_is(ic.csv[0], "mine\n"), 1);
    rc |= expect_int("restored, replaced: with no record", exists(ic.side[0]), 0);
    rc |= expect_side_kept(dir, &ic);
    empty_folder(dir);
    return rc;
}

/* The import @p ic with the half @p stays unwritten: its CSV stays as @p marks has it. */
static void
install_case_keep(install_case* ic, int stays, const dsd_app_import_marks* marks) {
    ic->files[stays].text = NULL;
    ic->files[stays].len = 0U;
    ic->files[stays].stays = marks;
}

/* A new half beside a stored one that stays, whichever of them goes in first: only that one's sidecar is written, with
   the new half or not at all. */
static int
test_install_beside_a_file_that_stays(const char* dir) {
    static const char* const k_olds[2] = {k_kept_group, k_kept_chan};
    static const char* const k_kinds[2] = {"group", "chan"};
    int rc = 0;
    static install_case ic;
    static dsd_app_import_marks marks;
    dsd_rr_provenance back;
    for (int stays = 0; stays < 2; stays++) {
        for (int step = 0; step <= 9; step++) { /* six steps of the new half and three of the other; then none fails */
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "stays: %d, step %d", stays, step);
            install_case_init(&ic, dir);
            rc |= expect_int(tag, seed_both(&ic), 0);
            rc |= expect_int(tag, write_file(ic.side[1], "kind = chan\nsid = 6673\nsite_ids = 11\n"), 0);
            const char* const old_side = stays ? "kind = chan\nsid = 6673\nsite_ids = 11\n" : k_kept_side;
            rc |= expect_int(
                tag,
                dsd_app_import_half_usable(ic.csv[stays], k_kinds[stays], 6673, "11", DSD_RR_PROTO_P25, &back, &marks),
                1);
            install_case_keep(&ic, stays, &marks);
            dsd_app_import_fail_step_for_test(step);
            rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, NULL), step < 9 ? -1 : 0);
            dsd_app_import_fail_step_for_test(-1);
            rc |= expect_int(tag, file_is(ic.csv[1 - stays], k_olds[1 - stays]), step < 9);
            rc |= expect_int(tag, file_is(ic.csv[stays], k_olds[stays]), 1);
            rc |= expect_int(tag, file_is(ic.side[stays], old_side), step < 9);
            rc |= expect_int(tag, entries(dir), 4);
            for (int i = 0; i < 2; i++) {
                DSD_MEMSET(&back, 0, sizeof back);
                rc |= expect_int(tag, dsd_app_import_provenance_read(ic.csv[i], &back), 0);
                rc |= expect_str(tag, back.system_name, step < 9 ? "" : "SARA");
            }
            install_case_remove(&ic);
        }
    }

    /* One that is another file by then, or has another sidecar, or is gone, stops the import: before it, and during the
       moves of the new half. */
    static int (*const k_acts[])(const char*, const char*) = {act_replace, act_append, act_remove};
    for (size_t act = 0; act < sizeof k_acts / sizeof k_acts[0]; act++) {
        for (int when = 0; when < 3; when++) { /* its CSV, its sidecar, its CSV while the list moves in */
            char tag[64];
            DSD_SNPRINTF(tag, sizeof tag, "changed: act %d, when %d", (int)act, when);
            install_case_init(&ic, dir);
            rc |= expect_int(tag, seed_both(&ic), 0);
            rc |= expect_int(
                tag, dsd_path_file_mark(ic.csv[1], &marks.csv) | dsd_path_file_mark(ic.side[1], &marks.sidecar), 0);
            install_case_keep(&ic, 1, &marks);
            g_act_on = when == 1 ? ic.side[1] : ic.csv[1];
            g_act = k_acts[act];
            if (when < 2) {
                rc |= expect_int(tag, act_elsewhere("", ""), 0);
            } else {
                stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_elsewhere);
            }
            rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, NULL), -1);
            dsd_app_import_stop_for_test(NULL);
            rc |= expect_int(tag, file_is(ic.csv[0], k_kept_group) && file_is(ic.side[0], k_kept_side), 1);
            rc |= expect_int(tag, when == 1 || file_is(ic.side[1], k_kept_side), 1);
            rc |= expect_int(tag, entries(dir), k_acts[act] == act_remove ? 3 : 4);
            empty_folder(dir);
        }
    }

    /* The one that stays comes first, and is saved over while the other one goes in. */
    install_case_init(&ic, dir);
    rc |= expect_int("stays, saved over: seeded", seed_both(&ic), 0);
    rc |= expect_int("stays, saved over: seen",
                     dsd_path_file_mark(ic.csv[0], &marks.csv) | dsd_path_file_mark(ic.side[0], &marks.sidecar), 0);
    install_case_keep(&ic, 0, &marks);
    g_act_on = ic.csv[0];
    g_act = act_replace;
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[1], 1, act_elsewhere);
    rc |= expect_int("stays, saved over: refused", dsd_app_import_install(ic.files, 2U, NULL), -1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("stays, saved over: the other is as it was", file_is(ic.csv[1], k_kept_chan), 1);
    rc |= expect_int("stays, saved over: theirs has no record", exists(ic.side[0]), 0);
    empty_folder(dir);

    /* A record is that of the very name: nothing in it is filled in. */
    char named[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(named, sizeof named, dir, "Metro group.csv.rr");
    rc |= expect_int("named: record", write_file(named, k_kept_side), 0);
    (void)dsd_test_path_join(named, sizeof named, dir, "Metro$DSD_NEO_TEST_NONE group.csv");
    rc |= expect_int("named: not borrowed", dsd_app_import_provenance_read(named, &back), -1);
    empty_folder(dir);
    return rc;
}

/* Whether every CSV that is there has the sidecar it should: an import's its own, someone's own file none; and no
   sidecar is there alone. */
static int
expect_sidecars_fit(const char* tag, const install_case* ic) {
    static const char* const olds[2] = {k_kept_group, k_kept_chan};
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        const int import = file_is(ic->csv[i], ic->files[i].text) || file_is(ic->csv[i], olds[i]);
        rc |= expect_int(tag, exists(ic->side[i]), import);
        rc |= expect_int(tag, file_is(ic->side[i], k_kept_side), file_is(ic->csv[i], olds[i]));
    }
    return rc;
}

/* Every move that can fail, over nothing and over an earlier import, while nothing else happens and while someone puts
   a file of theirs at one of the paths just before it is undone. */
static int
test_what_a_failed_install_leaves_has_its_own_record(const char* dir) {
    int rc = 0;
    static install_case ic;
    for (int over = 0; over < 2; over++) {
        for (int step = 8; step < 12; step++) {
            for (int theirs = 0; theirs < 3; theirs++) { /* the list's path, the map's, none */
                char tag[64];
                DSD_SNPRINTF(tag, sizeof tag, "own record: over %d, step %d, theirs %d", over, step, theirs);
                install_case_init(&ic, dir);
                rc |= expect_int(tag, over ? seed_both(&ic) : 0, 0);
                stop_at(DSD_APP_IMPORT_STOP_UNDO, theirs < 2 ? ic.csv[theirs] : "", 1, act_replace);
                dsd_app_import_fail_step_for_test(step);
                rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U, NULL), -1);
                dsd_app_import_fail_step_for_test(-1);
                dsd_app_import_stop_for_test(NULL);
                rc |= expect_int(tag, g_plan.fired, theirs == 0 && step >= 10);
                rc |= expect_int(tag, file_is(ic.csv[0], "mine\n"), g_plan.fired);
                rc |= expect_sidecars_fit(tag, &ic);
                empty_folder(dir);
            }
        }
    }
    /* A list that will not go again stays an import, which the browser can delete. */
    install_case_init(&ic, dir);
    stick(ic.csv[0], -1);
    dsd_app_import_fail_step_for_test(11);
    static dsd_app_import_left left;
    rc |= expect_int("will not go: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_fail_step_for_test(-1);
    stick(NULL, 0);
    rc |= expect_int("will not go: it is there", file_is(ic.csv[0], k_new_group), 1);
    rc |= expect_int("will not go: with its sidecar", exists(ic.side[0]), 1);
    rc |= expect_int("will not go: reported", (int)left.count, 1);
    rc |= expect_str("will not go: by its path", left.path, ic.csv[0]);
    rc |= expect_int("will not go: nothing else", entries(dir), 2);
    install_case_remove(&ic);
    /* A sidecar that was there alone does not end up beside the file someone else put at the name meanwhile. */
    install_case_init(&ic, dir);
    rc |= expect_int("left alone: seeded", write_file(ic.side[1], k_kept_side), 0);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[1], 1, act_take_name);
    rc |= expect_int("left alone: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("left alone: theirs stays", file_is(ic.csv[1], "mine\n"), 1);
    rc |= expect_int("left alone: nothing to report", (int)left.count, 0);
    rc |= expect_int("left alone: and has no sidecar", entries(dir), 1);
    install_case_remove(&ic);
    return rc;
}

/* A file saved over while the files before it are moved in is not replaced, and those are put back. */
static int
test_a_later_file_changed_during_the_moves(const char* dir) {
    int rc = 0;
    static install_case ic;
    static dsd_app_import_left left;
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_without_links_for_test(copies);
        install_case_init(&ic, dir);
        rc |= expect_int("later: seeded", seed_both(&ic), 0);
        DSD_SNPRINTF(g_other, sizeof g_other, "%s", ic.csv[1]);
        stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 1, act_replace_other);
        rc |= expect_int("later: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
        dsd_app_import_stop_for_test(NULL);
        rc |= expect_int("later: changed", g_plan.fired, 1);
        rc |= expect_int("later: theirs stays", file_is(ic.csv[1], "mine\n"), 1);
        rc |= expect_int("later: the group list is back", file_is(ic.csv[0], k_kept_group), 1);
        rc |= expect_int("later: and its sidecar", file_is(ic.side[0], k_kept_side), 1);
        rc |= expect_int("later: nothing to report", (int)left.count, 0);
        rc |= expect_int("later: nothing else", entries(dir), 4);
        install_case_remove(&ic);
    }
    dsd_app_import_without_links_for_test(0);
#if !DSD_PLATFORM_WIN_NATIVE
    /* A copy has the permissions of the file it was made of, not of one looked at before. */
    struct stat st;
    dsd_app_import_without_links_for_test(1);
    install_case_init(&ic, dir);
    rc |= expect_int("permissions: seeded", seed_both(&ic), 0);
    g_looked = ic.side[0]; /* the look that finds the file there; it is opened after that */
    g_after_look = restrict_file;
    dsd_app_import_fail_step_for_test(11);
    rc |= expect_int("permissions: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_fail_step_for_test(-1);
    rc |= expect_int("permissions: changed", g_looked == NULL, 1);
    rc |= expect_int("permissions: put back", stat(ic.side[0], &st) == 0 ? (int)(st.st_mode & 0777) : -1, 0400);
    dsd_app_import_without_links_for_test(0);
    install_case_remove(&ic);
#endif
    return rc;
}

/* A move that was reported as failed and cannot be told from one that was not: nothing is overwritten or thrown away,
   and the path is named. */
static int
test_a_move_that_cannot_be_told(const char* dir) {
    int rc = 0;
    static install_case ic;
    static dsd_app_import_left left;

    static const struct {
        const char* tag;
        int (*act)(const char*, const char*);
    } k_acts[] = {
        {"untold: edited", act_rename_then_edit},
        {"untold: not to be looked at", act_rename_unseen},
    };

    for (size_t i = 0; i < sizeof k_acts / sizeof k_acts[0]; i++) {
        for (int half = 0; half < 2; half++) { /* over the earlier list, and where nothing was */
            install_case_init(&ic, dir);
            rc |= expect_int(k_acts[i].tag, seed_import(&ic, 0, k_kept_group), 0);
            stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[half], 1, k_acts[i].act);
            rc |= expect_int(k_acts[i].tag, dsd_app_import_install(ic.files, 2U, &left), -1);
            dsd_app_import_stop_for_test(NULL);
            g_unseen = NULL;
            rc |= expect_int("untold: moved", g_plan.fired, 1);
            rc |= expect_int("untold: the file stays", exists(ic.csv[half]), 1);
            rc |= expect_int("untold: it is reported, and the list's sidecar", (int)left.count, half == 0 ? 2 : 1);
            rc |= expect_int("untold: it has no sidecar", exists(ic.side[half]), 0);
            rc |= expect_int("untold: as that, unless the kept one is certain", left.untold, half);
            rc |= expect_str("untold: by its path", left.path, ic.csv[half]);
            if (half == 0) {
                rc |= expect_int("untold: the kept one", file_is(left.kept, k_kept_group), 1);
                (void)remove(left.kept);
                rc |= expect_side_kept(dir, &ic);
            } else {
                rc |= expect_str("untold: nothing was kept", left.kept, "");
                rc |= expect_int("untold: the group list is back", file_is(ic.csv[0], k_kept_group), 1);
            }
            rc |= expect_int("untold: nothing else", entries(dir), half == 0 ? 1 : 3);
            install_case_remove(&ic);
        }
    }
    /* Someone else's file at a free name is just that: it stays, and there is nothing to report. */
    install_case_init(&ic, dir);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[1], 1, act_take_name);
    rc |= expect_int("taken: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_stop_for_test(NULL);
    rc |= expect_int("taken: theirs stays", file_is(ic.csv[1], "mine\n"), 1);
    rc |= expect_int("taken: nothing to report", (int)left.count, 0);
    rc |= expect_int("taken: nothing else", entries(dir), 1);
    install_case_remove(&ic);
    return rc;
}

/* What an undo puts back is the file that was kept, and what it takes for it is that file and no link to it. */
static int
test_undo_knows_the_kept_file(const char* dir) {
    int rc = 0;
    static install_case ic;
    static dsd_app_import_left left;
    static char error[4096];
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_without_links_for_test(copies);
        install_case_init(&ic, dir);
        rc |= expect_int("kept replaced: seeded", seed_import(&ic, 0, k_kept_group), 0);
        stop_at(DSD_APP_IMPORT_STOP_UNDO, ic.csv[0], 1, act_replace_second);
        dsd_app_import_fail_step_for_test(11);
        dsd_neo_log_capture_error(error, sizeof error);
        rc |= expect_int("kept replaced: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
        dsd_neo_log_capture_error(NULL, 0);
        dsd_app_import_fail_step_for_test(-1);
        rc |= expect_int("kept replaced: made", g_plan.fired, 1);
        rc |= expect_int("kept replaced: nothing is overwritten", file_is(ic.csv[0], k_new_group), 1);
        rc |= expect_int("kept replaced: theirs stays", file_is(left.kept, "mine\n"), 1);
        rc |= expect_int("kept replaced: reported", (int)left.count, 2);
        rc |= expect_int("kept replaced: as not to be told", left.untold, 1);
        rc |=
            expect_int("kept replaced: the log names both",
                       strstr(error, ic.csv[0]) != NULL && left.kept[0] != '\0' && strstr(error, left.kept) != NULL, 1);
        rc |= expect_int("kept replaced: the import's list keeps its own sidecar", exists(ic.side[0]), 1);
        (void)remove(left.kept);
        rc |= expect_side_kept(dir, &ic);
        rc |= expect_int("kept replaced: nothing else", entries(dir), 2);
        install_case_remove(&ic);
    }
    dsd_app_import_without_links_for_test(0);
    /* A copy that was written to since is no longer what the path held. */
    dsd_app_import_without_links_for_test(1);
    install_case_init(&ic, dir);
    rc |= expect_int("kept damaged: seeded", seed_import(&ic, 0, k_kept_group), 0);
    stop_at(DSD_APP_IMPORT_STOP_UNDO, ic.csv[0], 1, act_append_second);
    dsd_app_import_fail_step_for_test(11);
    rc |= expect_int("kept damaged: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    rc |= expect_int("kept damaged: made", g_plan.fired, 1);
    rc |= expect_int("kept damaged: nothing is overwritten", file_is(ic.csv[0], k_new_group), 1);
    rc |= expect_int("kept damaged: reported", (int)left.count == 2 && left.untold && exists(left.kept), 1);
    (void)remove(left.kept);
    rc |= expect_side_kept(dir, &ic);
    install_case_remove(&ic);
    dsd_app_import_without_links_for_test(0);

    /* A restore that happened, was reported as failed and cannot be looked at: no kept file is promised that is gone. */
    install_case_init(&ic, dir);
    rc |= expect_int("restore untold: seeded", seed_import(&ic, 0, k_kept_group), 0);
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 2, act_rename_unseen);
    dsd_app_import_fail_step_for_test(11);
    rc |= expect_int("restore untold: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    g_unseen = NULL;
    rc |= expect_int("restore untold: made", g_plan.fired, 1);
    rc |= expect_int("restore untold: reported", (int)left.count == 2 && left.untold, 1);
    rc |= expect_str("restore untold: the path", left.path, ic.csv[0]);
    rc |= expect_str("restore untold: nothing else to look at", left.kept, "");
    rc |= expect_int("restore untold: it was put back", file_is(ic.csv[0], k_kept_group), 1);
    rc |= expect_side_kept(dir, &ic);
    rc |= expect_int("restore untold: nothing else, no record of the import either", entries(dir), 1);
    install_case_remove(&ic);

    /* A name that a move freed is not cleaned up: someone else's file can be there by then. */
    install_case_init(&ic, dir);
    rc |= expect_int("freed name: seeded", seed_import(&ic, 0, k_kept_group), 0);
    g_next_at = DSD_APP_IMPORT_STOP_UNDO;
    g_next = ic.side[0];
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.csv[0], 2, act_rename_then_take);
    dsd_app_import_fail_step_for_test(11);
    rc |= expect_int("freed name: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
    dsd_app_import_fail_step_for_test(-1);
    rc |= expect_int("freed name: taken", g_plan.fired, 1);
    rc |= expect_int("freed name: nothing to report", (int)left.count, 0);
    rc |= expect_int("freed name: of a kept file", file_is(g_other, "mine\n"), 1);
    (void)remove(g_other);
    g_next_at = DSD_APP_IMPORT_STOP_RENAME;
    g_next = ic.csv[0];
    stop_at(DSD_APP_IMPORT_STOP_RENAME, ic.side[0], 1, act_rename_then_take);
    rc |= expect_int("freed name: installed", dsd_app_import_install(ic.files, 2U, &left), 0);
    rc |= expect_int("freed name: taken again", g_plan.fired, 1);
    rc |= expect_int("freed name: of a staged file", file_is(g_other, "mine\n"), 1);
    (void)remove(g_other);
    rc |= expect_int("freed name: nothing else", entries(dir), 4);
    install_case_remove(&ic);
#if !DSD_PLATFORM_WIN_NATIVE
    if (takes_hard_links(dir)) {
        struct stat st;
        install_case_init(&ic, dir);
        rc |= expect_int("not to be read: seeded", seed_import(&ic, 0, k_kept_group) | chmod(ic.csv[0], 0200), 0);
        dsd_app_import_stop_for_test(NULL);
        dsd_app_import_fail_step_for_test(11);
        rc |= expect_int("not to be read: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
        rc |= expect_int("not to be read: nothing to report", (int)left.count, 0);
        rc |= expect_int("not to be read: back", stat(ic.csv[0], &st) == 0 ? (int)(st.st_mode & 0777) : -1, 0200);
        rc |= expect_int("not to be read: nothing else", entries(dir), 2);
        install_case_remove(&ic);

        /* The same link before the move: the import is refused, and the file it leads to stays. */
        install_case_init(&ic, dir);
        rc |= expect_int("link before the move: seeded", seed_import(&ic, 0, k_kept_group), 0);
        stop_at(DSD_APP_IMPORT_STOP_KEPT, ic.csv[0], 1, act_link_to_second);
        rc |= expect_int("link before the move: refused", dsd_app_import_install(ic.files, 2U, &left), -1);
        rc |= expect_int("link before the move: made", g_plan.fired, 1);
        rc |= expect_int("link before the move: nothing was moved", g_plan.renames, 0);
        rc |= expect_int("link before the move: it leads to the kept file", read_bytes(left.kept, error, sizeof error),
                         (int)strlen(k_kept_group));
        (void)remove(left.kept);
        install_case_remove(&ic);

        install_case_init(&ic, dir);
        rc |= expect_int("link to the kept: seeded", seed_import(&ic, 0, k_kept_group), 0);
        stop_at(DSD_APP_IMPORT_STOP_UNDO, ic.csv[0], 1, act_link_to_second);
        dsd_app_import_fail_step_for_test(11);
        rc |= expect_int("link to the kept: failed", dsd_app_import_install(ic.files, 2U, &left), -1);
        dsd_app_import_fail_step_for_test(-1);
        rc |= expect_int("link to the kept: made", g_plan.fired, 1);
        rc |= expect_int("link to the kept: reported", (int)left.count, 2);
        rc |= expect_int("link to the kept: the kept file stays", file_is(left.kept, k_kept_group), 1);
        (void)remove(left.kept);
        rc |= expect_side_kept(dir, &ic);
        install_case_remove(&ic);
    }
#endif
    dsd_app_import_stop_for_test(NULL);
    return rc;
}

/* A CSV that will not go keeps its sidecar, and with it its row in the browser; one whose sidecar will not go says so. */
static int
test_remove_in_order(const char* dir) {
    int rc = 0;
    static install_case ic;
    static char error[4096];
    list_seen seen;
    install_case_init(&ic, dir);
    rc |= expect_int("order: seeded", seed_import(&ic, 0, k_kept_group), 0);
    stick(ic.csv[0], -1);
    dsd_neo_log_capture_error(error, sizeof error);
    rc |= expect_int("order: a CSV that will not go", (int)dsd_app_import_remove(ic.csv[0]), DSD_APP_IMPORT_KEPT);
    dsd_neo_log_capture_error(NULL, 0);
    rc |= expect_int("order: the log names it", strstr(error, ic.csv[0]) != NULL, 1);
    rc |= expect_int("order: it is as it was", file_is(ic.csv[0], k_kept_group), 1);
    rc |= expect_int("order: so is its sidecar", file_is(ic.side[0], k_kept_side), 1);
    DSD_MEMSET(&seen, 0, sizeof seen);
    rc |= expect_int("order: walked", dsd_app_imports_list(dir, record_visit, &seen), 0);
    rc |= expect_int("order: still listed", seen.visits, 1);

    stick(".rr", -1);
    dsd_neo_log_capture_error(error, sizeof error);
    rc |= expect_int("order: a sidecar that will not go", (int)dsd_app_import_remove(ic.csv[0]),
                     DSD_APP_IMPORT_SIDECAR_LEFT);
    dsd_neo_log_capture_error(NULL, 0);
    rc |= expect_int("order: the log names the sidecar", strstr(error, ic.side[0]) != NULL, 1);
    rc |= expect_int("order: the CSV went", exists(ic.csv[0]), 0);
    rc |= expect_int("order: a sidecar alone that will not go", (int)dsd_app_import_remove(ic.csv[0]),
                     DSD_APP_IMPORT_ORPHAN_LEFT);
    stick(NULL, 0);
    /* What was not there is not removed: another program may put its own file there by then. */
    g_absent = ic.csv[0];
    rc |= expect_int("order: a sidecar alone", (int)dsd_app_import_remove(ic.csv[0]), DSD_APP_IMPORT_ABSENT);
    rc |= expect_int("order: is taken too", entries(dir), 0);
    rc |= expect_int("order: and only that", g_absent_removed, 0);
    g_absent = NULL;

    rc |= expect_int("order: seeded again", seed_import(&ic, 0, k_kept_group), 0);
    g_remove_lies = 1;
    rc |= expect_int("order: a removal reported as failed", (int)dsd_app_import_remove(ic.csv[0]),
                     DSD_APP_IMPORT_REMOVED);
    g_remove_lies = 0;
    rc |= expect_int("order: nothing left", entries(dir), 0);
    return rc;
}

/* A sidecar that cannot be written whole, and whose temp file cannot be removed: its name is kept, and whoever cleans up
   removes it or says where it is. */
static int
test_staged_sidecar_that_will_not_go(const char* dir) {
    int rc = 0;
    static install_case ic;
    static char error[4096];
    static char tmp[DSD_TEST_PATH_MAX + 32];
    install_case_init(&ic, dir);
    g_fsync_fails = 1;
    stick(".rr.tmp.", -1);
    rc |= expect_int("staged: failed", dsd_rr_provenance_stage(ic.csv[0], &ic.prov[0], tmp, sizeof tmp), -1);
    rc |= expect_int("staged: its name is kept", strncmp(tmp, ic.side[0], strlen(ic.side[0])), 0);
    rc |= expect_int("staged: it is there", exists(tmp), 1);
    (void)remove(tmp);
    g_fsync_fails = 1;
    stick(NULL, 0);
    rc |= expect_int("staged: failed, removed", dsd_rr_provenance_stage(ic.csv[0], &ic.prov[0], tmp, sizeof tmp), -1);
    rc |= expect_str("staged: no name", tmp, "");
    rc |= expect_int("staged: nothing left", entries(dir), 0);

    /* An import's clean-up tries again: the list's own sync is the first, its sidecar's the second. */
    g_fsync_fails = 2;
    stick(".rr.tmp.", 1);
    rc |= expect_int("staged: the import failed", dsd_app_import_install(ic.files, 2U, NULL), -1);
    rc |= expect_int("staged: the clean-up removed it", entries(dir), 0);
    g_fsync_fails = 2;
    stick(".rr.tmp.", -1);
    dsd_neo_log_capture_error(error, sizeof error);
    rc |= expect_int("staged: the import failed again", dsd_app_import_install(ic.files, 2U, NULL), -1);
    dsd_neo_log_capture_error(NULL, 0);
    stick(NULL, 0);
    rc |= expect_int("staged: it is left", entries(dir), 1);
    const char* named = strstr(error, ic.side[0]);
    rc |= expect_int("staged: the log names it", named != NULL, 1);
    if (named != NULL) {
        DSD_SNPRINTF(tmp, sizeof tmp, "%.*s", (int)(strlen(ic.side[0]) + strlen(".tmp.XXXXXX")), named);
        rc |= expect_int("staged: by its name", remove(tmp), 0);
    }

    g_fsync_fails = 1;
    stick(".rr.tmp.", -1);
    dsd_neo_log_capture_error(error, sizeof error);
    rc |= expect_int("staged: a sidecar written alone", dsd_app_import_provenance_write(ic.csv[0], &ic.prov[0]), -1);
    dsd_neo_log_capture_error(NULL, 0);
    stick(NULL, 0);
    named = strstr(error, ic.side[0]);
    rc |= expect_int("staged: the log names that one", named != NULL, 1);
    if (named != NULL) {
        DSD_SNPRINTF(tmp, sizeof tmp, "%.*s", (int)(strlen(ic.side[0]) + strlen(".tmp.XXXXXX")), named);
        rc |= expect_int("staged: by its name too", remove(tmp), 0);
    }
    rc |= expect_int("staged: nothing left at the end", entries(dir), 0);
    return rc;
}

/* A path as long as an import could take before still installs: the staged names are longer than the final ones. */
static int
test_install_long_path(const char* dir) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)dir; /* a path this long needs folders deeper than the test's clean-up handles there */
    return 0;
#else
    enum {
        BY_IMPORT = 1012, /* with ".tmp.XXXXXX" and its end, all of DSD_APP_IMPORT_PATH_MAX */
        BY_HOST = PATH_MAX
            - 15, /* with ".rr.tmp.XXXXXX" and its end, all a path may be here (1024 on macOS and the BSDs) */
        LONGEST = BY_IMPORT < BY_HOST ? BY_IMPORT : BY_HOST
    };

    int rc = 0;
    static char deep[8][DSD_APP_IMPORT_PATH_MAX];
    static char csv[DSD_APP_IMPORT_PATH_MAX];
    static char side[DSD_APP_IMPORT_PATH_MAX + 4];
    int made = 0;
    DSD_SNPRINTF(csv, sizeof csv, "%s", dir);
    while (strlen(csv) + 220U < LONGEST && made < 8) {
        const size_t n = strlen(csv);
        DSD_SNPRINTF(csv + n, sizeof csv - n, "/%0200d", made);
        DSD_SNPRINTF(deep[made], sizeof deep[made], "%s", csv);
        rc |= expect_int("long: folder made", dsd_mkdir(deep[made], 0700), 0);
        made++;
    }
    const size_t n = strlen(csv);
    DSD_SNPRINTF(csv + n, sizeof csv - n, "/%0*d group.csv", (int)(LONGEST - n - 1U - strlen(" group.csv")), 0);
    rc |= expect_int("long: the path's length", (int)strlen(csv), LONGEST);
    DSD_SNPRINTF(side, sizeof side, "%s.rr", csv);
    dsd_rr_provenance prov;
    fill_prov(&prov, "group", 6673, "11");
    const dsd_app_import_file file = {csv, k_new_group, sizeof k_new_group - 1U, &prov, NULL};
    rc |= expect_int("long: installed", dsd_app_import_install(&file, 1U, NULL), 0);
    rc |= expect_int("long: the bytes", file_is(csv, k_new_group), 1);
    rc |= expect_int("long: the sidecar", exists(side), 1);
    /* What installs can be listed and refreshed. */
    dsd_rr_provenance back;
    dsd_app_import_identity seen;
    rc |= expect_int("long: the sidecar read", dsd_app_import_provenance_read(csv, &back), 0);
    rc |= expect_int("long: identity", dsd_app_import_identity_read(csv, &seen), 0);
    rc |= expect_int("long: refreshed",
                     dsd_app_import_replace_checked(csv, k_new_group, sizeof k_new_group - 1U, 0, &seen), 0);
    /* One byte more could not be refreshed later, or not be staged: refused whole. */
    static char longer[DSD_APP_IMPORT_PATH_MAX + 4];
    DSD_SNPRINTF(longer, sizeof longer, "%s0", csv);
    const dsd_app_import_file past = {longer, k_new_group, sizeof k_new_group - 1U, &prov, NULL};
    rc |= expect_int("long: a path past that is refused", dsd_app_import_install(&past, 1U, NULL), -1);
    rc |= expect_int("long: and not written", exists(longer), 0);
    (void)remove(csv);
    (void)remove(side);
    while (made-- > 0) {
        rc |= expect_int("long: folder left empty", dsd_test_rmdir(deep[made]), 0);
    }
    return rc;
#endif
}

/* A RadioReference refresh racing the decoder's save of the same group list. */
typedef struct {
    char path[DSD_TEST_PATH_MAX];
    const char* text;
    const dsd_app_import_identity* expected;
    atomic_int started;
    atomic_int done;
    int created; /* written by the hook on the saving thread, read after the save returns */
    int blocked; /* likewise: the refresh was blocked on the lock, unfinished, at the decoder's checked point */
    int rc;
    dsd_thread_t thread;
} refresh_race;

/* The race the managed-file hook drives (the hook takes no context pointer). */
static refresh_race s_refresh_race;

static DSD_THREAD_RETURN_TYPE
refresh_race_run(void* arg) {
    refresh_race* race = (refresh_race*)arg;
    race->rc = dsd_app_import_replace_checked(race->path, race->text, strlen(race->text), 0, race->expected);
    atomic_store(&race->done, 1);
    DSD_THREAD_RETURN;
}

/* At the decoder's "file checked, about to replace" point (inside the managed-file lock): start the refresh, and wait,
   ten seconds at most (a loaded host can leave a new thread unscheduled for a while), until it is blocked on the lock,
   or has finished because nothing held it back. Whether it was blocked is read here, while the decoder still holds the
   lock: once the save unlocks, the refresh may finish at any moment. */
static void
refresh_race_at_checked(dsd_managed_file_step step) {
    refresh_race* race = &s_refresh_race;
    if (step != DSD_MANAGED_FILE_STEP_CHECKED || atomic_load(&race->started)) {
        return;
    }
    atomic_store(&race->started, 1);
    if (dsd_thread_create(&race->thread, refresh_race_run, race) != 0) {
        return;
    }
    race->created = 1;
    for (int i = 0; i < 10000 && dsd_managed_file_test_waiters() < 1 && !atomic_load(&race->done); i++) {
        dsd_sleep_ms(1);
    }
    race->blocked = dsd_managed_file_test_waiters() >= 1 && !atomic_load(&race->done);
}

/* Discussion #748 follow-up R4: the terminal RadioReference refresh replaces a stored group list under the
   managed-file lock, so it cannot land between the decoder's check of the file and its rewrite ("decoder checks A,
   refresh installs B, decoder writes over B"). Driven deterministically: the refresh starts at the decoder's checked
   point and must wait for the rewrite; it then lands on top, and the decoder's next save sees the change and refuses
   until the list is reloaded. The checks run after the refresh has finished: the refresh may take the lock the moment
   the save releases it, before the saving thread runs again, so "still waiting" is only true inside the save.
   With @p compares the refresh began from the file as it was before the save: it compares only once it has the lock, so
   it finds the decoder's edit and leaves it. */
static int
test_refresh_waits_for_decoder_rewrite(const char* dir, int compares) {
    char path[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(path, sizeof path, dir, "Race group.csv");
    static const char k_before[] = "id,mode,name\n100,A,Dispatch\n";
    static const char k_refresh[] = "id,mode,name\n100,A,Dispatch\n200,A,Fire\n";
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    int rc = (opts && st && write_file(path, k_before) == 0) ? 0 : 1;
    if (rc != 0) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_int("race: load", dsd_tg_policy_reload_group_file(opts, st), 0);
    rc |= expect_int("race: lockout", dsd_tg_policy_set_mode(st, 100, 100, "B"), 0);

    refresh_race* race = &s_refresh_race;
    DSD_MEMSET(race, 0, sizeof *race);
    DSD_SNPRINTF(race->path, sizeof race->path, "%s", path);
    race->text = k_refresh;
    race->rc = -1;
    dsd_app_import_identity seen;
    rc |= expect_int("race: identity before the save", dsd_app_import_identity_read(path, &seen), 0);
    race->expected = compares ? &seen : NULL;
    dsd_managed_file_test_set_hook(refresh_race_at_checked);
    rc |= expect_int("race: decoder save", dsd_tg_policy_write_group_file(opts, st), 0);
    dsd_managed_file_test_set_hook(NULL);
    if (race->created) {
        (void)dsd_thread_join(race->thread);
    }
    rc |= expect_int("race: refresh started at the checked point", atomic_load(&race->started), 1);
    rc |= expect_int("race: refresh waited for the save", race->blocked, 1);
    if (compares) {
        rc |= expect_int("race: refresh finds the save", race->rc, -3);
        rc |= expect_int("race: the save is on disk", !file_is(path, k_refresh) && !file_is(path, k_before), 1);
        rc |= expect_int("race: the next save goes on", dsd_tg_policy_write_group_file(opts, st), 0);
    } else {
        rc |= expect_int("race: refresh written", race->rc, 0);
        rc |= expect_int("race: the refresh is on disk", file_is(path, k_refresh), 1);
        rc |= expect_int("race: the next save refuses the unreloaded refresh", dsd_tg_policy_write_group_file(opts, st),
                         2);
        rc |= expect_int("race: the refresh stays", file_is(path, k_refresh), 1);
    }
    dsd_state_ext_free_all(st);
    free(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* A call that has to wait while someone holds the managed-file lock. */
typedef struct {
    int (*run)(void);
    atomic_int done;
    int rc;
} locked_out;

static DSD_THREAD_RETURN_TYPE
locked_out_run(void* arg) {
    locked_out* call = (locked_out*)arg;
    call->rc = call->run();
    atomic_store(&call->done, 1);
    DSD_THREAD_RETURN;
}

/* Whether @p run waits for the managed-file lock (ten seconds at most are given to it to get there); @p meanwhile is
   done before it gets it. Its answer in @p answer. */
static int
waits_for_the_lock(int (*run)(void), int (*meanwhile)(void), int* answer) {
    static locked_out call;
    dsd_thread_t thread;
    call.run = run;
    call.rc = -99;
    atomic_store(&call.done, 0);
    dsd_managed_file_lock();
    const int created = dsd_thread_create(&thread, locked_out_run, &call) == 0;
    const uint64_t until_ms = dsd_realtime_mono_ms() + 10000U;
    while (created && dsd_realtime_mono_ms() < until_ms && dsd_managed_file_test_waiters() < 1
           && !atomic_load(&call.done)) {
        dsd_sleep_ms(1);
    }
    const int waited = created && dsd_managed_file_test_waiters() >= 1 && !atomic_load(&call.done);
    const int did = meanwhile == NULL || meanwhile() == 0;
    dsd_managed_file_unlock();
    if (created) {
        (void)dsd_thread_join(thread);
    }
    *answer = call.rc;
    return waited && did;
}

static install_case g_locked_ic;

static int
run_half_usable(void) {
    static dsd_rr_provenance prov;
    static dsd_app_import_marks marks;
    return dsd_app_import_half_usable(g_locked_ic.csv[0], "group", 6673, "11", DSD_RR_PROTO_P25, &prov, &marks);
}

/* A stored half is read between the decoder's saves of it, never during one. And what makes one unusable. */
static int
test_half_usable(const char* dir) {
    int rc = 0;
    int answer = 0;
    install_case_init(&g_locked_ic, dir);
    rc |= expect_int("half: none there", run_half_usable(), 0);
    rc |= expect_int("half: seeded", seed_import(&g_locked_ic, 0, k_kept_group), 0);
    rc |= expect_int("half: waits for the lock", waits_for_the_lock(run_half_usable, NULL, &answer), 1);
    rc |= expect_int("half: usable", answer, 1);
    rc |=
        expect_int("half: protocol with no frequency",
                   write_file(g_locked_ic.side[0], "kind = group\nsid = 6673\nsite_ids = 11\nprotocol = nxdn48\n"), 0);
    rc |= expect_int("half: of another protocol", run_half_usable(), -1);
    rc |= expect_int("half: another site", write_file(g_locked_ic.side[0], "kind = group\nsid = 6673\nsite_ids = 12\n"),
                     0);
    rc |= expect_int("half: is another import's", run_half_usable(), -1);
    (void)remove(g_locked_ic.side[0]);
    rc |= expect_int("half: with no sidecar", run_half_usable(), -1);
    install_case_remove(&g_locked_ic);
    return rc;
}

/* The import of @p ic as a list shows it, to be deleted. */
static void
fill_delete(const install_case* ic, dsd_app_import_delete_payload* import) {
    DSD_MEMSET(import, 0, sizeof *import);
    DSD_SNPRINTF(import->name, sizeof import->name, "%s", "Sys");
    dsd_app_import_delete_half* const halves[2] = {&import->group, &import->chan};
    for (int i = 0; i < 2; i++) {
        DSD_SNPRINTF(halves[i]->path, sizeof halves[i]->path, "%s", ic->csv[i]);
        (void)dsd_path_file_mark(ic->csv[i], &halves[i]->seen.csv);
        (void)dsd_path_file_mark(ic->side[i], &halves[i]->seen.sidecar);
    }
}

static dsd_app_import_delete_payload g_delete;
static char g_delete_text[DSD_APP_IMPORT_DELETE_TEXT_MAX];

static int
run_delete(void) {
    return dsd_app_import_delete(&g_delete, g_delete_text, sizeof g_delete_text);
}

static int
import_again(void) {
    return act_replace(g_locked_ic.csv[1], "");
}

/* A deletion takes the four files that were listed. When one of them is not that any more, or cannot be told, all stay.
   */
static int
test_delete(const char* dir) {
    int rc = 0;
    int answer = 0;
    install_case_init(&g_locked_ic, dir);
    install_case* const ic = &g_locked_ic;

    static const struct {
        const char* tag;
        int stuck[2]; /* what will not go of the list and of the map: 1 the CSV, 2 its sidecar */
        const char* text;
        int left;
    } k_stuck[] = {
        {"delete: both", {0, 0}, "Deleted Sys (2 files).", 0},
        {"delete: the list stays", {1, 0}, "Deleted Sys (1 file); still there: group.csv.", 2},
        {"delete: the map stays", {0, 1}, "Deleted Sys (1 file); still there: chan.csv.", 2},
        {"delete: a sidecar stays", {0, 2}, "Deleted Sys (2 files); still there: chan.csv.rr.", 1},
        {"delete: all stay", {1, 1}, "Could not delete Sys; still there: group.csv, chan.csv.", 4},
        {"delete: both sidecars", {2, 2}, "Deleted Sys (2 files); still there: group.csv.rr, chan.csv.rr.", 2},
        {"delete: one of each", {1, 2}, "Deleted Sys (1 file); still there: group.csv, chan.csv.rr.", 3},
    };

    for (size_t i = 0; i < sizeof k_stuck / sizeof k_stuck[0]; i++) {
        rc |= expect_int(k_stuck[i].tag, seed_both(ic), 0);
        fill_delete(ic, &g_delete);
        for (int half = 0; half < 2; half++) {
            const int what = k_stuck[i].stuck[half];
            g_stuck_paths[half] = what == 1 ? ic->csv[half] : (what == 2 ? ic->side[half] : NULL);
        }
        rc |= expect_int(k_stuck[i].tag, run_delete(), k_stuck[i].left == 0 ? 0 : -1);
        g_stuck_paths[0] = NULL;
        g_stuck_paths[1] = NULL;
        rc |= expect_str(k_stuck[i].tag, g_delete_text, k_stuck[i].text);
        rc |= expect_int(k_stuck[i].tag, entries(dir), k_stuck[i].left);
        empty_folder(dir);
    }

    static const struct {
        const char* tag;
        int (*act)(const char*, const char*);
    } k_acts[] = {
        {"delete: replaced", act_replace},
        {"delete: a folder by now", act_make_folder},
#if !DSD_PLATFORM_WIN_NATIVE
        {"delete: a link by now", act_make_link},
#endif
        {"delete: not to be looked at", act_hide},
    };

    for (size_t i = 0; i < sizeof k_acts / sizeof k_acts[0]; i++) {
        for (int which = 0; which < 4; which++) {
            const char* const path = which < 2 ? ic->csv[which] : ic->side[which - 2];
            rc |= expect_int(k_acts[i].tag, seed_both(ic), 0);
            fill_delete(ic, &g_delete);
            rc |= expect_int(k_acts[i].tag, k_acts[i].act(path, ""), 0);
            rc |= expect_int(k_acts[i].tag, run_delete(), -1);
            g_unseen = NULL;
            rc |= expect_str(k_acts[i].tag, g_delete_text, "Sys changed since it was listed, so nothing was deleted.");
            for (int half = 0; half < 2; half++) {
                rc |= expect_int(k_acts[i].tag, dsd_path_exists_nofollow(ic->csv[half]), 1);
                rc |= expect_int(k_acts[i].tag, dsd_path_exists_nofollow(ic->side[half]), 1);
            }
            (void)dsd_test_rmdir(path);
            (void)remove(path);
            empty_folder(dir);
        }
    }

    /* What went by another hand is no reason to keep the rest. */
    rc |= expect_int("delete: seeded", seed_both(ic), 0);
    fill_delete(ic, &g_delete);
    rc |= expect_int("delete: the map went", remove(ic->csv[1]), 0);
    rc |= expect_int("delete: the rest goes", run_delete(), 0);
    rc |= expect_str("delete: and is counted", g_delete_text, "Deleted Sys (1 file).");
    rc |= expect_int("delete: with the map's sidecar", entries(dir), 0);

    /* An import that is being put in place goes first, and what it put there stays. */
    rc |= expect_int("delete: seeded again", seed_both(ic), 0);
    fill_delete(ic, &g_delete);
    rc |= expect_int("delete: waits for an import", waits_for_the_lock(run_delete, import_again, &answer), 1);
    rc |= expect_int("delete: and sees it", answer, -1);
    rc |= expect_int("delete: which stays", file_is(ic->csv[1], "mine\n") && entries(dir) == 4, 1);
    empty_folder(dir);
    return rc;
}

/* The numbers of a name that are taken, by either half, from one walk. */
static int
test_numbers_taken(const char* dir) {
    /* No import writes "(1)": that is somebody else's file, and the bare name is free. */
    int bare = -1;
    unsigned char only[3];
    char foreign[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(foreign, sizeof foreign, dir, "Net - 2 (1) group.csv");
    if (write_file(foreign, "x") == 0) {
        bare = dsd_app_import_numbers_taken(dir, "Net - 2", only, sizeof only);
    }
    empty_folder(dir);
    static const char* const k_names[] = {"Net - 2 group.csv",      "Net - 2 (3) chan.csv",  "Net - 2 (12) group.csv",
                                          "Net - 2 (13) group.csv", "Net - 2 (x) chan.csv",  "Net - 2 (4) group.csv.rr",
                                          "Net - 22 (5) group.csv", "Net - 2 (6) other.csv", "Net - 2 (07) group.csv",
                                          "Net - 2 (+8) group.csv", "Net - 2 ( 9) chan.csv"};
    int rc = expect_int("numbers: a one", bare, 0);
    unsigned char taken[13];
    char path[DSD_TEST_PATH_MAX];
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        (void)dsd_test_path_join(path, sizeof path, dir, k_names[i]);
        rc |= expect_int("numbers: made", write_file(path, "x"), 0);
    }
    rc |= expect_int("numbers: files", dsd_app_import_numbers_taken(dir, "Net - 2", taken, sizeof taken), 3);
    for (int n = 0; n < 13; n++) {
        rc |= expect_int("numbers: taken", taken[n], n == 1 || n == 3 || n == 12);
    }
    empty_folder(dir);
    (void)dsd_test_path_join(path, sizeof path, dir, "not-yet");
    rc |= expect_int("numbers: no folder", dsd_app_import_numbers_taken(path, "Net - 2", taken, sizeof taken), 0);
    rc |= expect_int("numbers: none taken", taken[1] | taken[3], 0);
    return rc;
}

/* The sidecar reads back what was written; a path is spoken for unless it is free or holds this very import. */
static int
test_provenance_and_conflicts(const char* dir) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(path, sizeof path, dir, "Iowa - Ames group.csv");
    rc |= expect_int("conflict: a free path", dsd_app_import_path_conflicts(path, 7, "1,2"), 0);
    rc |= expect_int("conflict: CSV written", write_file(path, "1,A,One,T\n"), 0);
    rc |= expect_int("conflict: a hand-made file", dsd_app_import_path_conflicts(path, 7, "1,2"), 1);

    dsd_rr_provenance prov;
    fill_prov(&prov, "group", 7, "1,2");
    rc |= expect_int("provenance: written", dsd_app_import_provenance_write(path, &prov), 0);
    dsd_rr_provenance back;
    DSD_MEMSET(&back, 0, sizeof back);
    rc |= expect_int("provenance: read", dsd_app_import_provenance_read(path, &back), 0);
    rc |= expect_int("provenance: sid", back.sid, 7);
    rc |= expect_str("provenance: kind", back.kind, "group");
    rc |= expect_str("provenance: sites", back.site_ids, "1,2");
    rc |= expect_int("provenance: no path", dsd_app_import_provenance_read(NULL, &back), -1);
    rc |= expect_int("provenance: no out", dsd_app_import_provenance_read(path, NULL), -1);
    rc |= expect_int("provenance: nothing to write", dsd_app_import_provenance_write(path, NULL), -1);

    rc |= expect_int("conflict: this same import", dsd_app_import_path_conflicts(path, 7, "1,2"), 0);
    rc |= expect_int("conflict: another system", dsd_app_import_path_conflicts(path, 8, "1,2"), 1);
    rc |= expect_int("conflict: other sites of this system", dsd_app_import_path_conflicts(path, 7, "3"), 1);
    /* A list holding a site with no id (0) is the same for any id-less repeater in that place: no proof that the
       stored file is this import, so it is a conflict even when the lists match. */
    fill_prov(&prov, "chan", 7, "1,0");
    rc |= expect_int("conflict: an id-less list recorded", dsd_app_import_provenance_write(path, &prov), 0);
    rc |= expect_int("conflict: an id-less list proves nothing", dsd_app_import_path_conflicts(path, 7, "1,0"), 1);
    rc |= expect_int("delete the import", dsd_app_import_remove(path), 1);
    return rc;
}

/* The imports directory is made where the config lives, and then lists as an empty directory. */
static int
test_dir_create(const char* dir) {
    int rc = 0;
    const char* imports = dsd_user_imports_dir();
    char want_prefix[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(want_prefix, sizeof want_prefix, dir, "dsd-neo");
    rc |= expect_int("dir: resolves under the scratch config",
                     imports != NULL && strncmp(imports, want_prefix, strlen(want_prefix)) == 0, 1);
    char path[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path, sizeof path, "%s", imports ? imports : "");
    list_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    rc |= expect_int("dir: missing before", dsd_app_imports_list(path, record_visit, &seen), 1);
    rc |= expect_int("dir: created", dsd_app_imports_dir_create(), 0);
    rc |= expect_int("dir: lists once made", dsd_app_imports_list(path, record_visit, &seen), 0);
    rc |= expect_int("dir: empty", seen.visits, 0);
    rc |= expect_int("dir: created twice", dsd_app_imports_dir_create(), 0);
    (void)dsd_test_rmdir(path);
    (void)dsd_test_rmdir(want_prefix);
    return rc;
}

int
main(void) {
    char dir[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_import_files") == NULL) {
        DSD_FPRINTF(stderr, "scratch dir not created\n");
        return 1;
    }
    /* The config, and so the imports directory, under the scratch directory: set before anything resolves it. */
    (void)dsd_test_setenv("XDG_CONFIG_HOME", dir, 1);
    (void)dsd_test_setenv("APPDATA", dir, 1);

    int rc = 0;
    rc |= test_list(dir);
    rc |= test_remove(dir);
    rc |= test_remove_non_ascii(dir);
    rc |= test_replace(dir);
    rc |= test_replace_refuses_a_changed_file(dir);
    rc |= test_install(dir);
    rc |= test_install_failure_keeps_what_was_there(dir);
    rc |= test_undo_touches_only_what_was_installed(dir);
    rc |= test_a_file_changed_while_kept(dir);
    rc |= test_identity_is_of_the_file_at_the_path(dir);
    rc |= test_rename_reported_as_failed(dir);
    rc |= test_a_later_file_changed_during_the_moves(dir);
    rc |= test_a_csv_is_never_without_its_record(dir);
    rc |= test_a_file_that_comes_during_the_moves_gets_no_record(dir);
    rc |= test_install_beside_a_file_that_stays(dir);
    rc |= test_half_usable(dir);
    rc |= test_delete(dir);
    rc |= test_numbers_taken(dir);
    rc |= test_what_a_failed_install_leaves_has_its_own_record(dir);
    rc |= test_a_move_that_cannot_be_told(dir);
    rc |= test_undo_knows_the_kept_file(dir);
    rc |= test_remove_in_order(dir);
    rc |= test_staged_sidecar_that_will_not_go(dir);
    rc |= test_install_long_path(dir);
    rc |= test_refresh_waits_for_decoder_rewrite(dir, 0);
    rc |= test_refresh_waits_for_decoder_rewrite(dir, 1);
    rc |= test_provenance_and_conflicts(dir);
    rc |= test_dir_create(dir);
    /* Removing the directory fails when anything (a stray temp file included) is left in it. */
    rc |= expect_int("scratch dir left empty", dsd_test_rmdir(dir), 0);
    if (rc != 0) {
        return 1;
    }
    printf("APP_CONTROL_IMPORT_FILES: OK\n");
    return 0;
}
