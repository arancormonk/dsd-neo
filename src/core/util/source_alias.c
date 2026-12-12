// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/**
 * @file
 * @brief Source aliases (the radio ID list): the immutable row store, its lookups and its snapshot copy. Rows are
 * exact IDs, ranges or digit patterns, with optional policy. See docs/csv-formats.md, "Source ID List CSV".
 */
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/id_pattern.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "talkgroup_policy_internal.h"

struct dsd_source_alias_store {
    dsd_source_alias_entry* entries;
    size_t count, capacity;
    /* Pattern rows (0 skips the pattern pass and the ID formatting) and policy rows (0 skips policy lookups). */
    size_t pattern_count, policy_count;
    /* The row that wins ID 0 when it covers 0 alone (dsd_source_policy_lookup_exact_zero()), as index + 1 (0: none):
     * the first exact `0` row, else the last `0-0` range row, as alias_find() would pick them. Kept as rows are
     * appended, so a checked 0 never scans the rows. */
    size_t zero_row;
    uint64_t generation, store_id, snapshot_source_id;
};

static dsd_atomic_u64 next_store_id = {1u};
#ifdef DSD_NEO_TEST_HOOKS
static long alloc_remaining = -1;

void
dsd_source_alias_test_alloc_fail_after(long successful_allocations) {
    alloc_remaining = successful_allocations;
}

void
dsd_source_alias_test_alloc_reset(void) {
    alloc_remaining = -1;
}
#endif
static void*
alias_alloc(void* ptr, size_t size) {
#ifdef DSD_NEO_TEST_HOOKS
    if (alloc_remaining == 0) {
        return NULL;
    }
    if (alloc_remaining > 0) {
        --alloc_remaining;
    }
#endif
    return ptr ? realloc(ptr, size) : calloc(1, size);
}

static const dsd_source_alias_store*
alias_get(const dsd_state* state) {
    return (const dsd_source_alias_store*)dsd_state_ext_get_const(state, DSD_STATE_EXT_CORE_SOURCE_ALIAS);
}

dsd_source_alias_store*
dsd_source_alias_store_create(void) {
    dsd_source_alias_store* s = alias_alloc(NULL, sizeof(*s));
    if (!s) {
        return NULL;
    }
    do {
        s->store_id = dsd_atomic_u64_fetch_add_relaxed(&next_store_id, 1u);
    } while (!s->store_id);
    return s;
}

/* A row as the store keeps it: kind and bounds checked, pattern text canonical, policy fields normalised (cleared on a
 * row without policy), strings terminated. Returns 0 when the row is valid. */
static int
alias_entry_normalize(const dsd_source_alias_entry* in, dsd_source_alias_entry* out) {
    *out = *in;
    out->name[sizeof(out->name) - 1U] = '\0';
    out->has_policy = in->has_policy ? 1u : 0u;
    switch (in->kind) {
        case DSD_TG_POLICY_ROW_EXACT:
        case DSD_TG_POLICY_ROW_RANGE:
            if (in->id_start > in->id_end || (in->kind == DSD_TG_POLICY_ROW_EXACT && in->id_start != in->id_end)) {
                return 1;
            }
            DSD_MEMSET(out->pattern, 0, sizeof(out->pattern));
            break;
        case DSD_TG_POLICY_ROW_PATTERN: {
            dsd_id_pattern parsed;
            if (in->id_start != 0u || in->id_end != 0u || !memchr(in->pattern, '\0', sizeof(in->pattern))
                || dsd_id_pattern_parse(in->pattern, &parsed) != 0) {
                return 1;
            }
            DSD_SNPRINTF(out->pattern, sizeof(out->pattern), "%s", parsed.text);
            break;
        }
        default: return 1;
    }
    if (!out->has_policy) {
        if (!out->name[0]) {
            return 1;
        }
        DSD_MEMSET(out->mode, 0, sizeof(out->mode));
        out->audio = out->record = out->stream = 0u;
        return 0;
    }
    out->mode[sizeof(out->mode) - 1U] = '\0';
    dsd_tg_policy_media_normalize(out->mode, &out->audio, &out->record, &out->stream);
    return 0;
}

/* Keep the store's exact-zero winner (dsd_source_alias_store::zero_row) as row @p i is appended: the first exact `0`
 * row wins ID 0 for good (alias_find() stops at it); until one comes, a `0-0` range row is the narrowest range there
 * can be and the last of those wins the tie. */
static void
alias_note_zero_row(dsd_source_alias_store* store, size_t i) {
    const dsd_source_alias_entry* e = &store->entries[i];
    if (e->kind == DSD_TG_POLICY_ROW_PATTERN || e->id_start != 0U || e->id_end != 0U) {
        return;
    }
    const int held_exact =
        store->zero_row != 0U && store->entries[store->zero_row - 1U].kind == DSD_TG_POLICY_ROW_EXACT;
    if (!held_exact) {
        store->zero_row = i + 1U;
    }
}

int
dsd_source_alias_store_append(dsd_source_alias_store* store, const dsd_source_alias_entry* entry) {
    dsd_source_alias_entry row;
    if (!store || !entry || alias_entry_normalize(entry, &row) != 0) {
        return 1;
    }
    if (store->count == store->capacity) {
        if (store->capacity > SIZE_MAX / 2) {
            return -1;
        }
        size_t cap = store->capacity ? store->capacity * 2 : 16;
        if (cap > SIZE_MAX / sizeof(*store->entries)) {
            return -1;
        }
        void* entries = alias_alloc(store->entries, cap * sizeof(*store->entries));
        if (!entries) {
            return -1;
        }
        store->entries = entries;
        store->capacity = cap;
    }
    store->entries[store->count++] = row;
    alias_note_zero_row(store, store->count - 1U);
    store->pattern_count += row.kind == DSD_TG_POLICY_ROW_PATTERN ? 1u : 0u;
    store->policy_count += row.has_policy ? 1u : 0u;
    if (++store->generation == 0) {
        ++store->generation;
    }
    return 0;
}

size_t
dsd_source_alias_store_count(const dsd_source_alias_store* store) {
    return store ? store->count : 0;
}

void
dsd_source_alias_store_free(dsd_source_alias_store* store) {
    if (store) {
        free(store->entries);
        free(store);
    }
}

static void
alias_cleanup(void* s) {
    dsd_source_alias_store_free(s);
}

void
dsd_source_alias_install(dsd_state* state, dsd_source_alias_store* store) {
    if (dsd_state_ext_set(state, DSD_STATE_EXT_CORE_SOURCE_ALIAS, store, store ? alias_cleanup : NULL) != 0) {
        dsd_source_alias_store_free(store);
    }
}

int
dsd_source_alias_clear(dsd_state* state) {
    return dsd_state_ext_set(state, DSD_STATE_EXT_CORE_SOURCE_ALIAS, NULL, NULL);
}

int
dsd_source_alias_loaded(const dsd_state* state) {
    return alias_get(state) != NULL;
}

size_t
dsd_source_alias_count(const dsd_state* state) {
    return dsd_source_alias_store_count(alias_get(state));
}

uint64_t
dsd_source_alias_store_id(const dsd_state* state) {
    const dsd_source_alias_store* s = alias_get(state);
    return s ? s->store_id : 0u;
}

int
dsd_source_policy_loaded(const dsd_state* state) {
    const dsd_source_alias_store* s = alias_get(state);
    return s && s->policy_count > 0u;
}

/* The winning row for one ID among a set of rows, built one matching row at a time: the first exact row; else the
 * narrowest range, the last row winning ties; else the most specific pattern, the last row winning ties. Rows are held
 * by index into the store (ALIAS_NONE: none yet). */
#define ALIAS_NONE SIZE_MAX

typedef struct {
    size_t exact;
    size_t range;
    size_t pattern;
    dsd_id_pattern rank; /* the pattern row's rank */
} alias_pick;

static void
alias_pick_init(alias_pick* p) {
    DSD_MEMSET(p, 0, sizeof(*p));
    p->exact = ALIAS_NONE;
    p->range = ALIAS_NONE;
    p->pattern = ALIAS_NONE;
}

static void
alias_pick_offer(alias_pick* p, const dsd_source_alias_store* s, size_t i, const dsd_id_pattern* rank) {
    const dsd_source_alias_entry* e = &s->entries[i];
    if (e->kind == DSD_TG_POLICY_ROW_EXACT) {
        if (p->exact == ALIAS_NONE) {
            p->exact = i;
        }
    } else if (e->kind == DSD_TG_POLICY_ROW_RANGE) {
        const dsd_source_alias_entry* held = p->range == ALIAS_NONE ? NULL : &s->entries[p->range];
        if (!held || e->id_end - e->id_start <= held->id_end - held->id_start) {
            p->range = i;
        }
    } else if (rank && (p->pattern == ALIAS_NONE || !dsd_id_pattern_more_specific(&p->rank, rank))) {
        p->pattern = i;
        p->rank = *rank;
    }
}

static const dsd_source_alias_entry*
alias_pick_winner(const alias_pick* p, const dsd_source_alias_store* s) {
    const size_t i = p->exact != ALIAS_NONE ? p->exact : (p->range != ALIAS_NONE ? p->range : p->pattern);
    return i == ALIAS_NONE ? NULL : &s->entries[i];
}

/* Whether a pattern row can no longer win pick @p p: the pick is not wanted for this row (NULL), or a range already beat
 * every pattern (an exact row ends the search before this is asked). */
static int
alias_pick_closed_to_patterns(const alias_pick* p) {
    return !p || p->range != ALIAS_NONE;
}

/* Whether row @p e covers @p id (written in decimal as @p digits, @p len long); a matching pattern row's rank goes to
 * @p rank. */
static int
alias_row_covers(const dsd_source_alias_entry* e, uint32_t id, const char* digits, size_t len, dsd_id_pattern* rank) {
    if (e->kind != DSD_TG_POLICY_ROW_PATTERN) {
        return id >= e->id_start && id <= e->id_end;
    }
    dsd_id_pattern_from_canonical(e->pattern, rank);
    return dsd_id_pattern_match_decimal(rank, digits, len);
}

/* Offer row @p i to the picks that want it (@p any_pick, @p named_pick; NULL: not wanted for this row) when it covers
 * @p id. A pattern row is matched only while one of them is still open to patterns. */
static void
alias_consider_row(const dsd_source_alias_store* s, size_t i, uint32_t id, const char* digits, size_t len,
                   alias_pick* any_pick, alias_pick* named_pick) {
    const dsd_source_alias_entry* e = &s->entries[i];
    const int pattern = e->kind == DSD_TG_POLICY_ROW_PATTERN;
    if (pattern && alias_pick_closed_to_patterns(any_pick) && alias_pick_closed_to_patterns(named_pick)) {
        return; /* a pattern only wins where no exact or range row matched */
    }
    dsd_id_pattern rank;
    if (!alias_row_covers(e, id, digits, len, &rank)) {
        return;
    }
    const dsd_id_pattern* rank_ptr = pattern ? &rank : NULL;
    if (any_pick) {
        alias_pick_offer(any_pick, s, i, rank_ptr);
    }
    if (named_pick) {
        alias_pick_offer(named_pick, s, i, rank_ptr);
    }
}

/* One pass over the rows: the winner among all rows (@p any) and among named rows (@p named); either may be NULL when
 * not wanted. The ID is written in decimal once, and only when the store has pattern rows; a pattern row is matched
 * only while an exact or range row has not already beaten every pattern. */
static void
alias_find(const dsd_source_alias_store* s, uint32_t id, const dsd_source_alias_entry** any,
           const dsd_source_alias_entry** named) {
    alias_pick picks[2];
    alias_pick_init(&picks[0]);
    alias_pick_init(&picks[1]);
    char digits[DSD_ID_DECIMAL_MAX] = {0};
    const size_t len = s->pattern_count ? dsd_id_decimal(id, digits, sizeof(digits)) : 0u;
    for (size_t i = 0; i < s->count; ++i) {
        alias_pick* any_pick = (any && picks[0].exact == ALIAS_NONE) ? &picks[0] : NULL;
        alias_pick* named_pick = (named && picks[1].exact == ALIAS_NONE) ? &picks[1] : NULL;
        if (!any_pick && !named_pick) {
            break; /* every wanted pick has its exact row: nothing later can win */
        }
        if (s->entries[i].name[0] == '\0') {
            named_pick = NULL; /* an unnamed row decides policy, never the name */
        }
        alias_consider_row(s, i, id, digits, len, any_pick, named_pick);
    }
    if (any) {
        *any = alias_pick_winner(&picks[0], s);
    }
    if (named) {
        *named = alias_pick_winner(&picks[1], s);
    }
}

int
dsd_source_alias_lookup(const dsd_state* state, uint32_t id, char* name, size_t name_sz) {
    const dsd_source_alias_store* s = alias_get(state);
    if (name && name_sz) {
        name[0] = '\0';
    }
    const dsd_source_alias_entry* best = NULL;
    if (s) {
        alias_find(s, id, NULL, &best);
    }
    if (!best) {
        return 0;
    }
    if (name && name_sz) {
        DSD_SNPRINTF(name, name_sz, "%s", best->name);
    }
    return 1;
}

int
dsd_source_policy_lookup(const dsd_state* state, uint32_t id, dsd_source_policy_match* out) {
    const dsd_source_alias_store* s = alias_get(state);
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    if (!s || s->policy_count == 0u) {
        return 0;
    }
    const dsd_source_alias_entry* row = NULL;
    alias_find(s, id, &row, NULL);
    if (!row || !row->has_policy) {
        return 0;
    }
    if (out) {
        out->matched = 1;
        out->entry = *row;
    }
    return 1;
}

int
dsd_source_policy_lookup_exact_zero(const dsd_state* state, dsd_source_policy_match* out) {
    const dsd_source_alias_store* s = alias_get(state);
    if (out) {
        DSD_MEMSET(out, 0, sizeof(*out));
    }
    /* The row dsd_source_policy_lookup(state, 0) would find, when it covers 0 alone, read from the store's note of it
     * rather than from a pass over the rows: a wider range or a pattern winning 0 is no exact row. */
    if (!s || s->policy_count == 0u || s->zero_row == 0U) {
        return 0;
    }
    const dsd_source_alias_entry* row = &s->entries[s->zero_row - 1U];
    if (!row->has_policy) {
        return 0;
    }
    if (out) {
        out->matched = 1;
        out->entry = *row;
    }
    return 1;
}

/* Clear an optional output string. */
static void
label_out_clear(char* out, size_t out_sz) {
    if (out && out_sz) {
        out[0] = '\0';
    }
}

/* The radio list's mode for a label: the winning row's, when that row has policy and a mode. */
static int
alias_row_names_mode(const dsd_source_alias_entry* winner) {
    return winner && winner->has_policy && winner->mode[0] != '\0';
}

int
dsd_source_label_lookup(const dsd_state* state, uint32_t id, char* mode, size_t mode_sz, char* name, size_t name_sz) {
    return dsd_source_label_lookup_scoped(state, NULL, id, mode, mode_sz, name, name_sz);
}

int
dsd_source_label_lookup_scoped(const dsd_state* state, const dsd_alias_scope* scope, uint32_t id, char* mode,
                               size_t mode_sz, char* name, size_t name_sz) {
    label_out_clear(mode, mode_sz);
    label_out_clear(name, name_sz);
    const dsd_source_alias_store* s = alias_get(state);
    const dsd_source_alias_entry* winner = NULL;
    const dsd_source_alias_entry* named = NULL;
    if (s) {
        alias_find(s, id, s->policy_count ? &winner : NULL, &named);
    }
    const int radio_mode = alias_row_names_mode(winner);
    /* The group list's exact row supplies whatever the radio list did not: the name, the mode, or both. */
    char group_mode[sizeof(winner->mode)] = {0};
    char group_name[DSD_SOURCE_ALIAS_NAME_MAX] = {0};
    (void)dsd_tg_policy_lookup_label_scoped(state, scope, id, group_mode, sizeof(group_mode), group_name,
                                            sizeof(group_name));
    const char* label = named ? named->name : group_name;
    if (label[0] == '\0') {
        return 0; /* no name, no label: an unnamed row's mode is never shown on its own */
    }
    if (name && name_sz) {
        DSD_SNPRINTF(name, name_sz, "%s", label);
    }
    if (mode && mode_sz) {
        DSD_SNPRINTF(mode, mode_sz, "%s", radio_mode ? winner->mode : group_mode);
    }
    return 1;
}

int
dsd_call_target_label_lookup(const dsd_state* state, dsd_call_kind kind, uint32_t id, char* mode, size_t mode_sz,
                             char* name, size_t name_sz) {
    if (kind == DSD_CALL_KIND_GROUP_VOICE) {
        return dsd_tg_policy_lookup_group_label(state, id, mode, mode_sz, name, name_sz);
    }
    if (kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        return dsd_source_label_lookup(state, id, mode, mode_sz, name, name_sz);
    }
    char exact_mode[sizeof(((dsd_source_alias_entry*)0)->mode)] = {0};
    char exact_name[DSD_SOURCE_ALIAS_NAME_MAX] = {0};
    const int found =
        dsd_tg_policy_lookup_label(state, id, exact_mode, sizeof(exact_mode), exact_name, sizeof(exact_name))
        && exact_name[0] != '\0';
    if (mode && mode_sz) {
        DSD_SNPRINTF(mode, mode_sz, "%s", found ? exact_mode : "");
    }
    if (name && name_sz) {
        DSD_SNPRINTF(name, name_sz, "%s", found ? exact_name : "");
    }
    return found;
}

int
dsd_source_alias_copy_snapshot(dsd_state* dst, const dsd_state* src) {
    if (!dst || !src) {
        return -1;
    }
    if (dst == src) {
        return 0;
    }
    const dsd_source_alias_store* s = alias_get(src);
    const dsd_source_alias_store* old = alias_get(dst);
    if (!s) {
        return dsd_source_alias_clear(dst);
    }
    if (old && old != s && old->snapshot_source_id == s->store_id && old->generation == s->generation
        && old->count == s->count) {
        return 0;
    }
    dsd_source_alias_store* clone = dsd_source_alias_store_create();
    if (clone && s->count) {
        clone->entries = alias_alloc(NULL, s->count * sizeof(*s->entries));
        if (!clone->entries) {
            dsd_source_alias_store_free(clone);
            clone = NULL;
        } else {
            DSD_MEMCPY(clone->entries, s->entries, s->count * sizeof(*s->entries));
        }
    }
    if (old == s) {
        dst->state_ext[DSD_STATE_EXT_CORE_SOURCE_ALIAS] = NULL;
        dst->state_ext_cleanup[DSD_STATE_EXT_CORE_SOURCE_ALIAS] = NULL;
    }
    if (!clone) {
        return -1;
    }
    clone->count = clone->capacity = s->count;
    clone->pattern_count = s->pattern_count;
    clone->policy_count = s->policy_count;
    clone->zero_row = s->zero_row;
    clone->generation = s->generation;
    clone->snapshot_source_id = s->store_id;
    dsd_source_alias_install(dst, clone);
    return 0;
}

/* The DMR part of dsd_alias_scope_from_rxid(): the trunking system's network number (Tier III, Connect Plus) or, for
 * Capacity Plus, which sends none, its site number with the colour code. */
static int
alias_scope_dmr(const dsd_received_identity* rx, dsd_alias_scope* out) {
    const uint32_t trunk = rx->dmr_trunk;
    if ((trunk == DSD_RXID_DMR_TRUNK_TIER3 || trunk == DSD_RXID_DMR_TRUNK_CONNECT_PLUS)
        && (rx->valid & DSD_RXID_DMR_NET)) {
        out->a = (trunk << 8) | (trunk == DSD_RXID_DMR_TRUNK_TIER3 ? (uint32_t)(rx->dmr_t3_model & 0x3U) : 0U);
        out->b = rx->dmr_net;
        return 1;
    }
    // dsd-neo's own received site identity, not a protocol rule: the site number and the carrier's colour code.
    if (trunk == DSD_RXID_DMR_TRUNK_CAPACITY_PLUS && (rx->valid & DSD_RXID_DMR_SITE) && (rx->valid & DSD_RXID_ACCESS)
        && rx->access_kind == DSD_ACCESS_CODE_COLOR_CODE) {
        out->a = (trunk << 8) | (uint32_t)(rx->access & 0xFFU);
        out->b = rx->dmr_site;
        return 1;
    }
    return 0;
}

/* The NXDN part: a Type-C location's category and system code, or a Type-D SRV_INFO system ID. */
static int
alias_scope_nxdn(const dsd_received_identity* rx, dsd_alias_scope* out) {
    if (rx->valid & DSD_RXID_NXDN_LOCATION) {
        out->a = 0x100U | rx->nxdn_category;
        out->b = rx->nxdn_sys;
        return 1;
    }
    if (rx->valid & DSD_RXID_NXDN_TYPED_SYSTEM) {
        out->a = 0x200U;
        out->b = rx->nxdn_typed_sys;
        return 1;
    }
    return 0;
}

/* The P25 part: the WACN and SYSID of a network status, else (a conventional channel, or a trunked one before its
 * network status) the NAC of a checked NID. */
static int
alias_scope_p25(const dsd_received_identity* rx, dsd_alias_scope* out) {
    if (rx->valid & DSD_RXID_P25_WACN) {
        out->kind = DSD_ALIAS_SCOPE_P25;
        out->a = rx->p25_wacn;
        out->b = rx->p25_sysid;
        return 1;
    }
    if ((rx->valid & DSD_RXID_ACCESS) && rx->access_kind == DSD_ACCESS_CODE_NAC) {
        out->kind = DSD_ALIAS_SCOPE_P25_NAC;
        out->a = rx->access;
        out->b = 0U;
        return 1;
    }
    return 0;
}

static int
alias_scope_fill(const dsd_received_identity* rx, dsd_alias_scope* out) {
    switch (rx->family) {
        case DSD_RXID_FAMILY_P25: return alias_scope_p25(rx, out);
        case DSD_RXID_FAMILY_DMR: out->kind = DSD_ALIAS_SCOPE_DMR; return alias_scope_dmr(rx, out);
        case DSD_RXID_FAMILY_NXDN: out->kind = DSD_ALIAS_SCOPE_NXDN; return alias_scope_nxdn(rx, out);
        case DSD_RXID_FAMILY_TETRA:
            if (!(rx->valid & DSD_RXID_TETRA_NET)) {
                return 0;
            }
            out->kind = DSD_ALIAS_SCOPE_TETRA;
            out->a = rx->tetra_mcc;
            out->b = rx->tetra_mnc;
            return 1;
        default: return 0;
    }
}

int
dsd_alias_scope_from_rxid(const struct dsd_received_identity* rx, dsd_alias_scope* out) {
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!rx || !alias_scope_fill(rx, out)) {
        DSD_MEMSET(out, 0, sizeof(*out));
        return 0;
    }
    out->valid = 1U;
    return 1;
}

int
dsd_alias_scope_current(const dsd_state* state, dsd_alias_scope* out) {
    return dsd_alias_scope_from_rxid(state ? &state->rx_id : NULL, out);
}

int
dsd_alias_scope_equal(const dsd_alias_scope* x, const dsd_alias_scope* y) {
    const int x_valid = x && x->valid;
    const int y_valid = y && y->valid;
    if (!x_valid || !y_valid) {
        return x_valid == y_valid;
    }
    return x->kind == y->kind && x->a == y->a && x->b == y->b;
}

static uint64_t
alias_key_fold(uint64_t hash, uint64_t value) {
    for (int i = 0; i < 8; i++) {
        hash ^= (uint8_t)(value >> (8 * i));
        hash *= DSD_FNV1A64_PRIME;
    }
    return hash;
}

uint64_t
dsd_alias_name_key(const dsd_state* state) {
    if (!state) {
        return 0U;
    }
    uint64_t context = 0U;
    unsigned int generation = 0U;
    dsd_tg_policy_table_version(state, &context, &generation);
    const dsd_source_alias_store* s = alias_get(state);
    // A frontend copy names the live store it was copied from, so live and copy agree.
    const uint64_t radio_list = s ? (s->snapshot_source_id ? s->snapshot_source_id : s->store_id) : 0U;
    dsd_alias_scope scope;
    (void)dsd_alias_scope_current(state, &scope);
    uint64_t name_hash = DSD_FNV1A64_OFFSET_BASIS;
    name_hash = alias_key_fold(name_hash, context);
    name_hash = alias_key_fold(name_hash, generation);
    name_hash = alias_key_fold(name_hash, radio_list);
    name_hash = alias_key_fold(name_hash, s ? s->generation : 0U);
    name_hash = alias_key_fold(name_hash, ((uint64_t)scope.kind << 8) | scope.valid);
    name_hash = alias_key_fold(name_hash, ((uint64_t)scope.a << 32) | scope.b);
    return name_hash ? name_hash : 1U;
}
