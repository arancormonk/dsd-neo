// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The browser's systems when the files are shared, and its sentences. See rr_shared_library.h. */

#include "rr_shared_library.h"

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stdlib.h>
#include <string.h>

#include "rr_library.h"
#include "ui_text.h"

/* Bytes of a name in a title or a question, and of the path after it: a file's name has 255 at most. */
enum { NAME_BYTES = 72, PATH_BYTES = 80, PATH_LEAST = 12 };

/* ---- Names ---- */

const char*
rr_shared_below(const char* path) {
    const size_t folder = strlen(dsd_managed_config_dir());
    const size_t start = folder + sizeof "/imports/" - 1U;
    return strncmp(path, dsd_managed_config_dir(), folder) == 0 && strlen(path) > start ? path + start : path;
}

/* What is left out of a name, where bytes count. */
#define CUT_MARK "..."
#define CUT_LEN  (sizeof CUT_MARK - 1U)

const char*
rr_shared_short(const char* text, size_t bytes, char* out, size_t out_sz) {
    char shown[DSD_APP_IMPORT_PATH_MAX];
    const size_t len = ui_text_sanitize(ui_text_unicode_output(), text, strlen(text), shown, sizeof shown);
    const int marked = len > bytes && bytes > CUT_LEN;
    size_t cut = dsd_utf8_whole_prefix_len(shown, len, marked ? bytes - CUT_LEN : bytes);
    while (marked && cut > 0U && shown[cut - 1U] == ' ') {
        cut--;
    }
    (void)DSD_SNPRINTF(out, out_sz, "%.*s%s", (int)cut, shown, marked ? CUT_MARK : "");
    return out;
}

const char*
rr_shared_middle(const char* text, size_t bytes, char* out, size_t out_sz) {
    char shown[DSD_APP_IMPORT_PATH_MAX];
    const size_t len = ui_text_sanitize(ui_text_unicode_output(), text, strlen(text), shown, sizeof shown);
    if (len <= bytes || bytes <= CUT_LEN) {
        (void)DSD_SNPRINTF(out, out_sz, "%.*s", (int)dsd_utf8_whole_prefix_len(shown, len, bytes), shown);
        return out;
    }
    const size_t tail = (bytes - CUT_LEN) / 2U;
    const size_t head = dsd_utf8_whole_prefix_len(shown, len, bytes - CUT_LEN - tail);
    size_t from = len - tail;
    while (((unsigned char)shown[from] & 0xC0U) == 0x80U) { /* the NUL ends it */
        from++;
    }
    (void)DSD_SNPRINTF(out, out_sz, "%.*s" CUT_MARK "%s", (int)head, shown, shown + from);
    return out;
}

const char*
rr_shared_numbered(size_t number, const char* path, size_t bytes, char* out, size_t out_sz) {
    const size_t len = (size_t)DSD_SNPRINTF(out, out_sz, "#%zu ", number);
    if (len + PATH_LEAST <= bytes && len < out_sz) {
        (void)rr_shared_middle(path, bytes - len, out + len, out_sz - len);
    }
    return out;
}

static int
text_order(const void* lhs, const void* rhs) {
    return strcmp(*(const char* const*)lhs, *(const char* const*)rhs);
}

int
rr_shared_number_same(char (*texts)[RR_SHARED_NAME_MAX], size_t count, int cols, size_t* numbers) {
    const int unicode = ui_text_unicode_output();
    const char** sorted = (const char**)calloc(count + 1U, sizeof *sorted);
    if (sorted == NULL) {
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        char shown[RR_SHARED_NAME_MAX];
        const char* marker = NULL;
        const size_t len = ui_text_sanitize(unicode, texts[i], strlen(texts[i]), shown, sizeof shown);
        const size_t cut = ui_text_fit(unicode, shown, len, cols, &marker);
        (void)DSD_SNPRINTF(texts[i], sizeof texts[i], "%.*s%s", (int)cut, shown, marker != NULL ? marker : "");
        sorted[i] = texts[i];
    }
    qsort((void*)sorted, count, sizeof *sorted, text_order);
    for (size_t i = 1; i < count; i++) {
        if (strcmp(sorted[i - 1U], sorted[i]) == 0) {
            for (size_t k = i - 1U; k <= i; k++) {
                const size_t place = (size_t)(sorted[k] - texts[0]) / sizeof texts[0];
                numbers[place] = place + 1U;
            }
        }
    }
    free((void*)sorted);
    return 0;
}

/* ---- The list ---- */

static const dsd_app_import_entry*
first_file(const RrSharedRow* row) {
    return row->unreadable != NULL ? row->unreadable : row->group != NULL ? row->group : row->chan;
}

static int
row_order(const void* lhs, const void* rhs) {
    const RrSharedRow* a = (const RrSharedRow*)lhs;
    const RrSharedRow* b = (const RrSharedRow*)rhs;
    if ((a->unreadable != NULL) != (b->unreadable != NULL)) {
        return a->unreadable != NULL ? 1 : -1; /* they come last */
    }
    const int by_name = strcmp(a->system.name, b->system.name);
    const int by_site = by_name != 0 ? by_name : strcmp(a->system.site_label, b->system.site_label);
    return by_site != 0 ? by_site : strcmp(first_file(a)->path, first_file(b)->path);
}

/* The row that the file @p stem of @p entry completes, or NULL. The other half has another ending, so that names lie
   between them in the order of the paths. */
static RrSharedRow*
row_to_complete(RrSharedRow* rows, size_t count, const char* stem, const dsd_app_import_entry* entry, int is_chan) {
    for (size_t i = count; i > 0U; i--) {
        RrSharedRow* row = &rows[i - 1U];
        const dsd_app_import_entry* other = is_chan ? row->group : row->chan;
        if (row->half && other != NULL && (is_chan ? row->chan : row->group) == NULL
            && row->system.sid == entry->record.rr.sid && strcmp(row->system.stem, stem) == 0) {
            return row;
        }
    }
    return NULL;
}

static void
row_take(RrSharedRow* row, const dsd_app_import_entry* entry, int is_chan) {
    const dsd_app_import_marks marks = {entry->seen.file, entry->seen.record};
    rr_library_take_half(&row->system, entry->path, &entry->record.rr, is_chan);
    if (is_chan) {
        row->chan = entry;
        row->system.chan_seen = marks;
    } else {
        row->group = entry;
        row->system.group_seen = marks;
    }
}

/* Put @p entry into a row of @p rows, which has room for one more. @return How many rows there are then. */
static size_t
rows_add(RrSharedRow* rows, size_t count, const dsd_app_import_entry* entry) {
    const dsd_rr_provenance* rr = &entry->record.rr;
    RrSharedRow* next = &rows[count];
    if (entry->state == DSD_APP_IMPORT_UNREADABLE) {
        next->unreadable = entry;
        DSD_STRNCPY(next->system.name, dsd_app_import_shown_name(entry), sizeof next->system.name - 1U);
        return count + 1U;
    }
    int is_chan = strcmp(rr->kind, "chan") == 0;
    if (rr->sid <= 0 || (!is_chan && strcmp(rr->kind, "group") != 0)) {
        return count; /* the user's own: the pickers have those */
    }
    char stem[RR_LIBRARY_STEM_MAX];
    next->half = rr_library_half_of(entry->path, rr, &is_chan, stem, sizeof stem) == 0;
    if (next->half) {
        RrSharedRow* row = row_to_complete(rows, count, stem, entry, is_chan);
        if (row != NULL) {
            row_take(row, entry, is_chan);
            next->half = 0;
            return count;
        }
    } else {
        DSD_STRNCPY(stem, rr_library_leaf(entry->path), sizeof stem - 1U);
        stem[sizeof stem - 1U] = '\0';
    }
    rr_library_start_row(&next->system, stem, rr);
    if (next->system.name[0] == '\0') {
        DSD_STRNCPY(next->system.name, dsd_app_import_shown_name(entry), sizeof next->system.name - 1U);
    }
    row_take(next, entry, is_chan);
    return count + 1U;
}

static int
row_is_in_use(const RrSharedRow* row, const char* chan_in_use, const char* group_in_use) {
    return (row->chan != NULL && dsd_path_user_names_file(chan_in_use, row->chan->path))
           || (row->group != NULL && dsd_path_user_names_file(group_in_use, row->group->path));
}

dsd_app_imports_answer
rr_shared_library_read(RrSharedLibrary* out, const char* chan_in_use, const char* group_in_use) {
    DSD_MEMSET(out, 0, sizeof *out);
    const dsd_app_imports_answer answer = dsd_app_import_list_read(&out->list);
    if (answer != DSD_APP_IMPORTS_READ || out->list.count == 0U) {
        return answer;
    }
    out->rows = (RrSharedRow*)calloc(out->list.count, sizeof *out->rows);
    if (out->rows == NULL) {
        rr_shared_library_free(out);
        return DSD_APP_IMPORTS_FAILED;
    }
    for (size_t i = 0; i < out->list.count; i++) {
        out->count = rows_add(out->rows, out->count, &out->list.entries[i]);
    }
    for (size_t i = 0; i < out->list.count; i++) {
        out->rows[i].in_use = row_is_in_use(&out->rows[i], chan_in_use, group_in_use);
    }
    qsort(out->rows, out->count, sizeof *out->rows, row_order);
    return answer;
}

void
rr_shared_library_free(RrSharedLibrary* lib) {
    free(lib->rows);
    dsd_app_import_list_free(&lib->list);
    lib->rows = NULL;
    lib->count = 0U;
}

size_t
rr_shared_row_files(const RrSharedRow* row, const dsd_app_import_entry* files[2]) {
    size_t count = 0;
    if (row->unreadable != NULL) {
        files[count++] = row->unreadable;
        return count;
    }
    if (row->group != NULL) {
        files[count++] = row->group;
    }
    if (row->chan != NULL) {
        files[count++] = row->chan;
    }
    return count;
}

/* ---- Texts ---- */

/* The path that tells @p row from others, in @p out[DSD_APP_IMPORT_PATH_MAX]: of a pair what both files have, and else
   the whole name, since the other half can be a row of its own. */
static void
row_path(const RrSharedRow* row, char* out) {
    const char* below = rr_shared_below(first_file(row)->path);
    size_t len = strlen(below);
    if (row->group != NULL && row->chan != NULL) {
        len -= sizeof " group.csv" - 1U;
    }
    (void)DSD_SNPRINTF(out, DSD_APP_IMPORT_PATH_MAX, "%.*s", (int)len, below);
}

void
rr_shared_row_name(const RrSharedRow* row, char* out) {
    char whole[RR_SHARED_NAME_MAX];
    char name[NAME_BYTES + 4];
    char path[DSD_APP_IMPORT_PATH_MAX];
    char cut[PATH_BYTES + 4];
    rr_library_display_name(&row->system, whole, sizeof whole);
    (void)rr_shared_short(whole, NAME_BYTES, name, sizeof name);
    if (row->number == 0U) {
        (void)DSD_SNPRINTF(out, RR_SHARED_NAME_MAX, "%s", name);
        return;
    }
    row_path(row, path);
    (void)DSD_SNPRINTF(out, RR_SHARED_NAME_MAX, "#%zu %s [%s]", row->number, name,
                       rr_shared_middle(path, PATH_BYTES, cut, sizeof cut));
}

/* The widths of the columns, from the names and sites alone: a number changes no other row. */
static RrLibraryLayout
library_layout(const RrSharedLibrary* lib, int cols) {
    RrLibraryLayout layout;
    size_t name = 0;
    size_t site = 0;
    for (size_t i = 0; i < lib->count; i++) {
        const RrLibrarySystem* system = &lib->rows[i].system;
        const size_t n = lib->rows[i].unreadable == NULL ? strlen(system->name) : 0U;
        name = n > name ? n : name;
        site = strlen(system->site_label) > site ? strlen(system->site_label) : site;
    }
    rr_library_layout_for((int)name, (int)site, cols, &layout);
    return layout;
}

static void
row_text(const RrSharedRow* row, const RrLibraryLayout* layout, int cols, char* out) {
    static const char says[] = " cannot be read";
    char path[DSD_APP_IMPORT_PATH_MAX];
    row_path(row, path);
    if (row->unreadable != NULL) {
        char name[RR_SHARED_NAME_MAX / 2];
        const size_t room = (size_t)(cols > 40 ? cols : 40) - sizeof says - 1U;
        const size_t bytes = room < sizeof name ? room : sizeof name - 1U;
        (void)DSD_SNPRINTF(out, RR_SHARED_NAME_MAX, "  %s%s",
                           row->number != 0U ? rr_shared_numbered(row->number, path, bytes, name, sizeof name)
                                             : rr_shared_short(row->system.name, bytes, name, sizeof name),
                           says);
        return;
    }
    if (row->number == 0U) {
        (void)rr_library_row_format(&row->system, layout, row->in_use, out, RR_SHARED_NAME_MAX);
        return;
    }
    RrLibrarySystem told = row->system;
    const RrLibraryLayout wide = {layout->name + (layout->site > 0 ? layout->site + 2 : 0), 0};
    (void)rr_shared_numbered(row->number, path, (size_t)wide.name, told.name, sizeof told.name);
    (void)rr_library_row_format(&told, &wide, row->in_use, out, RR_SHARED_NAME_MAX);
}

int
rr_shared_library_show(RrSharedLibrary* lib, int avail_cols, char (*texts)[RR_SHARED_NAME_MAX]) {
    const RrLibraryLayout layout = library_layout(lib, avail_cols);
    size_t* numbers = (size_t*)calloc(lib->count + 1U, sizeof *numbers);
    if (numbers == NULL) {
        return -1;
    }
    for (size_t i = 0; i < lib->count; i++) {
        lib->rows[i].number = 0U;
        row_text(&lib->rows[i], &layout, avail_cols, texts[i]);
        texts[i][0] = ' '; /* the mark of what is in use tells nobody which file it is */
    }
    int rc = rr_shared_number_same(texts, lib->count, avail_cols, numbers);
    for (size_t i = 0; i < lib->count; i++) {
        rr_shared_row_name(&lib->rows[i], texts[i]);
        numbers[i] = texts[i][0] == '#' ? i + 1U : numbers[i]; /* or it could be another's number */
    }
    rc = rc == 0 ? rr_shared_number_same(texts, lib->count, RR_SHARED_NAME_MAX, numbers) : rc;
    for (size_t i = 0; i < lib->count; i++) {
        lib->rows[i].number = numbers[i];
        row_text(&lib->rows[i], &layout, avail_cols, texts[i]);
    }
    free(numbers);
    return rc;
}

const char*
rr_shared_no_list_text(dsd_app_imports_answer answer) {
    return answer == DSD_APP_IMPORTS_READ   ? ""
           : answer == DSD_APP_IMPORTS_BUSY ? "Another program is changing the imports. Open the list again."
                                            : "The imports folder could not be read, so nothing is shown.";
}
