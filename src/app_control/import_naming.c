// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Free names for new imports (<dsd-neo/app_control/import_naming.h>). */

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define NAMING_SEP  "\\"
#define NAMING_SEPS "\\/"
#else
#define NAMING_SEP  "/"
#define NAMING_SEPS "/"
#endif

#define NAMING_NUMBERS    9999
#define NAMING_ENDING_MAX 32   /* bytes of a file's ending */
#define NAMING_ROOM       1024 /* of a name that is asked for */

struct dsd_app_import_names {
    char** taken; /* in order, with small letters for A to Z */
    size_t count;
    size_t capacity;
    int broken;                          /* one is missing: there was no memory */
    int no_probe;                        /* there can be none */
    char probe[DSD_APP_IMPORT_PATH_MAX]; /* see probe_note() */
};

/* ---- the names that are taken ---- */

/* Where @p key is in names->taken, or would be. */
static size_t
taken_find(const dsd_app_import_names* names, const char* key, int* found) {
    size_t low = 0;
    size_t high = names->count;
    *found = 0;
    while (low < high) {
        const size_t at = low + (high - low) / 2U;
        const int order = dsd_strcasecmp(names->taken[at], key);
        if (order == 0) {
            *found = 1;
            return at;
        }
        if (order < 0) {
            low = at + 1U;
        } else {
            high = at;
        }
    }
    return low;
}

static int
is_taken(const dsd_app_import_names* names, const char* key) {
    int found = 0;
    (void)taken_find(names, key, &found);
    return found;
}

static int
taken_room(dsd_app_import_names* names) {
    if (names->count < names->capacity) {
        return 0;
    }
    const size_t capacity = names->capacity > 0U ? 2U * names->capacity : 64U;
    char** grown = (char**)realloc((void*)names->taken, capacity * sizeof *grown);
    if (grown == NULL) {
        return -1;
    }
    names->taken = grown;
    names->capacity = capacity;
    return 0;
}

static void
taken_note(dsd_app_import_names* names, const char* name) {
    int found = 0;
    const size_t at = taken_find(names, name, &found);
    if (found) {
        return;
    }
    const size_t size = strlen(name) + 1U;
    char* copy = taken_room(names) == 0 ? (char*)malloc(size) : NULL;
    if (copy == NULL) {
        names->broken = 1;
        return;
    }
    DSD_MEMCPY(copy, name, size);
    DSD_MEMMOVE((void*)&names->taken[at + 1U], (const void*)&names->taken[at],
                (names->count - at) * sizeof *names->taken);
    names->taken[at] = copy;
    names->count++;
}

/* Whether two names are one is the file system's to say: Windows and macOS take capital and small letters of any script
   for one, macOS also an accent written in two ways. For what lies in `imports` it is asked there. For a name whose
   file is not there it is asked in a folder of its own on the same disk, with an empty file for each such name; only
   names with letters beyond ASCII need that. */
static void
probe_note(dsd_app_import_names* names, const char* name) {
    char path[DSD_APP_IMPORT_PATH_MAX + 260];
    size_t i = 0;
    while (name[i] != '\0' && (unsigned char)name[i] < 0x80U) {
        i++;
    }
    if (name[i] == '\0' || names->no_probe) {
        return;
    }
    if (names->probe[0] == '\0' && dsd_managed_staging_dir(names->probe, sizeof names->probe) != 0) {
        names->probe[0] = '\0';
        names->no_probe = 1; /* nor can anything be put in then */
        return;
    }
    const int n = DSD_SNPRINTF(path, sizeof path, "%s" NAMING_SEP "%s", names->probe, name);
    FILE* fp = n > 0 && (size_t)n < sizeof path ? dsd_fopen_private(path, "wbx") : NULL;
    if (fp != NULL) {
        (void)fclose(fp);
    }
}

static int
probe_has(const dsd_app_import_names* names, const char* name) {
    char path[DSD_APP_IMPORT_PATH_MAX + 260];
    DSD_SNPRINTF(path, sizeof path, "%s" NAMING_SEP "%s", names->probe, name);
    return names->probe[0] != '\0' && dsd_path_exists_nofollow(path) != 0;
}

/* A name that is taken though no file has it. */
static void
absent_note(dsd_app_import_names* names, const char* name) {
    taken_note(names, name);
    probe_note(names, name);
}

/* ---- what is there ---- */

typedef struct {
    dsd_app_import_names* names;
    const dsd_app_import_list* list;
} names_walk;

static const char*
leaf_of(const char* path) {
    const char* leaf = path;
    for (const char* p = path; *p != '\0'; p++) {
        leaf = strchr(NAMING_SEPS, *p) != NULL ? p + 1 : leaf;
    }
    return leaf;
}

static int
ends_as_record(const char* name) {
    const size_t len = strlen(name);
    return len >= 3U && dsd_strcasecmp(name + len - 3U, ".rr") == 0;
}

/* Whether @p name is the record of an import whose file is gone: free_at() says whether that takes a name. */
static int
is_left_record(const dsd_app_import_list* list, const char* name) {
    const size_t len = strlen(name);
    if (!ends_as_record(name)) {
        return 0;
    }
    for (size_t i = list->count; i < list->count + list->gone; i++) {
        const char* leaf = leaf_of(list->entries[i].path);
        if (strlen(leaf) == len - 3U && strncmp(leaf, name, len - 3U) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
names_entry(const char* name, void* user) {
    names_walk* walk = (names_walk*)user;
    if (!is_left_record(walk->list, name)) {
        taken_note(walk->names, name);
    }
    return walk->names->broken;
}

/* Note every name in `imports`. 0, or why that cannot be. */
static int
names_walk_all(dsd_app_import_names* names, const dsd_app_import_list* list) {
    char dir[NAMING_ROOM * 2];
    names_walk walk = {names, list};
    DSD_SNPRINTF(dir, sizeof dir, "%s" NAMING_SEP "imports", dsd_managed_config_dir());
    const int error = dsd_dir_list_all(dir, names_entry, &walk) == 0 ? 0 : errno;
    if (names->broken) {
        return ENOMEM;
    }
    /* A name that has no UTF-8 form ends the walk early on Windows. What is missing here then is found by free_at(). */
    return error == EILSEQ || (error == ENOENT && dsd_path_exists_nofollow(dir) == 0) ? 0 : error;
}

dsd_app_imports_answer
dsd_app_import_names_read(dsd_app_import_names** out) {
    dsd_app_import_list list;
    *out = NULL;
    const dsd_app_imports_answer answer = dsd_app_import_list_read(&list);
    if (answer != DSD_APP_IMPORTS_READ) {
        return answer;
    }
    dsd_app_import_names* names = (dsd_app_import_names*)calloc(1U, sizeof *names);
    const int error = names != NULL ? names_walk_all(names, &list) : ENOMEM;
    dsd_app_import_list_free(&list);
    if (error != 0) {
        LOG_ERROR("Imports: the names in use cannot be read: %s\n", strerror(error));
        dsd_app_import_names_free(names);
        return DSD_APP_IMPORTS_FAILED;
    }
    *out = names;
    return DSD_APP_IMPORTS_READ;
}

/* Take the name of @p path if it is right in the imports. Of one that nobody can place the name is taken as well. */
static void
names_add_one(dsd_app_import_names* names, const char* path) {
    char name[NAMING_ROOM * 2];
    const dsd_managed_place place = dsd_managed_import_name(path, name, sizeof name);
    const char* leaf = name + sizeof "imports";
    if (place == DSD_MANAGED_UNTOLD) {
        leaf = leaf_of(path);
    } else if (place != DSD_MANAGED_IMPORT || strchr(leaf, '/') != NULL) {
        return;
    }
    absent_note(names, leaf);
}

int
dsd_app_import_names_add(dsd_app_import_names* names, const char* path) {
    char opened[NAMING_ROOM * 2];
    names_add_one(names, path);
    if (dsd_path_expand_user(path, opened, sizeof opened) == 0 && strcmp(opened, path) != 0) {
        names_add_one(names, opened);
    }
    return names->broken ? -1 : 0;
}

void
dsd_app_import_names_free(dsd_app_import_names* names) {
    if (names == NULL) {
        return;
    }
    if (names->probe[0] != '\0' && dsd_remove_tree(names->probe) != 0) {
        LOG_WARN("WARNING: Imports: the temporary folder %s could not be removed: %s\n", names->probe, strerror(errno));
    }
    for (size_t i = 0; i < names->count; i++) {
        free(names->taken[i]);
    }
    free((void*)names->taken);
    free(names);
}

/* ---- a new name ---- */

/* The length of @p text without the dots and blanks at its end, which Windows leaves out. */
static size_t
trimmed_length(const char* text, size_t len) {
    while (len > 0U && (text[len - 1U] == '.' || text[len - 1U] == ' ')) {
        len--;
    }
    return len;
}

/* Whether the @p len bytes at @p text are one of the @p count texts @p of, in any case of letters. */
static int
is_one_of(const char* text, size_t len, const char* const* of, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strlen(of[i]) == len && dsd_strncasecmp(text, of[i], len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Whether Windows takes a file @p name for a device: CON and the like, whatever follows after a dot. */
static int
is_device(const char* name) {
    static const char* const k_devices[] = {"CON", "PRN", "AUX", "NUL"};
    static const char* const k_numbered[] = {"COM", "LPT"};
    static const char* const k_numbers[] = {"0", "1", "2", "3",        "4",        "5",       "6",
                                            "7", "8", "9", "\xC2\xB9", "\xC2\xB2", "\xC2\xB3"};
    const size_t len = trimmed_length(name, strcspn(name, "."));
    if (len <= 3U) {
        return is_one_of(name, len, k_devices, sizeof k_devices / sizeof k_devices[0]);
    }
    return is_one_of(name, 3U, k_numbered, sizeof k_numbered / sizeof k_numbered[0])
           && is_one_of(name + 3, len - 3U, k_numbers, sizeof k_numbers / sizeof k_numbers[0]);
}

/* @p wanted as every system can have it, in @p out[NAMING_ROOM]. */
static void
name_clean(const char* wanted, char* out) {
    size_t len = 1; /* after a "_" that may be needed */
    out[0] = '_';
    wanted += strspn(wanted, " ");
    const size_t size = strlen(wanted);
    for (size_t i = 0; i < size && len + 4U < NAMING_ROOM;) {
        const size_t n = dsd_utf8_sequence_len(wanted + i, size - i);
        const unsigned char c = (unsigned char)wanted[i];
        if (n > 1U) {
            DSD_MEMCPY(out + len, wanted + i, n);
            len += n;
        } else {
            out[len++] = n == 0U || c < 0x20U || c == 0x7FU || strchr("<>:\"/\\|?*$", (int)c) != NULL ? '_' : (char)c;
        }
        i += n > 0U ? n : 1U;
    }
    len = trimmed_length(out, len);
    out[len] = '\0';
    if (len <= 1U) {
        DSD_SNPRINTF(out, NAMING_ROOM, "import");
    } else if (out[1] == '.') {
        out[1] = '_';
        DSD_MEMMOVE(out, out + 1, len);
    } else if (!is_device(out + 1)) {
        DSD_MEMMOVE(out, out + 1, len);
    }
}

/* Whether an import can have the name @p name, with the path to it in @p path. 1, 0, or -1: the path is too long. */
static int
free_at(const dsd_app_import_names* names, const char* name, int file_first, char* path) {
    char record[NAMING_ROOM];
    dsd_app_import_entry entry;
    const int n = DSD_SNPRINTF(path, DSD_APP_IMPORT_PATH_MAX, "%s" NAMING_SEP "imports" NAMING_SEP "%s",
                               dsd_managed_config_dir(), name);
    if (n <= 0 || (size_t)n + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX) {
        return -1;
    }
    DSD_SNPRINTF(record, sizeof record, "%s.rr", name);
    if (is_taken(names, name) || is_taken(names, record) || probe_has(names, name) || ends_as_record(name)
        || dsd_path_exists_nofollow(path) != 0) {
        return 0;
    }
    const dsd_app_import_state state = dsd_app_import_read(path, &entry);
    return state == DSD_APP_IMPORT_NO_RECORD
           || (state == DSD_APP_IMPORT_FILE_GONE && !file_first && entry.record.bundle[0] == '\0');
}

/* Find the first number with which @p stem is free before each of the @p count @p endings, and take those names. */
static int
names_pick(dsd_app_import_names* names, const char* stem, const char* const* endings, size_t count, int file_first,
           char* const* paths) {
    size_t longest = 0;
    for (size_t i = 0; i < count; i++) {
        longest = strlen(endings[i]) > longest ? strlen(endings[i]) : longest;
    }
    const size_t len = strlen(stem);
    for (int number = 1; number <= NAMING_NUMBERS && !names->broken; number++) {
        char tail[16] = "";
        char name[DSD_APP_IMPORT_NAME_MAX + 1];
        if (number > 1) {
            DSD_SNPRINTF(tail, sizeof tail, " (%d)", number);
        }
        size_t kept = dsd_utf8_whole_prefix_len(stem, len, DSD_APP_IMPORT_NAME_MAX - longest - strlen(tail));
        kept = kept < len ? trimmed_length(stem, kept) : kept;
        int fits = 1;
        for (size_t i = 0; fits == 1 && i < count; i++) {
            DSD_SNPRINTF(name, sizeof name, "%.*s%s%s", (int)kept, stem, tail, endings[i]);
            fits = free_at(names, name, file_first, paths[i]);
        }
        if (fits < 0) {
            LOG_ERROR("Imports: the path of %s is too long\n", stem);
            return -1;
        }
        for (size_t i = 0; fits == 1 && i < count; i++) {
            DSD_SNPRINTF(name, sizeof name, "%.*s%s%s", (int)kept, stem, tail, endings[i]);
            absent_note(names, name);
        }
        if (fits == 1) {
            return names->broken ? -1 : 0;
        }
    }
    return -1;
}

int
dsd_app_import_names_file(dsd_app_import_names* names, const char* wanted, int file_first, char* path) {
    char stem[NAMING_ROOM] = "";
    char ending[NAMING_ENDING_MAX + 1] = "";
    name_clean(wanted, stem);
    char* dot = strrchr(stem, '.');
    if (dot != NULL && dsd_strcasecmp(dot, ".rr") == 0) {
        DSD_SNPRINTF(ending, sizeof ending, ".csv");
    } else if (dot != NULL && dot != stem && strlen(dot) < sizeof ending) {
        DSD_SNPRINTF(ending, sizeof ending, "%s", dot);
        *dot = '\0';
    }
    const char* const endings[] = {ending};
    char* const paths[] = {path};
    return names_pick(names, stem, endings, 1U, file_first, paths);
}

int
dsd_app_import_names_pair(dsd_app_import_names* names, const char* stem, char* group_path, char* chan_path) {
    static const char* const k_endings[] = {" group.csv", " chan.csv"};
    char clean[NAMING_ROOM] = "";
    char* const paths[] = {group_path, chan_path};
    name_clean(stem, clean);
    return names_pick(names, clean, k_endings, 2U, 0, paths);
}
