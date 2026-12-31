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
#include <dsd-neo/runtime/import_name.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <stddef.h>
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
#define NAMING_ENDING_MAX 32                      /* bytes of an ending after its dot */
#define NAMING_ROOM       DSD_APP_IMPORT_PATH_MAX /* of a name that is asked for */

/* The names that are taken without a file. What lies in `imports` is asked of the file system. */
struct dsd_app_import_names {
    char* text; /* each name with SAVED or GIVEN in front of it, and its NUL */
    size_t len;
    size_t capacity;
    int broken; /* there was no memory for one: no name is given any more */
};

#define SAVED 'S' /* a saved system names it, and its file is not there */
#define GIVEN 'G'

static void
taken_note(dsd_app_import_names* names, char how, const char* name) {
    const size_t size = strlen(name) + 1U;
    if (names->len + size + 1U > names->capacity) {
        const size_t capacity = (2U * names->capacity) + size + 1024U;
        char* grown = (char*)realloc(names->text, capacity);
        if (grown == NULL) {
            names->broken = 1;
            return;
        }
        names->text = grown;
        names->capacity = capacity;
    }
    names->text[names->len] = how;
    DSD_MEMCPY(names->text + names->len + 1U, name, size);
    names->len += size + 1U;
}

static int
is_ascii(const char* text) {
    while (*text != '\0' && (unsigned char)*text < 0x80U) {
        text++;
    }
    return *text == '\0';
}

/* Whether both names have a letter outside of ASCII, and the same digits of ASCII in the same order. A file system can
   take only such names for one: neither the case of a letter nor how an accent is written changes a digit. */
static int
can_be_one(const char* a, const char* b) {
    static const char k_digits[] = "0123456789";
    if (is_ascii(a) || is_ascii(b)) {
        return 0;
    }
    for (;;) {
        a += strcspn(a, k_digits);
        b += strcspn(b, k_digits);
        if (*a != *b) {
            return 0;
        }
        if (*a == '\0') {
            return 1;
        }
        a++;
        b++;
    }
}

static int
is_taken(const dsd_app_import_names* names, const char* name) {
    for (size_t at = 0; at < names->len; at += strlen(names->text + at) + 1U) {
        const char* other = names->text + at + 1U;
        if (dsd_strcasecmp(other, name) == 0 || (names->text[at] == SAVED && can_be_one(other, name))) {
            return 1;
        }
    }
    return 0;
}

dsd_app_imports_answer
dsd_app_import_names_read(dsd_app_import_names** out) {
    dsd_app_import_list list;
    *out = NULL;
    const dsd_app_imports_answer answer = dsd_app_import_list_read(&list); /* for its answer: nobody reads it here */
    dsd_app_import_list_free(&list);
    if (answer != DSD_APP_IMPORTS_READ) {
        return answer;
    }
    dsd_app_import_names* names = (dsd_app_import_names*)calloc(1U, sizeof *names);
    if (names != NULL) {
        taken_note(names, GIVEN, "bundles"); /* that folder is made when the first bundle is */
    }
    if (names == NULL || names->broken) {
        LOG_ERROR("Imports: too little memory for the names in use\n");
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
        leaf = path;
        for (const char* p = path; *p != '\0'; p++) {
            leaf = strchr(NAMING_SEPS, *p) != NULL ? p + 1 : leaf;
        }
    } else if (place != DSD_MANAGED_IMPORT || strchr(leaf, '/') != NULL) {
        return;
    }
    /* Whether another name is that of a file that is there is asked of the file system. */
    taken_note(names, dsd_path_exists_nofollow(path) == 1 ? GIVEN : SAVED, leaf);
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
    if (names != NULL) {
        free(names->text);
        free(names);
    }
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

/* The first @p size bytes of @p wanted with what every system takes in a name, as far as they go into @p out[@p room].
   How long that is. */
static size_t
name_letters(const char* wanted, size_t size, char* out, size_t room) {
    size_t len = 0;
    size_t i = 0;
    while (i < size) {
        const size_t n = dsd_utf8_sequence_len(wanted + i, size - i);
        const size_t step = n > 0U ? n : 1U;
        const unsigned char c = (unsigned char)wanted[i];
        if (step >= room - len) {
            break;
        }
        if (n > 1U) {
            DSD_MEMCPY(out + len, wanted + i, n);
        } else {
            out[len] = n == 0U || c < 0x20U || c == 0x7FU || strchr("<>:\"/\\|?*$~", (int)c) != NULL ? '_' : (char)c;
        }
        len += step;
        i += step;
    }
    out[len] = '\0';
    return len;
}

/* The first @p size bytes of @p wanted as every system can have them at the start of a name, in @p out[NAMING_ROOM]. */
static void
name_clean(const char* wanted, size_t size, char* out) {
    out[0] = '_'; /* which may be needed */
    if (size == 0U) {
        DSD_SNPRINTF(out, NAMING_ROOM, "import");
        return;
    }
    const size_t len = name_letters(wanted, size, out + 1, NAMING_ROOM - 1U);
    if (out[1] == '.') {
        out[1] = '_';
        DSD_MEMMOVE(out, out + 1, len + 1U);
    } else if (!dsd_import_name_is_device(out + 1)) {
        DSD_MEMMOVE(out, out + 1, len + 1U);
    }
}

/* Whether an import can have the name @p name, with the path to it in @p path. 1, 0, or -1: the path is too long. */
static int
free_at(const dsd_app_import_names* names, const char* name, int file_first, char* path) {
    char record[DSD_APP_IMPORT_NAME_MAX + 4];
    dsd_app_import_entry entry;
    DSD_SNPRINTF(record, sizeof record, "%s.rr", name);
    const int n = DSD_SNPRINTF(path, DSD_APP_IMPORT_PATH_MAX, "%s" NAMING_SEP "imports" NAMING_SEP "%s",
                               dsd_managed_config_dir(), name);
    if (n <= 0 || (size_t)n + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX) {
        return -1;
    }
    /* The stem can have become a device's name, or end as a record's does, by being cut. */
    if (dsd_import_name_has_bad_end(name) || dsd_import_name_is_device(name) || dsd_path_exists_nofollow(path) != 0
        || is_taken(names, name) || is_taken(names, record)) {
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
            return DSD_APP_IMPORT_NAMES_TOO_LONG;
        }
        for (size_t i = 0; fits == 1 && i < count; i++) {
            DSD_SNPRINTF(name, sizeof name, "%.*s%s%s", (int)kept, stem, tail, endings[i]);
            taken_note(names, GIVEN, name);
        }
        if (fits == 1) {
            return names->broken ? DSD_APP_IMPORT_NAMES_NO_MEMORY : 0;
        }
    }
    return names->broken ? DSD_APP_IMPORT_NAMES_NO_MEMORY : DSD_APP_IMPORT_NAMES_TAKEN;
}

int
dsd_app_import_names_file(dsd_app_import_names* names, const char* wanted, int file_first, char* path) {
    char stem[NAMING_ROOM] = "";
    char ending[NAMING_ENDING_MAX + 8] = "";
    wanted += strspn(wanted, " ");
    size_t size = trimmed_length(wanted, strlen(wanted));
    size_t dot = size;
    while (dot > 0U && wanted[dot - 1U] != '.') {
        dot--;
    }
    /* What is before the last dot, if there is something, and no more after it than an ending has. */
    if (size >= 3U && dsd_strncasecmp(wanted + size - 3U, ".rr", 3U) == 0) {
        DSD_SNPRINTF(ending, sizeof ending, ".csv");
    } else if (dot > 1U && size - dot <= NAMING_ENDING_MAX) {
        (void)name_letters(wanted + dot - 1U, size - dot + 1U, ending, sizeof ending);
        size = dot - 1U;
    }
    name_clean(wanted, size, stem);
    const char* const endings[] = {ending};
    char* const paths[] = {path};
    return names_pick(names, stem, endings, 1U, file_first, paths);
}

void
dsd_app_import_names_clean(const char* stem, char* clean) {
    stem += strspn(stem, " ");
    name_clean(stem, strlen(stem), clean);
}

int
dsd_app_import_names_pair(dsd_app_import_names* names, const char* stem, char* group_path, char* chan_path) {
    static const char* const k_endings[] = {" group.csv", " chan.csv"};
    char clean[NAMING_ROOM] = "";
    char* const paths[] = {group_path, chan_path};
    dsd_app_import_names_clean(stem, clean);
    return names_pick(names, clean, k_endings, 2U, 0, paths);
}
