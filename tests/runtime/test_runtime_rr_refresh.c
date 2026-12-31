// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The one refresh rule (<dsd-neo/runtime/radioreference_refresh.h>) on made-up systems: every way out, what a new
 * record holds, the bounds, too little memory, and the rule beside the terminal's and the window's of today, with each
 * difference named. RUNTIME_RR_REFRESH_RECORDED does the last on the recorded systems.
 *
 * Compiles the generators and the rule with their test hooks, so that allocations can be made to fail.
 */

#include "rr_internal.h"
#include "rr_live_refresh_rules.h"

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))

static int g_failures = 0;

enum { UNKNOWN_POLICY = 7, UNKNOWN_PROTOCOL = 99 };

/* A protocol that no build knows, as damaged memory would hold it. */
static dsd_rr_protocol
unknown_protocol(void) {
    const int raw = UNKNOWN_PROTOCOL;
    dsd_rr_protocol protocol = DSD_RR_PROTO_UNSUPPORTED;
    DSD_MEMCPY(&protocol, &raw, sizeof protocol);
    return protocol;
}

static void
expect(const char* what, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

static void
expect_str(const char* what, const char* got, const char* want) {
    if (got == NULL || strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s\n--- got ---\n%s\n--- want ---\n%s\n---\n", what, got != NULL ? got : "(null)",
                    want);
        g_failures++;
    }
}

static void
expect_num(const char* what, long long got, long long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %lld, want %lld)\n", what, got, want);
        g_failures++;
    }
}

/* ------------------------------------------------------------------------- */
/* A made-up system                                                           */
/* ------------------------------------------------------------------------- */

enum { SID = 4711, SITES = 4, TALKGROUPS = 6 };

#define GROUP_HEADER "DEC,Mode,Name,Category,(generated from RadioReference)\n"
#define CHAN_HEADER  "ChannelNumber(dec),frequency(Hz) (generated from RadioReference; do not delete this line)\n"
#define SCAN_HEADER  "ChannelNumber(dec),frequency(Hz),name,(generated from RadioReference; do not delete this line)\n"

/* The talkgroup list with each of the three listening policies. */
static const char k_group_keep[] =
    GROUP_HEADER "100,A,Desk,Office\n200,A,Partly\n300,A,Closed\n400,A,TG 400\n500,A,Yard\n";
static const char k_group_full[] =
    GROUP_HEADER "100,A,Desk,Office\n200,A,Partly\n300,DE,Closed\n400,A,TG 400\n500,A,Yard\n";
static const char k_group_partial[] =
    GROUP_HEADER "100,A,Desk,Office\n200,DE,Partly\n300,DE,Closed\n400,A,TG 400\n500,A,Yard\n";

typedef struct {
    dsd_rr_system_info info;
    dsd_rr_site_freq freqs[SITES][2];
    dsd_rr_site sites[SITES];
    dsd_rr_talkgroup talkgroups[TALKGROUPS];
    dsd_rr_refresh_system system;
} made_up;

static void
set_protocol(made_up* m, dsd_rr_protocol protocol) {
    m->info.protocol = protocol;
    m->info.supported = (protocol != DSD_RR_PROTO_UNSUPPORTED) ? 1 : 0;
    m->info.conventional = dsd_rr_protocol_is_conventional(protocol);
    m->info.trunked = dsd_rr_protocol_is_trunked(protocol);
}

static void
set_talkgroup(dsd_rr_talkgroup* tg, uint32_t id, const char* name, int enc, const char* category) {
    tg->tg_dec = id;
    tg->tg_dec_valid = 1;
    tg->enc = enc;
    (void)DSD_SNPRINTF(tg->alpha_tag, sizeof tg->alpha_tag, "%s", name);
    (void)DSD_SNPRINTF(tg->category, sizeof tg->category, "%s", category);
}

/* Sites 901 to 904, "North", "South", "East" and one without a name, each with a control channel; talkgroups 100 to
   500, out of order, one of them listed twice. */
static void
made_up_init(made_up* m, dsd_rr_protocol protocol) {
    static const char* const k_names[SITES] = {"North", "South", "East", ""};
    DSD_MEMSET(m, 0, sizeof *m);
    (void)DSD_SNPRINTF(m->info.name, sizeof m->info.name, "%s", "Example System");
    set_protocol(m, protocol);
    for (int i = 0; i < SITES; i++) {
        for (int f = 0; f < 2; f++) {
            m->freqs[i][f].freq_hz = 851012500LL + (100000LL * i) + (25000LL * f);
            m->freqs[i][f].lcn = f + 1;
            (void)DSD_SNPRINTF(m->freqs[i][f].ch_id, sizeof m->freqs[i][f].ch_id, "%d", (10 * (i + 1)) + f);
        }
        m->freqs[i][0].is_control = 1;
        m->sites[i].site_db_id = 901 + i;
        m->sites[i].site_number = i + 1;
        m->sites[i].freqs = m->freqs[i];
        m->sites[i].freq_count = 2U;
        (void)DSD_SNPRINTF(m->sites[i].descr, sizeof m->sites[i].descr, "%s", k_names[i]);
    }
    set_talkgroup(&m->talkgroups[0], 300U, "Closed", 2, "");
    set_talkgroup(&m->talkgroups[1], 100U, "Desk", 0, "Office");
    set_talkgroup(&m->talkgroups[2], 200U, "Partly", 1, "");
    set_talkgroup(&m->talkgroups[3], 500U, "Yard", 0, "");
    set_talkgroup(&m->talkgroups[4], 400U, "", 0, "");
    set_talkgroup(&m->talkgroups[5], 100U, "Desk again", 0, "");
    m->system.sid = SID;
    m->system.info = &m->info;
    m->system.sites = m->sites;
    m->system.site_count = SITES;
    m->system.talkgroups = m->talkgroups;
    m->system.talkgroup_count = TALKGROUPS;
    m->system.refreshed_at = 1700000500LL;
}

static void
record_init(dsd_rr_provenance* record, const char* kind, const char* site_ids, int partial_enc_as_de) {
    DSD_MEMSET(record, 0, sizeof *record);
    (void)DSD_SNPRINTF(record->kind, sizeof record->kind, "%s", kind);
    record->sid = SID;
    (void)DSD_SNPRINTF(record->site_ids, sizeof record->site_ids, "%s", site_ids);
    record->partial_enc_as_de = partial_enc_as_de;
    (void)DSD_SNPRINTF(record->system_name, sizeof record->system_name, "%s", "Earlier Name");
    (void)DSD_SNPRINTF(record->site_label, sizeof record->site_label, "%s", "Earlier Label");
    record->imported_at = 1600000000LL;
    record->recipe.present = 1;
    record->recipe.protocol = DSD_RR_PROTO_P25;
    record->recipe.tune_hz = 852000000LL;
    record->recipe.trunking = 1;
    record->recipe.simulcast = 1;
}

static void
expect_same_record(const char* what, const dsd_rr_provenance* got, const dsd_rr_provenance* want) {
    expect_str(what, got->kind, want->kind);
    expect_num(what, got->sid, want->sid);
    expect_str(what, got->site_ids, want->site_ids);
    expect_num(what, got->partial_enc_as_de, want->partial_enc_as_de);
    expect_str(what, got->system_name, want->system_name);
    expect_str(what, got->site_label, want->site_label);
    expect_num(what, got->imported_at, want->imported_at);
    expect_num(what, got->recipe.present, want->recipe.present);
    expect_num(what, (long long)got->recipe.protocol, (long long)want->recipe.protocol);
    expect_num(what, got->recipe.tune_hz, want->recipe.tune_hz);
    expect_num(what, got->recipe.trunking, want->recipe.trunking);
    expect_num(what, got->recipe.scan_list, want->recipe.scan_list);
    expect_num(what, got->recipe.simulcast, want->recipe.simulcast);
    expect_num(what, got->recipe.esk, want->recipe.esk);
}

static int
warned(const dsd_rr_refresh_result* result, const char* needle) {
    for (size_t i = 0; i < result->warnings.count; i++) {
        if (strstr(result->warnings.items[i].text, needle) != NULL) {
            return 1;
        }
    }
    return 0;
}

static int
same_text(const char* got, size_t got_len, const char* want, size_t want_len) {
    return got != NULL && want != NULL && got_len == want_len && memcmp(got, want, want_len) == 0;
}

/* One file through the rule. The caller frees @p result. */
static void
refresh_one(const made_up* m, const dsd_rr_provenance* record, int policy, dsd_rr_refresh_result* result) {
    const dsd_rr_refresh_file file = {record, policy};
    DSD_MEMSET(result, 0, sizeof *result);
    expect_num("the rule answers", dsd_rr_refresh_build(&m->system, &file, 1U, result), 0);
}

/* The file stays with @p outcome: no text, its own record and its own policy. */
static void
expect_stays(const char* what, const made_up* m, const dsd_rr_provenance* record, int policy,
             dsd_rr_refresh_outcome outcome) {
    dsd_rr_refresh_result result;
    refresh_one(m, record, policy, &result);
    expect_num(what, (long long)result.outcome, (long long)outcome);
    expect(what, result.text == NULL && result.text_len == 0U);
    expect_same_record(what, &result.record, record);
    if (policy != DSD_RR_TG_POLICY_LEGACY) {
        expect_num(what, result.policy, policy);
    }
    dsd_rr_refresh_results_free(&result, 1U);
}

/* The file is refreshed to @p text. */
static void
expect_done(const char* what, const made_up* m, const dsd_rr_provenance* record, int policy, const char* text) {
    dsd_rr_refresh_result result;
    refresh_one(m, record, policy, &result);
    expect_num(what, (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
    expect_str(what, result.text, text);
    expect_num(what, (long long)result.text_len, (long long)strlen(text));
    dsd_rr_refresh_results_free(&result, 1U);
}

/* ------------------------------------------------------------------------- */
/* Talkgroup lists                                                            */
/* ------------------------------------------------------------------------- */

static void
test_group_needs_no_site(void) {
    /* What was recorded, and the label the new record has. */
    static const struct {
        const char* what;
        const char* site_ids;
        const char* label;
    } k_cases[] = {
        {"a listed site", "902", "South"},
        {"a site without a name", "904", "Site 4"},
        {"no site recorded", "", "Earlier Label"},
        {"every site gone", "990,991", "Earlier Label"},
        {"a site without an id", "0,902", "Earlier Label"},
        {"a site named twice", "902,902", "Earlier Label"},
        {"a list that is none", "902,oops", "Earlier Label"},
    };

    static made_up m;
    dsd_rr_provenance record;
    made_up_init(&m, DSD_RR_PROTO_P25);
    for (size_t i = 0; i < COUNT_OF(k_cases); i++) {
        dsd_rr_refresh_result result;
        record_init(&record, "group", k_cases[i].site_ids, 0);
        refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
        expect_num(k_cases[i].what, (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
        expect_str(k_cases[i].what, result.text, k_group_full);
        expect_str(k_cases[i].what, result.record.site_label, k_cases[i].label);
        expect_str(k_cases[i].what, result.record.site_ids, k_cases[i].site_ids);
        dsd_rr_refresh_results_free(&result, 1U);
    }

    /* A list for all sites is called by none of them, and stays so. One site alone names it, as in an old record. */
    static const char* const k_unnamed[][2] = {{"901,902", ""}, {"902", "South"}};
    for (size_t i = 0; i < COUNT_OF(k_unnamed); i++) {
        dsd_rr_refresh_result result;
        record_init(&record, "group", k_unnamed[i][0], 0);
        record.site_label[0] = '\0';
        refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
        expect_num("a list without a label", (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
        expect_str("a list without a label", result.record.site_label, k_unnamed[i][1]);
        dsd_rr_refresh_results_free(&result, 1U);
    }

    /* Another site has its id now: the list still comes, and the label names neither of them. */
    dsd_rr_refresh_result shared;
    m.sites[2].site_db_id = 902;
    record_init(&record, "group", "902", 0);
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &shared);
    expect_str("a list whose site id is shared", shared.text, k_group_full);
    expect_str("its label", shared.record.site_label, "Earlier Label");
    dsd_rr_refresh_results_free(&shared, 1U);

    /* A system that lists no site at all. */
    m.system.sites = NULL;
    m.system.site_count = 0;
    expect_done("a system without sites", &m, &record, DSD_RR_TG_POLICY_LEGACY, k_group_full);
}

static void
test_group_policies(void) {
    static const struct {
        const char* what;
        int bit;
        int stored;
        const char* text;
        int policy;
        int new_bit;
    } k_cases[] = {
        {"the bit alone, off", 0, DSD_RR_TG_POLICY_LEGACY, k_group_full, DSD_RR_TG_EXCLUDE_FULL, 0},
        {"the bit alone, on", 1, DSD_RR_TG_POLICY_LEGACY, k_group_partial, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL, 1},
        {"keep all", 0, DSD_RR_TG_KEEP_ENABLED, k_group_keep, DSD_RR_TG_KEEP_ENABLED, 0},
        {"block the encrypted", 0, DSD_RR_TG_EXCLUDE_FULL, k_group_full, DSD_RR_TG_EXCLUDE_FULL, 0},
        {"block partly encrypted too", 1, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL, k_group_partial,
         DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL, 1},
        {"the policy wins over a bit that says more", 1, DSD_RR_TG_KEEP_ENABLED, k_group_keep, DSD_RR_TG_KEEP_ENABLED,
         0},
        {"the policy wins over a bit that says less", 0, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL, k_group_partial,
         DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL, 1},
    };

    static made_up m;
    made_up_init(&m, DSD_RR_PROTO_P25);
    for (size_t i = 0; i < COUNT_OF(k_cases); i++) {
        dsd_rr_provenance record;
        dsd_rr_refresh_result result;
        record_init(&record, "group", "901", k_cases[i].bit);
        refresh_one(&m, &record, k_cases[i].stored, &result);
        expect_str(k_cases[i].what, result.text, k_cases[i].text);
        expect_num(k_cases[i].what, result.policy, k_cases[i].policy);
        expect_num(k_cases[i].what, result.record.partial_enc_as_de, k_cases[i].new_bit);
        dsd_rr_refresh_results_free(&result, 1U);
    }
}

/* A policy nobody knows (a damaged one, or a newer program's) is not guessed at: the list stays. A channel map does not
   depend on it, and hands it back as it was. */
static void
test_unknown_policy(void) {
    static const int k_unknown[] = {UNKNOWN_POLICY, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL + 1, -1, INT_MIN, INT_MAX};
    static made_up m;
    made_up_init(&m, DSD_RR_PROTO_P25);
    for (size_t i = 0; i < COUNT_OF(k_unknown); i++) {
        dsd_rr_provenance record;
        dsd_rr_refresh_result result;
        record_init(&record, "group", "901", 1);
        expect_stays("a list with an unknown policy", &m, &record, k_unknown[i], DSD_RR_REFRESH_NOT_MADE);
        record_init(&record, "chan", "901", 1);
        refresh_one(&m, &record, k_unknown[i], &result);
        expect_num("a map with an unknown policy", (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
        expect_num("its policy", result.policy, k_unknown[i]);
        expect_num("its bit", result.record.partial_enc_as_de, 1);
        dsd_rr_refresh_results_free(&result, 1U);
    }
}

/* ------------------------------------------------------------------------- */
/* Channel maps                                                               */
/* ------------------------------------------------------------------------- */

static void
test_chan_follows_the_recorded_sites(void) {
    static made_up m;
    dsd_rr_provenance record;
    dsd_rr_refresh_result result;

    /* Repeaters in the recorded order, not in RadioReference's; the one that is gone is left out and counted. */
    made_up_init(&m, DSD_RR_PROTO_DMR_CONV);
    record_init(&record, "chan", "903,990,901", 1);
    refresh_one(&m, &record, DSD_RR_TG_KEEP_ENABLED, &result);
    expect_num("one repeater gone", (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
    expect_str("one repeater gone", result.text, SCAN_HEADER "1,851212500,East\n2,851012500,North\n");
    expect_num("one repeater gone: counted", (long long)result.sites_gone, 1);
    expect_str("one repeater gone: it can come back", result.record.site_ids, "903,990,901");
    expect_str("one repeater gone: the label", result.record.site_label, "2 repeaters");
    expect_num("a map keeps its policy too", (long long)result.policy, (long long)DSD_RR_TG_KEEP_ENABLED);
    dsd_rr_refresh_results_free(&result, 1U);

    /* A trunked site, by its id and not by its place or its number. */
    made_up_init(&m, DSD_RR_PROTO_DMR_TIER3);
    m.sites[0].site_number = 902;
    record_init(&record, "chan", "902", 1);
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_str("a trunked site", result.text, CHAN_HEADER "20,851112500\n21,851137500\n");
    expect_num("a trunked site: none gone", (long long)result.sites_gone, 0);
    expect_str("a trunked site: the label", result.record.site_label, "South");
    dsd_rr_refresh_results_free(&result, 1U);
}

static void
test_new_record(void) {
    static made_up m;
    dsd_rr_provenance record;
    dsd_rr_refresh_result result;
    made_up_init(&m, DSD_RR_PROTO_P25);
    record_init(&record, "chan", "903", 1);
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    dsd_rr_provenance want = record;
    (void)DSD_SNPRINTF(want.system_name, sizeof want.system_name, "%s", "Example System");
    (void)DSD_SNPRINTF(want.site_label, sizeof want.site_label, "%s", "East");
    want.imported_at = 1700000500LL;
    expect_same_record("name, label and time are new, and nothing else", &result.record, &want);
    dsd_rr_refresh_results_free(&result, 1U);

    /* RadioReference gives the system no name now: the one it had stays. */
    m.info.name[0] = '\0';
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_str("no name", result.record.system_name, "Earlier Name");
    dsd_rr_refresh_results_free(&result, 1U);

    /* A time before 1970 is none: the reader of a record would refuse it. */
    m.system.refreshed_at = -5;
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_num("no time", result.record.imported_at, 0);
    dsd_rr_refresh_results_free(&result, 1U);
}

/* ------------------------------------------------------------------------- */
/* Files that stay                                                            */
/* ------------------------------------------------------------------------- */

static void
test_records_that_rule_it_out(void) {
    static const struct {
        const char* what;
        const char* kind;
        int sid;
        const char* site_ids;
        dsd_rr_refresh_outcome outcome;
        int before_fetch; /* the record alone says so */
    } k_cases[] = {
        {"no kind", "", SID, "901", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"another kind", "iden", SID, "901", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"a kind that begins like one", "chans", SID, "901", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"a list of no system", "group", 0, "901", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"a map of no system", "chan", -1, "0", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"a map of no site", "chan", SID, "", DSD_RR_REFRESH_NO_ORIGIN, 1},
        {"a site without an id", "chan", SID, "901,0", DSD_RR_REFRESH_IDS_INCOMPLETE, 1},
        {"a site named twice", "chan", SID, "901,902,901", DSD_RR_REFRESH_IDS_INCOMPLETE, 1},
        {"a damaged list", "chan", SID, "901,,902", DSD_RR_REFRESH_IDS_INCOMPLETE, 1},
        {"a list of another system", "group", SID + 1, "901", DSD_RR_REFRESH_OTHER_SYSTEM, 0},
        {"a map of another system", "chan", SID + 1, "901", DSD_RR_REFRESH_OTHER_SYSTEM, 0},
    };

    static made_up m;
    made_up_init(&m, DSD_RR_PROTO_P25);
    for (size_t i = 0; i < COUNT_OF(k_cases); i++) {
        dsd_rr_provenance record;
        record_init(&record, k_cases[i].kind, k_cases[i].site_ids, 1);
        record.sid = k_cases[i].sid;
        expect_stays(k_cases[i].what, &m, &record, DSD_RR_TG_KEEP_ENABLED, k_cases[i].outcome);
        expect_num(k_cases[i].what, (long long)dsd_rr_refresh_record_refusal(&record),
                   (long long)(k_cases[i].before_fetch ? k_cases[i].outcome : DSD_RR_REFRESH_NONE));
    }

    /* A record that could not be read has an answer as well, and holds up nobody. */
    dsd_rr_refresh_result result;
    refresh_one(&m, NULL, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_num("no record", (long long)result.outcome, (long long)DSD_RR_REFRESH_NO_ORIGIN);
    expect("no record: nothing made up", result.record.kind[0] == '\0' && result.record.sid == 0);
    expect_num("no record: no policy either", result.policy, (long long)DSD_RR_TG_POLICY_LEGACY);
    expect_num("no record", (long long)dsd_rr_refresh_record_refusal(NULL), (long long)DSD_RR_REFRESH_NO_ORIGIN);
    dsd_rr_refresh_results_free(&result, 1U);
}

static void
test_systems_that_give_nothing(void) {
    static made_up m;
    dsd_rr_provenance group;
    dsd_rr_provenance chan;
    record_init(&group, "group", "901,902", 0);
    record_init(&chan, "chan", "901,902", 0);

    /* The kind did not resolve, or is none this program knows: neither half, whatever else is wrong. */
    const dsd_rr_protocol k_unknown[] = {DSD_RR_PROTO_UNSUPPORTED, unknown_protocol()};
    for (size_t i = 0; i < COUNT_OF(k_unknown); i++) {
        made_up_init(&m, k_unknown[i]);
        m.system.site_count = i == 0U ? SITES : 0U;
        expect_stays("a list of an unknown kind of system", &m, &group, DSD_RR_TG_KEEP_ENABLED,
                     DSD_RR_REFRESH_SYSTEM_UNKNOWN);
        expect_stays("a map of an unknown kind of system", &m, &chan, DSD_RR_TG_KEEP_ENABLED,
                     DSD_RR_REFRESH_SYSTEM_UNKNOWN);
    }

    made_up_init(&m, DSD_RR_PROTO_DMR_CONV);
    m.sites[0].site_db_id = 0;
    m.sites[1].site_db_id = 77;
    expect_stays("every site gone", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_SITES_GONE);
    m.sites[0].site_db_id = 901;
    expect_stays("one repeater left", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_NONE_LISTED);
    m.sites[1].site_db_id = 902;
    m.sites[3].site_db_id = 902;
    expect_stays("an id listed twice", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_SITE_SHARED);
    m.sites[0].site_db_id = 77;
    expect_stays("an id listed twice, the other gone", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_SITE_SHARED);

    /* Sites that are there and have no channel number, and a kind that has no channel map. */
    made_up_init(&m, DSD_RR_PROTO_EDACS_STD);
    m.freqs[0][0].lcn = -1;
    m.freqs[0][1].lcn = -1;
    record_init(&chan, "chan", "901", 0);
    expect_stays("no channel numbers", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_NONE_LISTED);
    made_up_init(&m, DSD_RR_PROTO_TETRA);
    expect_stays("a kind without a map", &m, &chan, DSD_RR_TG_EXCLUDE_FULL, DSD_RR_REFRESH_NONE_LISTED);

    /* No talkgroup at all is another answer than none with an ID that can be written: none, or past what fits. */
    m.system.talkgroup_count = 0;
    expect_stays("no talkgroup", &m, &group, DSD_RR_TG_KEEP_ENABLED, DSD_RR_REFRESH_NONE_LISTED);
    m.system.talkgroups = NULL;
    expect_stays("no talkgroups", &m, &group, DSD_RR_TG_KEEP_ENABLED, DSD_RR_REFRESH_NONE_LISTED);
    m.system.talkgroups = m.talkgroups;
    m.system.talkgroup_count = 2U;
    m.talkgroups[0].tg_dec_valid = 0;
    m.talkgroups[1].tg_dec = 0x1000000U;
    expect_stays("no talkgroup with an ID", &m, &group, DSD_RR_TG_KEEP_ENABLED, DSD_RR_REFRESH_NO_USABLE_ID);
    dsd_rr_refresh_result result;
    refresh_one(&m, &group, DSD_RR_TG_KEEP_ENABLED, &result);
    expect("the generator's reasons come along", warned(&result, "no usable ID") && warned(&result, "larger than"));
    dsd_rr_refresh_results_free(&result, 1U);
}

/* Each file has an answer in its place, with its own record and policy, whatever becomes of the others. */
static void
test_each_file_for_itself(void) {
    static made_up m;
    dsd_rr_provenance group;
    dsd_rr_provenance chan;
    dsd_rr_provenance other;
    made_up_init(&m, DSD_RR_PROTO_DMR_CONV);
    record_init(&group, "group", "990,991", 1);
    record_init(&chan, "chan", "990,991", 1);
    record_init(&other, "group", "901", 1);
    other.sid = SID + 1;
    const dsd_rr_refresh_file files[] = {{&chan, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL},
                                         {&other, DSD_RR_TG_EXCLUDE_FULL},
                                         {&group, DSD_RR_TG_KEEP_ENABLED},
                                         {NULL, DSD_RR_TG_POLICY_LEGACY}};
    dsd_rr_refresh_result results[COUNT_OF(files)];
    DSD_MEMSET(results, 0x5A, sizeof results); /* what an array holds before does not matter */
    expect_num("four files", dsd_rr_refresh_build(&m.system, files, COUNT_OF(files), results), 0);
    expect_num("the map stays", (long long)results[0].outcome, (long long)DSD_RR_REFRESH_SITES_GONE);
    expect_num("the map's sites are counted", (long long)results[0].sites_gone, 2);
    expect_same_record("the map keeps its record", &results[0].record, &chan);
    expect_num("the map keeps its policy", (long long)results[0].policy, (long long)DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL);
    expect_num("the other system's list stays", (long long)results[1].outcome, (long long)DSD_RR_REFRESH_OTHER_SYSTEM);
    expect_num("and keeps its policy", (long long)results[1].policy, (long long)DSD_RR_TG_EXCLUDE_FULL);
    expect_str("the list is refreshed", results[2].text, k_group_keep);
    expect_num("the unread one has an answer", (long long)results[3].outcome, (long long)DSD_RR_REFRESH_NO_ORIGIN);
    dsd_rr_refresh_results_free(results, COUNT_OF(files));

    /* The other way round: the list stays and the map is refreshed. */
    record_init(&chan, "chan", "901,902", 0);
    m.system.talkgroup_count = 0;
    const dsd_rr_refresh_file pair[] = {{&group, DSD_RR_TG_KEEP_ENABLED}, {&chan, DSD_RR_TG_POLICY_LEGACY}};
    expect_num("a pair", dsd_rr_refresh_build(&m.system, pair, COUNT_OF(pair), results), 0);
    expect_num("the list stays", (long long)results[0].outcome, (long long)DSD_RR_REFRESH_NONE_LISTED);
    expect_same_record("the list keeps its record", &results[0].record, &group);
    expect_num("the list keeps its policy", (long long)results[0].policy, (long long)DSD_RR_TG_KEEP_ENABLED);
    expect_num("the map is refreshed", (long long)results[1].outcome, (long long)DSD_RR_REFRESH_DONE);
    expect_num("the map's policy is what its bit says", (long long)results[1].policy,
               (long long)DSD_RR_TG_EXCLUDE_FULL);

    /* Nothing in a result is the caller's. */
    DSD_MEMSET(&chan, 0, sizeof chan);
    DSD_MEMSET(&m, 0, sizeof m);
    expect_str("the text is the result's own", results[1].text, SCAN_HEADER "1,851012500,North\n2,851112500,South\n");
    expect_str("the record is the result's own", results[1].record.system_name, "Example System");
    dsd_rr_refresh_results_free(results, COUNT_OF(pair));
    expect("freed results are empty", results[1].text == NULL && results[1].outcome == DSD_RR_REFRESH_NONE);
    dsd_rr_refresh_results_free(results, COUNT_OF(pair));
    dsd_rr_refresh_results_free(NULL, 2U);
}

static void
test_invalid_arguments(void) {
    static made_up m;
    dsd_rr_provenance record;
    dsd_rr_refresh_result result;
    made_up_init(&m, DSD_RR_PROTO_P25);
    record_init(&record, "group", "901", 0);
    const dsd_rr_refresh_file file = {&record, DSD_RR_TG_POLICY_LEGACY};
    dsd_rr_refresh_system no_info = m.system;
    no_info.info = NULL;
    dsd_rr_refresh_system no_sites = m.system;
    no_sites.sites = NULL;
    dsd_rr_refresh_system no_talkgroups = m.system;
    no_talkgroups.talkgroups = NULL;
    dsd_rr_site without_freqs[2] = {m.sites[0], m.sites[1]};
    without_freqs[1].freqs = NULL;
    dsd_rr_refresh_system no_freqs = m.system;
    no_freqs.sites = without_freqs;
    no_freqs.site_count = COUNT_OF(without_freqs);
    const dsd_rr_refresh_system* const k_bad[] = {NULL, &no_info, &no_sites, &no_talkgroups, &no_freqs};
    for (size_t i = 0; i < COUNT_OF(k_bad); i++) {
        DSD_MEMSET(&result, 0x5A, sizeof result);
        expect_num("a system that is none", dsd_rr_refresh_build(k_bad[i], &file, 1U, &result), -1);
        expect("its result is empty", result.outcome == DSD_RR_REFRESH_NONE && result.text == NULL
                                          && result.warnings.items == NULL && result.record.sid == 0);
    }
    expect_num("no files", dsd_rr_refresh_build(&m.system, NULL, 1U, &result), -1);
    expect_num("no results", dsd_rr_refresh_build(&m.system, &file, 1U, NULL), -1);
    expect_num("nothing to do", dsd_rr_refresh_build(&m.system, NULL, 0U, NULL), 0);
    without_freqs[1].freq_count = 0;
    expect_num("a site that lists no frequency", dsd_rr_refresh_build(&no_freqs, &file, 1U, &result), 0);
    dsd_rr_refresh_results_free(&result, 1U);

    /* More results than memory can hold: the array cannot be what it is said to be, so nothing is written to it. The
       size it would have wraps to that of one result or less. */
    result.sites_gone = 77U;
    expect_num("too many files", dsd_rr_refresh_build(&m.system, &file, (SIZE_MAX / sizeof result) + 1U, &result), -1);
    expect_num("and nothing written", (long long)result.sites_gone, 77);
}

/* ------------------------------------------------------------------------- */
/* Bounds                                                                     */
/* ------------------------------------------------------------------------- */

static size_t
rows_of(const char* text) {
    size_t rows = 0;
    for (const char* p = text; p != NULL && *p != '\0'; p++) {
        rows += (*p == '\n') ? 1U : 0U;
    }
    return rows;
}

/* @p count repeaters with ids from @p first_id on, all recorded: every one is in the new map.
   @return the length of the recorded list. */
static size_t
check_many_repeaters(made_up* m, size_t count, int first_id) {
    dsd_rr_site* sites = (dsd_rr_site*)calloc(count, sizeof *sites);
    dsd_rr_site_freq* freqs = (dsd_rr_site_freq*)calloc(count, sizeof *freqs);
    if (sites == NULL || freqs == NULL) {
        expect("memory for the repeaters", 0);
        free(sites);
        free(freqs);
        return 0;
    }
    dsd_rr_provenance record;
    record_init(&record, "chan", "", 0);
    size_t len = 0;
    for (size_t i = 0; i < count; i++) {
        freqs[i].freq_hz = 451000000LL + (12500LL * (long long)i);
        sites[i].freqs = &freqs[i];
        sites[i].freq_count = 1U;
        sites[i].site_db_id = first_id + (int)i;
        const int n = DSD_SNPRINTF(record.site_ids + len, sizeof record.site_ids - len, "%s%d", i == 0U ? "" : ",",
                                   sites[i].site_db_id);
        len += (n > 0) ? (size_t)n : 0U;
    }
    expect("the record holds every id", len < sizeof record.site_ids);
    m->system.sites = sites;
    m->system.site_count = count;
    dsd_rr_refresh_result result;
    refresh_one(m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_num("many repeaters", (long long)result.outcome, (long long)DSD_RR_REFRESH_DONE);
    expect_num("each has its row", (long long)rows_of(result.text), (long long)count + 1);
    char last[64];
    (void)DSD_SNPRINTF(last, sizeof last, "\n%zu,%lld\n", count, freqs[count - 1U].freq_hz);
    expect("the last one too", result.text != NULL && strstr(result.text, last) != NULL);
    char label[32];
    (void)DSD_SNPRINTF(label, sizeof label, "%zu repeaters", count);
    expect_str("the label counts them", result.record.site_label, label);
    expect_str("the record keeps every id", result.record.site_ids, record.site_ids);
    dsd_rr_refresh_results_free(&result, 1U);
    free(sites);
    free(freqs);
    return len;
}

static void
test_many_sites(void) {
    static made_up m;
    made_up_init(&m, DSD_RR_PROTO_DMR_CONV);
    expect_num("341 ids of five digits", (long long)check_many_repeaters(&m, 341U, 10000), 2045);
    expect_num("a list that fills the record", (long long)check_many_repeaters(&m, 341U, 99661),
               (long long)sizeof(((dsd_rr_provenance*)0)->site_ids) - 1);
    (void)check_many_repeaters(&m, 341U, 1000);
    (void)check_many_repeaters(&m, 342U, 1000); /* the terminal's rule stops here */
    (void)check_many_repeaters(&m, 531U, 1);    /* one to three digits */
}

static void
test_many_talkgroups(void) {
    enum { MANY = 20000 };

    static made_up m;
    dsd_rr_provenance record;
    dsd_rr_refresh_result result;
    made_up_init(&m, DSD_RR_PROTO_P25);
    record_init(&record, "group", "901", 0);
    dsd_rr_talkgroup* talkgroups = (dsd_rr_talkgroup*)calloc(MANY, sizeof *talkgroups);
    if (talkgroups == NULL) {
        expect("memory for the talkgroups", 0);
        return;
    }
    for (size_t i = 0; i < MANY; i++) {
        /* The highest first, and names of full length. */
        set_talkgroup(&talkgroups[i], (uint32_t)(MANY - i), "A name that fills the whole of its forty-nine byte", 0,
                      "");
    }
    m.system.talkgroups = talkgroups;
    m.system.talkgroup_count = MANY;
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_num("each talkgroup has its row", (long long)rows_of(result.text), MANY + 1);
    expect("the last one too", result.text != NULL && strstr(result.text, "\n20000,A,A name that") != NULL);
    expect("a shortened name is said", warned(&result, "20000 talkgroup name(s) were shortened"));
    dsd_rr_refresh_results_free(&result, 1U);
    free(talkgroups);
}

/* Fill @p out with @p text over and over, up to its last byte. */
static void
fill(char* out, size_t out_sz, const char* text) {
    const size_t len = strlen(text);
    for (size_t i = 0; i + 1U < out_sz; i++) {
        out[i] = text[i % len];
    }
    out[out_sz - 1U] = '\0';
}

static void
test_long_names(void) {
    static made_up m;
    dsd_rr_provenance record;
    dsd_rr_refresh_result result;
    made_up_init(&m, DSD_RR_PROTO_DMR_CONV);
    fill(m.info.name, sizeof m.info.name, "System ");
    /* Two bytes a letter, so a cut can fall into one: 49 and 95 bytes are both odd. */
    fill(m.sites[0].descr, sizeof m.sites[0].descr, "\xC3\xA9");
    m.sites[0].descr[sizeof m.sites[0].descr - 2U] = '\0';
    fill(m.talkgroups[0].alpha_tag, sizeof m.talkgroups[0].alpha_tag - 1U, "\xC3\xA9");

    record_init(&record, "group", "901", 0);
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    expect_str("a name as long as the field", result.record.system_name, m.info.name);
    expect_num("a label is cut between two letters", (long long)strlen(result.record.site_label), 94);
    char row[80];
    (void)DSD_SNPRINTF(row, sizeof row, "\n300,DE,%.48s\n", m.talkgroups[0].alpha_tag);
    expect("so is a talkgroup's name", result.text != NULL && strstr(result.text, row) != NULL);
    expect("and that is said", warned(&result, "1 talkgroup name(s) were shortened"));
    dsd_rr_refresh_results_free(&result, 1U);

    record_init(&record, "chan", "901,902", 0);
    refresh_one(&m, &record, DSD_RR_TG_POLICY_LEGACY, &result);
    (void)DSD_SNPRINTF(row, sizeof row, "\n1,851012500,%.48s\n", m.sites[0].descr);
    expect("a repeater's name too", result.text != NULL && strstr(result.text, row) != NULL);
    expect("and that is said as well", warned(&result, "1 repeater name(s) were shortened"));
    dsd_rr_refresh_results_free(&result, 1U);
}

/* ------------------------------------------------------------------------- */
/* Too little memory                                                          */
/* ------------------------------------------------------------------------- */

/* Every allocation fails once, with all after it: the answer is "too little memory" or the same text as ever, never
   that RadioReference lists nothing, and never another text. The text has at least @p least bytes. */
static void
check_memory(const char* what, const made_up* m, const dsd_rr_provenance* record, size_t least) {
    dsd_rr_refresh_result whole;
    refresh_one(m, record, DSD_RR_TG_KEEP_ENABLED, &whole);
    expect_num(what, (long long)whole.outcome, (long long)DSD_RR_REFRESH_DONE);
    expect(what, whole.text_len >= least);
    long working = 0;
    long refused = 0;
    for (int enough = 0; !enough && working < 1000; working++) {
        dsd_rr_refresh_result result;
        rr_test_alloc_fail_after(working);
        refresh_one(m, record, DSD_RR_TG_KEEP_ENABLED, &result);
        rr_test_alloc_fail_after(-1);
        if (result.outcome == DSD_RR_REFRESH_DONE) {
            expect(what, same_text(result.text, result.text_len, whole.text, whole.text_len));
            enough = result.warnings.count == whole.warnings.count;
        } else {
            expect_num(what, (long long)result.outcome, (long long)DSD_RR_REFRESH_NO_MEMORY);
            expect(what, result.text == NULL);
            expect_same_record(what, &result.record, record);
            expect_num(what, result.policy, DSD_RR_TG_KEEP_ENABLED);
            refused++;
        }
        dsd_rr_refresh_results_free(&result, 1U);
    }
    dsd_rr_refresh_results_free(&whole, 1U);
    expect(what, refused > 1 && working < 1000);
}

/* The same for the plan of an import of the first site, which the terminal's refresh reads as well: it fails as a
   whole, or it has both texts. A half is never missing from a plan that was built. */
static void
check_plan_memory(const char* what, const made_up* m) {
    static const size_t k_first[] = {0U};
    const dsd_rr_import_options options = {-1, -1, 1, DSD_RR_TG_POLICY_LEGACY};
    dsd_rr_import_plan whole;
    expect_num(what,
               dsd_rr_import_plan_build(&m->info, m->system.sites, m->system.site_count, k_first, 1U,
                                        m->system.talkgroups, m->system.talkgroup_count, &options, &whole),
               0);
    expect(what, whole.ok && whole.chan_csv_text != NULL && whole.group_csv_text != NULL);
    long working = 0;
    long refused = 0;
    for (int enough = 0; !enough && working < 1000; working++) {
        dsd_rr_import_plan plan;
        rr_test_alloc_fail_after(working);
        const int rc = dsd_rr_import_plan_build(&m->info, m->system.sites, m->system.site_count, k_first, 1U,
                                                m->system.talkgroups, m->system.talkgroup_count, &options, &plan);
        rr_test_alloc_fail_after(-1);
        if (rc == 0) {
            expect(what, plan.ok && plan.blocked_reason[0] == '\0');
            expect(what, same_text(plan.chan_csv_text, plan.chan_csv_len, whole.chan_csv_text, whole.chan_csv_len));
            expect(what, same_text(plan.group_csv_text, plan.group_csv_len, whole.group_csv_text, whole.group_csv_len));
            enough = plan.warnings.count == whole.warnings.count;
        } else {
            expect_num(what, rc, -1);
            expect(what, plan.chan_csv_text == NULL && plan.group_csv_text == NULL && plan.warnings.items == NULL
                             && plan.site_ids[0] == '\0' && plan.blocked_reason[0] == '\0');
            expect(what, plan.chan_csv_len == 0U && plan.group_csv_len == 0U && plan.warnings.count == 0U
                             && plan.site_count == 0 && plan.tune_hz == 0 && !plan.ok && !plan.awaiting_selection
                             && plan.site_label[0] == '\0' && plan.decode_flag[0] == '\0' && plan.freq_mhz[0] == '\0');
            refused++;
        }
        dsd_rr_import_plan_free(&plan);
    }
    dsd_rr_import_plan_free(&whole);
    expect(what, refused > 4 && working < 1000);
}

/* The terminal's refresh never says that RadioReference has nothing for the file when it was memory that failed. */
static void
check_terminal_memory(const char* what, const made_up* m, const dsd_rr_provenance* record) {
    const char* says = k_live_not_made;
    long working = 0;
    for (; says != NULL && working < 1000; working++) {
        char* text = NULL;
        size_t len = 0;
        rr_test_alloc_fail_after(working);
        says = live_terminal_refresh(&m->system, record, &text, &len);
        rr_test_alloc_fail_after(-1);
        expect(what, says != k_live_no_data && says != k_live_no_id);
        free(text);
    }
    expect(what, working > 1 && working < 1000);
}

enum { MANY_ROWS = 100 };

/* Give the first site many channels, numbered from @p first_channel on, and the system many talkgroups: both texts pass
   the 1,024 bytes that a text begins with. */
static void
give_many_rows(made_up* m, int first_channel) {
    static dsd_rr_site_freq freqs[MANY_ROWS];
    static dsd_rr_talkgroup talkgroups[MANY_ROWS];
    DSD_MEMSET(freqs, 0, sizeof freqs);
    DSD_MEMSET(talkgroups, 0, sizeof talkgroups);
    for (int i = 0; i < MANY_ROWS; i++) {
        freqs[i].freq_hz = 851012500LL + (25000LL * i);
        freqs[i].lcn = i + 1;
        (void)DSD_SNPRINTF(freqs[i].ch_id, sizeof freqs[i].ch_id, "%d", first_channel + i);
        freqs[i].is_control = (i == 0) ? 1 : 0;
        set_talkgroup(&talkgroups[i], 1000U + (uint32_t)i, "A desk", 0, "Office");
    }
    m->sites[0].freqs = freqs;
    m->sites[0].freq_count = MANY_ROWS;
    m->system.talkgroups = talkgroups;
    m->system.talkgroup_count = MANY_ROWS;
}

static void
test_too_little_memory(void) {
    static made_up m;
    dsd_rr_provenance record;
    static const dsd_rr_protocol k_protocols[] = {
        DSD_RR_PROTO_P25,    DSD_RR_PROTO_DMR_CONPLUS, DSD_RR_PROTO_DMR_TIER3, DSD_RR_PROTO_DMR_XPT,
        DSD_RR_PROTO_NXDN48, DSD_RR_PROTO_EDACS_STD,   DSD_RR_PROTO_P25_CONV};
    for (size_t i = 0; i < COUNT_OF(k_protocols); i++) {
        made_up_init(&m, k_protocols[i]);
        if (k_protocols[i] == DSD_RR_PROTO_DMR_CONPLUS) {
            m.freqs[0][0].ch_id[0] = '\0'; /* its channels end at 15 */
            m.freqs[0][1].ch_id[0] = '\0';
        }
        record_init(&record, "chan", "901,902", 0);
        check_memory("a map with too little memory", &m, &record, 1U);
        record_init(&record, "group", "901,902", 0);
        check_memory("a list with too little memory", &m, &record, 1U);
        if (k_protocols[i] != DSD_RR_PROTO_P25_CONV) { /* one repeater has no map */
            check_plan_memory("a plan with too little memory", &m);
        }
    }

    /* Texts that grow past what they begin with. The last is a P25 site with real channel identifiers. */
    static const struct {
        dsd_rr_protocol protocol;
        int first_channel;
    } k_many[] = {{DSD_RR_PROTO_DMR_TIER3, 100},
                  {DSD_RR_PROTO_DMR_XPT, 100},
                  {DSD_RR_PROTO_NXDN48, 100},
                  {DSD_RR_PROTO_P25, 100},
                  {DSD_RR_PROTO_P25, 4097}};

    for (size_t i = 0; i < COUNT_OF(k_many); i++) {
        made_up_init(&m, k_many[i].protocol);
        give_many_rows(&m, k_many[i].first_channel);
        record_init(&record, "chan", "901", 0);
        check_memory("a long map with too little memory", &m, &record, 1025U);
        check_terminal_memory("the terminal's long map with too little memory", &m, &record);
        record_init(&record, "group", "901", 0);
        check_memory("a long list with too little memory", &m, &record, 1025U);
        check_terminal_memory("the terminal's long list with too little memory", &m, &record);
        check_plan_memory("a long plan with too little memory", &m);
    }

    /* Real P25 channel identifiers are looked at with memory of their own; without it the map would be another one. */
    made_up_init(&m, DSD_RR_PROTO_P25);
    (void)DSD_SNPRINTF(m.freqs[0][0].ch_id, sizeof m.freqs[0][0].ch_id, "%d", 4097);
    (void)DSD_SNPRINTF(m.freqs[0][1].ch_id, sizeof m.freqs[0][1].ch_id, "%d", 4099);
    record_init(&record, "chan", "901", 0);
    expect_done("a map with channel identifiers", &m, &record, DSD_RR_TG_POLICY_LEGACY,
                CHAN_HEADER "4097,851012500\n4099,851037500\n");
    check_memory("a map with channel identifiers and too little memory", &m, &record, 1U);

    rr_test_alloc_fail_after(0);
    const dsd_rr_refresh_outcome before = dsd_rr_refresh_record_refusal(&record);
    char* text = NULL;
    size_t len = 0;
    const int chan = rr_generate_chan_text(DSD_RR_PROTO_P25, m.sites, 1U, &text, &len, NULL);
    const int public_chan = dsd_rr_generate_chan_csv(DSD_RR_PROTO_P25, m.sites, 1U, &text, &len, NULL);
    rr_test_alloc_fail_after(-1);
    expect_num("a record that cannot be looked at", (long long)before, (long long)DSD_RR_REFRESH_NO_MEMORY);
    expect_num("the generator tells it", chan, RR_GENERATE_NO_MEMORY);
    expect_num("the public one says what it always said", public_chan, -1);
    expect_num("a refusal is something else",
               rr_generate_chan_text(DSD_RR_PROTO_UNSUPPORTED, m.sites, 1U, &text, &len, NULL), RR_GENERATE_REFUSED);
}

/* ------------------------------------------------------------------------- */
/* Beside the rules of today                                                  */
/* ------------------------------------------------------------------------- */

/* What the three rules make of one file. NULL: a new text. */
typedef struct {
    const char* terminal;
    const char* window;
    dsd_rr_refresh_outcome outcome;
    int same_text; /* no two of them gave different texts */
} three_answers;

/* @p policy as the window's index holds it, or LIVE_NOT_STORED. */
static three_answers
ask_all(const made_up* m, const dsd_rr_provenance* record, int policy) {
    three_answers a;
    char* terminal = NULL;
    char* window = NULL;
    size_t terminal_len = 0;
    size_t window_len = 0;
    dsd_rr_refresh_result result;
    DSD_MEMSET(&a, 0, sizeof a);
    a.terminal = live_terminal_refresh(&m->system, record, &terminal, &terminal_len);
    a.window = live_window_refresh(&m->system, record, policy, &window, &window_len);
    refresh_one(m, record, policy == LIVE_NOT_STORED ? DSD_RR_TG_POLICY_LEGACY : policy, &result);
    a.outcome = result.outcome;
    a.same_text = 1;
    if (result.text != NULL && terminal != NULL) {
        a.same_text &= same_text(result.text, result.text_len, terminal, terminal_len);
    }
    if (result.text != NULL && window != NULL) {
        a.same_text &= same_text(result.text, result.text_len, window, window_len);
    }
    dsd_rr_refresh_results_free(&result, 1U);
    free(terminal);
    free(window);
    return a;
}

/* Where both rules give a new text and mean the same policy, the new rule gives the same bytes; where both keep the
   file, it does too. */
static void
test_agrees_where_they_agree(void) {
    static const char* const k_site_ids[] = {"901", "902,901", "903,990,901", "990", "901,990", "901,0", "904,903,902"};
    static made_up m;
    size_t refreshed = 0;
    for (int protocol = 0; protocol < (int)DSD_RR_PROTO_UNSUPPORTED; protocol++) {
        for (size_t i = 0; i < COUNT_OF(k_site_ids); i++) {
            for (int bit = 0; bit < 2; bit++) {
                for (int is_chan = 0; is_chan < 2; is_chan++) {
                    dsd_rr_provenance record;
                    made_up_init(&m, (dsd_rr_protocol)protocol);
                    record_init(&record, is_chan ? "chan" : "group", k_site_ids[i], bit);
                    const three_answers a = ask_all(&m, &record, LIVE_NOT_STORED);
                    if (a.terminal == NULL && a.window == NULL) {
                        expect("both refresh, and so does the rule", a.outcome == DSD_RR_REFRESH_DONE && a.same_text);
                        refreshed++;
                    } else if (a.terminal != NULL && a.window != NULL) {
                        expect("both keep the file, and so does the rule", a.outcome != DSD_RR_REFRESH_DONE);
                    }
                }
            }
        }
    }
    expect("enough of them were refreshed", refreshed > 200U);
}

typedef enum {
    MADE_AS_IS,
    MADE_KIND_UNKNOWN,
    MADE_WITHOUT_TALKGROUPS,
    MADE_WITH_342_SITES,
} made_change;

/* Each difference between the two rules, and between them and the new one, with what each of them says. */
static void
test_differences(void) {
    static const struct {
        const char* what;
        const char* kind;
        const char* site_ids;
        int policy;
        made_change change;
        const char* const* terminal; /* NULL: a new text */
        const char* const* window;
        dsd_rr_refresh_outcome outcome;
    } k_cases[] = {
        {"a list whose sites are gone: the window's", "group", "990", DSD_RR_TG_EXCLUDE_FULL, MADE_AS_IS, &k_live_gone,
         NULL, DSD_RR_REFRESH_DONE},
        {"a list that records no site: the window's", "group", "", DSD_RR_TG_EXCLUDE_FULL, MADE_AS_IS,
         &k_live_no_origin, NULL, DSD_RR_REFRESH_DONE},
        {"a map of more than 341 sites: the window's", "chan", "", DSD_RR_TG_EXCLUDE_FULL, MADE_WITH_342_SITES,
         &k_live_too_many, NULL, DSD_RR_REFRESH_DONE},
        {"a list of an unknown kind of system: the window's", "group", "901", DSD_RR_TG_EXCLUDE_FULL, MADE_KIND_UNKNOWN,
         &k_live_no_id, &k_live_unknown_kind, DSD_RR_REFRESH_SYSTEM_UNKNOWN},
        {"a map of an unknown kind of system: neither's, for both halves say the same", "chan", "901",
         DSD_RR_TG_EXCLUDE_FULL, MADE_KIND_UNKNOWN, &k_live_no_data, &k_live_not_made, DSD_RR_REFRESH_SYSTEM_UNKNOWN},
        {"a policy that is none: the window's", "group", "901", UNKNOWN_POLICY, MADE_AS_IS, NULL, &k_live_not_made,
         DSD_RR_REFRESH_NOT_MADE},
        {"a policy of 0 in the window's index: the bit, as the terminal reads it", "group", "901",
         DSD_RR_TG_POLICY_LEGACY, MADE_AS_IS, NULL, &k_live_not_made, DSD_RR_REFRESH_DONE},
        {"no policy in the window's index: all read the bit", "group", "901", LIVE_NOT_STORED, MADE_AS_IS, NULL, NULL,
         DSD_RR_REFRESH_DONE},
        {"an id with many zeros before it: all", "group", "0000000000000000000000000000000000000901",
         DSD_RR_TG_EXCLUDE_FULL, MADE_AS_IS, NULL, NULL, DSD_RR_REFRESH_DONE},
        {"no talkgroups: both", "group", "901", DSD_RR_TG_EXCLUDE_FULL, MADE_WITHOUT_TALKGROUPS, &k_live_no_data,
         &k_live_no_data, DSD_RR_REFRESH_NONE_LISTED},
    };

    static made_up m;
    static dsd_rr_site many[342];
    static dsd_rr_site_freq many_freqs[342];
    for (size_t i = 0; i < COUNT_OF(k_cases); i++) {
        dsd_rr_provenance record;
        made_up_init(&m, k_cases[i].change == MADE_WITH_342_SITES ? DSD_RR_PROTO_DMR_CONV : DSD_RR_PROTO_P25);
        record_init(&record, k_cases[i].kind, k_cases[i].site_ids, 0);
        if (k_cases[i].change == MADE_KIND_UNKNOWN) {
            set_protocol(&m, DSD_RR_PROTO_UNSUPPORTED);
        } else if (k_cases[i].change == MADE_WITHOUT_TALKGROUPS) {
            m.system.talkgroup_count = 0;
        } else if (k_cases[i].change == MADE_WITH_342_SITES) {
            size_t len = 0;
            for (size_t k = 0; k < COUNT_OF(many); k++) {
                many_freqs[k].freq_hz = 451000000LL + (12500LL * (long long)k);
                many[k].freqs = &many_freqs[k];
                many[k].freq_count = 1U;
                many[k].site_db_id = 1000 + (int)k;
                const int n = DSD_SNPRINTF(record.site_ids + len, sizeof record.site_ids - len, "%s%d",
                                           k == 0U ? "" : ",", many[k].site_db_id);
                len += (n > 0) ? (size_t)n : 0U;
            }
            m.system.sites = many;
            m.system.site_count = COUNT_OF(many);
        }
        const three_answers a = ask_all(&m, &record, k_cases[i].policy);
        const char* const text = "a new text";
        expect_str(k_cases[i].what, a.terminal != NULL ? a.terminal : text,
                   k_cases[i].terminal != NULL ? *k_cases[i].terminal : text);
        expect_str(k_cases[i].what, a.window != NULL ? a.window : text,
                   k_cases[i].window != NULL ? *k_cases[i].window : text);
        expect_num(k_cases[i].what, (long long)a.outcome, (long long)k_cases[i].outcome);
        expect(k_cases[i].what, a.same_text);
    }

    /* Keep all: the terminal's record has no room for it, and its refresh blocks what the user kept. */
    dsd_rr_provenance record;
    made_up_init(&m, DSD_RR_PROTO_P25);
    record_init(&record, "group", "901", 0);
    const three_answers keep = ask_all(&m, &record, DSD_RR_TG_KEEP_ENABLED);
    expect("keep all: both refresh, to different texts", keep.terminal == NULL && keep.window == NULL);
    expect("keep all: the new rule is not the terminal's", !keep.same_text);
    expect_done("keep all: it is the window's", &m, &record, DSD_RR_TG_KEEP_ENABLED, k_group_keep);
}

int
main(void) {
    test_group_needs_no_site();
    test_group_policies();
    test_unknown_policy();
    test_chan_follows_the_recorded_sites();
    test_new_record();
    test_records_that_rule_it_out();
    test_systems_that_give_nothing();
    test_each_file_for_itself();
    test_invalid_arguments();
    test_many_sites();
    test_many_talkgroups();
    test_long_names();
    test_too_little_memory();
    test_agrees_where_they_agree();
    test_differences();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    return 0;
}
