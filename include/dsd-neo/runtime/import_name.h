// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which names imports and their bundles can have: the rules that those who write a record and those who move the
 * files share.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_NAME_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_NAME_H_H

#include <dsd-neo/platform/posix_compat.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief How many bytes at the start of @p text can be the name of a bundle or of a revision, 0 for none: characters
 * that no file system takes for others, but for the case of letters, and no "." in front. */
static inline size_t
dsd_import_id_length(const char* text) {
    static const char k_of[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    return text[0] == '.' ? 0U : strspn(text, k_of);
}

/** @brief Whether a part of @p name, its folders set apart by '/', ends in "." or a blank, which Windows leaves out: it
 * would be the name of another file. Or all of it as a record's does, in any case: the file system may not tell it from
 * one. */
static inline int
dsd_import_name_has_bad_end(const char* name) {
    for (const char* p = name; *p != '\0'; p++) {
        if ((p[0] == '.' || p[0] == ' ') && (p[1] == '/' || p[1] == '\0')) {
            return 1;
        }
    }
    const size_t len = strlen(name);
    return len >= 3U && dsd_strncasecmp(name + len - 3U, ".rr", 3U) == 0;
}

/** @brief Whether the @p len bytes at @p text are one of the @p count texts @p of, in any case of letters. */
static inline int
dsd_import_name_is_one_of(const char* text, size_t len, const char* const* of, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strlen(of[i]) == len && dsd_strncasecmp(text, of[i], len) == 0) {
            return 1;
        }
    }
    return 0;
}

/** @brief Whether Windows takes a file or a folder @p name for a device: CON and the like, whatever follows a dot. */
static inline int
dsd_import_name_is_device(const char* name) {
    static const char* const k_devices[] = {"CON", "PRN", "AUX", "NUL"};
    static const char* const k_numbered[] = {"COM", "LPT"};
    static const char* const k_numbers[] = {"0", "1", "2", "3",        "4",        "5",       "6",
                                            "7", "8", "9", "\xC2\xB9", "\xC2\xB2", "\xC2\xB3"};
    size_t len = strcspn(name, ".");
    while (len > 0U && name[len - 1U] == ' ') {
        len--;
    }
    if (len <= 3U) {
        return dsd_import_name_is_one_of(name, len, k_devices, sizeof k_devices / sizeof k_devices[0]);
    }
    return dsd_import_name_is_one_of(name, 3U, k_numbered, sizeof k_numbered / sizeof k_numbered[0])
           && dsd_import_name_is_one_of(name + 3, len - 3U, k_numbers, sizeof k_numbers / sizeof k_numbers[0]);
}

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_IMPORT_NAME_H_H */
