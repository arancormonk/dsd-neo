// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* All imports with their records, and an import put in or taken away with what its record says
   (<dsd-neo/app_control/import_list.h>). */

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_name.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define LIST_SEP  "\\"
#define LIST_SEPS "\\/"
#else
#define LIST_SEP  "/"
#define LIST_SEPS "/"
#endif

#define LIST_WAIT_NS (250ULL * 1000000ULL)         /* for the lock */
#define LIST_BUNDLES "imports/bundles/"            /* as dsd_managed_import_name() has it */
#define LIST_ID_MAX  256                           /* a folder's name */
#define LIST_ROOM    (DSD_APP_IMPORT_PATH_MAX + 4) /* of a path with ".rr" */

/* ---- one import ---- */

/* Whether the last look or open said that nothing is there. */
static int
is_absent(int error) {
    return error == ENOENT || error == ENOTDIR;
}

static const char*
leaf_of(const char* path) {
    const char* leaf = path;
    for (const char* p = path; *p != '\0'; p++) {
        leaf = strchr(LIST_SEPS, *p) != NULL ? p + 1 : leaf;
    }
    return leaf;
}

/* The folder of the bundle @p id in the config folder @p config. */
static int
bundle_path(const char* config, const char* id, char* out, size_t size) {
    const int n = DSD_SNPRINTF(out, size, "%s" LIST_SEP "imports" LIST_SEP "bundles" LIST_SEP "%s", config, id);
    return n > 0 && (size_t)n < size ? 0 : -1;
}

/* Which bundle @p path lies in, "" for one right in imports, in @p id[LIST_ID_MAX]. 1 when it is at neither place
   or has a name that no import can have: none is looked for there. -1 when nobody can tell. */
static int
bundle_around(const char* path, char* id) {
    char name[LIST_ROOM];
    id[0] = '\0';
    const dsd_managed_place place = dsd_managed_import_name(path, name, sizeof name);
    if (place != DSD_MANAGED_IMPORT) {
        return place == DSD_MANAGED_UNTOLD ? -1 : 1;
    }
    if (strrchr(name, '/')[1] == '.' || dsd_import_name_has_bad_end(name)) {
        return 1;
    }
    const size_t len = sizeof LIST_BUNDLES - 1U;
    if (strncmp(name, LIST_BUNDLES, len) != 0) {
        return strchr(name + sizeof "imports", '/') == NULL ? 0 : 1;
    }
    const char* end = strchr(name + len, '/');
    if (end == NULL || end == name + len || strchr(end + 1, '/') != NULL || (size_t)(end - name) - len >= LIST_ID_MAX) {
        return 1;
    }
    DSD_SNPRINTF(id, LIST_ID_MAX, "%.*s", (int)((size_t)(end - name) - len), name + len);
    return 0;
}

typedef enum {
    RECORD_NONE,
    RECORD_READ,
    RECORD_NOT_UNDERSTOOD,
    RECORD_UNTOLD, /* it cannot be opened or read, or nobody can tell whether there is one */
} record_look;

/* Read the record @p path to @p out. */
static record_look
record_read(const char* path, dsd_app_import_entry* out) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        if (is_absent(errno)) {
            return RECORD_NONE; /* one that comes now is another's, and is not seen */
        }
        (void)dsd_path_file_mark(path, &out->seen.record);
        return RECORD_UNTOLD;
    }
    record_look look = RECORD_UNTOLD;
    if (dsd_file_stream_mark(fp, &out->seen.record) == 0) {
        look = dsd_import_record_read_stream(fp, &out->record) == 0 ? RECORD_READ
               : ferror(fp)                                         ? RECORD_UNTOLD
                                                                    : RECORD_NOT_UNDERSTOOD;
    }
    (void)fclose(fp);
    return look;
}

/* The folder of the bundle @p id, "" for none, as @p out: nothing unless it is a real one. */
static void
bundle_look(const char* config, const char* id, dsd_file_object_t* out) {
    char path[LIST_ROOM];
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (id[0] != '\0' && bundle_path(config, id, path, sizeof path) == 0 && dsd_path_type_nofollow(path, &type) == 1
        && type == DSD_PATH_TYPE_DIR) {
        (void)dsd_path_object(path, out);
    }
}

/* dsd_app_import_read() of a file of the config folder @p config that lies in the bundle @p around, "" for none.
   Whether it is UNREADABLE for a reason that lies outside of the import, so that another look may read it. */
static int
entry_read(const char* config, const char* path, const char* around, dsd_app_import_entry* out) {
    char beside[LIST_ROOM];
    DSD_MEMSET(out, 0, sizeof *out);
    out->state = DSD_APP_IMPORT_UNREADABLE;
    const int n = DSD_SNPRINTF(out->path, sizeof out->path, "%s", path);
    if (n <= 0 || (size_t)n >= sizeof out->path) {
        out->path[0] = '\0'; /* cut it would be another file's */
        return 0;
    }
    DSD_SNPRINTF(beside, sizeof beside, "%s.rr", path);
    const record_look record = record_read(beside, out);
    const int has_file = dsd_path_file_mark(path, &out->seen.file) == 0;
    const int gone = !has_file && is_absent(errno);
    const char* id = around[0] != '\0' ? around : out->record.bundle;
    bundle_look(config, id, &out->seen.bundle);
    if (record == RECORD_NONE) {
        out->state = DSD_APP_IMPORT_NO_RECORD;
    } else if (record == RECORD_READ && strcmp(id, out->record.bundle) == 0 && (has_file || gone)) {
        out->state = has_file ? DSD_APP_IMPORT_VALID : DSD_APP_IMPORT_FILE_GONE;
    }
    return (record == RECORD_UNTOLD && dsd_path_may_open_later(beside))
           || (!has_file && !gone && dsd_path_may_open_later(path));
}

dsd_app_import_state
dsd_app_import_read(const char* path, dsd_app_import_entry* out) {
    char around[LIST_ID_MAX];
    const int place = bundle_around(path, around);
    if (place > 0) { /* whatever is beside it, no import is there */
        DSD_MEMSET(out, 0, sizeof *out);
        DSD_SNPRINTF(out->path, sizeof out->path, "%s", path);
        out->state = DSD_APP_IMPORT_NO_RECORD;
        return out->state;
    }
    (void)entry_read(dsd_managed_config_dir(), path, around, out);
    if (place < 0) {
        out->state = DSD_APP_IMPORT_UNREADABLE; /* it can be in a bundle */
    }
    return out->state;
}

const char*
dsd_app_import_shown_name(const dsd_app_import_entry* entry) {
    return entry->record.name[0] != '\0' ? entry->record.name : leaf_of(entry->path);
}

/* ---- all of them ---- */

/* The walk through one folder, @p dir, for the bundle @p around. */
typedef struct {
    const char* config; /* the config folder */
    const char* dir;
    const char* around;
    int all_or_none; /* give up at an import that another look may read */
    dsd_app_import_list* list;
    size_t capacity;
    int error; /* why it was given up; 0: it was not */
} list_walk;

/* Whether @p name is that of a record beside a file that can be an import (import_change.c refuses the others). */
static int
is_record_name(const char* name) {
    const size_t len = strlen(name);
    if (len < 4U || name[0] == '.' || dsd_strcasecmp(name + len - 3U, ".rr") != 0) {
        return 0;
    }
    const char last = name[len - 4U];
    return last != '.' && last != ' ' && (len < 7U || dsd_strncasecmp(name + len - 6U, ".rr", 3U) != 0);
}

/* Room for one more; NULL without memory. */
static dsd_app_import_entry*
list_grow(list_walk* walk) {
    dsd_app_import_list* list = walk->list;
    if (list->count == walk->capacity) {
        const size_t capacity = walk->capacity > 0U ? 2U * walk->capacity : 64U;
        dsd_app_import_entry* grown = (dsd_app_import_entry*)realloc(list->entries, capacity * sizeof *grown);
        if (grown == NULL) {
            return NULL;
        }
        list->entries = grown;
        walk->capacity = capacity;
    }
    return &list->entries[list->count];
}

static int
list_record(const char* name, void* user) {
    list_walk* walk = (list_walk*)user;
    char path[DSD_APP_IMPORT_PATH_MAX];
    if (!is_record_name(name)) {
        return 0;
    }
    const int n = DSD_SNPRINTF(path, sizeof path, "%s" LIST_SEP "%.*s", walk->dir, (int)(strlen(name) - 3U), name);
    dsd_app_import_entry* entry = n > 0 && (size_t)n < sizeof path - 3U ? list_grow(walk) : NULL;
    if (entry == NULL) {
        walk->error = n > 0 && (size_t)n < sizeof path - 3U ? ENOMEM : ENAMETOOLONG;
        return 1;
    }
    if (entry_read(walk->config, path, walk->around, entry) && walk->all_or_none) {
        LOG_ERROR("Imports: %s or its record cannot be read now\n", path);
        walk->error = EAGAIN;
        return 1;
    }
    walk->list->count +=
        entry->state != DSD_APP_IMPORT_NO_RECORD ? 1U : 0U; /* gone since, or spelled in another case */
    return 0;
}

static int list_bundle(const char* name, void* user);

/* Hand each name in the folder walk->dir, which was there, to @p each. 0, or -1 with walk->error. */
static int
folder_walk(list_walk* walk, dsd_dir_list_cb each) {
    int rc = dsd_dir_list_all(walk->dir, each, walk);
    if (rc != 0 && errno == EILSEQ && each != list_bundle) {
        /* Windows, with somebody's file that no path can name: all files but such. Those handed out are dropped as
           doubles. */
        rc = dsd_dir_list(walk->dir, each, walk);
    }
    if (rc != 0) {
        walk->error = errno;
    }
    return walk->error == 0 ? 0 : -1;
}

/* The imports in the bundle @p name of the folder that is walked through. */
static int
list_bundle(const char* name, void* user) {
    list_walk* walk = (list_walk*)user;
    char dir[DSD_APP_IMPORT_PATH_MAX];
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (name[0] == '.') {
        return 0;
    }
    errno = ENAMETOOLONG;
    const int there = bundle_path(walk->config, name, dir, sizeof dir) == 0 ? dsd_path_type_nofollow(dir, &type) : -1;
    if (there < 0) {
        walk->error = errno;
    }
    if (there != 1 || type != DSD_PATH_TYPE_DIR) {
        return there < 0;
    }
    list_walk inside = *walk;
    inside.dir = dir;
    inside.around = name;
    (void)folder_walk(&inside, list_record);
    walk->capacity = inside.capacity;
    walk->error = inside.error;
    return walk->error != 0;
}

/* By the path, and of one path the most doubtful first: one that cannot be read, then one whose file is there. */
static int
path_order(const void* a, const void* b) {
    const dsd_app_import_entry* one = (const dsd_app_import_entry*)a;
    const dsd_app_import_entry* other = (const dsd_app_import_entry*)b;
    const int order = strcmp(one->path, other->path);
    const int doubt = (other->state == DSD_APP_IMPORT_UNREADABLE) - (one->state == DSD_APP_IMPORT_UNREADABLE);
    return order != 0 ? order : doubt != 0 ? doubt : (int)one->state - (int)other->state;
}

/* Those that can be shown first, and each kind by its path. */
static int
entry_order(const void* a, const void* b) {
    const dsd_app_import_entry* one = (const dsd_app_import_entry*)a;
    const dsd_app_import_entry* other = (const dsd_app_import_entry*)b;
    const int gone = (one->state == DSD_APP_IMPORT_FILE_GONE) - (other->state == DSD_APP_IMPORT_FILE_GONE);
    return gone != 0 ? gone : strcmp(one->path, other->path);
}

static void
list_sort(dsd_app_import_list* list) {
    if (list->count == 0U) {
        return;
    }
    qsort(list->entries, list->count, sizeof *list->entries, path_order);
    /* A folder that knows "a.rr" and "a.RR" apart has both, and the first one was read for each. */
    size_t kept = 1;
    for (size_t i = 1; i < list->count; i++) {
        if (strcmp(list->entries[i].path, list->entries[kept - 1U].path) != 0) {
            if (i != kept) {
                list->entries[kept] = list->entries[i];
            }
            kept++;
        }
    }
    list->count = kept;
    qsort(list->entries, list->count, sizeof *list->entries, entry_order);
    while (list->count > 0U && list->entries[list->count - 1U].state == DSD_APP_IMPORT_FILE_GONE) {
        list->count--;
        list->gone++;
    }
}

/* Read everything. 0, or -1 with walk->error and walk->dir. */
static int
list_walk_all(list_walk* walk, char* dir, size_t size) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    DSD_SNPRINTF(dir, size, "%s" LIST_SEP "imports", walk->config);
    walk->dir = dir;
    if (walk->config[0] == '\0') { /* it is not known which one that is */
        walk->error = ENOENT;
        return -1;
    }
    int there = dsd_path_exists_nofollow(dir);
    if (there == 0 && dsd_path_exists_nofollow(walk->config) == 1) {
        return 0; /* never made */
    }
    if (there == 1) {
        if (folder_walk(walk, list_record) != 0) {
            return -1;
        }
        DSD_SNPRINTF(dir, size, "%s" LIST_SEP "imports" LIST_SEP "bundles", walk->config);
        there = dsd_path_type_nofollow(dir, &type);
        if (there >= 0) {
            return there == 1 && type == DSD_PATH_TYPE_DIR ? folder_walk(walk, list_bundle) : 0;
        }
    }
    walk->error = errno;
    return -1;
}

/* The list of the config folder @p config, "" for one that is not known, whose imports the caller keeps as they are.
   Gives @p lock back once all is read. @p all_or_none: as in list_walk. */
static dsd_app_imports_answer
list_read(const char* config, dsd_file_lock* lock, int all_or_none, dsd_app_import_list* out) {
    char dir[LIST_ROOM * 2];
    char imports[LIST_ROOM];
    dsd_file_object_t before;
    dsd_file_object_t after;
    list_walk walk = {
        .config = config, .dir = "", .around = "", .all_or_none = all_or_none, .list = out, .capacity = 0U, .error = 0};
    DSD_SNPRINTF(imports, sizeof imports, "%s" LIST_SEP "imports", config);
    const int known = dsd_path_object(imports, &before) == 0;
    int rc = list_walk_all(&walk, dir, sizeof dir);
    if (rc == 0 && known && (dsd_path_object(imports, &after) != 0 || dsd_file_object_same(&before, &after) != 1)) {
        /* Somebody moved it away meanwhile: a file that was not found then is no sign that there is none. */
        walk.dir = imports;
        walk.error = ENOENT;
        rc = -1;
    }
    dsd_file_lock_release(lock);
    if (rc != 0) {
        LOG_ERROR("Imports: %s cannot be listed: %s\n", walk.dir, strerror(walk.error));
        dsd_app_import_list_free(out);
        return DSD_APP_IMPORTS_FAILED;
    }
    list_sort(out);
    return DSD_APP_IMPORTS_READ;
}

dsd_app_imports_answer
dsd_app_import_list_read(dsd_app_import_list* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (dsd_managed_is_decoding()) {
        LOG_ERROR("Imports: not listed by the thread that decodes\n");
        return DSD_APP_IMPORTS_FAILED;
    }
    dsd_file_lock* lock = NULL;
    const dsd_managed_status status = dsd_managed_lock(1, dsd_realtime_mono_ns() + LIST_WAIT_NS, &lock);
    if (status != DSD_MANAGED_OK) {
        LOG_WARN("WARNING: Imports: the list is %s\n", dsd_managed_refusal());
        return status == DSD_MANAGED_BUSY ? DSD_APP_IMPORTS_BUSY : DSD_APP_IMPORTS_FAILED;
    }
    return list_read(dsd_managed_config_dir(), lock, 0, out);
}

dsd_app_imports_answer
dsd_app_import_list_read_in(const char* config_dir, dsd_app_import_list* out) {
    char config[DSD_APP_IMPORT_PATH_MAX];
    DSD_MEMSET(out, 0, sizeof *out);
    if (dsd_path_canonical(config_dir, config, sizeof config) != 0) {
        LOG_ERROR("Imports: %s cannot be listed: %s\n", config_dir, strerror(errno));
        return DSD_APP_IMPORTS_FAILED;
    }
    return list_read(config, NULL, 1, out);
}

void
dsd_app_import_list_free(dsd_app_import_list* list) {
    free(list->entries);
    DSD_MEMSET(list, 0, sizeof *list);
}

/* Whether @p a and @p b are in one folder, as the paths are spelled. */
static int
one_folder(const char* a, const char* b) {
    const size_t len = (size_t)(leaf_of(a) - a);
    return (size_t)(leaf_of(b) - b) == len && strncmp(a, b, len) == 0;
}

/* The place before @p at of the half that makes a pair with @p entries[at], which has @p stem; @p at for none. */
static size_t
other_half(const dsd_app_import_entry* entries, size_t at, const char* stem, const size_t* other) {
    const dsd_rr_provenance* rr = &entries[at].record.rr;
    for (size_t i = at; i > 0U; i--) {
        const dsd_app_import_entry* before = &entries[i - 1U];
        char its_stem[DSD_APP_IMPORT_STEM_MAX];
        int is_chan = 0;
        /* What costs nothing to ask comes first: there can be thousands of one system. */
        if (before->state == DSD_APP_IMPORT_VALID && other[i - 1U] == i - 1U && before->record.rr.sid == rr->sid
            && strcmp(before->record.rr.kind, rr->kind) != 0 && one_folder(before->path, entries[at].path)
            && dsd_app_import_half_of(before->path, &before->record.rr, &is_chan, its_stem, sizeof its_stem) == 0
            && strcmp(its_stem, stem) == 0) {
            return i - 1U;
        }
    }
    return at;
}

void
dsd_app_import_pairs(const dsd_app_import_entry* entries, size_t count, size_t* other) {
    for (size_t i = 0; i < count; i++) {
        char stem[DSD_APP_IMPORT_STEM_MAX];
        int is_chan = 0;
        other[i] = i;
        if (entries[i].state == DSD_APP_IMPORT_VALID
            && dsd_app_import_half_of(entries[i].path, &entries[i].record.rr, &is_chan, stem, sizeof stem) == 0) {
            other[i] = other_half(entries, i, stem, other);
            other[other[i]] = i;
        }
    }
}

/* ---- a change ---- */

/* Why @p record cannot go over @p there, NULL for nothing, in the bundle @p around, "" for none, where the folder that
   @p there names is still there, @p stays. NULL: it can. */
static const char*
bundle_trouble(const dsd_app_import_entry* there, int stays, const char* around, const dsd_import_record* record,
               const char* revision) {
    if (around[0] != '\0' && strcmp(around, record->bundle) != 0) {
        return "is in a bundle that its record does not name";
    }
    if (there != NULL && there->record.bundle[0] != '\0' && strcmp(there->record.bundle, record->bundle) != 0) {
        return "would lose its bundle";
    }
    if (revision == NULL) {
        return NULL;
    }
    if (!stays) {
        return "has no bundle for a revision";
    }
    /* ".." would lead to another bundle. */
    return revision[0] == '\0' || revision[0] == '.' || strpbrk(revision, "/\\") != NULL
               ? "cannot have a revision of that name"
               : NULL;
}

/* The folder to put in for @p record, in @p out[LIST_ROOM]: a new bundle, a revision in the one that @p stays, or ""
   for none. 0; -1 when its path is too long. */
static int
bundle_to_make(const dsd_import_record* record, int stays, const char* revision, char* out) {
    char below[LIST_ID_MAX * 2];
    out[0] = '\0';
    if (record->bundle[0] == '\0' || (stays && revision == NULL)) {
        return 0;
    }
    const int n =
        DSD_SNPRINTF(below, sizeof below, "%s%s%s", record->bundle, stays ? LIST_SEP : "", stays ? revision : "");
    return n > 0 && (size_t)n < sizeof below ? bundle_path(dsd_managed_config_dir(), below, out, LIST_ROOM) : -1;
}

/* Say why the import @p path cannot be in @p change, and end that as dsd_app_import_put() does when it refuses one:
   with nothing to put in it does. */
static dsd_app_import_outcome
change_refuse(dsd_app_import_change* change, const char* path, const char* why, dsd_app_import_outcome outcome) {
    dsd_app_import_seen nothing;
    const dsd_app_import_content none = {.text = NULL, .len = 0U, .record = NULL, .bundle = NULL};
    DSD_MEMSET(&nothing, 0, sizeof nothing);
    LOG_ERROR("Imports: %s %s\n", path, why);
    (void)dsd_app_import_put(change, path, &nothing, &none);
    return outcome;
}

dsd_app_import_outcome
dsd_app_import_put_record(dsd_app_import_change* change, const char* path, const dsd_app_import_entry* there,
                          const dsd_app_import_wanted* wanted) {
    char around[LIST_ID_MAX];
    char bundle[LIST_ROOM];
    char text[DSD_IMPORT_RECORD_TEXT_MAX];
    if (there != NULL && there->state == DSD_APP_IMPORT_UNREADABLE) {
        return change_refuse(change, path, "cannot be read, so nobody knows what it has", DSD_APP_IMPORT_CHANGE_TAKEN);
    }
    if (bundle_around(path, around) != 0) { /* or nobody can tell */
        return change_refuse(change, path, "is not where an import is looked for", DSD_APP_IMPORT_CHANGE_FAILED);
    }
    const int stays = there != NULL && there->record.bundle[0] != '\0' && there->seen.bundle.kind != 0;
    const char* why = bundle_trouble(there, stays, around, wanted->record, wanted->revision);
    if (why == NULL && bundle_to_make(wanted->record, stays, wanted->revision, bundle) != 0) {
        why = "has a bundle with too long a path";
    }
    if (why != NULL) {
        return change_refuse(change, path, why, DSD_APP_IMPORT_CHANGE_FAILED);
    }
    dsd_import_record record = *wanted->record;
    if (strcmp(record.name, leaf_of(path)) == 0) {
        record.name[0] = '\0';
    }
    if (dsd_import_record_text(&record, text, sizeof text) != 0) {
        return change_refuse(change, path, "has a record that cannot be written", DSD_APP_IMPORT_CHANGE_FAILED);
    }
    dsd_app_import_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    if (there != NULL) {
        seen = there->seen;
        DSD_MEMSET(&seen.bundle, 0, sizeof seen.bundle); /* that stays; what is put in is a folder of its own */
    }
    const dsd_app_import_content content = {
        .text = wanted->text, .len = wanted->len, .record = text, .bundle = bundle[0] != '\0' ? bundle : NULL};
    return dsd_app_import_put(change, path, &seen, &content);
}

/* Whether it is certain that @p entry, UNREADABLE and in the bundle @p around, "" for none, names no bundle that would
   be left behind: its record is read again, and is the same one, and still not understood. */
static int
is_known(const dsd_app_import_entry* entry, const char* around) {
    char record[LIST_ROOM];
    dsd_app_import_entry now;
    if (entry->record.rr.kind[0] != '\0') {
        return entry->record.bundle[0] == '\0' || strcmp(entry->record.bundle, around) == 0;
    }
    DSD_SNPRINTF(record, sizeof record, "%s.rr", entry->path);
    return record_read(record, &now) == RECORD_NOT_UNDERSTOOD
           && dsd_file_mark_same(&now.seen.record, &entry->seen.record);
}

dsd_app_import_outcome
dsd_app_import_take_away_entry(dsd_app_import_change* change, const dsd_app_import_entry* entry) {
    char around[LIST_ID_MAX];
    char bundle[LIST_ROOM];
    if (bundle_around(entry->path, around) != 0) { /* or nobody can tell */
        return change_refuse(change, entry->path, "is not where an import is looked for", DSD_APP_IMPORT_CHANGE_FAILED);
    }
    if (entry->state == DSD_APP_IMPORT_UNREADABLE && !is_known(entry, around)) {
        return change_refuse(change, entry->path, "has to be read again", DSD_APP_IMPORT_CHANGE_CHANGED);
    }
    const char* id = around[0] != '\0' ? around : entry->record.bundle;
    if (id[0] != '\0' && bundle_path(dsd_managed_config_dir(), id, bundle, sizeof bundle) != 0) {
        return change_refuse(change, entry->path, "has too long a path", DSD_APP_IMPORT_CHANGE_FAILED);
    }
    return dsd_app_import_take_away(change, entry->path, &entry->seen, id[0] != '\0' ? bundle : NULL);
}
