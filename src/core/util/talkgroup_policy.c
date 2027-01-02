// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <ctype.h>
#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/id_pattern.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/path_policy.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "talkgroup_policy_internal.h"

/* What the lookups scan, one small key per row, so a scan of a long list reads 12 bytes a row rather than the whole
 * entry. keys[i] describes entries[i]; tg_policy_table_sync_keys() and the append path keep them in step. */
typedef struct {
    uint32_t id_start;
    uint32_t id_end;
    uint8_t kind;  /* dsd_tg_policy_row_kind */
    uint8_t alias; /* tg_policy_entry_is_learned_alias() */
} tg_policy_row_key;

typedef struct {
    /* One allocation of `capacity` entries followed by `capacity` keys (tg_policy_table_block_size()); freeing the
     * entries frees the keys. */
    dsd_tg_policy_entry* entries;
    tg_policy_row_key* keys;
    size_t count;
    size_t capacity;
    unsigned int generation;
    /* The generation after the last change to rows a frontend edits (anything but learned aliases): an edit captured
     * at or after it still addresses the same rows. */
    unsigned int structural_generation;
    /* Pattern rows in the table: 0 skips the pattern pass of every lookup (no formatting, no scan). */
    size_t pattern_count;
} dsd_tg_policy_table;

const char*
dsd_tg_policy_block_reason_label(uint32_t block_reasons) {
    if (block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP) {
        return "call-skip";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_SESSION_AVOID) {
        return "session-avoid";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_HOLD) {
        return "hold";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED) {
        return "private-disabled";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_GROUP_DISABLED) {
        return "group-disabled";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_DATA_DISABLED) {
        return "data-disabled";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED) {
        return "enc-disabled";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_ENC_LOCKOUT) {
        return "enc-lockout";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) {
        return "allowlist";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_MODE) {
        return "mode";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_SOURCE) {
        return "radio blocked";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_AUDIO) {
        return "audio";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_RECORD) {
        return "record";
    }
    if (block_reasons & DSD_TG_POLICY_BLOCK_STREAM) {
        return "stream";
    }
    return "policy";
}

typedef struct {
    uint8_t valid;
    uint32_t tg;
    uint32_t src;
    long freq_hz;
    int channel;
    int priority;
    int private_call;
    int slot;
    double start_mono_s;
    double last_seen_mono_s;
    double last_preempt_mono_s;
    /* The reception the call was evaluated in (dsd_alias_scope_current() when it was noted): a private call's
       endpoints are read in it again when the table changes, as evaluation read them. */
    dsd_alias_scope scope;
} dsd_tg_policy_active_call;

typedef struct {
    dsd_tg_policy_active_call calls[2];
    double last_global_preempt_mono_s;
    unsigned int generation;
} dsd_tg_policy_active_table;

/* What a list read from a managed file still owes that file (dsd_tg_policy_write_group_file()). */
enum {
    TG_POLICY_SAVE_DONE = 0,
    TG_POLICY_SAVE_OWED, /* another program held the lock: the whole table is written when it is free */
    TG_POLICY_SAVE_HELD, /* the user was told that a change stays in this session: not written again by itself */
};

struct dsd_tg_policy_store {
    dsd_tg_policy_table table;
    uint32_t* session_avoids; /* Sorted exact IDs, separate from serializable rows. */
    size_t session_avoid_count;
    size_t session_avoid_capacity;

    struct {
        struct {
            uint32_t id;
            uint32_t src;
            double armed_m;
            double last_seen_m;
            uint8_t fallback;
        } entries[DSD_TG_CALL_SKIP_MAX];

        size_t count;
    } call_skips;

    size_t references;
    /* Created in place by a decoder write (ledger, alias, avoid), not loaded or edited: a frontend that saw no list
     * at all still addresses it. */
    uint8_t lazy;
    /* Loaded without some of its file's rows (dsd_tg_policy_load_report_incomplete()): used, never written back. */
    uint8_t incomplete;

    /* The rows hash of the file this list was last read from or written to, kept in step by dsd-neo's own appends: a
     * rewrite of that file first checks that the file still holds those rows. */
    struct {
        uint8_t valid;
        uint64_t rows_hash;
        size_t guard;  /* tg_policy_guard_files: which file that is, for a managed one; 0 for any other */
        uint8_t there; /* there was a file: it was read or written, not only looked for */
        char path[DSD_PATH_USER_READ_MAX];
        char named[sizeof(((dsd_opts*)0)->group_in_file)]; /* what opts->group_in_file says for it */
    } baseline;

    uint8_t save;           /* TG_POLICY_SAVE_*, of a managed baseline's file */
    uint8_t append_refused; /* the user was told that learned names stay in this session */

    dsd_tg_policy_active_table active;
    uint64_t context_id;
    uint64_t snapshot_source_context_id;
    uint64_t snapshot_parent_context_id;
};
typedef struct dsd_tg_policy_store dsd_tg_policy_context;

static void tg_policy_refresh_active_priorities(dsd_tg_policy_context* ctx);
static int tg_policy_entry_is_learned_alias(const dsd_tg_policy_entry* entry);

#ifdef DSD_NEO_TEST_HOOKS
static long s_alloc_fail_after = -1;
static long s_alloc_calls = 0;
static int s_fail_next_append_close = 0;
void dsd_tg_policy_test_alloc_reset(void);
void dsd_tg_policy_test_alloc_fail_after(long fail_after);
void dsd_tg_policy_test_fail_next_append_close(void);
#endif
static dsd_atomic_u64 s_next_context_id = {1u};

#ifdef DSD_NEO_TEST_HOOKS
static int
tg_policy_alloc_should_fail(void) {
    if (s_alloc_fail_after < 0) {
        return 0;
    }
    return s_alloc_calls >= s_alloc_fail_after;
}
#endif

static void* DSD_ATTR_USED
tg_policy_calloc(size_t n, size_t size) {
#ifdef DSD_NEO_TEST_HOOKS
    if (tg_policy_alloc_should_fail()) {
        return NULL;
    }
    s_alloc_calls++;
#endif
    return calloc(n, size);
}

static void* DSD_ATTR_USED
tg_policy_realloc(void* ptr, size_t size) {
#ifdef DSD_NEO_TEST_HOOKS
    if (tg_policy_alloc_should_fail()) {
        return NULL;
    }
    s_alloc_calls++;
#endif
    return realloc(ptr, size);
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_tg_policy_test_alloc_reset(void) {
    s_alloc_calls = 0;
    s_alloc_fail_after = -1;
}

void
dsd_tg_policy_test_alloc_fail_after(long fail_after) {
    s_alloc_calls = 0;
    s_alloc_fail_after = fail_after;
}

/* The next group-file append's final close reports failure, as a full disk does when the buffered row is flushed. */
void
dsd_tg_policy_test_fail_next_append_close(void) {
    s_fail_next_append_close = 1;
}
#endif

/* Close a group-file append stream: 0 when every buffered byte reached the file. */
static int
tg_policy_close_append(FILE* fp) {
    int rc = fclose(fp);
#ifdef DSD_NEO_TEST_HOOKS
    if (s_fail_next_append_close) {
        s_fail_next_append_close = 0;
        rc = EOF;
    }
#endif
    return rc;
}

static int
tg_policy_is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static char*
tg_policy_trim_inplace(char* s) {
    size_t len = 0;
    size_t start = 0;
    if (!s) {
        return NULL;
    }
    len = strlen(s);
    while (start < len && tg_policy_is_ascii_space((unsigned char)s[start])) {
        start++;
    }
    while (len > start && tg_policy_is_ascii_space((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s + start;
}

static void
tg_policy_safe_copy(char* dst, size_t dst_sz, const char* src) {
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    DSD_SNPRINTF(dst, dst_sz, "%s", src);
}

int
dsd_tg_policy_mode_blocks(const char* mode) {
    if (!mode) {
        return 0;
    }
    return (strcmp(mode, "B") == 0 || strcmp(mode, "DE") == 0);
}

void
dsd_tg_policy_media_normalize(const char* mode, uint8_t* audio, uint8_t* record, uint8_t* stream) {
    if (!audio || !record || !stream) {
        return;
    }
    *audio = (*audio != 0u) ? 1u : 0u;
    *record = (*record != 0u) ? 1u : 0u;
    *stream = (*stream != 0u) ? 1u : 0u;
    if (dsd_tg_policy_mode_blocks(mode)) {
        *audio = 0u;
    }
    if (!*audio) {
        *record = 0u;
        *stream = 0u;
    }
}

static void
tg_policy_defaults_from_mode(const char* mode, uint8_t* audio, uint8_t* record, uint8_t* stream) {
    uint8_t on = dsd_tg_policy_mode_blocks(mode) ? 0u : 1u;
    if (audio) {
        *audio = on;
    }
    if (record) {
        *record = on;
    }
    if (stream) {
        *stream = on;
    }
}

static void
tg_policy_normalize_entry(dsd_tg_policy_entry* e) {
    if (!e) {
        return;
    }
    e->preempt = (e->preempt != 0u) ? 1u : 0u;
    if (e->priority < 0) {
        e->priority = 0;
    } else if (e->priority > 100) {
        e->priority = 100;
    }
    dsd_tg_policy_media_normalize(e->mode, &e->audio, &e->record, &e->stream);
}

static int
tg_policy_mode_valid(const char* mode) {
    return mode && mode[0] != '\0' && strlen(mode) < sizeof(((dsd_tg_policy_entry*)0)->mode);
}

static void
tg_policy_entry_apply_mode(dsd_tg_policy_entry* e, const char* mode) {
    tg_policy_safe_copy(e->mode, sizeof(e->mode), mode);
    tg_policy_defaults_from_mode(e->mode, &e->audio, &e->record, &e->stream);
    tg_policy_normalize_entry(e);
}

static void
tg_policy_copy_entry_normalized(dsd_tg_policy_entry* dst, const dsd_tg_policy_entry* src) {
    if (!dst || !src) {
        return;
    }
    DSD_MEMSET(dst, 0, sizeof(*dst));
    dst->id_start = src->id_start;
    dst->id_end = src->id_end;
    tg_policy_safe_copy(dst->mode, sizeof(dst->mode), src->mode);
    tg_policy_safe_copy(dst->name, sizeof(dst->name), src->name);
    tg_policy_safe_copy(dst->tags, sizeof(dst->tags), src->tags);
    dst->priority = src->priority;
    dst->preempt = src->preempt;
    dst->audio = src->audio;
    dst->record = src->record;
    dst->stream = src->stream;
    dst->kind = src->kind;
    dst->source = src->source;
    dst->row = src->row;
    if (src->kind == DSD_TG_POLICY_ROW_PATTERN) {
        DSD_SNPRINTF(dst->pattern, sizeof(dst->pattern), "%.*s", (int)(sizeof(src->pattern) - 1U), src->pattern);
    }
    // Only a learned alias row has a scope, and an invalid scope is all zero, so scopes compare by their fields.
    if (src->kind == DSD_TG_POLICY_ROW_EXACT && src->source == DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS && src->scope.valid
        && src->scope.kind > DSD_ALIAS_SCOPE_NONE && src->scope.kind <= DSD_ALIAS_SCOPE_LAST) {
        dst->scope.kind = src->scope.kind;
        dst->scope.a = src->scope.a;
        dst->scope.b = src->scope.b;
        dst->scope.valid = 1U;
    }
    tg_policy_normalize_entry(dst);
}

static int
tg_policy_entry_valid_exact(const dsd_tg_policy_entry* e) {
    if (!e) {
        return 0;
    }
    if (e->kind != DSD_TG_POLICY_ROW_EXACT) {
        return 0;
    }
    return e->id_start == e->id_end;
}

static int
tg_policy_entry_valid_range(const dsd_tg_policy_entry* e) {
    if (!e) {
        return 0;
    }
    if (e->kind != DSD_TG_POLICY_ROW_RANGE) {
        return 0;
    }
    if (e->id_start > e->id_end) {
        return 0;
    }
    return e->id_start != e->id_end;
}

/* A pattern row: placeholder 0/0 bounds and a terminated pattern that parses. @p out (may be NULL) takes it parsed. */
static int
tg_policy_entry_valid_pattern(const dsd_tg_policy_entry* e, dsd_id_pattern* out) {
    dsd_id_pattern parsed;
    if (!e || e->kind != DSD_TG_POLICY_ROW_PATTERN || e->id_start != 0u || e->id_end != 0u
        || !memchr(e->pattern, '\0', sizeof(e->pattern))) {
        return 0;
    }
    if (dsd_id_pattern_parse(e->pattern, &parsed) != 0) {
        return 0;
    }
    if (out) {
        *out = parsed;
    }
    return 1;
}

static int
tg_policy_entry_valid(const dsd_tg_policy_entry* e) {
    if (!e) {
        return 0;
    }
    switch (e->kind) {
        case DSD_TG_POLICY_ROW_EXACT: return tg_policy_entry_valid_exact(e);
        case DSD_TG_POLICY_ROW_RANGE: return tg_policy_entry_valid_range(e);
        case DSD_TG_POLICY_ROW_PATTERN: return tg_policy_entry_valid_pattern(e, NULL);
        default: return 0;
    }
}

/* A stored pattern row's text as a dsd_id_pattern, with its rank. The text was validated canonical on insertion. */
static void
tg_policy_entry_pattern(const dsd_tg_policy_entry* e, dsd_id_pattern* out) {
    dsd_id_pattern_from_canonical(e->pattern, out);
}

static uint64_t
tg_policy_next_context_id(void) {
    uint64_t id = 0u;
    do {
        id = dsd_atomic_u64_fetch_add_relaxed(&s_next_context_id, 1u);
    } while (id == 0u);
    return id;
}

static dsd_tg_policy_context*
tg_policy_context_alloc(void) {
    dsd_tg_policy_context* ctx = (dsd_tg_policy_context*)tg_policy_calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    ctx->references = 1;
    ctx->context_id = tg_policy_next_context_id();
    ctx->snapshot_source_context_id = ctx->context_id;
    return ctx;
}

static void
tg_policy_context_free(void* ptr) {
    dsd_tg_policy_context* ctx = (dsd_tg_policy_context*)ptr;
    if (!ctx) {
        return;
    }
    if (--ctx->references != 0) {
        return;
    }
    free(ctx->table.entries);
    ctx->table.entries = NULL;
    ctx->table.keys = NULL;
    ctx->table.count = 0;
    ctx->table.capacity = 0;
    free(ctx->session_avoids);
    free(ctx);
}

static dsd_tg_policy_context* DSD_ATTR_USED
tg_policy_ctx_get_mut(dsd_state* state, int create_if_missing) {
    dsd_tg_policy_context* ctx = NULL;
    if (!state) {
        return NULL;
    }

    ctx = (dsd_tg_policy_context*)dsd_state_ext_get(state, DSD_STATE_EXT_CORE_TG_POLICY);
    if (ctx || !create_if_missing) {
        return ctx;
    }

    ctx = tg_policy_context_alloc();
    if (!ctx) {
        return NULL;
    }
    ctx->lazy = 1;
    if (dsd_state_ext_set(state, DSD_STATE_EXT_CORE_TG_POLICY, ctx, tg_policy_context_free) != 0) {
        tg_policy_context_free(ctx);
        return NULL;
    }
    return ctx;
}

static const dsd_tg_policy_context* DSD_ATTR_USED
tg_policy_ctx_get_const(const dsd_state* state) {
    if (!state) {
        return NULL;
    }
    return (const dsd_tg_policy_context*)dsd_state_ext_get_const(state, DSD_STATE_EXT_CORE_TG_POLICY);
}

/* Bytes per row of a table block: the entry and its key. */
#define TG_POLICY_ROW_BYTES (sizeof(dsd_tg_policy_entry) + sizeof(tg_policy_row_key))

static void
tg_policy_key_from_entry(tg_policy_row_key* key, const dsd_tg_policy_entry* e) {
    key->id_start = e->id_start;
    key->id_end = e->id_end;
    key->kind = e->kind;
    key->alias = tg_policy_entry_is_learned_alias(e) ? 1U : 0U;
}

/* Point the keys after @p capacity entries of the table's block and recompute every row's key. */
static void
tg_policy_table_sync_keys(dsd_tg_policy_table* table) {
    if (!table->entries) {
        table->keys = NULL;
        return;
    }
    table->keys = (tg_policy_row_key*)(void*)(table->entries + table->capacity);
    for (size_t i = 0; i < table->count; i++) {
        tg_policy_key_from_entry(&table->keys[i], &table->entries[i]);
    }
}

static int
tg_policy_table_reserve(dsd_tg_policy_context* ctx, size_t needed) {
    size_t target = 0;
    dsd_tg_policy_entry* next = NULL;
    if (!ctx) {
        return -1;
    }
    if (ctx->table.capacity >= needed) {
        return 0;
    }

    target = (ctx->table.capacity > 0) ? ctx->table.capacity : 16u;
    while (target < needed) {
        target *= 2u;
    }

    if (target > SIZE_MAX / TG_POLICY_ROW_BYTES) {
        return -1;
    }
    const size_t old_capacity = ctx->table.capacity;
    next = (dsd_tg_policy_entry*)tg_policy_realloc(ctx->table.entries, target * TG_POLICY_ROW_BYTES);
    if (!next) {
        return -1;
    }
    // The keys sat after the old capacity's entries: move them after the new capacity's.
    tg_policy_row_key* keys = (tg_policy_row_key*)(void*)(next + target);
    if (ctx->table.count > 0) {
        DSD_MEMMOVE(keys, (void*)(next + old_capacity), ctx->table.count * sizeof(*keys));
    }
    ctx->table.entries = next;
    ctx->table.keys = keys;
    ctx->table.capacity = target;
    return 0;
}

static int
tg_policy_find_policy_exact_idx_first(const dsd_tg_policy_context* ctx, uint32_t id) {
    if (!ctx) {
        return -1;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        const dsd_tg_policy_entry* e = &ctx->table.entries[i];
        if (e->kind == DSD_TG_POLICY_ROW_EXACT && e->id_start == id && e->id_end == id) {
            return (int)i;
        }
    }
    return -1;
}

/* A learned over-the-air radio alias: a row naming a radio, never a talkgroup. Persisted aliases come back as imported
 * mode-D rows, so the mode is the durable mark. */
static int
tg_policy_entry_is_learned_alias(const dsd_tg_policy_entry* entry) {
    return entry->source == DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS || strcmp(entry->mode, "D") == 0;
}

/* The first exact or range row with these bounds that is (@p alias 1) or is not (@p alias 0) a learned alias. A
 * pattern row's 0/0 bounds are a placeholder, never an address. */
static int
tg_policy_find_bounds_idx_kind(const dsd_tg_policy_context* ctx, uint32_t id_start, uint32_t id_end, int alias) {
    if (!ctx) {
        return -1;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        const dsd_tg_policy_entry* e = &ctx->table.entries[i];
        if (e->kind != DSD_TG_POLICY_ROW_PATTERN && e->id_start == id_start && e->id_end == id_end
            && tg_policy_entry_is_learned_alias(e) == (alias != 0)) {
            return (int)i;
        }
    }
    return -1;
}

/* The exact rows for one ID a lookup or a learn weighs: the first talkgroup/user row, the first imported alias row (a
 * mode-D row typed or loaded without a scope: it names the radio everywhere), the first learned alias row of @p scope
 * (NULL: of any scope), and the first learned row heard with no scope (which, as every learned row did before scopes,
 * names the radio everywhere, behind the scope's own row). -1 for none; the scan stops at the user row, which decides
 * alone. */
typedef struct {
    int user;
    int imported_alias;
    int learned_alias;
    int unscoped_alias;
} tg_policy_exact_rows;

static tg_policy_exact_rows
tg_policy_find_exact_rows(const dsd_tg_policy_context* ctx, uint32_t id, const dsd_alias_scope* scope) {
    tg_policy_exact_rows rows = {-1, -1, -1, -1};
    if (!ctx) {
        return rows;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        const tg_policy_row_key* k = &ctx->table.keys[i];
        if (k->kind != DSD_TG_POLICY_ROW_EXACT || k->id_start != id || k->id_end != id) {
            continue;
        }
        if (!k->alias) {
            rows.user = (int)i;
            break;
        }
        const dsd_tg_policy_entry* e = &ctx->table.entries[i];
        if (e->source != DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS) {
            if (rows.imported_alias < 0) {
                rows.imported_alias = (int)i;
            }
        } else if (rows.learned_alias < 0 && (!scope || dsd_alias_scope_equal(&e->scope, scope))) {
            rows.learned_alias = (int)i;
        } else if (rows.unscoped_alias < 0 && !e->scope.valid) {
            rows.unscoped_alias = (int)i;
        }
    }
    return rows;
}

/* The alias row that names the radio: an imported one, else the scope's learned one, else one learned with no scope.
 * -1 for none. */
static int
tg_policy_exact_rows_alias(const tg_policy_exact_rows* rows) {
    if (rows->imported_alias >= 0) {
        return rows->imported_alias;
    }
    return rows->learned_alias >= 0 ? rows->learned_alias : rows->unscoped_alias;
}

/* The row an edit by bounds addresses: the first non-alias row, else (@p take_alias) an exact alias row to take over. */
static int
tg_policy_find_edit_idx(const dsd_tg_policy_context* ctx, uint32_t id_start, uint32_t id_end, int take_alias) {
    const int user = tg_policy_find_bounds_idx_kind(ctx, id_start, id_end, 0);
    if (user >= 0 || !take_alias || id_start != id_end) {
        return user;
    }
    return tg_policy_find_bounds_idx_kind(ctx, id_start, id_end, 1);
}

static int tg_policy_lookup_exact_in_ctx(const dsd_tg_policy_context* ctx, uint32_t id, const dsd_alias_scope* scope,
                                         dsd_tg_policy_lookup* out);

static int DSD_ATTR_USED
tg_policy_lookup_exact_only(const dsd_state* state, uint32_t id, dsd_tg_policy_entry* out) {
    dsd_tg_policy_lookup lookup;
    dsd_alias_scope scope;
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    DSD_MEMSET(&lookup, 0, sizeof(lookup));
    (void)dsd_alias_scope_current(state, &scope);
    if (!tg_policy_lookup_exact_in_ctx(tg_policy_ctx_get_const(state), id, &scope, &lookup)) {
        return 0;
    }
    *out = lookup.entry;
    return 1;
}

/* Every mutation advances the generation (snapshots re-copy). A structural one also moves the edit anchor; a wrap is
 * structural so the edit interval stays bounded. */
static void
tg_policy_table_note_changed(dsd_tg_policy_context* ctx, int structural) {
    if (!ctx) {
        return;
    }
    ctx->table.generation++;
    if (ctx->table.generation == 0u) {
        ctx->table.generation = 1u;
        structural = 1;
    }
    if (structural) {
        ctx->table.structural_generation = ctx->table.generation;
        ctx->lazy = 0;
    }
    tg_policy_refresh_active_priorities(ctx);
}

/* A mutation that edited, replaced, removed or reordered rows: every key is recomputed (O(rows), at edit pace).
 * Appends set their own key and call tg_policy_table_note_changed(). */
static void
tg_policy_table_note_mutation_kind(dsd_tg_policy_context* ctx, int structural) {
    if (!ctx) {
        return;
    }
    tg_policy_table_sync_keys(&ctx->table);
    tg_policy_table_note_changed(ctx, structural);
}

static void
tg_policy_table_note_mutation(dsd_tg_policy_context* ctx) {
    tg_policy_table_note_mutation_kind(ctx, 1);
}

static size_t
tg_policy_avoid_lower_bound(const dsd_tg_policy_context* ctx, uint32_t id) {
    size_t lo = 0;
    size_t hi = ctx ? ctx->session_avoid_count : 0;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (ctx->session_avoids[mid] < id) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

int
dsd_tg_policy_session_avoid_contains(const dsd_state* state, uint32_t id) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    const size_t index = tg_policy_avoid_lower_bound(ctx, id);
    return ctx && index < ctx->session_avoid_count && ctx->session_avoids[index] == id;
}

size_t
dsd_tg_policy_session_avoid_count(const dsd_state* state, uint32_t start, uint32_t end) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (!ctx || start > end) {
        return 0;
    }
    const size_t after = end == UINT32_MAX ? ctx->session_avoid_count : tg_policy_avoid_lower_bound(ctx, end + 1U);
    return after - tg_policy_avoid_lower_bound(ctx, start);
}

size_t
dsd_tg_policy_session_avoid_count_pattern(const dsd_state* state, const char* pattern) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    dsd_id_pattern parsed;
    if (!ctx || dsd_id_pattern_parse(pattern, &parsed) != 0) {
        return 0;
    }
    size_t count = 0;
    for (size_t i = 0; i < ctx->session_avoid_count; i++) {
        count += dsd_id_pattern_match(&parsed, ctx->session_avoids[i]) ? 1U : 0U;
    }
    return count;
}

static int
tg_policy_avoid_reserve(dsd_tg_policy_context* ctx) {
    if (ctx->session_avoid_count < ctx->session_avoid_capacity) {
        return 0;
    }
    const size_t max_capacity = SIZE_MAX / sizeof(*ctx->session_avoids);
    const size_t capacity = ctx->session_avoid_capacity ? ctx->session_avoid_capacity : 8U;
    if (capacity > max_capacity / 2U) {
        return -1;
    }
    uint32_t* ids = tg_policy_realloc(ctx->session_avoids, capacity * 2U * sizeof(*ids));
    if (!ids) {
        return -1;
    }
    ctx->session_avoids = ids;
    ctx->session_avoid_capacity = capacity * 2U;
    return 0;
}

int
dsd_tg_policy_session_avoid_add(dsd_state* state, uint32_t id) {
    if (!state || !id) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    const int created = ctx == NULL;
    if (created) {
        ctx = tg_policy_context_alloc();
        if (ctx) {
            ctx->lazy = 1;
        }
    }
    if (!ctx) {
        return -1;
    }
    const size_t index = tg_policy_avoid_lower_bound(ctx, id);
    if (index < ctx->session_avoid_count && ctx->session_avoids[index] == id) {
        return 0;
    }
    if (tg_policy_avoid_reserve(ctx) != 0) {
        if (created) {
            tg_policy_context_free(ctx);
        }
        return -1;
    }
    if (created && dsd_state_ext_set(state, DSD_STATE_EXT_CORE_TG_POLICY, ctx, tg_policy_context_free) != 0) {
        tg_policy_context_free(ctx);
        return -1;
    }
    DSD_MEMMOVE(&ctx->session_avoids[index + 1U], &ctx->session_avoids[index],
                (ctx->session_avoid_count - index) * sizeof(*ctx->session_avoids));
    ctx->session_avoids[index] = id;
    ++ctx->session_avoid_count;
    /* The avoids sit outside the rows, so the row keys stay as they are. */
    tg_policy_table_note_changed(ctx, 0);
    return 0;
}

void
dsd_tg_policy_session_avoid_clear(dsd_state* state) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (ctx && ctx->session_avoid_count) {
        ctx->session_avoid_count = 0;
        tg_policy_table_note_changed(ctx, 0);
    }
}

static int
tg_policy_call_skip_fresh(const dsd_tg_policy_context* ctx, size_t index, double now_mono_s) {
    const double armed = ctx->call_skips.entries[index].armed_m;
    const double seen = ctx->call_skips.entries[index].fallback ? armed : ctx->call_skips.entries[index].last_seen_m;
    return now_mono_s - armed <= DSD_TG_CALL_SKIP_MAX_AGE_S && now_mono_s - seen <= DSD_TG_CALL_SKIP_QUIET_S;
}

int
dsd_tg_policy_call_skip_arm(dsd_state* state, uint32_t id, uint32_t src, int fallback, double now_mono_s) {
    if (!state || !id) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    size_t index = 0;
    size_t stalest = 0;
    for (; index < ctx->call_skips.count; ++index) {
        if (ctx->call_skips.entries[index].id == id) {
            break;
        }
        if (ctx->call_skips.entries[index].last_seen_m < ctx->call_skips.entries[stalest].last_seen_m) {
            stalest = index;
        }
    }
    if (index == ctx->call_skips.count) {
        if (index == DSD_TG_CALL_SKIP_MAX) {
            index = stalest;
        } else {
            ++ctx->call_skips.count;
        }
    }
    ctx->call_skips.entries[index].id = id;
    ctx->call_skips.entries[index].src = src;
    ctx->call_skips.entries[index].armed_m = now_mono_s;
    ctx->call_skips.entries[index].last_seen_m = now_mono_s;
    ctx->call_skips.entries[index].fallback = fallback != 0;
    return 0;
}

int
dsd_tg_policy_call_skip_touch(dsd_state* state, uint32_t id, double now_mono_s) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx || !id) {
        return 0;
    }
    for (size_t i = 0; i < ctx->call_skips.count; ++i) {
        if (ctx->call_skips.entries[i].id != id) {
            continue;
        }
        if (!tg_policy_call_skip_fresh(ctx, i, now_mono_s)) {
            ctx->call_skips.entries[i] = ctx->call_skips.entries[--ctx->call_skips.count];
            return 0;
        }
        if (ctx->call_skips.entries[i].fallback) {
            return 0;
        }
        ctx->call_skips.entries[i].last_seen_m = now_mono_s;
        return 1;
    }
    return 0;
}

int
dsd_tg_policy_call_skip_active(const dsd_state* state, uint32_t id, double now_mono_s) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (ctx && id) {
        for (size_t i = 0; i < ctx->call_skips.count; ++i) {
            if (ctx->call_skips.entries[i].id == id) {
                return tg_policy_call_skip_fresh(ctx, i, now_mono_s);
            }
        }
    }
    return 0;
}

int
dsd_tg_policy_call_skip_empty(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    return !ctx || ctx->call_skips.count == 0;
}

size_t
dsd_tg_policy_call_skip_count(const dsd_state* state, double now_mono_s) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    size_t count = 0;
    if (ctx) {
        for (size_t i = 0; i < ctx->call_skips.count; ++i) {
            count += tg_policy_call_skip_fresh(ctx, i, now_mono_s) != 0;
        }
    }
    return count;
}

void
dsd_tg_policy_call_skip_clear(dsd_state* state) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (ctx) {
        ctx->call_skips.count = 0;
    }
}

static int
tg_policy_call_skip_blocking(const dsd_state* state, uint32_t id) {
    if (dsd_tg_policy_call_skip_empty(state)) {
        return 0;
    }
    return dsd_tg_policy_call_skip_active(state, id, dsd_decode_now_mono_s());
}

int
dsd_tg_policy_make_exact_entry(uint32_t id, const char* mode, const char* name, dsd_tg_policy_entry_source source,
                               dsd_tg_policy_entry* out) {
    if (!out || !mode || !name) {
        return 1;
    }

    DSD_MEMSET(out, 0, sizeof(*out));
    out->id_start = id;
    out->id_end = id;
    tg_policy_safe_copy(out->mode, sizeof(out->mode), mode);
    tg_policy_safe_copy(out->name, sizeof(out->name), name);
    out->priority = 0;
    out->preempt = 0;
    tg_policy_defaults_from_mode(out->mode, &out->audio, &out->record, &out->stream);
    out->kind = DSD_TG_POLICY_ROW_EXACT;
    out->source = (uint8_t)source;
    out->row = 0;
    return 0;
}

/* The row a store keeps for @p entry: normalised, a pattern in canonical form. 1 when a store refuses the row. */
static int
tg_policy_canonical_entry(const dsd_tg_policy_entry* entry, dsd_tg_policy_entry* out) {
    if (!tg_policy_entry_valid(entry)) {
        return 1;
    }
    tg_policy_copy_entry_normalized(out, entry);
    if (out->kind == DSD_TG_POLICY_ROW_PATTERN) {
        // Stored, keyed and exported in canonical form.
        dsd_id_pattern parsed;
        (void)tg_policy_entry_valid_pattern(out, &parsed);
        DSD_SNPRINTF(out->pattern, sizeof(out->pattern), "%s", parsed.text);
    }
    return 0;
}

static uint64_t
tg_policy_hash_bytes(uint64_t hash, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < len; i++) {
        hash ^= p[i];
        hash *= DSD_FNV1A64_PRIME;
    }
    return hash;
}

static uint64_t
tg_policy_hash_u32(uint64_t hash, uint32_t v) {
    const unsigned char bytes[4] = {(unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16),
                                    (unsigned char)(v >> 24)};
    return tg_policy_hash_bytes(hash, bytes, sizeof bytes);
}

/* A text field with its terminator, so adjacent fields cannot run together. */
static uint64_t
tg_policy_hash_text(uint64_t hash, const char* text, size_t cap) {
    const char* end = memchr(text, '\0', cap);
    return tg_policy_hash_bytes(hash, text, (end ? (size_t)(end - text) : cap) + 1U);
}

int
dsd_tg_policy_rows_hash_fold(uint64_t* hash, const dsd_tg_policy_entry* entry) {
    dsd_tg_policy_entry row;
    if (!hash || !entry || tg_policy_canonical_entry(entry, &row) != 0) {
        return 1;
    }
    const unsigned char flags[6] = {row.kind, row.preempt, row.audio, row.record, row.stream, 0x1EU};
    uint64_t h = tg_policy_hash_u32(*hash, row.id_start);
    h = tg_policy_hash_u32(h, row.id_end);
    h = tg_policy_hash_u32(h, (uint32_t)row.priority);
    h = tg_policy_hash_text(h, row.pattern, sizeof row.pattern);
    h = tg_policy_hash_text(h, row.mode, sizeof row.mode);
    h = tg_policy_hash_text(h, row.name, sizeof row.name);
    h = tg_policy_hash_text(h, row.tags, sizeof row.tags);
    h = tg_policy_hash_bytes(h, flags, sizeof flags);
    if (row.scope.valid) {
        // A learned row's scope is read from its file line, so a changed scope cell is a changed row.
        const unsigned char scope_kind[2] = {0x5CU, row.scope.kind};
        h = tg_policy_hash_bytes(h, scope_kind, sizeof scope_kind);
        h = tg_policy_hash_u32(h, row.scope.a);
        h = tg_policy_hash_u32(h, row.scope.b);
    }
    *hash = h;
    return 0;
}

/* Whether @p a and @p b are one path. Windows takes '/' and '\\' for the same, and a name that was expanded can have both. */
static int
tg_policy_same_path(const char* a, const char* b) {
#if DSD_PLATFORM_WIN_NATIVE
    for (; *a != '\0' && (*a == *b || ((*a == '/' || *a == '\\') && (*b == '/' || *b == '\\'))); a++) {
        b++;
    }
    return *a == *b;
#else
    return strcmp(a, b) == 0;
#endif
}

/* The option calls the list's file @p named. One too long to be the option's is no name for it. */
static void
tg_policy_name_list(dsd_tg_policy_store* store, const char* named) {
    DSD_SNPRINTF(store->baseline.named, sizeof store->baseline.named, "%s",
                 strlen(named) < sizeof store->baseline.named ? named : "");
}

void
dsd_tg_policy_store_set_baseline(dsd_tg_policy_store* store, const char* named, const char* file, uint64_t rows_hash,
                                 int there) {
    if (!store || !file || file[0] == '\0' || strlen(file) >= sizeof store->baseline.path) {
        return;
    }
    if (!store->baseline.valid || !tg_policy_same_path(store->baseline.path, file)) {
        DSD_SNPRINTF(store->baseline.path, sizeof store->baseline.path, "%s", file);
        store->baseline.named[0] = '\0';
        store->baseline.guard = 0U;
        store->baseline.there = 0U;
    }
    if (named) {
        tg_policy_name_list(store, named);
    }
    store->baseline.rows_hash = rows_hash;
    if (there) { /* a later look that finds nothing takes nothing back: the file is gone then */
        store->baseline.there = 1U;
    }
    store->baseline.valid = 1;
}

/* Which file each managed baseline stands for, by number from 1. A rewrite puts another file at the path for every list
 * read from the old one (a row's own list naming the session's file), so those share a number. Session's thread only;
 * numbers are never taken back, a list's being all that is kept of one. */
static dsd_file_object_t* s_guard_files;
static size_t s_guard_count;

void
dsd_tg_policy_store_guard_file(dsd_tg_policy_store* store, const dsd_file_object_t* file) {
    if (!store || !store->baseline.valid || (file->kind == 0 && store->baseline.guard > 0U)) {
        return; // a later look that finds nothing: the list is still that file's
    }
    size_t guard = 1U;
    while (guard <= s_guard_count && dsd_file_object_same(&s_guard_files[guard - 1U], file) != 1) {
        guard++;
    }
    if (guard > s_guard_count) {
        dsd_file_object_t* grown = (dsd_file_object_t*)realloc(s_guard_files, guard * sizeof *grown);
        if (!grown) {
            store->incomplete = 1; // written back to no file until it is reloaded
            return;
        }
        s_guard_files = grown;
        s_guard_files[s_guard_count++] = *file;
    }
    store->baseline.guard = guard;
}

void
dsd_tg_policy_guard_file(dsd_state* state, const dsd_file_object_t* file) {
    dsd_tg_policy_store_guard_file(tg_policy_ctx_get_mut(state, 0), file);
}

int
dsd_tg_policy_set_baseline(dsd_state* state, const char* named, const char* file, uint64_t rows_hash, int there) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    dsd_tg_policy_store_set_baseline(ctx, named, file, rows_hash, there);
    return 0;
}

/* Whether the store has a baseline for @p path. */
static int
tg_policy_baseline_for(const dsd_tg_policy_context* ctx, const char* path) {
    return ctx && ctx->baseline.valid && tg_policy_same_path(ctx->baseline.path, path);
}

/* The list in force was written to @p path, whole or a row, and the option calls that @p named: the next write finds the
 * file by it, whatever "$NAME" is then. */
static void
tg_policy_name_written(dsd_state* state, const char* named, const char* path) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (tg_policy_baseline_for(ctx, path)) {
        tg_policy_name_list(ctx, named);
    }
}

/* The one file that opts->group_in_file stands for, to append to and to write: the one that a list of that name was read
 * from, whose "~" and "$NAME" were expanded then, or was exported to, which is the very path that was chosen. A name that
 * no list has is expanded as a load would. 0, or -1 when it cannot be. */
static int
tg_policy_group_file_path(const dsd_opts* opts, const dsd_state* state, char* out, size_t out_size) {
    dsd_tg_policy_store* held = NULL;
    (void)dsd_scan_groups_held_store(state, &held);
    const dsd_tg_policy_context* lists[2] = {tg_policy_ctx_get_const(state), held};
    for (size_t i = 0; i < 2; i++) {
        if (lists[i] && lists[i]->baseline.valid && strcmp(lists[i]->baseline.named, opts->group_in_file) == 0) {
            DSD_SNPRINTF(out, out_size, "%s", lists[i]->baseline.path);
            return 0;
        }
    }
    return dsd_path_expand_user(opts->group_in_file, out, out_size);
}

static int
tg_policy_store_append_kind(dsd_tg_policy_store* store, const dsd_tg_policy_entry* entry, int structural) {
    dsd_tg_policy_entry normalized;
    if (!store || tg_policy_canonical_entry(entry, &normalized) != 0) {
        return 1;
    }
    if (tg_policy_table_reserve(store, store->table.count + 1) != 0) {
        return -1;
    }
    tg_policy_key_from_entry(&store->table.keys[store->table.count], &normalized);
    store->table.entries[store->table.count++] = normalized;
    if (normalized.kind == DSD_TG_POLICY_ROW_PATTERN) {
        store->table.pattern_count++;
    }
    tg_policy_table_note_changed(store, structural);
    return 0;
}

int
dsd_tg_policy_store_append(dsd_tg_policy_store* store, const dsd_tg_policy_entry* entry) {
    return tg_policy_store_append_kind(store, entry, 1);
}

int
dsd_tg_policy_add_range_entry(dsd_state* state, const dsd_tg_policy_entry* entry) {
    if (!state || !entry || !tg_policy_entry_valid_range(entry)) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    return ctx ? dsd_tg_policy_store_append(ctx, entry) : -1;
}

int
dsd_tg_policy_add_pattern_entry(dsd_state* state, const dsd_tg_policy_entry* entry) {
    if (!state || !tg_policy_entry_valid_pattern(entry, NULL)) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    return ctx ? dsd_tg_policy_store_append(ctx, entry) : -1;
}

int
dsd_tg_policy_append_exact(dsd_state* state, const dsd_tg_policy_entry* entry) {
    if (!state || !entry || !tg_policy_entry_valid_exact(entry)) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    return ctx ? dsd_tg_policy_store_append(ctx, entry) : -1;
}

// The fields a learned (over-the-air alias) row carries: its name and its mode. Both are compared normalised, as stored.
static int
tg_policy_learned_fields_equal(const dsd_tg_policy_entry* stored, const dsd_tg_policy_entry* normalized) {
    return strcmp(stored->name, normalized->name) == 0 && strcmp(stored->mode, normalized->mode) == 0;
}

dsd_tg_policy_learn_result
dsd_tg_policy_learn_exact(dsd_state* state, const dsd_tg_policy_entry* entry) {
    dsd_tg_policy_entry normalized;
    if (!state || !entry || !tg_policy_entry_valid_exact(entry)
        || entry->source != DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    tg_policy_copy_entry_normalized(&normalized, entry);
    if (!normalized.scope.valid) {
        // The scope a learn comes from is the reception's (<dsd-neo/core/alias_learn.h>).
        (void)dsd_alias_scope_current(state, &normalized.scope);
    }
    // A learned alias only ever appends or replaces an alias row: it moves the generation for snapshots but leaves
    // every row a frontend edits where it was, so edits captured before it stay valid.
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return DSD_TG_POLICY_LEARN_FAILED;
    }
    // Another scope's learned row is another radio's: only this scope's row is compared and replaced.
    const tg_policy_exact_rows rows = tg_policy_find_exact_rows(ctx, normalized.id_start, &normalized.scope);
    if (rows.user >= 0 || rows.imported_alias >= 0) {
        // A talkgroup/user row, or an alias the user typed or an older file holds without a scope, wins.
        return DSD_TG_POLICY_LEARN_KEPT;
    }
    if (rows.learned_alias < 0) {
        return tg_policy_store_append_kind(ctx, &normalized, 0) == 0 ? DSD_TG_POLICY_LEARN_ADDED
                                                                     : DSD_TG_POLICY_LEARN_FAILED;
    }
    dsd_tg_policy_entry* stored = &ctx->table.entries[rows.learned_alias];
    if (tg_policy_learned_fields_equal(stored, &normalized)) {
        return DSD_TG_POLICY_LEARN_UNCHANGED;
    }
    *stored = normalized;
    tg_policy_table_note_mutation_kind(ctx, 0);
    return DSD_TG_POLICY_LEARN_REPLACED;
}

int
dsd_tg_policy_upsert_exact(dsd_state* state, const dsd_tg_policy_entry* entry, dsd_tg_policy_upsert_mode mode) {
    dsd_tg_policy_context* ctx = NULL;
    dsd_tg_policy_entry normalized;
    int policy_idx = -1;

    if (!state || !entry) {
        return 1;
    }
    if (!tg_policy_entry_valid_exact(entry)) {
        return 1;
    }
    tg_policy_copy_entry_normalized(&normalized, entry);

    ctx = tg_policy_ctx_get_mut(state, mode != DSD_TG_POLICY_UPSERT_ADD_IF_MISSING);
    policy_idx = tg_policy_find_policy_exact_idx_first(ctx, normalized.id_start);

    if (mode == DSD_TG_POLICY_UPSERT_ADD_IF_MISSING) {
        if (policy_idx >= 0) {
            return 0;
        }
        return dsd_tg_policy_append_exact(state, &normalized);
    }

    if (!ctx) {
        return -1;
    }

    if (mode == DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY) {
        if (policy_idx < 0) {
            return 0;
        }
        if (ctx->table.entries[policy_idx].source != DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS) {
            return 0;
        }
        // A repeat of what the row already says changes nothing, so it must not bump the generation (every
        // frontend snapshot copies the table when the generation moves).
        if (tg_policy_learned_fields_equal(&ctx->table.entries[policy_idx], &normalized)) {
            return 0;
        }
        ctx->table.entries[policy_idx] = normalized;
        tg_policy_table_note_mutation(ctx);
        return 0;
    }

    if (policy_idx < 0) {
        return dsd_tg_policy_append_exact(state, &normalized);
    }
    ctx->table.entries[policy_idx] = normalized;
    tg_policy_table_note_mutation(ctx);
    return 0;
}

size_t
dsd_tg_policy_entry_count(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    return ctx ? ctx->table.count : 0;
}

int
dsd_tg_policy_entry_at(const dsd_state* state, size_t index, dsd_tg_policy_entry* out) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!ctx || index >= ctx->table.count) {
        return 0;
    }
    *out = ctx->table.entries[index];
    return 1;
}

void
dsd_tg_policy_table_version(const dsd_state* state, uint64_t* out_context_id, unsigned int* out_generation) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (out_context_id) {
        *out_context_id = ctx ? ctx->snapshot_source_context_id : 0;
    }
    if (out_generation) {
        *out_generation = ctx ? ctx->table.generation : 0;
    }
}

int
dsd_tg_policy_set_mode(dsd_state* state, uint32_t id_start, uint32_t id_end, const char* mode) {
    if (!state || !tg_policy_mode_valid(mode) || id_start > id_end) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    int index = tg_policy_find_edit_idx(ctx, id_start, id_end, 1);
    if (index >= 0) {
        dsd_tg_policy_entry* entry = &ctx->table.entries[index];
        if (tg_policy_entry_is_learned_alias(entry)) {
            // An explicit TG edit takes ownership of an alias collision; radio metadata is not TG metadata.
            dsd_tg_policy_make_exact_entry(id_start, mode, "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT, entry);
        } else {
            tg_policy_entry_apply_mode(entry, mode);
        }
        tg_policy_table_note_mutation(ctx);
        return 0;
    }
    if (id_start != id_end) {
        return 1;
    }
    dsd_tg_policy_entry entry;
    dsd_tg_policy_make_exact_entry(id_start, mode, "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT, &entry);
    return dsd_tg_policy_store_append(ctx, &entry);
}

int
dsd_tg_policy_set_mode_at(dsd_state* state, size_t index, const char* mode) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx || index >= ctx->table.count || !tg_policy_mode_valid(mode)) {
        return 1;
    }
    tg_policy_entry_apply_mode(&ctx->table.entries[index], mode);
    tg_policy_table_note_mutation(ctx);
    return 0;
}

static int
tg_policy_row_editable(const dsd_tg_policy_entry* entry) {
    return !tg_policy_entry_is_learned_alias(entry);
}

static int
tg_policy_listen_fields_invalid(const dsd_tg_policy_entry* values, uint32_t mask) {
    return ((mask & DSD_TG_POLICY_FIELD_LISTEN)
            && (!memchr(values->mode, 0, sizeof values->mode)
                || (strcmp(values->mode, "A") != 0 && strcmp(values->mode, "B") != 0)));
}

static int
tg_policy_other_fields_invalid(const dsd_tg_policy_entry* values, uint32_t mask) {
    if ((mask & DSD_TG_POLICY_FIELD_PRIORITY) && (values->priority < 0 || values->priority > 100)) {
        return 1;
    }
    if ((mask & DSD_TG_POLICY_FIELD_PREEMPT) && values->preempt > 1) {
        return 1;
    }
    if ((mask & DSD_TG_POLICY_FIELD_RECORD) && values->record > 1) {
        return 1;
    }
    if ((mask & DSD_TG_POLICY_FIELD_NAME) && !memchr(values->name, 0, sizeof values->name)) {
        return 1;
    }
    return (mask & DSD_TG_POLICY_FIELD_TAGS) && !memchr(values->tags, 0, sizeof values->tags);
}

static void
tg_policy_apply_fields(dsd_tg_policy_entry* entry, const dsd_tg_policy_entry* values, uint32_t mask) {
    if (mask & DSD_TG_POLICY_FIELD_LISTEN) {
        tg_policy_entry_apply_mode(entry, values->mode);
    }
    if (mask & DSD_TG_POLICY_FIELD_PRIORITY) {
        entry->priority = values->priority;
    }
    if (mask & DSD_TG_POLICY_FIELD_PREEMPT) {
        entry->preempt = values->preempt;
    }
    if (mask & DSD_TG_POLICY_FIELD_NAME) {
        tg_policy_safe_copy(entry->name, sizeof entry->name, values->name);
    }
    if (mask & DSD_TG_POLICY_FIELD_TAGS) {
        tg_policy_safe_copy(entry->tags, sizeof entry->tags, values->tags);
    }
    if (mask & DSD_TG_POLICY_FIELD_RECORD) {
        /* After the mode, which re-derives record; a row that blocks or plays no audio still records nothing. */
        entry->record = values->record;
        tg_policy_normalize_entry(entry);
    }
}

static int
tg_policy_fields_invalid(const dsd_tg_policy_entry* values, uint32_t mask) {
    const uint32_t all = DSD_TG_POLICY_FIELD_LISTEN | DSD_TG_POLICY_FIELD_PRIORITY | DSD_TG_POLICY_FIELD_PREEMPT
                         | DSD_TG_POLICY_FIELD_NAME | DSD_TG_POLICY_FIELD_TAGS | DSD_TG_POLICY_FIELD_RECORD;
    return !values || !mask || (mask & ~all) || tg_policy_listen_fields_invalid(values, mask)
           || tg_policy_other_fields_invalid(values, mask);
}

/* Whether @p e is the row a token or captured selection names: the same kind, and the same bounds (exact, range) or
 * the same canonical pattern text (pattern; @p pattern is the token's text, canonicalised here). */
static int
tg_policy_entry_has_key(const dsd_tg_policy_entry* e, uint8_t kind, uint32_t id_start, uint32_t id_end,
                        const char* pattern) {
    if (e->kind != kind) {
        return 0;
    }
    if (kind != DSD_TG_POLICY_ROW_PATTERN) {
        // An exact or range token carries no pattern text: stray text names no row.
        return pattern[0] == '\0' && e->id_start == id_start && e->id_end == id_end;
    }
    dsd_id_pattern parsed;
    return memchr(pattern, '\0', DSD_ID_PATTERN_TEXT_MAX) != NULL && dsd_id_pattern_parse(pattern, &parsed) == 0
           && strcmp(parsed.text, e->pattern) == 0;
}

/* The row a token names, or -1 when the index is out of the table, the row there has another kind or key, or it is a
 * learned alias (frontends never list one for editing). */
static int
tg_policy_find_key_idx(const dsd_tg_policy_context* ctx, const dsd_tg_policy_row_key* key) {
    if (!ctx || key->table_index < 0 || (size_t)key->table_index >= ctx->table.count) {
        return -1;
    }
    const dsd_tg_policy_entry* e = &ctx->table.entries[key->table_index];
    if (!tg_policy_entry_has_key(e, key->kind, key->id_start, key->id_end, key->pattern)
        || !tg_policy_row_editable(e)) {
        return -1;
    }
    return (int)key->table_index;
}

int
dsd_tg_policy_set_fields(dsd_state* state, uint32_t id_start, uint32_t id_end, const dsd_tg_policy_entry* values,
                         uint32_t mask) {
    if (!state || id_start > id_end || tg_policy_fields_invalid(values, mask)) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    int index = tg_policy_find_edit_idx(ctx, id_start, id_end, 1);
    dsd_tg_policy_entry entry;
    if (index >= 0) {
        entry = ctx->table.entries[index];
        if (!tg_policy_row_editable(&entry)) {
            // An explicit TG edit takes ownership of an alias collision, as dsd_tg_policy_set_mode() does.
            dsd_tg_policy_make_exact_entry(id_start, "A", "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT, &entry);
        }
    } else {
        dsd_tg_policy_make_exact_entry(id_start, "A", "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT, &entry);
        entry.id_end = id_end;
        entry.kind = id_start != id_end ? DSD_TG_POLICY_ROW_RANGE : DSD_TG_POLICY_ROW_EXACT;
    }
    tg_policy_apply_fields(&entry, values, mask);
    if (index < 0) {
        return dsd_tg_policy_store_append(ctx, &entry);
    }
    ctx->table.entries[index] = entry;
    tg_policy_table_note_mutation(ctx);
    return 0;
}

/* A token checked before it addresses anything: a capture still valid, and an index or a bounds-only (-1) edit of an
 * exact or range row. */
static int
tg_policy_key_usable(const dsd_state* state, uint64_t context, unsigned int generation,
                     const dsd_tg_policy_row_key* key) {
    if (!state || !key || key->table_index < -1 || (key->table_index == -1 && key->kind == DSD_TG_POLICY_ROW_PATTERN)) {
        return 0;
    }
    return dsd_tg_policy_edit_version_valid(state, context, generation);
}

int
dsd_tg_policy_set_fields_key(dsd_state* state, uint64_t context, unsigned int generation,
                             const dsd_tg_policy_row_key* key, const dsd_tg_policy_entry* values, uint32_t mask) {
    if (tg_policy_fields_invalid(values, mask) || !tg_policy_key_usable(state, context, generation, key)) {
        return 1;
    }
    if (key->table_index == -1) {
        return dsd_tg_policy_set_fields(state, key->id_start, key->id_end, values, mask);
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx) {
        return 1;
    }
    const int index = tg_policy_find_key_idx(ctx, key);
    if (index < 0) {
        return 1;
    }
    tg_policy_apply_fields(&ctx->table.entries[index], values, mask);
    tg_policy_table_note_mutation(ctx);
    return 0;
}

static int
selection_key_compare(const void* left, const void* right) {
    const uint64_t a = *(const uint64_t*)left, b = *(const uint64_t*)right;
    return (a > b) - (a < b);
}

static int
selection_has_duplicates(const dsd_tg_policy_selection* selection, size_t count) {
    if (count > SIZE_MAX / sizeof(uint64_t)) {
        return -1;
    }
    uint64_t* keys = tg_policy_calloc(count, sizeof(*keys));
    if (!keys) {
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        keys[i] = selection[i].policy_index >= 0 ? (uint64_t)selection[i].policy_index
                                                 : (UINT64_C(1) << 63) | selection[i].id_start;
    }
    qsort(keys, count, sizeof(*keys), selection_key_compare);
    int duplicate = 0;
    for (size_t i = 1; i < count; ++i) {
        duplicate |= keys[i] == keys[i - 1];
    }
    free(keys);
    return duplicate;
}

static int
prepare_selection_entry(const dsd_tg_policy_context* ctx, dsd_tg_policy_entry* entries, size_t old_count, size_t* used,
                        const dsd_tg_policy_selection* item, int listening) {
    if (item->policy_index < -1) {
        return 1;
    }
    size_t row;
    if (item->policy_index >= 0) {
        // A listed row is named by its key, so a range starting at 0 and a pattern row (0/0 bounds) are rows like any.
        row = (size_t)item->policy_index;
        if (row >= old_count
            || !tg_policy_entry_has_key(&entries[row], item->kind, item->id_start, item->id_end, item->pattern)
            || !tg_policy_row_editable(&entries[row])) {
            return 1;
        }
    } else {
        if (item->kind != DSD_TG_POLICY_ROW_EXACT || !item->id_start || item->id_start != item->id_end) {
            return 1;
        }
        if (tg_policy_find_bounds_idx_kind(ctx, item->id_start, item->id_end, 0) >= 0) {
            return 1;
        }
        // A heard talkgroup whose ID only collides with a learned alias takes that row over, as an edit does.
        const int alias = tg_policy_find_bounds_idx_kind(ctx, item->id_start, item->id_end, 1);
        row = alias >= 0 ? (size_t)alias : (*used)++;
        dsd_tg_policy_make_exact_entry(item->id_start, "A", "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT, &entries[row]);
    }
    tg_policy_entry_apply_mode(&entries[row], listening ? "A" : "B");
    return 0;
}

static dsd_tg_policy_context*
selection_new_context(dsd_state* state) {
    dsd_tg_policy_context* ctx = tg_policy_context_alloc();
    if (ctx && dsd_state_ext_set(state, DSD_STATE_EXT_CORE_TG_POLICY, ctx, tg_policy_context_free)) {
        tg_policy_context_free(ctx);
        return NULL;
    }
    return ctx;
}

int
dsd_tg_policy_edit_version_valid(const dsd_state* state, uint64_t context, unsigned int generation) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    uint64_t current_context = 0;
    unsigned int current_generation = 0;
    dsd_tg_policy_table_version(state, &current_context, &current_generation);
    if (!ctx) {
        return context == 0u && generation == 0u;
    }
    if (context == current_context) {
        const unsigned int anchor = ctx->table.structural_generation;
        return generation - anchor <= current_generation - anchor;
    }
    return context == 0u && generation == 0u && ctx->lazy && ctx->table.structural_generation == 0u;
}

int
dsd_tg_policy_set_listening_selection(dsd_state* state, uint64_t context, unsigned int generation,
                                      const dsd_tg_policy_selection* selection, size_t count, int listening) {
    if (!state || !selection || !count || (unsigned int)listening > 1U) {
        return 1;
    }
    if (!dsd_tg_policy_edit_version_valid(state, context, generation)) {
        return 1;
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    const int duplicates = selection_has_duplicates(selection, count);
    if (duplicates) {
        return duplicates;
    }
    const size_t old_count = ctx ? ctx->table.count : 0;
    if (count > SIZE_MAX / TG_POLICY_ROW_BYTES - old_count) {
        return -1;
    }
    const size_t capacity = old_count + count;
    dsd_tg_policy_entry* entries = tg_policy_calloc(capacity, TG_POLICY_ROW_BYTES);
    if (!entries) {
        return -1;
    }
    if (old_count) {
        DSD_MEMCPY(entries, ctx->table.entries, old_count * sizeof(*entries));
    }
    size_t used = old_count;
    for (size_t i = 0; i < count; ++i) {
        if (prepare_selection_entry(ctx, entries, old_count, &used, &selection[i], listening)) {
            free(entries);
            return 1;
        }
    }
    if (!ctx) {
        ctx = selection_new_context(state);
    }
    if (!ctx) {
        free(entries);
        return -1;
    }
    free(ctx->table.entries);
    ctx->table.entries = entries;
    ctx->table.count = used;
    ctx->table.capacity = capacity;
    tg_policy_table_note_mutation(ctx);
    return 0;
}

/* Remove row @p index, keeping the pattern fast-path count in step. */
static void
tg_policy_remove_at(dsd_tg_policy_context* ctx, size_t index) {
    if (ctx->table.entries[index].kind == DSD_TG_POLICY_ROW_PATTERN && ctx->table.pattern_count > 0) {
        --ctx->table.pattern_count;
    }
    DSD_MEMMOVE(&ctx->table.entries[index], &ctx->table.entries[index + 1],
                (ctx->table.count - index - 1) * sizeof(*ctx->table.entries));
    --ctx->table.count;
    tg_policy_table_note_mutation(ctx);
}

int
dsd_tg_policy_remove_bounds(dsd_state* state, uint32_t id_start, uint32_t id_end) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx || id_start > id_end) {
        return 1;
    }
    int index = tg_policy_find_edit_idx(ctx, id_start, id_end, 0);
    if (index < 0) {
        return 1;
    }
    tg_policy_remove_at(ctx, (size_t)index);
    return 0;
}

int
dsd_tg_policy_remove_key(dsd_state* state, uint64_t context, unsigned int generation,
                         const dsd_tg_policy_row_key* key) {
    if (!tg_policy_key_usable(state, context, generation, key)) {
        return 1;
    }
    if (key->table_index == -1) {
        return dsd_tg_policy_remove_bounds(state, key->id_start, key->id_end);
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx) {
        return 1;
    }
    const int index = tg_policy_find_key_idx(ctx, key);
    if (index < 0) {
        return 1;
    }
    tg_policy_remove_at(ctx, (size_t)index);
    return 0;
}

/* The first exact row for @p id, preferring a talkgroup/user row over an alias row (@p allow_alias 0 skips aliases),
 * and an imported alias row over a learned one of @p scope (NULL: of any scope). */
static int
tg_policy_lookup_exact_in_ctx_kind(const dsd_tg_policy_context* ctx, uint32_t id, int allow_alias,
                                   const dsd_alias_scope* scope, dsd_tg_policy_lookup* out) {
    if (!ctx || !out) {
        return 0;
    }
    const tg_policy_exact_rows rows = tg_policy_find_exact_rows(ctx, id, scope);
    const int idx = rows.user >= 0 ? rows.user : (allow_alias ? tg_policy_exact_rows_alias(&rows) : -1);
    if (idx < 0) {
        return 0;
    }
    out->match = DSD_TG_POLICY_MATCH_EXACT;
    out->entry = ctx->table.entries[idx];
    return 1;
}

static int
tg_policy_lookup_exact_in_ctx(const dsd_tg_policy_context* ctx, uint32_t id, const dsd_alias_scope* scope,
                              dsd_tg_policy_lookup* out) {
    return tg_policy_lookup_exact_in_ctx_kind(ctx, id, 1, scope, out);
}

static int
tg_policy_find_best_range_idx(const dsd_tg_policy_context* ctx, uint32_t id) {
    int best_idx = -1;
    uint64_t best_span = UINT64_MAX;

    if (!ctx) {
        return -1;
    }

    for (size_t i = 0; i < ctx->table.count; i++) {
        const tg_policy_row_key* k = &ctx->table.keys[i];
        uint64_t span = 0;
        if (k->kind != DSD_TG_POLICY_ROW_RANGE || k->alias) {
            continue;
        }
        if (id < k->id_start || id > k->id_end) {
            continue;
        }
        span = (uint64_t)k->id_end - (uint64_t)k->id_start;
        if (best_idx < 0 || span < best_span || (span == best_span && (int)i > best_idx)) {
            best_idx = (int)i;
            best_span = span;
        }
    }

    return best_idx;
}

/* The most specific pattern row matching @p id (more literal digits, then no star; the last row wins ties), skipping
 * learned aliases as the range pass does. Free when the table has no pattern rows; otherwise the ID is formatted once
 * for the whole scan. */
static int
tg_policy_find_best_pattern_idx(const dsd_tg_policy_context* ctx, uint32_t id) {
    if (!ctx || ctx->table.pattern_count == 0) {
        return -1;
    }
    char digits[DSD_ID_DECIMAL_MAX];
    const size_t len = dsd_id_decimal(id, digits, sizeof(digits));
    int best_idx = -1;
    dsd_id_pattern best;
    DSD_MEMSET(&best, 0, sizeof(best));
    for (size_t i = 0; i < ctx->table.count; i++) {
        const tg_policy_row_key* k = &ctx->table.keys[i];
        if (k->kind != DSD_TG_POLICY_ROW_PATTERN || k->alias) {
            continue;
        }
        dsd_id_pattern candidate;
        tg_policy_entry_pattern(&ctx->table.entries[i], &candidate);
        if (!dsd_id_pattern_match_decimal(&candidate, digits, len)) {
            continue;
        }
        if (best_idx < 0 || !dsd_id_pattern_more_specific(&best, &candidate)) {
            best_idx = (int)i;
            best = candidate;
        }
    }
    return best_idx;
}

/* After the exact pass: the narrowest range, else the most specific pattern. */
static int
tg_policy_lookup_span_in_ctx(const dsd_tg_policy_context* ctx, uint32_t id, dsd_tg_policy_lookup* out) {
    const int range = tg_policy_find_best_range_idx(ctx, id);
    if (range >= 0) {
        out->match = DSD_TG_POLICY_MATCH_RANGE;
        out->entry = ctx->table.entries[range];
        return 1;
    }
    const int pattern = tg_policy_find_best_pattern_idx(ctx, id);
    if (pattern >= 0) {
        out->match = DSD_TG_POLICY_MATCH_PATTERN;
        out->entry = ctx->table.entries[pattern];
        return 1;
    }
    return 0;
}

/* A talkgroup's row: a non-alias exact row, else the narrowest range, else the most specific pattern. A learned radio
 * alias names a radio, so it never decides a talkgroup's mode, priority, preemption or media. */
static int
tg_policy_lookup_group_in_ctx(const dsd_tg_policy_context* ctx, uint32_t tg, dsd_tg_policy_lookup* out) {
    if (!ctx || !ctx->table.entries || ctx->table.count == 0) {
        return 0;
    }
    if (tg_policy_lookup_exact_in_ctx_kind(ctx, tg, 0, NULL, out)) {
        return 1;
    }
    return tg_policy_lookup_span_in_ctx(ctx, tg, out);
}

/* The row of a talkgroup no other row matches: the `*` pattern, the last one (as ties are decided). */
static int
tg_policy_lookup_unlisted_in_ctx(const dsd_tg_policy_context* ctx, dsd_tg_policy_lookup* out) {
    if (!ctx || ctx->table.pattern_count == 0) {
        return 0;
    }
    for (size_t i = ctx->table.count; i-- > 0U;) {
        const tg_policy_row_key* k = &ctx->table.keys[i];
        if (k->kind == DSD_TG_POLICY_ROW_PATTERN && !k->alias && strcmp(ctx->table.entries[i].pattern, "*") == 0) {
            out->match = DSD_TG_POLICY_MATCH_PATTERN;
            out->entry = ctx->table.entries[i];
            return 1;
        }
    }
    return 0;
}

static void
tg_policy_refresh_active_priorities(dsd_tg_policy_context* ctx) {
    for (int slot = 0; slot < 2; ++slot) {
        dsd_tg_policy_active_call* call = &ctx->active.calls[slot];
        if (!call->valid) {
            continue;
        }
        dsd_tg_policy_lookup lookup = {0};
        int matched = 0;
        if (call->private_call) {
            // As private evaluation (tg_policy_lookup_private_endpoint(), tg_policy_choose_private_entry()): the
            // target's row, else the source's, each read in the reception the call was evaluated in, so a learned
            // alias of another system never decides; an endpoint of 0 is unknown.
            matched = (call->tg != 0U && tg_policy_lookup_exact_in_ctx(ctx, call->tg, &call->scope, &lookup))
                      || (call->src != 0U && tg_policy_lookup_exact_in_ctx(ctx, call->src, &call->scope, &lookup));
        } else {
            matched = tg_policy_lookup_group_in_ctx(ctx, call->tg, &lookup);
        }
        // Only policy changes; dwell and preemption cooldowns keep their ages.
        call->priority = matched ? lookup.entry.priority : 0;
    }
}

int
dsd_tg_policy_lookup_id(const dsd_state* state, uint32_t id, dsd_tg_policy_lookup* out) {
    const dsd_tg_policy_context* ctx = NULL;
    if (!out) {
        return -1;
    }

    DSD_MEMSET(out, 0, sizeof(*out));
    out->match = DSD_TG_POLICY_MATCH_NONE;

    if (!state) {
        return 0;
    }

    ctx = tg_policy_ctx_get_const(state);
    if (!ctx) {
        return 0;
    }

    dsd_alias_scope scope;
    (void)dsd_alias_scope_current(state, &scope);
    if (tg_policy_lookup_exact_in_ctx(ctx, id, &scope, out)) {
        return 0;
    }
    (void)tg_policy_lookup_span_in_ctx(ctx, id, out);
    return 0;
}

int
dsd_tg_policy_lookup_group(const dsd_state* state, uint32_t tg, dsd_tg_policy_lookup* out) {
    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->match = DSD_TG_POLICY_MATCH_NONE;
    (void)tg_policy_lookup_group_in_ctx(tg_policy_ctx_get_const(state), tg, out);
    return 0;
}

size_t
dsd_tg_policy_pattern_count(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    return ctx ? ctx->table.pattern_count : 0;
}

int
dsd_tg_policy_has_entries(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = NULL;
    if (!state) {
        return 0;
    }
    ctx = tg_policy_ctx_get_const(state);
    if (ctx && ctx->table.count > 0) {
        return 1;
    }
    return 0;
}

int
dsd_tg_policy_lookup_label(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name,
                           size_t name_sz) {
    return dsd_tg_policy_lookup_label_scoped(state, NULL, id, mode, mode_sz, name, name_sz);
}

int
dsd_tg_policy_lookup_label_scoped(const dsd_state* state, const dsd_alias_scope* scope, uint32_t id, char* mode,
                                  size_t mode_sz, char* name, size_t name_sz) {
    dsd_tg_policy_lookup lookup;
    dsd_alias_scope current;
    if (mode && mode_sz > 0) {
        mode[0] = '\0';
    }
    if (name && name_sz > 0) {
        name[0] = '\0';
    }
    if (!scope) {
        (void)dsd_alias_scope_current(state, &current);
        scope = &current;
    }
    DSD_MEMSET(&lookup, 0, sizeof(lookup));
    if (!tg_policy_lookup_exact_in_ctx(tg_policy_ctx_get_const(state), id, scope, &lookup)) {
        return 0;
    }
    tg_policy_safe_copy(mode, mode_sz, lookup.entry.mode);
    tg_policy_safe_copy(name, name_sz, lookup.entry.name);
    return 1;
}

int
dsd_tg_policy_lookup_learned_label(const dsd_state* state, const dsd_alias_scope* scope, uint32_t id, char* name,
                                   size_t name_sz) {
    if (name && name_sz > 0) {
        name[0] = '\0';
    }
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (!ctx || !scope || !scope->valid) {
        return 0;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        const tg_policy_row_key* k = &ctx->table.keys[i];
        const dsd_tg_policy_entry* e = &ctx->table.entries[i];
        if (k->kind != DSD_TG_POLICY_ROW_EXACT || !k->alias || k->id_start != id || k->id_end != id
            || e->source != DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS || !dsd_alias_scope_equal(&e->scope, scope)) {
            continue;
        }
        if (e->name[0] == '\0') {
            return 0;
        }
        tg_policy_safe_copy(name, name_sz, e->name);
        return 1;
    }
    return 0;
}

int
dsd_tg_policy_lookup_group_label(const dsd_state* state, uint32_t tg, char* mode, size_t mode_sz, char* name,
                                 size_t name_sz) {
    dsd_tg_policy_lookup lookup;
    if (mode && mode_sz > 0) {
        mode[0] = '\0';
    }
    if (name && name_sz > 0) {
        name[0] = '\0';
    }
    DSD_MEMSET(&lookup, 0, sizeof(lookup));
    if (!tg_policy_lookup_group_in_ctx(tg_policy_ctx_get_const(state), tg, &lookup) || lookup.entry.name[0] == '\0') {
        return 0;
    }
    tg_policy_safe_copy(mode, mode_sz, lookup.entry.mode);
    tg_policy_safe_copy(name, name_sz, lookup.entry.name);
    return 1;
}

static int
tg_policy_context_clone(const dsd_tg_policy_context* src, dsd_tg_policy_context** out) {
    dsd_tg_policy_context* clone = NULL;
    if (!out) {
        return -1;
    }
    *out = NULL;
    if (!src) {
        return 0;
    }
    clone = tg_policy_context_alloc();
    if (!clone) {
        return -1;
    }
    clone->table.count = src->table.count;
    clone->table.capacity = src->table.count;
    clone->table.generation = src->table.generation;
    clone->table.structural_generation = src->table.structural_generation;
    clone->table.pattern_count = src->table.pattern_count;
    clone->lazy = src->lazy;
    clone->incomplete = src->incomplete;
    clone->baseline = src->baseline;
    clone->baseline.guard = 0U; // a copy for the screens writes nothing
    clone->active = src->active;
    clone->call_skips = src->call_skips;
    if (src->session_avoid_count) {
        clone->session_avoids = tg_policy_calloc(src->session_avoid_count, sizeof(*clone->session_avoids));
        if (!clone->session_avoids) {
            tg_policy_context_free(clone);
            return -1;
        }
        DSD_MEMCPY(clone->session_avoids, src->session_avoids,
                   src->session_avoid_count * sizeof(*clone->session_avoids));
        clone->session_avoid_count = clone->session_avoid_capacity = src->session_avoid_count;
    }
    /* Frontend commands must retain the live identity through publish/consume copies. */
    clone->snapshot_source_context_id = src->snapshot_source_context_id;
    clone->snapshot_parent_context_id = src->context_id;
    if (src->table.count > 0) {
        clone->table.entries = (dsd_tg_policy_entry*)tg_policy_calloc(src->table.count, TG_POLICY_ROW_BYTES);
        if (!clone->table.entries) {
            tg_policy_context_free(clone);
            return -1;
        }
        DSD_MEMCPY(clone->table.entries, src->table.entries, src->table.count * sizeof(*clone->table.entries));
        clone->table.keys = (tg_policy_row_key*)(void*)(clone->table.entries + clone->table.capacity);
        DSD_MEMCPY(clone->table.keys, src->table.keys, src->table.count * sizeof(*clone->table.keys));
    }
    *out = clone;
    return 0;
}

int
dsd_tg_policy_copy_snapshot(dsd_state* dst, const dsd_state* src) {
    const dsd_tg_policy_context* src_ctx = NULL;
    dsd_tg_policy_context* dst_ctx = NULL;
    dsd_tg_policy_context* clone = NULL;
    if (!dst || !src) {
        return -1;
    }
    if (dst == src) {
        return 0;
    }

    src_ctx = tg_policy_ctx_get_const(src);
    if (!src_ctx) {
        return dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_TG_POLICY, NULL, NULL);
    }

    dst_ctx = tg_policy_ctx_get_mut(dst, 0);
    if (dst_ctx && dst_ctx != src_ctx && src_ctx->context_id != 0u && dst_ctx->snapshot_parent_context_id != 0u
        && dst_ctx->snapshot_parent_context_id == src_ctx->context_id
        && dst_ctx->table.generation == src_ctx->table.generation && dst_ctx->table.count == src_ctx->table.count) {
        dst_ctx->active = src_ctx->active;
        dst_ctx->call_skips = src_ctx->call_skips;
        return 0;
    }

    if (tg_policy_context_clone(src_ctx, &clone) != 0) {
        return -1;
    }
    if (dst_ctx == src_ctx) {
        dst->state_ext[DSD_STATE_EXT_CORE_TG_POLICY] = NULL;
        dst->state_ext_cleanup[DSD_STATE_EXT_CORE_TG_POLICY] = NULL;
    }
    if (dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_TG_POLICY, clone, tg_policy_context_free) != 0) {
        tg_policy_context_free(clone);
        return -1;
    }
    return 0;
}

static void
tg_policy_init_decision(dsd_tg_policy_decision* out, uint32_t target_id, uint32_t source_id, int encrypted,
                        int data_call) {
    if (!out) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->target_id = target_id;
    out->source_id = source_id;
    out->encrypted = encrypted ? 1 : 0;
    out->data_call = data_call ? 1 : 0;
    out->tune_allowed = 1;
    out->audio_allowed = 1;
    out->record_allowed = 1;
    out->stream_allowed = 1;
    out->priority = 0;
    out->preempt_requested = 0;
    out->block_reasons = DSD_TG_POLICY_BLOCK_NONE;
    out->match = DSD_TG_POLICY_MATCH_NONE;
    out->radio_audio_allowed = 1;
    out->radio_record_allowed = 1;
    out->radio_stream_allowed = 1;
}

/* A radio row with policy restricts the radio part. */
static void
tg_policy_radio_restrict_by_row(const dsd_source_alias_entry* row, dsd_tg_policy_decision* out) {
    out->radio_match = 1;
    if (dsd_tg_policy_mode_blocks(row->mode)) {
        out->radio_blocked = 1;
        out->radio_audio_allowed = 0;
        out->radio_record_allowed = 0;
        out->radio_stream_allowed = 0;
        return;
    }
    if (!row->audio) {
        out->radio_audio_allowed = 0;
        out->radio_record_allowed = 0;
        out->radio_stream_allowed = 0;
    }
    if (!row->record) {
        out->radio_record_allowed = 0;
    }
    if (!row->stream) {
        out->radio_stream_allowed = 0;
    }
}

/* One known radio's row with policy restricts the radio part (an ID of 0 is unknown, never looked up). */
static void
tg_policy_radio_restrict(const dsd_state* state, uint32_t radio, dsd_tg_policy_decision* out) {
    dsd_source_policy_match m;
    if (radio == 0U || !dsd_source_policy_lookup(state, radio, &m)) {
        return;
    }
    tg_policy_radio_restrict_by_row(&m.entry, out);
}

/* Fold the radio part into the combined answer: a radio block denies tuning, and each medium is the AND of both parts.
 * Folding again after a further restriction only adds to it. */
static void
tg_policy_radio_combine(dsd_tg_policy_decision* out) {
    if (!out->radio_match) {
        return;
    }
    if (out->radio_blocked) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_SOURCE;
    } else if (!out->radio_audio_allowed) {
        out->block_reasons |= DSD_TG_POLICY_BLOCK_AUDIO;
    } else {
        if (!out->radio_record_allowed) {
            out->block_reasons |= DSD_TG_POLICY_BLOCK_RECORD;
        }
        if (!out->radio_stream_allowed) {
            out->block_reasons |= DSD_TG_POLICY_BLOCK_STREAM;
        }
    }
    out->audio_allowed = out->audio_allowed && out->radio_audio_allowed;
    out->record_allowed = out->record_allowed && out->radio_record_allowed;
    out->stream_allowed = out->stream_allowed && out->radio_stream_allowed;
}

/* The talkgroup evaluation in @p out is complete: keep it as the talkgroup part, then restrict the combined answer by
 * the radio list's rows for the known parties @p a and @p b (D5: radio rows only restrict). Without radio policy the
 * radio list is never consulted. */
static void
tg_policy_apply_radio_parts(const dsd_state* state, uint32_t a, uint32_t b, dsd_tg_policy_decision* out) {
    out->tg_tune_allowed = out->tune_allowed;
    out->tg_audio_allowed = out->audio_allowed;
    out->tg_record_allowed = out->record_allowed;
    out->tg_stream_allowed = out->stream_allowed;
    if (!dsd_source_policy_loaded(state)) {
        return;
    }
    tg_policy_radio_restrict(state, a, out);
    if (b != a) {
        tg_policy_radio_restrict(state, b, out);
    }
    tg_policy_radio_combine(out);
}

int
dsd_tg_policy_apply_checked_zero_source(const dsd_state* state, dsd_tg_policy_decision* decision) {
    dsd_source_policy_match m;
    if (!decision || !dsd_source_policy_lookup_exact_zero(state, &m)) {
        return 0;
    }
    tg_policy_radio_restrict_by_row(&m.entry, decision);
    tg_policy_radio_combine(decision);
    return 1;
}

int
dsd_tg_policy_checked_zero_source_blocked(const dsd_state* state) {
    dsd_source_policy_match m;
    return dsd_source_policy_lookup_exact_zero(state, &m) && dsd_tg_policy_mode_blocks(m.entry.mode);
}

/* Reasons that deny tuning; the rest restrict media only. */
#define TG_POLICY_TUNE_DENY_REASONS                                                                                    \
    (~((uint32_t)DSD_TG_POLICY_BLOCK_AUDIO | (uint32_t)DSD_TG_POLICY_BLOCK_RECORD                                      \
       | (uint32_t)DSD_TG_POLICY_BLOCK_STREAM))

int
dsd_tg_policy_decision_only_radio_blocks(const dsd_tg_policy_decision* decision) {
    return decision && !decision->tune_allowed && decision->tg_tune_allowed && decision->radio_blocked
           && (decision->block_reasons & TG_POLICY_TUNE_DENY_REASONS & ~(uint32_t)DSD_TG_POLICY_BLOCK_SOURCE) == 0U;
}

void
dsd_tg_policy_lift_allow_list(dsd_tg_policy_decision* decision) {
    if (!decision || (decision->block_reasons & (uint32_t)DSD_TG_POLICY_BLOCK_ALLOWLIST) == 0U) {
        return;
    }
    decision->block_reasons &= ~(uint32_t)DSD_TG_POLICY_BLOCK_ALLOWLIST;
    const uint32_t tune_denials = decision->block_reasons & TG_POLICY_TUNE_DENY_REASONS;
    decision->tg_tune_allowed = (tune_denials & ~(uint32_t)DSD_TG_POLICY_BLOCK_SOURCE) == 0U ? 1 : 0;
    decision->tune_allowed = tune_denials == 0U ? 1 : 0;
}

int
dsd_tg_policy_radio_blocked(const dsd_state* state, uint32_t radio_id) {
    dsd_source_policy_match m;
    return radio_id != 0U && dsd_source_policy_loaded(state) && dsd_source_policy_lookup(state, radio_id, &m)
           && dsd_tg_policy_mode_blocks(m.entry.mode);
}

static void
tg_policy_decision_apply_entry(dsd_tg_policy_decision* out, const dsd_tg_policy_entry* entry,
                               dsd_tg_policy_match_type match) {
    if (!out || !entry) {
        return;
    }
    out->match = match;
    out->priority = entry->priority;
    out->preempt_requested = entry->preempt ? 1 : 0;
    out->audio_allowed = entry->audio ? 1 : 0;
    out->record_allowed = entry->record ? 1 : 0;
    out->stream_allowed = entry->stream ? 1 : 0;
    tg_policy_safe_copy(out->mode, sizeof(out->mode), entry->mode);
    tg_policy_safe_copy(out->name, sizeof(out->name), entry->name);
}

static void
tg_policy_block_decision_tune_and_media(dsd_tg_policy_decision* out, dsd_tg_policy_block_reason reason) {
    if (!out) {
        return;
    }
    out->tune_allowed = 0;
    out->audio_allowed = 0;
    out->record_allowed = 0;
    out->stream_allowed = 0;
    out->block_reasons |= (uint32_t)reason;
}

static void
tg_policy_apply_explicit_media_blocks(dsd_tg_policy_decision* out, int explicit_audio_block, int explicit_record_block,
                                      int explicit_stream_block) {
    if (!out) {
        return;
    }
    if (explicit_audio_block) {
        out->audio_allowed = 0;
        out->record_allowed = 0;
        out->stream_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_AUDIO;
        return;
    }
    if (explicit_record_block) {
        out->record_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_RECORD;
    }
    if (explicit_stream_block) {
        out->stream_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_STREAM;
    }
}

/* Record only unknown talkgroups (opts->record_unknown_only, issue #708): a call a talkgroup row knows records as if
 * the row said record=off. A learned radio alias names a radio, so it never makes a call known. */
static int
tg_policy_record_unknown_only(const dsd_opts* opts) {
    return opts && opts->record_unknown_only != 0;
}

/* Whether a talkgroup row a lookup found makes the talkgroup known to that rule. The `*` catch-all pattern row is the
 * list's "every other talkgroup", so the talkgroups only it matches stay unknown (issue #773). */
static int
tg_policy_lookup_knows_talkgroup(const dsd_tg_policy_lookup* lookup) {
    return lookup->match != DSD_TG_POLICY_MATCH_PATTERN || strcmp(lookup->entry.pattern, "*") != 0;
}

static void DSD_ATTR_USED
tg_policy_group_apply_lookup(const dsd_opts* opts, const dsd_state* state, uint32_t tg, int unlisted,
                             dsd_tg_policy_decision* out, int* mode_blocking, int* explicit_audio_block,
                             int* explicit_record_block, int* explicit_stream_block) {
    dsd_tg_policy_lookup lookup;
    int local_mode_blocking = 0;
    int local_audio_block = 0;
    int local_record_block = 0;
    int local_stream_block = 0;

    DSD_MEMSET(&lookup, 0, sizeof(lookup));
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (unlisted ? tg_policy_lookup_unlisted_in_ctx(ctx, &lookup) : tg_policy_lookup_group_in_ctx(ctx, tg, &lookup)) {
        tg_policy_decision_apply_entry(out, &lookup.entry, lookup.match);
        local_mode_blocking = dsd_tg_policy_mode_blocks(lookup.entry.mode);
        local_audio_block = (!local_mode_blocking && lookup.entry.audio == 0u);
        local_record_block =
            (!local_mode_blocking && lookup.entry.audio != 0u
             && (lookup.entry.record == 0u
                 || (tg_policy_record_unknown_only(opts) && tg_policy_lookup_knows_talkgroup(&lookup))));
        local_stream_block = (!local_mode_blocking && lookup.entry.audio != 0u && lookup.entry.stream == 0u);
    }

    if (mode_blocking) {
        *mode_blocking = local_mode_blocking;
    }
    if (explicit_audio_block) {
        *explicit_audio_block = local_audio_block;
    }
    if (explicit_record_block) {
        *explicit_record_block = local_record_block;
    }
    if (explicit_stream_block) {
        *explicit_stream_block = local_stream_block;
    }
}

static void DSD_ATTR_USED
tg_policy_group_set_hold_state(const dsd_state* state, uint32_t tg, dsd_tg_policy_decision* out, int* hold_mismatch) {
    int local_hold_mismatch = 0;

    if (!out) {
        if (hold_mismatch) {
            *hold_mismatch = 0;
        }
        return;
    }

    out->tg_hold_active = (state && state->tg_hold != 0) ? 1 : 0;
    out->tg_hold_match = (out->tg_hold_active && dsd_tg_policy_hold_matches(state->tg_hold, 0, 0U, tg)) ? 1 : 0;
    local_hold_mismatch = out->tg_hold_active && !out->tg_hold_match;

    if (hold_mismatch) {
        *hold_mismatch = local_hold_mismatch;
    }
}

static void DSD_ATTR_USED
tg_policy_private_set_hold_state(const dsd_state* state, uint32_t src, uint32_t dst, dsd_tg_policy_decision* out,
                                 int* hold_mismatch) {
    int local_hold_mismatch = 0;

    if (!out) {
        if (hold_mismatch) {
            *hold_mismatch = 0;
        }
        return;
    }

    out->tg_hold_active = (state && state->tg_hold != 0) ? 1 : 0;
    out->tg_hold_match = (out->tg_hold_active && dsd_tg_policy_hold_matches(state->tg_hold, 1, src, dst)) ? 1 : 0;
    local_hold_mismatch = out->tg_hold_active && !out->tg_hold_match;

    if (hold_mismatch) {
        *hold_mismatch = local_hold_mismatch;
    }
}

int
dsd_tg_policy_encrypted_tune_denied(const dsd_opts* opts, int encrypted) {
    return encrypted && opts && opts->trunk_tune_enc_calls == 0;
}

static void DSD_ATTR_USED
tg_policy_apply_group_tune_blocks(const dsd_opts* opts, int encrypted, int data_call, dsd_tg_policy_decision* out) {
    if (!out) {
        return;
    }
    if (opts && opts->trunk_tune_group_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_GROUP_DISABLED;
    }
    if (data_call && opts && opts->trunk_tune_data_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_DATA_DISABLED;
    }
    if (dsd_tg_policy_encrypted_tune_denied(opts, encrypted)) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED;
    }
    if (opts && opts->trunk_use_allow_list == 1 && out->match == DSD_TG_POLICY_MATCH_NONE) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ALLOWLIST;
    }
}

static void DSD_ATTR_USED
tg_policy_apply_private_tune_blocks(const dsd_opts* opts, int encrypted, int data_call, int src_match, int dst_match,
                                    int allow_unlisted, dsd_tg_policy_decision* out) {
    if (!out) {
        return;
    }
    if (opts && opts->trunk_tune_private_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED;
    }
    if (data_call && opts && opts->trunk_tune_data_calls == 0) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_DATA_DISABLED;
    }
    if (dsd_tg_policy_encrypted_tune_denied(opts, encrypted)) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED;
    }
    if (opts && opts->trunk_use_allow_list == 1 && !allow_unlisted && !src_match && !dst_match) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ALLOWLIST;
    }
}

// Encrypted-target lockout: a ledger entry confirmed at the current key
// epoch blocks voice tuning for the session. Data calls are exempt, and the
// ledger itself is inert while encrypted-call tuning is enabled.
static void
tg_policy_apply_enc_lockout_block(const dsd_opts* opts, const dsd_state* state, uint32_t target, int is_group,
                                  int data_call, dsd_tg_policy_decision* out) {
    if (!out || data_call) {
        return;
    }
    if (dsd_enc_lockout_is_blocked(opts, state, target, is_group)) {
        out->tune_allowed = 0;
        out->block_reasons |= DSD_TG_POLICY_BLOCK_ENC_LOCKOUT;
    }
}

static const dsd_tg_policy_entry*
tg_policy_choose_private_entry(const dsd_tg_policy_entry* src_entry, int src_match,
                               const dsd_tg_policy_entry* dst_entry, int dst_match) {
    if (dst_match) {
        return dst_entry;
    }
    if (src_match) {
        return src_entry;
    }
    return NULL;
}

static int
tg_policy_private_mode_is_blocking(int src_match, const dsd_tg_policy_entry* src_entry, int dst_match,
                                   const dsd_tg_policy_entry* dst_entry) {
    return (src_match && dsd_tg_policy_mode_blocks(src_entry->mode))
           || (dst_match && dsd_tg_policy_mode_blocks(dst_entry->mode));
}

/* A group call's talkgroup part: @p tg judged by its row, its final blocks (encryption lockout, session avoid, call
 * skip) and the Hold. With @p unlisted, and @p tg 0, it is a talkgroup no row lists; no avoid, skip or Hold is ever
 * of 0. The caller adds the radio parts (tg_policy_apply_radio_parts()) last. */
static void
tg_policy_evaluate_group_target(const dsd_opts* opts, const dsd_state* state, uint32_t tg, int unlisted, uint32_t src,
                                int encrypted, int data_call, dsd_tg_policy_decision* out) {
    int mode_blocking = 0;
    int explicit_audio_block = 0;
    int explicit_record_block = 0;
    int explicit_stream_block = 0;
    int hold_mismatch = 0;

    tg_policy_init_decision(out, tg, src, encrypted, data_call);

    tg_policy_group_apply_lookup(opts, state, tg, unlisted, out, &mode_blocking, &explicit_audio_block,
                                 &explicit_record_block, &explicit_stream_block);
    tg_policy_group_set_hold_state(state, tg, out, &hold_mismatch);
    tg_policy_apply_group_tune_blocks(opts, encrypted, data_call, out);
    tg_policy_apply_enc_lockout_block(opts, state, tg, 1, data_call, out);
    if (dsd_tg_policy_session_avoid_contains(state, tg)) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_SESSION_AVOID);
    }
    if (tg_policy_call_skip_blocking(state, tg)) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_CALL_SKIP);
    }

    if (mode_blocking) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_MODE);
    }
    if (hold_mismatch) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_HOLD);
    }

    if (!mode_blocking && !hold_mismatch) {
        tg_policy_apply_explicit_media_blocks(out, explicit_audio_block, explicit_record_block, explicit_stream_block);
    }
}

int
dsd_tg_policy_evaluate_group_call(const dsd_opts* opts, const dsd_state* state, uint32_t tg, uint32_t src,
                                  int encrypted, int data_call, dsd_tg_policy_decision* out) {
    if (!out) {
        return -1;
    }
    tg_policy_evaluate_group_target(opts, state, tg, 0, src, encrypted, data_call, out);
    tg_policy_apply_radio_parts(state, src, src, out);
    return 0;
}

int
dsd_tg_policy_evaluate_unlisted_group_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, int encrypted,
                                           int data_call, dsd_tg_policy_decision* out) {
    if (!out) {
        return -1;
    }
    tg_policy_evaluate_group_target(opts, state, 0U, 1, src, encrypted, data_call, out);
    tg_policy_apply_radio_parts(state, src, src, out);
    return 0;
}

int
dsd_tg_policy_evaluate_group_source_fallback(const dsd_opts* opts, const dsd_state* state, uint32_t tg, uint32_t src,
                                             int encrypted, int data_call, dsd_tg_policy_decision* out) {
    if (!out) {
        return -1;
    }
    tg_policy_evaluate_group_target(opts, state, tg, 0, src, encrypted, data_call, out);
    dsd_tg_policy_lookup radio;
    if (out->match == DSD_TG_POLICY_MATCH_NONE && src != 0U && src != tg
        && tg_policy_lookup_exact_in_ctx_kind(tg_policy_ctx_get_const(state), src, 0, NULL, &radio)) {
        if (dsd_tg_policy_mode_blocks(radio.entry.mode)) {
            // Tuning only: the media gates judge the call by its talkgroup, and a blocking row's priority does nothing.
            out->tune_allowed = 0;
            out->block_reasons |= DSD_TG_POLICY_BLOCK_MODE;
        } else {
            out->priority = radio.entry.priority;
            out->preempt_requested = radio.entry.preempt ? 1 : 0;
        }
    }
    tg_policy_apply_radio_parts(state, src, src, out);
    return 0;
}

uint32_t
dsd_tg_policy_ota_final_reasons(const dsd_state* state, const dsd_tg_policy_decision* sg_decision) {
    if (!sg_decision) {
        return 0U;
    }
    uint32_t final = sg_decision->block_reasons & DSD_TG_POLICY_BLOCK_OTA_FINAL;
    if (final & (uint32_t)DSD_TG_POLICY_BLOCK_MODE) {
        dsd_tg_policy_lookup lookup;
        if (!tg_policy_lookup_group_in_ctx(tg_policy_ctx_get_const(state), sg_decision->target_id, &lookup)
            || !tg_policy_lookup_knows_talkgroup(&lookup)) {
            final &= ~(uint32_t)DSD_TG_POLICY_BLOCK_MODE;
        }
    }
    return final;
}

int
dsd_tg_policy_apply_ota_final_blocks(const dsd_opts* opts, const dsd_state* state, uint32_t ota_target,
                                     uint32_t policy_target, uint32_t src, dsd_tg_policy_decision* decision) {
    if (!decision || ota_target == 0U || ota_target == policy_target) {
        return 0;
    }
    dsd_tg_policy_decision ota;
    if (dsd_tg_policy_evaluate_group_call(opts, state, ota_target, src, 0, 0, &ota) != 0) {
        return 0;
    }
    const uint32_t final = dsd_tg_policy_ota_final_reasons(state, &ota);
    if (final == 0U) {
        return 0;
    }
    dsd_tg_policy_merge_ota_final(decision, final);
    return 1;
}

void
dsd_tg_policy_merge_ota_final(dsd_tg_policy_decision* decision, uint32_t final) {
    if (!decision || final == 0U) {
        return;
    }
    decision->block_reasons |= final;
    decision->tune_allowed = 0;
    decision->tg_tune_allowed = 0;
    if (final & ~(uint32_t)DSD_TG_POLICY_BLOCK_ENC_LOCKOUT) {
        decision->audio_allowed = 0;
        decision->record_allowed = 0;
        decision->stream_allowed = 0;
        decision->tg_audio_allowed = 0;
        decision->tg_record_allowed = 0;
        decision->tg_stream_allowed = 0;
    }
}

/* Whether a private call counts as known for record-unknown-only (issue #708). Either endpoint known makes the call
   known, each on its own row: the row the call chose may be the other endpoint's learned alias. An endpoint's exact
   lookup returns its non-alias row whenever it has one. */
static int
tg_policy_private_call_known(const dsd_opts* opts, int src_match, const dsd_tg_policy_entry* src_entry, int dst_match,
                             const dsd_tg_policy_entry* dst_entry) {
    return tg_policy_record_unknown_only(opts)
           && ((src_match && !tg_policy_entry_is_learned_alias(src_entry))
               || (dst_match && !tg_policy_entry_is_learned_alias(dst_entry)));
}

// A private call's endpoint row: the first exact row for @p id. An endpoint of 0 is unknown, never an ID: no row (a
// `0` row included) decides, admits or prioritises it.
static int
tg_policy_lookup_private_endpoint(const dsd_state* state, uint32_t id, dsd_tg_policy_entry* entry) {
    return id != 0U && tg_policy_lookup_exact_only(state, id, entry);
}

// The session's own blocks on either party of a private call: a temporary avoid or a call skip.
static void
tg_policy_apply_private_session_blocks(const dsd_state* state, uint32_t src, uint32_t dst,
                                       dsd_tg_policy_decision* out) {
    if (dsd_tg_policy_session_avoid_contains(state, src) || dsd_tg_policy_session_avoid_contains(state, dst)) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_SESSION_AVOID);
    }
    if (tg_policy_call_skip_blocking(state, src) || tg_policy_call_skip_blocking(state, dst)) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_CALL_SKIP);
    }
}

static int
tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst, int encrypted,
                                int data_call, int allow_unlisted, dsd_tg_policy_decision* out) {
    dsd_tg_policy_entry src_entry = {0};
    dsd_tg_policy_entry dst_entry = {0};
    const dsd_tg_policy_entry* chosen = NULL;
    int src_match = 0;
    int dst_match = 0;
    int mode_blocking = 0;
    int hold_mismatch = 0;

    if (!out) {
        return -1;
    }
    tg_policy_init_decision(out, dst, src, encrypted, data_call);
    out->private_call = 1;

    src_match = tg_policy_lookup_private_endpoint(state, src, &src_entry);
    dst_match = tg_policy_lookup_private_endpoint(state, dst, &dst_entry);
    chosen = tg_policy_choose_private_entry(&src_entry, src_match, &dst_entry, dst_match);
    if (chosen) {
        tg_policy_decision_apply_entry(out, chosen, DSD_TG_POLICY_MATCH_EXACT);
    }

    mode_blocking = tg_policy_private_mode_is_blocking(src_match, &src_entry, dst_match, &dst_entry);
    tg_policy_private_set_hold_state(state, src, dst, out, &hold_mismatch);
    tg_policy_apply_private_tune_blocks(opts, encrypted, data_call, src_match, dst_match, allow_unlisted, out);
    tg_policy_apply_enc_lockout_block(opts, state, dst, 0, data_call, out);
    tg_policy_apply_private_session_blocks(state, src, dst, out);
    if (mode_blocking) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_MODE);
    }
    if (hold_mismatch) {
        tg_policy_block_decision_tune_and_media(out, DSD_TG_POLICY_BLOCK_HOLD);
    }
    if (!mode_blocking && !hold_mismatch && chosen) {
        const int known = tg_policy_private_call_known(opts, src_match, &src_entry, dst_match, &dst_entry);
        tg_policy_apply_explicit_media_blocks(out, chosen->audio == 0u,
                                              chosen->audio != 0u && (chosen->record == 0u || known),
                                              chosen->audio != 0u && chosen->stream == 0u);
    }
    tg_policy_apply_radio_parts(state, src, dst, out);

    return 0;
}

int
dsd_tg_policy_evaluate_private_call(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                    int encrypted, int data_call, dsd_tg_policy_decision* out) {
    return tg_policy_evaluate_private_call(opts, state, src, dst, encrypted, data_call, 0, out);
}

int
dsd_tg_policy_evaluate_private_grant(const dsd_opts* opts, const dsd_state* state, uint32_t src, uint32_t dst,
                                     int encrypted, int data_call, dsd_tg_policy_decision* out) {
    return tg_policy_evaluate_private_call(opts, state, src, dst, encrypted, data_call, 1, out);
}

static void
tg_policy_csv_sanitize_copy(char* dst, size_t dst_sz, const char* src) {
    size_t wi = 0;
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    for (size_t i = 0; src[i] != '\0' && wi + 1 < dst_sz; i++) {
        char c = src[i];
        if (c == ',' || c == '\n' || c == '\r') {
            c = ' ';
        }
        dst[wi++] = c;
    }
    dst[wi] = '\0';
}

static size_t
tg_policy_split_csv_preserve_empty(char* line, char** fields, size_t max_fields) {
    size_t count = 0;
    char* p = line;
    if (!line || !fields || max_fields == 0) {
        return 0;
    }
    fields[count++] = p;
    while (*p != '\0') {
        if (*p == ',') {
            *p = '\0';
            if (count < max_fields) {
                fields[count++] = p + 1;
            }
        }
        p++;
    }
    return count;
}

static int
tg_policy_ascii_casecmp(const char* a, const char* b) {
    if (!a || !b) {
        return (a == b) ? 0 : 1;
    }
    while (*a && *b) {
        unsigned char ca = (unsigned char)dsd_ascii_tolower((unsigned char)*a);
        unsigned char cb = (unsigned char)dsd_ascii_tolower((unsigned char)*b);
        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* What a group file's header models, read as the importer reads it: an extended policy header (column 4 is
 * "priority"), and whether some column is the tags column the importer loads as a row's category. */
typedef struct {
    int policy;
    int tags_modelled;
} tg_policy_header_info;

static tg_policy_header_info
tg_policy_parse_header(const char* header_line) {
    tg_policy_header_info info = {0, 0};
    char buf[512];
    char* fields[16];
    static const char* expected[] = {"preempt", "audio", "record", "stream", "tags"};
    const size_t expected_count = sizeof(expected) / sizeof(expected[0]);
    size_t n = 0;
    size_t idx = 0;

    if (!header_line) {
        return info;
    }
    DSD_SNPRINTF(buf, sizeof(buf), "%s", header_line);
    n = tg_policy_split_csv_preserve_empty(buf, fields, sizeof(fields) / sizeof(fields[0]));
    if (n < 4) {
        return info;
    }
    const char* col = tg_policy_trim_inplace(fields[3]);
    if (tg_policy_ascii_casecmp(col, "priority") != 0) {
        info.tags_modelled = tg_policy_ascii_casecmp(col, "tag") == 0 || tg_policy_ascii_casecmp(col, "tags") == 0
                             || tg_policy_ascii_casecmp(col, "category") == 0;
        return info;
    }
    info.policy = 1;
    for (size_t i = 4; i < n && idx < expected_count; i++) {
        if (tg_policy_ascii_casecmp(tg_policy_trim_inplace(fields[i]), expected[idx]) != 0) {
            break;
        }
        idx++;
    }
    info.tags_modelled = idx == expected_count;
    return info;
}

typedef struct {
    int has_header;
    int missing_or_empty;
    int missing;       /* No file at all (deleted, or never written): it holds none of the rows a baseline counts. */
    int needs_newline; /* The file's last line has no newline, so an append must end it first. */
    tg_policy_header_info header;
    char header_line[512]; /* The first line as read, or the one an append to a missing or empty file writes. */
} tg_policy_group_file_probe;

static int
tg_policy_probe_group_file(const char* path, tg_policy_group_file_probe* out) {
    char first_line[512];
    FILE* rf = NULL;

    if (!out) {
        return -1;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!path) {
        return -1;
    }

    rf = dsd_fopen_existing_regular_file(path, "rb");
    if (!rf) {
        out->missing_or_empty = 1;
        out->missing = errno == ENOENT;
        return out->missing ? 0 : -1;
    }

    int failed = 0;
    if (fgets(first_line, sizeof(first_line), rf) != NULL) {
        out->has_header = 1;
        out->header = tg_policy_parse_header(first_line);
        DSD_SNPRINTF(out->header_line, sizeof out->header_line, "%s", first_line);
        if (fseek(rf, -1L, SEEK_END) != 0) {
            failed = 1;
        } else {
            const int last = fgetc(rf);
            failed = last == EOF;
            out->needs_newline = last != '\n';
        }
    } else {
        out->missing_or_empty = 1;
    }
    if (ferror(rf)) {
        failed = 1;
    }
    if (fclose(rf) != 0) {
        failed = 1;
    }
    return failed ? -1 : 0;
}

static const char* const tg_policy_scope_kind_names[] = {"", "p25", "dmr", "nxdn", "tetra", "p25nac"};

int
dsd_tg_policy_scope_format(const dsd_alias_scope* scope, char* out, size_t out_sz) {
    if (!out || out_sz == 0U) {
        return 0;
    }
    out[0] = '\0';
    if (!scope || !scope->valid || scope->kind == DSD_ALIAS_SCOPE_NONE || scope->kind > DSD_ALIAS_SCOPE_LAST) {
        return 0;
    }
    const int n = DSD_SNPRINTF(out, out_sz, "%s%s:%" PRIX32 ":%" PRIX32, DSD_TG_POLICY_SCOPE_PREFIX,
                               tg_policy_scope_kind_names[scope->kind], scope->a, scope->b);
    if (n < 0 || (size_t)n >= out_sz) {
        out[0] = '\0';
        return 0;
    }
    return 1;
}

/* One hexadecimal field of a scope cell: 1 to 8 hex digits, nothing else. */
static int
tg_policy_scope_parse_hex(const char* text, uint32_t* out) {
    const size_t len = strlen(text);
    if (len == 0U || len > 8U) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (!isxdigit((unsigned char)text[i])) {
            return 0;
        }
    }
    return dsd_parse_uint32_strict(text, 16, UINT32_MAX, out) == 0;
}

int
dsd_tg_policy_scope_parse(const char* cell, dsd_alias_scope* out) {
    const size_t prefix_len = sizeof(DSD_TG_POLICY_SCOPE_PREFIX) - 1U;
    char buf[48];
    if (!cell || !out || strncmp(cell, DSD_TG_POLICY_SCOPE_PREFIX, prefix_len) != 0) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    const char* body = cell + prefix_len;
    if (strlen(body) >= sizeof buf) {
        return -1;
    }
    DSD_SNPRINTF(buf, sizeof buf, "%s", body);
    char* first = strchr(buf, ':');
    char* second = first ? strchr(first + 1, ':') : NULL;
    if (!second) {
        return -1;
    }
    *first = '\0';
    *second = '\0';
    uint8_t kind = DSD_ALIAS_SCOPE_NONE;
    for (int k = DSD_ALIAS_SCOPE_P25; k <= DSD_ALIAS_SCOPE_LAST; k++) {
        if (tg_policy_ascii_casecmp(buf, tg_policy_scope_kind_names[k]) == 0) {
            kind = (uint8_t)k;
        }
    }
    uint32_t a = 0U;
    uint32_t b = 0U;
    if (kind == DSD_ALIAS_SCOPE_NONE || !tg_policy_scope_parse_hex(first + 1, &a)
        || !tg_policy_scope_parse_hex(second + 1, &b)) {
        return -1;
    }
    out->kind = kind;
    out->a = a;
    out->b = b;
    out->valid = 1U;
    return 1;
}

/* Whether a rewrite or an append writes @p entry's scope: a learned exact mode-D row with a valid scope, the only form
 * the importer reads a scope cell on (a learned DE row, which only older versions wrote, is written plain). */
static int
tg_policy_entry_scoped(const dsd_tg_policy_entry* entry) {
    return entry->kind == DSD_TG_POLICY_ROW_EXACT && entry->source == DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS
           && entry->scope.valid && strcmp(entry->mode, "D") == 0;
}

/* Room for a row's line, and for the cells after its modelled columns. */
enum { TG_POLICY_LINE_MAX = 640, TG_POLICY_EXTRA_MAX = 320 };

/* Room for what an append writes of a name and of its metadata, without what a cell cannot hold. */
enum { TG_POLICY_CLEAN_NAME_MAX = 128, TG_POLICY_CLEAN_META_MAX = 256 };

static int
tg_policy_write_group_file_header(FILE* wf, tg_policy_group_file_probe* probe, const char* clean_meta, int scoped) {
    if (!wf || !probe) {
        return -1;
    }
    if (probe->missing_or_empty) {
        const char* header = "id,mode,name\n";
        if (scoped) {
            header = "id,mode,name,metadata,scope\n";
        } else if (clean_meta && clean_meta[0] != '\0') {
            header = "id,mode,name,metadata\n";
        }
        DSD_SNPRINTF(probe->header_line, sizeof probe->header_line, "%s", header);
        if (fputs(probe->header_line, wf) < 0) {
            return -1;
        }
    } else if (probe->needs_newline) {
        // The importer accepts a last line without a newline; end it so the appended row stays a row of its own.
        if (DSD_FPRINTF(wf, "\n") < 0) {
            return -1;
        }
    }
    return 0;
}

static const char*
tg_policy_bool_true_false(uint8_t v) {
    return v ? "true" : "false";
}

static const char*
tg_policy_bool_on_off(uint8_t v) {
    return v ? "on" : "off";
}

/* Where a written row goes, and the rows hashes it extends: the importer's reading of each line, under the header the
 * file has (parsed once), so the hash of a written file is the hash its next load computes. An append extends the
 * baseline of every list that stands for the file. */
enum { TG_POLICY_SINK_HASHES = 3 };

typedef struct {
    FILE* wf;
    dsd_tg_policy_group_header header;
    uint64_t hashes[TG_POLICY_SINK_HASHES];
    size_t hash_count;
} tg_policy_row_sink;

static void
tg_policy_row_sink_fold(tg_policy_row_sink* sink, const char* line, size_t len) {
    char scratch[TG_POLICY_LINE_MAX];
    const size_t count = sink->hash_count < TG_POLICY_SINK_HASHES ? sink->hash_count : TG_POLICY_SINK_HASHES;
    for (size_t i = 0; i < count && len < sizeof scratch; i++) {
        // The importer's reading splits the line in place.
        DSD_MEMCPY(scratch, line, len + 1U);
        (void)dsd_tg_policy_rows_hash_line(&sink->hashes[i], &sink->header, scratch);
    }
}

/* The line of a row in @p line[@p line_sz]. How long it is; below 0 when it does not fit. */
static int
tg_policy_group_row_text(char* line, size_t line_sz, const dsd_tg_policy_entry* entry, const char* id_text,
                         int use_policy, int use_extra, const char* clean_mode, const char* clean_name,
                         const char* clean_extra) {
    int n;
    if (use_policy) {
        n = DSD_SNPRINTF(line, line_sz, "%s,%s,%s,%d,%s,%s,%s,%s,%s\n", id_text, clean_mode, clean_name,
                         entry->priority, tg_policy_bool_true_false(entry->preempt),
                         tg_policy_bool_on_off(entry->audio), tg_policy_bool_on_off(entry->record),
                         tg_policy_bool_on_off(entry->stream), clean_extra);
    } else if (use_extra) {
        n = DSD_SNPRINTF(line, line_sz, "%s,%s,%s,%s\n", id_text, clean_mode, clean_name, clean_extra);
    } else {
        n = DSD_SNPRINTF(line, line_sz, "%s,%s,%s\n", id_text, clean_mode, clean_name);
    }
    return n < 0 || (size_t)n >= line_sz ? -1 : n;
}

static int
tg_policy_write_group_row(tg_policy_row_sink* sink, const dsd_tg_policy_entry* entry, const char* id_text,
                          int use_policy, int use_extra, const char* clean_mode, const char* clean_name,
                          const char* clean_extra) {
    char line[TG_POLICY_LINE_MAX];
    const int n = tg_policy_group_row_text(line, sizeof line, entry, id_text, use_policy, use_extra, clean_mode,
                                           clean_name, clean_extra);
    if (n < 0 || fputs(line, sink->wf) < 0) {
        return -1;
    }
    tg_policy_row_sink_fold(sink, line, (size_t)n);
    return 0;
}

/* The cells after the modelled columns of an appended row. */
static void
tg_policy_appended_extra(const dsd_tg_policy_entry* entry, const tg_policy_header_info* header, const char* clean_meta,
                         char* extra, size_t extra_sz) {
    char scope[DSD_TG_POLICY_SCOPE_TEXT_MAX];
    const int scoped = tg_policy_entry_scoped(entry) && dsd_tg_policy_scope_format(&entry->scope, scope, sizeof scope);
    // Alias metadata is not a category: under a header that models a tags column it goes one column further, past an
    // empty tags field, where the importer does not read it. A scope cell follows the metadata cell (empty or not),
    // past every column the header models; the importer finds it by its prefix.
    DSD_SNPRINTF(extra, extra_sz, "%s%s%s%s", (header->tags_modelled && (clean_meta[0] != '\0' || scoped)) ? "," : "",
                 clean_meta, scoped ? "," : "", scoped ? scope : "");
}

static int
tg_policy_write_group_file_entry(tg_policy_row_sink* sink, const dsd_tg_policy_entry* entry,
                                 const tg_policy_group_file_probe* probe, const char* clean_mode,
                                 const char* clean_name, const char* clean_meta) {
    if (!sink || !entry || !probe || !clean_mode || !clean_name || !clean_meta) {
        return -1;
    }
    char id_text[24];
    char extra[TG_POLICY_EXTRA_MAX];
    DSD_SNPRINTF(id_text, sizeof(id_text), "%u", entry->id_start);
    tg_policy_appended_extra(entry, &probe->header, clean_meta, extra, sizeof extra);
    return tg_policy_write_group_row(sink, entry, id_text, probe->has_header && probe->header.policy, extra[0] != '\0',
                                     clean_mode, clean_name, extra);
}

/* The first @p len bytes of @p text, a line with its end, in @p line[TG_POLICY_LINE_MAX] with '\n' at its end. 0 when
 * they do not fit or hold a NUL. */
static int
tg_policy_take_line(const char* text, size_t len, char* line) {
    if (len == 0U || len >= TG_POLICY_LINE_MAX || memchr(text, '\0', len) != NULL) {
        return 0;
    }
    DSD_MEMCPY(line, text, len);
    line[len] = '\0';
    if (len > 1U && line[len - 2U] == '\r') { // a text stream's on Windows
        line[len - 2U] = '\n';
        line[len - 1U] = '\0';
    }
    return 1;
}

/* Whether @p line is what dsd_tg_policy_append_group_file_row() writes below @p header for a learned alias with a
 * scope: read into a row, that gives the very same line again. */
static int
tg_policy_is_learned_line(const char* line, const tg_policy_header_info* header) {
    char copy[TG_POLICY_LINE_MAX];
    char again[TG_POLICY_LINE_MAX];
    char extra[TG_POLICY_EXTRA_MAX];
    char* fields[16];
    uint32_t id = 0U;
    dsd_tg_policy_entry entry;
    DSD_SNPRINTF(copy, sizeof copy, "%s", line);
    copy[strcspn(copy, "\n")] = '\0';
    char id_text[24];
    char clean_name[TG_POLICY_CLEAN_NAME_MAX];
    char clean_meta[TG_POLICY_CLEAN_META_MAX];
    dsd_alias_scope earlier;
    const size_t n = tg_policy_split_csv_preserve_empty(copy, fields, sizeof fields / sizeof fields[0]);
    if (n < 5U || dsd_parse_uint32_strict(fields[0], 10, UINT32_MAX, &id) != 0 || id == 0U
        || dsd_tg_policy_make_exact_entry(id, "D", fields[2], DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS, &entry) != 0
        || dsd_tg_policy_scope_parse(fields[n - 1U], &entry.scope) != 1) {
        return 0;
    }
    tg_policy_csv_sanitize_copy(clean_name, sizeof clean_name, entry.name);
    tg_policy_csv_sanitize_copy(clean_meta, sizeof clean_meta, fields[n - 2U]);
    tg_policy_appended_extra(&entry, header, clean_meta, extra, sizeof extra);
    // The importer takes the first scope cell, also one that is none: the metadata must not look like one.
    if (dsd_tg_policy_scope_parse(tg_policy_trim_inplace(fields[n - 2U]), &earlier) != 0) {
        return 0;
    }
    DSD_SNPRINTF(id_text, sizeof id_text, "%u", entry.id_start);
    return tg_policy_group_row_text(again, sizeof again, &entry, id_text, header->policy, 1, entry.mode, clean_name,
                                    extra)
               > 0
           && strcmp(again, line) == 0;
}

int
dsd_tg_policy_group_text_grew(const char* before, size_t before_len, const char* now, size_t now_len) {
    char line[TG_POLICY_LINE_MAX];
    if (before_len == 0U || now_len <= before_len || memcmp(before, now, before_len) != 0) {
        return 0;
    }
    const char* first_end = (const char*)memchr(before, '\n', before_len);
    const size_t header_len = first_end ? (size_t)(first_end - before) : before_len;
    if (header_len >= sizeof line) {
        return 0;
    }
    DSD_SNPRINTF(line, sizeof line, "%.*s", (int)header_len, before);
    const tg_policy_header_info header = tg_policy_parse_header(line);
    size_t at = before_len;
    if (before[before_len - 1U] != '\n') { // the append ended the last line first
        at += now[at] == '\r' ? 1U : 0U;
        if (at >= now_len || now[at] != '\n') {
            return 0;
        }
        at++;
    }
    const size_t rows_at = at;
    while (at < now_len) {
        const char* end = (const char*)memchr(now + at, '\n', now_len - at);
        const size_t len = end ? (size_t)(end - (now + at)) + 1U : 0U;
        if (!tg_policy_take_line(now + at, len, line) || !tg_policy_is_learned_line(line, &header)) {
            return 0;
        }
        at += len;
    }
    return at > rows_at;
}

/* The cells after a rewritten row's modelled columns: its tags under a header with a tags column, then a scoped
 * learned row's scope cell. */
static void
tg_policy_table_row_extra(const dsd_tg_policy_entry* entry, int tags_column, char* out, size_t out_sz) {
    char clean_tags[sizeof(entry->tags)];
    char scope[DSD_TG_POLICY_SCOPE_TEXT_MAX];
    tg_policy_csv_sanitize_copy(clean_tags, sizeof(clean_tags), entry->tags);
    const int scoped = tg_policy_entry_scoped(entry) && dsd_tg_policy_scope_format(&entry->scope, scope, sizeof scope);
    DSD_SNPRINTF(out, out_sz, "%s%s%s", tags_column ? clean_tags : "", (tags_column && scoped) ? "," : "",
                 scoped ? scope : "");
}

static int
tg_policy_write_group_table(tg_policy_row_sink* sink, const dsd_tg_policy_entry* entries, size_t count, int use_policy,
                            int any_tags, int any_scoped) {
    const char* header = any_scoped ? "id,mode,name,scope\n" : "id,mode,name\n";
    if (use_policy) {
        header = any_scoped ? "id,mode,name,priority,preempt,audio,record,stream,tags,scope\n"
                            : "id,mode,name,priority,preempt,audio,record,stream,tags\n";
    } else if (any_tags) {
        header = any_scoped ? "id,mode,name,tags,scope\n" : "id,mode,name,tags\n";
    }
    dsd_tg_policy_group_header_parse(header, &sink->header);
    int failed = fputs(header, sink->wf) < 0;
    for (size_t i = 0; !failed && i < count; i++) {
        const dsd_tg_policy_entry* entry = &entries[i];
        char id_text[24];
        char clean_mode[sizeof(entry->mode)];
        char clean_name[sizeof(entry->name)];
        char extra[sizeof(entry->tags) + DSD_TG_POLICY_SCOPE_TEXT_MAX + 1U];
        if (entry->kind == DSD_TG_POLICY_ROW_PATTERN) {
            DSD_SNPRINTF(id_text, sizeof(id_text), "%s", entry->pattern);
        } else if (entry->kind == DSD_TG_POLICY_ROW_RANGE) {
            DSD_SNPRINTF(id_text, sizeof(id_text), "%u-%u", entry->id_start, entry->id_end);
        } else {
            DSD_SNPRINTF(id_text, sizeof(id_text), "%u", entry->id_start);
        }
        tg_policy_csv_sanitize_copy(clean_mode, sizeof(clean_mode), entry->mode);
        tg_policy_csv_sanitize_copy(clean_name, sizeof(clean_name), entry->name);
        tg_policy_table_row_extra(entry, use_policy || any_tags, extra, sizeof extra);
        failed = tg_policy_write_group_row(sink, entry, id_text, use_policy, any_tags || extra[0] != '\0', clean_mode,
                                           clean_name, extra)
                 != 0;
    }
    return failed ? -1 : 0;
}

static int
tg_policy_entry_requires_extended_csv(const dsd_tg_policy_entry* entry) {
    const int media_default = !dsd_tg_policy_mode_blocks(entry->mode);
    return entry->priority != 0 || entry->preempt || entry->audio != media_default || entry->record != media_default
           || entry->stream != media_default;
}

/* Whether @p path still holds the rows the store's baseline describes: 0 it does, or there is nothing to compare (no
 * baseline for this path, or no file there any more, so nothing a write would destroy); 2 the rows differ; -1 the file
 * could not be read. With the managed-file lock held, and for a managed file with the claim to it as well: no other
 * program is asked for anything. */
static int
tg_policy_baseline_check(const dsd_tg_policy_context* ctx, const char* path) {
    if (!tg_policy_baseline_for(ctx, path)) {
        return 0;
    }
    uint64_t on_disk = DSD_TG_POLICY_ROWS_HASH_INIT;
    dsd_tg_policy_load_report report;
    if (dsd_tg_policy_rows_hash_file(path, &on_disk, &report) != 0) {
        return report.not_found ? 0 : -1;
    }
    return on_disk == ctx->baseline.rows_hash ? 0 : 2;
}

/* The file @p ctx's baseline for @p path stands for, when that is guarded; NULL when it is not. */
static dsd_file_object_t*
tg_policy_guard_for(const dsd_tg_policy_context* ctx, const char* path) {
    return (tg_policy_baseline_for(ctx, path) && ctx->baseline.guard > 0U) ? &s_guard_files[ctx->baseline.guard - 1U]
                                                                           : NULL;
}

/* Whether what is at @p path is @p file, or nothing when that is nothing. */
static int
tg_policy_guard_holds(const char* path, const dsd_file_object_t* file) {
    dsd_file_object_t now;
    if (dsd_path_object(path, &now) != 0) {
        return file->kind == 0 && errno == ENOENT;
    }
    return dsd_file_object_same(&now, file) == 1;
}

/* What the user asked for, and so what may be replaced. */
typedef enum {
    TG_POLICY_WRITE_LIST,   /* the list's own file, after a change to the list */
    TG_POLICY_WRITE_EXPORT, /* a path the user named (dsd_managed_choose()) */
} tg_policy_write_kind;

/* Move @p tmp to the managed @p path. A write result. */
static int
tg_policy_replace_managed(const dsd_tg_policy_context* ctx, const char* path, const char* tmp,
                          tg_policy_write_kind kind) {
    dsd_file_object_t* file = tg_policy_guard_for(ctx, path);
    dsd_file_object_t none;
    DSD_MEMSET(&none, 0, sizeof none);
    if (kind == TG_POLICY_WRITE_LIST) {
        const int rc = dsd_managed_replace(tmp, path, file ? file : &none);
        return rc == 1 ? DSD_TG_POLICY_WRITE_CHANGED : rc;
    }
    if (file && !tg_policy_guard_holds(path, file)) {
        return DSD_TG_POLICY_WRITE_CHANGED;
    }
    const int rc = dsd_managed_replace_chosen(tmp, path);
    if (rc == 0 && file) {
        (void)dsd_path_object(path, file);
    }
    return rc == 1 ? DSD_TG_POLICY_WRITE_NOT_CHOSEN : rc;
}

/* Put the staged @p tmp in place of @p path, unless the file changed since dsd-neo last read or wrote it, and make
 * what was written the baseline. */
static int
tg_policy_replace_group_file(dsd_tg_policy_context* ctx, const char* path, const char* tmp, uint64_t written,
                             int managed, tg_policy_write_kind kind) {
    dsd_managed_file_lock();
    int rc = tg_policy_baseline_check(ctx, path);
    if (rc == 0) {
        dsd_managed_file_step_reached(DSD_MANAGED_FILE_STEP_CHECKED);
        rc = managed ? tg_policy_replace_managed(ctx, path, tmp, kind)
                     : (dsd_replace_file_with_temp(tmp, path) == 0 ? 0 : -1);
    }
    if (rc == 0) {
        dsd_tg_policy_store_set_baseline(ctx, NULL, path, written, 1);
        dsd_file_object_t file;
        if (managed && ctx->baseline.guard == 0U) {
            (void)dsd_path_object(path, &file);
            dsd_tg_policy_store_guard_file(ctx, &file);
        }
    }
    dsd_managed_file_unlock();
    if (rc != 0) {
        (void)dsd_remove_file(tmp);
    }
    return rc;
}

/* Stage @p ctx's whole table beside @p path and put it in place. A write result. */
static int
tg_policy_write_table(dsd_tg_policy_context* ctx, const char* path, const tg_policy_group_file_probe* probe,
                      int managed, tg_policy_write_kind kind) {
    int use_policy = probe->has_header && probe->header.policy;
    int any_tags = 0;
    int any_scoped = 0;
    size_t count = ctx->table.count;
    for (size_t i = 0; i < count; i++) {
        const dsd_tg_policy_entry* entry = &ctx->table.entries[i];
        if (tg_policy_entry_requires_extended_csv(entry)) {
            use_policy = 1;
        }
        if (ctx->table.entries[i].tags[0] != '\0') {
            any_tags = 1;
        }
        any_scoped |= tg_policy_entry_scoped(entry);
    }
    // Staged before the managed-file lock, which then covers only the check and the replace.
    char tmp[DSD_PATH_USER_READ_MAX + 32];
    tg_policy_row_sink sink;
    DSD_MEMSET(&sink, 0, sizeof sink);
    sink.hashes[0] = DSD_TG_POLICY_ROWS_HASH_INIT;
    sink.hash_count = 1;
    sink.wf = dsd_fopen_private_temp_for_replace(path, tmp, sizeof(tmp), "w");
    if (!sink.wf) {
        return -1;
    }
    int failed = tg_policy_write_group_table(&sink, ctx->table.entries, count, use_policy, any_tags, any_scoped) != 0;
    if (fclose(sink.wf) != 0) {
        failed = 1;
    }
    if (failed) {
        (void)dsd_remove_file(tmp);
        return -1;
    }
    return tg_policy_replace_group_file(ctx, path, tmp, sink.hashes[0], managed, kind);
}

/* tg_policy_write_table() with the other programs' word for a managed file. */
static int
tg_policy_write_claimed(dsd_tg_policy_context* ctx, const char* path, const tg_policy_group_file_probe* probe,
                        int managed, tg_policy_write_kind kind) {
    dsd_file_lock* claim = NULL;
    const dsd_managed_status status = dsd_managed_claim(&path, 1U, &claim);
    if (status != DSD_MANAGED_OK) {
        return status == DSD_MANAGED_BUSY ? DSD_TG_POLICY_WRITE_OWED : DSD_TG_POLICY_WRITE_REFUSED;
    }
    const int rc = tg_policy_write_table(ctx, path, probe, managed, kind);
    dsd_file_lock_release(claim);
    return rc;
}

/* Write the state's list, or the list @p owed of its, to @p path. An export's file is the list's, and stays on
 * the lease, only once it is written. */
static int
tg_policy_write_store(dsd_state* state, dsd_tg_policy_context* owed, const char* path, tg_policy_write_kind kind) {
    // A table missing rows of its file would write them out of it.
    if (owed ? owed->incomplete != 0 : dsd_tg_policy_incomplete(state)) {
        return DSD_TG_POLICY_WRITE_INCOMPLETE;
    }
    tg_policy_group_file_probe probe;
    if (tg_policy_probe_group_file(path, &probe) != 0) {
        return -1;
    }
    // The written file becomes this list's baseline, so a list never loaded (an empty export) gets its store first, as
    // a decoder write creates it; without one the next save could not tell an outside edit of the file.
    dsd_tg_policy_context* ctx = owed ? owed : tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    dsd_managed_command* held = NULL;
    const int managed = dsd_managed_hold_written(path, &held);
    int rc = DSD_TG_POLICY_WRITE_REFUSED;
    if (managed == 0 && tg_policy_guard_for(ctx, path)) {
        rc = DSD_TG_POLICY_WRITE_CHANGED; // the path leads to another place than when the list was read
    } else if (managed >= 0) {
        rc = tg_policy_write_claimed(ctx, path, &probe, managed, kind);
    }
    if (rc == 0 || kind == TG_POLICY_WRITE_LIST) {
        dsd_managed_keep(held);
    } else {
        dsd_managed_unreserve(held);
        dsd_managed_tidy();
    }
    return rc;
}

/* What a write of the list's own file leaves owed: a guarded file only, and only a lock that was busy is worth another
 * try. After any other refusal the user was told that the change stays in this session, and a later write of the table
 * would make it permanent after all. */
static int
tg_policy_settle_save(dsd_tg_policy_context* ctx, const char* path, int rc) {
    if (!tg_policy_guard_for(ctx, path)) {
        return rc == DSD_TG_POLICY_WRITE_OWED ? DSD_TG_POLICY_WRITE_REFUSED : rc;
    }
    if (rc == 0) {
        ctx->save = TG_POLICY_SAVE_DONE;
    } else {
        ctx->save = rc == DSD_TG_POLICY_WRITE_OWED ? TG_POLICY_SAVE_OWED : TG_POLICY_SAVE_HELD;
    }
    return rc;
}

int
dsd_tg_policy_write_group_file(const dsd_opts* opts, dsd_state* state) {
    if (!opts || opts->group_in_file[0] == '\0') {
        return 0;
    }
    char path[DSD_PATH_USER_READ_MAX];
    if (tg_policy_group_file_path(opts, state, path, sizeof path) != 0) {
        return DSD_TG_POLICY_WRITE_FAILED;
    }
    const dsd_tg_policy_context* held = tg_policy_ctx_get_const(state);
    if (held && held->save == TG_POLICY_SAVE_HELD && !held->incomplete && tg_policy_guard_for(held, path)) {
        return DSD_TG_POLICY_WRITE_HELD;
    }
    const int rc = tg_policy_write_store(state, NULL, path, TG_POLICY_WRITE_LIST);
    if (rc == 0) {
        tg_policy_name_written(state, opts->group_in_file, path);
    }
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    return ctx ? tg_policy_settle_save(ctx, path, rc) : rc;
}

/* The session's own list, in force or held aside by a row's or a target's, when it owes its file a write. */
static dsd_tg_policy_context*
tg_policy_owed_store(dsd_state* state) {
    if (!dsd_managed_is_shared()) {
        return NULL;
    }
    dsd_tg_policy_store* held = NULL;
    dsd_tg_policy_context* ctx = dsd_scan_groups_held_store(state, &held) == 1 ? held : tg_policy_ctx_get_mut(state, 0);
    return (ctx && ctx->save == TG_POLICY_SAVE_OWED) ? ctx : NULL;
}

const char*
dsd_tg_policy_owed_path(dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_owed_store(state);
    return ctx ? ctx->baseline.path : NULL;
}

int
dsd_tg_policy_save_owed(dsd_state* state) {
    dsd_tg_policy_context* ctx = tg_policy_owed_store(state);
    if (!ctx) {
        return 0;
    }
    char path[sizeof ctx->baseline.path];
    DSD_MEMCPY(path, ctx->baseline.path, sizeof path);
    return tg_policy_settle_save(ctx, path, tg_policy_write_store(state, ctx, path, TG_POLICY_WRITE_LIST));
}

int
dsd_tg_policy_export_group_file(const char* path, dsd_state* state, int* own) {
    *own = dsd_tg_policy_save_owed(state);
    if (*own == DSD_TG_POLICY_WRITE_OWED) {
        return DSD_TG_POLICY_WRITE_REFUSED; // the list's own file first, or it would never have the change
    }
    const int rc = tg_policy_write_store(state, NULL, path, TG_POLICY_WRITE_EXPORT);
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (rc == 0 && ctx) {
        tg_policy_name_written(state, path, path);
        ctx->save = TG_POLICY_SAVE_DONE;
        ctx->append_refused = 0;
    }
    return rc == DSD_TG_POLICY_WRITE_OWED ? DSD_TG_POLICY_WRITE_REFUSED : rc;
}

/* The lists an append to @p path keeps in step: every store the decoder holds whose baseline names the file (the
 * effective list, and the global or the row's list held aside while a -Y row's or trunk-scan target's own list is in
 * place), plus the list that owns the file when the append creates it and that list has no baseline for it. The file is
 * opts->group_in_file, which names the effective list's file (a row's -G path while the row's list is in effect), so
 * the effective list owns it unless the list held aside already stands for it (a row naming the global file). */
typedef struct {
    dsd_tg_policy_context* stores[TG_POLICY_SINK_HASHES];
    size_t count;
    dsd_tg_policy_context* effective;
    dsd_tg_policy_context* owner;
} tg_policy_append_lists;

static void
tg_policy_append_lists_add(tg_policy_append_lists* lists, dsd_tg_policy_context* ctx) {
    for (size_t i = 0; i < lists->count; i++) {
        if (lists->stores[i] == ctx) {
            return;
        }
    }
    if (ctx && lists->count < TG_POLICY_SINK_HASHES) {
        lists->stores[lists->count++] = ctx;
    }
}

static void
tg_policy_append_lists_collect(dsd_state* state, const char* path, int creates, tg_policy_append_lists* lists) {
    dsd_tg_policy_store* held = NULL;
    DSD_MEMSET(lists, 0, sizeof *lists);
    lists->effective = tg_policy_ctx_get_mut(state, 0);
    (void)dsd_scan_groups_held_store(state, &held);
    lists->owner = tg_policy_baseline_for(held, path) ? held : lists->effective;
    dsd_tg_policy_context* candidates[2] = {lists->effective, held};
    for (size_t i = 0; i < 2; i++) {
        if (tg_policy_baseline_for(candidates[i], path)) {
            tg_policy_append_lists_add(lists, candidates[i]);
        }
    }
    if (creates && lists->owner && !tg_policy_baseline_for(lists->owner, path)) {
        tg_policy_append_lists_add(lists, lists->owner);
    }
}

/* Whether a list that stands for the file was loaded incomplete: such a list is never written back to its file
 * (dsd_tg_policy_incomplete()), not even a row at a time. A list for another file says nothing about this one. */
static int
tg_policy_append_lists_incomplete(const tg_policy_append_lists* lists) {
    if (lists->owner && lists->owner->incomplete) {
        return 1;
    }
    for (size_t i = 0; i < lists->count; i++) {
        if (lists->stores[i]->incomplete) {
            return 1;
        }
    }
    return 0;
}

/* A list held aside that stands for the file takes the appended row too, as its next load of the file would read it (the
 * file's first row for an ID wins, so a list with a row for the ID keeps it). Otherwise its next rewrite of the file
 * would drop the row just appended. A scoped row is read back as a learned row of its scope; a row without a scope is
 * written as a plain row, which a load reads as an imported row, so it is mirrored as one and ranks as the reload would
 * rank it. Its baseline already counts the row, so a list that cannot store it (out of memory) no longer holds every
 * row of its file: it is marked incomplete, and refuses to be written back until it is reloaded. */
static void
tg_policy_store_mirror_learned(dsd_tg_policy_context* ctx, const dsd_tg_policy_entry* entry) {
    dsd_tg_policy_entry row = *entry;
    if (!tg_policy_entry_scoped(entry)) {
        row.source = DSD_TG_POLICY_SOURCE_IMPORTED;
        DSD_MEMSET(&row.scope, 0, sizeof(row.scope));
    }
    const tg_policy_exact_rows rows = tg_policy_find_exact_rows(ctx, row.id_start, &row.scope);
    if (rows.user >= 0 || rows.imported_alias >= 0
        || (row.source == DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS && rows.learned_alias >= 0)) {
        return;
    }
    if (tg_policy_store_append_kind(ctx, &row, 0) != 0) {
        ctx->incomplete = 1;
    }
}

/* Append @p entry's line to the open @p wf and fold it, as the next load of the file will read it, into each list in
 * @p lists. */
static int
tg_policy_append_row(FILE* wf, const tg_policy_append_lists* lists, const char* path, tg_policy_group_file_probe* probe,
                     const dsd_tg_policy_entry* entry, const char* clean_meta) {
    char clean_mode[16];
    char clean_name[TG_POLICY_CLEAN_NAME_MAX];
    tg_policy_csv_sanitize_copy(clean_mode, sizeof(clean_mode), entry->mode);
    tg_policy_csv_sanitize_copy(clean_name, sizeof(clean_name), entry->name);
    if (tg_policy_write_group_file_header(wf, probe, clean_meta, tg_policy_entry_scoped(entry)) != 0) {
        return -1;
    }
    tg_policy_row_sink sink;
    DSD_MEMSET(&sink, 0, sizeof sink);
    sink.wf = wf;
    dsd_tg_policy_group_header_parse(probe->header_line, &sink.header);
    // stores[] and hashes[] are both TG_POLICY_SINK_HASHES long; tg_policy_append_lists_add() keeps count within it.
    const size_t count = lists->count < TG_POLICY_SINK_HASHES ? lists->count : TG_POLICY_SINK_HASHES;
    sink.hash_count = count;
    for (size_t i = 0; i < count; i++) {
        const dsd_tg_policy_context* ctx = lists->stores[i];
        // A file the append creates holds the appended row alone.
        sink.hashes[i] = (!probe->missing && tg_policy_baseline_for(ctx, path)) ? ctx->baseline.rows_hash
                                                                                : DSD_TG_POLICY_ROWS_HASH_INIT;
    }
    if (tg_policy_write_group_file_entry(&sink, entry, probe, clean_mode, clean_name, clean_meta) != 0) {
        return -1;
    }
    // The row is buffered until the close: a close failure (a full disk) means it never reached the file.
    if (tg_policy_close_append(wf) != 0) {
        return -2;
    }
    for (size_t i = 0; i < count; i++) {
        dsd_tg_policy_store_set_baseline(lists->stores[i], NULL, path, sink.hashes[i], 1);
        if (lists->stores[i] != lists->effective) {
            tg_policy_store_mirror_learned(lists->stores[i], entry);
        }
    }
    return 0;
}

/* tg_policy_open_append() of a path that no guarded list stands for. What one list knows of the path each knows then: a
 * list that is in effect later, with the other gone, makes no file there either. */
static FILE*
tg_policy_open_append_unguarded(const char* path, const tg_policy_append_lists* lists, int* refused) {
    int was_there = 0;
    for (size_t i = 0; i < lists->count; i++) {
        was_there |= tg_policy_baseline_for(lists->stores[i], path) && lists->stores[i]->baseline.there;
    }
    if (!was_there) {
        return dsd_fopen_private(path, "a");
    }
    for (size_t i = 0; i < lists->count; i++) {
        if (tg_policy_baseline_for(lists->stores[i], path)) {
            lists->stores[i]->baseline.there = 1U;
        }
    }
    FILE* wf = dsd_fopen_append_existing(path);
    *refused = !wf && errno == ENOENT;
    return wf;
}

/* Open @p path to append to. Only a file that was never there is made: one made where a file was would hold the learned
 * names alone, and the next start would take it for the whole list. For a guarded list only its own file is opened.
 * *@p refused is set when something else is there, or nothing where a file was. */
static FILE*
tg_policy_open_append(const char* path, const tg_policy_append_lists* lists, int* refused) {
    dsd_file_object_t* file = NULL;
    for (size_t i = 0; i < lists->count; i++) {
        dsd_file_object_t* other = tg_policy_guard_for(lists->stores[i], path);
        if (file && other && other != file) {
            *refused = 1; // two lists that were read from two files at the path
            return NULL;
        }
        file = other ? other : file;
    }
    if (!file) {
        return tg_policy_open_append_unguarded(path, lists, refused);
    }
    const int made = file->kind == 0;
    FILE* wf = made ? dsd_fopen_private(path, "wx") : dsd_fopen_append_existing_regular(path);
    if (!wf) {
        *refused = errno == (made ? EEXIST : ENOENT);
        return NULL;
    }
    dsd_file_object_t opened;
    (void)dsd_stream_object(wf, &opened);
    if (made) {
        *file = opened;
    } else if (dsd_file_object_same(&opened, file) != 1) {
        *refused = 1;
        (void)fclose(wf);
        return NULL;
    }
    return wf;
}

/* The answer @p why to an append that was not made: the caller says it once for each list. The user hears that the name
 * stays in this session, so the list it went into is not rewritten by itself any more. A write that list owed is still
 * tried: that is an edit of the user's, and what comes of it is said by itself. */
static int
tg_policy_append_refusal(const tg_policy_append_lists* lists, const char* path, int why) {
    dsd_tg_policy_context* list = lists->effective;
    if (!list) {
        return 1;
    }
    if (list->save == TG_POLICY_SAVE_DONE && tg_policy_guard_for(list, path)) {
        list->save = TG_POLICY_SAVE_HELD;
    }
    if (list->append_refused) {
        return 1;
    }
    list->append_refused = 1;
    return why;
}

/* Whether one of @p lists has a guarded baseline for @p path. */
static int
tg_policy_append_lists_guarded(const tg_policy_append_lists* lists, const char* path) {
    for (size_t i = 0; i < lists->count; i++) {
        if (tg_policy_guard_for(lists->stores[i], path)) {
            return 1;
        }
    }
    return 0;
}

/* dsd_tg_policy_append_group_file_row() with the managed-file lock held. */
static int
tg_policy_append_locked(const char* path, dsd_state* state, const dsd_tg_policy_entry* entry, const char* clean_meta) {
    tg_policy_group_file_probe probe;
    tg_policy_append_lists lists;
    int rc = tg_policy_probe_group_file(path, &probe);
    tg_policy_append_lists_collect(state, path, probe.missing_or_empty, &lists);
    if (tg_policy_append_lists_incomplete(&lists)) {
        return 1;
    }
    if (dsd_managed_forbids(path)) {
        return tg_policy_append_refusal(&lists, path, DSD_TG_POLICY_WRITE_HELD);
    }
    dsd_managed_file_step_reached(DSD_MANAGED_FILE_STEP_LOOKED_AT);
    int refused = 0;
    FILE* wf = rc == 0 ? tg_policy_open_append(path, &lists, &refused) : NULL;
    if (!wf) {
        if (refused) {
            return tg_policy_append_refusal(&lists, path, DSD_TG_POLICY_WRITE_CHANGED);
        }
        return tg_policy_append_lists_guarded(&lists, path)
                   ? tg_policy_append_refusal(&lists, path, DSD_TG_POLICY_WRITE_HELD)
                   : -1;
    }
    rc = tg_policy_append_row(wf, &lists, path, &probe, entry, clean_meta);
    if (rc == -1) {
        fclose(wf);
    }
    return rc == 0 ? 0 : -1;
}

int
dsd_tg_policy_append_group_file_row(const dsd_opts* opts, dsd_state* state, const dsd_tg_policy_entry* entry,
                                    const char* metadata) {
    char clean_meta[TG_POLICY_CLEAN_META_MAX];
    char path[DSD_PATH_USER_READ_MAX];

    if (!opts || !entry || opts->group_in_file[0] == '\0') {
        return 0;
    }
    if (!tg_policy_entry_valid_exact(entry)) {
        return 1;
    }
    if (tg_policy_group_file_path(opts, state, path, sizeof path) != 0) {
        return -1;
    }
    tg_policy_csv_sanitize_copy(clean_meta, sizeof(clean_meta), metadata ? metadata : "");

    // An append destroys nothing, so it does not check the file; the lock keeps it out of another writer's sequence.
    dsd_managed_file_lock();
    const int rc = tg_policy_append_locked(path, state, entry, clean_meta);
    dsd_managed_file_unlock();
    if (rc == 0) {
        tg_policy_name_written(state, opts->group_in_file, path);
    }
    return rc;
}

/* The preemption dwell and cooldown in seconds, from the runtime config (DSD_NEO_TG_PREEMPT_MIN_DWELL_MS,
   DSD_NEO_TG_PREEMPT_COOLDOWN_MS): parsed and checked there, in a translation unit with IEEE semantics, since this one
   is built with fast-math, where a finite check of a strtod result folds away (issue #1037). */
static void
tg_policy_preempt_timing(double* min_dwell_s, double* cooldown_s) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    const double dwell_ms = (cfg && cfg->tg_preempt_min_dwell_ms_is_set) ? cfg->tg_preempt_min_dwell_ms : 750.0;
    const double cooldown_ms = (cfg && cfg->tg_preempt_cooldown_ms_is_set) ? cfg->tg_preempt_cooldown_ms : 1000.0;
    *min_dwell_s = dwell_ms / 1000.0;
    *cooldown_s = cooldown_ms / 1000.0;
}

static int
tg_policy_route_is_complete(const dsd_tg_policy_call_route* route) {
    if (!route) {
        return 0;
    }
    if (route->slot != -1 && route->slot != 0 && route->slot != 1) {
        return 0;
    }
    if (route->channel <= 0 && route->freq_hz <= 0) {
        return 0;
    }
    return 1;
}

/* Whether two routes are on the same channel: the same channel number when both name one, else the same carrier (a
   route without a channel, such as an unresolved Tier III absolute grant, is only known by its frequency). Two routes
   that name neither a channel nor a carrier are never the same. */
static int
tg_policy_route_same_channel(int channel_a, long freq_a, int channel_b, long freq_b) {
    if (channel_a > 0 && channel_b > 0) {
        return channel_a == channel_b;
    }
    return freq_a > 0 && freq_a == freq_b;
}

/* Whether active call @p c is the candidate's own call (@p route on @p slot, of class @p private_call): its target,
   channel (tg_policy_route_same_channel()) and slot, and its group or private class, as tg_policy_describe_slot() keeps
   a record only for the same class. A talkgroup and a unit may share a number, so a candidate of the other class is
   another call. */
static int
tg_policy_active_call_matches_route_slot(const dsd_tg_policy_active_call* c, const dsd_tg_policy_call_route* route,
                                         int slot, int private_call) {
    if (!c || !route) {
        return 0;
    }
    return c->valid && c->tg == route->target_id
           && tg_policy_route_same_channel(c->channel, c->freq_hz, route->channel, route->freq_hz) && c->slot == slot
           && (c->private_call != 0) == (private_call != 0);
}

static int
tg_policy_collect_displaced_all_slots(const dsd_tg_policy_context* ctx, const dsd_tg_policy_call_route* route,
                                      int slot_match, int private_call, int displaced[2], int* displaced_count) {
    if (!ctx || !route || !displaced || !displaced_count) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        const dsd_tg_policy_active_call* c = &ctx->active.calls[i];
        if (!c->valid) {
            continue;
        }
        if (tg_policy_active_call_matches_route_slot(c, route, slot_match, private_call)) {
            return 1;
        }
        displaced[(*displaced_count)++] = i;
    }
    return 0;
}

static int
tg_policy_collect_displaced_slots(const dsd_tg_policy_context* ctx, const dsd_tg_policy_call_route* route,
                                  int private_call, int displaced[2], int* displaced_count) {
    const dsd_tg_policy_active_call* c = NULL;

    if (!ctx || !route || !displaced || !displaced_count) {
        return -1;
    }
    *displaced_count = 0;

    if (route->slot == -1) {
        return tg_policy_collect_displaced_all_slots(ctx, route, -1, private_call, displaced, displaced_count);
    }
    if (route->requires_tuner_retune) {
        return tg_policy_collect_displaced_all_slots(ctx, route, route->slot, private_call, displaced, displaced_count);
    }

    c = &ctx->active.calls[route->slot];
    if (!c->valid) {
        return 0;
    }
    if (tg_policy_active_call_matches_route_slot(c, route, route->slot, private_call)) {
        return 1;
    }
    displaced[(*displaced_count)++] = route->slot;
    return 0;
}

static int
tg_policy_preempt_passes_displaced_checks(const dsd_tg_policy_context* ctx, const int displaced[2], int displaced_count,
                                          const dsd_tg_policy_decision* candidate, double now_mono_s,
                                          double min_dwell_s, double cooldown_s) {
    if (!ctx || !displaced || !candidate) {
        return 0;
    }
    for (int i = 0; i < displaced_count; i++) {
        const dsd_tg_policy_active_call* c = &ctx->active.calls[displaced[i]];
        if (!c->valid) {
            continue;
        }
        if (candidate->priority <= c->priority) {
            return 0;
        }
        if (now_mono_s - c->start_mono_s < min_dwell_s) {
            return 0;
        }
        if (now_mono_s - c->last_preempt_mono_s < cooldown_s) {
            return 0;
        }
    }
    return 1;
}

int
dsd_tg_policy_should_preempt(const dsd_opts* opts, const dsd_state* state,
                             const dsd_tg_policy_call_route* candidate_route, const dsd_tg_policy_decision* candidate,
                             double now_mono_s) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    int displaced[2] = {-1, -1};
    int displaced_count = 0;
    int collect_result = 0;

    (void)opts;
    if (!ctx || !candidate_route || !candidate) {
        return 0;
    }
    if (!candidate->tune_allowed || !candidate->preempt_requested) {
        return 0;
    }
    if (!tg_policy_route_is_complete(candidate_route)) {
        return 0;
    }

    collect_result =
        tg_policy_collect_displaced_slots(ctx, candidate_route, candidate->private_call, displaced, &displaced_count);
    if (collect_result != 0) {
        return 0;
    }

    if (displaced_count == 0) {
        return 0;
    }
    double min_dwell_s = 0.0;
    double cooldown_s = 0.0;
    tg_policy_preempt_timing(&min_dwell_s, &cooldown_s);
    if (now_mono_s - ctx->active.last_global_preempt_mono_s < cooldown_s) {
        return 0;
    }
    if (!tg_policy_preempt_passes_displaced_checks(ctx, displaced, displaced_count, candidate, now_mono_s, min_dwell_s,
                                                   cooldown_s)) {
        return 0;
    }

    return 1;
}

static void
tg_policy_active_call_assign_from_route(dsd_tg_policy_active_call* c, const dsd_tg_policy_call_route* route,
                                        const dsd_tg_policy_decision* decision, double now_mono_s) {
    c->valid = 1;
    c->tg = route->target_id;
    c->src = route->source_id;
    c->freq_hz = route->freq_hz;
    c->channel = route->channel;
    c->priority = decision->priority;
    c->private_call = decision->private_call;
    c->slot = route->slot;
    c->last_seen_mono_s = now_mono_s;
}

static int
tg_policy_active_call_matches_route(const dsd_tg_policy_active_call* c, const dsd_tg_policy_call_route* route) {
    if (!c || !route) {
        return 0;
    }
    return c->valid && c->tg == route->target_id
           && tg_policy_route_same_channel(c->channel, c->freq_hz, route->channel, route->freq_hz)
           && c->slot == route->slot;
}

static int
tg_policy_should_note_preempt(const dsd_tg_policy_active_call* c, const dsd_tg_policy_call_route* route,
                              const dsd_tg_policy_decision* decision) {
    if (!c || !route || !decision) {
        return 0;
    }
    if (!c->valid || tg_policy_active_call_matches_route(c, route)) {
        return 0;
    }
    return decision->preempt_requested && decision->priority > c->priority;
}

static void
tg_policy_note_active_slot(dsd_tg_policy_context* ctx, int slot, const dsd_tg_policy_call_route* route,
                           const dsd_tg_policy_decision* decision, double now_mono_s) {
    dsd_tg_policy_active_call* c = NULL;
    if (!ctx || !route || !decision || slot < 0 || slot > 1) {
        return;
    }
    c = &ctx->active.calls[slot];
    if (tg_policy_should_note_preempt(c, route, decision)) {
        c->last_preempt_mono_s = now_mono_s;
        ctx->active.last_global_preempt_mono_s = now_mono_s;
    }
    if (!tg_policy_active_call_matches_route(c, route)) {
        c->start_mono_s = now_mono_s;
    }
    tg_policy_active_call_assign_from_route(c, route, decision, now_mono_s);
}

/* Stamp the slot(s) @p slot (-1: both) with the reception @p state decodes now, the scope the call was evaluated in. */
static void
tg_policy_stamp_active_scope(const dsd_state* state, dsd_tg_policy_context* ctx, int slot) {
    dsd_alias_scope scope;
    (void)dsd_alias_scope_current(state, &scope);
    for (int i = 0; i < 2; i++) {
        if (slot == -1 || slot == i) {
            ctx->active.calls[i].scope = scope;
        }
    }
}

int
dsd_tg_policy_note_active_call(dsd_state* state, const dsd_tg_policy_call_route* route,
                               const dsd_tg_policy_decision* decision, double now_mono_s) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx || !route || !decision) {
        return 1;
    }
    if (!tg_policy_route_is_complete(route)) {
        return 1;
    }
    if (route->slot == -1) {
        tg_policy_note_active_slot(ctx, 0, route, decision, now_mono_s);
        tg_policy_note_active_slot(ctx, 1, route, decision, now_mono_s);
    } else {
        tg_policy_note_active_slot(ctx, route->slot, route, decision, now_mono_s);
    }
    tg_policy_stamp_active_scope(state, ctx, route->slot);
    return 0;
}

static void
tg_policy_describe_slot(dsd_tg_policy_context* ctx, int slot, const dsd_tg_policy_call_route* route,
                        const dsd_tg_policy_decision* decision, double start_mono_s, double now_mono_s) {
    dsd_tg_policy_active_call* c = &ctx->active.calls[slot];
    // A group call and a private call sharing a number are different calls: the new one starts its own dwell.
    if (tg_policy_active_call_matches_route(c, route) && c->private_call == decision->private_call) {
        // The protocol's follow time is authoritative: a call that left the slot and came back (A, B, A) is followed
        // anew even when the ledger never saw B.
        c->start_mono_s = start_mono_s;
        c->priority = decision->priority;
        c->private_call = decision->private_call;
        c->src = route->source_id;
        c->freq_hz = route->freq_hz;
        c->last_seen_mono_s = now_mono_s;
        return;
    }
    DSD_MEMSET(c, 0, sizeof(*c));
    tg_policy_active_call_assign_from_route(c, route, decision, now_mono_s);
    c->start_mono_s = start_mono_s;
}

int
dsd_tg_policy_describe_followed_call(dsd_state* state, const dsd_tg_policy_call_route* route,
                                     const dsd_tg_policy_decision* decision, double start_mono_s, double now_mono_s) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx || !route || !decision || !tg_policy_route_is_complete(route)) {
        return 1;
    }
    if (route->slot == -1) {
        tg_policy_describe_slot(ctx, 0, route, decision, start_mono_s, now_mono_s);
        tg_policy_describe_slot(ctx, 1, route, decision, start_mono_s, now_mono_s);
    } else {
        tg_policy_describe_slot(ctx, route->slot, route, decision, start_mono_s, now_mono_s);
    }
    tg_policy_stamp_active_scope(state, ctx, route->slot);
    return 0;
}

int
dsd_tg_policy_commit_preemption(dsd_state* state, double now_mono_s) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return 1;
    }
    ctx->active.last_global_preempt_mono_s = now_mono_s;
    for (int slot = 0; slot < 2; slot++) {
        if (ctx->active.calls[slot].valid) {
            ctx->active.calls[slot].last_preempt_mono_s = now_mono_s;
        }
    }
    return 0;
}

int
dsd_tg_policy_clear_active_call(dsd_state* state, int slot) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (!ctx) {
        return 0;
    }
    if (slot < 0) {
        DSD_MEMSET(&ctx->active.calls[0], 0, sizeof(ctx->active.calls));
        return 0;
    }
    if (slot > 1) {
        return 1;
    }
    DSD_MEMSET(&ctx->active.calls[slot], 0, sizeof(ctx->active.calls[slot]));
    return 0;
}

static int
tg_policy_is_terminated_cstr(const char* s, size_t cap) {
    return (s != NULL) && (memchr(s, '\0', cap) != NULL);
}

static int
tg_policy_reload_validate_candidate(const dsd_tg_policy_context* ctx) {
    if (!ctx) {
        return -1;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        const dsd_tg_policy_entry* e = &ctx->table.entries[i];
        if (!tg_policy_is_terminated_cstr(e->mode, sizeof(e->mode))
            || !tg_policy_is_terminated_cstr(e->name, sizeof(e->name))) {
            return -1;
        }
        if (!tg_policy_entry_valid(e)) {
            return -1;
        }
    }

    return 0;
}

/* A list reload or clear replaces the rows, not the calls being followed: the held calls and the last takeover's
 * cooldown move to the new context, re-ranked by its rows. */
static void
tg_policy_carry_active(dsd_tg_policy_context* dst, const dsd_tg_policy_context* src, unsigned int next_generation) {
    if (src) {
        dst->active = src->active;
    }
    dst->active.generation = next_generation;
    tg_policy_refresh_active_priorities(dst);
}

int
dsd_tg_policy_load_report_incomplete(const dsd_tg_policy_load_report* report) {
    if (!report) {
        return 0;
    }
    return report->failed > 0u || report->unreadable || (report->accepted == 0u && report->skipped > 0u);
}

int
dsd_tg_policy_incomplete(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    return ctx != NULL && ctx->incomplete;
}

void
dsd_tg_policy_store_mark_incomplete(dsd_tg_policy_store* store) {
    if (store) {
        store->incomplete = 1;
    }
}

int
dsd_tg_policy_mark_incomplete(dsd_state* state) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 1);
    if (!ctx) {
        return -1;
    }
    ctx->incomplete = 1;
    return 0;
}

int
dsd_tg_policy_load_group_file(const char* path, dsd_tg_policy_store** out, dsd_tg_policy_load_report* report) {
    dsd_tg_policy_store* loaded = NULL;
    dsd_tg_policy_load_report counts;

    DSD_MEMSET(&counts, 0, sizeof counts);
    if (report) {
        *report = counts;
    }
    if (!path || !out) {
        return -1;
    }
    const int rc = dsd_tg_policy_load_counted(path, &loaded, &counts);
    if (report) {
        *report = counts;
    }
    if (rc != 0) {
        return -1;
    }
    // A reload replaces the whole list, so a partial read never replaces it.
    if (loaded->incomplete || tg_policy_reload_validate_candidate(loaded) != 0) {
        dsd_tg_policy_release(loaded);
        return -1;
    }
    *out = loaded;
    return 0;
}

void
dsd_tg_policy_adopt_group_file(dsd_state* state, dsd_tg_policy_store* loaded) {
    const dsd_tg_policy_context* current_ctx = NULL;
    unsigned int next_table_generation = 1u;
    unsigned int next_active_generation = 1u;

    if (!state || !loaded) {
        return;
    }
    current_ctx = tg_policy_ctx_get_const(state);
    if (current_ctx) {
        next_table_generation = current_ctx->table.generation + 1u;
        next_active_generation = current_ctx->active.generation + 1u;
    }
    loaded->table.generation = next_table_generation;
    loaded->table.structural_generation = next_table_generation;
    tg_policy_carry_active(loaded, current_ctx, next_active_generation);
    dsd_tg_policy_restore(state, loaded);
}

int
dsd_tg_policy_reload_group_file(const dsd_opts* opts, dsd_state* state) {
    dsd_tg_policy_store* loaded = NULL;

    if (!opts || !state || dsd_tg_policy_load_group_file(opts->group_in_file, &loaded, NULL) != 0) {
        return -1;
    }
    dsd_tg_policy_adopt_group_file(state, loaded);
    dsd_tg_policy_release(loaded);
    return 0;
}

int
dsd_tg_policy_clear(dsd_state* state) {
    const dsd_tg_policy_context* current_ctx = NULL;
    dsd_tg_policy_context* empty_ctx = NULL;
    unsigned int next_table_generation = 1u;
    unsigned int next_active_generation = 1u;

    if (!state) {
        return -1;
    }

    current_ctx = tg_policy_ctx_get_const(state);
    if (!current_ctx) {
        return 0; // nothing loaded; already the state the caller asked for
    }
    next_table_generation = current_ctx->table.generation + 1u;
    next_active_generation = current_ctx->active.generation + 1u;

    /* An empty context rather than no context: readers that hold a generation
     * need to see it move, and dropping the extension slot outright would leave
     * them comparing against a context id that never existed. This is the same
     * swap dsd_tg_policy_reload_group_file() performs, with nothing imported. */
    empty_ctx = tg_policy_context_alloc();
    if (!empty_ctx) {
        return -1;
    }
    empty_ctx->table.generation = next_table_generation;
    empty_ctx->table.structural_generation = next_table_generation;
    tg_policy_carry_active(empty_ctx, current_ctx, next_active_generation);

    if (dsd_state_ext_set(state, DSD_STATE_EXT_CORE_TG_POLICY, empty_ctx, tg_policy_context_free) != 0) {
        tg_policy_context_free(empty_ctx);
        return -1;
    }
    return 0;
}

dsd_tg_policy_store*
dsd_tg_policy_retain(const dsd_state* state) {
    dsd_tg_policy_context* ctx = (dsd_tg_policy_context*)tg_policy_ctx_get_const(state);
    if (ctx) {
        ctx->references++;
    }
    return ctx;
}

void
dsd_tg_policy_release(dsd_tg_policy_store* store) {
    tg_policy_context_free(store);
}

void
dsd_tg_policy_restore(dsd_state* state, dsd_tg_policy_store* store) {
    if (!state) {
        return;
    }
    if (store) {
        if (store != tg_policy_ctx_get_const(state)) {
            store->references++;
        }
    }
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_CORE_TG_POLICY, store, tg_policy_context_free);
}

void
dsd_tg_policy_install(dsd_state* state, dsd_tg_policy_store* store) {
    if (state && store) {
        DSD_MEMSET(&store->active, 0, sizeof(store->active));
    }
    dsd_tg_policy_restore(state, store);
}

dsd_tg_policy_store*
dsd_tg_policy_store_create(void) {
    return tg_policy_context_alloc();
}

#ifdef DSD_NEO_TEST_HOOKS
void dsd_tg_policy_test_set_generation(dsd_state* state, unsigned int generation, unsigned int structural_generation);

/* Place a live context's generations near the wrap, which no test can reach by mutating. */
void
dsd_tg_policy_test_set_generation(dsd_state* state, unsigned int generation, unsigned int structural_generation) {
    dsd_tg_policy_context* ctx = tg_policy_ctx_get_mut(state, 0);
    if (ctx) {
        ctx->table.generation = generation;
        ctx->table.structural_generation = structural_generation;
    }
}

int dsd_tg_policy_test_keys_consistent(const dsd_state* state);

/* 1 when the state's table has no rows, or its scan keys sit right after its capacity's entries and each describes its
 * row (bounds, kind, learned alias). */
int
dsd_tg_policy_test_keys_consistent(const dsd_state* state) {
    const dsd_tg_policy_context* ctx = tg_policy_ctx_get_const(state);
    if (!ctx || ctx->table.count == 0) {
        return 1;
    }
    if (!ctx->table.entries
        || ctx->table.keys != (const tg_policy_row_key*)(const void*)(ctx->table.entries + ctx->table.capacity)) {
        return 0;
    }
    for (size_t i = 0; i < ctx->table.count; i++) {
        tg_policy_row_key want;
        DSD_MEMSET(&want, 0, sizeof(want));
        tg_policy_key_from_entry(&want, &ctx->table.entries[i]);
        const tg_policy_row_key* k = &ctx->table.keys[i];
        if (k->id_start != want.id_start || k->id_end != want.id_end || k->kind != want.kind
            || k->alias != want.alias) {
            return 0;
        }
    }
    return 1;
}
#endif
