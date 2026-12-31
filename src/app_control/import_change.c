// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * One change of any number of imports, all or none (<dsd-neo/app_control/import_change.h>).
 *
 * Each import has three places: its record, its bundle and its file. In the change's folder, for the import with the
 * number 12: what is to go to them, "12.rr", "12.d", "12", what was there, "12.old.rr", "12.old.d", "12.old", and what
 * undoing a failure took out again, "12.out.rr", "12.out.d", "12.out". A file that is replaced has a second name or a
 * copy there before anything is moved; what is taken away is moved there.
 */

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_name.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define CHANGE_SEPS "\\/"
#else
#define CHANGE_SEPS "/"
#endif

#define CHANGE_PATH_MAX   (DSD_APP_IMPORT_PATH_MAX + 32) /* with the longest ending added here */
#define CHANGE_KEEP_READY ".new"                         /* what "keep" is called until it is needed */
#define CHANGE_WAIT_NS    (1000ULL * 1000000ULL)         /* for the lock, to take a slot */
#define CHANGE_MOST       4096U                          /* imports in one change */
#define CHANGE_BUNDLES    "imports/bundles/"             /* as dsd_managed_import_name() has it */

/* In the order in which they go in. */
enum { PLACE_RECORD = 0, PLACE_BUNDLE, PLACE_FILE, PLACE_COUNT };

typedef struct {
    dsd_file_mark_t old;    /* what was seen there; zero-filled: nothing. Of a folder only the object. */
    dsd_file_mark_t staged; /* what goes there; zero-filled: nothing, it is taken away */
    dsd_file_mark_t kept;   /* what "12.old" names: the same file as old, or a copy */
    int began;              /* its move worked, or nobody can tell */
} import_place;

typedef struct {
    char path[PLACE_COUNT]
             [CHANGE_PATH_MAX]; /* in the config folder, each folder by its own name; of the bundle "": none */
    int takes;                  /* it is taken away, not put in */
    int whole;                  /* it lies in its bundle, and goes with it in one move */
    int new_rr;                 /* the record that is to go in has a system id: it is one from RadioReference */
    int old_rr;                 /* the record that is there has a system id: it is one from RadioReference */
    int began;                  /* one of its places was */
    import_place at[PLACE_COUNT];
} import_entry;

struct dsd_app_import_change {
    char dir[DSD_APP_IMPORT_PATH_MAX]; /* "" once it is removed */
    import_entry* entries;
    size_t count;
    size_t capacity;
    int ready;           /* dsd_app_import_prepare() has done its part, for the next commit */
    int broken;          /* an import could not be added, or a commit has failed or moved: it does nothing any more */
    int done;            /* a commit has worked: what was staged is in place */
    int keeps;           /* the folder stays: something in it may be all there is of it */
    const char* trouble; /* the path at which the commit failed, and why: said once nothing is held any more */
    int error;
};

/* ---- steps ---- */

/* STEP(): what @p work, the step @p step, comes to: 0, or -1 with errno. A test can stop or fail it. */
#ifdef DSD_NEO_TEST_HOOKS
static dsd_app_import_step_fn s_steps;
static dsd_app_import_fate s_fate;
static int s_copies;

void
dsd_app_import_change_steps_for_test(dsd_app_import_step_fn fn) {
    s_steps = fn;
}

void
dsd_app_import_change_copies_for_test(int on) {
    s_copies = on;
}

static int
step_begins(dsd_app_import_step step, const char* from, const char* to) {
    s_fate = s_steps != NULL ? s_steps(step, from, to) : DSD_APP_IMPORT_STEP_GO;
    return s_fate != DSD_APP_IMPORT_STEP_FAIL;
}

static int
step_ends(int rc) {
    errno = s_fate == DSD_APP_IMPORT_STEP_GO ? errno : EIO;
    return s_fate == DSD_APP_IMPORT_STEP_GO ? rc : -1;
}

#define STEP(step, from, to, work) (step_begins((step), (from), (to)) ? step_ends(work) : -1)
#define COPIES_ONLY                s_copies
#else
#define STEP(step, from, to, work) ((void)(step), (work))
#define COPIES_ONLY                0
#endif

/* ---- names ---- */

/* How long the folder part of @p path is, without the separator; 0 without one. */
static size_t
folder_length(const char* path) {
    size_t len = strlen(path);
    while (len > 0U && strchr(CHANGE_SEPS, path[len - 1U]) == NULL) {
        len--;
    }
    return len > 0U ? len - 1U : 0U;
}

/* What of a place is in the change's folder. */
typedef enum { PART_NEW, PART_OLD, PART_OUT } staged_part;

/* The name in the change's folder of the part @p part of the place @p which of the import @p i. */
static void
staged_path(const dsd_app_import_change* change, size_t i, int which, staged_part part, char* out) {
    const import_entry* entry = &change->entries[i];
    if (entry->whole && part == PART_NEW && which != PLACE_BUNDLE) {
        DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%c%u.d%c%s", change->dir, CHANGE_SEPS[0], (unsigned)i, CHANGE_SEPS[0],
                     entry->path[which] + folder_length(entry->path[which]) + 1U);
        return;
    }
    static const char* const k_endings[PLACE_COUNT] = {".rr", ".d", ""};
    static const char* const k_parts[] = {"", ".old", ".out"};
    DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%c%u%s%s", change->dir, CHANGE_SEPS[0], (unsigned)i, k_parts[part],
                 k_endings[which]);
}

static void
bundles_folder(char* out) {
    DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%cimports%cbundles", dsd_managed_config_dir(), CHANGE_SEPS[0],
                 CHANGE_SEPS[0]);
}

/* Whether @p name is "imports/bundles/<id>", a bundle, or "imports/bundles/<id>/<rev>", a revision of one. */
static int
is_bundle_name(const char* name) {
    const size_t len = sizeof CHANGE_BUNDLES - 1U;
    const size_t id = strncmp(name, CHANGE_BUNDLES, len) == 0 ? dsd_import_id_length(name + len) : 0U;
    if (id == 0U) {
        return 0;
    }
    const char* end = name + len + id;
    const size_t rev = *end == '/' ? dsd_import_id_length(end + 1) : 0U;
    return *end == '\0' || (rev > 0U && end[1U + rev] == '\0');
}

/* Whether only real folders are between the imports, which may be a link themselves, and @p path, in the config folder:
   1; 0 when one is a link or no folder; -1 with errno when it cannot be told. What is not there yet is no link. */
static int
way_is_real(const char* path) {
    char above[CHANGE_PATH_MAX];
    dsd_path_type type = DSD_PATH_TYPE_DIR;
    int there = 1;
    const size_t end = folder_length(path);
    for (size_t at = strlen(dsd_managed_config_dir()) + sizeof "/imports/"; there == 1 && at <= end; at++) {
        if (at == end || strchr(CHANGE_SEPS, path[at]) != NULL) {
            DSD_SNPRINTF(above, sizeof above, "%.*s", (int)at, path);
            there = dsd_path_type_nofollow(above, &type);
            if (there == 1 && type != DSD_PATH_TYPE_DIR) {
                return 0;
            }
        }
    }
    return there < 0 ? -1 : 1;
}

/* Why nothing can be, or, @p put, be put, at @p path, whose name below the config folder is @p name; NULL: it can. */
static const char*
path_trouble(const char* path, const char* name, int put) {
    if ((put && strstr(name, "/.") != NULL) || dsd_import_name_has_bad_end(name)) {
        return "is a name that no import can have";
    }
    if (strlen(path) + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX) {
        return "is a path that is too long";
    }
    return way_is_real(path) != 1 ? "is behind a link, or nobody can tell" : NULL;
}

/* Whether @p given can be an import's path or, @p bundle, a bundle's, with the path that it leads to in
   @p path[CHANGE_PATH_MAX]; @p put: a new one's. The log says why not. */
static int
path_fits(const char* given, int bundle, int put, char* path) {
    char name[CHANGE_PATH_MAX] = "";
    const size_t len = given != NULL ? strlen(given) : 0U;
    const char* why = "is not where one can be";
    if (len > 0U && strchr(CHANGE_SEPS, given[len - 1U]) == NULL
        && dsd_managed_import_name(given, name, sizeof name) == DSD_MANAGED_IMPORT
        && (!bundle || is_bundle_name(name))) {
        DSD_SNPRINTF(path, CHANGE_PATH_MAX, "%s/%s", dsd_managed_config_dir(), name);
#ifdef _WIN32
        for (char* p = path + strlen(dsd_managed_config_dir()); *p != '\0'; p++) {
            *p = (char)(*p == '/' ? '\\' : *p);
        }
#endif
        why = path_trouble(path, name, put);
    }
    if (why != NULL) {
        LOG_ERROR("Imports: %s %s\n", len > 0U ? given : "nothing", why);
    }
    return why == NULL;
}

/* Whether the paths @p a and @p b, "" for none, are one place, or one in the other, whatever the case of letters. */
static int
paths_overlap(const char* a, const char* b) {
    const size_t len_a = strlen(a);
    const size_t len_b = strlen(b);
    const size_t len = len_a < len_b ? len_a : len_b;
    const char next = (len_a < len_b ? b : a)[len];
    return len > 0U && dsd_strncasecmp(a, b, len) == 0 && (next == '\0' || strchr(CHANGE_SEPS, next) != NULL);
}

/* ---- what is there ---- */

typedef enum {
    LOOK_UNTOLD = -1,
    LOOK_NOTHING, /* 0 */
    LOOK_THERE,   /* a file, or for a bundle a folder */
    LOOK_OTHER,   /* something else: a link for one */
} place_look;

static place_look
look_at(const char* path, int which, dsd_file_mark_t* mark) {
    DSD_MEMSET(mark, 0, sizeof *mark);
    if (which == PLACE_BUNDLE) {
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        const int there = dsd_path_type_nofollow(path, &type);
        if (there != 1) {
            return there == 0 ? LOOK_NOTHING : LOOK_UNTOLD;
        }
        if (type != DSD_PATH_TYPE_DIR) {
            return LOOK_OTHER;
        }
        return dsd_path_object(path, &mark->object) == 0 ? LOOK_THERE : LOOK_UNTOLD;
    }
    if (dsd_path_file_mark(path, mark) == 0) {
        return LOOK_THERE;
    }
    if (errno == ENOENT || errno == ENOTDIR) {
        return LOOK_NOTHING;
    }
    return (errno == ELOOP || errno == EISDIR || errno == ENODEV) ? LOOK_OTHER : LOOK_UNTOLD;
}

static int
is_something(const dsd_file_mark_t* mark) {
    return mark->object.kind != 0;
}

static int
same_thing(int which, const dsd_file_mark_t* a, const dsd_file_mark_t* b) {
    return which == PLACE_BUNDLE ? dsd_file_object_same(&a->object, &b->object) == 1 : dsd_file_mark_same(a, b);
}

/* Whether @p path has what @p mark is of, unchanged. */
static int
has(const char* path, int which, const dsd_file_mark_t* mark) {
    dsd_file_mark_t now;
    return look_at(path, which, &now) == LOOK_THERE && same_thing(which, &now, mark);
}

int
dsd_app_import_look(const char* path, const char* bundle, dsd_app_import_seen* seen) {
    char record[CHANGE_PATH_MAX];
    dsd_file_mark_t folder;
    DSD_MEMSET(seen, 0, sizeof *seen);
    if (path == NULL || strlen(path) + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX) {
        return -1;
    }
    DSD_SNPRINTF(record, sizeof record, "%s.rr", path);
    const place_look file = look_at(path, PLACE_FILE, &seen->file);
    const place_look rr = look_at(record, PLACE_RECORD, &seen->record);
    DSD_MEMSET(&folder, 0, sizeof folder);
    const place_look with = bundle != NULL ? look_at(bundle, PLACE_BUNDLE, &folder) : LOOK_NOTHING;
    seen->bundle = folder.object;
    return (file == LOOK_NOTHING || file == LOOK_THERE) && (rr == LOOK_NOTHING || rr == LOOK_THERE)
                   && (with == LOOK_NOTHING || with == LOOK_THERE)
               ? 0
               : -1;
}

/* Note where the commit failed, for the log once nothing is held any more. */
static dsd_app_import_outcome
change_trouble(dsd_app_import_change* change, const char* path, int error) {
    if (change->trouble == NULL) {
        change->trouble = path;
        change->error = error;
    }
    return DSD_APP_IMPORT_CHANGE_FAILED;
}

typedef enum {
    NOW_UNTOLD,
    NOW_SEEN,    /* what was there before, or nothing where nothing was */
    NOW_NEW,     /* what was put in */
    NOW_NOTHING, /* nothing where something was */
    NOW_OTHER,   /* something else */
} place_now;

/* What is at the place @p which of @p entry now. */
static place_now
place_now_is(const import_entry* entry, int which) {
    const import_place* place = &entry->at[which];
    dsd_file_mark_t now;
    const int named = entry->path[which][0] != '\0';
    const int real = named ? way_is_real(entry->path[which]) : 1; /* behind a link it would be another folder's */
    if (real != 1) {
        errno = real == 0 ? ELOOP : errno;
        return NOW_UNTOLD;
    }
    const place_look look = named ? look_at(entry->path[which], which, &now) : LOOK_NOTHING;
    if (look == LOOK_UNTOLD) {
        return NOW_UNTOLD;
    }
    if (look == LOOK_NOTHING) {
        return is_something(&place->old) ? NOW_NOTHING : NOW_SEEN;
    }
    if (look == LOOK_THERE && (same_thing(which, &now, &place->old) || same_thing(which, &now, &place->kept))) {
        return NOW_SEEN;
    }
    return look == LOOK_THERE && same_thing(which, &now, &place->staged) ? NOW_NEW : NOW_OTHER;
}

/* Whether the place @p which of the import @p i is as it was seen. */
static dsd_app_import_outcome
place_check(dsd_app_import_change* change, size_t i, int which) {
    const import_entry* entry = &change->entries[i];
    const place_now now = place_now_is(entry, which);
    if (now == NOW_UNTOLD) {
        return change_trouble(change, entry->path[which], errno);
    }
    return now == NOW_SEEN                                       ? DSD_APP_IMPORT_CHANGE_DONE
           : entry->takes || is_something(&entry->at[which].old) ? DSD_APP_IMPORT_CHANGE_CHANGED
                                                                 : DSD_APP_IMPORT_CHANGE_TAKEN;
}

/* Whether the place @p which of @p entry has a move of its own. */
static int
place_moves(const import_entry* entry, int which) {
    return entry->path[which][0] != '\0' && (!entry->whole || which == PLACE_BUNDLE)
           && (!entry->takes || is_something(&entry->at[which].old));
}

/* Whether the import @p i is where it was given, and all of it as it was seen. */
static dsd_app_import_outcome
entry_check(dsd_app_import_change* change, size_t i) {
    const import_entry* entry = &change->entries[i];
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    for (int which = PLACE_BUNDLE; outcome == DSD_APP_IMPORT_CHANGE_DONE && which < PLACE_COUNT; which++) {
        const int real = entry->path[which][0] != '\0' ? way_is_real(entry->path[which]) : 1;
        outcome = real == 1   ? DSD_APP_IMPORT_CHANGE_DONE
                  : real == 0 ? DSD_APP_IMPORT_CHANGE_CHANGED
                              : change_trouble(change, entry->path[which], errno);
    }
    for (int which = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && which < PLACE_COUNT; which++) {
        outcome = place_check(change, i, which);
    }
    return outcome;
}

/* ---- a change ---- */

dsd_app_import_change*
dsd_app_import_change_new(void) {
    if (dsd_managed_current_mode() != DSD_MANAGED_SHARED
        || !dsd_managed_take_slot(dsd_realtime_mono_ns() + CHANGE_WAIT_NS)) {
        return NULL;
    }
    dsd_app_import_change* change = (dsd_app_import_change*)calloc(1U, sizeof *change);
    if (change == NULL) {
        return NULL;
    }
    if (dsd_managed_staging_dir(change->dir, sizeof change->dir) != 0) {
        LOG_ERROR("Imports: no folder for a change can be made: %s\n", strerror(errno));
        free(change);
        return NULL;
    }
    return change;
}

/* Remove the change's folder, unless it is kept. */
static void
change_discard(dsd_app_import_change* change) {
    if (change->dir[0] != '\0' && !change->keeps
        && STEP(DSD_APP_IMPORT_STEP_REMOVE, change->dir, "", dsd_remove_tree(change->dir)) != 0
        && dsd_path_exists_nofollow(change->dir) != 0) {
        LOG_WARN("WARNING: Imports: the temporary folder %s could not be removed: %s\n", change->dir, strerror(errno));
    }
    change->dir[0] = '\0';
}

void
dsd_app_import_change_free(dsd_app_import_change* change) {
    if (change == NULL) {
        return;
    }
    change_discard(change);
    free(change->entries);
    free(change);
}

/* One more import, @p change's last then, with nothing to do; NULL without memory. */
static import_entry*
change_grow(dsd_app_import_change* change) {
    if (change->count >= CHANGE_MOST) {
        LOG_ERROR("Imports: more than %u of them cannot be changed at once\n", CHANGE_MOST);
        return NULL;
    }
    if (change->count == change->capacity) {
        const size_t capacity = change->capacity > 0U ? 2U * change->capacity : 4U;
        import_entry* grown = (import_entry*)realloc(change->entries, capacity * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        change->entries = grown;
        change->capacity = capacity;
    }
    import_entry* entry = &change->entries[change->count++];
    DSD_MEMSET(entry, 0, sizeof *entry);
    return entry;
}

/* Add the import @p path; NULL when it cannot be one, or touches the place of one that is there. */
static import_entry*
change_add(dsd_app_import_change* change, const char* path, const char* bundle, int takes) {
    char there[CHANGE_PATH_MAX];
    char with[CHANGE_PATH_MAX] = "";
    if (change->broken || !path_fits(path, 0, !takes, there)
        || (bundle != NULL && !path_fits(bundle, 1, !takes, with))) {
        return NULL;
    }
    /* In its own bundle it is only by the very same name, and right in it. */
    const size_t len = strlen(with);
    const int whole = bundle != NULL && folder_length(there) == len && strncmp(there, with, len) == 0;
    int fits = whole || !paths_overlap(there, with);
    for (size_t i = 0; fits && i < change->count; i++) {
        const import_entry* other = &change->entries[i];
        fits = !paths_overlap(other->path[PLACE_FILE], there) && !paths_overlap(other->path[PLACE_FILE], with)
               && !paths_overlap(other->path[PLACE_BUNDLE], there) && !paths_overlap(other->path[PLACE_BUNDLE], with);
    }
    if (!fits) {
        LOG_ERROR("Imports: %s or its bundle is in the place of another one\n", path);
        return NULL;
    }
    import_entry* entry = change_grow(change);
    change->ready = 0;
    if (entry != NULL) {
        DSD_SNPRINTF(entry->path[PLACE_RECORD], CHANGE_PATH_MAX, "%s.rr", there);
        DSD_SNPRINTF(entry->path[PLACE_BUNDLE], CHANGE_PATH_MAX, "%s", with);
        DSD_SNPRINTF(entry->path[PLACE_FILE], CHANGE_PATH_MAX, "%s", there);
        entry->takes = takes;
        entry->whole = whole;
    }
    return entry;
}

/* Write @p len bytes to the new file @p path, with the permissions @p mode, and sync it: a full disk says so then. */
static int
write_new(const char* path, const char* bytes, size_t len, int mode) {
    FILE* fp = dsd_fopen_private(path, "wbx");
    if (fp == NULL) {
        return -1;
    }
    const int fd = dsd_fileno(fp);
    const int written =
        fwrite(bytes, 1U, len, fp) == len && fflush(fp) == 0 && dsd_fchmod(fd, mode) == 0 && dsd_fsync(fd) == 0;
    const int error = errno;
    if (fclose(fp) != 0 && written) {
        return -1;
    }
    errno = error;
    return written ? 0 : -1;
}

/* Write the file and the record of the last import, and see what they are. 0, or -1 with the log saying why. */
static int
entry_write(dsd_app_import_change* change, const dsd_app_import_content* content) {
    const size_t i = change->count - 1U;
    import_entry* entry = &change->entries[i];
    char path[CHANGE_PATH_MAX];
    if (entry->path[PLACE_BUNDLE][0] != '\0') {
        /* The folder of all bundles is made if there is none. That of a bundle is there, or the move fails. */
        bundles_folder(path);
        (void)dsd_mkdir(path, 0700);
        staged_path(change, i, PLACE_BUNDLE, PART_NEW, path);
        if (dsd_mkdir(path, 0700) != 0) {
            LOG_ERROR("Imports: %s cannot be made: %s\n", path, strerror(errno));
            return -1;
        }
    }
    for (int which = PLACE_RECORD; which < PLACE_COUNT; which++) {
        const char* text = which == PLACE_RECORD ? content->record : content->text;
        const size_t len = which == PLACE_RECORD ? strlen(text) : content->len;
        staged_path(change, i, which, PART_NEW, path);
        if (which != PLACE_BUNDLE && STEP(DSD_APP_IMPORT_STEP_WRITE, path, "", write_new(path, text, len, 0600)) != 0) {
            LOG_ERROR("Imports: what is to go to %s cannot be written: %s\n", entry->path[which], strerror(errno));
            return -1;
        }
        if (entry->path[which][0] != '\0' && look_at(path, which, &entry->at[which].staged) != LOOK_THERE) {
            LOG_ERROR("Imports: %s is gone, or cannot be looked at\n", path);
            return -1;
        }
    }
    return 0;
}

/* Read the record @p path, which is taken as it is spelled. 0; 1 when nobody understands it; -1 when it is not what @p
   mark is of any more, or the disk does not give it. */
static int
record_read(const char* path, const dsd_file_mark_t* mark, dsd_rr_provenance* out) {
    dsd_file_mark_t now;
    DSD_MEMSET(out, 0, sizeof *out);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    int rc = dsd_file_stream_mark(fp, &now) != 0 || !dsd_file_mark_same(&now, mark) ? -1
             : dsd_rr_provenance_read_stream(fp, out) != 0                          ? 1
                                                                                    : 0;
    rc = ferror(fp) ? -1 : rc;
    (void)fclose(fp);
    return rc;
}

/* Whether the record of the last import may go where it is to, its own staged and @p seen the one there. */
static dsd_app_import_outcome
entry_record_fits(dsd_app_import_change* change, const dsd_app_import_seen* seen) {
    import_entry* entry = &change->entries[change->count - 1U];
    char staged[CHANGE_PATH_MAX];
    dsd_rr_provenance prov;
    staged_path(change, change->count - 1U, PLACE_RECORD, PART_NEW, staged);
    if (record_read(staged, &entry->at[PLACE_RECORD].staged, &prov) != 0
        || (prov.sid > 0 && entry->path[PLACE_BUNDLE][0] != '\0')) {
        LOG_ERROR("Imports: the record for %s cannot be used\n", entry->path[PLACE_FILE]);
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    const int new_rr = prov.sid > 0;
    entry->new_rr = new_rr;
    if (!is_something(&seen->record)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    const int there = record_read(entry->path[PLACE_RECORD], &seen->record, &prov);
    entry->old_rr = there == 0 && prov.sid > 0;
    /* The record goes in first, and must not be found over what is the user's own if this is stopped then. */
    return there < 0                                               ? DSD_APP_IMPORT_CHANGE_CHANGED
           : new_rr && !entry->old_rr && is_something(&seen->file) ? DSD_APP_IMPORT_CHANGE_TAKEN
                                                                   : DSD_APP_IMPORT_CHANGE_DONE;
}

/* @p outcome, of adding an import: after anything but DONE the change is over. */
static dsd_app_import_outcome
change_added(dsd_app_import_change* change, dsd_app_import_outcome outcome) {
    change->broken |= outcome != DSD_APP_IMPORT_CHANGE_DONE;
    return outcome;
}

static dsd_app_import_outcome
change_put(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
           const dsd_app_import_content* content) {
    if (content->text == NULL || content->record == NULL) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    if ((is_something(&seen->file) && !is_something(&seen->record))
        || (content->bundle != NULL && seen->bundle.kind != 0)) {
        return DSD_APP_IMPORT_CHANGE_TAKEN;
    }
    import_entry* entry = change_add(change, path, content->bundle, 0);
    if (entry == NULL || (entry->whole && is_something(&seen->record))) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    entry->at[PLACE_RECORD].old = seen->record;
    entry->at[PLACE_FILE].old = seen->file;
    return entry_write(change, content) == 0 ? entry_record_fits(change, seen) : DSD_APP_IMPORT_CHANGE_FAILED;
}

dsd_app_import_outcome
dsd_app_import_put(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
                   const dsd_app_import_content* content) {
    return change_added(change, change_put(change, path, seen, content));
}

int
dsd_app_import_bundle_dir(const dsd_app_import_change* change, char* out, size_t out_size) {
    char path[CHANGE_PATH_MAX];
    if (change->broken || change->count == 0U || change->entries[change->count - 1U].path[PLACE_BUNDLE][0] == '\0'
        || change->entries[change->count - 1U].takes) {
        return -1;
    }
    staged_path(change, change->count - 1U, PLACE_BUNDLE, PART_NEW, path);
    const int n = DSD_SNPRINTF(out, out_size, "%s", path);
    return n > 0 && (size_t)n < out_size ? 0 : -1;
}

static dsd_app_import_outcome
change_take(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen, const char* bundle) {
    if (!is_something(&seen->record)) {
        return is_something(&seen->file) ? DSD_APP_IMPORT_CHANGE_TAKEN : DSD_APP_IMPORT_CHANGE_FAILED;
    }
    import_entry* entry = change_add(change, path, bundle, 1);
    if (entry == NULL || (bundle == NULL && seen->bundle.kind != 0)) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    dsd_rr_provenance prov;
    if (record_read(entry->path[PLACE_RECORD], &seen->record, &prov) < 0) {
        return DSD_APP_IMPORT_CHANGE_CHANGED;
    }
    entry->old_rr = prov.sid > 0;
    if (entry->old_rr && bundle != NULL) {
        LOG_ERROR("Imports: %s is from RadioReference and has no bundle\n", entry->path[PLACE_FILE]);
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    entry->at[PLACE_RECORD].old = seen->record;
    entry->at[PLACE_FILE].old = seen->file;
    entry->at[PLACE_BUNDLE].old.object = seen->bundle;
    return DSD_APP_IMPORT_CHANGE_DONE;
}

dsd_app_import_outcome
dsd_app_import_take_away(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
                         const char* bundle) {
    return change_added(change, change_take(change, path, seen, bundle));
}

/* ---- before the lock: what is replaced is kept ---- */

/* The permissions of the file open as @p in, if it is still what @p old is of and can be replaced; -1 otherwise. */
static int
mode_to_keep(FILE* in, const dsd_file_mark_t* old) {
    dsd_file_mark_t mark;
    dsd_stat_t st;
    DSD_MEMSET(&st, 0, sizeof st);
    if (dsd_file_stream_mark(in, &mark) != 0 || !dsd_file_mark_same(&mark, old)
        || dsd_fstat(dsd_fileno(in), &st) != 0) {
        return -1;
    }
#ifdef _WIN32
    if ((st.st_mode & 0200) == 0) {
        errno = EACCES; /* a read-only file cannot be replaced there: better said before anything is moved */
        return -1;
    }
#endif
    return (int)(st.st_mode & 0777);
}

/* Copy the file @p from to the new file @p to, if it is still what @p old is of. */
static int
copy_file(const char* from, const char* to, const dsd_file_mark_t* old) {
    const size_t len = (size_t)old->identity.size;
    FILE* in = dsd_fopen_existing_regular_file(from, "rb");
    char* bytes = in != NULL ? (char*)malloc(len + 1U) : NULL;
    const int mode = bytes != NULL ? mode_to_keep(in, old) : -1;
    /* One byte more is asked for: somebody can add to it now. */
    const int rc =
        mode >= 0 && fread(bytes, 1U, len + 1U, in) == len && !ferror(in) ? write_new(to, bytes, len, mode) : -1;
    const int error = errno;
    free(bytes);
    if (in != NULL) {
        (void)fclose(in);
    }
    errno = error;
    return rc;
}

/* Give the file @p there, still what @p old is of, the second name @p kept, or make a copy there where that is not to
   be had. Not on Windows, where no name of a file can be removed while a reader has it open. */
static int
keep_file(const char* there, const char* kept, const dsd_file_mark_t* old, dsd_file_mark_t* mark) {
#ifndef _WIN32
    if (!COPIES_ONLY && dsd_hard_link(there, kept) == 0) {
        return look_at(kept, PLACE_FILE, mark) == LOOK_THERE && dsd_file_mark_same(mark, old) ? 0 : -1;
    }
#else
    (void)COPIES_ONLY; /* never anything else there */
#endif
    return copy_file(there, kept, old) == 0 && look_at(kept, PLACE_FILE, mark) == LOOK_THERE ? 0 : -1;
}

/* Keep what is to be replaced at the place @p which of the import @p i, or sync the bundle that goes there. */
static dsd_app_import_outcome
place_prepare(dsd_app_import_change* change, size_t i, int which) {
    const char* path = change->entries[i].path[which];
    import_place* place = &change->entries[i].at[which];
    char part[CHANGE_PATH_MAX];
    int rc = 0;
    if (which == PLACE_BUNDLE) {
        staged_path(change, i, which, PART_NEW, part);
        rc = path[0] != '\0' ? STEP(DSD_APP_IMPORT_STEP_SYNC, part, "", dsd_sync_tree(part)) : 0;
    } else if (is_something(&place->old) && !is_something(&place->kept)) {
        staged_path(change, i, which, PART_OLD, part);
        rc = STEP(DSD_APP_IMPORT_STEP_KEEP, path, part, keep_file(path, part, &place->old, &place->kept));
    }
    const int error = errno;
    const dsd_app_import_outcome outcome = rc != 0 ? place_check(change, i, which) : DSD_APP_IMPORT_CHANGE_DONE;
    return rc != 0 && outcome == DSD_APP_IMPORT_CHANGE_DONE ? change_trouble(change, path, error) : outcome;
}

/* The name in the change's folder that keeps it, with @p ending. */
static void
keep_path(const dsd_app_import_change* change, const char* ending, char* out) {
    DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%c%s%s", change->dir, CHANGE_SEPS[0], DSD_MANAGED_STAGING_KEEP, ending);
}

/* Have the file ready that keeps the change's folder, before anything is moved: afterwards the disk can be full, and to
   rename it takes no room. */
static int
keep_make_ready(const dsd_app_import_change* change) {
    char ready[CHANGE_PATH_MAX];
    keep_path(change, CHANGE_KEEP_READY, ready);
    return dsd_path_exists_nofollow(ready) == 1 ? 0 : write_new(ready, "", 0U, 0600);
}

static dsd_app_import_outcome
change_prepare(dsd_app_import_change* change) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    if (change->ready) {
        return outcome;
    }
    for (size_t i = 0; i < change->count; i++) {
        for (int which = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && !change->entries[i].takes && which < PLACE_COUNT;
             which++) {
            outcome = place_prepare(change, i, which);
        }
    }
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE && keep_make_ready(change) != 0) {
        outcome = change_trouble(change, change->dir, errno);
    }
    return outcome;
}

/* ---- with the lock: the moves ---- */

/* Rename @p from to @p to, over what is there or, not @p over, only where nothing is. */
static int
move_one(dsd_app_import_step step, int which, int over, const char* from, const char* to) {
    const dsd_path_type type = which == PLACE_BUNDLE ? DSD_PATH_TYPE_DIR : DSD_PATH_TYPE_FILE;
    return STEP(step, from, to, over ? dsd_move_over(from, to) : dsd_move_to_free(from, to, type));
}

/* Do what is to be done at the place @p which of the import @p i, right after a last look at it. */
static dsd_app_import_outcome
place_go(dsd_app_import_change* change, size_t i, int which) {
    import_entry* entry = &change->entries[i];
    const char* path = entry->path[which];
    import_place* place = &entry->at[which];
    if (!place_moves(entry, which)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    const dsd_app_import_outcome checked = place_check(change, i, which);
    if (checked != DSD_APP_IMPORT_CHANGE_DONE) {
        return checked;
    }
    char staged[CHANGE_PATH_MAX];
    const int takes = entry->takes;
    staged_path(change, i, which, takes ? PART_OLD : PART_NEW, staged);
    const char* from = takes ? path : staged;
    const char* to = takes ? staged : path;
    const dsd_file_mark_t* mark = takes ? &place->old : &place->staged;
    if (takes) {
        place->kept = place->old;
    }
    place->began = 1;
    entry->began++;
    if (move_one(DSD_APP_IMPORT_STEP_MOVE, which, !takes && is_something(&place->old), from, to) == 0) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    const int error = errno;
    /* A network folder can report a move that happened as failed. */
    if (has(to, which, mark)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    if (has(from, which, mark)) {
        place->began = 0;
        entry->began--;
    }
    return error == EEXIST && !place->began ? DSD_APP_IMPORT_CHANGE_TAKEN : change_trouble(change, path, error);
}

/* The moves of the import @p i, if all of it is as it was seen. The record of one that is taken away goes later. */
static dsd_app_import_outcome
entry_go(dsd_app_import_change* change, size_t i) {
    static const int k_in[PLACE_COUNT] = {PLACE_RECORD, PLACE_BUNDLE, PLACE_FILE};
    static const int k_out[PLACE_COUNT - 1] = {PLACE_FILE, PLACE_BUNDLE};
    const int takes = change->entries[i].takes;
    dsd_managed_file_lock();
    dsd_app_import_outcome outcome = entry_check(change, i);
    for (int n = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && n < (takes ? PLACE_COUNT - 1 : PLACE_COUNT); n++) {
        outcome = place_go(change, i, takes ? k_out[n] : k_in[n]);
    }
    dsd_managed_file_unlock();
    return outcome;
}

/* ---- a failure undone ---- */

/* Take what is at the place @p which of the import @p i out, to the change's folder. */
static void
place_take_out(const dsd_app_import_change* change, size_t i, int which) {
    char out[CHANGE_PATH_MAX];
    staged_path(change, i, which, PART_OUT, out);
    (void)move_one(DSD_APP_IMPORT_STEP_BACK, which, 0, change->entries[i].path[which], out);
}

/* Bring the place @p which of the import @p i back to what it was, if what was put in is there or nothing. Whether that
   worked is seen by change_judge(). */
static void
place_undo(const dsd_app_import_change* change, size_t i, int which) {
    const import_entry* entry = &change->entries[i];
    const place_now now = place_now_is(entry, which);
    char kept[CHANGE_PATH_MAX];
    staged_path(change, i, which, PART_OLD, kept);
    if (now == NOW_NEW && !is_something(&entry->at[which].old)) {
        place_take_out(change, i, which);
    } else if ((now == NOW_NEW || now == NOW_NOTHING) && has(kept, which, &entry->at[which].kept)) {
        (void)move_one(DSD_APP_IMPORT_STEP_BACK, which, now == NOW_NEW, kept, entry->path[which]);
    }
}

/* Leave the record beside the file of the import @p i that belongs to it. One from RadioReference stands only beside a
   file that is certain to be its import's; the user's own does no harm beside any, and a bundle needs it. */
static void
record_settle(const dsd_app_import_change* change, size_t i) {
    const import_entry* entry = &change->entries[i];
    const place_now file = place_now_is(entry, PLACE_FILE);
    const int bundle_in = !entry->takes && place_now_is(entry, PLACE_BUNDLE) != NOW_SEEN;
    if (file == NOW_NEW || bundle_in) {
        return; /* the new one, which went in before them */
    }
    const int old_stands = file == NOW_SEEN || !entry->old_rr;
    if (old_stands) {
        place_undo(change, i, PLACE_RECORD);
    }
    const place_now record = place_now_is(entry, PLACE_RECORD);
    if (old_stands ? record == NOW_NEW && entry->new_rr && file != NOW_SEEN : record == NOW_NEW || record == NOW_SEEN) {
        place_take_out(change, i, PLACE_RECORD);
    }
}

/* Undo the one move of the import @p i, a bundle with its file and record in it. A new one does not go out with something
   of somebody else in it; where something is only gone it does ("seen" is nothing there, as it was). */
static void
entry_undo_whole(const dsd_app_import_change* change, size_t i) {
    const import_entry* entry = &change->entries[i];
    int others = 0;
    for (int which = 0; !entry->takes && which < PLACE_COUNT; which++) {
        const place_now now = which == PLACE_BUNDLE ? NOW_NEW : place_now_is(entry, which);
        others |= now != NOW_NEW && now != NOW_SEEN;
    }
    if (!others) {
        place_undo(change, i, PLACE_BUNDLE);
    }
}

/* Undo what was done for the import @p i, with the mutex. Of a place that nobody can look at nothing is moved. A file of
   the user's own does not come back beside a record of somebody else. */
static void
entry_undo(const dsd_app_import_change* change, size_t i) {
    const import_entry* entry = &change->entries[i];
    const place_now record = place_now_is(entry, PLACE_RECORD);
    if (entry->takes && record == NOW_SEEN) {
        place_undo(change, i, PLACE_BUNDLE);
        place_undo(change, i, PLACE_FILE);
    }
    const int own = !entry->old_rr && is_something(&entry->at[PLACE_FILE].old);
    if (!entry->takes && (!own || (record != NOW_OTHER && record != NOW_UNTOLD))) {
        place_undo(change, i, PLACE_FILE);
        const place_now file = place_now_is(entry, PLACE_FILE);
        if (file != NOW_NEW && !(file == NOW_UNTOLD && entry->at[PLACE_FILE].began)) {
            place_undo(change, i, PLACE_BUNDLE); /* else the file may need it */
        }
    }
    record_settle(change, i);
}

/* Whether every place of every import that was begun with is as it was. If that is not certain the change's folder
   stays as it is, with all that is in it, and @p left and the log say so. */
static void
change_judge(dsd_app_import_change* change, dsd_app_import_left* left) {
    for (size_t k = 0; k < change->count * PLACE_COUNT; k++) {
        const import_entry* entry = &change->entries[k / PLACE_COUNT];
        const int which = PLACE_COUNT - 1 - (int)(k % PLACE_COUNT); /* the file first */
        const place_now now = entry->began ? place_now_is(entry, which) : NOW_SEEN;
        if (now == NOW_SEEN) {
            continue;
        }
        left->untold |= now == NOW_UNTOLD;
        if (left->count++ == 0U) {
            DSD_SNPRINTF(left->path, sizeof left->path, "%s", entry->path[which]);
            DSD_SNPRINTF(left->kept, sizeof left->kept, "%s", change->dir);
        }
        LOG_ERROR("Imports: a change failed, and %s is not as it was, or nobody can tell\n", entry->path[which]);
    }
    if (left->count == 0U) {
        return;
    }
    change->keeps = 1;
    char keep[CHANGE_PATH_MAX];
    char ready[CHANGE_PATH_MAX];
    keep_path(change, "", keep);
    keep_path(change, CHANGE_KEEP_READY, ready);
    LOG_ERROR("Imports: what was there before is in %s\n", change->dir);
    if (STEP(DSD_APP_IMPORT_STEP_STAY, ready, keep, dsd_move_to_free(ready, keep, DSD_PATH_TYPE_FILE)) != 0
        && dsd_path_exists_nofollow(keep) != 1) {
        LOG_ERROR("Imports: copy that folder now: it is removed when the program is started again\n");
    }
    dsd_fsync_parent_dir(keep);
}

/* Move everything, or, when something fails, nothing. */
static dsd_app_import_outcome
change_move(dsd_app_import_change* change, dsd_app_import_left* left) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    size_t n = 0;
    while (outcome == DSD_APP_IMPORT_CHANGE_DONE && n < change->count) {
        outcome = entry_go(change, n++);
    }
    while (outcome != DSD_APP_IMPORT_CHANGE_DONE && n-- > 0U) {
        if (change->entries[n].began) {
            dsd_managed_file_lock();
            if (change->entries[n].whole) {
                entry_undo_whole(change, n);
            } else {
                entry_undo(change, n);
            }
            dsd_managed_file_unlock();
        }
    }
    if (outcome != DSD_APP_IMPORT_CHANGE_DONE) {
        change_judge(change, left);
    }
    /* Last, when nothing can fail any more: a record without its file is no import. */
    for (size_t i = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && i < change->count; i++) {
        if (change->entries[i].takes) {
            dsd_managed_file_lock();
            (void)place_go(change, i, PLACE_RECORD);
            dsd_managed_file_unlock();
        }
    }
    return outcome;
}

/* Sync the folder that the name @p path went into or left, unless that was the last one (@p last). */
static void
folder_sync(const char* path, char* last) {
    const size_t len = folder_length(path) + 1U;
    if (path[0] != '\0' && (strncmp(path, last, len) != 0 || last[len] != '\0')) {
        DSD_SNPRINTF(last, CHANGE_PATH_MAX, "%.*s", (int)len, path);
        (void)STEP(DSD_APP_IMPORT_STEP_SYNC, last, "", (dsd_fsync_parent_dir(last), 0));
    }
}

static void
change_sync(const dsd_app_import_change* change) {
    char files[CHANGE_PATH_MAX] = "";
    char bundles[CHANGE_PATH_MAX] = "";
    char all[CHANGE_PATH_MAX];
    for (size_t i = 0; i < change->count; i++) {
        folder_sync(change->entries[i].whole ? "" : change->entries[i].path[PLACE_FILE], files);
        folder_sync(change->entries[i].path[PLACE_BUNDLE], bundles);
    }
    if (bundles[0] != '\0') {
        bundles_folder(all);
        folder_sync(all, files); /* it can be new too */
    }
}

/* ---- the commit ---- */

/* Whether every import is where it was given, and as it was seen. */
static dsd_app_import_outcome
change_check(dsd_app_import_change* change) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    for (size_t i = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && i < change->count; i++) {
        outcome = entry_check(change, i);
    }
    return outcome;
}

/* Whether what is to go in, and what is kept of what it replaces, is still in the change's folder: without a slot for a
   while, another program may have taken it for a leftover. */
static dsd_app_import_outcome
change_check_staged(dsd_app_import_change* change) {
    for (size_t i = 0; i < change->count; i++) {
        for (int which = 0; which < PLACE_COUNT; which++) {
            const import_place* place = &change->entries[i].at[which];
            char staged[CHANGE_PATH_MAX];
            char kept[CHANGE_PATH_MAX];
            staged_path(change, i, which, PART_NEW, staged);
            staged_path(change, i, which, PART_OLD, kept);
            if ((is_something(&place->staged) && !has(staged, which, &place->staged))
                || (is_something(&place->kept) && !has(kept, which, &place->kept))) {
                return change_trouble(change, change->dir, ENOENT);
            }
        }
    }
    return DSD_APP_IMPORT_CHANGE_DONE;
}

/* The paths of the places of all imports, or, @p takes, of those that are taken away, in @p out. How many. */
static size_t
change_paths(const dsd_app_import_change* change, int takes, const char** out) {
    size_t n = 0;
    for (size_t i = 0; i < change->count; i++) {
        for (int which = 0; (!takes || change->entries[i].takes) && which < PLACE_COUNT; which++) {
            out[n] = change->entries[i].path[which];
            n += out[n][0] != '\0' ? 1U : 0U;
        }
    }
    return n;
}

/* Take the lock, unless the caller has it (@p locked), if nobody uses what is to be changed. This program's own session
   may use a file that is replaced, but none that is taken away. */
static dsd_app_import_outcome
change_claim(const dsd_app_import_change* change, int locked, dsd_file_lock** claim) {
    const char** paths = (const char**)calloc((size_t)PLACE_COUNT * change->count, sizeof *paths);
    if (paths == NULL) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    const size_t all = change_paths(change, 0, paths);
    int free_now = STEP(DSD_APP_IMPORT_STEP_LOCK, "", "",
                        locked || dsd_managed_claim(paths, all, claim) == DSD_MANAGED_OK ? 0 : -1)
                   == 0;
    if (!free_now || dsd_managed_in_use(paths, locked ? all : change_paths(change, 1, paths))) {
        dsd_file_lock_release(*claim);
        *claim = NULL;
        free_now = 0;
    }
    free((void*)paths);
    return free_now ? DSD_APP_IMPORT_CHANGE_DONE : DSD_APP_IMPORT_CHANGE_NOT_NOW;
}

/* The commit but for its end. What is another than it was seen is said before anything else that is wrong. */
static dsd_app_import_outcome
change_try(dsd_app_import_change* change, int locked, dsd_app_import_left* left) {
    dsd_file_lock* claim = NULL;
    dsd_app_import_outcome outcome = change_check(change);
    outcome = outcome == DSD_APP_IMPORT_CHANGE_DONE ? change_prepare(change) : outcome;
    outcome = outcome == DSD_APP_IMPORT_CHANGE_DONE ? change_claim(change, locked, &claim) : outcome;
    if (outcome != DSD_APP_IMPORT_CHANGE_DONE) {
        return outcome;
    }
    outcome = change_check(change);
    outcome = outcome == DSD_APP_IMPORT_CHANGE_DONE ? change_check_staged(change) : outcome;
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        change->broken = 1; /* once it was tried it is over */
        outcome = change_move(change, left);
        change_sync(change);
    }
    dsd_file_lock_release(claim);
    return outcome;
}

/* The change is over, and the log says why. */
static void
change_failed(dsd_app_import_change* change) {
    change->broken = 1;
    LOG_ERROR("Imports: a change failed at %s: %s\n", change->trouble != NULL ? change->trouble : "its start",
              strerror(change->trouble != NULL ? change->error : ENOMEM));
}

dsd_app_import_outcome
dsd_app_import_prepare(dsd_app_import_change* change) {
    if (change->broken) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    const dsd_app_import_outcome checked = change_check(change);
    const dsd_app_import_outcome outcome = checked == DSD_APP_IMPORT_CHANGE_DONE ? change_prepare(change) : checked;
    change->ready = outcome == DSD_APP_IMPORT_CHANGE_DONE;
    if (outcome == DSD_APP_IMPORT_CHANGE_FAILED) {
        change_failed(change);
    }
    return outcome;
}

static dsd_app_import_outcome
change_commit(dsd_app_import_change* change, int locked, dsd_app_import_left* left) {
    dsd_app_import_left unread;
    left = left != NULL ? left : &unread;
    DSD_MEMSET(left, 0, sizeof *left);
    if (change->broken) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    if (change->count == 0U) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    if (!(locked ? dsd_managed_has_slot() : dsd_managed_take_slot(dsd_realtime_mono_ns() + CHANGE_WAIT_NS))) {
        return DSD_APP_IMPORT_CHANGE_NOT_NOW;
    }
    const dsd_app_import_outcome outcome = change_try(change, locked, left);
    change->done = outcome == DSD_APP_IMPORT_CHANGE_DONE;
    change->ready = 0; /* until another try somebody can write into a bundle */
    if (outcome == DSD_APP_IMPORT_CHANGE_FAILED) {
        change_failed(change);
    }
    if (change->broken) {
        change_discard(change);
    }
    return outcome;
}

int
dsd_app_import_installed(const dsd_app_import_change* change, const char* path, dsd_app_import_seen* seen) {
    char fitted[CHANGE_PATH_MAX];
    DSD_MEMSET(seen, 0, sizeof *seen);
    if (!change->done || !path_fits(path, 0, 0, fitted)) {
        return -1;
    }
    for (size_t i = 0; i < change->count; i++) {
        const import_entry* entry = &change->entries[i];
        if (!entry->takes && strcmp(entry->path[PLACE_FILE], fitted) == 0) {
            seen->file = entry->at[PLACE_FILE].staged;
            seen->record = entry->at[PLACE_RECORD].staged;
            return 0;
        }
    }
    return -1;
}

dsd_app_import_outcome
dsd_app_import_commit(dsd_app_import_change* change, dsd_app_import_left* left) {
    return change_commit(change, 0, left);
}

dsd_app_import_outcome
dsd_app_import_commit_locked(dsd_app_import_change* change, dsd_app_import_left* left) {
    return change_commit(change, 1, left);
}
