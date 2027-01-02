// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define IMPORT_PATH_SEP  '\\'
#define IMPORT_PATH_SEPS "\\/"
#else
#define IMPORT_PATH_SEP  '/'
#define IMPORT_PATH_SEPS "/"
#endif

typedef struct {
    const char* dir;
    dsd_app_import_visit_fn visit;
    void* user;
    dsd_app_import_marks marks;
    char path[DSD_APP_IMPORT_PATH_MAX]; /* the entry's path, one buffer for the whole walk */
    dsd_rr_provenance prov;             /* its sidecar, likewise */
} import_list_ctx;

/* Look which files the CSV @p path and its sidecar are. */
static void
import_marks_read(const char* path, dsd_app_import_marks* marks) {
    char side[DSD_APP_IMPORT_PATH_MAX + 4];
    const int n = DSD_SNPRINTF(side, sizeof side, "%s.rr", path);
    DSD_MEMSET(marks, 0, sizeof *marks);
    if (n > 0 && (size_t)n < sizeof side) {
        (void)dsd_path_file_mark(path, &marks->csv);
        (void)dsd_path_file_mark(side, &marks->sidecar);
    }
}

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
    import_marks_read(ctx->path, &ctx->marks); /* first: what is replaced while it is read shows later */
    if (dsd_rr_provenance_read(ctx->path, &ctx->prov) != 0) {
        return 0; /* no sidecar: not a managed import */
    }
    return ctx->visit(ctx->path, name, &ctx->prov, &ctx->marks, ctx->user);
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

/* What follows the last separator of @p path. */
static const char*
import_leaf(const char* path) {
    const char* leaf = path;
    for (const char* p = path; *p != '\0'; p++) {
        leaf = strchr(IMPORT_PATH_SEPS, *p) != NULL ? p + 1 : leaf;
    }
    return leaf;
}

int
dsd_app_import_half_of(const char* csv_path, const dsd_rr_provenance* prov, int* is_chan, char* stem,
                       size_t stem_size) {
    /* Without a system id nothing can be fetched again or used as a system. */
    const int chan = strcmp(prov->kind, "chan") == 0;
    if (prov->sid <= 0 || (!chan && strcmp(prov->kind, "group") != 0)) {
        return -1;
    }
    const char* leaf = import_leaf(csv_path);
    const char* ending = chan ? " chan.csv" : " group.csv";
    const size_t leaf_len = strlen(leaf);
    const size_t ending_len = strlen(ending);
    if (leaf_len <= ending_len || leaf_len - ending_len >= stem_size
        || strcmp(leaf + (leaf_len - ending_len), ending) != 0) {
        return -1;
    }
    *is_chan = chan;
    (void)DSD_SNPRINTF(stem, stem_size, "%.*s", (int)(leaf_len - ending_len), leaf);
    return 0;
}

int
dsd_app_imports_dir_create(void) {
    return dsd_user_imports_dir_create() == 0 ? 0 : -1;
}

/* Remove @p path: 0 once nothing is there, -1 while something is or may be. A removal can work and be reported as
   failed (a network folder), so the name is looked up before that is believed. */
static int
import_file_remove(const char* path) {
    return (dsd_remove_file(path) == 0 || dsd_path_exists_nofollow(path) == 0) ? 0 : -1;
}

static dsd_app_imports_guard_fn g_guard;

void
dsd_app_imports_set_guard(dsd_app_imports_guard_fn guard) {
    g_guard = guard;
}

/* Why the imports may not be changed now, as the guard has it, with the log and dsd_managed_refusal() saying it too;
   NULL when they may. */
static const char*
import_guarded(const char* path) {
    const char* why = g_guard != NULL ? g_guard() : NULL;
    if (why != NULL) {
        char refusal[160];
        (void)DSD_SNPRINTF(refusal, sizeof refusal, "not to be changed now: %s", why);
        dsd_managed_refuse_with(refusal);
        LOG_ERROR("Imports: %s is %s\n", path, refusal);
    }
    return why;
}

/* Whether no file may be changed now, or nobody may change one of @p paths however the leases are
   (dsd_managed_forbids()), with the log saying why: asked before anything is written beside them. */
static int
import_forbidden(const char* const* paths, size_t count) {
    if (import_guarded(paths[0]) != NULL) {
        return 1;
    }
    size_t i = 0;
    while (i < count && !dsd_managed_forbids(paths[i])) {
        i++;
    }
    if (i < count) {
        LOG_ERROR("Imports: %s is %s\n", paths[i], dsd_managed_refusal());
    }
    return i < count;
}

int
dsd_app_imports_held(const char* path) {
    return import_forbidden(&path, 1U);
}

/* Ask to change the CSVs @p paths (dsd_managed_claim()). A sidecar goes with its CSV: no session uses one by itself. 0,
   or -1 with the log saying why not. */
static int
import_claim(const char* const* paths, size_t count, dsd_file_lock** claim) {
    if (import_guarded(paths[0]) != NULL) {
        return -1;
    }
    if (dsd_managed_claim(paths, count, claim) == DSD_MANAGED_OK) {
        return 0;
    }
    LOG_ERROR("Imports: %s%s is %s\n", paths[0], (count > 1U) ? " or the file that goes with it" : "",
              dsd_managed_refusal());
    return -1;
}

/* dsd_app_import_remove() of a path that is one, claimed. */
static dsd_app_import_removal
import_remove_claimed(const char* csv_path) {
    /* Truncation is rejected rather than shortened: a shortened path names a DIFFERENT file and this hands it straight
       to the delete. dsd_remove_file(), never remove(): on Windows remove() reads the path in the ANSI code page, while
       the listing (dsd_dir_list()) and the writes name a UTF-8 path's file through the wide calls, so remove() would
       miss it or delete the file whose ANSI name has the same bytes. */
    char side[DSD_APP_IMPORT_PATH_MAX + 4];
    const int there = dsd_path_exists_nofollow(csv_path);
    if (there != 0 && import_file_remove(csv_path) != 0) {
        /* Its sidecar is what lists it: without one the file would be left where no browser shows it. */
        LOG_ERROR("Imports: %s could not be removed, so its sidecar is kept too\n", csv_path);
        return DSD_APP_IMPORT_KEPT;
    }
    const int n = DSD_SNPRINTF(side, sizeof side, "%s.rr", csv_path);
    if (n > 0 && (size_t)n < sizeof side && import_file_remove(side) != 0) {
        LOG_ERROR("Imports: the sidecar %s could not be removed\n", side);
        return (there == 0) ? DSD_APP_IMPORT_ORPHAN_LEFT : DSD_APP_IMPORT_SIDECAR_LEFT;
    }
    return (there == 0) ? DSD_APP_IMPORT_ABSENT : DSD_APP_IMPORT_REMOVED;
}

dsd_app_import_removal
dsd_app_import_remove(const char* csv_path) {
    if (csv_path == NULL || csv_path[0] == '\0') {
        return DSD_APP_IMPORT_ABSENT;
    }
    dsd_file_lock* claim = NULL;
    if (import_claim(&csv_path, 1U, &claim) != 0) {
        return DSD_APP_IMPORT_KEPT;
    }
    const dsd_app_import_removal removal = import_remove_claimed(csv_path);
    dsd_file_lock_release(claim);
    return removal;
}

/* Longest name in a message about a deletion, in bytes: with it, and with the short one where files are named, the
   whole fits the menu's two status rows. */
#define IMPORT_DELETE_NAME_MAX       28
#define IMPORT_DELETE_SHORT_NAME_MAX 18

/* Whether @p path is not what @p seen says: another regular file, one where none was, or something no look can tell to
   be a file (a link, a folder, an error). Not being there any more is no change: there is nothing to lose. */
static int
import_changed_since(const char* path, const dsd_file_mark_t* seen) {
    dsd_file_mark_t now;
    errno = 0;
    if (dsd_path_file_mark(path, &now) != 0) {
        return errno != ENOENT && errno != ENOTDIR;
    }
    return !dsd_file_mark_same(&now, seen);
}

static int
import_half_changed(const dsd_app_import_delete_half* half) {
    char side[DSD_APP_IMPORT_PATH_MAX + 4];
    (void)DSD_SNPRINTF(side, sizeof side, "%s.rr", half->path);
    return half->path[0] != '\0'
           && (import_changed_since(half->path, &half->seen.csv) || import_changed_since(side, &half->seen.sidecar));
}

/* The file a removal left, "" for none. A CSV that stayed keeps its sidecar and its row, to be deleted again. */
static const char*
import_leftover(dsd_app_import_removal removal, const char* csv, const char* sidecar) {
    switch (removal) {
        case DSD_APP_IMPORT_KEPT: return csv;
        case DSD_APP_IMPORT_SIDECAR_LEFT:
        case DSD_APP_IMPORT_ORPHAN_LEFT: return sidecar;
        default: return "";
    }
}

/* Say in @p text what became of the import @p name. 0 when nothing of it is left. */
static int
import_delete_text(const char* name, dsd_app_import_removal group, dsd_app_import_removal chan, char* text,
                   size_t text_size) {
    const int removed = (group > DSD_APP_IMPORT_ABSENT) + (chan > DSD_APP_IMPORT_ABSENT);
    char what[48] = "";
    if (removed > 0) {
        (void)DSD_SNPRINTF(what, sizeof what, " (%d file%s)", removed, (removed == 1) ? "" : "s");
    }
    const char* verb = (removed > 0) ? "Deleted" : "Could not delete";
    const char* group_left = import_leftover(group, "group.csv", "group.csv.rr");
    const char* chan_left = import_leftover(chan, "chan.csv", "chan.csv.rr");
    if (group_left[0] == '\0' && chan_left[0] == '\0') {
        (void)DSD_SNPRINTF(text, text_size, "%s %.*s%s.", verb, IMPORT_DELETE_NAME_MAX, name, what);
        return removed > 0 ? 0 : -1;
    }
    /* By the ends of their names, which tell them apart, so that both fit; the log has the paths. */
    (void)DSD_SNPRINTF(text, text_size, "%s %.*s%s; still there: %s%s%s.", verb, IMPORT_DELETE_SHORT_NAME_MAX, name,
                       what, group_left, (group_left[0] != '\0' && chan_left[0] != '\0') ? ", " : "", chan_left);
    return -1;
}

int
dsd_app_import_delete(const dsd_app_import_delete_payload* import, char* text, size_t text_size) {
    const dsd_app_import_delete_half* const halves[2] = {&import->group, &import->chan};
    dsd_app_import_removal removal[2] = {DSD_APP_IMPORT_ABSENT, DSD_APP_IMPORT_ABSENT};
    const char* paths[2] = {"", ""};
    size_t count = 0;
    for (int i = 0; i < 2; i++) {
        if (halves[i]->path[0] != '\0') {
            removal[i] = DSD_APP_IMPORT_KEPT;
            paths[count++] = halves[i]->path;
        }
    }
    const char* const held = count > 0U ? import_guarded(paths[0]) : NULL;
    if (held != NULL) { /* what to do has to fit the narrowest menu, so the name is left out */
        (void)DSD_SNPRINTF(text, text_size, "Not deleted: %s.", held);
        return -1;
    }
    dsd_file_lock* claim = NULL;
    int changed = 0;
    if (import_claim(paths, count, &claim) == 0) {
        /* One hold from the comparison to the last removal: an import of the same names that the user started meanwhile
           is either seen here or comes after it. */
        dsd_managed_file_lock();
        changed = import_half_changed(halves[0]) || import_half_changed(halves[1]);
        for (int i = 0; !changed && i < 2; i++) {
            removal[i] = halves[i]->path[0] != '\0' ? import_remove_claimed(halves[i]->path) : removal[i];
        }
        dsd_managed_file_unlock();
        dsd_file_lock_release(claim);
    }
    if (changed) {
        LOG_ERROR("Imports: %s is not the import that was to be deleted any more, so it is kept\n", import->name);
        (void)DSD_SNPRINTF(text, text_size, "%.*s changed since it was listed, so nothing was deleted.",
                           IMPORT_DELETE_NAME_MAX, import->name);
        return -1;
    }
    return import_delete_text(import->name, removal[0], removal[1], text, text_size);
}

/* Remove a file of our own, staged or kept aside ("" for none), saying so when it stays. */
static void
import_leftover_remove(const char* path) {
    if (path[0] != '\0' && import_file_remove(path) != 0) {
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
static dsd_app_import_stop_fn s_stop;

#define IMPORT_STOP(stop, from, to)                                                                                    \
    do {                                                                                                               \
        if (s_stop != NULL) {                                                                                          \
            s_stop((stop), (from), (to));                                                                              \
        }                                                                                                              \
    } while (0)

void
dsd_app_import_stop_for_test(dsd_app_import_stop_fn fn) {
    s_stop = fn;
}

void
dsd_app_import_without_links_for_test(int on) {
    s_without_links = on;
}

void
dsd_app_import_fail_step_for_test(int n) {
    s_fail_step = n;
    s_step = 0;
}
#else
#define IMPORT_STOP(stop, from, to) ((void)0)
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

/* FNV-1a, begun with IMPORT_DIGEST_START. Tells an edit from none; it guards against nobody. */
#define IMPORT_DIGEST_START 14695981039346656037ULL

static uint64_t
import_digest_add(uint64_t h, const void* bytes, size_t len) {
    const unsigned char* p = (const unsigned char*)bytes;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ p[i]) * 1099511628211ULL;
    }
    return h;
}

/* The digest of the rest of @p fp: 0 with *@p out, or -1 on a read error. */
static int
import_digest_stream(FILE* fp, uint64_t* out) {
    uint64_t h = IMPORT_DIGEST_START;
    unsigned char buf[16384];
    size_t got = 0;
    while ((got = fread(buf, 1U, sizeof buf, fp)) > 0U) {
        h = import_digest_add(h, buf, got);
    }
    *out = h;
    return ferror(fp) ? -1 : 0;
}

/* A file as one look saw it, and a digest of its bytes where they were read. */
typedef struct {
    dsd_file_mark_t mark;
    uint64_t digest;
} import_seen;

/* Whether @p path itself, no link, is still the file @p mark is of, with the size and time it had. */
static int
import_path_is(const char* path, const dsd_file_mark_t* mark) {
    dsd_file_mark_t now;
    return dsd_path_file_mark(path, &now) == 0 && dsd_file_mark_same(&now, mark);
}

/* Read the regular file at @p path whole. 0, or -1 when it cannot be, or is no longer the one at @p path once read. */
static int
import_read_whole(const char* path, import_seen* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    /* All from one open: a file replaced meanwhile cannot lend its time to another's bytes. */
    int rc = (dsd_file_stream_mark(fp, &out->mark) == 0 && import_digest_stream(fp, &out->digest) == 0) ? 0 : -1;
    IMPORT_STOP(DSD_APP_IMPORT_STOP_READ, path, "");
    /* An editor saves by putting another file at the path, which the open one does not show, and that one can have the
       same size and time. Asked while this one is open, so its number cannot have gone to another. */
    if (rc == 0 && !import_path_is(path, &out->mark)) {
        rc = -1;
    }
    (void)fclose(fp);
    return rc;
}

/* Whether @p path has the very file @p want was read of, its bytes read again. Only once something has failed. */
static int
import_path_has(const char* path, const import_seen* want) {
    import_seen now;
    return import_path_is(path, &want->mark) && import_read_whole(path, &now) == 0 && now.digest == want->digest
           && dsd_file_mark_same(&now.mark, &want->mark);
}

/* One path an install writes: a CSV or its sidecar. */
typedef struct {
    char final_path[DSD_APP_IMPORT_PATH_MAX + 4];
    char staged[DSD_APP_IMPORT_PATH_MAX + 32]; /* the new bytes, "" once moved in */
    char backup[DSD_APP_IMPORT_PATH_MAX + 32]; /* what the path held, "" when it held nothing */
    const char* text;                          /* the CSV text that was staged; NULL for a sidecar */
    size_t len;                                /* its length */
    import_seen put;                           /* the staged file; a CSV's digest only once a move has failed */
    dsd_file_mark_t kept;                      /* the file the path held */
    dsd_file_mark_t aside;                     /* the file @c backup names: the same one, or a copy */
    int tried;                                 /* the move in was begun, */
    int installed;                             /* and put the staged file at the path, */
    int taken;                                 /* or found the path in use by someone else's */
    int stays;                                 /* a CSV that is not written: it only has to be @c kept still */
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
    if (file->stays != NULL) {
        csv->stays = 1;
        csv->kept = file->stays->csv;
    } else {
        csv->text = file->text;
        csv->len = file->len;
        /* Staged within DSD_APP_IMPORT_PATH_MAX, as a refresh stages it: what installs can be refreshed. */
        if (import_step_fails()
            || import_write_staging(csv->final_path, file->text, file->len, csv->staged, DSD_APP_IMPORT_PATH_MAX) != 0
            || dsd_path_file_mark(csv->staged, &csv->put.mark) != 0) {
            return -1;
        }
    }
    return (import_step_fails()
            || dsd_rr_provenance_stage(file->path, file->prov, side->staged, sizeof side->staged) != 0
            || import_read_whole(side->staged, &side->put) != 0)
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

/* Keep @p slot's file aside as a copy, with its permissions. Whether the file changed meanwhile, so that the copy is of
   neither state, is asked right before it is replaced (import_slot_move_in()). */
static int
import_slot_copy_aside(import_slot* slot) {
    dsd_stat_t st;
    FILE* in = dsd_fopen_existing_regular_file(slot->final_path, "rb");
    if (in == NULL) {
        return -1;
    }
    int rc = dsd_fstat(dsd_fileno(in), &st);
#ifdef _WIN32
    /* A read-only file cannot be replaced there: refused before anything is moved. */
    rc = (rc == 0 && (st.st_mode & 0200) == 0) ? -1 : rc;
#endif
    if (rc != 0) {
        (void)fclose(in);
        return -1;
    }
    FILE* out = dsd_fopen_private_temp_for_replace(slot->final_path, slot->backup, sizeof slot->backup, "wb");
    if (out == NULL) {
        slot->backup[0] = '\0';
        (void)fclose(in);
        return -1;
    }
    rc = import_copy_stream(in, out);
    IMPORT_STOP(DSD_APP_IMPORT_STOP_COPYING, slot->final_path, slot->backup);
    rc = (dsd_fchmod(dsd_fileno(out), (int)(st.st_mode & 0777)) != 0) ? -1 : rc;
    rc = (fclose(out) != 0) ? -1 : rc;
    (void)fclose(in);
    return (rc == 0) ? dsd_path_file_mark(slot->backup, &slot->aside) : -1;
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
            slot->aside = slot->kept;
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
   leaves it a whole one, old or new. 0 also when nothing is there; -1 for anything but a regular file, a link that
   names nothing included, since it could not be put back. */
static int
import_slot_back_up(import_slot* slot) {
    if (slot->stays) {
        return 0;
    }
    if (import_step_fails()) {
        return -1;
    }
    if (dsd_path_file_mark(slot->final_path, &slot->kept) != 0) {
        return (errno == ENOENT || errno == ENOTDIR) ? 0 : -1;
    }
    /* A file system may have no hard links (FAT, some network shares): a copy then. */
    const int linked = import_slot_link_aside(slot);
    const int rc = (linked > 0) ? import_slot_copy_aside(slot) : linked;
    IMPORT_STOP(DSD_APP_IMPORT_STOP_KEPT, slot->final_path, slot->backup);
    return rc;
}

/* Whether @p slot's path has the file that was staged for it, unchanged. Only once an install has failed, or a move was
   reported to: it reads the file through. */
static int
import_slot_arrived(import_slot* slot) {
    if (slot->text != NULL) {
        slot->put.digest = import_digest_add(IMPORT_DIGEST_START, slot->text, slot->len);
    }
    return import_path_has(slot->final_path, &slot->put);
}

/* Say, in the log and in @p left, that @p slot's path is not as the install found it. @p untold: neither what it holds
   nor, if something was kept of it, what that holds now is certain. */
static void
import_left_add(dsd_app_import_left* left, import_slot* slot, int untold) {
    const char* kept = slot->backup;
    if (untold && kept[0] != '\0' && dsd_path_exists_nofollow(kept) == 0) {
        kept = ""; /* nothing to look at */
    }
    if (untold) {
        LOG_ERROR("Imports: %s may or may not have been replaced: look at it%s%s\n", slot->final_path,
                  (kept[0] != '\0') ? " and at " : "", kept);
    } else if (kept[0] != '\0') {
        LOG_ERROR("Imports: %s was not put back; what it held before is in %s\n", slot->final_path, kept);
    } else {
        LOG_ERROR("Imports: %s is left from an import that failed and could not be removed\n", slot->final_path);
    }
    if (left->count++ == 0U) {
        left->untold = untold;
        DSD_SNPRINTF(left->path, sizeof left->path, "%s", slot->final_path);
        DSD_SNPRINTF(left->kept, sizeof left->kept, "%s", kept);
    }
    slot->backup[0] = '\0'; /* the user's to recover */
}

/* What a path has once the move into it is undone. */
typedef enum {
    IMPORT_UNDONE = 0, /* what the install found there */
    IMPORT_OURS_LEFT,  /* the import's own file, which would not go */
    IMPORT_THEIRS,     /* what someone else put or wrote there, or may have */
} import_undo;

/* Undo the move into @p slot's path where nothing was. */
static import_undo
import_slot_take_out(import_slot* slot, dsd_app_import_left* left) {
    if (dsd_path_exists_nofollow(slot->final_path) == 0) {
        return IMPORT_UNDONE;
    }
    if (slot->taken) {
        return IMPORT_THEIRS;
    }
    const int ours = slot->installed && import_slot_arrived(slot);
    if (ours && import_file_remove(slot->final_path) == 0) {
        return IMPORT_UNDONE;
    }
    /* Looked at again: a removal can work and be reported as failed, and someone's file be there by now. */
    const int still = ours && import_slot_arrived(slot);
    import_left_add(left, slot, !still);
    return still ? IMPORT_OURS_LEFT : IMPORT_THEIRS;
}

/* Undo the move over the file @p slot kept aside: only the installed file is replaced, and only by the kept one. */
static import_undo
import_slot_put_back(import_slot* slot, dsd_app_import_left* left) {
    const int ours = slot->installed && import_slot_arrived(slot);
    if (!ours && import_path_is(slot->final_path, &slot->kept)) {
        return IMPORT_UNDONE; /* the move did not happen */
    }
    if (ours && import_path_is(slot->backup, &slot->aside)) {
        IMPORT_STOP(DSD_APP_IMPORT_STOP_RENAME, slot->backup, slot->final_path);
        if (dsd_replace_file_with_temp(slot->backup, slot->final_path) == 0
            || import_path_is(slot->final_path, &slot->aside)) {
            slot->backup[0] = '\0';
            return IMPORT_UNDONE;
        }
    }
    import_left_add(left, slot, !import_path_is(slot->backup, &slot->aside));
    return (ours && import_slot_arrived(slot)) ? IMPORT_OURS_LEFT : IMPORT_THEIRS; /* as in import_slot_take_out() */
}

/* Look at @p slot's path, which no move was begun for: it has what the install found there, or by now someone's file.
   What was kept of it is not thrown away then. */
static import_undo
import_slot_not_reached(import_slot* slot, dsd_app_import_left* left) {
    if (slot->stays || slot->backup[0] != '\0') {
        if (import_path_is(slot->final_path, &slot->kept)) {
            return IMPORT_UNDONE;
        }
        if (!slot->stays) {
            import_left_add(left, slot, !import_path_is(slot->backup, &slot->aside));
        }
        return IMPORT_THEIRS;
    }
    return dsd_path_exists_nofollow(slot->final_path) == 0 ? IMPORT_UNDONE : IMPORT_THEIRS;
}

static import_undo
import_slot_undo(import_slot* slot, dsd_app_import_left* left) {
    if (!slot->tried) {
        return import_slot_not_reached(slot, left);
    }
    IMPORT_STOP(DSD_APP_IMPORT_STOP_UNDO, slot->final_path, slot->backup);
    return (slot->backup[0] == '\0') ? import_slot_take_out(slot, left) : import_slot_put_back(slot, left);
}

/* Undo a CSV and then its sidecar, which has to be the one of the file that is there: an import's file with none is in
   no list, and someone's own file with one would pass for an import, to be replaced by the next refresh. */
static void
import_pair_roll_back(import_slot* side, import_slot* csv, dsd_app_import_left* left) {
    const int held = csv->stays || csv->backup[0] != '\0';
    if (!side->tried && !csv->tried) {
        return; /* the pair is as it was found, or as someone made it since */
    }
    const import_undo csv_has = import_slot_undo(csv, left);
    if (!side->tried) {
        return;
    }
    if (csv_has == IMPORT_UNDONE) {
        (void)import_slot_undo(side, left);
        return;
    }
    if (csv_has == IMPORT_THEIRS) {
        IMPORT_STOP(DSD_APP_IMPORT_STOP_UNDO, side->final_path, side->backup);
        (void)import_slot_take_out(side, left);
    }
    /* The sidecar of the file that was kept aside stays beside it. One that had no CSV before goes. */
    if (held && side->backup[0] != '\0') {
        import_left_add(left, side, 0);
    }
}

/* Put every path a move was begun for back as it was. The slots are pairs, a sidecar before its CSV. */
static void
import_slots_roll_back(import_slot* slots, size_t count, dsd_app_import_left* left) {
    for (size_t i = count / 2U; i-- > 0U;) {
        import_pair_roll_back(&slots[2U * i], &slots[(2U * i) + 1U], left);
    }
}

/* Whether @p slot's path still has the file that was kept of it, or nothing where nothing was. Told by size and time:
   an edit of the same length within one tick of the file system's clock is missed. Comparing the bytes would read every
   file twice while the decoder waits. */
static int
import_slot_unchanged(import_slot* slot) {
    if (slot->stays) {
        return import_path_is(slot->final_path, &slot->kept);
    }
    if (slot->backup[0] == '\0') {
        return dsd_path_exists_nofollow(slot->final_path) == 0;
    }
    errno = 0;
    if (import_path_is(slot->final_path, &slot->kept)) {
        return 1;
    }
    slot->tried = errno == ELOOP; /* a link may lead to the kept file, which then has to stay */
    return 0;
}

/* Move @p slot's staged file to its path. Where nothing was, nothing may be: a file another program put there since is
   not replaced, as nothing of it was kept. Nor is one saved over since it was kept. */
static int
import_slot_move_in(import_slot* slot) {
    if (slot->stays) {
        return 0;
    }
    if (import_step_fails() || !import_slot_unchanged(slot)) {
        return -1;
    }
    int left = 0; /* the staged name is still there too: the clean-up's to remove */
    slot->tried = 1;
    IMPORT_STOP(DSD_APP_IMPORT_STOP_RENAME, slot->staged, slot->final_path);
    const int rc = (slot->backup[0] == '\0') ? dsd_rename_noreplace(slot->staged, slot->final_path, &left)
                                             : dsd_replace_file_with_temp(slot->staged, slot->final_path);
    if (rc != 0) {
        const int err = errno;
        /* A network folder can report a move that happened as failed. */
        if (!import_slot_arrived(slot)) {
            slot->taken = err == EEXIST;
            return -1;
        }
        left = import_path_is(slot->staged, &slot->put.mark);
    }
    if (!left) {
        slot->staged[0] = '\0';
    }
    slot->installed = 1;
    return 0;
}

/* Move every slot in, in order. -1 with the rest to be undone. */
static int
import_slots_move_in(import_slot* slots, size_t count) {
    for (size_t i = 0; i < count; i++) {
        /* A sidecar goes in only while its CSV, the next slot, is as it was found: someone's own file gets none. */
        if ((i % 2U == 0U && !import_slot_unchanged(&slots[i + 1U])) || import_slot_move_in(&slots[i]) != 0) {
            return -1;
        }
    }
    /* A CSV that stays was looked at before its sidecar went in, and may have been saved over while the rest did. */
    for (size_t i = 1; i < count; i += 2U) {
        if (slots[i].stays && !import_slot_unchanged(&slots[i])) {
            return -1;
        }
    }
    return 0;
}

/* Move every staged file in, all or none, with the managed-file lock held (<dsd-neo/core/managed_file.h>): a path may
   be a session's group list, which the decoder checks and rewrites under the same lock. A bare rename() fails on
   Windows whenever the destination exists, which is every re-import. */
static int
import_slots_install(const dsd_app_import_file* files, import_slot* slots, size_t count, dsd_app_import_left* left) {
    for (size_t i = 0; i < count; i++) {
        if (import_slot_back_up(&slots[i]) != 0) {
            return -1;
        }
    }
    /* Asked again of what was kept: a file someone put at a path since the caller chose it is theirs. One that comes later
       still finds nothing kept for its path, and is not replaced. */
    for (size_t i = 0; i < count / 2U; i++) {
        if (dsd_app_import_path_conflicts(files[i].path, files[i].prov->sid, files[i].prov->site_ids)
            || (files[i].stays != NULL && !dsd_file_mark_same(&slots[2U * i].kept, &files[i].stays->sidecar))) {
            return -1;
        }
    }
    /* All of them before the first move: a list someone saved meanwhile is refused with its sidecar untouched. */
    for (size_t i = 0; i < count; i++) {
        if (!import_slot_unchanged(&slots[i])) {
            import_slots_roll_back(slots, count, left);
            return -1;
        }
    }
    if (import_slots_move_in(slots, count) != 0) {
        import_slots_roll_back(slots, count, left);
        return -1;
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
        if (files[i].path == NULL || files[i].path[0] == '\0' || (files[i].text == NULL && files[i].stays == NULL)
            || files[i].prov == NULL) {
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
dsd_app_import_install(const dsd_app_import_file* files, size_t count, dsd_app_import_left* left) {
    dsd_app_import_left unread;
    if (left == NULL) {
        left = &unread;
    }
    DSD_MEMSET(left, 0, sizeof *left);
    if (!import_files_complete(files, count)) {
        return -1;
    }
    const char* paths[DSD_APP_IMPORT_INSTALL_MAX] = {NULL};
    for (size_t i = 0; i < count && i < DSD_APP_IMPORT_INSTALL_MAX; i++) {
        paths[i] = files[i].path;
    }
    if (import_forbidden(paths, count)) {
        return DSD_APP_IMPORT_NOT_NOW;
    }
    import_slot* slots = (import_slot*)calloc(IMPORT_SLOTS_MAX, sizeof *slots);
    if (slots == NULL) {
        return -1;
    }
    int rc = 0;
    for (size_t i = 0; rc == 0 && i < count; i++) {
        /* The sidecar's slot first: it is moved in before its CSV and taken out after it. A program killed in between
           leaves a sidecar alone, which takes no name, never a CSV that no list shows. */
        rc = import_stage_file(&files[i], &slots[(2U * i) + 1U], &slots[2U * i]);
    }
    dsd_file_lock* claim = NULL;
    if (rc == 0 && import_claim(paths, count, &claim) != 0) {
        rc = DSD_APP_IMPORT_NOT_NOW;
    }
    if (rc == 0) {
        dsd_managed_file_lock();
        rc = import_slots_install(files, slots, 2U * count, left);
        for (size_t i = 0; i < 2U * count; i++) {
            import_leftover_remove(slots[i].backup);
        }
        dsd_managed_file_unlock();
        dsd_file_lock_release(claim);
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

/* dsd_app_import_identity_read() with the managed-file lock held. */
static int
import_identity_read_locked(const char* path, dsd_app_import_identity* out) {
    import_seen seen;
    DSD_MEMSET(out, 0, sizeof *out);
    if (import_read_whole(path, &seen) != 0) {
        return -1;
    }
    out->read = 1;
    out->size = seen.mark.identity.size;
    out->mtime_s = seen.mark.identity.mtime_s;
    out->mtime_ns = seen.mark.identity.mtime_ns;
    out->digest = seen.digest;
    return 0;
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

/* Whether @p path still holds what @p expected saw, with the managed-file lock held; always, when nothing is expected.
   */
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

/* Swap the staged @p tmp in for @p path, still what @p expected saw: dsd_app_import_replace_checked()'s last step, and
   its answer. @p staged is the staged file, whose bytes are the @p len of @p text. */
static int
import_swap_in(const char* tmp, const char* path, const char* text, size_t len, import_seen* staged,
               const dsd_app_import_identity* expected) {
    dsd_file_lock* claim = NULL;
    if (import_claim(&path, 1U, &claim) != 0) {
        return DSD_APP_IMPORT_NOT_NOW;
    }
    /* The compare and the swap are one step for the decoder's own check and rewrite of the same group list. */
    dsd_managed_file_lock();
    int rc = import_identity_holds(path, expected) ? 0 : -3;
    if (rc == 0) {
        IMPORT_STOP(DSD_APP_IMPORT_STOP_RENAME, tmp, path);
        if (dsd_replace_file_with_temp(tmp, path) != 0) {
            /* A network folder can report a move that happened as failed. */
            staged->digest = import_digest_add(IMPORT_DIGEST_START, text, len);
            rc = import_path_has(path, staged) ? 0 : import_path_is(tmp, &staged->mark) ? -1 : -4;
        }
    }
    dsd_managed_file_unlock();
    dsd_file_lock_release(claim);
    return rc;
}

/* Whether the CSV @p path loads as a channel map (@p is_chan) or a group list with something in it. "accepted > 0", not
   only that it validates: a header-only channel map does cleanly with zero accepted rows, because chan_import_stats()
   (src/core/file/dsd_import.c) skips row 1 as the label line. dsd_csv_validate_*_file() allocate their own throwaway
   state. */
static int
import_has_rows(const char* path, int is_chan) {
    dsd_csv_validation counts = {0U, 0U, 0U};
    const int valid = is_chan ? dsd_csv_validate_chan_file(path, &counts) : dsd_csv_validate_group_file(path, &counts);
    return valid == 0 && counts.accepted > 0U;
}

int
dsd_app_import_replace_checked(const char* path, const char* text, size_t len, int is_chan,
                               const dsd_app_import_identity* expected) {
    if (path == NULL || text == NULL) {
        return -1;
    }
    if (import_forbidden(&path, 1U)) {
        return DSD_APP_IMPORT_NOT_NOW;
    }
    char tmp[DSD_APP_IMPORT_PATH_MAX];
    if (import_write_staging(path, text, len, tmp, sizeof tmp) != 0) {
        return -1;
    }
    if (!import_has_rows(tmp, is_chan)) {
        import_leftover_remove(tmp);
        return -2;
    }
    import_seen staged;
    if (dsd_path_file_mark(tmp, &staged.mark) != 0) {
        import_leftover_remove(tmp);
        return -1;
    }
    const int rc = import_swap_in(tmp, path, text, len, &staged, expected);
    if (rc == -1 || rc == -3 || rc == DSD_APP_IMPORT_NOT_NOW) {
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
    return import_guarded(csv_path) != NULL ? -1 : dsd_rr_provenance_write(csv_path, prov);
}

/* Same system AND same sites: a re-import of this very file, which overwrites in place so a config reference keeps
   pointing at it. Only a list that names every site proves that: one holding a site with no id (0) is the same for any
   id-less repeater in that place, so it gets a file of its own. */
static int
import_is_of(const dsd_rr_provenance* prov, int sid, const char* site_ids) {
    return prov->sid == sid && site_ids != NULL && dsd_rr_site_ids_complete(site_ids, NULL)
           && strcmp(prov->site_ids, site_ids) == 0;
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
    return !import_is_of(&prov, sid, site_ids);
}

/* dsd_app_import_half_usable() with the managed-file lock held. */
static int
import_half_fits(const char* path, const char* kind, int sid, const char* site_ids, dsd_rr_protocol protocol,
                 dsd_rr_provenance* out, dsd_app_import_marks* marks) {
    dsd_app_import_marks after;
    import_marks_read(path, marks);
    /* The protocol is there also in a sidecar whose settings are not usable for want of a frequency. */
    if (dsd_app_import_provenance_read(path, out) != 0 || strcmp(out->kind, kind) != 0
        || !import_is_of(out, sid, site_ids)
        || (out->recipe.protocol != DSD_RR_PROTO_UNSUPPORTED && out->recipe.protocol != protocol)
        || !import_has_rows(path, strcmp(kind, "chan") == 0)) {
        return 0;
    }
    import_marks_read(path, &after);
    return dsd_file_mark_same(&marks->csv, &after.csv) && dsd_file_mark_same(&marks->sidecar, &after.sidecar);
}

int
dsd_app_import_half_usable(const char* path, const char* kind, int sid, const char* site_ids, dsd_rr_protocol protocol,
                           dsd_rr_provenance* out, dsd_app_import_marks* marks) {
    if (dsd_path_exists_nofollow(path) == 0) {
        return 0;
    }
    /* On Windows a file open for reading cannot be replaced, and the decoder's save of it would fail. */
    dsd_managed_file_lock();
    const int fits = import_half_fits(path, kind, sid, site_ids, protocol, out, marks);
    dsd_managed_file_unlock();
    return fits ? 1 : -1;
}

typedef struct {
    const char* base;
    unsigned char* taken;
    size_t count;
    int files; /* how many have a number that counts */
} import_numbers_ctx;

/* dsd_dir_list() callback: note the number of "<base>[ (n)] group.csv" and "... chan.csv". */
static int
import_note_number(const char* name, void* user) {
    import_numbers_ctx* ctx = (import_numbers_ctx*)user;
    const size_t len = strlen(ctx->base);
    unsigned long number = 1UL;
    if (strncmp(name, ctx->base, len) != 0) {
        return 0;
    }
    const char* rest = name + len;
    if (strncmp(rest, " (", 2U) == 0) {
        /* Only as an import writes it: "(1)" and "(02)" are names somebody else gave. */
        char written[32];
        char* end = NULL;
        number = strtoul(rest + 2, &end, 10);
        const int size = DSD_SNPRINTF(written, sizeof written, " (%lu)", number);
        if (end == rest + 2 || number < 2UL || size <= 0 || strncmp(rest, written, (size_t)size) != 0) {
            return 0;
        }
        rest += size;
    }
    if ((strcmp(rest, " group.csv") == 0 || strcmp(rest, " chan.csv") == 0) && number < ctx->count) {
        ctx->taken[number] = 1U;
        ctx->files++;
    }
    return 0;
}

int
dsd_app_import_numbers_taken(const char* dir, const char* base, unsigned char* taken, size_t count) {
    import_numbers_ctx ctx = {base, taken, count, 0};
    DSD_MEMSET(taken, 0, count);
    (void)dsd_dir_list(dir, import_note_number, &ctx);
    return ctx.files;
}
