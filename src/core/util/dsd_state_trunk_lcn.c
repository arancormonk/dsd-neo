// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Scan-list heap tail (slots past the embedded trunk_lcn_freq[]).
 *
 * Kept out of dsd_init.c so test targets that link individual core sources
 * (menu services, UI snapshot, trunk scan) can attach the real implementation
 * without dragging in the full initState/freeState dependency chain.
 */

#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/dmr_key_map.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The process-wide revision counter (issue #672). Only the decoder thread's semantic helpers draw from it, so the
 * atomic only guards against a future caller elsewhere; it costs one add per mutation, never one per sample. */
static dsd_atomic_u64 g_state_rev;

uint64_t
dsd_state_rev_next(void) {
    return dsd_atomic_u64_fetch_add_relaxed(&g_state_rev, 1U) + 1U;
}

#ifdef DSD_NEO_TEST_HOOKS
static long trunk_lcn_alloc_fail_after = -1;

void
dsd_state_trunk_lcn_test_alloc_fail_after(long successful_allocations) {
    trunk_lcn_alloc_fail_after = successful_allocations;
}
#endif

/* The growth the reserve helpers below share, which the test seam's countdown can fail (every one once it runs out). */
static void*
trunk_lcn_realloc(void* ptr, size_t bytes) {
#ifdef DSD_NEO_TEST_HOOKS
    if (trunk_lcn_alloc_fail_after == 0) {
        return NULL;
    }
    if (trunk_lcn_alloc_fail_after > 0) {
        trunk_lcn_alloc_fail_after--;
    }
#endif
    return realloc(ptr, bytes);
}

/* Shared geometric growth for the positional stores. Allocation and ownership
 * remain with each store (key arrays must securely erase the old allocation). */
static size_t
trunk_lcn_grown_capacity(size_t current, size_t needed, size_t element_size) {
    size_t capacity = current > 0 ? current : 16;
    while (capacity < needed) {
        if (capacity > SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    return capacity <= SIZE_MAX / element_size ? capacity : 0;
}

int
dsd_state_trunk_lcn_reserve(dsd_state* state, size_t count_needed) {
    if (!state) {
        return -1;
    }
    if (count_needed <= (size_t)DSD_TRUNK_LCN_EMBEDDED) {
        return 0;
    }
    const size_t ext_needed = count_needed - (size_t)DSD_TRUNK_LCN_EMBEDDED;
    if (ext_needed <= state->trunk_lcn_freq_ext_capacity) {
        return 0;
    }
    const size_t capacity = trunk_lcn_grown_capacity(state->trunk_lcn_freq_ext_capacity, ext_needed, sizeof(long int));
    if (!capacity) {
        return -1;
    }
    long int* ext = (long int*)trunk_lcn_realloc(state->trunk_lcn_freq_ext, capacity * sizeof *ext);
    if (!ext) {
        return -1;
    }
    DSD_MEMSET(ext + state->trunk_lcn_freq_ext_capacity, 0,
               (capacity - state->trunk_lcn_freq_ext_capacity) * sizeof *ext);
    state->trunk_lcn_freq_ext = ext;
    state->trunk_lcn_freq_ext_capacity = capacity;
    return 0;
}

int
dsd_state_trunk_lcn_name_reserve(dsd_state* state, size_t count) {
    if (!state) {
        return -1;
    }
    if (count <= state->trunk_lcn_name_capacity) {
        return 0;
    }
    const size_t capacity = trunk_lcn_grown_capacity(state->trunk_lcn_name_capacity, count, DSD_CHANNEL_LABEL_SIZE);
    if (!capacity) {
        return -1;
    }
    char (*names)[DSD_CHANNEL_LABEL_SIZE] =
        (char (*)[DSD_CHANNEL_LABEL_SIZE])trunk_lcn_realloc(state->trunk_lcn_name, capacity * sizeof *names);
    if (!names) {
        return -1;
    }
    DSD_MEMSET(names + state->trunk_lcn_name_capacity, 0, (capacity - state->trunk_lcn_name_capacity) * sizeof *names);
    state->trunk_lcn_name = names;
    state->trunk_lcn_name_capacity = capacity;
    return 0;
}

void
dsd_state_trunk_lcn_name_free(dsd_state* state) {
    if (!state) {
        return;
    }
    free(state->trunk_lcn_name);
    state->trunk_lcn_name = NULL;
    state->trunk_lcn_name_capacity = 0;
}

static int
trunk_lcn_name_is_space(unsigned char c) {
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v');
}

/*
 * Drop ASCII whitespace from both ends of the first @p len bytes of @p out and
 * zero-fill what that gives up, leaving the kept text at the front.
 */
static void
trunk_lcn_name_trim_in_place(char* out, size_t len) {
    size_t start = 0;
    size_t end = len;
    while (start < end && trunk_lcn_name_is_space((unsigned char)out[start])) {
        start++;
    }
    while (end > start && trunk_lcn_name_is_space((unsigned char)out[end - 1])) {
        end--;
    }
    const size_t kept = end - start;
    if (start > 0) {
        DSD_MEMMOVE(out, out + start, kept);
    }
    DSD_MEMSET(out + kept, 0, len - kept);
}

/*
 * Render one CSV name into a zero-filled entry-sized buffer (see the header).
 *
 * Substitution runs before the final trim, not after: a leading control byte
 * ("\x01Dispatch") would otherwise be stored as a leading space, and a
 * truncation landing just after an interior control byte as a trailing one.
 */
void
dsd_channel_label_sanitize(const char* name, char* out, size_t out_sz) {
    DSD_MEMSET(out, 0, out_sz);
    if (!name || out_sz < 2) {
        return;
    }
    const unsigned char* p = (const unsigned char*)name;
    size_t len = strlen(name);
    while (len > 0 && trunk_lcn_name_is_space(p[0])) {
        p++;
        len--;
    }
    while (len > 0 && trunk_lcn_name_is_space(p[len - 1])) {
        len--;
    }
    if (len > out_sz - 1) {
        len = out_sz - 1;
        /* The cap is a byte count, so it can land inside a multi-byte character.
           Back off to a character start: a half-written UTF-8 sequence is not
           memory-unsafe, but it renders as garbage wherever the name is shown. */
        while (len > 0 && (p[len] & 0xC0U) == 0x80U) {
            len--;
        }
    }
    for (size_t i = 0; i < len; i++) {
        out[i] = (p[i] < 0x20U || p[i] == 0x7FU) ? ' ' : (char)p[i];
    }
    trunk_lcn_name_trim_in_place(out, len);
}

int
dsd_state_trunk_lcn_name_set(dsd_state* state, size_t index, const char* name) {
    char entry[DSD_CHANNEL_LABEL_SIZE];
    if (!state || index == SIZE_MAX) {
        return -1;
    }
    dsd_channel_label_sanitize(name, entry, sizeof entry);
    if (entry[0] == '\0' && index >= state->trunk_lcn_name_capacity) {
        // Nothing to store and no entry to clear: a file whose name column is
        // blank throughout never allocates the store.
        return 0;
    }
    if (dsd_state_trunk_lcn_name_reserve(state, index + 1) != 0) {
        return -1;
    }
    if (dsd_state_trunk_lcn_avoid_get(state, index) && memcmp(state->trunk_lcn_name[index], entry, sizeof entry) != 0) {
        state->lcn_avoid_rev = dsd_state_rev_next();
    }
    DSD_MEMCPY(state->trunk_lcn_name[index], entry, sizeof entry);
    return 0;
}

const char*
dsd_state_trunk_lcn_name_get(const dsd_state* state, size_t index) {
    static const char empty[] = "";
    if (!state || !state->trunk_lcn_name || index >= state->trunk_lcn_name_capacity) {
        return empty;
    }
    return state->trunk_lcn_name[index];
}

int
dsd_state_trunk_lcn_avoid_reserve(dsd_state* state, size_t count) {
    if (!state) {
        return -1;
    }
    if (count <= state->trunk_lcn_avoid_capacity) {
        return 0;
    }
    const size_t capacity = trunk_lcn_grown_capacity(state->trunk_lcn_avoid_capacity, count, sizeof(uint8_t));
    if (!capacity) {
        return -1;
    }
    uint8_t* flags = (uint8_t*)trunk_lcn_realloc(state->trunk_lcn_avoid, capacity);
    if (!flags) {
        return -1;
    }
    DSD_MEMSET(flags + state->trunk_lcn_avoid_capacity, 0, capacity - state->trunk_lcn_avoid_capacity);
    state->trunk_lcn_avoid = flags;
    state->trunk_lcn_avoid_capacity = capacity;
    return 0;
}

void
dsd_state_trunk_lcn_avoid_free(dsd_state* state) {
    if (!state) {
        return;
    }
    free(state->trunk_lcn_avoid);
    state->trunk_lcn_avoid = NULL;
    state->trunk_lcn_avoid_capacity = 0;
}

int
dsd_state_trunk_lcn_keys_reserve(dsd_state* state, size_t count) {
    if (!state) {
        return -1;
    }
    if (count <= state->trunk_lcn_keys_capacity) {
        return 0;
    }
    const size_t capacity = trunk_lcn_grown_capacity(state->trunk_lcn_keys_capacity, count, sizeof(dsd_key_set));
    if (!capacity) {
        return -1;
    }
    dsd_key_set* keys = (dsd_key_set*)calloc(capacity, sizeof(*keys));
    if (!keys) {
        return -1;
    }
    /* Structural move: each entry pointer keeps its single owner in the new
     * array. Deep-freeing the old structs would invalidate the moved sets. The
     * decoder thread owns imports/growth, so no reader can observe the brief
     * unpublished copy or retain a pointer across this call. */
    dsd_key_set* const old_keys = state->trunk_lcn_keys;
    const size_t old_capacity = state->trunk_lcn_keys_capacity;
    if (old_keys != NULL && old_capacity > 0U) {
        DSD_MEMCPY(keys, old_keys, old_capacity * sizeof(*keys));
        DSD_SECURE_ZERO(old_keys, old_capacity * sizeof(*old_keys));
        free(old_keys);
    }
    state->trunk_lcn_keys = keys;
    state->trunk_lcn_keys_capacity = capacity;
    return 0;
}

void
dsd_state_trunk_lcn_keys_free(dsd_state* state) {
    if (!state) {
        return;
    }
    for (size_t i = 0; i < state->trunk_lcn_keys_capacity; i++) {
        dsd_key_set_free(&state->trunk_lcn_keys[i]);
    }
    DSD_SECURE_ZERO(state->trunk_lcn_keys, state->trunk_lcn_keys_capacity * sizeof(*state->trunk_lcn_keys));
    free(state->trunk_lcn_keys);
    state->trunk_lcn_keys = NULL;
    state->trunk_lcn_keys_capacity = 0;
}

int
dsd_state_trunk_lcn_keys_set(dsd_state* state, size_t index, dsd_key_set* ks) {
    if (!state || !ks || index == SIZE_MAX) {
        return -1;
    }
    if (dsd_state_trunk_lcn_keys_reserve(state, index + 1) != 0) {
        return -1;
    }
    dsd_key_set_free(&state->trunk_lcn_keys[index]);
    state->trunk_lcn_keys[index] = *ks;
    DSD_SECURE_ZERO(ks, sizeof(*ks));
    return 0;
}

const dsd_key_set*
dsd_state_trunk_lcn_keys_get(const dsd_state* state, size_t index) {
    if (!state || !state->trunk_lcn_keys || index >= state->trunk_lcn_keys_capacity) {
        return NULL;
    }
    if (state->trunk_lcn_keys[index].present == 0) {
        return NULL;
    }
    return &state->trunk_lcn_keys[index];
}

int
dsd_state_trunk_lcn_keys_present(const dsd_state* state) {
    if (!state || !state->trunk_lcn_keys) {
        return 0;
    }
    for (size_t i = 0; i < state->trunk_lcn_keys_capacity; i++) {
        if (state->trunk_lcn_keys[i].present != 0) {
            return 1;
        }
    }
    return 0;
}

/* Rows the list and the store both reach: the count the status line reports and the
 * clear helper returns. Flags past a shrunk list stay in the store but stop counting. */
static size_t
trunk_lcn_avoid_span(const dsd_state* state) {
    size_t span = state->lcn_freq_count > 0 ? (size_t)state->lcn_freq_count : 0;
    if (span > state->trunk_lcn_avoid_capacity) {
        span = state->trunk_lcn_avoid_capacity;
    }
    return state->trunk_lcn_avoid ? span : 0;
}

/* Recount both totals over the span: lcn_avoid_total exactly, lcn_avoid_count saturated for the status line. */
static void
trunk_lcn_avoid_recount(dsd_state* state) {
    const size_t span = trunk_lcn_avoid_span(state);
    size_t count = 0;
    for (size_t i = 0; i < span; i++) {
        count += state->trunk_lcn_avoid[i] ? 1U : 0U;
    }
    state->lcn_avoid_total = count;
    state->lcn_avoid_count = count > UINT16_MAX ? UINT16_MAX : (uint16_t)count;
}

int
dsd_state_trunk_lcn_avoid_set(dsd_state* state, size_t index, int avoided) {
    if (!state || index == SIZE_MAX) {
        return -1;
    }
    if (!avoided && index >= state->trunk_lcn_avoid_capacity) {
        // Nothing to clear and no reason to allocate.
        return 0;
    }
    if (dsd_state_trunk_lcn_avoid_reserve(state, index + 1) != 0) {
        return -1;
    }
    const uint8_t flag = avoided ? 1U : 0U;
    if (state->trunk_lcn_avoid[index] != flag) {
        state->trunk_lcn_avoid[index] = flag;
        state->lcn_avoid_rev = dsd_state_rev_next();
    }
    trunk_lcn_avoid_recount(state);
    return 0;
}

int
dsd_state_trunk_lcn_avoid_get(const dsd_state* state, size_t index) {
    if (!state || !state->trunk_lcn_avoid || index >= state->trunk_lcn_avoid_capacity) {
        return 0;
    }
    return state->trunk_lcn_avoid[index] ? 1 : 0;
}

/* Whether any flag in the store is set, past the list included: what a clear would change. */
static int
trunk_lcn_avoid_any(const dsd_state* state) {
    for (size_t i = 0; state->trunk_lcn_avoid && i < state->trunk_lcn_avoid_capacity; i++) {
        if (state->trunk_lcn_avoid[i]) {
            return 1;
        }
    }
    return 0;
}

int
dsd_state_trunk_lcn_avoid_clear(dsd_state* state) {
    if (!state) {
        return 0;
    }
    const int cleared = state->trunk_lcn_avoid ? (int)state->lcn_avoid_count : 0;
    if (trunk_lcn_avoid_any(state)) {
        DSD_MEMSET(state->trunk_lcn_avoid, 0, state->trunk_lcn_avoid_capacity);
        state->lcn_avoid_rev = dsd_state_rev_next();
    }
    state->lcn_avoid_count = 0;
    state->lcn_avoid_total = 0;
    return cleared;
}

void
dsd_state_trunk_lcn_replace_begin(dsd_state* state) {
    if (!state) {
        return;
    }
    dsd_state_trunk_lcn_avoid_free(state);
    state->lcn_avoid_count = 0;
    state->lcn_avoid_total = 0;
    state->lcn_list_rev = dsd_state_rev_next();
    state->lcn_avoid_rev = dsd_state_rev_next();
}

int
dsd_state_trunk_lcn_freq_write(dsd_state* state, int row, long int hz) {
    if (!state || row < 0 || dsd_state_trunk_lcn_reserve(state, (size_t)row + 1U) != 0) {
        return -1;
    }
    long int* slot = dsd_state_trunk_lcn_slot(state, row);
    if (*slot != hz && dsd_state_trunk_lcn_avoid_get(state, (size_t)row)) {
        state->lcn_avoid_rev = dsd_state_rev_next();
    }
    *slot = hz;
    return 0;
}

void
dsd_state_trunk_lcn_count_raise(dsd_state* state, int count) {
    if (!state || state->lcn_freq_count >= count) {
        return;
    }
    state->lcn_freq_count = count;
    /* No store, nothing to bring in: the common case of an append to a list nobody avoided in. */
    if (!state->trunk_lcn_avoid) {
        return;
    }
    const size_t before = state->lcn_avoid_total;
    trunk_lcn_avoid_recount(state);
    if (state->lcn_avoid_total != before) {
        state->lcn_avoid_rev = dsd_state_rev_next();
    }
}

int
dsd_state_trunk_scan_avoids_reserve(dsd_state* state, size_t count) {
    if (!state) {
        return -1;
    }
    if (count <= state->trunk_scan_avoid_capacity) {
        return 0;
    }
    const size_t capacity =
        trunk_lcn_grown_capacity(state->trunk_scan_avoid_capacity, count, sizeof(dsd_trunk_scan_avoid_entry));
    if (!capacity) {
        return -1;
    }
    dsd_trunk_scan_avoid_entry* entries =
        (dsd_trunk_scan_avoid_entry*)trunk_lcn_realloc(state->trunk_scan_avoids, capacity * sizeof(*entries));
    if (!entries) {
        return -1;
    }
    state->trunk_scan_avoids = entries;
    state->trunk_scan_avoid_capacity = capacity;
    return 0;
}

int
dsd_state_trunk_scan_avoids_set(dsd_state* state, const dsd_trunk_scan_avoid_entry* entries, size_t count) {
    if (!state || (count > 0U && !entries)) {
        return -1;
    }
    if (dsd_state_trunk_scan_avoids_reserve(state, count) != 0) {
        state->trunk_scan_avoid_count = 0;
        return -1;
    }
    if (count > 0U) {
        DSD_MEMCPY(state->trunk_scan_avoids, entries, count * sizeof(*entries));
    }
    state->trunk_scan_avoid_count = count;
    return 0;
}

void
dsd_state_trunk_scan_avoids_free(dsd_state* state) {
    if (!state) {
        return;
    }
    free(state->trunk_scan_avoids);
    state->trunk_scan_avoids = NULL;
    state->trunk_scan_avoid_count = 0;
    state->trunk_scan_avoid_capacity = 0;
}

int
dsd_state_trunk_scan_entry_reasons_reserve(dsd_state* state, size_t count) {
    if (!state) {
        return -1;
    }
    if (count <= state->trunk_scan_entry_reason_capacity) {
        return 0;
    }
    const size_t capacity = trunk_lcn_grown_capacity(state->trunk_scan_entry_reason_capacity, count, sizeof(uint8_t));
    if (!capacity) {
        return -1;
    }
    uint8_t* reasons = (uint8_t*)trunk_lcn_realloc(state->trunk_scan_entry_reasons, capacity);
    if (!reasons) {
        return -1;
    }
    state->trunk_scan_entry_reasons = reasons;
    state->trunk_scan_entry_reason_capacity = capacity;
    return 0;
}

int
dsd_state_trunk_scan_entry_reasons_set(dsd_state* state, const uint8_t* reasons, size_t count) {
    if (!state || (count > 0U && !reasons)) {
        return -1;
    }
    if (dsd_state_trunk_scan_entry_reasons_reserve(state, count) != 0) {
        state->trunk_scan_entry_reason_count = 0;
        return -1;
    }
    if (count > 0U) {
        DSD_MEMCPY(state->trunk_scan_entry_reasons, reasons, count);
    }
    state->trunk_scan_entry_reason_count = count;
    return 0;
}

void
dsd_state_trunk_scan_entry_reasons_free(dsd_state* state) {
    if (!state) {
        return;
    }
    free(state->trunk_scan_entry_reasons);
    state->trunk_scan_entry_reasons = NULL;
    state->trunk_scan_entry_reason_count = 0;
    state->trunk_scan_entry_reason_capacity = 0;
}

int
dsd_state_trunk_lcn_usable_count(const dsd_state* state) {
    if (!state || state->lcn_freq_count <= 0) {
        return 0;
    }
    int usable = 0;
    for (int i = 0; i < state->lcn_freq_count; i++) {
        if (*dsd_state_trunk_lcn_slot_const(state, i) != 0 && !dsd_state_trunk_lcn_avoid_get(state, (size_t)i)) {
            usable++;
        }
    }
    return usable;
}

int
dsd_state_trunk_lcn_next_unavoided(const dsd_state* state, int from) {
    if (!state || state->lcn_freq_count <= 0) {
        return -1;
    }
    const int count = state->lcn_freq_count;
    int next = (from < 0 || from >= count) ? 0 : from;
    for (int examined = 0; examined < count; examined++) {
        if (!dsd_state_trunk_lcn_avoid_get(state, (size_t)next)) {
            return next;
        }
        next++;
        if (next >= count) {
            next = 0;
        }
    }
    return -1;
}

void
dsd_state_trunk_lcn_free(dsd_state* state) {
    if (!state) {
        return;
    }
    dsd_channel_modes_clear(state);
    free(state->trunk_lcn_freq_ext);
    state->trunk_lcn_freq_ext = NULL;
    state->trunk_lcn_freq_ext_capacity = 0;
    dsd_state_trunk_lcn_name_free(state);
    dsd_state_trunk_lcn_avoid_free(state);
    dsd_state_trunk_lcn_keys_free(state);
    dsd_key_set_free(&state->scan_keys_baseline);
    dsd_key_set_free(&state->scan_keys_active);
    state->scan_keys_active_set = 0;
}

int
dsd_state_trunk_lcn_user_list_present(const dsd_opts* opts, const dsd_state* state) {
    if (opts && opts->chan_in_file[0] != '\0') {
        return 1;
    }
    /* A parked target's own map; a paused scan's manual session imports none (issue #671). */
    if (!opts || !state || !dsd_trunk_scan_owns_tuner(opts, state)) {
        return 0;
    }
    return (state->lcn_freq_count > 1) ? 1 : 0;
}

/* The hunt conditions shared by every protocol's control-channel hunt, the owner aside. */
static int
trunk_hunt_session_eligible(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1 || opts->scanner_mode == 1 || opts->trunk_scan_enabled == 1
        || opts->trunk_is_tuned != 0 || state->input_boundary != 0
        || !dsd_opts_session_can_tune(opts, opts->use_rigctl == 1)) {
        return 0;
    }
    if (!dsd_state_trunk_lcn_user_list_present(opts, state)) {
        return 0;
    }
    for (int i = 0; i < state->lcn_freq_count; i++) {
        if (*dsd_state_trunk_lcn_slot_const(state, i) > 0) {
            return 1;
        }
    }
    return 0;
}

int
dsd_state_trunk_cold_start_eligible(const dsd_opts* opts, const dsd_state* state) {
    return trunk_hunt_session_eligible(opts, state)
           && state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_UNKNOWN;
}

int
dsd_state_trunk_dmr_hunt_eligible(const dsd_opts* opts, const dsd_state* state) {
    return trunk_hunt_session_eligible(opts, state)
           && (state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_UNKNOWN
               || state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_DMR);
}

int
dsd_state_trunk_nxdn_hunt_eligible(const dsd_opts* opts, const dsd_state* state) {
    return trunk_hunt_session_eligible(opts, state)
           && (state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_UNKNOWN
               || state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_NXDN);
}

typedef struct {
    size_t capacity;
    size_t declared_count;
    /* Those of a digital mode, so a list without one is told without a walk (dsd_channel_modes_have_digital()). */
    size_t digital_count;
    dsd_scan_mode* rows;
    dsd_scan_row_profile** profiles;
    size_t profile_capacity;
    /* Rows whose profile carries at least one option. Like declared_count, a nonzero value
     * routes the scan through the typed scanner, which is the only path that applies them. */
    size_t profile_count;
    dsd_tg_policy_store* group_baseline;
    dsd_tg_policy_store* group_suspended_row;
    int group_active;
    int group_suspended;
    dsd_dmr_key_map map_baseline;
    dsd_dmr_key_map map_row;
    int map_active;
    int map_suspended;
} channel_modes;

static void
channel_modes_cleanup(void* ptr) {
    channel_modes* modes = (channel_modes*)ptr;
    for (size_t i = 0; i < modes->profile_capacity; i++) {
        dsd_scan_profile_free(modes->profiles[i]);
    }
    free((void*)modes->profiles);
    dsd_tg_policy_release(modes->group_baseline);
    dsd_tg_policy_release(modes->group_suspended_row);
    free(modes->rows);
    free(modes);
}

dsd_scan_mode
dsd_channel_mode_get(const dsd_state* state, size_t row) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    return modes && row < modes->capacity ? modes->rows[row] : DSD_SCAN_MODE_INHERIT;
}

int
dsd_channel_modes_present(const dsd_state* state) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    return modes && (modes->declared_count != 0 || modes->profile_count != 0);
}

/* A row's declared mode is a digital decoder's: not the session's (INHERIT), nor an analog monitor's. */
static int
channel_mode_is_digital(dsd_scan_mode mode) {
    return mode != DSD_SCAN_MODE_INHERIT && mode != DSD_SCAN_MODE_NFM && mode != DSD_SCAN_MODE_AM;
}

int
dsd_channel_modes_have_digital(const dsd_state* state) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    return modes && modes->digital_count != 0;
}

int
dsd_channel_mode_hears_tones(const dsd_state* state, size_t row, int configured_fm_monitor) {
    if (!state) {
        return 0;
    }
    const dsd_scan_mode mode = dsd_channel_mode_get(state, row);
    return mode == DSD_SCAN_MODE_NFM || (configured_fm_monitor && mode == DSD_SCAN_MODE_INHERIT);
}

int
dsd_channel_modes_hear_tones(const dsd_state* state, int configured_fm_monitor) {
    if (!state) {
        return 0;
    }
    for (int row = 0; row < state->lcn_freq_count; row++) {
        if (*dsd_state_trunk_lcn_slot_const(state, row) != 0
            && dsd_channel_mode_hears_tones(state, (size_t)row, configured_fm_monitor)) {
            return 1;
        }
    }
    return 0;
}

int
dsd_channel_modes_conventional_hear_tones(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    const int fm_monitor = dsd_scan_mode_configured_fm_monitor(opts, state);
    if (opts->scanner_mode == 1 && state->lcn_freq_count > 0) {
        return dsd_channel_modes_hear_tones(state, fm_monitor);
    }
    return fm_monitor;
}

static int
channel_profile_has_options(const dsd_scan_row_profile* profile) {
    return profile != NULL && profile->values.present != 0;
}

int
dsd_channel_mode_set(dsd_state* state, size_t row, dsd_scan_mode mode) {
    if (!state || row >= SIZE_MAX / sizeof(dsd_scan_mode) || (unsigned)mode > DSD_SCAN_MODE_LAST) {
        return -1;
    }
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes) {
        if (mode == DSD_SCAN_MODE_INHERIT) {
            return 0;
        }
        modes = (channel_modes*)calloc(1, sizeof(*modes));
        if (!modes) {
            return -1;
        }
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_CORE_CHANNEL_MODES, modes, channel_modes_cleanup);
    }
    if (row >= modes->capacity) {
        const size_t capacity = trunk_lcn_grown_capacity(modes->capacity, row + 1, sizeof(dsd_scan_mode));
        if (!capacity) {
            return -1;
        }
        dsd_scan_mode* rows = (dsd_scan_mode*)realloc(modes->rows, capacity * sizeof(*rows));
        if (!rows) {
            return -1;
        }
        DSD_MEMSET(rows + modes->capacity, 0, (capacity - modes->capacity) * sizeof(*rows));
        modes->rows = rows;
        modes->capacity = capacity;
    }
    if (modes->rows[row] != DSD_SCAN_MODE_INHERIT) {
        modes->declared_count--;
    }
    if (channel_mode_is_digital(modes->rows[row])) {
        modes->digital_count--;
    }
    modes->rows[row] = mode;
    if (mode != DSD_SCAN_MODE_INHERIT) {
        modes->declared_count++;
    }
    if (channel_mode_is_digital(mode)) {
        modes->digital_count++;
    }
    return 0;
}

void
dsd_channel_modes_clear(dsd_state* state) {
    dsd_scan_groups_leave(state);
    dsd_scan_maps_leave(state);
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_CORE_CHANNEL_MODES, NULL, NULL);
}

void
dsd_channel_modes_move(dsd_state* dst, dsd_state* src) {
    if (!dst || !src || dst == src) {
        return;
    }
    dsd_scan_groups_leave(dst);
    dsd_scan_groups_leave(src);
    dsd_scan_maps_leave(dst);
    dsd_scan_maps_leave(src);
    void* ptr = dsd_state_ext_get(src, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    /* Detach without cleanup before the source's normal teardown. */
    src->state_ext[DSD_STATE_EXT_CORE_CHANNEL_MODES] = NULL;
    src->state_ext_cleanup[DSD_STATE_EXT_CORE_CHANNEL_MODES] = NULL;
    (void)dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_CHANNEL_MODES, ptr, channel_modes_cleanup);
}

int
dsd_scan_groups_begin(dsd_state* state) {
    if (!state) {
        return -1;
    }
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (modes) {
        return 0;
    }
    modes = (channel_modes*)calloc(1, sizeof(*modes));
    if (!modes) {
        return -1;
    }
    (void)dsd_state_ext_set(state, DSD_STATE_EXT_CORE_CHANNEL_MODES, modes, channel_modes_cleanup);
    return 0;
}

const dsd_scan_row_profile*
dsd_channel_profile_get(const dsd_state* state, size_t row) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    return modes && row < modes->profile_capacity ? modes->profiles[row] : NULL;
}

int
dsd_channel_profile_set(dsd_state* state, size_t row, dsd_scan_row_profile* profile) {
    if (row >= SIZE_MAX / sizeof(dsd_scan_row_profile*) || dsd_scan_groups_begin(state)) {
        return -1;
    }
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes) {
        return -1;
    }
    if (row >= modes->profile_capacity) {
        size_t capacity = trunk_lcn_grown_capacity(modes->profile_capacity, row + 1, sizeof(*modes->profiles));
        if (!capacity) {
            return -1;
        }
        dsd_scan_row_profile** profiles =
            (dsd_scan_row_profile**)realloc((void*)modes->profiles, capacity * sizeof(*profiles));
        if (!profiles) {
            return -1;
        }
        DSD_MEMSET((void*)(profiles + modes->profile_capacity), 0,
                   (capacity - modes->profile_capacity) * sizeof(*profiles));
        modes->profiles = profiles;
        modes->profile_capacity = capacity;
    }
    modes->profile_count -= channel_profile_has_options(modes->profiles[row]);
    dsd_scan_profile_free(modes->profiles[row]);
    modes->profiles[row] = profile;
    modes->profile_count += channel_profile_has_options(profile);
    return 0;
}

void
dsd_scan_groups_leave(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->group_active) {
        return;
    }
    if (!modes->group_suspended) {
        dsd_tg_policy_install(state, modes->group_baseline);
    }
    dsd_tg_policy_release(modes->group_baseline);
    dsd_tg_policy_release(modes->group_suspended_row);
    modes->group_baseline = NULL;
    modes->group_suspended_row = NULL;
    modes->group_active = modes->group_suspended = 0;
}

void
dsd_scan_groups_enter(dsd_state* state, const dsd_scan_row_profile* profile) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes) {
        return;
    }
    if (!profile || !(profile->values.present & DSD_SCAN_OPT_GROUP)) {
        dsd_scan_groups_leave(state);
        return;
    }
    if (!modes->group_active) {
        modes->group_baseline = dsd_tg_policy_retain(state);
        modes->group_active = 1;
    }
    dsd_tg_policy_install(state, profile->groups);
}

int
dsd_scan_groups_row_active(const dsd_state* state) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    return modes && modes->group_active && !modes->group_suspended;
}

int
dsd_scan_groups_held_store(const dsd_state* state, dsd_tg_policy_store** held) {
    const channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (held) {
        *held = NULL;
    }
    if (!modes || !modes->group_active) {
        return 0;
    }
    if (held) {
        *held = modes->group_suspended ? modes->group_suspended_row : modes->group_baseline;
    }
    return modes->group_suspended ? 2 : 1;
}

int
dsd_scan_groups_suspend(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->group_active || modes->group_suspended) {
        return 0;
    }
    modes->group_suspended_row = dsd_tg_policy_retain(state);
    dsd_tg_policy_restore(state, modes->group_baseline);
    modes->group_suspended = 1;
    return 1;
}

void
dsd_scan_groups_resume(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->group_suspended) {
        return;
    }
    dsd_tg_policy_release(modes->group_baseline);
    modes->group_baseline = dsd_tg_policy_retain(state);
    dsd_tg_policy_restore(state, modes->group_suspended_row);
    dsd_tg_policy_release(modes->group_suspended_row);
    modes->group_suspended_row = NULL;
    modes->group_suspended = 0;
}

void
dsd_dmr_key_map_capture(const dsd_state* state, dsd_dmr_key_map* out) {
    if (!state || !out) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    const int count = state->dmr_tg_key_map_count;
    if (count < 0 || count > DSD_DMR_TG_KEY_MAP_MAX) {
        return;
    }
    out->count = count;
    DSD_MEMCPY(out->tg, state->dmr_tg_key_map_tg, (size_t)count * sizeof(out->tg[0]));
    DSD_MEMCPY(out->kid, state->dmr_tg_key_map_kid, (size_t)count * sizeof(out->kid[0]));
}

int
dsd_dmr_key_map_validate(const dsd_dmr_key_map* map) {
    if (!map || map->count < 0 || map->count > DSD_DMR_TG_KEY_MAP_MAX) {
        return -1;
    }
    for (int i = 0; i < map->count; ++i) {
        if (!map->tg[i] || map->tg[i] > 0xFFFFFFU) {
            return -1;
        }
        for (int j = 0; j < i; ++j) {
            if (map->tg[j] == map->tg[i]) {
                return -1;
            }
        }
    }
    return 0;
}

int
dsd_dmr_key_map_install(dsd_state* state, const dsd_dmr_key_map* map) {
    if (!state || dsd_dmr_key_map_validate(map)) {
        return -1;
    }
    DSD_MEMSET(state->dmr_tg_key_map_tg, 0, sizeof(state->dmr_tg_key_map_tg));
    DSD_MEMSET(state->dmr_tg_key_map_kid, 0, sizeof(state->dmr_tg_key_map_kid));
    state->dmr_tg_key_map_count = map->count;
    DSD_MEMCPY(state->dmr_tg_key_map_tg, map->tg, (size_t)map->count * sizeof(map->tg[0]));
    DSD_MEMCPY(state->dmr_tg_key_map_kid, map->kid, (size_t)map->count * sizeof(map->kid[0]));
    DSD_MEMSET(state->dmr_tg_key_note_epoch, 0, sizeof(state->dmr_tg_key_note_epoch));
    DSD_MEMSET(state->dmr_tg_key_skip_epoch, 0, sizeof(state->dmr_tg_key_skip_epoch));
    return 0;
}

void
dsd_scan_maps_leave(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->map_active) {
        return;
    }
    if (!modes->map_suspended) {
        (void)dsd_dmr_key_map_install(state, &modes->map_baseline);
    }
    modes->map_active = modes->map_suspended = 0;
    DSD_MEMSET(&modes->map_baseline, 0, sizeof(modes->map_baseline));
    DSD_MEMSET(&modes->map_row, 0, sizeof(modes->map_row));
}

int
dsd_scan_maps_enter(dsd_state* state, const dsd_scan_row_profile* profile) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes) {
        return 0;
    }
    dsd_dmr_key_map before = {0};
    dsd_dmr_key_map_capture(state, &before);
    if (!profile || !(profile->values.present & DSD_SCAN_OPT_DMR_MAP)) {
        dsd_scan_maps_leave(state);
    } else {
        if (dsd_dmr_key_map_install(state, &profile->dmr_map)) {
            return 0;
        }
        if (!modes->map_active) {
            modes->map_baseline = before;
        }
        modes->map_active = 1;
        modes->map_row = profile->dmr_map;
    }
    dsd_dmr_key_map after = {0};
    dsd_dmr_key_map_capture(state, &after);
    return before.count != after.count || memcmp(before.tg, after.tg, sizeof(before.tg)) != 0
           || memcmp(before.kid, after.kid, sizeof(before.kid)) != 0;
}

int
dsd_scan_maps_suspend(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->map_active || modes->map_suspended) {
        return 0;
    }
    (void)dsd_dmr_key_map_install(state, &modes->map_baseline);
    modes->map_suspended = 1;
    return 1;
}

void
dsd_scan_maps_resume(dsd_state* state) {
    channel_modes* modes = DSD_STATE_EXT_GET_AS(channel_modes, state, DSD_STATE_EXT_CORE_CHANNEL_MODES);
    if (!modes || !modes->map_suspended) {
        return;
    }
    dsd_dmr_key_map_capture(state, &modes->map_baseline);
    (void)dsd_dmr_key_map_install(state, &modes->map_row);
    modes->map_suspended = 0;
}
