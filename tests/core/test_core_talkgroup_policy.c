// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/scan_options.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/managed_file.h"
#include "dsd-neo/platform/platform.h"
#include "managed_file_test_support.h"
#include "test_env.h"
#include "test_support.h"

#include "../test_support/radio_policy_test.h"

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s failed\n", tag);
        return 1;
    }
    return 0;
}

static void
free_test_state(dsd_state* st) {
    if (st) {
        dsd_state_ext_free_all(st);
    }
    free(st);
}

static void
init_entry(dsd_tg_policy_entry* e, uint32_t id, const char* mode, const char* name, uint8_t source) {
    DSD_MEMSET(e, 0, sizeof(*e));
    e->id_start = id;
    e->id_end = id;
    DSD_SNPRINTF(e->mode, sizeof(e->mode), "%s", mode ? mode : "");
    DSD_SNPRINTF(e->name, sizeof(e->name), "%s", name ? name : "");
    e->source = source;
    e->audio = (strcmp(e->mode, "B") == 0 || strcmp(e->mode, "DE") == 0) ? 0 : 1;
    e->record = e->audio;
    e->stream = e->audio;
}

static unsigned int
policy_generation(const dsd_state* st) {
    unsigned int generation = 0;
    dsd_tg_policy_table_version(st, NULL, &generation);
    return generation;
}

static size_t
policy_count(const dsd_state* st) {
    return dsd_tg_policy_entry_count(st);
}

static int
test_block_reason_labels(void) {
    static const struct {
        uint32_t reason;
        const char* label;
    } cases[] = {
        {DSD_TG_POLICY_BLOCK_NONE, "policy"},
        {DSD_TG_POLICY_BLOCK_GROUP_DISABLED, "group-disabled"},
        {DSD_TG_POLICY_BLOCK_PRIVATE_DISABLED, "private-disabled"},
        {DSD_TG_POLICY_BLOCK_DATA_DISABLED, "data-disabled"},
        {DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED, "enc-disabled"},
        {DSD_TG_POLICY_BLOCK_ALLOWLIST, "allowlist"},
        {DSD_TG_POLICY_BLOCK_MODE, "mode"},
        {DSD_TG_POLICY_BLOCK_HOLD, "hold"},
        {DSD_TG_POLICY_BLOCK_AUDIO, "audio"},
        {DSD_TG_POLICY_BLOCK_RECORD, "record"},
        {DSD_TG_POLICY_BLOCK_STREAM, "stream"},
        {DSD_TG_POLICY_BLOCK_HOLD | DSD_TG_POLICY_BLOCK_ALLOWLIST, "hold"},
    };

    int rc = 0;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |=
            expect_true(cases[i].label, strcmp(dsd_tg_policy_block_reason_label(cases[i].reason), cases[i].label) == 0);
    }
    return rc;
}

static int
test_snapshot_reclones_recreated_context(void) {
    int rc = 0;
    dsd_state* live = (dsd_state*)calloc(1, sizeof(*live));
    dsd_state* snap = (dsd_state*)calloc(1, sizeof(*snap));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    if (!live || !snap) {
        free_test_state(live);
        free_test_state(snap);
        return 1;
    }

    init_entry(&e, 42, "A", "OLD", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("snapshot seed live row", dsd_tg_policy_append_exact(live, &e) == 0);
    rc |= expect_true("snapshot initial copy", dsd_tg_policy_copy_snapshot(snap, live) == 0);
    rc |= expect_true("snapshot initial lookup", dsd_tg_policy_lookup_id(snap, 42, &lookup) == 0);
    rc |= expect_true("snapshot initial label", strcmp(lookup.entry.name, "OLD") == 0);

    dsd_state_ext_free_all(live);
    init_entry(&e, 42, "B", "NEW", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("snapshot recreate live row", dsd_tg_policy_append_exact(live, &e) == 0);
    rc |= expect_true("snapshot recreated generation matches old", policy_generation(live) == 1u);
    rc |= expect_true("snapshot recreated count matches old", policy_count(live) == 1u);
    rc |= expect_true("snapshot recreated copy", dsd_tg_policy_copy_snapshot(snap, live) == 0);
    rc |= expect_true("snapshot recreated lookup", dsd_tg_policy_lookup_id(snap, 42, &lookup) == 0);
    rc |= expect_true("snapshot recloned label", strcmp(lookup.entry.name, "NEW") == 0);
    rc |= expect_true("snapshot recloned mode", strcmp(lookup.entry.mode, "B") == 0);

    free_test_state(live);
    free_test_state(snap);
    return rc;
}

static int
test_snapshot_reclones_recreated_empty_reload_context(void) {
    int rc = 0;
    dsd_state* live = (dsd_state*)calloc(1, sizeof(*live));
    dsd_state* snap = (dsd_state*)calloc(1, sizeof(*snap));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    char path_template[64];
    int fd = -1;
    if (!live || !snap || !opts) {
        free_test_state(live);
        free_test_state(snap);
        free(opts);
        return 1;
    }

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", "dsd-neo-test-tg-empty-reload-XXXXXX");
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free_test_state(live);
        free_test_state(snap);
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);

    rc |= expect_true("snapshot empty reload seed", dsd_tg_policy_reload_group_file(opts, live) == 0);
    init_entry(&e, 42, "A", "OLD", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("snapshot empty reload append old row", dsd_tg_policy_append_exact(live, &e) == 0);
    rc |= expect_true("snapshot empty reload old generation", policy_generation(live) == 2u);
    rc |= expect_true("snapshot empty reload old count", policy_count(live) == 1u);
    rc |= expect_true("snapshot empty reload initial copy", dsd_tg_policy_copy_snapshot(snap, live) == 0);
    rc |= expect_true("snapshot empty reload initial lookup", dsd_tg_policy_lookup_id(snap, 42, &lookup) == 0);
    rc |= expect_true("snapshot empty reload initial label", strcmp(lookup.entry.name, "OLD") == 0);

    dsd_state_ext_free_all(live);
    rc |= expect_true("snapshot empty reload recreate", dsd_tg_policy_reload_group_file(opts, live) == 0);
    init_entry(&e, 42, "B", "NEW", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("snapshot empty reload append new row", dsd_tg_policy_append_exact(live, &e) == 0);
    rc |= expect_true("snapshot empty reload recreated generation matches old", policy_generation(live) == 2u);
    rc |= expect_true("snapshot empty reload recreated count matches old", policy_count(live) == 1u);
    rc |= expect_true("snapshot empty reload recreated copy", dsd_tg_policy_copy_snapshot(snap, live) == 0);
    rc |= expect_true("snapshot empty reload recreated lookup", dsd_tg_policy_lookup_id(snap, 42, &lookup) == 0);
    rc |= expect_true("snapshot empty reload recloned label", strcmp(lookup.entry.name, "NEW") == 0);
    rc |= expect_true("snapshot empty reload recloned mode", strcmp(lookup.entry.mode, "B") == 0);

    (void)remove(path_template);
    free_test_state(live);
    free_test_state(snap);
    free(opts);
    return rc;
}

static int
test_lookup_and_precedence(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    if (!st) {
        return 1;
    }

    init_entry(&e, 1201, "A", "FIRST", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append exact first", dsd_tg_policy_append_exact(st, &e) == 0);
    init_entry(&e, 1201, "B", "SECOND", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append exact duplicate", dsd_tg_policy_append_exact(st, &e) == 0);

    init_entry(&e, 1200, "B", "RANGE", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1299;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append range", dsd_tg_policy_add_range_entry(st, &e) == 0);

    rc |= expect_true("lookup exact wins", dsd_tg_policy_lookup_id(st, 1201, &lookup) == 0);
    rc |= expect_true("exact match type", lookup.match == DSD_TG_POLICY_MATCH_EXACT);
    rc |= expect_true("first duplicate wins", strcmp(lookup.entry.mode, "A") == 0);

    rc |= expect_true("lookup range", dsd_tg_policy_lookup_id(st, 1205, &lookup) == 0);
    rc |= expect_true("range match", lookup.match == DSD_TG_POLICY_MATCH_RANGE);
    rc |= expect_true("range mode", strcmp(lookup.entry.mode, "B") == 0);

    init_entry(&e, 1205, "A", "NARROW", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1208;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append narrow range", dsd_tg_policy_add_range_entry(st, &e) == 0);
    rc |= expect_true("lookup narrow", dsd_tg_policy_lookup_id(st, 1206, &lookup) == 0);
    rc |= expect_true("narrow wins", strcmp(lookup.entry.name, "NARROW") == 0);

    init_entry(&e, 1300, "A", "SPAN-1", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1309;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append span1", dsd_tg_policy_add_range_entry(st, &e) == 0);
    init_entry(&e, 1300, "B", "SPAN-2", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1309;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append span2", dsd_tg_policy_add_range_entry(st, &e) == 0);
    rc |= expect_true("lookup equal span", dsd_tg_policy_lookup_id(st, 1305, &lookup) == 0);
    rc |= expect_true("last inserted equal-span wins", strcmp(lookup.entry.name, "SPAN-2") == 0);

    free_test_state(st);
    return rc;
}

static int
test_policy_exact_lookup(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    if (!st) {
        return 1;
    }

    init_entry(&e, 1, "A", "RANGE", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 100;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append range", dsd_tg_policy_add_range_entry(st, &e) == 0);
    init_entry(&e, 42, "DE", "EXACT", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append exact", dsd_tg_policy_append_exact(st, &e) == 0);

    rc |= expect_true("lookup exact", dsd_tg_policy_lookup_id(st, 42, &lookup) == 0);
    rc |= expect_true("exact wins over range", lookup.match == DSD_TG_POLICY_MATCH_EXACT);
    rc |= expect_true("exact source", lookup.entry.source == DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("exact mode", strcmp(lookup.entry.mode, "DE") == 0);
    rc |= expect_true("lookup range other", dsd_tg_policy_lookup_id(st, 55, &lookup) == 0);
    rc |= expect_true("range for non-exact", lookup.match == DSD_TG_POLICY_MATCH_RANGE);

    init_entry(&e, 200, "A", "BAD-RANGE", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.kind = DSD_TG_POLICY_ROW_EXACT;
    rc |= expect_true("reject exact in range helper", dsd_tg_policy_add_range_entry(st, &e) == 1);

    free_test_state(st);
    return rc;
}

static int
test_upsert_modes(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    if (!st) {
        return 1;
    }

    init_entry(&e, 500, "A", "IMPORTED", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append imported", dsd_tg_policy_append_exact(st, &e) == 0);

    init_entry(&e, 500, "B", "LOCKOUT", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    rc |= expect_true("add-if-missing no-op",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_ADD_IF_MISSING) == 0);
    rc |= expect_true("lookup imported unchanged", dsd_tg_policy_lookup_id(st, 500, &lookup) == 0);
    rc |= expect_true("imported protected", strcmp(lookup.entry.mode, "A") == 0);

    rc |= expect_true("replace-first updates",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_REPLACE_FIRST) == 0);
    rc |= expect_true("lookup replaced", dsd_tg_policy_lookup_id(st, 500, &lookup) == 0);
    rc |= expect_true("mode replaced", strcmp(lookup.entry.mode, "B") == 0);

    init_entry(&e, 600, "D", "LEARN-OLD", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("append learned", dsd_tg_policy_append_exact(st, &e) == 0);
    init_entry(&e, 600, "D", "LEARN-NEW", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("replace-learned updates learned",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY) == 0);
    rc |= expect_true("learned refreshed", dsd_tg_policy_lookup_id(st, 600, &lookup) == 0);
    rc |= expect_true("learned name refreshed", strcmp(lookup.entry.name, "LEARN-NEW") == 0);

    init_entry(&e, 500, "D", "SHOULD-NOT-CHANGE", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("replace-learned protects imported/lockout",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY) == 0);
    rc |= expect_true("protected row unchanged", dsd_tg_policy_lookup_id(st, 500, &lookup) == 0);
    rc |= expect_true("protected row still lockout", strcmp(lookup.entry.mode, "B") == 0);

    // A repeat of the learned row's name and mode bumps no generation; a change does.
    uint64_t context = 0;
    unsigned int before = 0;
    unsigned int after = 0;
    init_entry(&e, 600, "D", "LEARN-NEW", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    dsd_tg_policy_table_version(st, &context, &before);
    rc |= expect_true("replace-learned repeat ok",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY) == 0);
    dsd_tg_policy_table_version(st, &context, &after);
    rc |= expect_true("replace-learned repeat keeps the generation", after == before);
    init_entry(&e, 600, "DE", "LEARN-NEW", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("replace-learned mode change ok",
                      dsd_tg_policy_upsert_exact(st, &e, DSD_TG_POLICY_UPSERT_REPLACE_LEARNED_ONLY) == 0);
    dsd_tg_policy_table_version(st, &context, &after);
    rc |= expect_true("replace-learned mode change moves the generation", after != before);
    rc |= expect_true("replace-learned mode change applied",
                      dsd_tg_policy_lookup_id(st, 600, &lookup) == 0 && strcmp(lookup.entry.mode, "DE") == 0);

    free_test_state(st);
    return rc;
}

static int
test_learn_exact(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    uint64_t context = 0;
    unsigned int before = 0;
    unsigned int after = 0;
    if (!st) {
        return 1;
    }

    init_entry(&e, 700, "D", "UNIT 1", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    // A fresh state has no policy context yet: the first learned row creates it.
    rc |= expect_true("learn adds to a state with no policy context",
                      dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    dsd_tg_policy_table_version(st, &context, &before);
    rc |= expect_true("learn repeat unchanged", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_UNCHANGED);
    dsd_tg_policy_table_version(st, &context, &after);
    rc |= expect_true("learn repeat keeps the generation", after == before);

    init_entry(&e, 700, "D", "UNIT 1 RENAMED", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn rename replaces", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_REPLACED);
    rc |= expect_true("learn rename applied", dsd_tg_policy_lookup_id(st, 700, &lookup) == 0
                                                  && strcmp(lookup.entry.name, "UNIT 1 RENAMED") == 0);
    init_entry(&e, 700, "DE", "UNIT 1 RENAMED", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn mode-only change replaces",
                      dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_REPLACED);
    rc |= expect_true("learn mode-only change applied",
                      dsd_tg_policy_lookup_id(st, 700, &lookup) == 0 && strcmp(lookup.entry.mode, "DE") == 0);

    init_entry(&e, 710, "A", "IMPORTED", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append imported", dsd_tg_policy_append_exact(st, &e) == 0);
    init_entry(&e, 710, "D", "OVER THE AIR", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn keeps an imported row", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_KEPT);
    rc |= expect_true("imported row unchanged",
                      dsd_tg_policy_lookup_id(st, 710, &lookup) == 0 && strcmp(lookup.entry.name, "IMPORTED") == 0);

    init_entry(&e, 720, "D", "NOT LEARNED", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("learn refuses a non-learned entry",
                      dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_FAILED);

    free_test_state(st);
    return rc;
}

static int
test_evaluator_behaviors(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    dsd_tg_policy_decision decision;
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }

    /*
     * Keep all evaluator toggles enabled up front, then flip one switch at a
     * time. That makes each block-reason assertion isolate the intended gate.
     * Hold and private-call cases reuse the same policy table to cover overrides.
     */
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_use_allow_list = 1;

    init_entry(&e, 700, "A", "ALLOW", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.record = 0;
    e.stream = 1;
    e.priority = 10;
    e.preempt = 1;
    rc |= expect_true("append eval row", dsd_tg_policy_append_exact(st, &e) == 0);

    rc |= expect_true("allowlist miss eval", dsd_tg_policy_evaluate_group_call(opts, st, 701, 0, 0, 0, &decision) == 0);
    rc |= expect_true("allowlist miss blocks tune", decision.tune_allowed == 0);
    rc |= expect_true("allowlist block bit", (decision.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0);

    rc |= expect_true("known eval", dsd_tg_policy_evaluate_group_call(opts, st, 700, 0, 0, 0, &decision) == 0);
    rc |= expect_true("known tune allowed", decision.tune_allowed == 1);
    rc |= expect_true("known record blocked", decision.record_allowed == 0);
    rc |= expect_true("record block reason", (decision.block_reasons & DSD_TG_POLICY_BLOCK_RECORD) != 0);
    rc |= expect_true("priority preserved", decision.priority == 10 && decision.preempt_requested == 1);

    opts->trunk_tune_group_calls = 0;
    rc |= expect_true("group toggle block", dsd_tg_policy_evaluate_group_call(opts, st, 700, 0, 0, 0, &decision) == 0);
    rc |= expect_true("group disabled bit", (decision.block_reasons & DSD_TG_POLICY_BLOCK_GROUP_DISABLED) != 0);
    opts->trunk_tune_group_calls = 1;

    opts->trunk_tune_data_calls = 0;
    rc |= expect_true("data toggle block", dsd_tg_policy_evaluate_group_call(opts, st, 700, 0, 0, 1, &decision) == 0);
    rc |= expect_true("data disabled bit", (decision.block_reasons & DSD_TG_POLICY_BLOCK_DATA_DISABLED) != 0);
    opts->trunk_tune_data_calls = 1;

    opts->trunk_tune_enc_calls = 0;
    rc |= expect_true("enc toggle block", dsd_tg_policy_evaluate_group_call(opts, st, 700, 0, 1, 0, &decision) == 0);
    rc |= expect_true("enc disabled bit", (decision.block_reasons & DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED) != 0);
    opts->trunk_tune_enc_calls = 1;

    init_entry(&e, 702, "DE", "ENC-LO", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append de row", dsd_tg_policy_append_exact(st, &e) == 0);
    st->tg_hold = 702;
    rc |= expect_true("matching hold keeps mode block",
                      dsd_tg_policy_evaluate_group_call(opts, st, 702, 0, 0, 0, &decision) == 0);
    rc |= expect_true("matching hold tune blocked", decision.tune_allowed == 0);
    rc |= expect_true("matching hold audio blocked", decision.audio_allowed == 0);

    rc |= expect_true("hold mismatch block", dsd_tg_policy_evaluate_group_call(opts, st, 700, 0, 0, 0, &decision) == 0);
    rc |= expect_true("hold mismatch reason", (decision.block_reasons & DSD_TG_POLICY_BLOCK_HOLD) != 0);
    rc |= expect_true("hold mismatch mutes media", decision.audio_allowed == 0);

    init_entry(&e, 900, "A", "SRC-ALIAS", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append private src", dsd_tg_policy_append_exact(st, &e) == 0);
    opts->trunk_tune_private_calls = 1;
    opts->trunk_use_allow_list = 1;
    st->tg_hold = 0;
    // Private allowlist behavior can match either endpoint before mode gates run.
    rc |=
        expect_true("private unknown block", dsd_tg_policy_evaluate_private_call(opts, st, 1, 2, 0, 0, &decision) == 0);
    rc |= expect_true("private allowlist blocked",
                      decision.tune_allowed == 0 && (decision.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0);

    rc |= expect_true("private grant unknown eval",
                      dsd_tg_policy_evaluate_private_grant(opts, st, 1, 2, 0, 0, &decision) == 0);
    rc |= expect_true("private grant unknown allowed",
                      decision.tune_allowed == 1 && (decision.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) == 0);

    rc |= expect_true("private with known src",
                      dsd_tg_policy_evaluate_private_call(opts, st, 900, 901, 0, 0, &decision) == 0);
    rc |= expect_true("private known src allowed", decision.tune_allowed == 1);

    init_entry(&e, 901, "B", "DST-BLOCK", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("append private dst block", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("private mode block",
                      dsd_tg_policy_evaluate_private_call(opts, st, 900, 901, 0, 0, &decision) == 0);
    rc |= expect_true("private mode block reason",
                      decision.tune_allowed == 0 && (decision.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0);
    rc |= expect_true("private grant still evaluates explicit blocks",
                      dsd_tg_policy_evaluate_private_grant(opts, st, 900, 901, 0, 0, &decision) == 0);
    rc |= expect_true("private grant explicit block reason",
                      decision.tune_allowed == 0 && (decision.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0);

    free_test_state(st);
    free(opts);
    return rc;
}

static int
read_file_lines(const char* path, char* l1, size_t l1sz, char* l2, size_t l2sz, char* l3, size_t l3sz) {
    FILE* fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }
    if (l1) {
        l1[0] = '\0';
    }
    if (l2) {
        l2[0] = '\0';
    }
    if (l3) {
        l3[0] = '\0';
    }
    if (l1 && fgets(l1, (int)l1sz, fp) == NULL) {
        fclose(fp);
        return -1;
    }
    if (l2 && fgets(l2, (int)l2sz, fp) == NULL) {
        fclose(fp);
        return -1;
    }
    if (l3 && fgets(l3, (int)l3sz, fp) == NULL) {
        // The third line is optional, and a cast to void does not settle the
        // warn_unused_result that _FORTIFY_SOURCE puts on fgets.
        l3[0] = '\0';
    }
    fclose(fp);
    return 0;
}

/* A temp group file holding @p content (NULL: none at that path). */
static int
load_report_file(char* path, size_t size, const char* content) {
    DSD_SNPRINTF(path, size, "%s", "dsd-neo-test-tg-load-report-XXXXXX");
    const int fd = dsd_mkstemp(path);
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    if (!content) {
        return remove(path) != 0;
    }
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return 1;
    }
    const int bad = fputs(content, fp) < 0;
    return (fclose(fp) != 0) || bad;
}

/* What a group list read found, for a caller deciding whether the list can replace the live one or be written back
 * (discussion #748 follow-up R1). A file in another format (';' separators) is incomplete and never stands for its
 * file; a header-only or empty file is a complete empty list. */
static int
test_group_load_report(void) {
    static const struct {
        const char* tag;
        const char* content;
        int rc;
        unsigned int accepted;
        unsigned int skipped;
        int not_found;
        int incomplete;
    } cases[] = {
        {"rows and a malformed row", "id,mode,name\n100,A,ONE\n\n200,B,TWO\nnot a row\n", 0, 2u, 1u, 0, 0},
        {"';' separators", "id;mode;name\n100;A;ONE\n200;B;TWO\n", 0, 0u, 2u, 0, 1},
        {"header only", "id,mode,name\n", 0, 0u, 0u, 0, 0},
        {"empty file", "", 0, 0u, 0u, 0, 0},
        {"missing file", NULL, -1, 0u, 0u, 1, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char path[64];
        if (load_report_file(path, sizeof path, cases[i].content) != 0) {
            return 1;
        }
        dsd_tg_policy_load_report report;
        dsd_tg_policy_store* store = NULL;
        const int load_rc = dsd_tg_policy_load_counted(path, &store, &report);
        rc |= expect_true(cases[i].tag, load_rc == cases[i].rc);
        rc |= expect_true(cases[i].tag, report.accepted == cases[i].accepted && report.skipped == cases[i].skipped);
        rc |= expect_true(cases[i].tag, report.failed == 0u && report.not_found == cases[i].not_found);
        rc |= expect_true(cases[i].tag, dsd_tg_policy_load_report_incomplete(&report) == cases[i].incomplete);

        // The detached load a scan row uses carries the mark into the state that installs it, and its copies.
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        dsd_state* copy = (dsd_state*)calloc(1, sizeof(*copy));
        if (!st || !copy) {
            dsd_tg_policy_release(store);
            free(st);
            free(copy);
            return 1;
        }
        if (store) {
            dsd_tg_policy_install(st, store);
            dsd_tg_policy_release(store);
            rc |= expect_true(cases[i].tag, dsd_tg_policy_incomplete(st) == cases[i].incomplete);
            rc |= expect_true(cases[i].tag, dsd_tg_policy_copy_snapshot(copy, st) == 0);
            rc |= expect_true(cases[i].tag, dsd_tg_policy_incomplete(copy) == cases[i].incomplete);
        }

        // A reload refuses what cannot stand for the file, and says why.
        store = NULL;
        DSD_MEMSET(&report, 0xA5, sizeof report);
        const int reload_rc = dsd_tg_policy_load_group_file(path, &store, &report);
        rc |= expect_true(cases[i].tag, reload_rc == ((cases[i].rc == 0 && !cases[i].incomplete) ? 0 : -1));
        rc |= expect_true(cases[i].tag, (reload_rc == 0) == (store != NULL));
        rc |= expect_true(cases[i].tag, report.accepted == cases[i].accepted && report.skipped == cases[i].skipped);
        dsd_tg_policy_release(store);
        free_test_state(st);
        free_test_state(copy);
        if (cases[i].content) {
            (void)remove(path);
        }
    }
    return rc;
}

/* A startup import keeps an incomplete list for decoding but never writes it over the file: the rewrite refuses, and
 * the file keeps its rows. A header-only startup list is an empty list on purpose and saves as usual. */
static int
test_group_startup_incomplete_not_written(void) {
    const char* excel_csv = "id;mode;name\n100;A;ONE\n";
    char path[64];
    int rc = load_report_file(path, sizeof path, excel_csv);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("startup ';' import loads", csvGroupImport(opts, st) == 0);
    rc |= expect_true("startup ';' import is incomplete", dsd_tg_policy_incomplete(st));
    dsd_tg_policy_entry e;
    init_entry(&e, 100, "B", "ONE", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    rc |= expect_true("startup ';' list takes a session row", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("startup ';' list is not written", dsd_tg_policy_write_group_file(opts, st) == 1);
    char l1[64] = {0}, l2[64] = {0}, l3[64] = {0};
    rc |= expect_true("startup ';' file keeps its rows",
                      read_file_lines(path, l1, sizeof l1, l2, sizeof l2, l3, sizeof l3) == 0
                          && strcmp(l1, "id;mode;name\n") == 0 && strcmp(l2, "100;A;ONE\n") == 0);
    // A complete reload replaces the list and ends the mark.
    FILE* fp = dsd_fopen_private(path, "w");
    if (fp) {
        (void)fputs("id,mode,name\n100,A,ONE\n", fp);
        (void)fclose(fp);
    }
    rc |= expect_true("complete reload", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("complete reload ends the mark", !dsd_tg_policy_incomplete(st));
    rc |= expect_true("complete reload list is written", dsd_tg_policy_write_group_file(opts, st) == 0);
    dsd_state_ext_free_all(st);
    DSD_MEMSET(st, 0, sizeof(*st));

    fp = dsd_fopen_private(path, "w");
    if (fp) {
        (void)fputs("id,mode,name\n", fp);
        (void)fclose(fp);
    }
    rc |= expect_true("startup header-only import loads", csvGroupImport(opts, st) == 0);
    rc |= expect_true("startup header-only list is complete", !dsd_tg_policy_incomplete(st));
    rc |= expect_true("startup header-only list takes a row", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("startup header-only list is written", dsd_tg_policy_write_group_file(opts, st) == 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

static int
test_group_file_append_helper(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    const char* path_seed = "dsd-neo-test-tg-policy-XXXXXX";
    char path_template[64];
    int fd = -1;
    char l1[256];
    char l2[256];
    char l3[256];
    if (!opts) {
        return 1;
    }

    /*
     * Each file shape models a user-maintained CSV encountered during append.
     * Missing and empty files need new headers; existing headers decide whether
     * metadata is appended in the short schema or full policy schema.
     */
    init_entry(&e, 100, "D", "Alias", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    e.priority = 7;
    e.preempt = 1;
    e.audio = 1;
    e.record = 0;
    e.stream = 1;

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(path_template);

    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("append to missing file", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "") == 0);
    rc |= expect_true("read missing-created file",
                      read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("missing header", strcmp(l1, "id,mode,name\n") == 0);
    rc |= expect_true("missing row", strstr(l2, "100,D,Alias") == l2);
    (void)remove(path_template);

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("append to empty file", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "ALG:01") == 0);
    rc |= expect_true("read empty-appended file",
                      read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("empty header metadata", strcmp(l1, "id,mode,name,metadata\n") == 0);
    rc |= expect_true("empty row metadata", strstr(l2, ",ALG:01") != NULL);
    (void)remove(path_template);

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,tag\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("append to basic header", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "VEND") == 0);
    rc |= expect_true("read basic file", read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("basic row contains metadata", strstr(l2, ",VEND") != NULL);
    (void)remove(path_template);

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,priority,preempt,audio,record,stream,tags\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("append to policy header",
                      dsd_tg_policy_append_group_file_row(opts, NULL, &e, "hello,\nworld") == 0);
    rc |= expect_true("read policy file", read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    // This header models a tags column, so the metadata goes to the next, unmodelled column, never into tags.
    rc |= expect_true("policy row full schema", strstr(l2, "100,D,Alias,7,true,on,off,on,,hello  world") == l2);
    {
        dsd_state* loaded = (dsd_state*)calloc(1, sizeof(*loaded));
        dsd_tg_policy_entry row;
        rc |= expect_true("reload policy-header append", loaded && csvGroupImportPath(path_template, loaded) == 0);
        rc |= expect_true("policy-header append keeps tags empty",
                          dsd_tg_policy_entry_at(loaded, 0, &row) == 1 && row.tags[0] == '\0');
        free_test_state(loaded);
    }
    (void)remove(path_template);

    // A policy-looking header with odd ordering still writes the full schema.
    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,PRIORITY,wrong_order\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("append with policy-prefix header",
                      dsd_tg_policy_append_group_file_row(opts, NULL, &e, "TAG-UPPER") == 0);
    rc |= expect_true("read policy-prefix file",
                      read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |=
        expect_true("policy-prefix row uses policy schema", strstr(l2, "100,D,Alias,7,true,on,off,on,TAG-UPPER") == l2);
    (void)remove(path_template);

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", path_seed);
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,something_else\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |=
        expect_true("append unknown metadata header", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "META") == 0);
    rc |= expect_true("read unknown metadata file",
                      read_file_lines(path_template, l1, sizeof(l1), l2, sizeof(l2), l3, sizeof(l3)) == 0);
    rc |= expect_true("unknown header unchanged", strcmp(l1, "id,mode,name,something_else\n") == 0);
    rc |= expect_true("unknown row basic format", strstr(l2, "100,D,Alias,META") == l2);
    (void)remove(path_template);

    free(opts);
    return rc;
}

/* Write @p content verbatim to a fresh temporary file named into @p path (a mkstemp template). */
static int
write_temp_group_file(char* path, size_t path_sz, const char* content) {
    DSD_SNPRINTF(path, path_sz, "%s", "dsd-neo-test-tg-append-XXXXXX");
    int fd = dsd_mkstemp(path);
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        (void)remove(path);
        return 1;
    }
    const int failed = DSD_FPRINTF(fp, "%s", content) < 0;
    if (fclose(fp) != 0 || failed) {
        (void)remove(path);
        return 1;
    }
    return 0;
}

/* Append an alias row with metadata to a file of @p content and reload it into @p loaded. */
static int
append_alias_and_reload(const char* tag, const char* content, const char* expected_row, dsd_state* loaded) {
    int rc = 0;
    char path[64];
    char l1[256];
    char l2[256];
    char l3[256];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    if (!opts || write_temp_group_file(path, sizeof(path), content) != 0) {
        free(opts);
        return expect_true(tag, 0);
    }
    init_entry(&e, 100, "D", "Alias", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true(tag, dsd_tg_policy_append_group_file_row(opts, NULL, &e, "VEND") == 0);
    rc |= expect_true(tag, read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), l3, sizeof(l3)) == 0);
    rc |= expect_true(tag, strcmp(l3, expected_row) == 0);
    rc |= expect_true(tag, csvGroupImportPath(path, loaded) == 0);
    (void)remove(path);
    free(opts);
    return rc;
}

/* An appended alias row's metadata never lands in a column the header models as tags (it would reload as the row's
 * category); it goes to the next, unmodelled column instead. */
static int
test_append_metadata_not_tags(void) {
    int rc = 0;
    dsd_tg_policy_entry row;
    dsd_state* loaded = (dsd_state*)calloc(1, sizeof(*loaded));
    if (!loaded) {
        return 1;
    }
    rc |= append_alias_and_reload("append basic tags header", "id,mode,name,tags\n500,A,Existing,FIRE\n",
                                  "100,D,Alias,,VEND\n", loaded);
    rc |= expect_true("basic tags reload count", dsd_tg_policy_entry_count(loaded) == 2);
    rc |= expect_true("basic tags existing row keeps tags",
                      dsd_tg_policy_entry_at(loaded, 0, &row) == 1 && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("basic tags alias row has no tags",
                      dsd_tg_policy_entry_at(loaded, 1, &row) == 1 && row.id_start == 100 && row.tags[0] == '\0');

    dsd_state_ext_free_all(loaded);
    rc |=
        append_alias_and_reload("append extended header",
                                "id,mode,name,priority,preempt,audio,record,stream,tags\n500,A,Existing,0,false,on,on,"
                                "on,FIRE\n",
                                "100,D,Alias,0,false,on,on,on,,VEND\n", loaded);
    rc |= expect_true("extended reload count", dsd_tg_policy_entry_count(loaded) == 2);
    rc |= expect_true("extended existing row keeps tags",
                      dsd_tg_policy_entry_at(loaded, 0, &row) == 1 && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("extended alias row has no tags",
                      dsd_tg_policy_entry_at(loaded, 1, &row) == 1 && row.id_start == 100 && row.tags[0] == '\0');

    free_test_state(loaded);
    return rc;
}

/* The importer accepts a final line without a newline; an append must start its row on a line of its own. */
static int
test_append_after_unterminated_line(void) {
    int rc = 0;
    char path[64];
    char l1[256];
    char l2[256];
    char l3[256];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* loaded = (dsd_state*)calloc(1, sizeof(*loaded));
    dsd_tg_policy_lookup lookup;
    dsd_tg_policy_entry e;
    if (!opts || !loaded || write_temp_group_file(path, sizeof(path), "id,mode,name\n1201,A,X") != 0) {
        free(opts);
        free_test_state(loaded);
        return 1;
    }
    init_entry(&e, 100, "D", "Alias", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("append after unterminated row", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "") == 0);
    rc |= expect_true("read unterminated append",
                      read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), l3, sizeof(l3)) == 0);
    rc |= expect_true("unterminated row now ends its line", strcmp(l2, "1201,A,X\n") == 0);
    rc |= expect_true("appended row on its own line", strcmp(l3, "100,D,Alias\n") == 0);
    rc |= expect_true("reload unterminated append", csvGroupImportPath(path, loaded) == 0);
    rc |= expect_true("both rows reload", dsd_tg_policy_entry_count(loaded) == 2);
    rc |= expect_true("existing row reloads", dsd_tg_policy_lookup_id(loaded, 1201, &lookup) == 0
                                                  && lookup.match == DSD_TG_POLICY_MATCH_EXACT
                                                  && strcmp(lookup.entry.name, "X") == 0);
    rc |= expect_true("appended row reloads", dsd_tg_policy_lookup_id(loaded, 100, &lookup) == 0
                                                  && lookup.match == DSD_TG_POLICY_MATCH_EXACT
                                                  && strcmp(lookup.entry.name, "Alias") == 0);
    (void)remove(path);

    // A header-only file without a newline keeps its header line too.
    dsd_state_ext_free_all(loaded);
    if (write_temp_group_file(path, sizeof(path), "id,mode,name") != 0) {
        free(opts);
        free_test_state(loaded);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("append after unterminated header", dsd_tg_policy_append_group_file_row(opts, NULL, &e, "") == 0);
    rc |= expect_true("read unterminated header append",
                      read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("unterminated header kept", strcmp(l1, "id,mode,name\n") == 0);
    rc |= expect_true("row after unterminated header", strcmp(l2, "100,D,Alias\n") == 0);
    rc |= expect_true("reload after unterminated header",
                      csvGroupImportPath(path, loaded) == 0 && dsd_tg_policy_entry_count(loaded) == 1);
    (void)remove(path);

    free(opts);
    free_test_state(loaded);
    return rc;
}

static void
init_route(dsd_tg_policy_call_route* r, uint32_t target, uint32_t source, long freq_hz, int channel, int slot,
           int needs_retune) {
    DSD_MEMSET(r, 0, sizeof(*r));
    r->target_id = target;
    r->source_id = source;
    r->freq_hz = freq_hz;
    r->channel = channel;
    r->slot = slot;
    r->requires_tuner_retune = needs_retune;
}

static void
init_decision(dsd_tg_policy_decision* d, uint32_t target, uint32_t source, int priority, int preempt,
              int tune_allowed) {
    DSD_MEMSET(d, 0, sizeof(*d));
    d->target_id = target;
    d->source_id = source;
    d->priority = priority;
    d->preempt_requested = preempt;
    d->tune_allowed = tune_allowed;
}

static int
test_live_active_priority(void) {
    int rc = 0;
    dsd_state* st = calloc(1, sizeof(*st));
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    if (!st) {
        return 1;
    }
    opts.trunk_tune_group_calls = 1;
    dsd_tg_policy_entry row;
    init_entry(&row, 100, "A", "Active", DSD_TG_POLICY_SOURCE_IMPORTED);
    row.priority = 25;
    rc |= expect_true("seed active priority", dsd_tg_policy_append_exact(st, &row) == 0);
    dsd_tg_policy_call_route active, candidate;
    init_route(&active, 100, 1, 851000000L, 1, 0, 0);
    init_route(&candidate, 200, 2, 851000000L, 1, 0, 0);
    dsd_tg_policy_decision decision, competing;
    dsd_tg_policy_evaluate_group_call(&opts, st, 100, 1, 0, 0, &decision);
    init_decision(&competing, 200, 2, 75, 1, 1);
    rc |= expect_true("note real active decision", dsd_tg_policy_note_active_call(st, &active, &decision, 10.0) == 0);
    rc |= expect_true("initial active priority allows competing grant",
                      dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 12.0));
    row.priority = 100;
    rc |= expect_true("raise live priority",
                      dsd_tg_policy_set_fields(st, 100, 100, &row, DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    rc |= expect_true("raised active priority blocks competing grant without refresh",
                      !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 12.0));
    row.priority = 0;
    rc |= expect_true("lower live priority",
                      dsd_tg_policy_set_fields(st, 100, 100, &row, DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    competing.priority = 10;
    rc |= expect_true("lowered active priority permits competing grant without refresh",
                      dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 12.0));
    rc |= expect_true("priority edit preserves minimum dwell",
                      !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 10.1));
    free_test_state(st);
    return rc;
}

/* The held call a candidate on the same target, channel and slot is is the same call only in the same class: a
   talkgroup and a unit may share a number, so a group candidate named like a held private call is another call, which
   displaces it by priority once the dwell has run; a candidate of the held call's own class is that call, never a
   preemption of it. Each way round, on a single slot and across a retune. */
static int
test_preemption_same_call_by_class(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "500", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    for (int held_private = 0; held_private < 2; held_private++) {
        for (int slot = -1; slot <= 0; slot++) {
            rc |= expect_true("clear before class case", dsd_tg_policy_clear_active_call(st, -1) == 0);
            dsd_tg_policy_call_route held;
            dsd_tg_policy_decision held_dec;
            init_route(&held, 1401, 7, 936012500L, 16, slot, 0);
            init_decision(&held_dec, 1401, 7, 0, 0, 1);
            held_dec.private_call = held_private;
            rc |= expect_true("note held call", dsd_tg_policy_note_active_call(st, &held, &held_dec, 0.0) == 0);

            dsd_tg_policy_call_route cand;
            dsd_tg_policy_decision cand_dec;
            init_route(&cand, 1401, 7, 936012500L, 16, slot, slot == -1 ? 1 : 0);
            init_decision(&cand_dec, 1401, 7, 100, 1, 1);
            cand_dec.private_call = !held_private;
            rc |= expect_true("same number, other class: another call that displaces the held one",
                              dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.0) == 1);
            cand_dec.private_call = held_private;
            rc |= expect_true("same number, same class: the held call itself, never a preemption",
                              dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.0) == 0);
        }
    }
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    free(opts);
    return rc;
}

/* A held call and a candidate are on the same channel when both name the same channel, or, when either names none (an
   unresolved Tier III absolute grant), on the same carrier: two calls of the same target with no channel on different
   carriers are different calls, so an otherwise eligible private-call preemption proceeds; on one carrier, or on one
   named channel whatever carrier each reports, they are the same call. */
static int
test_route_equality_zero_channels_use_freq(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "500", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */

    static const struct {
        int held_channel;
        int cand_channel;
        long cand_freq;
        int preempts;
        const char* tag;
    } cases[] = {
        {0, 0, 852000000L, 1, "no channel, another carrier: another call"},
        {0, 0, 851000000L, 0, "no channel, the same carrier: the held call"},
        {16, 0, 852000000L, 1, "one side without a channel, another carrier: another call"},
        {0, 16, 851000000L, 0, "one side without a channel, the same carrier: the held call"},
        {16, 16, 852000000L, 0, "the same named channel: the held call"},
        {16, 17, 851000000L, 1, "another named channel: another call"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int retune = 0; retune < 2; retune++) {
            rc |= expect_true("clear before route case", dsd_tg_policy_clear_active_call(st, -1) == 0);
            dsd_tg_policy_call_route held;
            dsd_tg_policy_decision held_dec;
            init_route(&held, 5001, 7, 851000000L, cases[i].held_channel, 0, 0);
            init_decision(&held_dec, 5001, 7, 0, 0, 1);
            held_dec.private_call = 1;
            rc |= expect_true("note held private call", dsd_tg_policy_note_active_call(st, &held, &held_dec, 0.0) == 0);
            dsd_tg_policy_call_route cand;
            dsd_tg_policy_decision cand_dec;
            init_route(&cand, 5001, 7, cases[i].cand_freq, cases[i].cand_channel, 0, retune);
            init_decision(&cand_dec, 5001, 7, 100, 1, 1);
            cand_dec.private_call = 1;
            rc |= expect_true(cases[i].tag,
                              dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.0) == cases[i].preempts);
        }
    }
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    free(opts);
    return rc;
}

static int
test_preemption_helpers(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    dsd_tg_policy_call_route active0;
    dsd_tg_policy_call_route active1;
    dsd_tg_policy_call_route cand;
    dsd_tg_policy_decision active_dec;
    dsd_tg_policy_decision cand_dec;
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }

    /*
     * Preemption depends on active-route state, candidate policy, dwell time,
     * and cooldowns. This test walks those inputs in sequence so a failure points
     * to the exact condition that changed.
     */
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "500", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    opts->trunk_use_allow_list = 1;

    init_route(&active0, 100, 1, 851000000L, 10, 0, 0);
    init_decision(&active_dec, 100, 1, 10, 0, 1);
    rc |= expect_true("note active slot0", dsd_tg_policy_note_active_call(st, &active0, &active_dec, 0.0) == 0);

    init_route(&cand, 200, 2, 851000000L, 10, 0, 0);
    init_decision(&cand_dec, 200, 2, 20, 1, 1);
    rc |= expect_true("higher prio preempts after dwell",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 1.2) == 1);

    cand_dec.preempt_requested = 0;
    rc |= expect_true("preempt flag required", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 1.2) == 0);
    cand_dec.preempt_requested = 1;
    cand_dec.priority = 10;
    rc |= expect_true("equal prio no preempt", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 1.2) == 0);
    cand_dec.priority = 20;
    cand_dec.tune_allowed = 0;
    rc |= expect_true("tune blocked no preempt", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 1.2) == 0);
    cand_dec.tune_allowed = 1;

    rc |= expect_true("same tg/channel/slot refresh no preempt",
                      dsd_tg_policy_should_preempt(opts, st, &active0, &cand_dec, 1.2) == 0);

    rc |= expect_true("accept preempt note candidate", dsd_tg_policy_note_active_call(st, &cand, &cand_dec, 1.2) == 0);
    init_route(&cand, 300, 3, 851000000L, 10, 0, 0);
    init_decision(&cand_dec, 300, 3, 30, 1, 1);
    rc |= expect_true("global cooldown blocks repeat",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 1.6) == 0);
    rc |=
        expect_true("post-cooldown allows repeat", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.4) == 1);

    rc |= expect_true("clear all active", dsd_tg_policy_clear_active_call(st, -1) == 0);
    init_route(&active0, 400, 4, 852000000L, 20, 0, 0);
    init_decision(&active_dec, 400, 4, 15, 0, 1);
    rc |= expect_true("note tdma slot0", dsd_tg_policy_note_active_call(st, &active0, &active_dec, 0.0) == 0);
    init_route(&cand, 401, 5, 852000000L, 20, 1, 0);
    init_decision(&cand_dec, 401, 5, 25, 1, 1);
    rc |= expect_true("opposite idle tdma slot no displacement",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.0) == 0);

    init_route(&active1, 402, 6, 852000000L, 20, 1, 0);
    init_decision(&active_dec, 402, 6, 35, 0, 1);
    rc |= expect_true("note tdma slot1", dsd_tg_policy_note_active_call(st, &active1, &active_dec, 0.0) == 0);
    init_route(&cand, 403, 7, 853000000L, 21, 0, 1);
    init_decision(&cand_dec, 403, 7, 30, 1, 1);
    rc |= expect_true("retune compares all displaced calls",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 2.0) == 0);
    cand_dec.priority = 40;
    rc |= expect_true("retune preempts when higher than all displaced",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 3.0) == 1);

    init_route(&cand, 0, 8, 0, 0, 0, 0);
    init_decision(&cand_dec, 0, 8, 50, 1, 1);
    rc |= expect_true("incomplete route rejected", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 3.0) == 0);

    rc |= expect_true("clear active before hold-preempt cases", dsd_tg_policy_clear_active_call(st, -1) == 0);
    init_route(&active0, 5000, 9, 854000000L, 30, 0, 0);
    init_decision(&active_dec, 5000, 9, 10, 0, 1);
    rc |= expect_true("note active for hold-preempt cases",
                      dsd_tg_policy_note_active_call(st, &active0, &active_dec, 10.0) == 0);

    // Hold overrides can only preempt when they also make the candidate tunable.
    init_entry(&e, 5001, "B", "HOLD-CAND", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.priority = 90;
    e.preempt = 1;
    rc |= expect_true("seed hold candidate row", dsd_tg_policy_append_exact(st, &e) == 0);
    init_route(&cand, 5001, 10, 854000000L, 30, 0, 0);

    st->tg_hold = 5999;
    rc |= expect_true("hold mismatch blocks tune",
                      dsd_tg_policy_evaluate_group_call(opts, st, 5001, 10, 0, 0, &cand_dec) == 0
                          && cand_dec.tune_allowed == 0 && (cand_dec.block_reasons & DSD_TG_POLICY_BLOCK_HOLD) != 0);
    rc |= expect_true("hold mismatch blocks preempt",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 11.5) == 0);

    st->tg_hold = 5001;
    rc |= expect_true("matching hold keeps mode block",
                      dsd_tg_policy_evaluate_group_call(opts, st, 5001, 10, 0, 0, &cand_dec) == 0
                          && cand_dec.tune_allowed == 0 && (cand_dec.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0);
    rc |= expect_true("matching hold blocks preempt",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 11.5) == 0);
    st->tg_hold = 0;

    init_entry(&e, 5002, "A", "ENC-CAND", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.priority = 95;
    e.preempt = 1;
    rc |= expect_true("seed encrypted candidate row", dsd_tg_policy_append_exact(st, &e) == 0);
    init_route(&cand, 5002, 11, 854000000L, 30, 0, 0);
    opts->trunk_tune_enc_calls = 0;
    rc |= expect_true("encrypted candidate tune blocked",
                      dsd_tg_policy_evaluate_group_call(opts, st, 5002, 11, 1, 0, &cand_dec) == 0
                          && cand_dec.tune_allowed == 0
                          && (cand_dec.block_reasons & DSD_TG_POLICY_BLOCK_ENCRYPTED_DISABLED) != 0);
    rc |= expect_true("encrypted candidate blocked preempt",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 12.0) == 0);
    opts->trunk_tune_enc_calls = 1;

    rc |= expect_true("clear slot0", dsd_tg_policy_clear_active_call(st, 0) == 0);
    rc |= expect_true("clear slot1", dsd_tg_policy_clear_active_call(st, 1) == 0);
    rc |= expect_true("reject invalid slot clear", dsd_tg_policy_clear_active_call(st, 2) == 1);

    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    free(opts);
    return rc;
}

static int
write_policy_file(const char* path, const char* rows) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return 1;
    }
    DSD_FPRINTF(fp, "id,mode,name,priority,preempt,audio,record,stream,tags\n%s", rows);
    fclose(fp);
    return 0;
}

/* The held call is what a protocol describes right before asking, the cooldown is what an accepted takeover commits,
 * and a list reload or clear keeps both. */
/* A learned radio alias names a radio: it never decides a talkgroup's mode, priority, preemption or allow-list
 * membership, while private calls (radio IDs) and labels still see it, behind any talkgroup row. */
static int
test_alias_rows_never_decide_talkgroup_policy(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    dsd_tg_policy_entry e;
    dsd_tg_policy_decision d;
    char mode[8];
    char name[50];
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;

    DSD_MEMSET(&e, 0, sizeof(e));
    e.id_start = 1000;
    e.id_end = 1999;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    DSD_SNPRINTF(e.mode, sizeof(e.mode), "%s", "A");
    DSD_SNPRINTF(e.name, sizeof(e.name), "%s", "Fire");
    e.priority = 100;
    e.preempt = 1;
    e.audio = e.record = e.stream = 1;
    e.source = DSD_TG_POLICY_SOURCE_IMPORTED;
    rc |= expect_true("seed priority range", dsd_tg_policy_add_range_entry(st, &e) == 0);
    init_entry(&e, 1500, "D", "Radio 1500", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias inside range", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("evaluate shadowed tg", dsd_tg_policy_evaluate_group_call(&opts, st, 1500, 7, 0, 0, &d) == 0);
    rc |= expect_true("range priority beats alias", d.priority == 100 && d.preempt_requested == 1);
    rc |= expect_true("range row matched", d.match == DSD_TG_POLICY_MATCH_RANGE && strcmp(d.name, "Fire") == 0);

    init_entry(&e, 1600, "DE", "Encrypted radio", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("seed DE alias", dsd_tg_policy_append_exact(st, &e) == 0);
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 1600, 7, 0, 0, &d);
    rc |= expect_true("DE alias does not block tg", d.tune_allowed == 1 && d.priority == 100);
    (void)dsd_tg_policy_evaluate_private_call(&opts, st, 1600, 9, 0, 0, &d);
    rc |= expect_true("private call still sees the radio's alias", d.tune_allowed == 0);

    init_entry(&e, 3000, "D", "Radio 3000", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("seed persisted alias", dsd_tg_policy_append_exact(st, &e) == 0);
    opts.trunk_use_allow_list = 1;
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 3000, 7, 0, 0, &d);
    rc |= expect_true("alias does not list a tg",
                      d.tune_allowed == 0 && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST));
    (void)dsd_tg_policy_evaluate_private_call(&opts, st, 3000, 9, 0, 0, &d);
    rc |= expect_true("alias lists its radio", d.tune_allowed == 1);
    opts.trunk_use_allow_list = 0;

    init_entry(&e, 3000, "A", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("seed tg row after alias", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("label prefers tg row",
                      dsd_tg_policy_lookup_label(st, 3000, mode, sizeof(mode), name, sizeof(name)) == 1
                          && strcmp(name, "Dispatch") == 0);

    free_test_state(st);
    return rc;
}

/* Edits by bounds address the talkgroup row; an ID held only by a learned alias is taken over, never duplicated. */
static int
test_edits_prefer_talkgroup_rows(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_entry values;
    dsd_tg_policy_lookup lookup;
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st) {
        return 1;
    }
    init_entry(&e, 500, "D", "Radio", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    DSD_MEMSET(&values, 0, sizeof(values));
    values.priority = 100;
    values.preempt = 1;
    rc |= expect_true(
        "priority edit on alias collision",
        dsd_tg_policy_set_fields(st, 500, 500, &values, DSD_TG_POLICY_FIELD_PRIORITY | DSD_TG_POLICY_FIELD_PREEMPT)
            == 0);
    rc |= expect_true("taken over in place", dsd_tg_policy_entry_count(st) == 1);
    rc |= expect_true("listening toggle", dsd_tg_policy_set_mode(st, 500, 500, "B") == 0);
    rc |= expect_true("lockout keeps one row", dsd_tg_policy_entry_count(st) == 1);
    dsd_tg_policy_lookup_id(st, 500, &lookup);
    rc |= expect_true("priority survives toggle",
                      lookup.entry.priority == 100 && lookup.entry.preempt == 1 && strcmp(lookup.entry.mode, "B") == 0);
    init_entry(&e, 500, "D", "Radio renamed", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("tg row keeps a later alias out", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_KEPT);

    /* An alias ahead of a talkgroup row (an older file) never captures the edit. */
    init_entry(&e, 600, "D", "Radio 600", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("seed alias first", dsd_tg_policy_append_exact(st, &e) == 0);
    init_entry(&e, 600, "A", "Ops", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.priority = 80;
    rc |= expect_true("seed tg row second", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("toggle the tg row", dsd_tg_policy_set_mode(st, 600, 600, "B") == 0);
    rc |= expect_true("alias untouched", dsd_tg_policy_entry_at(st, 1, &e) && strcmp(e.mode, "D") == 0);
    rc |= expect_true("tg row toggled",
                      dsd_tg_policy_entry_at(st, 2, &e) && strcmp(e.mode, "B") == 0 && e.priority == 80);

    /* A heard-only selection over an alias-only ID takes it over. */
    init_entry(&e, 700, "D", "Radio 700", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias 700", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    const size_t before = dsd_tg_policy_entry_count(st);
    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_selection sel = {-1, 700, 700, DSD_TG_POLICY_ROW_EXACT, ""};
    rc |= expect_true("heard selection over alias",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &sel, 1, 0) == 0);
    dsd_tg_policy_lookup_id(st, 700, &lookup);
    rc |= expect_true("heard selection took the alias over",
                      dsd_tg_policy_entry_count(st) == before && strcmp(lookup.entry.mode, "B") == 0
                          && lookup.entry.source == DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    free_test_state(st);
    return rc;
}

/* What makes a captured edit stale: a change to the rows it addresses, not learned aliases or session avoids. */
static int
test_edit_version_tolerance(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_state* lazy = (dsd_state*)calloc(1, sizeof(*lazy));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    uint64_t context = 0;
    unsigned int generation = 0;
    char path_template[64];
    int fd = -1;
    if (!st || !lazy || !opts) {
        free_test_state(st);
        free_test_state(lazy);
        free(opts);
        return 1;
    }
    init_entry(&e, 100, "A", "Fire", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("seed row", dsd_tg_policy_append_exact(st, &e) == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    init_entry(&e, 777001, "D", "Radio", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("alias learned after capture", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("session avoid after capture", dsd_tg_policy_session_avoid_add(st, 4242) == 0);
    rc |= expect_true("capture still valid", dsd_tg_policy_edit_version_valid(st, context, generation) == 1);
    rc |= expect_true("other context stale", dsd_tg_policy_edit_version_valid(st, context + 1u, generation) == 0);
    {
        uint64_t now_context = 0;
        unsigned int now_generation = 0;
        dsd_tg_policy_table_version(st, &now_context, &now_generation);
        rc |= expect_true("future generation stale",
                          dsd_tg_policy_edit_version_valid(st, context, now_generation + 1u) == 0);
    }
    rc |= expect_true("talkgroup edit", dsd_tg_policy_set_mode(st, 100, 100, "B") == 0);
    rc |= expect_true("capture stale after edit", dsd_tg_policy_edit_version_valid(st, context, generation) == 0);

    dsd_tg_policy_table_version(st, &context, &generation);
    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", "dsd-neo-test-tg-edit-XXXXXX");
    fd = dsd_mkstemp(path_template);
    if (fd >= 0) {
        (void)dsd_close(fd);
        rc |= expect_true("write list", write_policy_file(path_template, "100,A,Fire,0,false,on,on,on,\n") == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
        rc |= expect_true("reload", dsd_tg_policy_reload_group_file(opts, st) == 0);
        rc |= expect_true("capture stale after reload", dsd_tg_policy_edit_version_valid(st, context, generation) == 0);
        (void)remove(path_template);
    } else {
        rc = 1;
    }

    /* Nothing loaded at capture time: decoder writes that create the context in place keep (0, 0) valid. */
    rc |= expect_true("empty capture valid", dsd_tg_policy_edit_version_valid(lazy, 0, 0) == 1);
    {
        dsd_tg_policy_call_route r;
        dsd_tg_policy_decision d;
        DSD_MEMSET(&r, 0, sizeof(r));
        DSD_MEMSET(&d, 0, sizeof(d));
        r.target_id = 9;
        r.channel = 1;
        r.slot = -1;
        d.tune_allowed = 1;
        rc |= expect_true("ledger write creates context", dsd_tg_policy_note_active_call(lazy, &r, &d, 1.0) == 0);
    }
    init_entry(&e, 777002, "D", "Radio", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    (void)dsd_tg_policy_learn_exact(lazy, &e);
    rc |= expect_true("empty capture valid over lazy context", dsd_tg_policy_edit_version_valid(lazy, 0, 0) == 1);
    rc |= expect_true("lazy context talkgroup edit", dsd_tg_policy_set_mode(lazy, 55, 55, "B") == 0);
    rc |= expect_true("empty capture stale after edit", dsd_tg_policy_edit_version_valid(lazy, 0, 0) == 0);

    free_test_state(st);
    free_test_state(lazy);
    free(opts);
    return rc;
}

static int
test_followed_call_bookkeeping(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_call_route held;
    dsd_tg_policy_call_route cand;
    dsd_tg_policy_decision held_dec;
    dsd_tg_policy_decision cand_dec;
    char path_template[64];
    int fd = -1;
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "750", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */

    init_route(&held, 100, 1, 851000000L, 10, -1, 0);
    init_decision(&held_dec, 100, 1, 50, 1, 1);
    init_route(&cand, 200, 2, 852000000L, 20, -1, 1);
    init_decision(&cand_dec, 200, 2, 60, 1, 1);

    /* Describing a held call that itself has preempt is not a takeover: no cooldown, and dwell runs from the start the
     * protocol gives, not from now. */
    rc |= expect_true("describe held call", dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 0.0, 5.0) == 0);
    rc |= expect_true("described call outranked after its dwell",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 5.0) == 1);
    /* The protocol's follow time is authoritative even for a matching record: the call left the slot and came back
     * (A, B, A) without the ledger seeing B, so its dwell restarts. */
    rc |= expect_true("describe a call that came back",
                      dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 4.9, 5.0) == 0);
    rc |= expect_true("its dwell runs from its new follow time",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 5.0) == 0);
    rc |= expect_true("describe the continuing call",
                      dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 0.0, 5.0) == 0);
    rc |= expect_true("continuing call keeps its dwell", dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 5.0));
    held_dec.priority = 70;
    rc |= expect_true("describe refreshes priority",
                      dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 0.0, 5.0) == 0);
    rc |= expect_true("refreshed priority outranks candidate",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 5.0) == 0);
    held_dec.priority = 50;
    (void)dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 0.0, 5.0);

    /* A private call on the same number is another call: describing it installs its own start. */
    held_dec.private_call = 1;
    rc |= expect_true("describe private call on the group's number",
                      dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 4.95, 5.0) == 0);
    rc |= expect_true("class change restarts the dwell",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 5.0) == 0);
    held_dec.private_call = 0;

    /* Noting into an empty ledger stamps nothing either: there was no call to take over. */
    rc |= expect_true("clear ledger", dsd_tg_policy_clear_active_call(st, -1) == 0);
    rc |= expect_true("note into empty ledger", dsd_tg_policy_note_active_call(st, &held, &held_dec, 10.0) == 0);
    rc |= expect_true("note into empty ledger stamps no cooldown",
                      dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, 10.8) == 1);

    /* An accepted takeover commits the cooldown even though the release already cleared the displaced record. */
    rc |= expect_true("release clears ledger", dsd_tg_policy_clear_active_call(st, -1) == 0);
    rc |= expect_true("note preempting call", dsd_tg_policy_note_active_call(st, &cand, &cand_dec, 11.0) == 0);
    rc |= expect_true("commit takeover", dsd_tg_policy_commit_preemption(st, 11.0) == 0);
    {
        dsd_tg_policy_call_route third;
        dsd_tg_policy_decision third_dec;
        init_route(&third, 300, 3, 853000000L, 30, -1, 1);
        init_decision(&third_dec, 300, 3, 90, 1, 1);
        rc |= expect_true("committed cooldown refuses next takeover",
                          dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 11.8) == 0);
        rc |= expect_true("cooldown expires", dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 12.1) == 1);

        /* A list reload keeps the held call and the committed cooldown, with priorities from the new rows. */
        DSD_SNPRINTF(path_template, sizeof(path_template), "%s", "dsd-neo-test-tg-follow-XXXXXX");
        fd = dsd_mkstemp(path_template);
        if (fd < 0) {
            free_test_state(st);
            free(opts);
            return 1;
        }
        (void)dsd_close(fd);
        rc |=
            expect_true("write reload file", write_policy_file(path_template, "200,A,HELD,95,false,on,on,on,\n") == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
        rc |= expect_true("commit takeover before reload", dsd_tg_policy_commit_preemption(st, 20.0) == 0);
        rc |= expect_true("reload", dsd_tg_policy_reload_group_file(opts, st) == 0);
        third_dec.priority = 100;
        rc |=
            expect_true("reload keeps cooldown", dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 20.5) == 0);
        third_dec.priority = 90;
        rc |= expect_true("reload keeps held call with new priority",
                          dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 21.5) == 0);
        third_dec.priority = 100;
        rc |=
            expect_true("reload held call outranked", dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 21.5));
        rc |= expect_true("clear list", dsd_tg_policy_clear(st) == 0);
        rc |= expect_true("clear keeps held call", dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 21.5));
        third_dec.priority = 0;
        third_dec.preempt_requested = 1;
        rc |= expect_true("clear refreshed held priority to zero",
                          dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, 21.5) == 0);
        (void)remove(path_template);
    }

    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "0", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "0", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    free(opts);
    return rc;
}

/* Issue #1037 D8 (B15): the preemption dwell and cooldown refuse a non-finite or trailing-text value and use their
   defaults (750 ms, 1000 ms), as "junk" always did; fractional and scientific values still read. Before, an infinite
   dwell blocked every preemption, a NaN cooldown never held, and "10junk" read as 10 ms. Each row is an otherwise
   eligible displacement: a held call followed from 0 s, a preempting candidate of higher priority. */
static int
test_preempt_env_refuses_non_finite(void) {
    static const struct {
        const char* dwell;
        const char* cooldown;
        double now_s;
        int want;
    } dwell_cases[] = {
        {"inf", "0", 1.0, 1}, /* 750 ms have passed */
        {"inf", "0", 0.5, 0}, /* 750 ms have not */
        {"nan", "0", 0.5, 0},   {"10junk", "0", 0.5, 0},
        {"-1", "0", 0.5, 0},    {"2.5e3", "0", 1.0, 0}, /* 2.5 s, as written */
        {"2.5e3", "0", 3.0, 1}, {"1.5", "0", 0.5, 1},   /* 1.5 ms */
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof dwell_cases / sizeof dwell_cases[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        if (!st || !opts) {
            free_test_state(st);
            free(opts);
            return 1;
        }
        (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", dwell_cases[i].dwell, 1);
        (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", dwell_cases[i].cooldown, 1);
        dsd_neo_config_init(); /* the policy reads both from the runtime config */
        dsd_tg_policy_call_route held;
        dsd_tg_policy_call_route cand;
        dsd_tg_policy_decision held_dec;
        dsd_tg_policy_decision cand_dec;
        init_route(&held, 100, 1, 851000000L, 10, -1, 0);
        init_decision(&held_dec, 100, 1, 50, 1, 1);
        init_route(&cand, 200, 2, 852000000L, 20, -1, 1);
        init_decision(&cand_dec, 200, 2, 60, 1, 1);
        (void)dsd_tg_policy_describe_followed_call(st, &held, &held_dec, 0.0, dwell_cases[i].now_s);
        const int got = dsd_tg_policy_should_preempt(opts, st, &cand, &cand_dec, dwell_cases[i].now_s);
        if (got != dwell_cases[i].want) {
            DSD_FPRINTF(stderr, "FAIL: dwell %s at %.1f s: preempt %d, want %d\n", dwell_cases[i].dwell,
                        dwell_cases[i].now_s, got, dwell_cases[i].want);
            rc = 1;
        }
        free_test_state(st);
        free(opts);
    }

    /* The cooldown after a committed takeover at 11 s: a refused value means the 1000 ms default. */
    static const struct {
        const char* cooldown;
        double now_s;
        int want;
    } cooldown_cases[] = {
        {"nan", 11.8, 0}, {"nan", 12.1, 1}, {"inf", 12.1, 1}, {"5junk", 11.8, 0}, {"1e2", 11.2, 1}, {"1e2", 11.05, 0},
    };

    for (size_t i = 0; i < sizeof cooldown_cases / sizeof cooldown_cases[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        if (!st || !opts) {
            free_test_state(st);
            free(opts);
            return 1;
        }
        (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "0", 1);
        (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", cooldown_cases[i].cooldown, 1);
        dsd_neo_config_init(); /* the policy reads both from the runtime config */
        dsd_tg_policy_call_route cand;
        dsd_tg_policy_call_route third;
        dsd_tg_policy_decision cand_dec;
        dsd_tg_policy_decision third_dec;
        init_route(&cand, 200, 2, 852000000L, 20, -1, 1);
        init_decision(&cand_dec, 200, 2, 60, 1, 1);
        init_route(&third, 300, 3, 853000000L, 30, -1, 1);
        init_decision(&third_dec, 300, 3, 90, 1, 1);
        (void)dsd_tg_policy_note_active_call(st, &cand, &cand_dec, 11.0);
        (void)dsd_tg_policy_commit_preemption(st, 11.0);
        const int got = dsd_tg_policy_should_preempt(opts, st, &third, &third_dec, cooldown_cases[i].now_s);
        if (got != cooldown_cases[i].want) {
            DSD_FPRINTF(stderr, "FAIL: cooldown %s at %.2f s: preempt %d, want %d\n", cooldown_cases[i].cooldown,
                        cooldown_cases[i].now_s, got, cooldown_cases[i].want);
            rc = 1;
        }
        free_test_state(st);
        free(opts);
    }
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    return rc;
}

static int
test_reload_group_file(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_tg_policy_entry e;
    dsd_tg_policy_lookup lookup;
    unsigned int generation_before = 0;
    unsigned int generation_after = 0;
    char path_template[64];
    int fd = -1;
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }

    init_entry(&e, 999, "A", "OLD", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("seed old row", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("seed generation records mutation", policy_generation(st) == 1u);

    DSD_SNPRINTF(path_template, sizeof(path_template), "%s", "dsd-neo-test-tg-reload-XXXXXX");
    fd = dsd_mkstemp(path_template);
    if (fd < 0) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free_test_state(st);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name,priority,preempt,audio,record,stream,tags\n");
        DSD_FPRINTF(fp, "100,A,ONE,5,true,on,on,on,\n");
        DSD_FPRINTF(fp, "200,B,TWO,1,false,off,off,off,\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    rc |= expect_true("seed temporary avoid before reload", dsd_tg_policy_session_avoid_add(st, 100) == 0);
    generation_before = policy_generation(st);
    rc |= expect_true("seed call skip before reload",
                      dsd_tg_policy_call_skip_arm(st, 100, 1, 0, dsd_decode_now_mono_s()) == 0);
    rc |= expect_true("reload success", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("reload clears skips", dsd_tg_policy_call_skip_count(st, dsd_decode_now_mono_s()) == 0);
    rc |= expect_true("reload clears temporary avoids", !dsd_tg_policy_session_avoid_contains(st, 100));
    rc |= expect_true("reload replaced policy rows", policy_count(st) == 2u);
    generation_after = policy_generation(st);
    rc |= expect_true("reload success increments generation", generation_after == generation_before + 1u);
    rc |= expect_true("lookup row 100", dsd_tg_policy_lookup_id(st, 100, &lookup) == 0);
    rc |= expect_true("lookup row 100 exact", lookup.match == DSD_TG_POLICY_MATCH_EXACT);
    rc |= expect_true("lookup row 100 fields", strcmp(lookup.entry.name, "ONE") == 0 && lookup.entry.priority == 5);
    rc |= expect_true("lookup row 200", dsd_tg_policy_lookup_id(st, 200, &lookup) == 0);
    rc |= expect_true("lookup row 200 blocked mode", strcmp(lookup.entry.mode, "B") == 0);

    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", "/tmp/dsd-neo-missing-group-file-nope.csv");
    rc |= expect_true("seed temporary avoid before failed reload", dsd_tg_policy_session_avoid_add(st, 100) == 0);
    generation_before = policy_generation(st);
    rc |= expect_true("reload missing file fails", dsd_tg_policy_reload_group_file(opts, st) != 0);
    rc |= expect_true("failed reload keeps temporary avoids", dsd_tg_policy_session_avoid_contains(st, 100));
    rc |= expect_true("failed reload keeps current rows", policy_count(st) == 2u);
    rc |= expect_true("failed reload keeps policy", dsd_tg_policy_lookup_id(st, 100, &lookup) == 0);
    rc |= expect_true("failed reload preserved entry", strcmp(lookup.entry.name, "ONE") == 0);
    rc |= expect_true("failed reload keeps generation", policy_generation(st) == generation_before);

    {
        FILE* fp = dsd_fopen_private(path_template, "w");
        if (!fp) {
            (void)remove(path_template);
            free_test_state(st);
            free(opts);
            return 1;
        }
        DSD_FPRINTF(fp, "id,mode,name\n");
        DSD_FPRINTF(fp, "300,A,THREE\n");
        fclose(fp);
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path_template);
    generation_before = policy_generation(st);
    rc |= expect_true("second reload success", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("second reload replaced policy rows", policy_count(st) == 1u);
    rc |= expect_true("second reload increments generation", policy_generation(st) == generation_before + 1u);
    rc |= expect_true("second reload row applied", dsd_tg_policy_lookup_id(st, 300, &lookup) == 0);
    rc |= expect_true("second reload row exact", lookup.match == DSD_TG_POLICY_MATCH_EXACT);
    rc |= expect_true("second reload row name", strcmp(lookup.entry.name, "THREE") == 0);

    (void)remove(path_template);
    free_test_state(st);
    free(opts);
    return rc;
}

static int
expect_zeroed_entry(const char* tag, const dsd_tg_policy_entry* entry) {
    int rc = expect_true(tag, entry->id_start == 0);
    rc |= expect_true(tag, entry->id_end == 0);
    rc |= expect_true(tag, entry->mode[0] == '\0');
    rc |= expect_true(tag, entry->name[0] == '\0');
    rc |= expect_true(tag, entry->tags[0] == '\0');
    rc |= expect_true(tag, entry->priority == 0);
    rc |= expect_true(tag, entry->preempt == 0);
    rc |= expect_true(tag, entry->audio == 0);
    rc |= expect_true(tag, entry->record == 0);
    rc |= expect_true(tag, entry->stream == 0);
    rc |= expect_true(tag, entry->kind == DSD_TG_POLICY_ROW_EXACT);
    rc |= expect_true(tag, entry->source == 0);
    rc |= expect_true(tag, entry->row == 0);
    return rc;
}

static int
test_mode_edits_and_enumeration(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_state* snap = (dsd_state*)calloc(1, sizeof(*snap));
    dsd_tg_policy_entry e;
    dsd_tg_policy_entry row;
    uint64_t context = 1;
    uint64_t snapshot_context = 0;
    unsigned int generation = 1;
    unsigned int snapshot_generation = 0;
    if (!st || !snap) {
        free_test_state(st);
        free_test_state(snap);
        return 1;
    }

    dsd_tg_policy_table_version(st, &context, &generation);
    rc |= expect_true("absent table identity", context == 0 && generation == 0);
    rc |= expect_true("absent table count", dsd_tg_policy_entry_count(st) == 0);
    DSD_MEMSET(&row, 0xff, sizeof(row));
    rc |= expect_true("absent row", dsd_tg_policy_entry_at(st, 0, &row) == 0);
    rc |= expect_zeroed_entry("absent row zeroed", &row);
    rc |= expect_true("null row destination", dsd_tg_policy_entry_at(st, 0, NULL) == 0);

    init_entry(&e, 1001, "A", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    DSD_SNPRINTF(e.tags, sizeof(e.tags), "%s", "FIRE");
    e.priority = 23;
    e.preempt = 1;
    rc |= expect_true("seed editable row", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("seed duplicate row", dsd_tg_policy_append_exact(st, &e) == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    rc |= expect_true("copy editable snapshot", dsd_tg_policy_copy_snapshot(snap, st) == 0);
    dsd_tg_policy_table_version(snap, &snapshot_context, &snapshot_generation);
    rc |= expect_true("snapshot shares source version",
                      context != 0 && snapshot_context == context && snapshot_generation == generation);
    rc |= expect_true("block existing row", dsd_tg_policy_set_mode(st, 1001, 1001, "B") == 0);
    rc |= expect_true("mode edit advances generation", policy_generation(st) > generation);
    rc |= expect_true("read blocked row", dsd_tg_policy_entry_at(st, 0, &row) == 1);
    rc |= expect_true("mode edit preserves metadata", strcmp(row.name, "Dispatch") == 0 && strcmp(row.tags, "FIRE") == 0
                                                          && row.priority == 23 && row.preempt == 1
                                                          && row.source == DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("blocking disables media",
                      strcmp(row.mode, "B") == 0 && row.audio == 0 && row.record == 0 && row.stream == 0);
    rc |= expect_true("read duplicate row", dsd_tg_policy_entry_at(st, 1, &row) == 1);
    rc |= expect_true("only first bounds match changes", strcmp(row.mode, "A") == 0);
    rc |= expect_true("read original snapshot", dsd_tg_policy_entry_at(snap, 0, &row) == 1);
    rc |= expect_true("snapshot keeps old row", strcmp(row.mode, "A") == 0 && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("refresh edited snapshot", dsd_tg_policy_copy_snapshot(snap, st) == 0);
    rc |= expect_true("read refreshed snapshot", dsd_tg_policy_entry_at(snap, 0, &row) == 1);
    rc |= expect_true("snapshot receives edit", strcmp(row.mode, "B") == 0 && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("listen to existing row", dsd_tg_policy_set_mode(st, 1001, 1001, "A") == 0);
    rc |= expect_true("read listening row", dsd_tg_policy_entry_at(st, 0, &row) == 1);
    rc |= expect_true("listening restores media",
                      strcmp(row.mode, "A") == 0 && row.audio == 1 && row.record == 1 && row.stream == 1);
    rc |= expect_true("listen preserves metadata", strcmp(row.name, "Dispatch") == 0 && strcmp(row.tags, "FIRE") == 0
                                                       && row.priority == 23 && row.preempt == 1
                                                       && row.source == DSD_TG_POLICY_SOURCE_IMPORTED);

    init_entry(&e, 1300, "A", "Regional", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1399;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("append editable range", dsd_tg_policy_add_range_entry(st, &e) == 0);
    rc |= expect_true("edit range bounds", dsd_tg_policy_set_mode(st, 1300, 1399, "B") == 0);
    rc |= expect_true("append missing exact", dsd_tg_policy_set_mode(st, 900, 900, "B") == 0);
    rc |= expect_true("enumerated append count", dsd_tg_policy_entry_count(st) == 4);
    rc |= expect_true("enumerate range in append order", dsd_tg_policy_entry_at(st, 2, &row) == 1);
    rc |= expect_true("range edit retained bounds", row.id_start == 1300 && row.id_end == 1399
                                                        && row.kind == DSD_TG_POLICY_ROW_RANGE
                                                        && strcmp(row.mode, "B") == 0);
    rc |= expect_true("enumerate runtime row last", dsd_tg_policy_entry_at(st, 3, &row) == 1);
    rc |= expect_true("runtime row identity", row.id_start == 900 && row.id_end == 900 && row.name[0] == '\0'
                                                  && row.source == DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    generation = policy_generation(st);
    rc |= expect_true("index edit", dsd_tg_policy_set_mode_at(st, 2, "A") == 0);
    rc |= expect_true("index edit advances version", policy_generation(st) > generation);
    rc |= expect_true("read index edit", dsd_tg_policy_entry_at(st, 2, &row) == 1);
    rc |= expect_true("index edit restores range media", row.audio && row.record && row.stream);
    generation = policy_generation(st);
    rc |= expect_true("missing range refused", dsd_tg_policy_set_mode(st, 1400, 1499, "B") == 1);
    rc |= expect_true("reversed bounds refused", dsd_tg_policy_set_mode(st, 2, 1, "B") == 1);
    rc |= expect_true("null state refused", dsd_tg_policy_set_mode(NULL, 1, 1, "B") == 1);
    rc |= expect_true("null mode refused", dsd_tg_policy_set_mode(st, 1, 1, NULL) == 1);
    rc |= expect_true("empty mode refused", dsd_tg_policy_set_mode(st, 1, 1, "") == 1);
    rc |= expect_true("eight byte mode refused", dsd_tg_policy_set_mode(st, 1, 1, "12345678") == 1);
    rc |= expect_true("bad index refused", dsd_tg_policy_set_mode_at(st, 4, "A") == 1);
    rc |= expect_true("index empty mode refused", dsd_tg_policy_set_mode_at(st, 0, "") == 1);
    rc |= expect_true("index long mode refused", dsd_tg_policy_set_mode_at(st, 0, "12345678") == 1);
    rc |= expect_true("invalid edits leave table unchanged",
                      policy_generation(st) == generation && dsd_tg_policy_entry_count(st) == 4);
    rc |= expect_true("out of range enumeration", dsd_tg_policy_entry_at(st, 4, &row) == 0);
    rc |= expect_zeroed_entry("out of range row zeroed", &row);
    dsd_state_ext_free_all(st);
    rc |= expect_true("setter creates absent context", dsd_tg_policy_set_mode(st, 7, 7, "A") == 0);
    dsd_tg_policy_table_version(st, &snapshot_context, NULL);
    rc |= expect_true("recreated context differs", snapshot_context != 0 && snapshot_context != context);
    free_test_state(st);
    free_test_state(snap);
    return rc;
}

static int
test_group_file_rewrite(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_state* loaded = (dsd_state*)calloc(1, sizeof(*loaded));
    dsd_tg_policy_entry e;
    dsd_tg_policy_entry row;
    char path[] = "dsd-neo-test-tg-rewrite-XXXXXX";
    char l1[256] = {0};
    char l2[256] = {0};
    char l3[256] = {0};
    if (!opts || !st || !loaded) {
        free(opts);
        free_test_state(st);
        free_test_state(loaded);
        return 1;
    }
    int fd = dsd_mkstemp(path);
    if (fd < 0) {
        free(opts);
        free_test_state(st);
        free_test_state(loaded);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(path);
    rc |= expect_true("empty path rewrite ignored", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("null options rewrite ignored", dsd_tg_policy_write_group_file(NULL, st) == 0);
    FILE* fp = fopen(path, "r");
    rc |= expect_true("empty path creates no file", fp == NULL);
    if (fp) {
        fclose(fp);
    }
    init_entry(&e, 1001, "B", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    DSD_SNPRINTF(e.tags, sizeof(e.tags), "%s", "FIRE");
    rc |= expect_true("seed rewrite exact", dsd_tg_policy_append_exact(st, &e) == 0);
    init_entry(&e, 1300, "A", "Regional", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = 1399;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("seed rewrite range", dsd_tg_policy_add_range_entry(st, &e) == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("rewrite tagged table", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |=
        expect_true("read rewritten table", read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), l3, sizeof(l3)) == 0);
    rc |= expect_true("tagged header", strcmp(l1, "id,mode,name,tags\n") == 0);
    rc |= expect_true("tagged exact row", strcmp(l2, "1001,B,Dispatch,FIRE\n") == 0);
    rc |= expect_true("range row with empty category", strcmp(l3, "1300-1399,A,Regional,\n") == 0);
    rc |= expect_true("reload tagged table", csvGroupImportPath(path, loaded) == 0);
    rc |= expect_true("roundtrip row count", dsd_tg_policy_entry_count(loaded) == 2);
    rc |= expect_true("roundtrip exact row", dsd_tg_policy_entry_at(loaded, 0, &row) == 1);
    rc |= expect_true("roundtrip exact fields", row.id_start == 1001 && row.id_end == 1001 && strcmp(row.mode, "B") == 0
                                                    && strcmp(row.name, "Dispatch") == 0
                                                    && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("roundtrip range row", dsd_tg_policy_entry_at(loaded, 1, &row) == 1);
    rc |= expect_true("roundtrip range fields", row.id_start == 1300 && row.id_end == 1399
                                                    && row.kind == DSD_TG_POLICY_ROW_RANGE && strcmp(row.mode, "A") == 0
                                                    && strcmp(row.name, "Regional") == 0 && row.tags[0] == '\0');

    fp = dsd_fopen_private(path, "w");
    if (!fp) {
        rc = 1;
        goto cleanup;
    }
    DSD_FPRINTF(fp, "id,mode,name\n");
    fclose(fp);
    rc |= expect_true("clear rewrite fixture", dsd_tg_policy_clear(st) == 0);
    init_entry(&e, 2001, "A", "EMS Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    DSD_SNPRINTF(e.tags, sizeof(e.tags), "%s", "EMS");
    e.priority = 17;
    e.preempt = 1;
    e.record = 0;
    rc |= expect_true("seed extended rewrite", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("rewrite extended table", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("read extended table", read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("basic header promoted",
                      strcmp(l1, "id,mode,name,priority,preempt,audio,record,stream,tags\n") == 0);
    rc |= expect_true("extended row media", strcmp(l2, "2001,A,EMS Dispatch,17,true,on,off,on,EMS\n") == 0);
    dsd_state_ext_free_all(loaded);
    rc |= expect_true("reload extended table", csvGroupImportPath(path, loaded) == 0);
    rc |= expect_true("extended roundtrip count", dsd_tg_policy_entry_count(loaded) == 1);
    rc |= expect_true("extended roundtrip row", dsd_tg_policy_entry_at(loaded, 0, &row) == 1);
    rc |= expect_true("extended roundtrip policy", row.priority == 17 && row.preempt && row.audio && !row.record
                                                       && row.stream && strcmp(row.tags, "EMS") == 0);
    /* Export media-only overrides to a nonexistent file, then reload. */
    for (int media = 0; media < 3; ++media) {
        remove(path);
        dsd_tg_policy_clear(st);
        init_entry(&e, 2001, "A", "Media only", DSD_TG_POLICY_SOURCE_IMPORTED);
        e.audio = media != 0;
        e.record = media != 0 && media != 1;
        e.stream = media != 0 && media != 2;
        rc |= expect_true("seed media-only export", dsd_tg_policy_append_exact(st, &e) == 0);
        rc |= expect_true("export media-only table", dsd_tg_policy_write_group_file(opts, st) == 0);
        rc |= expect_true("reload media-only table", dsd_tg_policy_reload_group_file(opts, loaded) == 0);
        rc |= expect_true("read media-only export", dsd_tg_policy_entry_at(loaded, 0, &row) == 1);
        rc |= expect_true("media-only export retains all overrides",
                          row.audio == e.audio && row.record == e.record && row.stream == e.stream);
    }
    /* Each trigger alone promotes, even when an earlier row already has tags. */
    for (int trigger = 0; trigger < 2; ++trigger) {
        fp = dsd_fopen_private(path, "w");
        if (!fp) {
            rc = 1;
            goto cleanup;
        }
        DSD_FPRINTF(fp, "id,mode,name,tags\n");
        fclose(fp);
        dsd_tg_policy_clear(st);
        init_entry(&e, 1, "A", "Tagged", DSD_TG_POLICY_SOURCE_IMPORTED);
        DSD_SNPRINTF(e.tags, sizeof e.tags, "%s", "FIRE");
        dsd_tg_policy_append_exact(st, &e);
        init_entry(&e, 2, "A", "Priority", DSD_TG_POLICY_SOURCE_IMPORTED);
        e.priority = trigger ? 0 : 25;
        e.preempt = trigger ? 1 : 0;
        dsd_tg_policy_append_exact(st, &e);
        rc |= expect_true("single trigger rewrite", dsd_tg_policy_write_group_file(opts, st) == 0);
        rc |= expect_true("single trigger reload", dsd_tg_policy_reload_group_file(opts, loaded) == 0);
        dsd_tg_policy_entry_at(loaded, 1, &row);
        rc |= expect_true("single trigger survives promotion", row.priority == e.priority && row.preempt == e.preempt);
        e.priority = 0;
        e.preempt = 0;
        dsd_tg_policy_set_fields(st, 2, 2, &e, DSD_TG_POLICY_FIELD_PRIORITY | DSD_TG_POLICY_FIELD_PREEMPT);
        dsd_tg_policy_write_group_file(opts, st);
        read_file_lines(path, l1, sizeof(l1), NULL, 0, NULL, 0);
        rc |= expect_true("extended header stays extended",
                          strcmp(l1, "id,mode,name,priority,preempt,audio,record,stream,tags\n") == 0);
    }
    (void)remove(path);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s/groups.csv", path);
    rc |= expect_true("missing directory rewrite fails", dsd_tg_policy_write_group_file(opts, st) == -1);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("clear untagged fixture", dsd_tg_policy_clear(st) == 0);
    rc |= expect_true("seed untagged runtime row", dsd_tg_policy_set_mode(st, 99, 99, "B") == 0);
    rc |= expect_true("rewrite untagged table", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("read untagged table", read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), NULL, 0) == 0);
    rc |= expect_true("untagged header", strcmp(l1, "id,mode,name\n") == 0);
    rc |= expect_true("untagged runtime row", strcmp(l2, "99,B,\n") == 0);
cleanup:
    (void)remove(path);
    free(opts);
    free_test_state(st);
    free_test_state(loaded);
    return rc;
}

static int
test_set_fields_remove_bounds(void) {
    int rc = 0;
    dsd_state* st = calloc(1, sizeof(*st));
    dsd_tg_policy_entry value = {0}, row;
    if (!st) {
        return 1;
    }
    DSD_SNPRINTF(value.mode, sizeof value.mode, "%s", "B");
    DSD_SNPRINTF(value.name, sizeof value.name, "%s", "Dispatch");
    value.priority = 25;
    value.preempt = 1;
    rc |= expect_true("add fields", dsd_tg_policy_set_fields(st, 42, 42, &value,
                                                             DSD_TG_POLICY_FIELD_NAME | DSD_TG_POLICY_FIELD_PRIORITY
                                                                 | DSD_TG_POLICY_FIELD_PREEMPT)
                                        == 0);
    rc |= expect_true("read added fields", dsd_tg_policy_entry_at(st, 0, &row));
    rc |= expect_true("absent mode defaults allow", strcmp(row.mode, "A") == 0);
    rc |= expect_true("selected fields applied", row.priority == 25 && row.preempt && !strcmp(row.name, "Dispatch"));
    rc |= expect_true("listen only", dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_LISTEN) == 0);
    dsd_tg_policy_entry_at(st, 0, &row);
    rc |= expect_true("metadata preserved and media derived",
                      row.priority == 25 && row.preempt && !row.audio && !strcmp(row.mode, "B"));
    rc |= expect_true("add range", dsd_tg_policy_set_fields(st, 40, 49, &value, DSD_TG_POLICY_FIELD_LISTEN) == 0);
    rc |= expect_true("remove exact", dsd_tg_policy_remove_bounds(st, 42, 42) == 0);
    dsd_tg_policy_lookup found;
    dsd_tg_policy_lookup_id(st, 42, &found);
    rc |= expect_true("remove exposes range", found.match == DSD_TG_POLICY_MATCH_RANGE);
    rc |= expect_true("missing remove refused", dsd_tg_policy_remove_bounds(st, 42, 42) == 1);
    value.priority = 101;
    rc |= expect_true("invalid priority refused",
                      dsd_tg_policy_set_fields(st, 40, 49, &value, DSD_TG_POLICY_FIELD_PRIORITY) == 1);
    /* The first bit past the last field (DSD_TG_POLICY_FIELD_RECORD, issue #708). */
    rc |= expect_true("invalid mask refused",
                      dsd_tg_policy_set_fields(st, 1, 1, &value, (uint32_t)DSD_TG_POLICY_FIELD_RECORD << 1) == 1);
    rc |= expect_true("reversed bounds refused",
                      dsd_tg_policy_set_fields(st, 2, 1, &value, DSD_TG_POLICY_FIELD_NAME) == 1);
    dsd_tg_policy_make_exact_entry(99, "D", "Alias", DSD_TG_POLICY_SOURCE_IMPORTED, &row);
    dsd_tg_policy_append_exact(st, &row);
    rc |= expect_true("alias remove refused", dsd_tg_policy_remove_bounds(st, 99, 99) == 1);
    rc |= expect_true("alias collision edit takes the row over",
                      dsd_tg_policy_set_fields(st, 99, 99, &value, DSD_TG_POLICY_FIELD_NAME) == 0);
    dsd_tg_policy_lookup_id(st, 99, &found);
    rc |= expect_true("taken-over alias is a talkgroup row",
                      found.entry.source == DSD_TG_POLICY_SOURCE_USER_LOCKOUT && strcmp(found.entry.mode, "A") == 0);
    rc |= expect_true("taken-over row removable", dsd_tg_policy_remove_bounds(st, 99, 99) == 0);
    free_test_state(st);
    return rc;
}

static int
test_scan_row_policy_activity(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_scan_row_profile profile = {0};
    if (!st) {
        return 1;
    }
    rc |= expect_true("no scan policy active", !dsd_scan_groups_row_active(st));
    profile.values.present = DSD_SCAN_OPT_GROUP;
    rc |= expect_true("reserve scan groups", dsd_scan_groups_begin(st) == 0);
    dsd_scan_groups_enter(st, &profile);
    rc |= expect_true("row policy active", dsd_scan_groups_row_active(st));
    rc |= expect_true("suspend row policy", dsd_scan_groups_suspend(st) == 1);
    rc |= expect_true("suspended row policy inactive", !dsd_scan_groups_row_active(st));
    dsd_scan_groups_resume(st);
    rc |= expect_true("resumed row policy active", dsd_scan_groups_row_active(st));
    dsd_scan_groups_leave(st);
    rc |= expect_true("left row policy inactive", !dsd_scan_groups_row_active(st));
    free_test_state(st);
    return rc;
}

/* Exercise both publication stages, including cached copies and a replaced live table. */
static int
test_snapshot_chain_identity(void) {
    int rc = 0;
    dsd_state* live = (dsd_state*)calloc(1, sizeof(*live));
    dsd_state* published = (dsd_state*)calloc(1, sizeof(*published));
    dsd_state* consumer = (dsd_state*)calloc(1, sizeof(*consumer));
    if (!live || !published || !consumer) {
        rc = 1;
        goto done;
    }
    uint64_t previous = 0;
    for (int pass = 0; pass < 3; ++pass) {
        dsd_tg_policy_entry entry;
        init_entry(&entry, 1001, "A", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
        if (pass == 2) {
            dsd_state_ext_free_all(live);
        }
        rc |= expect_true("seed live table", dsd_tg_policy_set_mode(live, 1001, 1001, pass == 1 ? "B" : "A") == 0);
        uint64_t context = 0, copied_context = 0;
        unsigned int generation = 0, copied_generation = 0;
        dsd_tg_policy_table_version(live, &context, &generation);
        if (pass == 2) {
            rc |= expect_true("replacement has new origin", context != previous);
        }
        for (int repeat = 0; repeat < 2; ++repeat) {
            rc |= expect_true("publish table", dsd_tg_policy_copy_snapshot(published, live) == 0);
            rc |= expect_true("consume table", dsd_tg_policy_copy_snapshot(consumer, published) == 0);
            dsd_tg_policy_table_version(consumer, &copied_context, &copied_generation);
            rc |= expect_true("consumer retains live version",
                              context == copied_context && generation == copied_generation);
            rc |= expect_true("consumer has live row", dsd_tg_policy_entry_at(consumer, 0, &entry) == 1);
            rc |= expect_true("consumer row refreshed", strcmp(entry.mode, pass == 1 ? "B" : "A") == 0);
        }
        previous = context;
    }
done:
    free_test_state(live);
    free_test_state(published);
    free_test_state(consumer);
    return rc;
}

static int
test_captured_selection(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }
    int rc = 0;
    dsd_tg_policy_entry first, second, after;
    init_entry(&first, 123, "A", "First alias", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    init_entry(&second, 123, "A", "Second alias", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    first.priority = 25;
    second.priority = 75;
    second.preempt = 1;
    rc |= expect_true("append first duplicate", dsd_tg_policy_append_exact(state, &first) == 0);
    rc |= expect_true("append second duplicate", dsd_tg_policy_append_exact(state, &second) == 0);
    uint64_t context;
    unsigned int generation;
    dsd_tg_policy_table_version(state, &context, &generation);
    dsd_tg_policy_selection selected[] = {{1, 123, 123, DSD_TG_POLICY_ROW_EXACT, ""},
                                          {-1, 456, 456, DSD_TG_POLICY_ROW_EXACT, ""}};
    rc |= expect_true("exact captured selection",
                      dsd_tg_policy_set_listening_selection(state, context, generation, selected, 2, 0) == 0);
    rc |= expect_true("first duplicate unchanged",
                      dsd_tg_policy_entry_at(state, 0, &after) && strcmp(after.mode, "A") == 0 && after.priority == 25);
    rc |= expect_true("selected duplicate preserves metadata",
                      dsd_tg_policy_entry_at(state, 1, &after) && strcmp(after.mode, "B") == 0
                          && strcmp(after.name, "Second alias") == 0 && after.priority == 75 && after.preempt == 1);
    rc |=
        expect_true("heard-only selection creates exact policy",
                    dsd_tg_policy_entry_at(state, 2, &after) && after.id_start == 456 && strcmp(after.mode, "B") == 0);
    rc |= expect_true("stale selection refused",
                      dsd_tg_policy_set_listening_selection(state, context, generation, selected, 2, 1) == 1);
    dsd_tg_policy_table_version(state, &context, &generation);
    dsd_tg_policy_selection invalid[] = {{0, 123, 123, DSD_TG_POLICY_ROW_EXACT, ""},
                                         {1, 999, 999, DSD_TG_POLICY_ROW_EXACT, ""}};
    rc |= expect_true("bad selection rejected atomically",
                      dsd_tg_policy_set_listening_selection(state, context, generation, invalid, 2, 0) == 1);
    rc |= expect_true("bad later row leaves earlier unchanged",
                      dsd_tg_policy_entry_at(state, 0, &after) && strcmp(after.mode, "A") == 0);
    free_test_state(state);
    return rc;
}

static int
test_lockout_replaces_alias_metadata(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    if (!state) {
        return 1;
    }
    int rc = 0;
    const dsd_tg_policy_entry_source sources[] = {DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS, DSD_TG_POLICY_SOURCE_IMPORTED};
    for (size_t i = 0; i < sizeof sources / sizeof sources[0]; ++i) {
        dsd_tg_policy_entry alias;
        init_entry(&alias, 123, "D", "Radio alias", sources[i]);
        rc |= expect_true("alias seed", dsd_tg_policy_append_exact(state, &alias) == 0);
        rc |= expect_true("alias lockout", dsd_tg_policy_set_mode(state, 123, 123, "B") == 0);
        dsd_tg_policy_lookup lookup;
        rc |= expect_true("alias lockout lookup", dsd_tg_policy_lookup_id(state, 123, &lookup) == 0);
        rc |= expect_true("alias becomes visible user policy", lookup.entry.source == DSD_TG_POLICY_SOURCE_USER_LOCKOUT
                                                                   && !lookup.entry.name[0]
                                                                   && strcmp(lookup.entry.mode, "B") == 0);
        dsd_tg_policy_entry edit = {0};
        DSD_SNPRINTF(edit.mode, sizeof edit.mode, "%s", "A");
        rc |= expect_true("alias lockout can be edited",
                          dsd_tg_policy_set_fields(state, 123, 123, &edit, DSD_TG_POLICY_FIELD_LISTEN) == 0);
        rc |= expect_true("alias lockout can be removed", dsd_tg_policy_remove_bounds(state, 123, 123) == 0);
        rc |= expect_true("alias lockout removed", dsd_tg_policy_entry_count(state) == 0);
        dsd_state_ext_free_all(state);
    }
    free(state);
    return rc;
}

static int
test_session_avoids(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_state* snapshot = calloc(1, sizeof(*snapshot));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !snapshot || !opts) {
        free_test_state(state);
        free_test_state(snapshot);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = opts->trunk_tune_private_calls = opts->trunk_tune_data_calls = 1;
    opts->trunk_tune_enc_calls = 1;
    dsd_tg_policy_entry entry;
    init_entry(&entry, 100, "A", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    entry.id_end = 199;
    entry.kind = DSD_TG_POLICY_ROW_RANGE;
    entry.priority = 70;
    entry.preempt = 1;
    int rc = expect_true("seed allowed range", dsd_tg_policy_add_range_entry(state, &entry) == 0);
    rc |= expect_true("seed saved block", dsd_tg_policy_set_mode(state, 200, 200, "B") == 0);
    dsd_tg_policy_decision decision;
    rc |= expect_true("positive range marker",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && decision.tune_allowed && decision.audio_allowed);
    rc |= expect_true("avoid zero refused", dsd_tg_policy_session_avoid_add(state, 0) == 1);
    rc |= expect_true("avoid NULL refused", dsd_tg_policy_session_avoid_add(NULL, 123) == 1);
    rc |= expect_true("avoid range member", dsd_tg_policy_session_avoid_add(state, 123) == 0);
    rc |= expect_true("avoid max ID", dsd_tg_policy_session_avoid_add(state, UINT32_MAX) == 0);
    rc |= expect_true("avoid out of order", dsd_tg_policy_session_avoid_add(state, 2) == 0);
    const unsigned int generation = policy_generation(state);
    rc |= expect_true("duplicate idempotent",
                      dsd_tg_policy_session_avoid_add(state, 123) == 0 && policy_generation(state) == generation);
    rc |= expect_true("distinct avoids", dsd_tg_policy_session_avoid_count(state, 0, UINT32_MAX) == 3);
    rc |= expect_true("inclusive range count", dsd_tg_policy_session_avoid_count(state, 100, 123) == 1);
    rc |= expect_true("empty range count", dsd_tg_policy_session_avoid_count(state, 124, 199) == 0);
    rc |= expect_true("reversed range count", dsd_tg_policy_session_avoid_count(state, 123, 100) == 0);
    rc |= expect_true("no temporary CSV rows", policy_count(state) == 2);
    state->tg_hold = 123;
    rc |= expect_true("avoid overrides matching hold",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && !decision.tune_allowed && !decision.audio_allowed && !decision.record_allowed
                          && !decision.stream_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_SESSION_AVOID));
    rc |= expect_true("saved metadata intact", strcmp(decision.mode, "A") == 0 && strcmp(decision.name, "Dispatch") == 0
                                                   && decision.priority == 70 && decision.preempt_requested);
    state->tg_hold = 0;
    rc |= expect_true("data and encrypted avoid",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 1, 1, &decision) == 0
                          && !decision.tune_allowed && !decision.audio_allowed);
    rc |= expect_true("other range member allowed",
                      dsd_tg_policy_evaluate_group_call(opts, state, 124, 1, 0, 0, &decision) == 0
                          && decision.tune_allowed && decision.audio_allowed);
    rc |= expect_true("private destination blocked",
                      dsd_tg_policy_evaluate_private_grant(opts, state, 5, 123, 0, 0, &decision) == 0
                          && !decision.tune_allowed && !decision.stream_allowed);
    rc |= expect_true("private source blocked",
                      dsd_tg_policy_evaluate_private_call(opts, state, 123, 5, 0, 0, &decision) == 0
                          && !decision.tune_allowed && !decision.record_allowed);
    rc |= expect_true("snapshot avoids", dsd_tg_policy_copy_snapshot(snapshot, state) == 0
                                             && dsd_tg_policy_session_avoid_contains(snapshot, UINT32_MAX));
    rc |= expect_true("saved listening edit", dsd_tg_policy_set_mode(state, 100, 199, "A") == 0);
    rc |= expect_true("listening edit retains temporary avoid",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && !decision.tune_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_SESSION_AVOID));
    dsd_tg_policy_session_avoid_clear(state);
    rc |= expect_true("snapshot independent", dsd_tg_policy_session_avoid_contains(snapshot, 123)
                                                  && !dsd_tg_policy_session_avoid_contains(state, 123));
    rc |= expect_true("clear restores range policy",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && decision.tune_allowed && decision.audio_allowed);
    rc |= expect_true("clear keeps saved block",
                      dsd_tg_policy_evaluate_group_call(opts, state, 200, 1, 0, 0, &decision) == 0
                          && !decision.tune_allowed);
    rc |= expect_true("clear publishes without row edits", dsd_tg_policy_copy_snapshot(snapshot, state) == 0
                                                               && !dsd_tg_policy_session_avoid_contains(snapshot, 123));
    rc |= expect_true("add after clear", dsd_tg_policy_session_avoid_add(state, 123) == 0);
    rc |= expect_true("list clear resets avoids",
                      dsd_tg_policy_clear(state) == 0 && dsd_tg_policy_session_avoid_count(state, 0, UINT32_MAX) == 0);
    free_test_state(state);
    free_test_state(snapshot);
    free(opts);
    return rc;
}

static int
test_call_skips(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_state* snapshot = calloc(1, sizeof(*snapshot));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !snapshot || !opts) {
        free_test_state(state);
        free_test_state(snapshot);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = opts->trunk_tune_private_calls = 1;
    dsd_tg_policy_entry entry;
    init_entry(&entry, 123, "A", "Dispatch", DSD_TG_POLICY_SOURCE_IMPORTED);
    int rc = expect_true("skip seed row", dsd_tg_policy_append_exact(state, &entry) == 0);
    const unsigned int generation = policy_generation(state);
    // Use exact timestamps for boundaries; evaluators below read the real clock.
    // 2^20 and the offsets used here (0.25, 1, 9, 10, 25, 30, 600) have exact double sums and differences.
    // Keep timestamps exactly representable to avoid rounding at the inclusive expiry boundary.
    const double base = 1048576.0;
    const double quiet = DSD_TG_CALL_SKIP_QUIET_S;
    rc |= expect_true("skip ledger initially empty", dsd_tg_policy_call_skip_empty(state)
                                                         && dsd_tg_policy_call_skip_empty(snapshot)
                                                         && dsd_tg_policy_call_skip_empty(NULL));
    rc |= expect_true("skip invalid arguments", dsd_tg_policy_call_skip_arm(NULL, 123, 1, 0, base) == 1
                                                    && dsd_tg_policy_call_skip_arm(state, 0, 1, 0, base) == 1);
    rc |= expect_true("arm skip", dsd_tg_policy_call_skip_arm(state, 123, 1, 0, dsd_decode_now_mono_s()) == 0);
    rc |= expect_true("armed skip ledger nonempty", !dsd_tg_policy_call_skip_empty(state));
    dsd_tg_policy_decision decision;
    rc |= expect_true("skip blocks all policy outputs",
                      dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && !decision.tune_allowed && !decision.audio_allowed && !decision.record_allowed
                          && !decision.stream_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP));
    rc |= expect_true(
        "skip label precedes avoid",
        strcmp(dsd_tg_policy_block_reason_label(DSD_TG_POLICY_BLOCK_CALL_SKIP | DSD_TG_POLICY_BLOCK_SESSION_AVOID),
               "call-skip")
            == 0);
    rc |= expect_true("private source skip",
                      dsd_tg_policy_evaluate_private_call(opts, state, 123, 5, 0, 0, &decision) == 0
                          && !decision.audio_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP));
    rc |= expect_true("private destination skip",
                      dsd_tg_policy_evaluate_private_grant(opts, state, 5, 123, 0, 0, &decision) == 0
                          && !decision.tune_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP));
    dsd_tg_policy_lookup lookup;
    rc |=
        expect_true("skip preserves rows", policy_count(state) == 1 && dsd_tg_policy_lookup_id(state, 123, &lookup) == 0
                                               && strcmp(lookup.entry.mode, "A") == 0);
    rc |= expect_true("snapshot carries skip",
                      dsd_tg_policy_copy_snapshot(snapshot, state) == 0
                          && dsd_tg_policy_evaluate_group_call(opts, snapshot, 123, 1, 0, 0, &decision) == 0
                          && !decision.audio_allowed && (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP));
    rc |= expect_true("arm skip for clock checks", dsd_tg_policy_call_skip_arm(state, 123, 1, 0, base) == 0);
    rc |= expect_true("touch extends skip", dsd_tg_policy_call_skip_touch(state, 123, base + 10.0) == 1
                                                && dsd_tg_policy_call_skip_active(state, 123, base + quiet + 1.0));
    rc |= expect_true("snapshot reuse copies refresh",
                      dsd_tg_policy_copy_snapshot(snapshot, state) == 0
                          && dsd_tg_policy_call_skip_active(snapshot, 123, base + quiet + 1.0));
    rc |= expect_true("quiet boundary inclusive", dsd_tg_policy_call_skip_active(state, 123, base + 10.0 + quiet));
    rc |= expect_true("quiet expiry", !dsd_tg_policy_call_skip_active(state, 123, base + 10.0 + quiet + 0.25));
    rc |= expect_true("expired count", dsd_tg_policy_call_skip_count(state, base + 10.0 + quiet + 0.25) == 0);
    rc |= expect_true("expiry queries retain ledger entries", !dsd_tg_policy_call_skip_empty(state));
    rc |= expect_true("expired touch drops entry", dsd_tg_policy_call_skip_touch(state, 123, base + 30.0) == 0
                                                       && dsd_tg_policy_call_skip_touch(state, 123, base) == 0
                                                       && !dsd_tg_policy_call_skip_active(state, 123, base));
    rc |= expect_true("unarmed touch stays absent", dsd_tg_policy_call_skip_touch(state, 456, base) == 0);
    rc |= expect_true("arm expired entry for evaluator",
                      dsd_tg_policy_call_skip_arm(state, 123, 1, 0, dsd_decode_now_mono_s() - quiet - 1.0) == 0
                          && dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && decision.tune_allowed && decision.audio_allowed && decision.record_allowed
                          && decision.stream_allowed);
    rc |= expect_true("rearm resets clocks", dsd_tg_policy_call_skip_arm(state, 123, 2, 0, base) == 0);
    for (int elapsed = 10; elapsed <= (int)DSD_TG_CALL_SKIP_MAX_AGE_S; elapsed += 10) {
        rc |= expect_true("fresh repeated touch", dsd_tg_policy_call_skip_touch(state, 123, base + elapsed) == 1);
    }
    rc |= expect_true("age cap overrides fresh touch",
                      !dsd_tg_policy_call_skip_active(state, 123, base + DSD_TG_CALL_SKIP_MAX_AGE_S + 0.25));
    rc |= expect_true("fallback armed", dsd_tg_policy_call_skip_arm(state, 123, 2, 1, base) == 0);
    rc |=
        expect_true("fallback ignores touch", dsd_tg_policy_call_skip_touch(state, 123, base + 10.0) == 0
                                                  && !dsd_tg_policy_call_skip_active(state, 123, base + quiet + 0.25));
    dsd_tg_policy_call_skip_clear(state);
    for (uint32_t id = 1; id <= DSD_TG_CALL_SKIP_MAX; ++id) {
        rc |= expect_true("fill skip ledger", dsd_tg_policy_call_skip_arm(state, id, 0, 0, base + id) == 0);
    }
    rc |= expect_true("refresh oldest before eviction", dsd_tg_policy_call_skip_touch(state, 1, base + 9.0) == 1);
    rc |= expect_true("overflow evicts stalest",
                      dsd_tg_policy_call_skip_arm(state, 99, 0, 0, base + 10.0) == 0
                          && !dsd_tg_policy_call_skip_active(state, 2, base + 10.0)
                          && dsd_tg_policy_call_skip_active(state, 1, base + 10.0)
                          && dsd_tg_policy_call_skip_count(state, base + 10.0) == DSD_TG_CALL_SKIP_MAX);
    dsd_tg_policy_store* retained = dsd_tg_policy_retain(state);
    dsd_tg_policy_install(state, NULL);
    dsd_tg_policy_install(state, retained);
    rc |= expect_true("install keeps skip", dsd_tg_policy_call_skip_active(state, 99, base + 10.0));
    dsd_tg_policy_install(state, NULL);
    dsd_tg_policy_restore(state, retained);
    dsd_tg_policy_release(retained);
    rc |= expect_true("restore keeps skip", dsd_tg_policy_call_skip_active(state, 99, base + 10.0));
    dsd_tg_policy_call_skip_clear(state);
    rc |= expect_true("skip mutations preserve generation", policy_generation(state) == generation);
    rc |= expect_true("skip clear removes all", dsd_tg_policy_call_skip_count(state, base + 10.0) == 0);
    rc |= expect_true("cleared skip ledger empty", dsd_tg_policy_call_skip_empty(state));
    rc |= expect_true("snapshot reuse copies clear", dsd_tg_policy_copy_snapshot(snapshot, state) == 0
                                                         && dsd_tg_policy_call_skip_count(snapshot, base + 10.0) == 0);
    rc |= expect_true("skip coexists with avoid",
                      dsd_tg_policy_call_skip_arm(state, 123, 1, 0, dsd_decode_now_mono_s()) == 0
                          && dsd_tg_policy_session_avoid_add(state, 123) == 0
                          && dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, &decision) == 0
                          && (decision.block_reasons & DSD_TG_POLICY_BLOCK_SESSION_AVOID)
                          && (decision.block_reasons & DSD_TG_POLICY_BLOCK_CALL_SKIP)
                          && strcmp(dsd_tg_policy_block_reason_label(decision.block_reasons), "call-skip") == 0);
    rc |=
        expect_true("list clear drops skips", dsd_tg_policy_clear(state) == 0 && dsd_tg_policy_call_skip_empty(state));
    free_test_state(state);
    free_test_state(snapshot);
    free(opts);
    return rc;
}

static int
eval_member_with_ota(const dsd_opts* opts, const dsd_state* state, uint32_t ota, dsd_tg_policy_decision* decision,
                     int* applied) {
    if (dsd_tg_policy_evaluate_group_call(opts, state, 123, 1, 0, 0, decision) != 0) {
        return 1;
    }
    *applied = dsd_tg_policy_apply_ota_final_blocks(opts, state, ota, 123, 1, decision);
    return 0;
}

// A patched call is judged on the member WG its grant matched (123 here); only
// the over-the-air supergroup's own final blocks are merged into that decision.
static int
test_ota_final_blocks(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !opts) {
        free_test_state(state);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    dsd_tg_policy_entry entry;
    init_entry(&entry, 123, "A", "Member", DSD_TG_POLICY_SOURCE_IMPORTED);
    int rc = expect_true("ota seed member", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 9001, "B", "Blocked SG", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("ota seed blocked sg", dsd_tg_policy_append_exact(state, &entry) == 0);
    rc |= expect_true("ota seed avoided sg", dsd_tg_policy_session_avoid_add(state, 9002) == 0);
    rc |= expect_true("ota seed skipped sg",
                      dsd_tg_policy_call_skip_arm(state, 9003, 1, 0, dsd_decode_now_mono_s()) == 0);
    (void)dsd_enc_lockout_note(state, 9004, 1, 0x84, 4);

    dsd_tg_policy_decision decision;
    int applied = -1;
    rc |= expect_true("ota same target is a no-op", eval_member_with_ota(opts, state, 123, &decision, &applied) == 0
                                                        && !applied && decision.tune_allowed);
    rc |= expect_true("ota zero target is a no-op",
                      eval_member_with_ota(opts, state, 0, &decision, &applied) == 0 && !applied);
    rc |= expect_true("ota NULL decision refused",
                      dsd_tg_policy_apply_ota_final_blocks(opts, state, 9001, 123, 1, NULL) == 0);

    const uint32_t media_final[] = {9001, 9002, 9003};
    const uint32_t media_reason[] = {DSD_TG_POLICY_BLOCK_MODE, DSD_TG_POLICY_BLOCK_SESSION_AVOID,
                                     DSD_TG_POLICY_BLOCK_CALL_SKIP};
    for (size_t i = 0; i < sizeof media_final / sizeof media_final[0]; ++i) {
        rc |= expect_true("ota media-final block merged",
                          eval_member_with_ota(opts, state, media_final[i], &decision, &applied) == 0 && applied
                              && (decision.block_reasons & media_reason[i]) && !decision.tune_allowed
                              && !decision.audio_allowed && !decision.record_allowed && !decision.stream_allowed);
    }

    // The encryption ledger blocks tuning only; it never gated media.
    opts->trunk_tune_enc_calls = 0;
    rc |= expect_true("ota enc lockout blocks tune only",
                      eval_member_with_ota(opts, state, 9004, &decision, &applied) == 0 && applied
                          && (decision.block_reasons & DSD_TG_POLICY_BLOCK_ENC_LOCKOUT) && !decision.tune_allowed
                          && decision.audio_allowed && decision.record_allowed && decision.stream_allowed);
    opts->trunk_tune_enc_calls = 1;
    rc |= expect_true("ota enc lockout inert in follow mode",
                      eval_member_with_ota(opts, state, 9004, &decision, &applied) == 0 && !applied);

    // Allow-list and Hold misses on the supergroup are what a member overrides.
    opts->trunk_use_allow_list = 1;
    rc |= expect_true("ota allow-list miss not merged",
                      eval_member_with_ota(opts, state, 9005, &decision, &applied) == 0 && !applied
                          && decision.tune_allowed && decision.audio_allowed);
    opts->trunk_use_allow_list = 0;
    state->tg_hold = 123;
    rc |= expect_true("ota hold miss not merged", eval_member_with_ota(opts, state, 9005, &decision, &applied) == 0
                                                      && !applied && decision.tune_allowed);
    state->tg_hold = 0;

    free_test_state(state);
    free(opts);
    return rc;
}

/* The record decision of a group (@p private_call 0) or private call, with --record-unknown-only off or on. */
/* Member by member: the struct has padding, so its bytes can differ between equal decisions. */
static int
same_decision(const dsd_tg_policy_decision* a, const dsd_tg_policy_decision* b) {
    return a->target_id == b->target_id && a->source_id == b->source_id && a->encrypted == b->encrypted
           && a->data_call == b->data_call && a->private_call == b->private_call && a->tune_allowed == b->tune_allowed
           && a->audio_allowed == b->audio_allowed && a->record_allowed == b->record_allowed
           && a->stream_allowed == b->stream_allowed && a->priority == b->priority
           && a->preempt_requested == b->preempt_requested && a->block_reasons == b->block_reasons
           && a->tg_hold_active == b->tg_hold_active && a->tg_hold_match == b->tg_hold_match
           && strncmp(a->mode, b->mode, sizeof a->mode) == 0 && strncmp(a->name, b->name, sizeof a->name) == 0
           && a->match == b->match;
}

static dsd_tg_policy_decision
eval_record(dsd_opts* opts, const dsd_state* state, int unknown_only, int private_call, uint32_t target, uint32_t src) {
    dsd_tg_policy_decision decision;
    opts->record_unknown_only = unknown_only;
    if (private_call) {
        (void)dsd_tg_policy_evaluate_private_call(opts, state, src, target, 0, 0, &decision);
    } else {
        (void)dsd_tg_policy_evaluate_group_call(opts, state, target, src, 0, 0, &decision);
    }
    return decision;
}

/* A call the rule blocks records as if its row said record=off: only record moves, tuning and playback stay. */
static int
expect_record_blocked_only(const char* tag, const dsd_tg_policy_decision* d) {
    return expect_true(tag, !d->record_allowed && (d->block_reasons & DSD_TG_POLICY_BLOCK_RECORD) && d->tune_allowed
                                && d->audio_allowed && d->stream_allowed);
}

static int
expect_records(const char* tag, const dsd_tg_policy_decision* d) {
    return expect_true(tag, d->record_allowed && !(d->block_reasons & DSD_TG_POLICY_BLOCK_RECORD));
}

/* Record only unknown talkgroups (issue #708): a non-alias row the record decision matches (exact or range) makes the
   call known; a private call is known when either radio has an exact non-alias row, each looked up on its own. */
static int
test_record_unknown_only(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !opts) {
        free_test_state(state);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    dsd_tg_policy_entry entry;
    int rc = 0;
    init_entry(&entry, 100, "A", "Known", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("unknown-only seed exact", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 200, "A", "Range", DSD_TG_POLICY_SOURCE_IMPORTED);
    entry.id_end = 299;
    entry.kind = DSD_TG_POLICY_ROW_RANGE;
    rc |= expect_true("unknown-only seed range", dsd_tg_policy_add_range_entry(state, &entry) == 0);
    init_entry(&entry, 300, "B", "Locked out", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("unknown-only seed mode B", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 400, "D", "Persisted alias", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("unknown-only seed mode D", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 500, "A", "Learned alias", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("unknown-only seed learned alias", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 7001, "A", "Known radio", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    rc |= expect_true("unknown-only seed radio", dsd_tg_policy_append_exact(state, &entry) == 0);

    dsd_tg_policy_decision d = eval_record(opts, state, 0, 0, 100, 1);
    rc |= expect_records("a known talkgroup records with the rule off", &d);
    d = eval_record(opts, state, 1, 0, 100, 1);
    rc |= expect_record_blocked_only("an exact row makes a talkgroup known", &d);
    d = eval_record(opts, state, 1, 0, 250, 1);
    rc |= expect_record_blocked_only("a range row makes a talkgroup known", &d);
    d = eval_record(opts, state, 1, 0, 999, 1);
    rc |= expect_records("a talkgroup without a row records", &d);
    d = eval_record(opts, state, 1, 0, 400, 1);
    rc |= expect_records("a persisted mode-D alias does not make a talkgroup known", &d);
    d = eval_record(opts, state, 1, 0, 500, 1);
    rc |= expect_records("a learned alias does not make a talkgroup known", &d);

    /* Mode B already blocks everything: the rule adds nothing to it. */
    const dsd_tg_policy_decision off = eval_record(opts, state, 0, 0, 300, 1);
    d = eval_record(opts, state, 1, 0, 300, 1);
    rc |= expect_true("mode B decides alone",
                      same_decision(&off, &d) && (d.block_reasons & DSD_TG_POLICY_BLOCK_MODE) && !d.record_allowed);

    /* A matching Hold is reported, not merged: the media gates let a held call record past a record block. */
    state->tg_hold = 100;
    d = eval_record(opts, state, 1, 0, 100, 1);
    rc |= expect_true("a held known talkgroup keeps the record block for the hold to override",
                      d.tg_hold_match && !d.record_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_RECORD));
    state->tg_hold = 0;

    /* Private calls: either radio known, each looked up on its own; a range row is not a radio's row. */
    d = eval_record(opts, state, 1, 1, 8888, 7001);
    rc |= expect_record_blocked_only("a known source makes a private call known", &d);
    d = eval_record(opts, state, 1, 1, 7001, 8888);
    rc |= expect_record_blocked_only("a known destination makes a private call known", &d);
    d = eval_record(opts, state, 1, 1, 500, 7001);
    rc |= expect_record_blocked_only("a known source counts when the destination is a learned alias", &d);
    d = eval_record(opts, state, 1, 1, 7001, 500);
    rc |= expect_record_blocked_only("a known destination counts when the source is a learned alias", &d);
    d = eval_record(opts, state, 1, 1, 7001, 400);
    rc |= expect_record_blocked_only("a known destination counts when the source is a persisted alias", &d);
    d = eval_record(opts, state, 1, 1, 500, 400);
    rc |= expect_records("two aliases leave a private call unknown", &d);
    d = eval_record(opts, state, 1, 1, 250, 8888);
    rc |= expect_records("a range row does not make a radio known", &d);
    d = eval_record(opts, state, 0, 1, 8888, 7001);
    rc |= expect_records("a known private call records with the rule off", &d);
    opts->record_unknown_only = 1;
    (void)dsd_tg_policy_evaluate_private_grant(opts, state, 7001, 8888, 0, 0, &d);
    rc |= expect_record_blocked_only("a private grant judges the same", &d);

    free_test_state(state);
    free(opts);
    return rc;
}

/* Record only unknown talkgroups with digit-pattern rows (issue #773): a pattern row knows the talkgroups it decides, as
   a range row does, but the `*` catch-all is the list's "every other talkgroup" and knows none. */
static int
test_record_unknown_only_patterns(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !opts) {
        free_test_state(state);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    dsd_tg_policy_entry entry;
    int rc = 0;
    init_entry(&entry, 0, "A", "Thirteens", DSD_TG_POLICY_SOURCE_IMPORTED);
    entry.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(entry.pattern, sizeof entry.pattern, "%s", "13xx");
    rc |= expect_true("unknown-only seed 13xx", dsd_tg_policy_add_pattern_entry(state, &entry) == 0);
    init_entry(&entry, 0, "A", "Everything else", DSD_TG_POLICY_SOURCE_IMPORTED);
    entry.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(entry.pattern, sizeof entry.pattern, "%s", "*");
    rc |= expect_true("unknown-only seed catch-all", dsd_tg_policy_add_pattern_entry(state, &entry) == 0);

    dsd_tg_policy_decision d = eval_record(opts, state, 1, 0, 1350, 1);
    rc |= expect_true("a pattern row decides the talkgroup",
                      d.match == DSD_TG_POLICY_MATCH_PATTERN && strcmp(d.name, "Thirteens") == 0);
    rc |= expect_record_blocked_only("a pattern row makes a talkgroup known", &d);
    d = eval_record(opts, state, 1, 0, 999, 1);
    rc |= expect_true("the catch-all decides the talkgroup",
                      d.match == DSD_TG_POLICY_MATCH_PATTERN && strcmp(d.name, "Everything else") == 0);
    rc |= expect_records("the catch-all leaves a talkgroup unknown", &d);
    d = eval_record(opts, state, 0, 0, 1350, 1);
    rc |= expect_records("a pattern row's talkgroup records with the rule off", &d);

    /* The catch-all's own record=off still keeps the talkgroups it decides out of the recording. */
    dsd_tg_policy_entry row;
    const dsd_tg_policy_entry values = {.record = 0};
    rc |= expect_true("catch-all row index", dsd_tg_policy_entry_at(state, 1, &row) && strcmp(row.pattern, "*") == 0);
    dsd_tg_policy_row_key key = {.table_index = 1, .kind = DSD_TG_POLICY_ROW_PATTERN};
    DSD_SNPRINTF(key.pattern, sizeof key.pattern, "%s", "*");
    uint64_t context = 0;
    unsigned int generation = 0;
    dsd_tg_policy_table_version(state, &context, &generation);
    rc |= expect_true(
        "catch-all record off",
        dsd_tg_policy_set_fields_key(state, context, generation, &key, &values, DSD_TG_POLICY_FIELD_RECORD) == 0);
    d = eval_record(opts, state, 1, 0, 999, 1);
    rc |= expect_record_blocked_only("the catch-all's own record=off still applies", &d);

    free_test_state(state);
    free(opts);
    return rc;
}

/* A call whose talkgroup a played file leaves out is one no row lists: no exact row, range or pattern that takes 0
   decides it, but the `*` row does (the last of two), a Hold misses it, and an allow list
   with no `*` row refuses it. Its radio is judged as any call's. A call to group 0 is still judged by 0's row. */
static int
test_unlisted_group_call(void) {
    dsd_state* state = calloc(1, sizeof(*state));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!state || !opts) {
        free(state);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    int rc = 0;
    dsd_tg_policy_entry entry;
    init_entry(&entry, 0, "B", "Zero", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("unlisted seed 0", dsd_tg_policy_append_exact(state, &entry) == 0);
    init_entry(&entry, 0, "B", "One digit", DSD_TG_POLICY_SOURCE_IMPORTED);
    entry.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(entry.pattern, sizeof entry.pattern, "%s", "x");
    rc |= expect_true("unlisted seed x", dsd_tg_policy_add_pattern_entry(state, &entry) == 0);

    dsd_tg_policy_decision d;
    rc |= expect_true("unlisted: evaluated",
                      dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, &d) == 0);
    rc |= expect_true("unlisted: no row that takes 0 is its", d.match == DSD_TG_POLICY_MATCH_NONE
                                                                  && d.block_reasons == 0U && d.audio_allowed
                                                                  && d.record_allowed && d.stream_allowed);
    (void)dsd_tg_policy_evaluate_group_call(opts, state, 0U, 1234U, 0, 0, &d);
    rc |= expect_true("group 0 is judged by its row", d.match == DSD_TG_POLICY_MATCH_EXACT && !d.audio_allowed);

    opts->trunk_use_allow_list = 1;
    (void)dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, &d);
    rc |= expect_true("unlisted: an allow list refuses it", d.block_reasons == DSD_TG_POLICY_BLOCK_ALLOWLIST);
    static const char* const k_names[] = {"Others before", "Others"};
    for (size_t i = 0; i < 2U; i++) {
        init_entry(&entry, 0, i == 0U ? "B" : "A", k_names[i], DSD_TG_POLICY_SOURCE_IMPORTED);
        entry.kind = DSD_TG_POLICY_ROW_PATTERN;
        DSD_SNPRINTF(entry.pattern, sizeof entry.pattern, "%s", "*");
        rc |= expect_true("unlisted seed catch-all", dsd_tg_policy_add_pattern_entry(state, &entry) == 0);
    }
    opts->record_unknown_only = 1;
    (void)dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, &d);
    rc |= expect_true("unlisted: the last catch-all row is its row, and knows it not",
                      d.match == DSD_TG_POLICY_MATCH_PATTERN && strcmp(d.name, "Others") == 0 && d.block_reasons == 0U
                          && d.record_allowed);
    dsd_tg_policy_decision group;
    (void)dsd_tg_policy_evaluate_group_call(opts, state, 999U, 1234U, 0, 0, &group);
    rc |= expect_true("unlisted: judged as a talkgroup no other row lists",
                      group.match == d.match && strcmp(group.name, d.name) == 0
                          && group.block_reasons == d.block_reasons);

    state->tg_hold = 4321U;
    (void)dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, &d);
    rc |= expect_true("unlisted: a Hold misses it", (d.block_reasons & DSD_TG_POLICY_BLOCK_HOLD) != 0U);
    state->tg_hold = 0U;
    rc |=
        expect_true("unlisted: a radio row installed", dsd_test_install_radio_policy(state, 1234U, "B", 1, 1, 1) == 0);
    (void)dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, &d);
    rc |= expect_true("unlisted: its radio is judged",
                      d.block_reasons == DSD_TG_POLICY_BLOCK_SOURCE && d.tg_audio_allowed && !d.audio_allowed);
    rc |= expect_true("unlisted: no decision to write",
                      dsd_tg_policy_evaluate_unlisted_group_call(opts, state, 1234U, 0, 0, NULL) == -1);

    free_test_state(state);
    free(opts);
    return rc;
}

/* A Record edit (issue #708) lands after a mode change in the same edit, and a row that does not listen records
   nothing whatever was asked. */
static int
test_set_fields_record(void) {
    int rc = 0;
    dsd_state* st = calloc(1, sizeof(*st));
    if (!st) {
        return 1;
    }
    dsd_tg_policy_entry value = {0}, row;
    DSD_SNPRINTF(value.mode, sizeof value.mode, "%s", "A");
    value.record = 0;
    rc |= expect_true(
        "record off with listening",
        dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_LISTEN | DSD_TG_POLICY_FIELD_RECORD) == 0);
    rc |= expect_true("record off kept after the mode re-derived it", dsd_tg_policy_entry_at(st, 0, &row)
                                                                          && strcmp(row.mode, "A") == 0 && row.audio
                                                                          && !row.record && row.stream);
    value.record = 1;
    rc |= expect_true("record alone", dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_RECORD) == 0);
    rc |= expect_true("record on", dsd_tg_policy_entry_at(st, 0, &row) && row.record);
    DSD_SNPRINTF(value.mode, sizeof value.mode, "%s", "B");
    rc |= expect_true(
        "record on with not tuned",
        dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_LISTEN | DSD_TG_POLICY_FIELD_RECORD) == 0);
    rc |= expect_true("a row not tuned records nothing", dsd_tg_policy_entry_at(st, 0, &row) && !row.record);
    DSD_SNPRINTF(value.mode, sizeof value.mode, "%s", "A");
    rc |= expect_true("listening again", dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_LISTEN) == 0);
    rc |= expect_true("listening again resets record on", dsd_tg_policy_entry_at(st, 0, &row) && row.record);
    value.record = 2;
    rc |= expect_true("record above 1 refused",
                      dsd_tg_policy_set_fields(st, 42, 42, &value, DSD_TG_POLICY_FIELD_RECORD) == 1);
    free_test_state(st);
    return rc;
}

/* Append a pattern row through the public API. */
static int
add_pattern_row(dsd_state* st, const char* pattern, const char* mode, const char* name) {
    dsd_tg_policy_entry e;
    init_entry(&e, 0, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED);
    e.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(e.pattern, sizeof(e.pattern), "%s", pattern);
    return dsd_tg_policy_add_pattern_entry(st, &e);
}

static int
add_range_row(dsd_state* st, uint32_t first, uint32_t last, const char* mode, const char* name) {
    dsd_tg_policy_entry e;
    init_entry(&e, first, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED);
    e.id_end = last;
    e.kind = DSD_TG_POLICY_ROW_RANGE;
    return dsd_tg_policy_add_range_entry(st, &e);
}

static int
add_exact_row(dsd_state* st, uint32_t id, const char* mode, const char* name) {
    dsd_tg_policy_entry e;
    init_entry(&e, id, mode, name, DSD_TG_POLICY_SOURCE_IMPORTED);
    return dsd_tg_policy_append_exact(st, &e);
}

/* The final reasons of supergroup @p sg's own group evaluation. */
static uint32_t
sg_final_reasons(const dsd_opts* opts, const dsd_state* st, uint32_t sg) {
    dsd_tg_policy_decision decision;
    if (dsd_tg_policy_evaluate_group_call(opts, st, sg, 1, 0, 0, &decision) != 0) {
        return UINT32_MAX;
    }
    return dsd_tg_policy_ota_final_reasons(st, &decision);
}

// A supergroup's final reasons: mode B/DE counts only from a row that knows the supergroup (an exact, range or digit
// pattern row), never from the `*` catch-all, which stands for "every other talkgroup" as an allow-list miss does. Call
// skip, session avoid and the encryption lockout stay final whichever row matched.
static int
test_ota_final_reasons_catch_all(void) {
    dsd_state* st = calloc(1, sizeof(*st));
    dsd_opts* opts = calloc(1, sizeof(*opts));
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    int rc = expect_true("final seed catch-all B", add_pattern_row(st, "*", "B", "EVERYONE-ELSE") == 0);
    rc |= expect_true("final seed member", add_exact_row(st, 123, "A", "MEMBER") == 0);
    rc |= expect_true("final seed exact SG B", add_exact_row(st, 9101, "B", "SG-EXACT") == 0);
    rc |= expect_true("final seed range SG B", add_range_row(st, 9200, 9210, "B", "SG-RANGE") == 0);
    rc |= expect_true("final seed pattern SG DE", add_pattern_row(st, "93xx", "DE", "SG-PATTERN") == 0);

    dsd_tg_policy_decision decision;
    rc |= expect_true("catch-all SG evaluates blocked",
                      dsd_tg_policy_evaluate_group_call(opts, st, 9100, 1, 0, 0, &decision) == 0
                          && (decision.block_reasons & DSD_TG_POLICY_BLOCK_MODE) && !decision.tune_allowed);
    rc |= expect_true("catch-all mode B is not final", sg_final_reasons(opts, st, 9100) == 0U);
    rc |= expect_true("exact SG mode B is final", sg_final_reasons(opts, st, 9101) == DSD_TG_POLICY_BLOCK_MODE);
    rc |= expect_true("range SG mode B is final", sg_final_reasons(opts, st, 9205) == DSD_TG_POLICY_BLOCK_MODE);
    rc |= expect_true("pattern SG mode DE is final", sg_final_reasons(opts, st, 9305) == DSD_TG_POLICY_BLOCK_MODE);

    rc |= expect_true("final skip catch-all SG",
                      dsd_tg_policy_call_skip_arm(st, 9102, 1, 0, dsd_decode_now_mono_s()) == 0);
    rc |= expect_true("skip on a catch-all SG stays final",
                      sg_final_reasons(opts, st, 9102) == DSD_TG_POLICY_BLOCK_CALL_SKIP);
    rc |= expect_true("final avoid catch-all SG", dsd_tg_policy_session_avoid_add(st, 9103) == 0);
    rc |= expect_true("avoid on a catch-all SG stays final",
                      sg_final_reasons(opts, st, 9103) == DSD_TG_POLICY_BLOCK_SESSION_AVOID);
    (void)dsd_enc_lockout_note(st, 9104, 1, 0x84, 4);
    rc |= expect_true("lockout on a catch-all SG stays final",
                      sg_final_reasons(opts, st, 9104) == DSD_TG_POLICY_BLOCK_ENC_LOCKOUT);
    rc |= expect_true("NULL decision has no final reasons", dsd_tg_policy_ota_final_reasons(st, NULL) == 0U);

    // dsd_tg_policy_apply_ota_final_blocks() merges the same reasons: the catch-all no longer mutes a listened member.
    dsd_tg_policy_decision member;
    rc |=
        expect_true("member evaluates allowed", dsd_tg_policy_evaluate_group_call(opts, st, 123, 1, 0, 0, &member) == 0
                                                    && member.tune_allowed && member.audio_allowed);
    rc |= expect_true("catch-all SG merges nothing into the member",
                      dsd_tg_policy_apply_ota_final_blocks(opts, st, 9100, 123, 1, &member) == 0 && member.tune_allowed
                          && member.audio_allowed && member.tg_audio_allowed && member.block_reasons == 0U);
    rc |= expect_true("exact SG mode B still merged",
                      dsd_tg_policy_apply_ota_final_blocks(opts, st, 9101, 123, 1, &member) == 1 && !member.tune_allowed
                          && !member.audio_allowed && (member.block_reasons & DSD_TG_POLICY_BLOCK_MODE));
    free_test_state(st);
    free(opts);
    return rc;
}

/* Whether the talkgroup lookup for @p id decides by @p match through the row named @p name. */
static int
group_row_is(const dsd_state* st, uint32_t id, dsd_tg_policy_match_type match, const char* name) {
    dsd_tg_policy_lookup lookup;
    dsd_tg_policy_lookup by_id;
    return dsd_tg_policy_lookup_group(st, id, &lookup) == 0 && lookup.match == match
           && strcmp(lookup.entry.name, name) == 0 && dsd_tg_policy_lookup_id(st, id, &by_id) == 0
           && by_id.match == match && strcmp(by_id.entry.name, name) == 0;
}

static dsd_tg_policy_match_type
group_match(const dsd_state* st, uint32_t id) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_group(st, id, &lookup) == 0 ? lookup.match : DSD_TG_POLICY_MATCH_NONE;
}

/* Exact (first row), then the narrowest range, then the most specific pattern: more literal digits, then no star,
 * then the last row. */
static int
test_pattern_precedence(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    dsd_tg_policy_decision d;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    rc |= expect_true("add 1*", add_pattern_row(st, "1*", "A", "Org1") == 0);
    rc |= expect_true("add 12*", add_pattern_row(st, "12*", "B", "Org12") == 0);
    rc |= expect_true("add 1200-1299", add_range_row(st, 1200, 1299, "A", "R") == 0);
    rc |= expect_true("add 1234", add_exact_row(st, 1234, "A", "E") == 0);
    rc |= expect_true("exact beats range and patterns", group_row_is(st, 1234, DSD_TG_POLICY_MATCH_EXACT, "E"));
    rc |= expect_true("range beats patterns", group_row_is(st, 1250, DSD_TG_POLICY_MATCH_RANGE, "R"));
    rc |= expect_true("more literal digits win", group_row_is(st, 1290000, DSD_TG_POLICY_MATCH_PATTERN, "Org12"));
    rc |= expect_true("only the wider pattern matches", group_row_is(st, 1500, DSD_TG_POLICY_MATCH_PATTERN, "Org1"));
    rc |= expect_true("no row matches", group_match(st, 2000) == DSD_TG_POLICY_MATCH_NONE);
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 1290000, 7, 0, 0, &d);
    rc |= expect_true("pattern mode B blocks", d.tune_allowed == 0 && (d.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0
                                                   && d.match == DSD_TG_POLICY_MATCH_PATTERN
                                                   && strcmp(d.name, "Org12") == 0);
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 1500, 7, 0, 0, &d);
    rc |= expect_true("pattern mode A admits", d.tune_allowed == 1 && d.match == DSD_TG_POLICY_MATCH_PATTERN);

    // At equal literal digits a pattern without a star beats one with a star, wherever it is listed.
    rc |= expect_true("add 1xx", add_pattern_row(st, "1xx", "A", "Hundreds") == 0);
    rc |= expect_true("add later 1*", add_pattern_row(st, "1*", "A", "Org1-late") == 0);
    rc |= expect_true("no star beats star", group_row_is(st, 150, DSD_TG_POLICY_MATCH_PATTERN, "Hundreds"));
    free_test_state(st);

    // Equally specific patterns: the last row wins, in either order.
    for (int order = 0; order < 2; ++order) {
        st = (dsd_state*)calloc(1, sizeof(*st));
        if (!st) {
            return 1;
        }
        rc |= expect_true("add first tie", add_pattern_row(st, order ? "5*x" : "5x*", "A", order ? "P2" : "P1") == 0);
        rc |= expect_true("add second tie", add_pattern_row(st, order ? "5x*" : "5*x", "A", order ? "P1" : "P2") == 0);
        rc |= expect_true("equal specificity: last row wins",
                          group_row_is(st, 55, DSD_TG_POLICY_MATCH_PATTERN, order ? "P1" : "P2"));
        free_test_state(st);
    }

    // A learned alias exact row never hides a pattern for a talkgroup, but labels keep reading exact rows only.
    st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        return 1;
    }
    dsd_tg_policy_entry alias;
    char mode[8];
    char name[50];
    rc |= expect_true("add 7xx", add_pattern_row(st, "7xx", "B", "Sevens") == 0);
    init_entry(&alias, 750, "D", "Radio 750", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias under pattern", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    dsd_tg_policy_lookup lookup;
    rc |= expect_true("talkgroup lookup skips alias", dsd_tg_policy_lookup_group(st, 750, &lookup) == 0
                                                          && lookup.match == DSD_TG_POLICY_MATCH_PATTERN
                                                          && strcmp(lookup.entry.name, "Sevens") == 0);
    rc |= expect_true("pattern gives no label",
                      dsd_tg_policy_lookup_label(st, 760, mode, sizeof(mode), name, sizeof(name)) == 0);
    rc |= expect_true("private call reads exact rows only",
                      dsd_tg_policy_evaluate_private_call(&opts, st, 760, 9, 0, 0, &d) == 0
                          && d.match == DSD_TG_POLICY_MATCH_NONE && d.tune_allowed == 1);
    free_test_state(st);
    return rc;
}

/* Whether the talkgroup label for @p id is @p want_name in mode @p want_mode (issue #773 D4). */
static int
group_label_is(const dsd_state* st, uint32_t id, const char* want_mode, const char* want_name) {
    char mode[8] = "x";
    char name[50] = "x";
    return dsd_tg_policy_lookup_group_label(st, id, mode, sizeof(mode), name, sizeof(name)) == 1
           && strcmp(mode, want_mode) == 0 && strcmp(name, want_name) == 0;
}

/* Whether talkgroup @p id has no label, with both outputs cleared. */
static int
group_label_is_none(const dsd_state* st, uint32_t id) {
    char mode[8] = "x";
    char name[50] = "x";
    return dsd_tg_policy_lookup_group_label(st, id, mode, sizeof(mode), name, sizeof(name)) == 0 && mode[0] == '\0'
           && name[0] == '\0';
}

/* A talkgroup's label is the name of the row that decides it: the exact row, else the narrowest range, else the most
 * specific pattern. A deciding row without a name labels nothing; no wider row lends it one. */
static int
test_group_label_from_range_and_pattern(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    char mode[8];
    char name[50];
    if (!st) {
        return 1;
    }
    rc |= expect_true("no policy, no label", group_label_is_none(st, 1250));
    rc |= expect_true("add 1200-1299", add_range_row(st, 1200, 1299, "A", "Ops") == 0);
    rc |= expect_true("add 1240-1249", add_range_row(st, 1240, 1249, "B", "Ops Narrow") == 0);
    rc |= expect_true("add 13xx", add_pattern_row(st, "13xx", "DE", "Thirteens") == 0);
    rc |= expect_true("add 1234 exact", add_exact_row(st, 1234, "A", "Exact") == 0);
    rc |= expect_true("add unnamed 1260", add_exact_row(st, 1260, "B", "") == 0);
    rc |= expect_true("add unnamed 1270-1279", add_range_row(st, 1270, 1279, "A", "") == 0);
    rc |= expect_true("exact row labels", group_label_is(st, 1234, "A", "Exact"));
    rc |= expect_true("range row labels", group_label_is(st, 1250, "A", "Ops"));
    rc |= expect_true("narrowest range labels", group_label_is(st, 1245, "B", "Ops Narrow"));
    rc |= expect_true("pattern row labels", group_label_is(st, 1350, "DE", "Thirteens"));
    rc |= expect_true("unnamed exact row labels nothing", group_label_is_none(st, 1260));
    rc |= expect_true("unnamed narrow range labels nothing", group_label_is_none(st, 1275));
    rc |= expect_true("no row, no label", group_label_is_none(st, 2000));
    rc |= expect_true("NULL outputs still answer",
                      dsd_tg_policy_lookup_group_label(st, 1250, NULL, 0, NULL, 0) == 1
                          && dsd_tg_policy_lookup_group_label(NULL, 1250, NULL, 0, NULL, 0) == 0);
    /* The exact-only label keeps its meaning (the radio-side fallback of dsd_source_label_lookup()). */
    rc |= expect_true("exact label ignores the range",
                      dsd_tg_policy_lookup_label(st, 1250, mode, sizeof(mode), name, sizeof(name)) == 0);
    free_test_state(st);
    return rc;
}

/* B10: a learned alias names a radio, never a talkgroup. Under a range the range labels the talkgroup; an ID held only
 * by an alias has no talkgroup label; the radio-side exact label still reads the alias. */
static int
test_alias_never_labels_talkgroup(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry alias;
    char mode[8];
    char name[50];
    if (!st) {
        return 1;
    }
    rc |= expect_true("add 1200-1299", add_range_row(st, 1200, 1299, "A", "Ops") == 0);
    init_entry(&alias, 1250, "D", "Radio 1250", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias 1250", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    init_entry(&alias, 5000, "D", "Radio 5000", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn alias 5000", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    init_entry(&alias, 5001, "D", "Persisted 5001", DSD_TG_POLICY_SOURCE_IMPORTED);
    rc |= expect_true("persisted alias 5001", dsd_tg_policy_append_exact(st, &alias) == 0);
    rc |= expect_true("range labels the talkgroup under an alias", group_label_is(st, 1250, "A", "Ops"));
    rc |= expect_true("alias-only ID has no talkgroup label", group_label_is_none(st, 5000));
    rc |= expect_true("persisted alias has no talkgroup label", group_label_is_none(st, 5001));
    rc |= expect_true("radio-side label still reads the alias",
                      dsd_tg_policy_lookup_label(st, 1250, mode, sizeof(mode), name, sizeof(name)) == 1
                          && strcmp(name, "Radio 1250") == 0);
    free_test_state(st);
    return rc;
}

/* `*` is the documented catch-all: under it a more specific row decides, and with the allow list it lists every ID. */
static int
test_catch_all_star(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    dsd_tg_policy_decision d;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.trunk_tune_group_calls = 1;
    rc |= expect_true("add *", add_pattern_row(st, "*", "B", "Everything") == 0);
    rc |= expect_true("add 1xxx", add_pattern_row(st, "1xxx", "A", "Thousands") == 0);
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 1500, 7, 0, 0, &d);
    rc |= expect_true("1xxx admits 1500", d.tune_allowed == 1 && strcmp(d.name, "Thousands") == 0);
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 5, 7, 0, 0, &d);
    rc |= expect_true("* blocks 5", d.tune_allowed == 0 && (d.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0
                                        && strcmp(d.name, "Everything") == 0);
    opts.trunk_use_allow_list = 1;
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 1500, 7, 0, 0, &d);
    rc |= expect_true("pattern row lists its IDs",
                      d.tune_allowed == 1 && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) == 0);
    free_test_state(st);

    st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        return 1;
    }
    rc |= expect_true("add * listening", add_pattern_row(st, "*", "A", "All") == 0);
    static const uint32_t ids[] = {0u, 1u, 77u, 1000000000u, 4294967295u};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        (void)dsd_tg_policy_evaluate_group_call(&opts, st, ids[i], 7, 0, 0, &d);
        rc |= expect_true("* with the allow list lists every ID",
                          d.tune_allowed == 1 && d.match == DSD_TG_POLICY_MATCH_PATTERN
                              && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) == 0);
    }
    free_test_state(st);
    return rc;
}

/* A list without pattern rows decides exactly as before patterns existed, and keeps the no-pattern fast path. */
static int
test_legacy_list_unchanged(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    dsd_tg_policy_entry e;
    dsd_tg_policy_decision d;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    rc |= expect_true("legacy exact", add_exact_row(st, 100, "A", "Dispatch") == 0);
    rc |= expect_true("legacy duplicate", add_exact_row(st, 100, "B", "Shadowed") == 0);
    rc |= expect_true("legacy blocked", add_exact_row(st, 200, "B", "Blocked") == 0);
    rc |= expect_true("legacy wide range", add_range_row(st, 1000, 1999, "A", "Wide") == 0);
    rc |= expect_true("legacy narrow range", add_range_row(st, 1500, 1599, "B", "Narrow") == 0);
    rc |= expect_true("legacy tie first", add_range_row(st, 3000, 3009, "A", "TieFirst") == 0);
    rc |= expect_true("legacy tie last", add_range_row(st, 3000, 3009, "B", "TieLast") == 0);
    init_entry(&e, 1700, "D", "Radio", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("legacy alias", dsd_tg_policy_learn_exact(st, &e) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("legacy list has no pattern rows", dsd_tg_policy_pattern_count(st) == 0);

    static const struct {
        uint32_t id;
        dsd_tg_policy_match_type match;
        const char* name;
        int tune;
    } table[] = {
        {100, DSD_TG_POLICY_MATCH_EXACT, "Dispatch", 1}, {200, DSD_TG_POLICY_MATCH_EXACT, "Blocked", 0},
        {1001, DSD_TG_POLICY_MATCH_RANGE, "Wide", 1},    {1550, DSD_TG_POLICY_MATCH_RANGE, "Narrow", 0},
        {1700, DSD_TG_POLICY_MATCH_RANGE, "Wide", 1},    {3005, DSD_TG_POLICY_MATCH_RANGE, "TieLast", 0},
        {5000, DSD_TG_POLICY_MATCH_NONE, "", 1},         {0, DSD_TG_POLICY_MATCH_NONE, "", 1},
    };

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        (void)dsd_tg_policy_evaluate_group_call(&opts, st, table[i].id, 7, 0, 0, &d);
        rc |= expect_true("legacy decision", d.match == table[i].match && strcmp(d.name, table[i].name) == 0
                                                 && d.tune_allowed == table[i].tune);
    }
    opts.trunk_use_allow_list = 1;
    (void)dsd_tg_policy_evaluate_group_call(&opts, st, 5000, 7, 0, 0, &d);
    rc |= expect_true("legacy allow list still blocks unlisted",
                      d.tune_allowed == 0 && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0);
    free_test_state(st);
    return rc;
}

static int
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return 1;
    }
    const int failed = DSD_FPRINTF(fp, "%s", text) < 0;
    return (fclose(fp) != 0 || failed) ? 1 : 0;
}

/* Import a list with pattern rows, edit it, write it back and reload: kinds, canonical texts and the extended header
 * survive. */
static int
test_pattern_row_rewrite_round_trip(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_state* loaded = (dsd_state*)calloc(1, sizeof(*loaded));
    char path[] = "dsd-neo-test-tg-pattern-XXXXXX";
    char l1[256];
    char l2[256];
    char l3[256];
    dsd_tg_policy_entry row;
    if (!opts || !st || !loaded) {
        free(opts);
        free_test_state(st);
        free_test_state(loaded);
        return 1;
    }
    int fd = dsd_mkstemp(path);
    if (fd < 0) {
        free(opts);
        free_test_state(st);
        free_test_state(loaded);
        return 1;
    }
    (void)dsd_close(fd);
    rc |= expect_true("write pattern list", write_text(path, "id,mode,name,priority,preempt,audio,record,stream,tags\n"
                                                             "1XXX,A,Thousands,5,true,on,on,on,FIRE\n"
                                                             "**05,B,Ends05,,,,,,\n"
                                                             "1200-1299,A,Range,,,,,,\n"
                                                             "42,A,Exact,,,,,,\n")
                                                == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("import pattern list", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("pattern rows counted", dsd_tg_policy_pattern_count(st) == 2);
    rc |= expect_true("edit pattern row by index", dsd_tg_policy_set_mode_at(st, 0, "B") == 0);
    rc |= expect_true("rewrite pattern list", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("read rewritten pattern list",
                      read_file_lines(path, l1, sizeof(l1), l2, sizeof(l2), l3, sizeof(l3)) == 0);
    rc |= expect_true("extended header kept",
                      strcmp(l1, "id,mode,name,priority,preempt,audio,record,stream,tags\n") == 0);
    rc |= expect_true("canonical pattern written", strcmp(l2, "1xxx,B,Thousands,5,true,off,off,off,FIRE\n") == 0);
    rc |= expect_true("collapsed star written", strcmp(l3, "*05,B,Ends05,0,false,off,off,off,\n") == 0);
    rc |= expect_true("reload rewritten pattern list", dsd_tg_policy_reload_group_file(opts, loaded) == 0);
    rc |= expect_true("reloaded row count", dsd_tg_policy_entry_count(loaded) == 4);
    rc |= expect_true("reloaded pattern row", dsd_tg_policy_entry_at(loaded, 0, &row) == 1
                                                  && row.kind == DSD_TG_POLICY_ROW_PATTERN
                                                  && strcmp(row.pattern, "1xxx") == 0 && row.id_start == 0
                                                  && row.id_end == 0 && strcmp(row.mode, "B") == 0 && row.priority == 5
                                                  && row.preempt == 1 && strcmp(row.tags, "FIRE") == 0);
    rc |= expect_true("reloaded second pattern", dsd_tg_policy_entry_at(loaded, 1, &row) == 1
                                                     && row.kind == DSD_TG_POLICY_ROW_PATTERN
                                                     && strcmp(row.pattern, "*05") == 0);
    rc |= expect_true("reloaded range row", dsd_tg_policy_entry_at(loaded, 2, &row) == 1
                                                && row.kind == DSD_TG_POLICY_ROW_RANGE && row.pattern[0] == '\0'
                                                && row.id_start == 1200 && row.id_end == 1299);
    rc |= expect_true("reloaded exact row", dsd_tg_policy_entry_at(loaded, 3, &row) == 1
                                                && row.kind == DSD_TG_POLICY_ROW_EXACT && row.pattern[0] == '\0'
                                                && row.id_start == 42);
    rc |= expect_true("reloaded patterns counted", dsd_tg_policy_pattern_count(loaded) == 2);
    rc |= expect_true("reloaded pattern decides", group_row_is(loaded, 1906, DSD_TG_POLICY_MATCH_PATTERN, "Thousands"));
    (void)remove(path);
    free(opts);
    free_test_state(st);
    free_test_state(loaded);
    return rc;
}

/* Edits by bounds never address a pattern row through its placeholder 0/0 bounds, and bad pattern rows are refused. */
static int
test_bounds_edits_skip_pattern_rows(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry e;
    dsd_tg_policy_entry row;
    if (!st) {
        return 1;
    }
    rc |= expect_true("add pattern", add_pattern_row(st, "1xxx", "A", "Thousands") == 0);
    rc |= expect_true("remove ID 0 finds no row", dsd_tg_policy_remove_bounds(st, 0, 0) == 1);
    rc |= expect_true("set mode of ID 0 appends exact", dsd_tg_policy_set_mode(st, 0, 0, "B") == 0);
    rc |= expect_true("pattern row untouched", dsd_tg_policy_entry_at(st, 0, &row) == 1
                                                   && row.kind == DSD_TG_POLICY_ROW_PATTERN
                                                   && strcmp(row.mode, "A") == 0);
    rc |=
        expect_true("exact 0 appended", dsd_tg_policy_entry_at(st, 1, &row) == 1 && row.kind == DSD_TG_POLICY_ROW_EXACT
                                            && row.id_start == 0 && strcmp(row.mode, "B") == 0);
    rc |= expect_true("remove exact 0", dsd_tg_policy_remove_bounds(st, 0, 0) == 0);
    rc |= expect_true("pattern row kept", dsd_tg_policy_entry_count(st) == 1 && dsd_tg_policy_pattern_count(st) == 1);

    rc |= expect_true("leading zero pattern refused", add_pattern_row(st, "05x", "A", "Bad") == 1);
    rc |= expect_true("unmatchable pattern refused", add_pattern_row(st, "5xxxxxxxxx", "A", "Bad") == 1);
    rc |= expect_true("exact text refused as pattern", add_pattern_row(st, "123", "A", "Bad") == 1);
    init_entry(&e, 7, "A", "Bounds", DSD_TG_POLICY_SOURCE_IMPORTED);
    e.kind = DSD_TG_POLICY_ROW_PATTERN;
    DSD_SNPRINTF(e.pattern, sizeof(e.pattern), "%s", "7x");
    rc |= expect_true("pattern row with bounds refused", dsd_tg_policy_add_pattern_entry(st, &e) == 1);
    rc |= expect_true("pattern kind refused as exact", dsd_tg_policy_append_exact(st, &e) == 1);
    rc |= expect_true("pattern kind refused as range", dsd_tg_policy_add_range_entry(st, &e) == 1);
    e.id_start = e.id_end = 0;
    rc |= expect_true("non-canonical text stored canonically", dsd_tg_policy_add_pattern_entry(st, &e) == 0
                                                                   && dsd_tg_policy_entry_at(st, 1, &row) == 1
                                                                   && strcmp(row.pattern, "7x") == 0);
    rc |= expect_true("only valid rows added",
                      dsd_tg_policy_entry_count(st) == 2 && dsd_tg_policy_pattern_count(st) == 2);
    free_test_state(st);
    return rc;
}

/* A pattern row reaches frontend snapshots and a scan row's own group list with its kind and text. */
static int
test_pattern_survives_snapshot_and_scan_context(void) {
    int rc = 0;
    dsd_state* live = (dsd_state*)calloc(1, sizeof(*live));
    dsd_state* published = (dsd_state*)calloc(1, sizeof(*published));
    dsd_state* consumer = (dsd_state*)calloc(1, sizeof(*consumer));
    char path[] = "dsd-neo-test-tg-pattern-scan-XXXXXX";
    dsd_tg_policy_entry row;
    dsd_scan_row_profile profile = {0};
    if (!live || !published || !consumer) {
        rc = 1;
        goto done;
    }
    rc |= expect_true("live pattern", add_pattern_row(live, "12*", "B", "Twelve") == 0);
    rc |= expect_true("publish pattern", dsd_tg_policy_copy_snapshot(published, live) == 0);
    rc |= expect_true("consume pattern", dsd_tg_policy_copy_snapshot(consumer, published) == 0);
    rc |= expect_true("snapshot keeps pattern row", dsd_tg_policy_entry_at(consumer, 0, &row) == 1
                                                        && row.kind == DSD_TG_POLICY_ROW_PATTERN
                                                        && strcmp(row.pattern, "12*") == 0);
    rc |= expect_true("snapshot counts patterns", dsd_tg_policy_pattern_count(consumer) == 1);
    rc |=
        expect_true("snapshot pattern decides", group_row_is(consumer, 1290000, DSD_TG_POLICY_MATCH_PATTERN, "Twelve"));

    int fd = dsd_mkstemp(path);
    if (fd < 0) {
        rc = 1;
        goto done;
    }
    (void)dsd_close(fd);
    rc |= expect_true("write scan row list", write_text(path, "id,mode,name\n5xx,A,Row Fives\n") == 0);
    rc |= expect_true("load scan row list", dsd_tg_policy_load(path, &profile.groups) == 0);
    (void)remove(path);
    profile.values.present = DSD_SCAN_OPT_GROUP;
    rc |= expect_true("reserve scan groups", dsd_scan_groups_begin(live) == 0);
    dsd_scan_groups_enter(live, &profile);
    rc |= expect_true("scan row pattern decides", group_row_is(live, 512, DSD_TG_POLICY_MATCH_PATTERN, "Row Fives"));
    rc |= expect_true("scan row hides the baseline pattern", group_match(live, 1290000) == DSD_TG_POLICY_MATCH_NONE);
    rc |= expect_true("publish scan row", dsd_tg_policy_copy_snapshot(published, live) == 0);
    rc |= expect_true("scan row snapshot keeps pattern", dsd_tg_policy_entry_at(published, 0, &row) == 1
                                                             && row.kind == DSD_TG_POLICY_ROW_PATTERN
                                                             && strcmp(row.pattern, "5xx") == 0);
    dsd_scan_groups_leave(live);
    rc |= expect_true("baseline pattern back after leave",
                      group_row_is(live, 1290000, DSD_TG_POLICY_MATCH_PATTERN, "Twelve"));
done:
    dsd_tg_policy_release(profile.groups);
    free_test_state(live);
    free_test_state(published);
    free_test_state(consumer);
    return rc;
}

static dsd_tg_policy_row_key
row_key(int32_t index, uint8_t kind, uint32_t first, uint32_t last, const char* pattern) {
    dsd_tg_policy_row_key key;
    DSD_MEMSET(&key, 0, sizeof(key));
    key.table_index = index;
    key.kind = kind;
    key.id_start = first;
    key.id_end = last;
    DSD_SNPRINTF(key.pattern, sizeof(key.pattern), "%s", pattern ? pattern : "");
    return key;
}

/* B14: a row token edits the row it names, even when an identical row precedes it (bounds alone address the first). */
static int
test_row_token_edits_the_addressed_duplicate(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry values;
    dsd_tg_policy_entry row;
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st) {
        return 1;
    }
    rc |= expect_true("first duplicate range", add_range_row(st, 100, 199, "A", "First") == 0);
    rc |= expect_true("second duplicate range", add_range_row(st, 100, 199, "A", "Second") == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    const dsd_tg_policy_row_key second = row_key(1, DSD_TG_POLICY_ROW_RANGE, 100, 199, NULL);
    DSD_MEMSET(&values, 0, sizeof(values));
    DSD_SNPRINTF(values.name, sizeof(values.name), "%s", "Edited");
    DSD_SNPRINTF(values.mode, sizeof(values.mode), "%s", "B");
    rc |= expect_true("edit the second duplicate by token",
                      dsd_tg_policy_set_fields_key(st, context, generation, &second, &values,
                                                   DSD_TG_POLICY_FIELD_NAME | DSD_TG_POLICY_FIELD_LISTEN)
                          == 0);
    rc |= expect_true("first duplicate untouched", dsd_tg_policy_entry_at(st, 0, &row) == 1
                                                       && strcmp(row.name, "First") == 0 && strcmp(row.mode, "A") == 0);
    rc |= expect_true("second duplicate edited", dsd_tg_policy_entry_at(st, 1, &row) == 1
                                                     && strcmp(row.name, "Edited") == 0 && strcmp(row.mode, "B") == 0);
    rc |= expect_true("the last duplicate decides the tie", group_row_is(st, 150, DSD_TG_POLICY_MATCH_RANGE, "Edited"));

    dsd_tg_policy_table_version(st, &context, &generation);
    rc |= expect_true("token of the wrong kind refused",
                      dsd_tg_policy_remove_key(st, context, generation,
                                               &(dsd_tg_policy_row_key){1, DSD_TG_POLICY_ROW_EXACT, 100, 199, ""})
                          == 1);
    rc |= expect_true("token past the table refused",
                      dsd_tg_policy_remove_key(st, context, generation,
                                               &(dsd_tg_policy_row_key){2, DSD_TG_POLICY_ROW_RANGE, 100, 199, ""})
                          == 1);
    rc |= expect_true("remove the second duplicate by token",
                      dsd_tg_policy_remove_key(st, context, generation, &second) == 0);
    rc |= expect_true("only the first duplicate left", dsd_tg_policy_entry_count(st) == 1
                                                           && dsd_tg_policy_entry_at(st, 0, &row) == 1
                                                           && strcmp(row.name, "First") == 0);
    free_test_state(st);
    return rc;
}

/* A token captured before a reload is stale: nothing changes, even though the reloaded list has a row at that index
 * with the same bounds. */
static int
test_row_token_stale_after_reload(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    char path[] = "dsd-neo-test-tg-token-reload-XXXXXX";
    dsd_tg_policy_entry values;
    dsd_tg_policy_entry row;
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st || !opts) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    int fd = dsd_mkstemp(path);
    if (fd < 0) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    (void)dsd_close(fd);
    DSD_SNPRINTF(opts->group_in_file, sizeof(opts->group_in_file), "%s", path);
    rc |= expect_true("write list", write_text(path, "id,mode,name\n100-199,A,Range\n12*,A,Twelve\n") == 0);
    rc |= expect_true("load list", dsd_tg_policy_reload_group_file(opts, st) == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    const dsd_tg_policy_row_key range = row_key(0, DSD_TG_POLICY_ROW_RANGE, 100, 199, NULL);
    const dsd_tg_policy_row_key pattern = row_key(1, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12*");
    rc |= expect_true("reload list", dsd_tg_policy_reload_group_file(opts, st) == 0);
    DSD_MEMSET(&values, 0, sizeof(values));
    DSD_SNPRINTF(values.name, sizeof(values.name), "%s", "Stale");
    rc |= expect_true("stale range token refused",
                      dsd_tg_policy_set_fields_key(st, context, generation, &range, &values, DSD_TG_POLICY_FIELD_NAME)
                          == 1);
    rc |= expect_true("stale pattern token refused",
                      dsd_tg_policy_set_fields_key(st, context, generation, &pattern, &values, DSD_TG_POLICY_FIELD_NAME)
                          == 1);
    rc |= expect_true("stale remove refused", dsd_tg_policy_remove_key(st, context, generation, &range) == 1);
    rc |= expect_true("stale bounds-only edit refused",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){-1, DSD_TG_POLICY_ROW_RANGE, 100, 199, ""},
                                                   &values, DSD_TG_POLICY_FIELD_NAME)
                          == 1);
    rc |=
        expect_true("nothing changed", dsd_tg_policy_entry_count(st) == 2 && dsd_tg_policy_entry_at(st, 0, &row) == 1
                                           && strcmp(row.name, "Range") == 0 && dsd_tg_policy_entry_at(st, 1, &row) == 1
                                           && strcmp(row.name, "Twelve") == 0);
    (void)remove(path);
    free_test_state(st);
    free(opts);
    return rc;
}

/* B14: a captured selection may name a listed range that starts at 0. */
static int
test_selection_accepts_zero_start_range(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry row;
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st) {
        return 1;
    }
    rc |= expect_true("zero-start range", add_range_row(st, 0, 99, "A", "Low") == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_selection selection = {0, 0, 99, DSD_TG_POLICY_ROW_RANGE, ""};
    rc |= expect_true("zero-start listed row toggles",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &selection, 1, 0) == 0);
    rc |=
        expect_true("zero-start row not tuned", dsd_tg_policy_entry_at(st, 0, &row) == 1 && strcmp(row.mode, "B") == 0);
    free_test_state(st);
    return rc;
}

/* A pattern row is edited, toggled and removed by its token, never by its placeholder bounds; removing it clears the
 * pattern fast path again. */
static int
test_pattern_row_edit_remove(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    dsd_tg_policy_entry values;
    dsd_tg_policy_entry row;
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st) {
        return 1;
    }
    rc |= expect_true("exact row", add_exact_row(st, 5, "A", "Five") == 0);
    rc |= expect_true("pattern row", add_pattern_row(st, "12*", "A", "Twelve") == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    DSD_MEMSET(&values, 0, sizeof(values));
    DSD_SNPRINTF(values.name, sizeof(values.name), "%s", "Twelves");
    DSD_SNPRINTF(values.tags, sizeof(values.tags), "%s", "FIRE");
    DSD_SNPRINTF(values.mode, sizeof(values.mode), "%s", "B");
    values.priority = 40;
    values.preempt = 1;
    const uint32_t all = DSD_TG_POLICY_FIELD_NAME | DSD_TG_POLICY_FIELD_TAGS | DSD_TG_POLICY_FIELD_LISTEN
                         | DSD_TG_POLICY_FIELD_PRIORITY | DSD_TG_POLICY_FIELD_PREEMPT;
    rc |= expect_true("wrong pattern text refused",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){1, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "13*"},
                                                   &values, all)
                          == 1);
    rc |= expect_true("pattern token without an index refused",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){-1, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12*"},
                                                   &values, all)
                          == 1);
    rc |= expect_true("non-canonical token text addresses the row",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){1, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12**"},
                                                   &values, all)
                          == 0);
    rc |= expect_true("pattern row edited",
                      dsd_tg_policy_entry_at(st, 1, &row) == 1 && row.kind == DSD_TG_POLICY_ROW_PATTERN
                          && strcmp(row.pattern, "12*") == 0 && strcmp(row.name, "Twelves") == 0
                          && strcmp(row.tags, "FIRE") == 0 && strcmp(row.mode, "B") == 0 && row.priority == 40
                          && row.preempt == 1 && row.id_start == 0 && row.id_end == 0);
    rc |= expect_true("exact row untouched", dsd_tg_policy_entry_at(st, 0, &row) == 1 && strcmp(row.name, "Five") == 0);

    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_selection selection = {1, 0, 0, DSD_TG_POLICY_ROW_PATTERN, "12*"};
    rc |= expect_true("selection names the pattern row",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &selection, 1, 1) == 0);
    rc |= expect_true("pattern row listening", dsd_tg_policy_entry_at(st, 1, &row) == 1 && strcmp(row.mode, "A") == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_selection wrong = {1, 0, 0, DSD_TG_POLICY_ROW_PATTERN, "1xxx"};
    rc |= expect_true("selection with another pattern refused",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &wrong, 1, 0) == 1);
    dsd_tg_policy_selection heard = {-1, 0, 0, DSD_TG_POLICY_ROW_PATTERN, "12*"};
    rc |= expect_true("heard-only pattern selection refused",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &heard, 1, 0) == 1);

    rc |= expect_true("remove the pattern row by token",
                      dsd_tg_policy_remove_key(st, context, generation,
                                               &(dsd_tg_policy_row_key){1, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12*"})
                          == 0);
    rc |= expect_true("pattern fast path back on",
                      dsd_tg_policy_pattern_count(st) == 0 && dsd_tg_policy_entry_count(st) == 1);
    rc |= expect_true("pattern no longer matches", group_match(st, 1234) == DSD_TG_POLICY_MATCH_NONE);
    free_test_state(st);
    return rc;
}

/* Session avoids under a pattern row are counted by the matcher. */
static int
test_session_avoid_count_pattern(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        return 1;
    }
    rc |= expect_true("pattern row", add_pattern_row(st, "12*", "A", "Twelve") == 0);
    rc |= expect_true("avoid 12", dsd_tg_policy_session_avoid_add(st, 12) == 0);
    rc |= expect_true("avoid 1234", dsd_tg_policy_session_avoid_add(st, 1234) == 0);
    rc |= expect_true("avoid 2123", dsd_tg_policy_session_avoid_add(st, 2123) == 0);
    rc |= expect_true("matched avoids counted", dsd_tg_policy_session_avoid_count_pattern(st, "12*") == 2);
    rc |= expect_true("invalid pattern counts nothing", dsd_tg_policy_session_avoid_count_pattern(st, "05x") == 0);
    rc |= expect_true("NULL pattern counts nothing", dsd_tg_policy_session_avoid_count_pattern(st, NULL) == 0);
    free_test_state(st);
    return rc;
}

/* B9: an endpoint ID of 0 is unknown, never an ID. A `0` row (B, A, priority 90) neither blocks, admits nor
 * prioritises a private call that names only one party; private-call vs private-grant admission is unchanged. */
static int
test_unknown_private_endpoints(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    dsd_tg_policy_decision d;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_private_calls = 1;
    opts.trunk_tune_group_calls = 1;

    rc |= expect_true("zero row B", add_exact_row(st, 0, "B", "Zero") == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("src 0 ignores a B row", d.tune_allowed && d.audio_allowed && d.block_reasons == 0u
                                                   && d.match == DSD_TG_POLICY_MATCH_NONE);
    dsd_tg_policy_evaluate_private_call(&opts, st, 7, 0, 0, 0, &d);
    rc |= expect_true("dst 0 ignores a B row", d.tune_allowed && d.audio_allowed && d.block_reasons == 0u
                                                   && d.match == DSD_TG_POLICY_MATCH_NONE);
    dsd_tg_policy_evaluate_private_grant(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("grant src 0 ignores a B row", d.tune_allowed && d.block_reasons == 0u);

    dsd_tg_policy_entry values;
    DSD_MEMSET(&values, 0, sizeof values);
    DSD_SNPRINTF(values.mode, sizeof values.mode, "%s", "A");
    values.priority = 90;
    rc |= expect_true(
        "zero row A priority 90",
        dsd_tg_policy_set_fields(st, 0, 0, &values, DSD_TG_POLICY_FIELD_LISTEN | DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("src 0 takes no priority",
                      d.tune_allowed && d.priority == 0 && d.match == DSD_TG_POLICY_MATCH_NONE && d.name[0] == '\0');
    dsd_tg_policy_evaluate_private_call(&opts, st, 7, 0, 0, 0, &d);
    rc |= expect_true("dst 0 takes no priority", d.tune_allowed && d.priority == 0);

    opts.trunk_use_allow_list = 1;
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("-W: src 0 never admits a private call",
                      !d.tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0u);
    dsd_tg_policy_evaluate_private_call(&opts, st, 7, 0, 0, 0, &d);
    rc |= expect_true("-W: dst 0 never admits a private call",
                      !d.tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0u);
    dsd_tg_policy_evaluate_private_grant(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("-W: an unlisted private grant still tunes", d.tune_allowed && d.block_reasons == 0u);

    rc |= expect_true("listed radio 5", add_exact_row(st, 5, "A", "Five") == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 5, 0, 0, &d);
    rc |= expect_true("-W: a listed known party still admits",
                      d.tune_allowed && d.match == DSD_TG_POLICY_MATCH_EXACT && strcmp(d.name, "Five") == 0);
    rc |= expect_true("radio 6 blocked", add_exact_row(st, 6, "B", "Six") == 0);
    dsd_tg_policy_evaluate_private_grant(&opts, st, 0, 6, 0, 0, &d);
    rc |= expect_true("grant naming a blocked known party is refused",
                      !d.tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_MODE) != 0u);
    free_test_state(st);
    return rc;
}

/* The followed calls' priority refresh uses the evaluators' lookups: a pattern row's edited priority reaches a group
 * call (dwell and preemption cooldown ages unchanged) and a private call with source 0 ignores a `0` row. */
static int
test_priority_refresh_pattern_and_unknown(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "750", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    rc |= expect_true("pattern row", add_pattern_row(st, "12*", "A", "Twelve") == 0);
    dsd_tg_policy_call_route active, candidate;
    init_route(&active, 1234, 1, 851000000L, 1, 0, 0);
    init_route(&candidate, 200, 2, 851000000L, 1, 0, 0);
    dsd_tg_policy_decision decision, competing;
    dsd_tg_policy_evaluate_group_call(&opts, st, 1234, 1, 0, 0, &decision);
    rc |= expect_true("followed group call",
                      dsd_tg_policy_describe_followed_call(st, &active, &decision, 10.0, 10.0) == 0);
    rc |= expect_true("takeover cooldown", dsd_tg_policy_commit_preemption(st, 11.0) == 0);
    init_decision(&competing, 200, 2, 50, 1, 1);
    rc |= expect_true("low pattern priority yields",
                      dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 13.0));

    uint64_t context = 0;
    unsigned int generation = 0;
    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_entry values;
    DSD_MEMSET(&values, 0, sizeof values);
    values.priority = 90;
    rc |= expect_true("raise the pattern row's priority",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){0, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12*"},
                                                   &values, DSD_TG_POLICY_FIELD_PRIORITY)
                          == 0);
    rc |= expect_true("edited pattern priority holds the call",
                      !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 13.0));
    dsd_tg_policy_table_version(st, &context, &generation);
    values.priority = 0;
    rc |= expect_true("lower the pattern row's priority",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){0, DSD_TG_POLICY_ROW_PATTERN, 0, 0, "12*"},
                                                   &values, DSD_TG_POLICY_FIELD_PRIORITY)
                          == 0);
    rc |= expect_true("lowered pattern priority yields",
                      dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 13.0));
    rc |= expect_true("cooldown age unchanged", !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 11.5));
    rc |= expect_true("clear records", dsd_tg_policy_clear_active_call(st, -1) == 0);

    dsd_tg_policy_call_route priv;
    init_route(&priv, 5, 0, 851000000L, 1, 0, 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 5, 0, 0, &decision);
    rc |= expect_true("followed private call",
                      dsd_tg_policy_describe_followed_call(st, &priv, &decision, 20.0, 20.0) == 0);
    rc |= expect_true("zero row priority 90", add_exact_row(st, 0, "A", "Zero") == 0);
    DSD_MEMSET(&values, 0, sizeof values);
    values.priority = 90;
    rc |= expect_true("zero row priority set",
                      dsd_tg_policy_set_fields(st, 0, 0, &values, DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    rc |= expect_true("src 0 private call ignores the 0 row",
                      dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 23.0));
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    return rc;
}

/* A followed private call keeps the priority its evaluation gave it when the table changes: the refresh reads the
 * endpoints in the call's own reception scope, as dsd_tg_policy_evaluate_private_call() does. Here the destination's
 * only row is a learned alias of another system (priority 0), which never applies on this system, so the source's
 * explicit row (priority 100) decides, and a priority-50 call cannot take over after an unrelated edit. */
static int
test_private_refresh_keeps_reception_scope(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 1;
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS", "750", 1);
    (void)dsd_test_setenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS", "1000", 1);
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    dsd_rxid_note_p25_network(st, 0xBEE00U, 0x123U);
    rc |= expect_true("source row", add_exact_row(st, 1001, "A", "Source") == 0);
    dsd_tg_policy_entry values;
    DSD_MEMSET(&values, 0, sizeof values);
    values.priority = 100;
    rc |= expect_true("source priority 100",
                      dsd_tg_policy_set_fields(st, 1001, 1001, &values, DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    dsd_alias_scope other;
    DSD_MEMSET(&other, 0, sizeof other);
    other.kind = DSD_ALIAS_SCOPE_P25;
    other.a = 0xBEE00U;
    other.b = 0x456U;
    other.valid = 1U;
    (void)dsd_alias_learn_radio(NULL, st, &other, 2002, "Visitor", NULL);

    dsd_tg_policy_decision decision, competing;
    dsd_tg_policy_evaluate_private_call(&opts, st, 1001, 2002, 0, 0, &decision);
    rc |= expect_true("evaluation: the source's row decides (100)", decision.priority == 100);
    dsd_tg_policy_call_route priv, candidate;
    init_route(&priv, 2002, 1001, 851000000L, 1, 0, 0);
    init_route(&candidate, 200, 2, 852000000L, 2, 0, 1);
    rc |= expect_true("followed private call",
                      dsd_tg_policy_describe_followed_call(st, &priv, &decision, 10.0, 10.0) == 0);
    init_decision(&competing, 200, 2, 50, 1, 1);
    rc |= expect_true("priority 50 yields to 100",
                      !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 13.0));
    rc |= expect_true("an unrelated edit", add_exact_row(st, 7777, "A", "Other") == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 1001, 2002, 0, 0, &decision);
    rc |= expect_true("evaluation still 100", decision.priority == 100);
    rc |= expect_true("after the edit, priority 50 still yields to the held 100",
                      !dsd_tg_policy_should_preempt(&opts, st, &candidate, &competing, 13.0));
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_MIN_DWELL_MS");
    (void)dsd_test_unsetenv("DSD_NEO_TG_PREEMPT_COOLDOWN_MS");
    dsd_neo_config_init(); /* the policy reads both from the runtime config */
    free_test_state(st);
    return rc;
}

/* A learned alias row of one exact (valid) scope through dsd_tg_policy_lookup_learned_label(), the label a position
 * report from a foreign sender may take (issue #800): never a user row, an imported alias row, a row learned with no
 * scope, another scope's row or an empty name. */
static int
test_learned_label_exact_scope(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!st) {
        return 1;
    }
    const dsd_alias_scope home = {DSD_ALIAS_SCOPE_TETRA, 100U, 20U, 1U};
    const dsd_alias_scope away = {DSD_ALIAS_SCOPE_TETRA, 200U, 30U, 1U};
    const dsd_alias_scope none = {0U, 0U, 0U, 0U};
    char name[64];

    /* 501: a user row and, beside it, a row learned in the away scope: only the learned row answers. */
    rc |= expect_true("user row", add_exact_row(st, 501, "A", "User Row") == 0);
    dsd_tg_policy_entry learned;
    init_entry(&learned, 501, "D", "Learned Away", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    learned.scope = away;
    rc |= expect_true("learned row beside the user row", dsd_tg_policy_append_exact(st, &learned) == 0);
    rc |= expect_true("the away label", dsd_tg_policy_lookup_learned_label(st, &away, 501, name, sizeof name) == 1
                                            && strcmp(name, "Learned Away") == 0);
    rc |= expect_true("never the user row",
                      dsd_tg_policy_lookup_learned_label(st, &home, 501, name, sizeof name) == 0 && name[0] == '\0');
    /* 502: an imported alias row (mode D) names the radio everywhere, but is never a learned row. */
    dsd_tg_policy_entry imported;
    init_entry(&imported, 502, "D", "Imported", DSD_TG_POLICY_SOURCE_IMPORTED);
    imported.scope = away; /* offered with a scope: the table keeps a scope only on learned rows */
    rc |= expect_true("imported row", dsd_tg_policy_append_exact(st, &imported) == 0);
    rc |= expect_true("never the imported row",
                      dsd_tg_policy_lookup_learned_label(st, &away, 502, name, sizeof name) == 0);
    /* 503: learned with no scope (names the radio everywhere) never answers for a scope, and no invalid scope asks. */
    rc |= expect_true("unscoped learn",
                      dsd_alias_learn_radio(NULL, st, &none, 503, "Unscoped", NULL) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("never the unscoped row",
                      dsd_tg_policy_lookup_learned_label(st, &away, 503, name, sizeof name) == 0);
    rc |= expect_true("an invalid scope asks nothing",
                      dsd_tg_policy_lookup_learned_label(st, &none, 503, name, sizeof name) == 0);
    rc |=
        expect_true("no scope asks nothing", dsd_tg_policy_lookup_learned_label(st, NULL, 503, name, sizeof name) == 0);
    /* 504: learned in the home scope only. */
    rc |= expect_true("home learn",
                      dsd_alias_learn_radio(NULL, st, &home, 504, "Home Only", NULL) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("never another scope's row",
                      dsd_tg_policy_lookup_learned_label(st, &away, 504, name, sizeof name) == 0);
    rc |= expect_true("its own scope", dsd_tg_policy_lookup_learned_label(st, &home, 504, NULL, 0U) == 1);
    /* 505: a learned row of the away scope with an empty name labels nothing. */
    dsd_tg_policy_entry empty;
    init_entry(&empty, 505, "D", "", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    empty.scope = away;
    rc |= expect_true("empty learned row", dsd_tg_policy_append_exact(st, &empty) == 0);
    rc |=
        expect_true("never an empty name", dsd_tg_policy_lookup_learned_label(st, &away, 505, name, sizeof name) == 0);
    rc |= expect_true("NULL state", dsd_tg_policy_lookup_learned_label(NULL, &away, 501, name, sizeof name) == 0);
    free_test_state(st);
    return rc;
}

/* Radio policy (D5, D6, D8): a known radio's row only restricts. Group and private calls, the source known or unknown,
 * each radio row variant, a Hold on the target or none, -W on or off. */
typedef struct {
    const char* mode;
    int audio, record, stream;
    int tune_ok, audio_ok, record_ok, stream_ok;
    uint32_t reason;
} radio_case;

static int
check_radio_decision(const char* tag, const dsd_tg_policy_decision* d, const radio_case* c, int known) {
    const int tune_ok = known ? c->tune_ok : 1;
    const int audio_ok = known ? c->audio_ok : 1;
    const int record_ok = known ? c->record_ok : 1;
    const int stream_ok = known ? c->stream_ok : 1;
    const uint32_t reason = known ? c->reason : 0u;
    const int ok = d->tune_allowed == tune_ok && d->audio_allowed == audio_ok && d->record_allowed == record_ok
                   && d->stream_allowed == stream_ok && d->block_reasons == reason && d->radio_match == known
                   && d->radio_blocked == (known && !c->tune_ok) && d->radio_audio_allowed == audio_ok
                   && d->radio_record_allowed == record_ok && d->radio_stream_allowed == stream_ok
                   && d->tg_tune_allowed == 1 && d->tg_audio_allowed == 1 && d->tg_record_allowed == 1
                   && d->tg_stream_allowed == 1
                   && dsd_tg_policy_decision_only_radio_blocks(d) == (known && !c->tune_ok);
    if (!ok) {
        DSD_FPRINTF(stderr,
                    "%s: tune=%d audio=%d record=%d stream=%d reasons=0x%X radio_match=%d radio_blocked=%d "
                    "radio=%d/%d/%d tg=%d/%d/%d/%d\n",
                    tag, d->tune_allowed, d->audio_allowed, d->record_allowed, d->stream_allowed, d->block_reasons,
                    d->radio_match, d->radio_blocked, d->radio_audio_allowed, d->radio_record_allowed,
                    d->radio_stream_allowed, d->tg_tune_allowed, d->tg_audio_allowed, d->tg_record_allowed,
                    d->tg_stream_allowed);
    }
    return ok ? 0 : 1;
}

static int
test_radio_policy_matrix(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    if (!st) {
        return 1;
    }
    const radio_case cases[] = {
        {"B", 0, 0, 0, 0, 0, 0, 0, DSD_TG_POLICY_BLOCK_SOURCE}, {"A", 1, 1, 1, 1, 1, 1, 1, 0u},
        {"A", 1, 0, 1, 1, 1, 0, 1, DSD_TG_POLICY_BLOCK_RECORD}, {"A", 0, 0, 0, 1, 0, 0, 0, DSD_TG_POLICY_BLOCK_AUDIO},
        {"A", 1, 1, 0, 1, 1, 1, 0, DSD_TG_POLICY_BLOCK_STREAM}, {"DE", 1, 1, 1, 0, 0, 0, 0, DSD_TG_POLICY_BLOCK_SOURCE},
    };
    rc |= expect_true("listed talkgroup", add_exact_row(st, 100, "A", "Fire") == 0);
    rc |= expect_true("listed radio party", add_exact_row(st, 200, "A", "Unit") == 0);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= expect_true("radio row", dsd_test_install_radio_policy(st, 42, cases[i].mode, cases[i].audio,
                                                                     cases[i].record, cases[i].stream)
                                           == 0);
        for (int private_call = 0; private_call <= 1; private_call++) {
            for (int known = 0; known <= 1; known++) {
                for (int hold = 0; hold <= 1; hold++) {
                    for (int allow_list = 0; allow_list <= 1; allow_list++) {
                        DSD_MEMSET(&opts, 0, sizeof opts);
                        opts.trunk_tune_group_calls = opts.trunk_tune_private_calls = 1;
                        opts.trunk_use_allow_list = allow_list;
                        st->tg_hold = hold ? (private_call ? 200U : 100U) : 0U;
                        dsd_tg_policy_decision d;
                        const uint32_t src = known ? 42U : 0U;
                        if (private_call) {
                            dsd_tg_policy_evaluate_private_call(&opts, st, src, 200, 0, 0, &d);
                        } else {
                            dsd_tg_policy_evaluate_group_call(&opts, st, 100, src, 0, 0, &d);
                        }
                        char tag[96];
                        DSD_SNPRINTF(tag, sizeof tag, "radio case %zu private=%d known=%d hold=%d -W=%d", i,
                                     private_call, known, hold, allow_list);
                        rc |= check_radio_decision(tag, &d, &cases[i], known);
                        rc |= expect_true("hold provenance kept", d.tg_hold_match == hold);
                    }
                }
            }
        }
    }
    st->tg_hold = 0U;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_group_calls = opts.trunk_tune_private_calls = 1;
    dsd_tg_policy_decision d;

    /* D8: a radio row restricts either party of a private call. */
    rc |= expect_true("radio row on the called party", dsd_test_install_radio_policy(st, 200, "B", 0, 0, 0) == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 7, 200, 0, 0, &d);
    rc |= expect_true("blocked called radio blocks the private call",
                      !d.tune_allowed && d.radio_blocked && (d.block_reasons & DSD_TG_POLICY_BLOCK_SOURCE) != 0u);
    dsd_tg_policy_evaluate_private_grant(&opts, st, 7, 200, 0, 0, &d);
    rc |= expect_true("blocked called radio blocks the private grant", !d.tune_allowed && d.radio_blocked);
    rc |= expect_true("record-off radio on the caller", dsd_test_install_radio_policy(st, 7, "A", 1, 0, 1) == 0);
    dsd_tg_policy_evaluate_private_call(&opts, st, 7, 200, 0, 0, &d);
    rc |= expect_true("caller's record-off reaches the private call",
                      d.tune_allowed && d.audio_allowed && !d.record_allowed && d.radio_match);

    /* D5: radio rows never admit. An A row satisfies no allow-list and lifts no talkgroup block. */
    rc |= expect_true("allowed radio", dsd_test_install_radio_policy(st, 42, "A", 1, 1, 1) == 0);
    opts.trunk_use_allow_list = 1;
    dsd_tg_policy_evaluate_group_call(&opts, st, 300, 42, 0, 0, &d);
    rc |= expect_true("radio A row admits no unlisted talkgroup",
                      !d.tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0u && d.radio_match
                          && !dsd_tg_policy_decision_only_radio_blocks(&d));
    dsd_tg_policy_evaluate_private_call(&opts, st, 42, 999, 0, 0, &d);
    rc |= expect_true("radio A row admits no unlisted private call",
                      !d.tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_ALLOWLIST) != 0u);
    opts.trunk_use_allow_list = 0;
    rc |= expect_true("blocked talkgroup", add_exact_row(st, 400, "B", "Off") == 0);
    dsd_tg_policy_evaluate_group_call(&opts, st, 400, 42, 0, 0, &d);
    rc |= expect_true("radio A row lifts no talkgroup block", !d.tune_allowed && !d.audio_allowed && !d.tg_tune_allowed
                                                                  && !d.radio_blocked
                                                                  && !dsd_tg_policy_decision_only_radio_blocks(&d));
    rc |= expect_true("blocked radio", dsd_test_install_radio_policy(st, 42, "B", 0, 0, 0) == 0);
    dsd_tg_policy_evaluate_group_call(&opts, st, 400, 42, 0, 0, &d);
    rc |= expect_true("talkgroup and radio both blocking is not radio-only",
                      !d.tune_allowed && d.radio_blocked && !dsd_tg_policy_decision_only_radio_blocks(&d));
    rc |= expect_true("radio blocked label",
                      strcmp(dsd_tg_policy_block_reason_label(DSD_TG_POLICY_BLOCK_SOURCE), "radio blocked") == 0);
    rc |= expect_true("radio blocked check", dsd_tg_policy_radio_blocked(st, 42) == 1
                                                 && dsd_tg_policy_radio_blocked(st, 0) == 0
                                                 && dsd_tg_policy_radio_blocked(st, 43) == 0);

    /* The supergroup's final blocks reach the talkgroup part too. */
    rc |= expect_true("allowed radio again", dsd_test_install_radio_policy(st, 42, "A", 1, 1, 1) == 0);
    dsd_tg_policy_evaluate_group_call(&opts, st, 100, 42, 0, 0, &d);
    (void)dsd_tg_policy_apply_ota_final_blocks(&opts, st, 400, 100, 42, &d);
    rc |= expect_true("ota final block is a talkgroup reason", !d.tune_allowed && !d.tg_tune_allowed
                                                                   && !d.tg_audio_allowed && d.radio_audio_allowed
                                                                   && !dsd_tg_policy_decision_only_radio_blocks(&d));
    rc |= expect_true("NULL decision is not radio-only", dsd_tg_policy_decision_only_radio_blocks(NULL) == 0);
    free_test_state(st);
    return rc;
}

/* Every field of two decisions, member by member (the struct has padding, so its bytes are not its value). */
static int
decisions_equal(const dsd_tg_policy_decision* a, const dsd_tg_policy_decision* b) {
    return a->target_id == b->target_id && a->source_id == b->source_id && a->encrypted == b->encrypted
           && a->data_call == b->data_call && a->private_call == b->private_call && a->tune_allowed == b->tune_allowed
           && a->audio_allowed == b->audio_allowed && a->record_allowed == b->record_allowed
           && a->stream_allowed == b->stream_allowed && a->priority == b->priority
           && a->preempt_requested == b->preempt_requested && a->block_reasons == b->block_reasons
           && a->tg_hold_active == b->tg_hold_active && a->tg_hold_match == b->tg_hold_match
           && strncmp(a->mode, b->mode, sizeof a->mode) == 0 && strncmp(a->name, b->name, sizeof a->name) == 0
           && a->match == b->match && a->radio_match == b->radio_match && a->radio_blocked == b->radio_blocked
           && a->radio_audio_allowed == b->radio_audio_allowed && a->radio_record_allowed == b->radio_record_allowed
           && a->radio_stream_allowed == b->radio_stream_allowed && a->tg_audio_allowed == b->tg_audio_allowed
           && a->tg_record_allowed == b->tg_record_allowed && a->tg_stream_allowed == b->tg_stream_allowed
           && a->tg_tune_allowed == b->tg_tune_allowed;
}

/* Review focus: a labels-only radio list (no policy columns) leaves every decision identical to no list. */
static int
test_no_radio_policy_no_change(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    if (!st) {
        return 1;
    }
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_group_calls = opts.trunk_tune_private_calls = 1;
    rc |= expect_true("listed talkgroup", add_exact_row(st, 100, "A", "Fire") == 0);
    rc |= expect_true("blocked talkgroup", add_exact_row(st, 101, "B", "Off") == 0);
    rc |= expect_true("pattern row", add_pattern_row(st, "2*", "A", "Twos") == 0);
    const uint32_t targets[] = {100, 101, 205, 300};
    const uint32_t sources[] = {0, 42, 101};

    enum { N = 4 * 3 * 2 * 2 * 2 };

    static dsd_tg_policy_decision before[N];
    static dsd_tg_policy_decision after[N];
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            const dsd_test_radio_row rows[] = {{42, NULL, 0, 0, 0, "Engine 42"}, {101, NULL, 0, 0, 0, "Unit"}};
            rc |= expect_true("labels-only radio list", dsd_test_install_radio_rows(st, rows, 2) == 0);
            rc |= expect_true("labels-only list has no policy", !dsd_source_policy_loaded(st));
        }
        size_t n = 0;
        for (size_t t = 0; t < 4; t++) {
            for (size_t s = 0; s < 3; s++) {
                for (int allow_list = 0; allow_list <= 1; allow_list++) {
                    for (int hold = 0; hold <= 1; hold++) {
                        opts.trunk_use_allow_list = allow_list;
                        st->tg_hold = hold ? 100U : 0U;
                        dsd_tg_policy_decision* out = pass ? &after[n] : &before[n];
                        dsd_tg_policy_evaluate_group_call(&opts, st, targets[t], sources[s], 0, 0, out);
                        n++;
                        out = pass ? &after[n] : &before[n];
                        dsd_tg_policy_evaluate_private_call(&opts, st, sources[s], targets[t], 0, 0, out);
                        n++;
                    }
                }
            }
        }
    }
    int same = 1;
    for (size_t i = 0; i < sizeof before / sizeof before[0]; i++) {
        same &= decisions_equal(&before[i], &after[i]);
    }
    rc |= expect_true("labels-only radio list leaves decisions identical", same);
    st->tg_hold = 0U;
    free_test_state(st);
    return rc;
}

/* Issue #1036: a source checked as the literal 0 is judged by the radio list's exact `0` row (`0`, `00`, `0-0`, read
 * by the CSV loader), through the overlay on a finished decision, as a known radio by its row: each mode and media
 * flag, a group call and a private call, a Hold, the talkgroup part kept. A bare source of 0 stays unknown. */
static int
test_checked_zero_source_row(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    static dsd_opts opts;
    if (!st) {
        return 1;
    }

    static const struct {
        const char* cells; /* mode,audio,record,stream */
        radio_case expect;
    } modes[] = {
        {"B,,,", {"B", 0, 0, 0, 0, 0, 0, 0, DSD_TG_POLICY_BLOCK_SOURCE}},
        {"DE,,,", {"DE", 0, 0, 0, 0, 0, 0, 0, DSD_TG_POLICY_BLOCK_SOURCE}},
        {"A,off,,", {"A", 0, 0, 0, 1, 0, 0, 0, DSD_TG_POLICY_BLOCK_AUDIO}},
        {"A,on,off,on", {"A", 1, 0, 1, 1, 1, 0, 1, DSD_TG_POLICY_BLOCK_RECORD}},
        {"A,on,on,off", {"A", 1, 1, 0, 1, 1, 1, 0, DSD_TG_POLICY_BLOCK_STREAM}},
        {"A,on,on,on", {"A", 1, 1, 1, 1, 1, 1, 1, 0U}},
    };

    static const char* const forms[] = {"0", "00", "0-0"};
    rc |= expect_true("listed talkgroup", add_exact_row(st, 100, "A", "Fire") == 0);
    rc |= expect_true("listed radio party", add_exact_row(st, 200, "A", "Unit") == 0);
    for (size_t f = 0; f < sizeof forms / sizeof forms[0]; f++) {
        for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
            char csv[160];
            DSD_SNPRINTF(csv, sizeof csv, "id,name,mode,audio,record,stream\n%s,Zero,%s\n42,Control,B,,,\n", forms[f],
                         modes[m].cells);
            rc |= expect_true("zero row list", dsd_test_install_radio_csv(st, csv) == 0);
            rc |= expect_true("the list loaded", dsd_tg_policy_radio_blocked(st, 42) == 1);
            rc |= expect_true("a bare 0 stays unknown", dsd_tg_policy_radio_blocked(st, 0) == 0);
            rc |= expect_true("checked 0 blocked as its row says",
                              dsd_tg_policy_checked_zero_source_blocked(st) == !modes[m].expect.tune_ok);
            for (int private_call = 0; private_call <= 1; private_call++) {
                for (int hold = 0; hold <= 1; hold++) {
                    DSD_MEMSET(&opts, 0, sizeof opts);
                    opts.trunk_tune_group_calls = opts.trunk_tune_private_calls = 1;
                    st->tg_hold = hold ? (private_call ? 200U : 100U) : 0U;
                    dsd_tg_policy_decision d;
                    if (private_call) {
                        dsd_tg_policy_evaluate_private_call(&opts, st, 0, 200, 0, 0, &d);
                    } else {
                        dsd_tg_policy_evaluate_group_call(&opts, st, 100, 0, 0, 0, &d);
                    }
                    char tag[96];
                    DSD_SNPRINTF(tag, sizeof tag, "zero row %s %s private=%d hold=%d: unknown before", forms[f],
                                 modes[m].cells, private_call, hold);
                    rc |= check_radio_decision(tag, &d, &modes[m].expect, 0);
                    dsd_tg_policy_decision unknown = d;
                    rc |= expect_true("overlay matched", dsd_tg_policy_apply_checked_zero_source(st, &d) == 1);
                    DSD_SNPRINTF(tag, sizeof tag, "zero row %s %s private=%d hold=%d: checked", forms[f],
                                 modes[m].cells, private_call, hold);
                    rc |= check_radio_decision(tag, &d, &modes[m].expect, 1);
                    if (modes[m].expect.reason == 0U) {
                        /* A row that restricts nothing still matches: the radio is known, nothing else changes. */
                        unknown.radio_match = 1;
                        rc |= expect_true("unrestricted row changes only the match", decisions_equal(&unknown, &d));
                    }
                    rc |= expect_true("hold provenance kept", d.tg_hold_match == hold);
                }
            }
        }
    }
    st->tg_hold = 0U;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.trunk_tune_group_calls = opts.trunk_tune_private_calls = 1;

    /* Catch-all rows cover 0 but are not its exact row: nothing matches, the decision stays as it was. */
    static const char* const wide[] = {
        "id,name,mode\n0-100,Low,B\n42,Control,B\n",
        "id,name,mode\n*,All,B\n42,Control,B\n",
        "id,name,mode\nx,One digit,B\n42,Control,B\n",
    };
    for (size_t i = 0; i < sizeof wide / sizeof wide[0]; i++) {
        rc |= expect_true("wide row list", dsd_test_install_radio_csv(st, wide[i]) == 0);
        rc |= expect_true("the wide list loaded", dsd_tg_policy_radio_blocked(st, 42) == 1);
        rc |= expect_true("a wide row is no exact 0 row", dsd_tg_policy_checked_zero_source_blocked(st) == 0);
        dsd_tg_policy_decision before;
        dsd_tg_policy_evaluate_group_call(&opts, st, 100, 0, 0, 0, &before);
        dsd_tg_policy_decision after = before;
        rc |= expect_true("a wide row matches no checked 0", dsd_tg_policy_apply_checked_zero_source(st, &after) == 0);
        rc |= expect_true("the decision is unchanged", decisions_equal(&before, &after));
        rc |= expect_true("the wide row still blocks its radios", dsd_tg_policy_radio_blocked(st, 7) == 1);
    }
    /* An exact 0 row beside a catch-all wins ID 0, as an exact row wins any ID. */
    rc |= expect_true("exact and wide", dsd_test_install_radio_csv(st, "id,name,mode\n0-100,Low,A\n0,Zero,B\n") == 0);
    rc |= expect_true("the exact 0 row decides a checked 0", dsd_tg_policy_checked_zero_source_blocked(st) == 1);

    /* D7: a private call keeps its destination's own restrictions and adds the checked 0's; the talkgroup part stays. */
    rc |= expect_true("private rows", dsd_test_install_radio_csv(st, "id,name,mode,audio,record,stream\n"
                                                                     "200,Called,A,on,off,on\n0,Zero,A,on,on,off\n")
                                          == 0);
    rc |= expect_true("talkgroup record off", add_exact_row(st, 300, "A", "Quiet") == 0);
    dsd_tg_policy_decision d;
    dsd_tg_policy_evaluate_private_call(&opts, st, 0, 200, 0, 0, &d);
    rc |= expect_true("destination row only", d.radio_match && !d.record_allowed && d.stream_allowed);
    rc |= expect_true("overlay on the private call", dsd_tg_policy_apply_checked_zero_source(st, &d) == 1);
    rc |= expect_true("both parties restrict", d.tune_allowed && d.audio_allowed && !d.record_allowed
                                                   && !d.stream_allowed && d.radio_match && !d.radio_blocked
                                                   && d.tg_tune_allowed && d.tg_record_allowed && d.tg_stream_allowed
                                                   && (d.block_reasons & DSD_TG_POLICY_BLOCK_STREAM) != 0u);

    /* The talkgroup part (tg_*) is never re-derived: a talkgroup block stays a talkgroup block. */
    rc |= expect_true("blocked talkgroup", add_exact_row(st, 400, "B", "Off") == 0);
    rc |= expect_true("zero B", dsd_test_install_radio_csv(st, "id,name,mode\n0,Zero,B\n") == 0);
    dsd_tg_policy_evaluate_group_call(&opts, st, 400, 0, 0, 0, &d);
    (void)dsd_tg_policy_apply_checked_zero_source(st, &d);
    rc |= expect_true("talkgroup and checked 0 both blocking is not radio-only",
                      !d.tune_allowed && !d.tg_tune_allowed && !d.tg_audio_allowed && d.radio_blocked
                          && !dsd_tg_policy_decision_only_radio_blocks(&d));
    dsd_tg_policy_evaluate_group_call(&opts, st, 100, 0, 0, 0, &d);
    (void)dsd_tg_policy_apply_checked_zero_source(st, &d);
    rc |= expect_true("checked 0 alone blocking is radio-only",
                      !d.tune_allowed && d.tg_tune_allowed && dsd_tg_policy_decision_only_radio_blocks(&d));

    /* Without radio policy, or with a labels-only list, nothing applies; the group list's 0 row is never consulted. */
    rc |= expect_true("group list 0 row", add_exact_row(st, 0, "B", "All call") == 0);
    rc |= expect_true("labels-only list", dsd_test_install_radio_csv(st, "id,name\n0,Zero\n") == 0);
    dsd_tg_policy_evaluate_group_call(&opts, st, 100, 0, 0, 0, &d);
    rc |= expect_true("labels-only: no overlay", dsd_tg_policy_apply_checked_zero_source(st, &d) == 0
                                                     && dsd_tg_policy_checked_zero_source_blocked(st) == 0
                                                     && d.tune_allowed && !d.radio_match);
    dsd_source_alias_install(st, NULL);
    rc |= expect_true("no list: no overlay", dsd_tg_policy_apply_checked_zero_source(st, &d) == 0
                                                 && dsd_tg_policy_checked_zero_source_blocked(st) == 0);
    rc |= expect_true("NULL decision", dsd_tg_policy_apply_checked_zero_source(st, NULL) == 0);
    free_test_state(st);
    return rc;
}

/* A row token for an exact or range row carries no pattern text: stray text names no row. */
static int
test_row_token_refuses_stray_pattern_text(void) {
    int rc = 0;
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    uint64_t context = 0;
    unsigned int generation = 0;
    if (!st) {
        return 1;
    }
    rc |= expect_true("exact row", add_exact_row(st, 5, "A", "Five") == 0);
    rc |= expect_true("range row", add_range_row(st, 10, 20, "A", "Teens") == 0);
    dsd_tg_policy_table_version(st, &context, &generation);
    dsd_tg_policy_entry values;
    DSD_MEMSET(&values, 0, sizeof values);
    values.priority = 50;
    rc |= expect_true("exact token with pattern text refused",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){0, DSD_TG_POLICY_ROW_EXACT, 5, 5, "5"},
                                                   &values, DSD_TG_POLICY_FIELD_PRIORITY)
                          == 1);
    rc |= expect_true("range token with pattern text refused",
                      dsd_tg_policy_remove_key(st, context, generation,
                                               &(dsd_tg_policy_row_key){1, DSD_TG_POLICY_ROW_RANGE, 10, 20, "1x"})
                          == 1);
    dsd_tg_policy_selection selection = {0, 5, 5, DSD_TG_POLICY_ROW_EXACT, "5"};
    rc |= expect_true("selection with stray pattern text refused",
                      dsd_tg_policy_set_listening_selection(st, context, generation, &selection, 1, 0) == 1);
    rc |= expect_true("clean exact token still applies",
                      dsd_tg_policy_set_fields_key(st, context, generation,
                                                   &(dsd_tg_policy_row_key){0, DSD_TG_POLICY_ROW_EXACT, 5, 5, ""},
                                                   &values, DSD_TG_POLICY_FIELD_PRIORITY)
                          == 0);
    free_test_state(st);
    return rc;
}

/* The importer's side of the external-edit guard (src/core/util/talkgroup_policy_internal.h). */
int dsd_tg_policy_rows_hash_file(const char* path, uint64_t* hash, dsd_tg_policy_load_report* report);

/* Exact bytes, CR included: an editor on Windows saves CRLF. */
static int
write_group_bytes(const char* path, const char* content) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return 1;
    }
    const int bad = fputs(content, fp) < 0;
    return (fclose(fp) != 0) || bad;
}

/* The file as text, as production writes it (CRLF on Windows reads back as LF). */
static int
read_group_text(const char* path, char* out, size_t size) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "r");
    if (!fp || size == 0) {
        if (fp) {
            (void)fclose(fp);
        }
        return 1;
    }
    const size_t n = fread(out, 1, size - 1U, fp);
    out[n] = '\0';
    const int bad = ferror(fp) != 0;
    return (fclose(fp) != 0) || bad;
}

static uint64_t
file_rows_hash(const char* path) {
    uint64_t hash = 0;
    return dsd_tg_policy_rows_hash_file(path, &hash, NULL) == 0 ? hash : 0;
}

/* A group file's rows hash describes the rows the importer accepts, in order (discussion #748 follow-up R4): line
 * endings, unmodelled columns, blank lines and malformed rows do not change it; a reorder, a same-size name edit and a
 * mode edit do. A header-only file and an empty file hold the same (no) rows. */
static int
test_group_rows_hash_canonical(void) {
    static const struct {
        const char* tag;
        const char* content;
        int same; /* hashes as the first case */
    } cases[] = {
        {"LF", "id,mode,name\n100,A,Dispatch\n200,B,Fire\n", 1},
        {"CRLF", "id,mode,name\r\n100,A,Dispatch\r\n200,B,Fire\r\n", 1},
        {"no final newline", "id,mode,name\n100,A,Dispatch\n200,B,Fire", 1},
        {"unmodelled column, blank and malformed lines",
         "id,mode,name,notes\n100,A,Dispatch,a note\n\nnot a row\n200, B ,Fire,x\n", 1},
        {"reordered", "id,mode,name\n200,B,Fire\n100,A,Dispatch\n", 0},
        {"same-size name edit", "id,mode,name\n100,A,Dispatch\n200,B,Fyre\n", 0},
        {"same-size mode edit", "id,mode,name\n100,B,Dispatch\n200,B,Fire\n", 0},
        {"tags column", "id,mode,name,tags\n100,A,Dispatch,ops\n200,B,Fire,\n", 0},
    };

    char path[64];
    uint64_t first = 0;
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= load_report_file(path, sizeof path, NULL);
        rc |= write_group_bytes(path, cases[i].content);
        const uint64_t hash = file_rows_hash(path);
        if (i == 0) {
            first = hash;
        }
        rc |= expect_true(cases[i].tag, hash != 0 && (hash == first) == cases[i].same);
        (void)remove(path);
    }
    rc |= load_report_file(path, sizeof path, "id,mode,name\n");
    const uint64_t header_only = file_rows_hash(path);
    rc |= write_group_bytes(path, "");
    rc |= expect_true("header-only and empty files hold the same rows",
                      header_only != 0 && header_only == file_rows_hash(path));
    (void)remove(path);
    return rc;
}

/* What the rewrite writes is what its next check reads back: a name and tags with commas (sanitised to spaces), and a
 * priority that promotes the extended header, all compare equal to the file the write produced, so dsd-neo's own
 * consecutive saves go through. An outside edit, even one keeping the file size, stops the next save and leaves the
 * file as edited; a CRLF re-save of the same rows does not. */
static int
test_group_rewrite_guard(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, NULL);
    rc |= write_group_bytes(path, "id,mode,name\n100,A,Dispatch\n200,B,Fire\n");
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("guard load", dsd_tg_policy_reload_group_file(opts, st) == 0);
    dsd_tg_policy_entry values;
    DSD_MEMSET(&values, 0, sizeof values);
    DSD_SNPRINTF(values.name, sizeof values.name, "%s", "Fire, Station 2");
    DSD_SNPRINTF(values.tags, sizeof values.tags, "%s", "ops,north");
    rc |= expect_true(
        "comma name edit",
        dsd_tg_policy_set_fields(st, 200, 200, &values, DSD_TG_POLICY_FIELD_NAME | DSD_TG_POLICY_FIELD_TAGS) == 0);
    rc |= expect_true("comma name write", dsd_tg_policy_write_group_file(opts, st) == 0);
    char text[512] = {0};
    rc |=
        expect_true("comma name sanitised",
                    read_group_text(path, text, sizeof text) == 0
                        && strcmp(text, "id,mode,name,tags\n100,A,Dispatch,\n200,B,Fire  Station 2,ops north\n") == 0);
    rc |= expect_true("comma name write compares equal", dsd_tg_policy_write_group_file(opts, st) == 0);
    values.priority = 40;
    rc |= expect_true("priority edit",
                      dsd_tg_policy_set_fields(st, 100, 100, &values, DSD_TG_POLICY_FIELD_PRIORITY) == 0);
    rc |= expect_true("extended header write", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("extended header write compares equal", dsd_tg_policy_write_group_file(opts, st) == 0);

    // An outside editor changes one letter: same size, different rows.
    rc |= expect_true("read before edit", read_group_text(path, text, sizeof text) == 0);
    char* fire = strstr(text, "Fire");
    if (fire) {
        fire[1] = 'y';
    }
    rc |= expect_true("same-size outside edit", fire && write_group_bytes(path, text) == 0);
    rc |= expect_true("lockout after outside edit", dsd_tg_policy_set_mode(st, 100, 100, "B") == 0);
    rc |= expect_true("rewrite refused after outside edit", dsd_tg_policy_write_group_file(opts, st) == 2);
    char after[512] = {0};
    rc |= expect_true("outside edit kept", read_group_text(path, after, sizeof after) == 0 && strcmp(after, text) == 0);
    rc |= expect_true("refused change stays in the session", policy_count(st) == 2);
    rc |= expect_true("refused again until reloaded", dsd_tg_policy_write_group_file(opts, st) == 2);

    // A reload takes the edited file; an editor's CRLF re-save of the same rows then is no conflict.
    rc |= expect_true("reload outside edit", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("write after reload", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("read for CRLF", read_group_text(path, text, sizeof text) == 0);
    char crlf[640] = {0};
    size_t w = 0;
    for (size_t r = 0; text[r] != '\0' && w + 2U < sizeof crlf; r++) {
        if (text[r] == '\n') {
            crlf[w++] = '\r';
        }
        crlf[w++] = text[r];
    }
    rc |= expect_true("CRLF re-save", write_group_bytes(path, crlf) == 0);
    rc |= expect_true("edit after CRLF re-save", dsd_tg_policy_set_mode(st, 200, 200, "A") == 0);
    rc |= expect_true("CRLF re-save is no conflict", dsd_tg_policy_write_group_file(opts, st) == 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* An appended alias row extends the baseline in file order without reading the file, under every header (the
 * metadata past an empty tags column included), so dsd-neo's own next rewrite goes through. An outside edit made before
 * an append still shows: the append goes ahead (it destroys nothing) and the next rewrite is refused. An append that
 * creates the file starts its baseline. */
static int
test_group_append_tracks_baseline(void) {
    static const char* const headers[] = {
        "id,mode,name\n100,A,Dispatch\n",
        "id,mode,name,tags\n100,A,Dispatch,ops\n",
        "id,mode,name,priority,preempt,audio,record,stream,tags\n100,A,Dispatch,5,false,on,on,on,ops\n",
        "id,mode,name\n100,A,Dispatch",
    };
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        return 1;
    }
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned, Alias", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    char path[64];
    for (size_t i = 0; i < sizeof headers / sizeof headers[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        rc |= load_report_file(path, sizeof path, NULL);
        rc |= expect_true("append fixture", st && write_group_bytes(path, headers[i]) == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
        rc |= expect_true("append load", dsd_tg_policy_reload_group_file(opts, st) == 0);
        rc |= expect_true("append learned row", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
        rc |= expect_true("append", dsd_tg_policy_append_group_file_row(opts, st, &alias, "ALG:01,KEY") == 0);
        rc |= expect_true("rewrite after own append", dsd_tg_policy_write_group_file(opts, st) == 0);
        free_test_state(st);
        (void)remove(path);
    }

    // Edited outside, then an alias arrives.
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    rc |= load_report_file(path, sizeof path, NULL);
    rc |= expect_true("edit fixture", st && write_group_bytes(path, headers[0]) == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("edit load", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("outside edit", write_group_bytes(path, "id,mode,name\n100,A,Dispatch\n400,A,Added\n") == 0);
    rc |= expect_true("learn after outside edit", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("append after outside edit", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
    char text[256] = {0};
    rc |= expect_true("append after outside edit keeps both",
                      read_group_text(path, text, sizeof text) == 0
                          && strcmp(text, "id,mode,name\n100,A,Dispatch\n400,A,Added\n300,D,Learned  Alias\n") == 0);
    rc |= expect_true("rewrite refused after outside edit and append", dsd_tg_policy_write_group_file(opts, st) == 2);
    free_test_state(st);
    (void)remove(path);

    // No file yet: the append creates it, and what it wrote is the baseline.
    st = (dsd_state*)calloc(1, sizeof(*st));
    rc |= load_report_file(path, sizeof path, NULL);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |=
        expect_true("learn into a new file", st && dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("append creates the file", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
    rc |= expect_true("rewrite after creating append", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("outside edit of created file", write_group_bytes(path, "id,mode,name\n300,D,Renamed\n") == 0);
    rc |= expect_true("created file guarded", dsd_tg_policy_write_group_file(opts, st) == 2);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* A loaded file deleted outside dsd-neo is not made anew by a learned name, which would leave a list of that name alone:
 * it is refused, with a reason the first time, until a save writes the whole list. Then names are appended again. A file
 * emptied outside dsd-neo is an outside edit: the append goes in, and keeps the next save's refusal. */
static int
test_group_append_leaves_a_deleted_file(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        return 1;
    }
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    char path[64];
    for (int emptied = 0; emptied < 2; emptied++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        rc |= load_report_file(path, sizeof path, NULL);
        rc |= expect_true("recreate fixture", st && write_group_bytes(path, "id,mode,name\n100,A,Dispatch\n") == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
        rc |= expect_true("recreate load", dsd_tg_policy_reload_group_file(opts, st) == 0);
        if (emptied) {
            rc |= expect_true("file emptied outside", write_group_bytes(path, "") == 0);
        } else {
            rc |= expect_true("file deleted outside", remove(path) == 0);
        }
        rc |= expect_true("recreate learn", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
        const int appended = dsd_tg_policy_append_group_file_row(opts, st, &alias, "");
        char text[128] = {0};
        if (emptied) {
            rc |= expect_true("append to the emptied file", appended == 0);
            rc |= expect_true("emptied file still guarded", dsd_tg_policy_write_group_file(opts, st) == 2);
        } else {
            rc |= expect_true("append refused with its reason", appended == DSD_TG_POLICY_WRITE_CHANGED);
            rc |= expect_true("which is said once", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 1);
            rc |= expect_true("no file is made", read_group_text(path, text, sizeof text) != 0);
            rc |= expect_true("the whole list is saved", dsd_tg_policy_write_group_file(opts, st) == 0);
            dsd_tg_policy_entry next;
            init_entry(&next, 301, "D", "Next", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
            rc |= expect_true("append again", dsd_tg_policy_append_group_file_row(opts, st, &next, "") == 0);
            rc |= expect_true("the file holds the list",
                              read_group_text(path, text, sizeof text) == 0 && strstr(text, "100,A,Dispatch\n") != NULL
                                  && strstr(text, "300,D,Learned\n") != NULL && strstr(text, "301,D,Next\n") != NULL);
        }
        free_test_state(st);
        (void)remove(path);
    }
    free(opts);
    return rc;
}

/* A startup file that is not there yet is made by the first learned name, as it always was. Once made it is a file like
 * any other: gone, it is not made again. */
static int
test_group_append_makes_only_a_new_file(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, NULL);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    (void)remove(path);
    rc |= expect_true("startup import of a missing file fails", csvGroupImport(opts, st) != 0);
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("the new file is made", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
    char text[128] = {0};
    rc |= expect_true("with its header", read_group_text(path, text, sizeof text) == 0
                                             && strstr(text, "id,mode,name") == text
                                             && strstr(text, "300,D,Learned\n") != NULL);
    rc |= expect_true("deleted", remove(path) == 0);
    init_entry(&alias, 301, "D", "Next", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("not made again",
                      dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == DSD_TG_POLICY_WRITE_CHANGED);
    rc |= expect_true("no file", read_group_text(path, text, sizeof text) != 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

static char g_goes_meanwhile[64]; /* empty once it is gone */

static void
remove_meanwhile(dsd_managed_file_step step) {
    if (step == DSD_MANAGED_FILE_STEP_LOOKED_AT && g_goes_meanwhile[0] != '\0') {
        (void)remove(g_goes_meanwhile);
        g_goes_meanwhile[0] = '\0';
    }
}

/* Another program takes the file away between the append's look at it and its opening: it is not made again either. */
static int
test_group_append_file_goes_meanwhile(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, "id,mode,name\n100,A,Dispatch\n");
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("load", dsd_tg_policy_reload_group_file(opts, st) == 0);
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    DSD_SNPRINTF(g_goes_meanwhile, sizeof g_goes_meanwhile, "%s", path);
    dsd_managed_file_test_set_hook(remove_meanwhile);
    rc |= expect_true("refused when it goes meanwhile",
                      dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == DSD_TG_POLICY_WRITE_CHANGED);
    dsd_managed_file_test_set_hook(NULL);
    char text[128] = {0};
    rc |= expect_true("it was taken away, and is not made",
                      g_goes_meanwhile[0] == '\0' && read_group_text(path, text, sizeof text) != 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* A start can read the file twice. One that is gone at the second look was there all the same. */
static int
test_group_append_after_two_startup_reads(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, "id,mode,name\n");
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("first read", csvGroupImport(opts, st) == 0);
    rc |= expect_true("moved away", remove(path) == 0);
    rc |= expect_true("second read", csvGroupImport(opts, st) != 0);
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("refused after both",
                      dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == DSD_TG_POLICY_WRITE_CHANGED);
    char text[128] = {0};
    rc |= expect_true("no file is made", read_group_text(path, text, sizeof text) != 0);
    /* Another file has its own answer. */
    char other[64];
    rc |= load_report_file(other, sizeof other, NULL);
    (void)remove(other);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", other);
    rc |= expect_true("another one that is not there", csvGroupImport(opts, st) != 0);
    rc |= expect_true("is made", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    (void)remove(other);
    return rc;
}

/* A list named by "~", as a quoted -G or a config file has it, is read, appended to and written as the one file
 * that is meant. A row's list that names the same file by its whole path is known for that file's too. */
static int
test_group_list_goes_by_one_path(void) {
    char home[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    char saved[DSD_TEST_PATH_MAX];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!opts || !st || !dsd_test_mkdtemp(home, sizeof home, "dsdneo_tg_home")
        || dsd_test_path_join(path, sizeof path, home, "groups.csv") != 0
        || dsd_test_path_join(saved, sizeof saved, home, "$DSD_TEST_NO_SUCH.csv") != 0) {
        free(opts);
        free(st);
        return 1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    int rc = expect_true("home", dsd_test_setenv("USERPROFILE", home, 1) == 0);
#else
    int rc = expect_true("home", dsd_test_setenv("HOME", home, 1) == 0);
#endif
    rc |= expect_true("file", write_group_bytes(path, "id,mode,name\n100,A,Dispatch\n") == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", "~/groups.csv");
    rc |= expect_true("import by ~", csvGroupImport(opts, st) == 0);
    dsd_tg_policy_entry alias;
    init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("learn", dsd_tg_policy_learn_exact(st, &alias) == DSD_TG_POLICY_LEARN_ADDED);
    rc |= expect_true("append by ~", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
    char text[160] = {0};
    rc |= expect_true("the name is in the file", read_group_text(path, text, sizeof text) == 0
                                                     && strstr(text, "100,A,Dispatch\n300,D,Learned\n") != NULL);
    rc |= expect_true("the list is written there",
                      dsd_tg_policy_set_mode(st, 100, 100, "B") == 0 && dsd_tg_policy_write_group_file(opts, st) == 0
                          && read_group_text(path, text, sizeof text) == 0 && strstr(text, "100,B,Dispatch\n") != NULL);
    rc |= expect_true("an edit from outside is seen",
                      write_group_bytes(path, "id,mode,name\n100,A,Mine\n") == 0
                          && dsd_tg_policy_write_group_file(opts, st) == DSD_TG_POLICY_WRITE_CHANGED);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("by its whole path too", dsd_tg_policy_write_group_file(opts, st) == DSD_TG_POLICY_WRITE_CHANGED);
    rc |= expect_true("deleted", remove(path) == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", "~/groups.csv");
    init_entry(&alias, 301, "D", "Next", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
    rc |= expect_true("gone, it is not made again",
                      dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == DSD_TG_POLICY_WRITE_CHANGED);
    int own = 0;
    rc |= expect_true("export", dsd_tg_policy_export_group_file(saved, st, &own) == 0 && own == 0);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", saved);
    rc |= expect_true("a name goes into the export", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0
                                                         && read_group_text(saved, text, sizeof text) == 0
                                                         && strstr(text, "301,D,Next\n") != NULL);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    (void)remove(saved);
    (void)dsd_rmdir(home);
    return rc;
}

/* Group-file row warnings and open errors seen by the log tap. */
static int g_group_row_warnings;
static int g_group_open_errors;
/* Where $DSD_TEST_LISTS leads from the next of these messages on; empty for nowhere else. */
static char g_lists_next[DSD_TEST_PATH_MAX];

static void
count_group_row_warnings(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (text && strstr(text, "Group file") && strstr(text, " row ")) {
        g_group_row_warnings++;
    }
    if (text && strstr(text, "Unable to open group file")) {
        g_group_open_errors++;
    }
    if (g_lists_next[0] != '\0' && text && (strstr(text, "Group file") || strstr(text, "group file"))) {
        (void)dsd_test_setenv("DSD_TEST_LISTS", g_lists_next, 1);
        g_lists_next[0] = '\0';
    }
}

/* What a variable in the name says changes: while the list is read, while its file is looked for and not found, or after
 * the first write of a list that was never read. The list stays with its file, and the one of the same name elsewhere is
 * left alone. */
static int
test_group_list_stays_with_its_file(void) {
    static const char k_other[] = "id,mode,name\n900,A,Elsewhere\n";

    enum { READ, MISSED, SAVED, APPENDED, WAYS };

    char dirs[2][DSD_TEST_PATH_MAX];
    char files[2][DSD_TEST_PATH_MAX];
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        rc |= expect_true("folder", dsd_test_mkdtemp(dirs[i], sizeof dirs[i], "dsdneo_tg_lists") != NULL
                                        && dsd_test_path_join(files[i], sizeof files[i], dirs[i], "groups.csv") == 0);
    }
    dsd_neo_log_set_tap(count_group_row_warnings, NULL);
    for (int way = READ; rc == 0 && way < WAYS; way++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        if (!opts || !st) {
            free(opts);
            free(st);
            return 1;
        }
        (void)remove(files[0]);
        rc |= expect_true("the other list", write_group_bytes(files[1], k_other) == 0);
        rc |= expect_true("variable", dsd_test_setenv("DSD_TEST_LISTS", dirs[0], 1) == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", "$DSD_TEST_LISTS/groups.csv");
        dsd_tg_policy_entry alias;
        init_entry(&alias, 300, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
        if (way == READ || way == MISSED) {
            DSD_SNPRINTF(g_lists_next, sizeof g_lists_next, "%s", dirs[1]);
            if (way == READ) {
                rc |= expect_true("list", write_group_bytes(files[0], "id,mode,name\nbad\n100,A,Dispatch\n") == 0);
            }
            rc |= expect_true("startup import", (csvGroupImport(opts, st) == 0) == (way == READ));
            rc |= expect_true("the variable changed meanwhile", g_lists_next[0] == '\0');
        } else {
            rc |= expect_true("row", dsd_tg_policy_set_mode(st, 100, 100, "B") == 0);
            rc |= expect_true("first write", (way == SAVED ? dsd_tg_policy_write_group_file(opts, st)
                                                           : dsd_tg_policy_append_group_file_row(opts, st, &alias, ""))
                                                 == 0);
            rc |= expect_true("variable", dsd_test_setenv("DSD_TEST_LISTS", dirs[1], 1) == 0);
            rc |= expect_true("second write", dsd_tg_policy_write_group_file(opts, st) == 0);
        }
        init_entry(&alias, 301, "D", "Next", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS);
        rc |= expect_true("append", dsd_tg_policy_append_group_file_row(opts, st, &alias, "") == 0);
        char text[160] = {0};
        rc |= expect_true("in its own file",
                          read_group_text(files[0], text, sizeof text) == 0 && strstr(text, "301,D,Next\n") != NULL);
        rc |= expect_true("the other one is as it was",
                          read_group_text(files[1], text, sizeof text) == 0 && strcmp(text, k_other) == 0);
        if (rc != 0) {
            DSD_FPRINTF(stderr, "way %d\n", way);
        }
        free_test_state(st);
        free(opts);
    }
    for (int i = 0; i < 2; i++) {
        (void)remove(files[i]);
        (void)dsd_rmdir(dirs[i]);
    }
    return rc;
}

/* A load reports each malformed row once; the guard's re-reads of the same file (the check before a rewrite) and the
 * write's own reading of its lines stay quiet, so a refused save does not log the file's rows again. A file deleted
 * since the load is no error either: the check finds nothing to compare and the save writes the file again, so it
 * logs no failure to open it. A load of a missing file still says it could not open it. */
static int
test_group_check_is_quiet(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, NULL);
    rc |= write_group_bytes(path, "id,mode,name,priority\n100,A,Dispatch,x\nnot a row\n200,B,Fire,5\n");
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    dsd_neo_log_set_tap(count_group_row_warnings, NULL);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    g_group_row_warnings = 0;
    rc |= expect_true("quiet load", dsd_tg_policy_reload_group_file(opts, st) == 0);
    rc |= expect_true("load reports the malformed rows", g_group_row_warnings == 2);
    g_group_row_warnings = 0;
    uint64_t hash = 0;
    rc |= expect_true("check read", dsd_tg_policy_rows_hash_file(path, &hash, NULL) == 0);
    rc |= expect_true("lockout", dsd_tg_policy_set_mode(st, 100, 100, "B") == 0);
    rc |= expect_true("guarded save", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("check and save stay quiet", g_group_row_warnings == 0);
    g_group_open_errors = 0;
    rc |= expect_true("file deleted", remove(path) == 0);
    rc |= expect_true("lockout after delete", dsd_tg_policy_set_mode(st, 200, 200, "B") == 0);
    rc |= expect_true("save recreates the deleted file", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("check of a deleted file logs no open error", g_group_open_errors == 0);
    rc |= expect_true("file deleted again", remove(path) == 0);
    rc |= expect_true("load of a missing file", dsd_tg_policy_reload_group_file(opts, st) != 0);
    rc |= expect_true("load of a missing file logs the open error", g_group_open_errors == 1);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* A startup file that is not there yet holds no rows, and that is the list's baseline for it: a file created there
 * later outside dsd-neo, with rows, is not overwritten by the next save (2, the file untouched), while one still
 * missing, or appearing empty or header-only, is written as before. */
static int
test_group_startup_missing_file_baseline(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, NULL);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (rc != 0 || !opts) {
        free(opts);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    static const char* const k_appears[] = {NULL, "", "id,mode,name\n", "id,mode,name\n500,A,Outside\n"};
    for (size_t i = 0; i < sizeof k_appears / sizeof k_appears[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        (void)remove(path);
        rc |= expect_true("missing fixture", st != NULL);
        if (!st) {
            continue;
        }
        rc |= expect_true("startup import of a missing file fails", csvGroupImport(opts, st) != 0);
        if (k_appears[i]) {
            rc |= expect_true("the file appears", write_group_bytes(path, k_appears[i]) == 0);
        }
        dsd_tg_policy_entry e;
        init_entry(&e, 100, "B", "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
        rc |= expect_true("lockout", dsd_tg_policy_append_exact(st, &e) == 0);
        const int with_rows = k_appears[i] && strstr(k_appears[i], "500") != NULL;
        rc |= expect_true(with_rows ? "rows written outside refuse the save" : "no rows on disk: the save writes",
                          dsd_tg_policy_write_group_file(opts, st) == (with_rows ? 2 : 0));
        char text[256];
        rc |= expect_true("file read", read_group_text(path, text, sizeof text) == 0);
        rc |= expect_true(with_rows ? "file untouched" : "file written",
                          strcmp(text, with_rows ? k_appears[i] : "id,mode,name\n100,B,\n") == 0);
        free_test_state(st);
    }
    free(opts);
    (void)remove(path);
    return rc;
}

/* csvGroupImportPathReported() says why a live import failed, from what failed: no file, a path that cannot be read
 * as one (a directory), or success. Its quiet open logs no open error; the plain import still does. */
static int
test_group_import_reports_why(void) {
    char path[64];
    char dir[DSD_TEST_PATH_MAX];
    int rc = load_report_file(path, sizeof path, "id,mode,name\n100,A,Dispatch\n");
    rc |= expect_true("directory fixture", dsd_test_mkdtemp(dir, sizeof dir, "dsd-neo-test-tg-dir") != NULL);
    dsd_neo_log_set_tap(count_group_row_warnings, NULL);

    struct {
        const char* path;
        int quiet;
        dsd_group_import_failure want;
        int open_errors;
    } k_cases[] = {
        {path, 1, DSD_GROUP_IMPORT_OK, 0},
        {"dsd-neo-test-tg-no-such-file.csv", 1, DSD_GROUP_IMPORT_NOT_FOUND, 0},
        {"dsd-neo-test-tg-no-such-file.csv", 0, DSD_GROUP_IMPORT_NOT_FOUND, 1},
        {dir, 1, DSD_GROUP_IMPORT_UNREADABLE, 0},
    };

    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        if (!st) {
            rc = 1;
            continue;
        }
        dsd_group_import_failure why = DSD_GROUP_IMPORT_NO_MEMORY;
        g_group_open_errors = 0;
        const int imported = csvGroupImportPathReported(k_cases[i].path, st, k_cases[i].quiet, &why);
        rc |= expect_true("import result", (imported == 0) == (k_cases[i].want == DSD_GROUP_IMPORT_OK));
        rc |= expect_true("import failure reason", why == k_cases[i].want);
        rc |= expect_true("open error logged only when not quiet", g_group_open_errors == k_cases[i].open_errors);
        free_test_state(st);
    }
    (void)remove(path);
    (void)dsd_test_rmdir(dir);
    return rc;
}

/* Every way a list comes to stand for a file sets the baseline: a startup import (a header-only file too) and an
 * export, which moves it to the export path. A path the list never read or wrote has none and is written as before. */
static int
test_group_startup_and_export_baseline(void) {
    char path[64], exported[64];
    int rc = load_report_file(path, sizeof path, "id,mode,name\n100,A,Dispatch\n");
    rc |= load_report_file(exported, sizeof exported, NULL);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("startup import", csvGroupImport(opts, st) == 0);
    rc |=
        expect_true("startup outside edit", write_group_bytes(path, "id,mode,name\n100,A,Dispatch\n200,A,Fire\n") == 0);
    rc |= expect_true("startup edit", dsd_tg_policy_set_mode(st, 100, 100, "B") == 0);
    rc |= expect_true("startup baseline refuses", dsd_tg_policy_write_group_file(opts, st) == 2);

    // The export path is new: written, and the list's baseline moves there.
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", exported);
    rc |= expect_true("export to a new path", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("export compares equal", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("export outside edit", write_group_bytes(exported, "id,mode,name\n100,A,Dispatch\n") == 0);
    rc |= expect_true("export baseline refuses", dsd_tg_policy_write_group_file(opts, st) == 2);
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("old file has no baseline now", dsd_tg_policy_write_group_file(opts, st) == 0);
    free_test_state(st);

    st = (dsd_state*)calloc(1, sizeof(*st));
    rc |= expect_true("header-only fixture", st && write_group_bytes(path, "id,mode,name\n") == 0);
    rc |= expect_true("startup header-only import", csvGroupImport(opts, st) == 0);
    rc |= expect_true("header-only outside edit", write_group_bytes(path, "id,mode,name\n500,A,Five\n") == 0);
    dsd_tg_policy_entry e;
    init_entry(&e, 100, "B", "", DSD_TG_POLICY_SOURCE_USER_LOCKOUT);
    rc |= expect_true("header-only lockout", dsd_tg_policy_append_exact(st, &e) == 0);
    rc |= expect_true("header-only baseline refuses", dsd_tg_policy_write_group_file(opts, st) == 2);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    (void)remove(exported);
    return rc;
}

/* An export of a list that was never loaded (no store yet) still makes the written file the list's baseline: an edit to
 * that file outside dsd-neo stops the next save instead of being overwritten by it. */
static int
test_group_empty_export_guards_its_file(void) {
    char path[64];
    int rc = load_report_file(path, sizeof path, NULL);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (rc != 0 || !opts || !st) {
        free(opts);
        free(st);
        return 1;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    rc |= expect_true("empty export written", dsd_tg_policy_write_group_file(opts, st) == 0);
    rc |= expect_true("empty export holds no rows", !dsd_tg_policy_has_entries(st));
    const char* edited = "id,mode,name\n100,A,Dispatch\n";
    rc |= expect_true("empty export edited outside", write_group_bytes(path, edited) == 0);
    rc |= expect_true("lockout after empty export", dsd_tg_policy_set_mode(st, 200, 200, "B") == 0);
    rc |= expect_true("empty export guards its file", dsd_tg_policy_write_group_file(opts, st) == 2);
    char text[128] = {0};
    rc |= expect_true("outside rows kept", read_group_text(path, text, sizeof text) == 0 && strcmp(text, edited) == 0);
    free_test_state(st);
    free(opts);
    (void)remove(path);
    return rc;
}

/* The Hold rule: a private call by either party, any other call by its target; never a group call by its source. The
   evaluators agree with it. */
static int
test_hold_matches_rule(void) {
    int rc = 0;
    rc |= expect_true("no hold matches nothing", dsd_tg_policy_hold_matches(0U, 1, 0U, 0U) == 0);
    rc |= expect_true("private caller held", dsd_tg_policy_hold_matches(1001U, 1, 1001U, 2002U) == 1);
    rc |= expect_true("private callee held", dsd_tg_policy_hold_matches(2002U, 1, 1001U, 2002U) == 1);
    rc |= expect_true("private neither held", dsd_tg_policy_hold_matches(3003U, 1, 1001U, 2002U) == 0);
    rc |= expect_true("group held", dsd_tg_policy_hold_matches(500U, 0, 1001U, 500U) == 1);
    rc |= expect_true("group talker not held", dsd_tg_policy_hold_matches(1001U, 0, 1001U, 500U) == 0);
    rc |= expect_true("wide target never matches its low bits",
                      dsd_tg_policy_hold_matches(1001U, 1, 0U, ((uint64_t)1U << 40U) | 1001U) == 0);

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!opts || !st) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    opts->trunk_tune_private_calls = 1;
    dsd_tg_policy_decision decision;
    st->tg_hold = 1001U;
    rc |= expect_true("private caller decision",
                      dsd_tg_policy_evaluate_private_call(opts, st, 1001U, 2002U, 0, 0, &decision) == 0
                          && decision.tg_hold_match == 1 && decision.tune_allowed == 1);
    rc |= expect_true("group talker decision",
                      dsd_tg_policy_evaluate_group_call(opts, st, 500U, 1001U, 0, 0, &decision) == 0
                          && decision.tg_hold_match == 0 && decision.tune_allowed == 0);
    free_test_state(st);
    free(opts);
    return rc;
}

/* Issue #1009: the allow list's refusal taken out of a decision on a call with no talkgroup leaves every other one. */
static int
test_lift_allow_list(void) {
    static const struct {
        const char* name;
        const char* row_zero; /* mode of the group list's row for 0, NULL for none */
        const char* radio;    /* the caller's radio row (mode, audio, record, stream), NULL for none */
        uint32_t hold;
        int group_calls;
        int tune, tg_tune;
        uint32_t reasons;
    } cases[] = {
        {"allow list alone", NULL, NULL, 0U, 1, 1, 1, 0U},
        {"hold", NULL, NULL, 999U, 1, 0, 0, DSD_TG_POLICY_BLOCK_HOLD},
        {"blocking row 0", "B", NULL, 0U, 1, 0, 0, DSD_TG_POLICY_BLOCK_MODE},
        {"allowing row 0", "A", NULL, 0U, 1, 1, 1, 0U},
        {"group calls off", NULL, NULL, 0U, 0, 0, 0, DSD_TG_POLICY_BLOCK_GROUP_DISABLED},
        {"blocked radio", NULL, "B", 0U, 1, 0, 1, DSD_TG_POLICY_BLOCK_SOURCE},
        {"muted radio", NULL, "A", 0U, 1, 1, 1, DSD_TG_POLICY_BLOCK_AUDIO},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        if (!st || !opts) {
            free(st);
            free(opts);
            return 1;
        }
        opts->trunk_tune_group_calls = cases[i].group_calls;
        opts->trunk_use_allow_list = 1;
        st->tg_hold = cases[i].hold;
        if (cases[i].row_zero) {
            rc |= expect_true("lift: row 0", add_exact_row(st, 0U, cases[i].row_zero, "All") == 0);
        }
        if (cases[i].radio) {
            const int blocked = strcmp(cases[i].radio, "B") == 0;
            rc |= expect_true("lift: radio row",
                              dsd_test_install_radio_policy(st, 1234U, cases[i].radio, 0, !blocked, !blocked) == 0);
        }
        dsd_tg_policy_decision d;
        dsd_tg_policy_evaluate_group_call(opts, st, 0U, 1234U, 0, 0, &d);
        dsd_tg_policy_lift_allow_list(&d);
        const int ok = d.tune_allowed == cases[i].tune && d.tg_tune_allowed == cases[i].tg_tune
                       && d.block_reasons == cases[i].reasons;
        if (!ok) {
            DSD_FPRINTF(stderr, "lift %s: tune %d tg %d reasons 0x%x\n", cases[i].name, d.tune_allowed,
                        d.tg_tune_allowed, (unsigned)d.block_reasons);
        }
        rc |= expect_true(cases[i].name, ok);
        /* A decision the allow list did not refuse is left as it is. */
        dsd_tg_policy_decision again = d;
        dsd_tg_policy_lift_allow_list(&again);
        rc |= expect_true("lift: nothing to lift", again.tune_allowed == d.tune_allowed
                                                       && again.tg_tune_allowed == d.tg_tune_allowed
                                                       && again.block_reasons == d.block_reasons);
        free_test_state(st);
        free(opts);
    }
    dsd_tg_policy_lift_allow_list(NULL);
    return rc;
}

/* The NXDN Type-C source fallback's decision for radio 1001 calling talkgroup 2002, and the plain group decision. */
static dsd_tg_policy_decision
eval_type_c(const dsd_opts* opts, const dsd_state* st, dsd_tg_policy_decision* plain) {
    dsd_tg_policy_decision d;
    (void)dsd_tg_policy_evaluate_group_call(opts, st, 2002U, 1001U, 0, 0, plain);
    (void)dsd_tg_policy_evaluate_group_source_fallback(opts, st, 2002U, 1001U, 0, 0, &d);
    return d;
}

static int
add_ranked_row(dsd_state* st, uint32_t id, const char* mode, int priority, uint8_t source) {
    dsd_tg_policy_entry e;
    init_entry(&e, id, mode, "Radio", source);
    e.priority = priority;
    e.preempt = 1U;
    e.audio = e.record = e.stream = 0U;
    return dsd_tg_policy_append_exact(st, &e);
}

/* A Type-C group call to a talkgroup with no row (issue #1008): the calling radio's exact row gives its priority and
   preemption, or refuses it (mode B/DE); it never admits, matches the Hold or decides media. */
static int
test_type_c_source_row_ranks_or_refuses(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    dsd_tg_policy_decision plain;
    rc |= expect_true("type-c radio row", add_ranked_row(st, 1001U, "A", 40, DSD_TG_POLICY_SOURCE_IMPORTED) == 0);
    dsd_tg_policy_decision d = eval_type_c(opts, st, &plain);
    rc |= expect_true("type-c radio row ranks the call", d.priority == 40 && d.preempt_requested == 1);
    rc |= expect_true("type-c radio row leaves media and labels to the talkgroup",
                      d.tune_allowed && d.audio_allowed && d.record_allowed && d.stream_allowed && d.block_reasons == 0U
                          && d.match == DSD_TG_POLICY_MATCH_NONE && d.mode[0] == '\0' && d.name[0] == '\0');
    d.priority = plain.priority;
    d.preempt_requested = plain.preempt_requested;
    rc |= expect_true("type-c radio row changes nothing else", decisions_equal(&d, &plain));

    dsd_opts* listed = (dsd_opts*)calloc(1, sizeof(*listed));
    if (!listed) {
        return 1;
    }
    listed->trunk_tune_group_calls = 1;
    listed->trunk_use_allow_list = 1;
    d = eval_type_c(listed, st, &plain);
    rc |= expect_true("type-c radio row admits nothing under -W",
                      !d.tune_allowed && d.audio_allowed == plain.audio_allowed
                          && d.block_reasons == (uint32_t)DSD_TG_POLICY_BLOCK_ALLOWLIST);
    listed->trunk_use_allow_list = 0;
    listed->record_unknown_only = 1;
    d = eval_type_c(listed, st, &plain);
    rc |= expect_true("type-c radio row does not make the talkgroup known", d.tune_allowed && d.record_allowed);
    free(listed);

    st->tg_hold = 1001U;
    d = eval_type_c(opts, st, &plain);
    rc |= expect_true("type-c hold on the radio does not match its group call",
                      !d.tg_hold_match && !d.tune_allowed && !d.audio_allowed
                          && d.block_reasons == (uint32_t)DSD_TG_POLICY_BLOCK_HOLD);
    st->tg_hold = 0U;

    static const char* const blocking[] = {"B", "DE"};
    for (size_t i = 0; i < 2; i++) {
        rc |= expect_true("type-c list cleared", dsd_tg_policy_clear(st) == 0);
        rc |= expect_true("type-c blocking row",
                          add_ranked_row(st, 1001U, blocking[i], 100, DSD_TG_POLICY_SOURCE_IMPORTED) == 0);
        d = eval_type_c(opts, st, &plain);
        rc |=
            expect_true("type-c blocking row refuses the call",
                        !d.tune_allowed && !d.tg_tune_allowed && d.block_reasons == (uint32_t)DSD_TG_POLICY_BLOCK_MODE);
        rc |= expect_true("type-c blocking row leaves media to the talkgroup",
                          d.audio_allowed && d.record_allowed && d.stream_allowed);
        rc |= expect_true("type-c blocking row ranks nothing", d.priority == 0 && d.preempt_requested == 0);
        rc |= expect_true("type-c blocking row is no radio-list block", !dsd_tg_policy_decision_only_radio_blocks(&d));
    }

    rc |= expect_true("type-c talkgroup row", add_exact_row(st, 2002U, "A", "Group") == 0);
    d = eval_type_c(opts, st, &plain);
    rc |= expect_true("type-c talkgroup's own row decides alone", d.tune_allowed && decisions_equal(&d, &plain));
    return rc;
}

/* Rows for talkgroups, and radio aliases, say nothing about the calling radio (issue #1008). */
static int
test_type_c_source_ignores_other_rows(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    static const char* const names[] = {"a range", "a digit pattern", "an imported alias", "a learned alias"};
    for (int kind = 0; kind < 4; kind++) {
        rc |= expect_true("type-c list cleared", dsd_tg_policy_clear(st) == 0);
        int added = -1;
        switch (kind) {
            case 0: added = add_range_row(st, 1000U, 1999U, "B", "Range"); break;
            case 1: added = add_pattern_row(st, "10xx", "B", "Pattern"); break;
            case 2: added = add_ranked_row(st, 1001U, "D", 90, DSD_TG_POLICY_SOURCE_IMPORTED); break;
            default: added = add_ranked_row(st, 1001U, "D", 90, DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS); break;
        }
        rc |= expect_true("type-c other row", added == 0);
        dsd_tg_policy_decision plain;
        const dsd_tg_policy_decision d = eval_type_c(opts, st, &plain);
        if (!d.tune_allowed || !decisions_equal(&d, &plain)) {
            DSD_FPRINTF(stderr, "FAIL: type-c radio judged by %s\n", names[kind]);
            rc = 1;
        }
    }
    return rc;
}

/* The final blocks are talkgroups': the called one's stand, one that shares the radio's number does not (issue #1008). */
static int
test_type_c_source_ledgers(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    rc |= expect_true("type-c list cleared", dsd_tg_policy_clear(st) == 0);
    rc |= expect_true("type-c radio row", add_exact_row(st, 1001U, "A", "Radio") == 0);
    for (int called = 0; called < 2; called++) {
        const uint32_t id = called ? 2002U : 1001U;
        dsd_tg_policy_decision plain;
        dsd_tg_policy_decision d;
        rc |= expect_true("type-c avoid", dsd_tg_policy_session_avoid_add(st, id) == 0);
        d = eval_type_c(opts, st, &plain);
        rc |= expect_true("type-c session avoid is the called talkgroup's", d.tune_allowed == !called);
        dsd_tg_policy_session_avoid_clear(st);
        rc |= expect_true("type-c skip", dsd_tg_policy_call_skip_arm(st, id, 0U, 0, dsd_decode_now_mono_s()) == 0);
        d = eval_type_c(opts, st, &plain);
        rc |= expect_true("type-c call skip is the called talkgroup's", d.tune_allowed == !called);
        dsd_tg_policy_call_skip_clear(st);
        (void)dsd_enc_lockout_note(st, id, 1, 0x84, 4);
        d = eval_type_c(opts, st, &plain);
        rc |= expect_true("type-c encryption lockout is the called talkgroup's", d.tune_allowed == !called);
        dsd_enc_lockout_clear_all(st);
    }
    return rc;
}

/* The radio ID list restricts a Type-C call once, after the talkgroup part: a radio it blocks is told apart from one its
   group-list row blocks (issue #1008). */
static int
test_type_c_source_radio_list(const dsd_opts* opts, dsd_state* st) {
    int rc = 0;
    dsd_tg_policy_decision plain;
    rc |= expect_true("type-c list cleared", dsd_tg_policy_clear(st) == 0);
    rc |= expect_true("type-c radio list", dsd_test_install_radio_policy(st, 1001U, "B", 0, 0, 0) == 0);
    rc |= expect_true("type-c radio row", add_ranked_row(st, 1001U, "A", 40, DSD_TG_POLICY_SOURCE_IMPORTED) == 0);
    dsd_tg_policy_decision d = eval_type_c(opts, st, &plain);
    rc |= expect_true("type-c radio-list block leaves the talkgroup part open",
                      !d.tune_allowed && d.tg_tune_allowed && d.tg_audio_allowed && d.tg_record_allowed
                          && d.tg_stream_allowed && !d.audio_allowed && d.radio_blocked && d.priority == 40);
    rc |= expect_true("type-c radio-list block is the only reason",
                      d.block_reasons == plain.block_reasons && dsd_tg_policy_decision_only_radio_blocks(&d));
    rc |= expect_true("type-c list cleared", dsd_tg_policy_clear(st) == 0);
    rc |= expect_true("type-c blocking row", add_exact_row(st, 1001U, "B", "Radio") == 0);
    d = eval_type_c(opts, st, &plain);
    rc |= expect_true("type-c group-list block beside it is no radio-list one",
                      !d.tune_allowed && !d.tg_tune_allowed && (d.block_reasons & DSD_TG_POLICY_BLOCK_MODE)
                          && !dsd_tg_policy_decision_only_radio_blocks(&d));
    (void)dsd_source_alias_clear(st);
    return rc;
}

static int
test_type_c_source_fallback(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
    if (!opts || !st) {
        free_test_state(st);
        free(opts);
        return 1;
    }
    opts->trunk_tune_group_calls = 1;
    int rc = test_type_c_source_row_ranks_or_refuses(opts, st);
    rc |= test_type_c_source_ignores_other_rows(opts, st);
    rc |= test_type_c_source_ledgers(opts, st);
    rc |= test_type_c_source_radio_list(opts, st);
    free_test_state(st);
    free(opts);
    return rc;
}

static int
read_whole_text(const char* path, char* out, size_t out_sz, size_t* len) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return 1;
    }
    *len = fread(out, 1, out_sz, fp);
    return fclose(fp) != 0 || *len == out_sz;
}

static int
grew(const char* before, const char* now) {
    return dsd_tg_policy_group_text_grew(before, strlen(before), now, strlen(now));
}

/* Aliases that the decoder learns and appends to a group file are told from every other change of it. */
static int
test_group_text_grew(void) {
    static const char* const texts[] = {
        "id,mode,name\n100,A,Dispatch\n",
        "id,mode,name,tags\n100,A,Dispatch,ops\n",
        "id,mode,name,priority,preempt,audio,record,stream\n100,A,Dispatch,5,false,on,on,on\n",
        "id,mode,name,priority,preempt,audio,record,stream,tags\n100,A,Dispatch,5,false,on,on,on,ops\n",
        "id,mode,name\n100,A,Dispatch",
    };
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    if (!opts) {
        return 1;
    }
    char path[64];
    char now[2048];
    size_t len = 0;
    for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
        const size_t before = strlen(texts[i]);
        dsd_state* st = (dsd_state*)calloc(1, sizeof(*st));
        const dsd_alias_scope scope = {.valid = 1U, .kind = DSD_ALIAS_SCOPE_DMR, .a = 0x1AU, .b = 2U};
        const dsd_alias_scope none = {0};
        rc |= load_report_file(path, sizeof path, NULL);
        rc |= expect_true("grew fixture", st && write_group_bytes(path, texts[i]) == 0);
        DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
        rc |= expect_true("grew load", dsd_tg_policy_reload_group_file(opts, st) == 0);
        rc |=
            expect_true("grew learn",
                        dsd_alias_learn_radio(opts, st, &scope, 300, "Unit, 1", "ALG:01") == DSD_TG_POLICY_LEARN_ADDED
                            && dsd_alias_learn_radio(opts, st, &scope, 301, "Unit 2", "") == DSD_TG_POLICY_LEARN_ADDED);
        rc |= expect_true("grew read", read_whole_text(path, now, sizeof now, &len) == 0);
        rc |= expect_true("grew", dsd_tg_policy_group_text_grew(texts[i], before, now, len) == 1);
        now[len < sizeof now ? len : 0U] = '\0';
        rc |= expect_true("not the other way", grew(now, texts[i]) == 0);
        /* A row that is not whole yet, and one learned without a scope: it looks like the user's own. */
        rc |= expect_true("cut row", dsd_tg_policy_group_text_grew(texts[i], before, now, len - 1U) == 0);
        rc |= expect_true("grew learn plain",
                          dsd_alias_learn_radio(opts, st, &none, 302, "Unit 3", "") == DSD_TG_POLICY_LEARN_ADDED);
        rc |= expect_true("plain read", read_whole_text(path, now, sizeof now, &len) == 0);
        rc |= expect_true("plain", dsd_tg_policy_group_text_grew(texts[i], before, now, len) == 0);
        free_test_state(st);
        (void)remove(path);
    }
    free(opts);
/* 256 letters: one more than an append writes of the metadata. */
#define LETTERS "abcdefghijklmnopqrstuvwxyzabcdef"
#define LONGEST LETTERS LETTERS LETTERS LETTERS LETTERS LETTERS LETTERS LETTERS
#define GROWN   "id,mode,name\n100,A,Dispatch\n"
    rc |= expect_true("by hand", grew(GROWN, GROWN "300,D,Unit,,scope=dmr:1A:2\n") == 1);
    rc |=
        expect_true("text stream",
                    grew("id,mode,name\r\n1,A,x\r\n", "id,mode,name\r\n1,A,x\r\n300,D,Unit,,scope=dmr:1A:2\r\n") == 1);
    static const char* const others[] = {
        GROWN,
        GROWN "\n",
        GROWN "300,DE,Unit,,scope=dmr:1A:2\n",
        GROWN "300,A,Unit,,scope=dmr:1A:2\n",
        GROWN "300-301,D,Unit,,scope=dmr:1A:2\n",
        GROWN "0,D,Unit,,scope=dmr:1A:2\n",
        GROWN "300,D,Unit,,scope=dmr:1A\n",
        GROWN "300,D,Unit,,scope=dmr:1a:2\n",
        GROWN "300,D,Unit,scope=bad,scope=dmr:1A:2\n",
        GROWN "300,D,Unit, scope=dmr:1:1,scope=dmr:1A:2\n",
        GROWN "300,D,Unit,a\rb,scope=dmr:1A:2\n",
        GROWN "300,D,Un\rit,,scope=dmr:1A:2\n",
        GROWN "300,D,Unit," LONGEST ",scope=dmr:1A:2\n",
        GROWN "+300,D,Unit,,scope=dmr:1A:2\n",
        GROWN "0300,D,Unit,,scope=dmr:1A:2\n",
        GROWN "300,D,Unit,\n",
        GROWN "300,D,Unit,,scope=dmr:1A:2",
        GROWN "300,D,Unit,,scope=dmr:1A:2\n301,A,Fire\n",
        "id,mode,name\n100,A,Dispatch 1\n300,D,Unit,,scope=dmr:1A:2\n",
        "id,mode,name\n300,D,Unit,,scope=dmr:1A:2\n",
    };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        rc |= expect_true(others[i], grew(GROWN, others[i]) == 0);
    }
#undef GROWN
#undef LONGEST
#undef LETTERS
    rc |= expect_true("in the middle of a row",
                      grew("id,mode,name\n10", "id,mode,name\n100,A,x\n300,D,Unit,,scope=dmr:1A:2\n") == 0);
    rc |= expect_true("another policy",
                      grew("id,mode,name,priority\n1,A,x,5\n", "id,mode,name,priority\n1,A,x,5\n"
                                                               "300,D,Unit,9,false,on,on,on,,scope=dmr:1A:2\n")
                          == 0);
    rc |= expect_true("from nothing", grew("", "id,mode,name,metadata,scope\n300,D,Unit,,scope=dmr:1A:2\n") == 0);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_preempt_env_refuses_non_finite();
    rc |= test_learn_exact();
    rc |= test_hold_matches_rule();
    rc |= test_type_c_source_fallback();
    rc |= test_snapshot_chain_identity();
    rc |= test_captured_selection();
    rc |= test_set_fields_remove_bounds();
    rc |= test_block_reason_labels();
    rc |= test_session_avoids();
    rc |= test_call_skips();
    rc |= test_ota_final_blocks();
    rc |= test_unlisted_group_call();
    rc |= test_ota_final_reasons_catch_all();
    rc |= test_record_unknown_only();
    rc |= test_record_unknown_only_patterns();
    rc |= test_set_fields_record();
    rc |= test_lockout_replaces_alias_metadata();
    rc |= test_snapshot_reclones_recreated_context();
    rc |= test_snapshot_reclones_recreated_empty_reload_context();
    rc |= test_lookup_and_precedence();
    rc |= test_policy_exact_lookup();
    rc |= test_upsert_modes();
    rc |= test_evaluator_behaviors();
    rc |= test_group_file_append_helper();
    rc |= test_append_metadata_not_tags();
    rc |= test_append_after_unterminated_line();
    rc |= test_group_text_grew();
    rc |= test_preemption_helpers();
    rc |= test_preemption_same_call_by_class();
    rc |= test_route_equality_zero_channels_use_freq();
    rc |= test_live_active_priority();
    rc |= test_reload_group_file();
    rc |= test_followed_call_bookkeeping();
    rc |= test_alias_rows_never_decide_talkgroup_policy();
    rc |= test_edits_prefer_talkgroup_rows();
    rc |= test_edit_version_tolerance();
    rc |= test_mode_edits_and_enumeration();
    rc |= test_group_file_rewrite();
    rc |= test_scan_row_policy_activity();
    rc |= test_pattern_precedence();
    rc |= test_catch_all_star();
    rc |= test_legacy_list_unchanged();
    rc |= test_pattern_row_rewrite_round_trip();
    rc |= test_bounds_edits_skip_pattern_rows();
    rc |= test_pattern_survives_snapshot_and_scan_context();
    rc |= test_row_token_edits_the_addressed_duplicate();
    rc |= test_row_token_stale_after_reload();
    rc |= test_selection_accepts_zero_start_range();
    rc |= test_pattern_row_edit_remove();
    rc |= test_session_avoid_count_pattern();
    rc |= test_unknown_private_endpoints();
    rc |= test_priority_refresh_pattern_and_unknown();
    rc |= test_private_refresh_keeps_reception_scope();
    rc |= test_learned_label_exact_scope();
    rc |= test_radio_policy_matrix();
    rc |= test_no_radio_policy_no_change();
    rc |= test_checked_zero_source_row();
    rc |= test_lift_allow_list();
    rc |= test_row_token_refuses_stray_pattern_text();
    rc |= test_group_label_from_range_and_pattern();
    rc |= test_alias_never_labels_talkgroup();
    rc |= test_group_load_report();
    rc |= test_group_startup_incomplete_not_written();
    rc |= test_group_rows_hash_canonical();
    rc |= test_group_rewrite_guard();
    rc |= test_group_append_tracks_baseline();
    rc |= test_group_startup_and_export_baseline();
    rc |= test_group_startup_missing_file_baseline();
    rc |= test_group_import_reports_why();
    rc |= test_group_check_is_quiet();
    rc |= test_group_empty_export_guards_its_file();
    rc |= test_group_append_leaves_a_deleted_file();
    rc |= test_group_append_makes_only_a_new_file();
    rc |= test_group_append_file_goes_meanwhile();
    rc |= test_group_append_after_two_startup_reads();
    rc |= test_group_list_goes_by_one_path();
    rc |= test_group_list_stays_with_its_file();
    return rc;
}
