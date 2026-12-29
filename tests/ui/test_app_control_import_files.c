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
#include <dsd-neo/runtime/radioreference_import.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "managed_file_test_support.h"
#include "test_env.h"
#include "test_support.h"
#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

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
    int stop_after;
    char names[4][64];
    char kinds[4][16];
    char paths[4][DSD_TEST_PATH_MAX];
} list_seen;

static int
record_visit(const char* path, const char* name, const dsd_rr_provenance* prov, void* user) {
    list_seen* seen = (list_seen*)user;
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
    rc |= expect_int("install: fresh", dsd_app_import_install(ic.files, 2U), 0);
    rc |= expect_int("install: group bytes", file_is(ic.csv[0], k_new_group), 1);
    rc |= expect_int("install: chan bytes", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: nothing else in the folder", entries(dir), 4);

    static const char k_again[] = "DEC,Mode,Name,Tag\n1451,A,Fire Tac,Fire\n";
    ic.files[0].text = k_again;
    ic.files[0].len = strlen(k_again);
    DSD_SNPRINTF(ic.prov[0].system_name, sizeof ic.prov[0].system_name, "%s", "SARA renamed");
    rc |= expect_int("install: over an earlier import", dsd_app_import_install(ic.files, 1U), 0);
    rc |= expect_int("install: the new bytes", file_is(ic.csv[0], k_again), 1);
    dsd_rr_provenance back;
    DSD_MEMSET(&back, 0, sizeof back);
    rc |= expect_int("install: sidecar read", dsd_app_import_provenance_read(ic.csv[0], &back), 0);
    rc |= expect_str("install: the new sidecar", back.system_name, "SARA renamed");
    rc |= expect_int("install: the other file untouched", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: no copy left", entries(dir), 4);

    rc |= expect_int("install: no files", dsd_app_import_install(NULL, 1U), -1);
    rc |= expect_int("install: none asked", dsd_app_import_install(ic.files, 0U), -1);
    rc |= expect_int("install: too many", dsd_app_import_install(ic.files, DSD_APP_IMPORT_INSTALL_MAX + 1U), -1);
    ic.files[1].prov = NULL;
    rc |= expect_int("install: a file with no sidecar", dsd_app_import_install(ic.files, 2U), -1);
    ic.files[1].prov = &ic.prov[1];
    ic.files[1].path = ic.csv[0];
    rc |= expect_int("install: one path twice", dsd_app_import_install(ic.files, 2U), -1);
    ic.files[1].path = ic.csv[1];
    ic.files[1].text = NULL;
    rc |= expect_int("install: a file with no text", dsd_app_import_install(ic.files, 2U), -1);
    rc |= expect_int("install: the map not emptied", file_is(ic.csv[1], k_new_chan), 1);
    rc |= expect_int("install: refused whole", file_is(ic.csv[0], k_again), 1);
    install_case_remove(&ic);

    /* A file someone put there since the caller chose the name, or another import's, is not this import's to replace. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a hand-made file: made", write_file(ic.csv[1], "1,771000000\n"), 0);
    rc |= expect_int("install over a hand-made file: refused", dsd_app_import_install(ic.files, 2U), -1);
    rc |= expect_int("install over a hand-made file: untouched", file_is(ic.csv[1], "1,771000000\n"), 1);
    rc |= expect_int("install over a hand-made file: nothing else", entries(dir), 1);
    dsd_rr_provenance other;
    fill_prov(&other, "chan", 7, "3");
    rc |= expect_int("install over another import: made", dsd_app_import_provenance_write(ic.csv[1], &other), 0);
    rc |= expect_int("install over another import: refused", dsd_app_import_install(ic.files, 2U), -1);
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
            rc |= expect_int(tag, dsd_app_import_install(ic.files, 2U), -1);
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
        rc |= expect_int("install put back: failed", dsd_app_import_install(ic.files, 2U), -1);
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
        rc |= expect_int("install put back: installed", dsd_app_import_install(ic.files, 2U), 0);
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
    rc |= expect_int("install over a read-only file: refused", dsd_app_import_install(ic.files, 2U), -1);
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
    rc |= expect_int("install beside a .bak: installed", dsd_app_import_install(ic.files, 2U), 0);
    rc |= expect_int("install beside a .bak: untouched", file_is(taken, "mine\n"), 1);
    (void)remove(taken);
    if (links) {
        for (int i = 1; i <= 99; i++) {
            DSD_SNPRINTF(taken, sizeof taken, "%s.bak.%d", ic.csv[0], i);
            rc |= write_file(taken, "mine\n") != 0;
        }
        ic.files[0].text = k_new_chan; /* anything but what is there */
        ic.files[0].len = strlen(k_new_chan);
        rc |= expect_int("install with no name left: refused", dsd_app_import_install(ic.files, 1U), -1);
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
    rc |= expect_int("install over a folder: refused", dsd_app_import_install(ic.files, 2U), -1);
    rc |= expect_int("install over a folder: the list stays", file_is(ic.csv[0], k_old_group), 1);
    rc |= expect_int("install over a folder: no channel map", exists(ic.csv[1]), 0);
    (void)dsd_test_rmdir(ic.side[1]);
    rc |= expect_int("install over a folder: nothing else", entries(dir), 2);
    install_case_remove(&ic);

#if !DSD_PLATFORM_WIN_NATIVE
    /* A link that names nothing is not a free path: it could not be put back, so nothing is moved over it. */
    install_case_init(&ic, dir);
    rc |= expect_int("install over a dangling link: made", symlink("nowhere", ic.csv[1]), 0);
    rc |= expect_int("install over a dangling link: refused", dsd_app_import_install(ic.files, 2U), -1);
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    rc |= expect_int("install over a dangling link: still there", dsd_path_type_nofollow(ic.csv[1], &type), 1);
    rc |= expect_int("install over a dangling link: still a link", type == DSD_PATH_TYPE_LINK, 1);
    rc |= expect_int("install over a dangling link: no file left", entries(dir), 0); /* the walk passes links over */
    install_case_remove(&ic);
#endif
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
    const dsd_app_import_file file = {csv, k_new_group, sizeof k_new_group - 1U, &prov};
    rc |= expect_int("long: installed", dsd_app_import_install(&file, 1U), 0);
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
    const dsd_app_import_file past = {longer, k_new_group, sizeof k_new_group - 1U, &prov};
    rc |= expect_int("long: a path past that is refused", dsd_app_import_install(&past, 1U), -1);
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
