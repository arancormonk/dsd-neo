// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>
#include <string.h>

/**
 * Learn an over-the-air alias as the source's policy row of the reception's scope, and give a new scoped row its
 * group file line (<dsd-neo/core/alias_learn.h>).
 *
 * An imported row for the source wins, a repeat of the learned name changes nothing, and a renamed radio's alias
 * replaces the learned one of its scope (dsd_tg_policy_learn_exact()). Only a first-learned row is appended to the
 * group file: the file is append-only and its first row for an ID and scope is the one a reload keeps, so a rename
 * stays session-only. A row learned with no scope is appended as a plain row, as every learned row was before scopes.
 */
/* Say, once for each list, that learned names stay in this session: the group list @p why. */
static void
alias_say_not_saved(const dsd_opts* opts, dsd_state* state, const char* why) {
    LOG_WARN("WARNING: Learned names not saved to '%s': the file %s. Reload the list to go on saving them.\n",
             opts->group_in_file, why);
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg,
                 "Learned names kept for this session only; group list %s, reload it", why);
    dsd_state_toast_publish(state, dsd_realtime_time() + 4);
}

int
dsd_alias_learn_radio(const dsd_opts* opts, dsd_state* state, const dsd_alias_scope* scope, uint32_t rid,
                      const char* utf8_name, const char* metadata) {
    dsd_tg_policy_entry entry;
    char name[sizeof(entry.name)];
    if (!state || rid == 0 || !utf8_name) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    const size_t len = dsd_utf8_whole_prefix_len(utf8_name, strlen(utf8_name), sizeof name - 1U);
    DSD_MEMCPY(name, utf8_name, len);
    name[len] = '\0';
    if (dsd_tg_policy_make_exact_entry(rid, "D", name, DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS, &entry) != 0) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    if (scope && scope->valid && scope->kind > DSD_ALIAS_SCOPE_NONE && scope->kind <= DSD_ALIAS_SCOPE_LAST) {
        entry.scope = *scope;
    } else {
        (void)dsd_alias_scope_current(state, &entry.scope);
    }
    const dsd_tg_policy_learn_result learned = dsd_tg_policy_learn_exact(state, &entry);
    // The append refuses an incomplete list's file (dsd_tg_policy_incomplete()) and keeps the list's baseline in step.
    if (learned == DSD_TG_POLICY_LEARN_ADDED) {
        const int saved = dsd_tg_policy_append_group_file_row(opts, state, &entry, metadata);
        if (saved == DSD_TG_POLICY_WRITE_CHANGED) {
            alias_say_not_saved(opts, state, "changed on disk");
        } else if (saved == DSD_TG_POLICY_WRITE_HELD) {
            alias_say_not_saved(opts, state, "cannot be written");
        }
    }
    return (int)learned;
}
