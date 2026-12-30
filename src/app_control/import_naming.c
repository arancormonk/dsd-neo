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
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_name.h>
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

#define NAMING_WAIT_NS    (250ULL * 1000000ULL) /* for a slot */
#define NAMING_NUMBERS    9999
#define NAMING_ENDING_MAX 32                                                /* bytes of an ending after its dot */
#define NAMING_ROOM       1024                                              /* of a name that is asked for */
#define NAMING_PATH_MAX   (DSD_APP_IMPORT_PATH_MAX + (2 * NAMING_ROOM) + 4) /* of an absent name, with ".rr" */

/* Whether two names are one is the file system's to say: Windows and macOS take capital and small letters of any script
   for one, macOS also an accent written in two ways. For what lies in `imports` it is asked there. For a name whose
   file is not there, because a saved system names it or it was given out here, it is asked in a folder of its own on
   the same disk, with an empty file for each. Those have small letters for A to Z, for a change takes no two names that
   differ in nothing else. */
struct dsd_app_import_names {
    char absent[DSD_APP_IMPORT_PATH_MAX]; /* that folder */
    int broken;                           /* a file in it could not be made: no name is given any more */
    /* What was asked for last and the number it got: hundreds of sites can have one name, and all below is taken. */
    char last[NAMING_ROOM + NAMING_ENDING_MAX + 8];
    int number;
};

/* The path of the file for @p name, with @p more after it. */
static void
absent_path(const dsd_app_import_names* names, const char* name, const char* more, char* out) {
    const int n = DSD_SNPRINTF(out, NAMING_PATH_MAX, "%s" NAMING_SEP "%s%s", names->absent, name, more);
    for (int i = (int)strlen(names->absent) + 1; i < n && i < NAMING_PATH_MAX; i++) {
        out[i] = (char)dsd_ascii_tolower((unsigned char)out[i]);
    }
}

static void
absent_note(dsd_app_import_names* names, const char* name) {
    char path[NAMING_PATH_MAX];
    absent_path(names, name, "", path);
    FILE* fp = dsd_fopen_private(path, "wbx");
    if (fp != NULL) {
        (void)fclose(fp);
        return;
    }
    /* One that is there is the same name. One that no file can have here, too long or no text, is nobody's. */
    if (errno != EEXIST && errno != ENAMETOOLONG && errno != EILSEQ) {
        LOG_ERROR("Imports: %s cannot be made: %s\n", path, strerror(errno));
        names->broken = 1;
    }
}

static int
absent_has(const dsd_app_import_names* names, const char* name, const char* more) {
    char path[NAMING_PATH_MAX];
    absent_path(names, name, more, path);
    return dsd_path_exists_nofollow(path) != 0;
}

dsd_app_imports_answer
dsd_app_import_names_read(dsd_app_import_names** out) {
    dsd_app_import_list list;
    *out = NULL;
    if (dsd_managed_current_mode() == DSD_MANAGED_SHARED && !dsd_managed_is_decoding()
        && !dsd_managed_take_slot(dsd_realtime_mono_ns() + NAMING_WAIT_NS)) {
        LOG_WARN("WARNING: Imports: no name can be given now: %s\n", dsd_managed_refusal());
        return DSD_APP_IMPORTS_BUSY;
    }
    /* For the folder that cannot be read, and the records without a file that go with it. */
    const dsd_app_imports_answer answer = dsd_app_import_list_read(&list);
    dsd_app_import_list_free(&list);
    if (answer != DSD_APP_IMPORTS_READ) {
        return answer;
    }
    dsd_app_import_names* names = (dsd_app_import_names*)calloc(1U, sizeof *names);
    errno = ENOMEM;
    if (names == NULL || dsd_managed_staging_dir(names->absent, sizeof names->absent) != 0) {
        LOG_ERROR("Imports: no folder to compare names can be made: %s\n", strerror(errno));
        free(names);
        return DSD_APP_IMPORTS_FAILED;
    }
    absent_note(names, "bundles"); /* that folder is made when the first bundle is */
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
    if (leaf[0] != '\0') {
        absent_note(names, leaf);
    }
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
    if (dsd_remove_tree(names->absent) != 0) {
        LOG_WARN("WARNING: Imports: the temporary folder %s could not be removed: %s\n", names->absent,
                 strerror(errno));
    }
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
            out[len] = n == 0U || c < 0x20U || c == 0x7FU || strchr("<>:\"/\\|?*$", (int)c) != NULL ? '_' : (char)c;
        }
        len += step;
        i += step;
    }
    out[len] = '\0';
    return len;
}

/* The first @p size bytes of @p wanted as a name that every system can have, in @p out[NAMING_ROOM]. */
static void
name_clean(const char* wanted, size_t size, char* out) {
    const size_t blanks = strspn(wanted, " ");
    const size_t skip = blanks < size ? blanks : size;
    out[0] = '_'; /* which may be needed */
    out[1] = '\0';
    const size_t len = trimmed_length(out + 1, name_letters(wanted + skip, size - skip, out + 1, NAMING_ROOM - 1U));
    out[1U + len] = '\0';
    if (len == 0U) {
        DSD_SNPRINTF(out, NAMING_ROOM, "import");
    } else if (out[1] == '.') {
        out[1] = '_';
        DSD_MEMMOVE(out, out + 1, len + 1U);
    } else if (!dsd_import_name_is_device(out + 1)) {
        DSD_MEMMOVE(out, out + 1, len + 1U);
    }
}

/* Whether an import can have the name @p name, with the path to it in @p path. 1, 0, or -1: the path is too long. */
static int
free_at(const dsd_app_import_names* names, const char* name, int file_first, char* path) {
    dsd_app_import_entry entry;
    const int n = DSD_SNPRINTF(path, DSD_APP_IMPORT_PATH_MAX, "%s" NAMING_SEP "imports" NAMING_SEP "%s",
                               dsd_managed_config_dir(), name);
    if (n <= 0 || (size_t)n + sizeof ".rr" > DSD_APP_IMPORT_PATH_MAX) {
        return -1;
    }
    /* The stem can have become a device's name, or end as a record's does, by being cut. */
    if (dsd_import_name_has_bad_end(name) || dsd_import_name_is_device(name) || dsd_path_exists_nofollow(path) != 0
        || absent_has(names, name, "") || absent_has(names, name, ".rr")) {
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
    char asked[sizeof names->last];
    DSD_SNPRINTF(asked, sizeof asked, "%d%s/%s", file_first != 0, endings[0], stem);
    const int first = strcmp(asked, names->last) == 0 ? names->number + 1 : 1;
    const size_t len = strlen(stem);
    for (int number = first; number <= NAMING_NUMBERS && !names->broken; number++) {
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
            DSD_SNPRINTF(names->last, sizeof names->last, "%s", asked);
            names->number = number;
            return names->broken ? -1 : 0;
        }
    }
    return -1;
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
    if (ending[0] == '\0' && strcmp(stem, "~") == 0) {
        DSD_SNPRINTF(stem, sizeof stem, "_~"); /* a reader takes that alone for the user's own folder */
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
    name_clean(stem, strlen(stem), clean);
    return names_pick(names, clean, k_endings, 2U, 0, paths);
}
