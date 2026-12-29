// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define IMPORT_PATH_SEP '\\'
#else
#define IMPORT_PATH_SEP '/'
#endif

typedef struct {
    const char* dir;
    dsd_app_import_visit_fn visit;
    void* user;
    char path[DSD_APP_IMPORT_PATH_MAX]; /* the entry's path, one buffer for the whole walk */
    dsd_rr_provenance prov;             /* its sidecar, likewise */
} import_list_ctx;

/* dsd_dir_list() callback: every ".csv" with a readable sidecar goes to the visitor. */
static int
import_list_entry(const char* name, void* user) {
    import_list_ctx* ctx = (import_list_ctx*)user;
    const size_t len = (name != NULL) ? strlen(name) : 0U;
    if (len < 5U || strcmp(name + (len - 4U), ".csv") != 0) {
        return 0;
    }
    const int n = DSD_SNPRINTF(ctx->path, sizeof ctx->path, "%s%c%s", ctx->dir, IMPORT_PATH_SEP, name);
    if (n <= 0 || (size_t)n >= sizeof ctx->path) {
        return 0; /* a truncated path would name a different file */
    }
    DSD_MEMSET(&ctx->prov, 0, sizeof ctx->prov);
    if (dsd_rr_provenance_read(ctx->path, &ctx->prov) != 0) {
        return 0; /* no sidecar: not a managed import */
    }
    return ctx->visit(ctx->path, name, &ctx->prov, ctx->user);
}

int
dsd_app_imports_list(const char* dir, dsd_app_import_visit_fn visit, void* user) {
    if (dir == NULL || dir[0] == '\0' || visit == NULL) {
        return -1;
    }
    import_list_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof ctx);
    ctx.dir = dir;
    ctx.visit = visit;
    ctx.user = user;
    if (dsd_dir_list(dir, import_list_entry, &ctx) == 0) {
        return 0;
    }
    /* An imports directory that does not exist yet is the first-run state, not a fault: dsd_user_imports_dir() only
       resolves a path, and nothing creates it until the first import completes. A directory that IS there and still
       could not be walked is a real fault. */
    dsd_stat_t st;
    return (dsd_stat_path(dir, &st) != 0) ? 1 : -1;
}

int
dsd_app_imports_dir_create(void) {
    return dsd_user_imports_dir_create() == 0 ? 0 : -1;
}

int
dsd_app_import_remove(const char* csv_path) {
    if (csv_path == NULL || csv_path[0] == '\0') {
        return 0;
    }
    /* Truncation is rejected rather than shortened: a shortened path names a DIFFERENT file and this hands it straight
       to the delete. dsd_remove_file(), never remove(): on Windows remove() reads the path in the ANSI code page, while
       the listing (dsd_dir_list()) and the writes name a UTF-8 path's file through the wide calls, so remove() would
       miss it or delete the file whose ANSI name has the same bytes. */
    char side[DSD_APP_IMPORT_PATH_MAX + 4];
    const int gone = (dsd_remove_file(csv_path) == 0) ? 1 : 0;
    const int n = DSD_SNPRINTF(side, sizeof side, "%s.rr", csv_path);
    if (n > 0 && (size_t)n < sizeof side) {
        (void)dsd_remove_file(side);
    }
    return gone;
}

/* Remove a file of our own, staged or kept aside ("" for none), saying so when it stays. */
static void
import_leftover_remove(const char* path) {
    if (path[0] != '\0' && dsd_remove_file(path) != 0 && errno != ENOENT) {
        LOG_ERROR("Imports: the temporary file %s could not be removed\n", path);
    }
}

/*
 * Write @p text into a private temp sibling of @p final_path, leaving its name in @p tmp. Never a bare fopen or rename:
 * semgrep dsd-neo.no-raw-file-open bans fopen/open/mkstemp under src/, and the helper picks the ".tmp.XXXXXX" name
 * itself, refusing with ENAMETOOLONG when it does not fit. "wb": a text-mode write turns the generator's '\n' into CRLF
 * on Windows, and a refreshed file would stop matching the imported one byte for byte.
 * Returns 0, or -1 with the temp file removed.
 */
static int
import_write_staging(const char* final_path, const char* text, size_t len, char* tmp, size_t tmp_size) {
    tmp[0] = '\0';
    FILE* fp = dsd_fopen_private_temp_for_replace(final_path, tmp, tmp_size, "wb");
    if (fp == NULL) {
        tmp[0] = '\0'; /* a name it tried and did not get is another file's: never the caller's to remove */
        return -1;
    }
    int bad = (len > 0U && text != NULL && fwrite(text, 1U, len, fp) != len) ? 1 : 0;
    if (!bad && fflush(fp) != 0) {
        bad = 1;
    }
    const int fd = dsd_fileno(fp);
    if (!bad && fd >= 0 && dsd_fsync(fd) != 0) {
        bad = 1;
    }
    if (fclose(fp) != 0) {
        bad = 1;
    }
    if (bad) {
        import_leftover_remove(tmp);
        tmp[0] = '\0';
        return -1;
    }
    return 0;
}

#ifdef DSD_NEO_TEST_HOOKS
static int s_fail_step = -1;
static int s_step;
static int s_without_links;

void
dsd_app_import_without_links_for_test(int on) {
    s_without_links = on;
}

void
dsd_app_import_fail_step_for_test(int n) {
    s_fail_step = n;
    s_step = 0;
}
#endif

/* Whether an install tries to keep a file under a second name. Not on Windows: no name of a file can be removed there
   while a reader has it open, and a list can be read at any moment. */
static int
import_keeps_by_link(void) {
#if defined(_WIN32)
    return 0;
#elif defined(DSD_NEO_TEST_HOOKS)
    return !s_without_links;
#else
    return 1;
#endif
}

/* Whether a test makes this step of an install fail. */
static int
import_step_fails(void) {
#ifdef DSD_NEO_TEST_HOOKS
    return s_fail_step >= 0 && s_step++ == s_fail_step;
#else
    return 0;
#endif
}

/* One path an install writes: a CSV or its sidecar. */
typedef struct {
    char final_path[DSD_APP_IMPORT_PATH_MAX + 4];
    char staged[DSD_APP_IMPORT_PATH_MAX + 32]; /* the new bytes, "" once moved in */
    char backup[DSD_APP_IMPORT_PATH_MAX + 32]; /* what the path held, "" when it held nothing */
    int installed;
} import_slot;

#define IMPORT_SLOTS_MAX ((size_t)2U * DSD_APP_IMPORT_INSTALL_MAX)

/* Stage @p file as two slots, its CSV and its sidecar. */
static int
import_stage_file(const dsd_app_import_file* file, import_slot* csv, import_slot* side) {
    const int n = DSD_SNPRINTF(csv->final_path, sizeof csv->final_path, "%s", file->path);
    const int m = DSD_SNPRINTF(side->final_path, sizeof side->final_path, "%s.rr", file->path);
    if (n <= 0 || n >= DSD_APP_IMPORT_PATH_MAX || m <= 0 || (size_t)m >= sizeof side->final_path) {
        return -1; /* a shortened path would name a different file */
    }
    /* Staged within DSD_APP_IMPORT_PATH_MAX, as a refresh stages it: what installs can be refreshed. */
    if (import_step_fails()
        || import_write_staging(csv->final_path, file->text, file->len, csv->staged, DSD_APP_IMPORT_PATH_MAX) != 0) {
        return -1;
    }
    return (import_step_fails()
            || dsd_rr_provenance_stage(file->path, file->prov, side->staged, sizeof side->staged) != 0)
               ? -1
               : 0;
}

/* Copy the bytes of @p in to @p out and sync them: 0, or -1 on a read or write error. Synced, since a disk that is full
   can say so only then, and a copy that is not whole must not be what a path is put back from. */
static int
import_copy_stream(FILE* in, FILE* out) {
    char buf[16384];
    size_t got = 0;
    while ((got = fread(buf, 1U, sizeof buf, in)) > 0U) {
        if (fwrite(buf, 1U, got, out) != got) {
            return -1;
        }
    }
    if (ferror(in) || fflush(out) != 0) {
        return -1;
    }
    const int fd = dsd_fileno(out);
    return (fd >= 0 && dsd_fsync(fd) != 0) ? -1 : 0;
}

/* Keep @p slot's file aside as a copy, with its permissions. */
static int
import_slot_copy_aside(import_slot* slot) {
    dsd_stat_t st;
    if (dsd_stat_path(slot->final_path, &st) != 0) {
        return -1;
    }
    FILE* in = dsd_fopen_existing_regular_file(slot->final_path, "rb");
    if (in == NULL) {
        return -1;
    }
    FILE* out = dsd_fopen_private_temp_for_replace(slot->final_path, slot->backup, sizeof slot->backup, "wb");
    if (out == NULL) {
        slot->backup[0] = '\0';
        (void)fclose(in);
        return -1;
    }
    int rc = import_copy_stream(in, out);
    rc = (dsd_fchmod(dsd_fileno(out), (int)(st.st_mode & 0777)) != 0) ? -1 : rc;
    rc = (fclose(out) != 0) ? -1 : rc;
    (void)fclose(in);
    return rc;
}

/* Keep @p slot's file aside under a second name: the file itself, so that putting it back restores its permissions and
   time too. 0, 1 when the file system makes no second name, -1 when every name it would take is taken; @p slot's backup
   is "" unless 0. */
static int
import_slot_link_aside(import_slot* slot) {
    if (!import_keeps_by_link()) {
        return 1;
    }
    for (int i = 1; i <= 99; i++) {
        const int n = DSD_SNPRINTF(slot->backup, sizeof slot->backup, "%s.bak.%d", slot->final_path, i);
        if (n > 0 && (size_t)n < sizeof slot->backup && dsd_hard_link(slot->final_path, slot->backup) == 0) {
            return 0;
        }
        const int err = errno;
        slot->backup[0] = '\0'; /* taken, and never ours to remove, or not to be had */
        if (err != EEXIST) {
            return 1;
        }
    }
    return -1;
}

/* Keep what @p slot's path holds aside, before anything is moved over it. The path keeps its file meanwhile, so a crash
   leaves it a whole one, old or new. 0 also when nothing is there; -1 for anything but a regular file, a link that names
   nothing included, since it could not be put back. */
static int
import_slot_back_up(import_slot* slot) {
    if (import_step_fails()) {
        return -1;
    }
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int there = dsd_path_type_nofollow(slot->final_path, &type);
    if (there == 0) {
        return 0;
    }
    if (there < 0 || type != DSD_PATH_TYPE_FILE) {
        return -1;
    }
#ifdef _WIN32
    /* A read-only file cannot be replaced there: refused before anything is moved. */
    dsd_stat_t st;
    if (dsd_stat_path(slot->final_path, &st) != 0 || (st.st_mode & 0200) == 0) {
        return -1;
    }
#endif
    /* A file system may have no hard links (FAT, some network shares): a copy then. */
    const int linked = import_slot_link_aside(slot);
    return (linked > 0) ? import_slot_copy_aside(slot) : linked;
}

/* Put every path already written back as it was. */
static void
import_slots_roll_back(import_slot* slots, size_t count) {
    for (size_t i = count; i-- > 0U;) {
        import_slot* slot = &slots[i];
        if (!slot->installed) {
            continue;
        }
        if (slot->backup[0] == '\0') {
            if (dsd_remove_file(slot->final_path) != 0) {
                LOG_ERROR("Imports: %s is left from an import that failed and could not be removed\n",
                          slot->final_path);
            }
        } else if (dsd_replace_file_with_temp(slot->backup, slot->final_path) != 0) {
            LOG_ERROR("Imports: %s could not be put back; what it held is in %s\n", slot->final_path, slot->backup);
        }
        slot->backup[0] = '\0'; /* moved back, or the user's to recover */
    }
}

/* Move @p slot's staged file to its path. Where nothing was, nothing may be: a file another program put there since is not
   replaced, as nothing of it was kept. */
static int
import_slot_move_in(import_slot* slot) {
    int left = 0; /* the staged name is still there too: the clean-up's to remove */
    const int rc = (slot->backup[0] == '\0') ? dsd_rename_noreplace(slot->staged, slot->final_path, &left)
                                             : dsd_replace_file_with_temp(slot->staged, slot->final_path);
    if (rc != 0) {
        return -1;
    }
    if (!left) {
        slot->staged[0] = '\0';
    }
    slot->installed = 1;
    return 0;
}

/* Move every staged file in, all or none, with the managed-file lock held (<dsd-neo/core/managed_file.h>): a path may be
   a session's group list, which the decoder checks and rewrites under the same lock. A bare rename() fails on Windows
   whenever the destination exists, which is every re-import. */
static int
import_slots_install(const dsd_app_import_file* files, import_slot* slots, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (import_slot_back_up(&slots[i]) != 0) {
            return -1;
        }
    }
    /* Asked again of what was kept: a file someone put at a path since the caller chose it is theirs. One that comes later
       still finds nothing kept for its path, and is not replaced. */
    for (size_t i = 0; i < count / 2U; i++) {
        if (dsd_app_import_path_conflicts(files[i].path, files[i].prov->sid, files[i].prov->site_ids)) {
            return -1;
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (import_step_fails() || import_slot_move_in(&slots[i]) != 0) {
            import_slots_roll_back(slots, i);
            return -1;
        }
    }
    return 0;
}

/* Whether every file of an install names a path of its own and has its bytes and a sidecar to write. */
static int
import_files_complete(const dsd_app_import_file* files, size_t count) {
    if (files == NULL || count == 0U || count > DSD_APP_IMPORT_INSTALL_MAX) {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        if (files[i].path == NULL || files[i].path[0] == '\0' || files[i].text == NULL || files[i].prov == NULL) {
            return 0;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(files[i].path, files[j].path) == 0) {
                return 0;
            }
        }
    }
    return 1;
}

int
dsd_app_import_install(const dsd_app_import_file* files, size_t count) {
    if (!import_files_complete(files, count)) {
        return -1;
    }
    import_slot* slots = (import_slot*)calloc(IMPORT_SLOTS_MAX, sizeof *slots);
    if (slots == NULL) {
        return -1;
    }
    int rc = 0;
    for (size_t i = 0; rc == 0 && i < count; i++) {
        rc = import_stage_file(&files[i], &slots[2U * i], &slots[(2U * i) + 1U]);
    }
    if (rc == 0) {
        dsd_managed_file_lock();
        rc = import_slots_install(files, slots, 2U * count);
        for (size_t i = 0; i < 2U * count; i++) {
            import_leftover_remove(slots[i].backup);
        }
        dsd_managed_file_unlock();
    }
    for (size_t i = 0; i < 2U * count; i++) {
        import_leftover_remove(slots[i].staged);
    }
    /* The names themselves: a power loss after this must not take a new file, or bring a removed one back. A sidecar is in
       its CSV's folder. */
    for (size_t i = 0; i < count; i++) {
        dsd_fsync_parent_dir(files[i].path);
    }
    free(slots);
    return rc;
}

/* FNV-1a over the rest of @p fp: 0 with *@p out, or -1 on a read error. Tells an edit from none; it guards against
   nobody. */
static int
import_digest_stream(FILE* fp, uint64_t* out) {
    uint64_t h = 14695981039346656037ULL;
    unsigned char buf[16384];
    size_t got = 0;
    while ((got = fread(buf, 1U, sizeof buf, fp)) > 0U) {
        for (size_t i = 0; i < got; i++) {
            h = (h ^ buf[i]) * 1099511628211ULL;
        }
    }
    *out = h;
    return ferror(fp) ? -1 : 0;
}

/* dsd_app_import_identity_read() with the managed-file lock held. */
static int
import_identity_read_locked(const char* path, dsd_app_import_identity* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    /* Both from one open: a file replaced meanwhile cannot lend its time to another's bytes. */
    dsd_file_identity_t id;
    uint64_t digest = 0;
    int rc = (dsd_file_stream_identity(fp, &id) == 0 && import_digest_stream(fp, &digest) == 0) ? 0 : -1;
    (void)fclose(fp);
    /* An editor saves by putting another file at the path, which the open one does not show. */
    dsd_file_identity_t named;
    if (rc == 0 && (dsd_path_file_identity(path, &named) != 0 || !dsd_file_identity_equal(&id, &named))) {
        rc = -1;
    }
    if (rc == 0) {
        out->read = 1;
        out->size = id.size;
        out->mtime_s = id.mtime_s;
        out->mtime_ns = id.mtime_ns;
        out->digest = digest;
    }
    return rc;
}

int
dsd_app_import_identity_read(const char* path, dsd_app_import_identity* out) {
    if (out == NULL) {
        return -1;
    }
    if (path == NULL || path[0] == '\0') {
        DSD_MEMSET(out, 0, sizeof *out);
        return -1;
    }
    /* Under the lock: on Windows a file open for reading cannot be replaced, and the decoder's save of it would fail. */
    dsd_managed_file_lock();
    const int rc = import_identity_read_locked(path, out);
    dsd_managed_file_unlock();
    return rc;
}

/* Whether @p path still holds what @p expected saw, with the managed-file lock held; always, when nothing is expected. */
static int
import_identity_holds(const char* path, const dsd_app_import_identity* expected) {
    dsd_app_import_identity now;
    if (expected == NULL) {
        return 1;
    }
    /* Its size and time first: a file that differs there is not read through while others wait for the lock. */
    dsd_file_identity_t id;
    if (dsd_path_file_identity(path, &id) != 0 || id.size != expected->size || id.mtime_s != expected->mtime_s
        || id.mtime_ns != expected->mtime_ns) {
        return 0;
    }
    return import_identity_read_locked(path, &now) == 0 && now.size == expected->size
           && now.mtime_s == expected->mtime_s && now.mtime_ns == expected->mtime_ns && now.digest == expected->digest;
}

int
dsd_app_import_replace_checked(const char* path, const char* text, size_t len, int is_chan,
                               const dsd_app_import_identity* expected) {
    if (path == NULL || text == NULL) {
        return -1;
    }
    char tmp[DSD_APP_IMPORT_PATH_MAX];
    if (import_write_staging(path, text, len, tmp, sizeof tmp) != 0) {
        return -1;
    }
    /* "accepted > 0", not only rc == 0: a header-only channel map validates cleanly with zero accepted rows, because
       chan_import_stats() (src/core/file/dsd_import.c) skips row 1 as the label line. dsd_csv_validate_*_file()
       allocate their own throwaway state. */
    dsd_csv_validation counts = {0U, 0U, 0U};
    const int valid = is_chan ? dsd_csv_validate_chan_file(tmp, &counts) : dsd_csv_validate_group_file(tmp, &counts);
    if (valid != 0 || counts.accepted == 0U) {
        import_leftover_remove(tmp);
        return -2;
    }
    /* The compare and the swap are one step for the decoder's own check and rewrite of the same group list. */
    dsd_managed_file_lock();
    int rc = import_identity_holds(path, expected) ? 0 : -3;
    if (rc == 0 && dsd_replace_file_with_temp(tmp, path) != 0) {
        rc = -1;
    }
    dsd_managed_file_unlock();
    if (rc != 0) {
        import_leftover_remove(tmp);
    }
    return rc;
}

int
dsd_app_import_provenance_read(const char* csv_path, dsd_rr_provenance* out) {
    if (csv_path == NULL || out == NULL) {
        return -1;
    }
    return dsd_rr_provenance_read(csv_path, out);
}

int
dsd_app_import_provenance_write(const char* csv_path, const dsd_rr_provenance* prov) {
    if (csv_path == NULL || prov == NULL) {
        return -1;
    }
    return dsd_rr_provenance_write(csv_path, prov);
}

int
dsd_app_import_path_conflicts(const char* path, int sid, const char* site_ids) {
    dsd_stat_t st;
    if (path == NULL || dsd_stat_path(path, &st) != 0) {
        return 0; /* nothing there; an orphan ".rr" with no CSV is not a conflict */
    }
    dsd_rr_provenance prov;
    DSD_MEMSET(&prov, 0, sizeof(prov));
    if (dsd_rr_provenance_read(path, &prov) != 0) {
        return 1; /* no readable sidecar: a hand-made user file, never overwritten */
    }
    /* Same system AND same sites: a re-import of this very file, which overwrites in place so a config reference keeps
       pointing at it. Only a list that names every site proves that: one holding a site with no id (0) is the same for
       any id-less repeater in that place, so it gets a file of its own. */
    return (prov.sid == sid && site_ids != NULL && dsd_rr_site_ids_complete(site_ids, NULL)
            && strcmp(prov.site_ids, site_ids) == 0)
               ? 0
               : 1;
}
