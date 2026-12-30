// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * One change of any number of imports, all or none (<dsd-neo/app_control/import_change.h>).
 *
 * Each import has three places: its record, its bundle and its file. In the change's folder, for the import with the
 * number 12: what is to go to them, "12.rr", "12.d", "12", and what was there, "12.old.rr", "12.old.d", "12.old". A
 * file that is replaced has a second name or a copy there before anything is moved; what is taken away is moved there.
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

#define CHANGE_PATH_MAX (DSD_APP_IMPORT_PATH_MAX + 32) /* with the longest ending added here */
#define CHANGE_WAIT_NS  (1000ULL * 1000000ULL)         /* for the lock, to take a slot */
#define CHANGE_MOST     4096U                          /* imports in one change */
#define CHANGE_BUNDLES  "imports/bundles/"             /* as dsd_managed_import_name() has it */

/* In the order in which they go in. */
enum { PLACE_RECORD = 0, PLACE_BUNDLE, PLACE_FILE, PLACE_COUNT };

typedef enum {
    ACT_NONE = 0,
    ACT_CHECK, /* it only has to be as it was seen */
    ACT_NEW,   /* goes where nothing is */
    ACT_OVER,  /* goes over what is there */
    ACT_TAKE,  /* goes away */
} place_act;

typedef enum {
    MOVE_NOT_DONE = 0,
    MOVE_UNTOLD, /* reported as failed, and nobody can tell */
    MOVE_DONE,
} place_moved;

/* What undoing a move came to. */
typedef enum {
    BACK_DONE = 0, /* as it was */
    BACK_STAYS,    /* what was put in is still there */
    BACK_OTHERS,   /* somebody else's is there */
    BACK_GONE,     /* nothing is there */
    BACK_UNTOLD,
} place_back;

typedef struct {
    place_act act;
    place_moved moved;
    place_back back;
    dsd_file_mark_t old;    /* what was seen there; zero-filled: nothing. Of a folder only the object. */
    dsd_file_mark_t staged; /* what goes there */
    dsd_file_mark_t kept;   /* what "12.old" names: the same file as old, or a copy */
    int stays;              /* that is somebody's only copy, and could not get another name */
} import_place;

typedef struct {
    char path[PLACE_COUNT][CHANGE_PATH_MAX]; /* of the bundle "": none */
    char name[CHANGE_PATH_MAX];              /* of the file, as dsd_managed_import_name() has it */
    char bundle_name[CHANGE_PATH_MAX];
    int takes; /* it is taken away, not put in */
    int whole; /* it lies in its bundle, and goes with it in one move */
    import_place at[PLACE_COUNT];
} import_entry;

struct dsd_app_import_change {
    char dir[DSD_APP_IMPORT_PATH_MAX]; /* "" once it is removed */
    import_entry* entries;
    size_t count;
    size_t capacity;
    int broken;          /* an import could not be added, or a commit has failed or moved: it does nothing any more */
    int keeps;           /* something in the folder stays */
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

/* The name in the change's folder of what goes to the place @p which of the import @p i, or, @p old, was there. */
static void
staged_path(const dsd_app_import_change* change, size_t i, int which, int old, char* out) {
    const import_entry* entry = &change->entries[i];
    if (entry->whole && !old && which != PLACE_BUNDLE) {
        DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%c%u.d%c%s", change->dir, CHANGE_SEPS[0], (unsigned)i, CHANGE_SEPS[0],
                     entry->path[which] + folder_length(entry->path[which]) + 1U);
        return;
    }
    static const char* const k_endings[PLACE_COUNT] = {".rr", ".d", ""};
    DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s%c%u%s%s", change->dir, CHANGE_SEPS[0], (unsigned)i, old ? ".old" : "",
                 k_endings[which]);
}

/* Copy @p len characters of @p path, a folder of it. */
static void
folder_path(const char* path, size_t len, char* out) {
    DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%.*s", (int)len, path);
}

/* Whether @p name is "imports/bundles/<id>", a bundle, or "imports/bundles/<id>/<rev>", a revision of one. */
static int
is_bundle_name(const char* name) {
    const size_t len = sizeof CHANGE_BUNDLES - 1U;
    const char* id = name + len;
    if (strncmp(name, CHANGE_BUNDLES, len) != 0 || *id == '\0') {
        return 0;
    }
    const char* rev = strchr(id, '/');
    return rev == NULL || strchr(rev + 1, '/') == NULL;
}

/* Whether @p path can be an import's or, @p bundle, a bundle's, with its name in @p name[CHANGE_PATH_MAX]; @p put: a
   new one's. The log says why not. */
static int
path_fits(const char* path, int bundle, int put, char* name) {
    const size_t len = path != NULL ? strlen(path) : 0U;
    if (len == 0U || len + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX || strchr(CHANGE_SEPS, path[len - 1U]) != NULL) {
        LOG_ERROR("Imports: a path without a name, or one that is too long\n");
        return 0;
    }
    if (dsd_managed_import_name(path, name, CHANGE_PATH_MAX) != DSD_MANAGED_IMPORT || folder_length(path) == 0U
        || (bundle && !is_bundle_name(name))) {
        LOG_ERROR("Imports: %s is not %s\n", path, bundle ? "where a bundle can be" : "among the imports");
        return 0;
    }
    /* Whatever the case of its letters: the file system may not tell it from a record. */
    if ((put && strstr(name, "/.") != NULL) || (len > 3U && dsd_strncasecmp(path + len - 3U, ".rr", 3U) == 0)) {
        LOG_ERROR("Imports: %s is a name that no import can have\n", path);
        return 0;
    }
    return 1;
}

/* Whether the names @p a and @p b are of one place, or of one in the other. Whatever the case of their letters. */
static int
names_overlap(const char* a, const char* b) {
    const size_t len_a = strlen(a);
    const size_t len_b = strlen(b);
    const size_t len = len_a < len_b ? len_a : len_b;
    const char next = (len_a < len_b ? b : a)[len];
    return dsd_strncasecmp(a, b, len) == 0 && (next == '\0' || next == '/');
}

/* Whether the place @p name, "" for none, touches one of @p entry. */
static int
entry_touches(const import_entry* entry, const char* name) {
    return name[0] != '\0'
           && (names_overlap(entry->name, name)
               || (entry->bundle_name[0] != '\0' && names_overlap(entry->bundle_name, name)));
}

/* ---- what is there ---- */

typedef enum {
    LOOK_UNTOLD = -1,
    LOOK_NOTHING = 0,
    LOOK_THERE, /* a file, or for a bundle a folder */
    LOOK_OTHER, /* something else: a link for one */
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

/* Whether the place @p which of the import @p i is as it was seen. */
static dsd_app_import_outcome
place_check(dsd_app_import_change* change, size_t i, int which) {
    const import_entry* entry = &change->entries[i];
    const import_place* place = &entry->at[which];
    dsd_file_mark_t now;
    if (place->act == ACT_NONE) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    const place_look look = look_at(entry->path[which], which, &now);
    if (look == LOOK_UNTOLD) {
        return change_trouble(change, entry->path[which], errno);
    }
    if (!is_something(&place->old)) {
        return look == LOOK_NOTHING ? DSD_APP_IMPORT_CHANGE_DONE
               : entry->takes       ? DSD_APP_IMPORT_CHANGE_CHANGED
                                    : DSD_APP_IMPORT_CHANGE_TAKEN;
    }
    return look == LOOK_THERE && same_thing(which, &now, &place->old) ? DSD_APP_IMPORT_CHANGE_DONE
                                                                      : DSD_APP_IMPORT_CHANGE_CHANGED;
}

static dsd_app_import_outcome
entry_check(dsd_app_import_change* change, size_t i) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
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

/* Remove what staged_path() names, if it is there. */
static void
staged_remove(const dsd_app_import_change* change, size_t i, int which, int old) {
    char path[CHANGE_PATH_MAX];
    staged_path(change, i, which, old, path);
    (void)(which == PLACE_BUNDLE ? dsd_remove_tree(path) : dsd_remove_file(path));
}

/* Remove the change's folder, or, when something in it stays, all but that. */
static void
change_discard(dsd_app_import_change* change) {
    if (change->dir[0] == '\0') {
        return;
    }
    if (!change->keeps && STEP(DSD_APP_IMPORT_STEP_REMOVE, change->dir, "", dsd_remove_tree(change->dir)) != 0
        && dsd_path_exists_nofollow(change->dir) != 0) {
        LOG_WARN("WARNING: Imports: the temporary folder %s could not be removed: %s\n", change->dir, strerror(errno));
    }
    for (size_t i = 0; change->keeps && i < change->count; i++) {
        for (int which = 0; which < PLACE_COUNT; which++) {
            staged_remove(change, i, which, 0);
            if (!change->entries[i].at[which].stays) {
                staged_remove(change, i, which, 1);
            }
        }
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
    char name[CHANGE_PATH_MAX];
    char bundle_name[CHANGE_PATH_MAX] = "";
    if (change->broken || !path_fits(path, 0, !takes, name)
        || (bundle != NULL && !path_fits(bundle, 1, !takes, bundle_name))) {
        return NULL;
    }
    const int inside = bundle != NULL && names_overlap(name, bundle_name);
    int fits = !inside || (strlen(name) > strlen(bundle_name) && folder_length(name) == strlen(bundle_name));
    for (size_t i = 0; fits && i < change->count; i++) {
        fits = !entry_touches(&change->entries[i], name) && !entry_touches(&change->entries[i], bundle_name);
    }
    if (!fits) {
        LOG_ERROR("Imports: %s or its bundle is in the place of another one\n", path);
        return NULL;
    }
    import_entry* entry = change_grow(change);
    if (entry != NULL) {
        DSD_SNPRINTF(entry->path[PLACE_RECORD], CHANGE_PATH_MAX, "%s.rr", path);
        DSD_SNPRINTF(entry->path[PLACE_BUNDLE], CHANGE_PATH_MAX, "%s", bundle != NULL ? bundle : "");
        DSD_SNPRINTF(entry->path[PLACE_FILE], CHANGE_PATH_MAX, "%s", path);
        DSD_SNPRINTF(entry->name, sizeof entry->name, "%s", name);
        DSD_SNPRINTF(entry->bundle_name, sizeof entry->bundle_name, "%s", bundle_name);
        entry->takes = takes;
        entry->whole = inside;
    }
    return entry;
}

/* Write @p text to the new file @p path and sync it, so that a full disk says so now. */
static int
write_new(const char* path, const char* text, size_t len) {
    FILE* fp = dsd_fopen_private(path, "wbx");
    if (fp == NULL) {
        return -1;
    }
    const int rc = fwrite(text, 1U, len, fp) == len && fflush(fp) == 0 && dsd_fsync(dsd_fileno(fp)) == 0 ? 0 : -1;
    const int error = errno;
    if (fclose(fp) != 0 && rc == 0) {
        return -1;
    }
    errno = error;
    return rc;
}

/* Write the file and the record of the last import, and see what they are. 0, or -1 with the log saying why. */
static int
entry_write(dsd_app_import_change* change, const dsd_app_import_content* content) {
    const size_t i = change->count - 1U;
    import_entry* entry = &change->entries[i];
    char path[CHANGE_PATH_MAX];
    if (entry->bundle_name[0] != '\0') {
        /* The folder of all bundles is made if there is none. That of a bundle is there, or the move fails. */
        if (folder_length(entry->bundle_name) + 1U == sizeof CHANGE_BUNDLES - 1U) {
            folder_path(entry->path[PLACE_BUNDLE], folder_length(entry->path[PLACE_BUNDLE]), path);
            (void)dsd_mkdir(path, 0700);
        }
        staged_path(change, i, PLACE_BUNDLE, 0, path);
        if (dsd_mkdir(path, 0700) != 0) {
            LOG_ERROR("Imports: %s cannot be made: %s\n", path, strerror(errno));
            return -1;
        }
    }
    for (int which = PLACE_RECORD; which < PLACE_COUNT; which++) {
        const char* text = which == PLACE_RECORD ? content->record : content->text;
        const size_t len = which == PLACE_RECORD ? strlen(text) : content->len;
        staged_path(change, i, which, 0, path);
        if (which != PLACE_BUNDLE && STEP(DSD_APP_IMPORT_STEP_WRITE, path, "", write_new(path, text, len)) != 0) {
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

/* Read the record @p path, which is taken as it is spelled. 0; 1 when nobody can read it; -1 when it is not what @p
   mark is of any more. */
static int
record_read(const char* path, const dsd_file_mark_t* mark, dsd_rr_provenance* out) {
    dsd_file_mark_t now;
    DSD_MEMSET(out, 0, sizeof *out);
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    const int rc = dsd_file_stream_mark(fp, &now) != 0 || !dsd_file_mark_same(&now, mark) ? -1
                   : dsd_rr_provenance_read_stream(fp, out) != 0                          ? 1
                                                                                          : 0;
    (void)fclose(fp);
    return rc;
}

/* Whether the record of the last import may go where it is to, its own staged and @p seen the one there. */
static dsd_app_import_outcome
entry_record_fits(const dsd_app_import_change* change, const dsd_app_import_seen* seen) {
    const import_entry* entry = &change->entries[change->count - 1U];
    char staged[CHANGE_PATH_MAX];
    dsd_rr_provenance prov;
    staged_path(change, change->count - 1U, PLACE_RECORD, 0, staged);
    if (record_read(staged, &entry->at[PLACE_RECORD].staged, &prov) != 0
        || (prov.sid > 0 && entry->bundle_name[0] != '\0')) {
        LOG_ERROR("Imports: the record for %s cannot be used\n", entry->path[PLACE_FILE]);
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    if (prov.sid <= 0 || !is_something(&seen->file)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    /* The record goes in first, and must not be found over what is the user's own if this is stopped then. */
    const int there = record_read(entry->path[PLACE_RECORD], &seen->record, &prov);
    return there < 0                    ? DSD_APP_IMPORT_CHANGE_CHANGED
           : there == 0 && prov.sid > 0 ? DSD_APP_IMPORT_CHANGE_DONE
                                        : DSD_APP_IMPORT_CHANGE_TAKEN;
}

/* dsd_app_import_put() without what follows from its answer. */
static dsd_app_import_outcome
change_put(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
           const dsd_app_import_content* content) {
    if (content->text == NULL || content->record == NULL) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    if (is_something(&seen->file) && !is_something(&seen->record)) {
        return DSD_APP_IMPORT_CHANGE_TAKEN;
    }
    if (content->bundle != NULL && seen->bundle.kind != 0) {
        return DSD_APP_IMPORT_CHANGE_TAKEN;
    }
    import_entry* entry = change_add(change, path, content->bundle, 0);
    if (entry == NULL || (entry->whole && is_something(&seen->record))) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    entry->at[PLACE_BUNDLE].act = entry->bundle_name[0] != '\0' ? ACT_NEW : ACT_NONE;
    if (!entry->whole) {
        entry->at[PLACE_RECORD].old = seen->record;
        entry->at[PLACE_RECORD].act = is_something(&seen->record) ? ACT_OVER : ACT_NEW;
        entry->at[PLACE_FILE].old = seen->file;
        entry->at[PLACE_FILE].act = is_something(&seen->file) ? ACT_OVER : ACT_NEW;
    }
    return entry_write(change, content) == 0 ? entry_record_fits(change, seen) : DSD_APP_IMPORT_CHANGE_FAILED;
}

dsd_app_import_outcome
dsd_app_import_put(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
                   const dsd_app_import_content* content) {
    const dsd_app_import_outcome outcome = change_put(change, path, seen, content);
    change->broken |= outcome != DSD_APP_IMPORT_CHANGE_DONE;
    return outcome;
}

int
dsd_app_import_bundle_dir(const dsd_app_import_change* change, char* out, size_t out_size) {
    char path[CHANGE_PATH_MAX];
    if (change->broken || change->count == 0U || change->entries[change->count - 1U].bundle_name[0] == '\0'
        || change->entries[change->count - 1U].takes) {
        return -1;
    }
    staged_path(change, change->count - 1U, PLACE_BUNDLE, 0, path);
    const int n = DSD_SNPRINTF(out, out_size, "%s", path);
    return n > 0 && (size_t)n < out_size ? 0 : -1;
}

/* dsd_app_import_take_away() without what follows from its answer. */
static dsd_app_import_outcome
change_take(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen, const char* bundle) {
    if (!is_something(&seen->record)) {
        return is_something(&seen->file) ? DSD_APP_IMPORT_CHANGE_TAKEN : DSD_APP_IMPORT_CHANGE_FAILED;
    }
    import_entry* entry = change_add(change, path, bundle, 1);
    if (entry == NULL) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    entry->at[PLACE_RECORD].old = seen->record;
    entry->at[PLACE_FILE].old = seen->file;
    entry->at[PLACE_RECORD].act = entry->whole ? ACT_CHECK : ACT_TAKE;
    entry->at[PLACE_FILE].act = entry->whole || !is_something(&seen->file) ? ACT_CHECK : ACT_TAKE;
    if (bundle != NULL) {
        entry->at[PLACE_BUNDLE].old.object = seen->bundle;
        entry->at[PLACE_BUNDLE].act = seen->bundle.kind != 0 ? ACT_TAKE : ACT_CHECK;
    }
    return DSD_APP_IMPORT_CHANGE_DONE;
}

dsd_app_import_outcome
dsd_app_import_take_away(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen,
                         const char* bundle) {
    const dsd_app_import_outcome outcome = change_take(change, path, seen, bundle);
    change->broken |= outcome != DSD_APP_IMPORT_CHANGE_DONE;
    return outcome;
}

/* ---- before the lock: what is replaced is kept ---- */

/* Copy the bytes of @p in to @p out, with the permissions @p mode, and sync them, so that a full disk says so now. */
static int
copy_stream(FILE* in, FILE* out, int mode) {
    char buf[16384];
    size_t got = 0;
    while ((got = fread(buf, 1U, sizeof buf, in)) > 0U) {
        if (fwrite(buf, 1U, got, out) != got) {
            return -1;
        }
    }
    const int fd = dsd_fileno(out);
    return !ferror(in) && fflush(out) == 0 && dsd_fchmod(fd, mode) == 0 && dsd_fsync(fd) == 0 ? 0 : -1;
}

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
    FILE* in = dsd_fopen_existing_regular_file(from, "rb");
    if (in == NULL) {
        return -1;
    }
    const int mode = mode_to_keep(in, old);
    FILE* out = mode >= 0 ? dsd_fopen_private(to, "wbx") : NULL;
    int rc = out != NULL ? copy_stream(in, out, mode) : -1;
    if (out != NULL && fclose(out) != 0) {
        rc = -1;
    }
    (void)fclose(in);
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

/* Keep what is at the place @p which of the import @p i, which is to be replaced. */
static dsd_app_import_outcome
place_keep(dsd_app_import_change* change, size_t i, int which) {
    const char* path = change->entries[i].path[which];
    import_place* place = &change->entries[i].at[which];
    if (place->act != ACT_OVER || is_something(&place->kept)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    char kept[CHANGE_PATH_MAX];
    staged_path(change, i, which, 1, kept);
    if (STEP(DSD_APP_IMPORT_STEP_KEEP, path, kept, keep_file(path, kept, &place->old, &place->kept)) != 0) {
        const int error = errno;
        const dsd_app_import_outcome outcome = place_check(change, i, which);
        return outcome == DSD_APP_IMPORT_CHANGE_DONE ? change_trouble(change, path, error) : outcome;
    }
    return DSD_APP_IMPORT_CHANGE_DONE;
}

static dsd_app_import_outcome
change_prepare(dsd_app_import_change* change) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    for (size_t i = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && i < change->count; i++) {
        outcome = place_keep(change, i, PLACE_RECORD);
        if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
            outcome = place_keep(change, i, PLACE_FILE);
        }
        if (outcome == DSD_APP_IMPORT_CHANGE_DONE && change->entries[i].at[PLACE_BUNDLE].act == ACT_NEW) {
            char path[CHANGE_PATH_MAX];
            staged_path(change, i, PLACE_BUNDLE, 0, path);
            if (STEP(DSD_APP_IMPORT_STEP_SYNC, path, "", dsd_sync_tree(path)) != 0) {
                outcome = change_trouble(change, change->entries[i].path[PLACE_BUNDLE], errno);
            }
        }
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
    const char* path = change->entries[i].path[which];
    import_place* place = &change->entries[i].at[which];
    const dsd_app_import_outcome checked = place_check(change, i, which);
    if (checked != DSD_APP_IMPORT_CHANGE_DONE || place->act == ACT_NONE || place->act == ACT_CHECK) {
        return checked;
    }
    char staged[CHANGE_PATH_MAX];
    const int takes = place->act == ACT_TAKE;
    staged_path(change, i, which, takes, staged);
    const char* from = takes ? path : staged;
    const char* to = takes ? staged : path;
    const dsd_file_mark_t* mark = takes ? &place->old : &place->staged;
    if (takes) {
        place->kept = place->old;
    }
    place->moved = MOVE_DONE;
    if (move_one(DSD_APP_IMPORT_STEP_MOVE, which, place->act == ACT_OVER, from, to) == 0) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    const int error = errno;
    /* A network folder can report a move that happened as failed. */
    if (has(from, which, mark)) {
        place->moved = MOVE_NOT_DONE;
    } else if (has(to, which, mark)) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    } else {
        place->moved = MOVE_UNTOLD;
    }
    return error == EEXIST && place->moved == MOVE_NOT_DONE ? DSD_APP_IMPORT_CHANGE_TAKEN
                                                            : change_trouble(change, path, error);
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

/* The move of place_undo(): what was at @p there comes back, over what was put in (@p ours) or to where nothing is, or,
   if nothing @p had been there, what was put in goes back to the change's folder. Whether that worked. */
static int
place_move_back(const dsd_app_import_change* change, size_t i, int which, const char* there, int had, int ours) {
    const dsd_file_mark_t* kept = &change->entries[i].at[which].kept;
    char staged[CHANGE_PATH_MAX];
    dsd_file_mark_t now;
    staged_path(change, i, which, had, staged);
    if (!had) {
        return move_one(DSD_APP_IMPORT_STEP_BACK, which, 0, there, staged) == 0
               || look_at(there, which, &now) == LOOK_NOTHING;
    }
    return has(staged, which, kept)
           && (move_one(DSD_APP_IMPORT_STEP_BACK, which, ours, staged, there) == 0 || has(there, which, kept));
}

/* Whether the move of @p place, of which nobody knows that it happened, or which never began, is to be taken for one
   that did not: @p look and @p now are what is there. */
static int
never_moved(const import_place* place, int which, place_look look, const dsd_file_mark_t* now) {
    if (look == LOOK_NOTHING) {
        return place->moved == MOVE_NOT_DONE || (place->moved == MOVE_UNTOLD && !is_something(&place->old));
    }
    return place->moved != MOVE_DONE && look == LOOK_THERE && is_something(&place->old)
           && same_thing(which, now, &place->old);
}

/* Put the place @p which of the import @p i back as it was; @p bare: only take away what was put there. A file is
   looked at although its own move never began: its record's did. */
static place_back
place_undo(const dsd_app_import_change* change, size_t i, int which, int bare) {
    const char* path = change->entries[i].path[which];
    const import_place* place = &change->entries[i].at[which];
    if (place->act <= ACT_CHECK || (place->moved == MOVE_NOT_DONE && which != PLACE_FILE)) {
        return BACK_DONE;
    }
    dsd_file_mark_t now;
    const place_look look = look_at(path, which, &now);
    const int had = !bare && is_something(&place->old);
    if (look == LOOK_UNTOLD) {
        return BACK_UNTOLD;
    }
    if (never_moved(place, which, look, &now)) {
        return BACK_DONE;
    }
    if (look == LOOK_NOTHING) {
        return !had || place_move_back(change, i, which, path, had, 0) ? BACK_DONE : BACK_GONE;
    }
    if (place->act != ACT_TAKE && look == LOOK_THERE && same_thing(which, &now, &place->staged)) {
        return place_move_back(change, i, which, path, had, 1) ? BACK_DONE : BACK_STAYS;
    }
    return BACK_OTHERS;
}

/* Whether the file and the record that lie in the new bundle of @p entry are what was put in, or it is not there. */
static int
whole_untouched(const import_entry* entry) {
    if (!has(entry->path[PLACE_BUNDLE], PLACE_BUNDLE, &entry->at[PLACE_BUNDLE].staged)) {
        return 1;
    }
    return has(entry->path[PLACE_FILE], PLACE_FILE, &entry->at[PLACE_FILE].staged)
           && has(entry->path[PLACE_RECORD], PLACE_RECORD, &entry->at[PLACE_RECORD].staged);
}

/* Undo the one move of the import @p i, a bundle with its file and record in it. */
static void
entry_undo_whole(dsd_app_import_change* change, size_t i) {
    const import_entry* entry = &change->entries[i];
    import_place* at = change->entries[i].at;
    if (at[PLACE_BUNDLE].moved != MOVE_NOT_DONE) {
        const place_back back =
            entry->takes || whole_untouched(entry) ? place_undo(change, i, PLACE_BUNDLE, 0) : BACK_STAYS;
        at[PLACE_BUNDLE].back = back;
        at[PLACE_RECORD].back = back;
        at[PLACE_FILE].back = entry->takes && !is_something(&at[PLACE_FILE].old) ? BACK_DONE : back;
    }
}

/* Undo what was put in for the import @p i: file, bundle, record, each only when the one before it is gone. */
static void
entry_take_out(dsd_app_import_change* change, size_t i) {
    import_place* at = change->entries[i].at;
    if (at[PLACE_RECORD].moved == MOVE_NOT_DONE) {
        return; /* nothing of it went in */
    }
    const place_back file = place_undo(change, i, PLACE_FILE, 0);
    const int others = file == BACK_OTHERS;
    /* One that came where nothing was, before anything was put there, is nothing to be said. */
    const int came = others && at[PLACE_FILE].moved == MOVE_NOT_DONE && !is_something(&at[PLACE_FILE].old);
    at[PLACE_FILE].back = came ? BACK_DONE : file;
    /* A file that stays needs its bundle, and its record says what it is. A bundle that stays needs a record. */
    const int stays = file == BACK_STAYS || file == BACK_UNTOLD;
    at[PLACE_BUNDLE].back = !stays                                    ? place_undo(change, i, PLACE_BUNDLE, 0)
                            : at[PLACE_BUNDLE].moved != MOVE_NOT_DONE ? BACK_STAYS
                                                                      : BACK_DONE;
    if (stays || at[PLACE_BUNDLE].back != BACK_DONE) {
        at[PLACE_RECORD].back = BACK_STAYS;
        return;
    }
    /* What somebody else put there is their own, and has none: neither the new record nor the old one. */
    const place_back record = place_undo(change, i, PLACE_RECORD, others);
    at[PLACE_RECORD].back = others && record == BACK_DONE && is_something(&at[PLACE_RECORD].old) ? BACK_GONE : record;
}

/* Bring back what was taken away of the import @p i, whose record is still there. */
static void
entry_bring_back(dsd_app_import_change* change, size_t i) {
    import_entry* entry = &change->entries[i];
    import_place* at = entry->at;
    if (at[PLACE_FILE].moved == MOVE_NOT_DONE && at[PLACE_BUNDLE].moved == MOVE_NOT_DONE) {
        return;
    }
    at[PLACE_BUNDLE].back = place_undo(change, i, PLACE_BUNDLE, 0);
    at[PLACE_FILE].back = place_undo(change, i, PLACE_FILE, 0);
    if (at[PLACE_FILE].back == BACK_OTHERS && entry->bundle_name[0] == '\0'
        && place_go(change, i, PLACE_RECORD) == DSD_APP_IMPORT_CHANGE_DONE) {
        at[PLACE_RECORD].back = BACK_GONE;
    }
}

/* ---- what could not be undone, with the mutex given back ---- */

/* Give what the place @p which of the import @p i held a name of its own beside it, and that in @p out; "" when nothing
   of it is there. 1 when nobody can tell whether it got it, else 0. */
static int
place_keep_aside(dsd_app_import_change* change, size_t i, int which, char* out) {
    import_place* place = &change->entries[i].at[which];
    char kept[CHANGE_PATH_MAX];
    char mark[CHANGE_PATH_MAX];
    int untold = 0;
    out[0] = '\0';
    staged_path(change, i, which, 1, kept);
    if (!is_something(&place->kept) || dsd_path_exists_nofollow(kept) == 0) {
        return 0;
    }
    for (int n = 1; n <= 99; n++) {
        const int len = DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s.bak.%d", change->entries[i].path[which], n);
        if (len <= 0 || len >= CHANGE_PATH_MAX) {
            break;
        }
        if (move_one(DSD_APP_IMPORT_STEP_ASIDE, which, 0, kept, out) == 0) {
            return 0;
        }
        const int error = errno;
        const int here = has(kept, which, &place->kept);
        if (!here && has(out, which, &place->kept)) {
            return 0;
        }
        untold = !here;
        if (error != EEXIST || untold) {
            break;
        }
    }
    place->stays = 1;
    change->keeps = 1;
    DSD_SNPRINTF(mark, sizeof mark, "%s%c%s", change->dir, CHANGE_SEPS[0], DSD_MANAGED_STAGING_KEEP);
    if (STEP(DSD_APP_IMPORT_STEP_STAY, mark, "", write_new(mark, "", 0U)) != 0 && dsd_path_exists_nofollow(mark) != 1) {
        LOG_ERROR("Imports: copy %s now: it is removed when the program is started again\n", kept);
    }
    dsd_fsync_parent_dir(mark);
    if (untold) {
        LOG_ERROR("Imports: what was in %s before is in %s or in %s\n", change->entries[i].path[which], out, kept);
    } else {
        DSD_SNPRINTF(out, CHANGE_PATH_MAX, "%s", kept);
    }
    return untold;
}

/* Say, in the log and in @p left, which places of the import @p i are not as they were, and where what was there is. */
static void
entry_left(dsd_app_import_change* change, size_t i, dsd_app_import_left* left) {
    static const char* const k_what[] = {"", "is still what was put in", "is somebody else's by now", "is gone",
                                         "may or may not be what was put in"};
    static const int k_order[PLACE_COUNT] = {PLACE_FILE, PLACE_BUNDLE, PLACE_RECORD};
    const import_entry* entry = &change->entries[i];
    for (int n = 0; n < PLACE_COUNT; n++) {
        /* A bundle first if it has the others in it. */
        const int which = entry->whole && n < 2 ? k_order[1 - n] : k_order[n];
        const place_back back = entry->at[which].back;
        char kept[CHANGE_PATH_MAX];
        if (back == BACK_DONE) {
            continue;
        }
        const int untold = place_keep_aside(change, i, which, kept);
        LOG_ERROR("Imports: a change failed, and %s %s%s%s\n", entry->path[which], k_what[back],
                  kept[0] != '\0' ? "; what it was before is " : "", kept);
        if (left->count++ == 0U) {
            left->untold = back == BACK_UNTOLD || untold;
            DSD_SNPRINTF(left->path, sizeof left->path, "%s", entry->path[which]);
            DSD_SNPRINTF(left->kept, sizeof left->kept, "%s", kept);
        }
    }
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
        dsd_managed_file_lock();
        if (change->entries[n].whole) {
            entry_undo_whole(change, n);
        } else if (change->entries[n].takes) {
            entry_bring_back(change, n);
        } else {
            entry_take_out(change, n);
        }
        dsd_managed_file_unlock();
        entry_left(change, n, left);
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

/* Sync the folder that the name @p path went into or left, unless that was done for the one before (@p last). */
static void
folder_sync(const char* path, char* last) {
    char folder[CHANGE_PATH_MAX];
    folder_path(path, folder_length(path) + 1U, folder);
    if (strcmp(folder, last) != 0) {
        (void)STEP(DSD_APP_IMPORT_STEP_SYNC, folder, "", (dsd_fsync_parent_dir(folder), 0));
        DSD_SNPRINTF(last, CHANGE_PATH_MAX, "%s", folder);
    }
}

static void
change_sync(const dsd_app_import_change* change) {
    char files[CHANGE_PATH_MAX] = "";
    char bundles[CHANGE_PATH_MAX] = "";
    char above[CHANGE_PATH_MAX] = "";
    for (size_t i = 0; i < change->count; i++) {
        const import_entry* entry = &change->entries[i];
        if (!entry->whole) {
            folder_sync(entry->path[PLACE_FILE], files);
        }
        if (entry->bundle_name[0] != '\0') {
            char folder[CHANGE_PATH_MAX];
            folder_sync(entry->path[PLACE_BUNDLE], bundles);
            folder_path(entry->path[PLACE_BUNDLE], folder_length(entry->path[PLACE_BUNDLE]), folder);
            folder_sync(folder, above); /* the folder of the bundles can be new too */
        }
    }
}

/* ---- the commit ---- */

/* Whether every import is where it was, and as it was seen. */
static dsd_app_import_outcome
change_check(dsd_app_import_change* change) {
    dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_DONE;
    for (size_t i = 0; outcome == DSD_APP_IMPORT_CHANGE_DONE && i < change->count; i++) {
        const import_entry* entry = &change->entries[i];
        char name[CHANGE_PATH_MAX];
        /* A folder above it can be a link that leads elsewhere by now, out of the imports and of what was claimed. */
        if (dsd_managed_import_name(entry->path[PLACE_FILE], name, sizeof name) != DSD_MANAGED_IMPORT
            || strcmp(name, entry->name) != 0
            || (entry->bundle_name[0] != '\0'
                && (dsd_managed_import_name(entry->path[PLACE_BUNDLE], name, sizeof name) != DSD_MANAGED_IMPORT
                    || strcmp(name, entry->bundle_name) != 0))) {
            return DSD_APP_IMPORT_CHANGE_CHANGED;
        }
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
            staged_path(change, i, which, 0, staged);
            staged_path(change, i, which, 1, kept);
            if ((is_something(&place->staged) && !has(staged, which, &place->staged))
                || (place->act == ACT_OVER && !has(kept, which, &place->kept))) {
                return change_trouble(change, change->dir, ENOENT);
            }
        }
    }
    return DSD_APP_IMPORT_CHANGE_DONE;
}

/* Take the lock, unless the caller has it (@p locked), if nobody uses what is to be changed. This program's own session
   may use a file that is replaced, but none that is taken away. */
static dsd_app_import_outcome
change_claim(const dsd_app_import_change* change, int locked, dsd_file_lock** claim) {
    /* First what is taken away, or, with the lock, all of it, then the rest. */
    const char** paths = (const char**)calloc((size_t)PLACE_COUNT * change->count, sizeof *paths);
    if (paths == NULL) {
        return DSD_APP_IMPORT_CHANGE_FAILED;
    }
    size_t all = 0;
    size_t asked = 0;
    for (int first = 1; first >= 0; first--) {
        for (size_t i = 0; i < change->count; i++) {
            const import_entry* entry = &change->entries[i];
            for (int which = 0; (locked || entry->takes) == first && which < PLACE_COUNT; which++) {
                paths[all] = entry->path[which];
                all += entry->path[which][0] != '\0' ? 1U : 0U;
            }
        }
        asked = first ? all : asked;
    }
    int free_now = STEP(DSD_APP_IMPORT_STEP_LOCK, "", "",
                        locked || dsd_managed_claim(paths, all, claim) == DSD_MANAGED_OK ? 0 : -1)
                   == 0;
    if (!free_now || dsd_managed_in_use(paths, asked)) {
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
    if (outcome == DSD_APP_IMPORT_CHANGE_FAILED) {
        change->broken = 1;
        LOG_ERROR("Imports: a change failed at %s: %s\n", change->trouble != NULL ? change->trouble : "its start",
                  strerror(change->trouble != NULL ? change->error : ENOMEM));
    }
    if (change->broken) {
        change_discard(change);
    }
    return outcome;
}

dsd_app_import_outcome
dsd_app_import_commit(dsd_app_import_change* change, dsd_app_import_left* left) {
    return change_commit(change, 0, left);
}

dsd_app_import_outcome
dsd_app_import_commit_locked(dsd_app_import_change* change, dsd_app_import_left* left) {
    return change_commit(change, 1, left);
}
