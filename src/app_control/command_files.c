// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The managed files a queued command names (<dsd-neo/core/managed_share.h>): one the decoder will load is on the
 * session's lease from its submission on, and where an export goes, what is there is remembered from then.
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "command_files.h"

/* A text field of a command's payload that names a file. */
typedef enum { NAMES_INPUT, NAMES_PROFILE, NAMES_EXPORT } command_file_use;

typedef struct {
    int id;
    command_file_use use;
    size_t offset;
    size_t capacity; /* the field's own: what is behind it may be a key. SIZE_MAX: up to the payload's end */
} command_file_field;

#define FIELD(type, name) offsetof(type, name), sizeof(((const type*)0)->name)
#define WHOLE             0U, 1024U /* the payload is the name; its handler takes no longer one whole */

/* The two reloads are not here: they load a file only when the session uses it, and then it is on the lease. Nor is a
   talkgroup selection: its file is the frontend's own, made for the one command. */
static const command_file_field k_fields[] = {
    {DSD_APP_CMD_IMPORT_CHANNEL_MAP, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_IMPORT_GROUP_LIST, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_IMPORT_SRC_LIST, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_IMPORT_KEYS_DEC, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_IMPORT_KEYS_HEX, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_IMPORT_P25_BANDPLAN, NAMES_INPUT, WHOLE},
    {DSD_APP_CMD_RR_APPLY_IMPORT, NAMES_INPUT, FIELD(dsd_app_rr_apply_payload, chan_path)},
    {DSD_APP_CMD_RR_APPLY_IMPORT, NAMES_INPUT, FIELD(dsd_app_rr_apply_payload, group_path)},
    {DSD_APP_CMD_CONFIG_APPLY, NAMES_INPUT, FIELD(dsdneoUserConfig, trunk_group_csv)},
    {DSD_APP_CMD_DECRYPTION_APPLY, NAMES_INPUT, FIELD(dsd_app_decryption_payload, keys_hex)},
    {DSD_APP_CMD_DECRYPTION_APPLY, NAMES_INPUT, FIELD(dsd_app_decryption_payload, keys_dec)},
    {DSD_APP_CMD_DECRYPTION_APPLY, NAMES_INPUT, FIELD(dsd_app_decryption_payload, map_file)},
    {DSD_APP_CMD_DECRYPTION_APPLY, NAMES_PROFILE, FIELD(dsd_app_decryption_payload, profile_ref)},
    {DSD_APP_CMD_EXPORT_P25_BANDPLAN, NAMES_EXPORT, WHOLE},
    {DSD_APP_CMD_TG_LIST_EXPORT, NAMES_EXPORT, offsetof(dsd_app_tg_export_payload, path), SIZE_MAX},
};

enum { COMMAND_FILES_MAX = 4 }; /* a decryption request's */

typedef struct {
    size_t count;
    const char* paths[COMMAND_FILES_MAX];
    const char* export_path;
    char profile[sizeof DSD_MANAGED_PROFILE + sizeof(((const dsd_app_decryption_payload*)0)->profile_ref)];
} command_files;

/* The files @p id with this payload names. 0, or -1 when a text has no end in its own field: then none is read on. */
static int
command_files_of(int id, const void* payload, size_t size, command_files* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    for (size_t i = 0; payload != NULL && i < sizeof k_fields / sizeof k_fields[0]; i++) {
        const command_file_field* field = &k_fields[i];
        if (field->id != id || field->offset >= size) {
            continue; /* a payload too short is refused where it is applied */
        }
        const char* text = (const char*)payload + field->offset;
        const size_t left = size - field->offset;
        if (memchr(text, '\0', left < field->capacity ? left : field->capacity) == NULL) {
            return -1;
        }
        if (text[0] == '\0') {
            continue;
        }
        if (field->use == NAMES_EXPORT) {
            out->export_path = text;
            continue;
        }
        if (field->use == NAMES_PROFILE) {
            DSD_SNPRINTF(out->profile, sizeof out->profile, "%s%s", DSD_MANAGED_PROFILE, text);
            text = out->profile;
        }
        if (out->count == COMMAND_FILES_MAX) {
            return -1; /* the table outgrew the list */
        }
        out->paths[out->count++] = text;
    }
    return 0;
}

int
dsd_app_command_files_reserve(int id, const void* payload, size_t size, dsd_managed_command** out) {
    command_files files;
    *out = NULL;
    if (!dsd_managed_is_shared()) {
        return 0;
    }
    if (command_files_of(id, payload, size, &files) != 0) {
        LOG_WARN("WARNING: The command was not sent: the name of a file in it has no end.\n");
        return -1;
    }
    if (dsd_managed_reserve(files.paths, files.count, files.export_path, out) != 0) {
        LOG_WARN("WARNING: The command was not sent: a file it names is %s\n", dsd_managed_refusal());
        return -1;
    }
    return 0;
}
