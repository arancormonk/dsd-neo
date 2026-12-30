// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * RUNTIME_IMPORT_RECORD_*: the record beside an imported file (dsd-neo/runtime/import_record.h), and that the writer
 * and the reader of today's records are what they were: rr_provenance_before.c is a copy of both. One case for each
 * run, named by the first argument.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "rr_provenance_before.h"
#include "test_support.h"

static char g_dir[DSD_TEST_PATH_MAX];

/* ---- a record as a file ---- */

static const char*
in_folder(const char* name) {
    enum { paths = 4 };

    static char at[paths][DSD_TEST_PATH_MAX];
    static size_t next;
    char* path = at[next++ % paths];
    assert(dsd_test_path_join(path, DSD_TEST_PATH_MAX, g_dir, name) == 0);
    return path;
}

/* The bytes @p text as an open file. */
static FILE*
opened(const char* text, size_t len) {
    const char* path = in_folder("record");
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL && fwrite(text, 1U, len, fp) == len && fclose(fp) == 0);
    fp = dsd_fopen_existing_regular_file(path, "rb");
    assert(fp != NULL);
    return fp;
}

static int
read_bytes(const char* text, size_t len, dsd_import_record* out) {
    FILE* fp = opened(text, len);
    const int rc = dsd_import_record_read_stream(fp, out);
    assert(fclose(fp) == 0);
    return rc;
}

static int
read_text(const char* text, dsd_import_record* out) {
    return read_bytes(text, strlen(text), out);
}

/* The record @p text, which is understood. */
static dsd_import_record
record_of(const char* text) {
    dsd_import_record record;
    assert(read_text(text, &record) == 0);
    return record;
}

/* What dsd_rr_provenance_read() makes of @p text. */
static int
read_today(const char* text, size_t len, dsd_rr_provenance* out) {
    FILE* fp = opened(text, len);
    const int rc = dsd_rr_provenance_read_stream(fp, out);
    assert(fclose(fp) == 0);
    return rc;
}

/* What an older program makes of it. */
static int
read_before(const char* text, size_t len, dsd_rr_provenance* out) {
    FILE* fp = opened(text, len);
    DSD_MEMSET(out, 0, sizeof *out);
    const int rc = rr_provenance_parse_before(fp, out);
    assert(fclose(fp) == 0);
    return rc;
}

static const char*
text_of(const dsd_import_record* record) {
    static char text[DSD_IMPORT_RECORD_TEXT_MAX];
    assert(dsd_import_record_text(record, text, sizeof text) == 0);
    return text;
}

static void
set_text(char* out, size_t size, const char* text) {
    const int n = DSD_SNPRINTF(out, size, "%s", text);
    assert(n >= 0 && (size_t)n < size);
}

static int
same_provenance(const dsd_rr_provenance* a, const dsd_rr_provenance* b) {
    return strcmp(a->kind, b->kind) == 0 && a->sid == b->sid && strcmp(a->site_ids, b->site_ids) == 0
           && a->partial_enc_as_de == b->partial_enc_as_de && strcmp(a->system_name, b->system_name) == 0
           && strcmp(a->site_label, b->site_label) == 0 && a->imported_at == b->imported_at
           && a->recipe.present == b->recipe.present && a->recipe.protocol == b->recipe.protocol
           && a->recipe.tune_hz == b->recipe.tune_hz && a->recipe.trunking == b->recipe.trunking
           && a->recipe.scan_list == b->recipe.scan_list && a->recipe.simulcast == b->recipe.simulcast
           && a->recipe.esk == b->recipe.esk;
}

/* The records the programs write today: each kind of half, with and without what can be missing. */
enum { SAMPLES = 24 };

static void
sample(int i, dsd_rr_provenance* p) {
    static const char* const k_names[] = {"Example System", "", "Zo\xC3\xAB \"a\" = b # c", "one\ntwo\ttab\x7F"};
    DSD_MEMSET(p, 0, sizeof *p);
    set_text(p->kind, sizeof p->kind, i % 2 == 0 ? "group" : "chan");
    p->sid = i < 20 ? 7000 + i : 0;
    set_text(p->site_ids, sizeof p->site_ids, i % 3 == 0 ? "" : "101,102");
    p->partial_enc_as_de = i % 3 == 1;
    set_text(p->system_name, sizeof p->system_name, k_names[i % 4]);
    set_text(p->site_label, sizeof p->site_label, k_names[(i + 1) % 4]);
    p->imported_at = 1700000000LL + i;
    p->recipe.protocol = DSD_RR_PROTO_UNSUPPORTED;
    if (i >= 6) {
        p->recipe = (dsd_rr_recipe){.present = 1,
                                    .protocol = DSD_RR_PROTO_P25,
                                    .tune_hz = 851000000LL + i,
                                    .trunking = i % 2 == 0,
                                    .scan_list = i % 2,
                                    .simulcast = i % 5 == 0,
                                    .esk = i % 7 == 0};
    }
}

/* ---- the cases ---- */

#define COMMENT "# dsd-neo RadioReference provenance. Regenerated on refresh; do not edit.\n"

static size_t
bytes_at(const char* path, char* out, size_t size) {
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    assert(fp != NULL);
    const size_t n = fread(out, 1U, size, fp);
    assert(fclose(fp) == 0 && n < size);
    return n;
}

/* What an older program writes, as bytes. Good for one more call. */
static const char*
text_before(const dsd_rr_provenance* p) {
    static char texts[2][DSD_IMPORT_RECORD_TEXT_MAX];
    static size_t next;
    char* text = texts[next++ % 2U];
    FILE* fp = dsd_fopen_private(in_folder("before"), "wb");
    assert(fp != NULL);
    rr_provenance_emit_before(fp, p);
    assert(fclose(fp) == 0);
    text[bytes_at(in_folder("before"), text, DSD_IMPORT_RECORD_TEXT_MAX)] = '\0';
    return text;
}

static void
case_same_bytes(void) {
    char now[DSD_IMPORT_RECORD_TEXT_MAX];
    char before[DSD_IMPORT_RECORD_TEXT_MAX];
    for (int i = 0; i < SAMPLES; i++) {
        dsd_rr_provenance p;
        sample(i, &p);
        assert(dsd_rr_provenance_write(in_folder("a.csv"), &p) == 0);
        FILE* fp =
            dsd_fopen_private(in_folder("before"), "w"); /* as it is written today, with the system's line ends */
        assert(fp != NULL);
        rr_provenance_emit_before(fp, &p);
        assert(fclose(fp) == 0);
        const size_t n = bytes_at(in_folder("a.csv.rr"), now, sizeof now);
        assert(n > 0U && n == bytes_at(in_folder("before"), before, sizeof before) && memcmp(now, before, n) == 0);

        /* The new writer has nothing to add to it, and always ends a line with one byte. */
        dsd_import_record record;
        DSD_MEMSET(&record, 0, sizeof record);
        record.rr = p;
        assert(strcmp(text_of(&record), text_before(&p)) == 0);

        /* And so it stays when it was read, by whichever reader. */
        dsd_rr_provenance got;
        dsd_rr_provenance old;
        const char* text = text_before(&p);
        assert(read_today(text, strlen(text), &got) == 0 && read_before(text, strlen(text), &old) == 0);
        assert(same_provenance(&got, &old));
        record = record_of(text);
        assert(same_provenance(&record.rr, &old) && record.unknown == 0 && !record.sites_left_out);
        assert(strcmp(text_of(&record), text_before(&old)) == 0);
    }
    dsd_import_record own;
    DSD_MEMSET(&own, 0, sizeof own);
    set_text(own.rr.kind, sizeof own.rr.kind, "src");
    own.rr.imported_at = 5;
    assert(strcmp(text_of(&own), COMMENT "kind = src\nsid = 0\nsite_ids = \npartial_enc_as_de = 0\nsystem_name = \n"
                                         "site_label = \nimported_at = 5\n")
           == 0);
}

static void
case_round_trip(void) {
    static const char* const k_kinds[] = {"group",   "chan",   "iden",   "src",    "keysDec",
                                          "keysHex", "vertex", "tgkeys", "targets"};
    for (size_t i = 0; i < sizeof k_kinds / sizeof k_kinds[0]; i++) {
        dsd_import_record record;
        DSD_MEMSET(&record, 0, sizeof record);
        set_text(record.rr.kind, sizeof record.rr.kind, k_kinds[i]);
        record.rr.imported_at = 1700000000LL;
        record.policy = 1;
        dsd_import_record_set_name(&record, "\xE5\x8C\x97 my = list.txt");
        record.counted = 1;
        record.usable = 120;
        record.malformed = 3;
        set_text(record.bundle, sizeof record.bundle, "0f3a-B_1.x");
        char text[DSD_IMPORT_RECORD_TEXT_MAX];
        set_text(text, sizeof text, text_of(&record));
        assert(strstr(text, "\nencryption_policy = 1\nname = \xE5\x8C\x97 my = list.txt\nrows = 120 3\n"
                            "bundle = 0f3a-B_1.x\n")
               != NULL);
        const dsd_import_record got = record_of(text);
        assert(strcmp(got.rr.kind, k_kinds[i]) == 0 && got.policy == 1 && got.counted && got.usable == 120
               && got.malformed == 3 && strcmp(got.name, record.name) == 0 && strcmp(got.bundle, record.bundle) == 0
               && got.unknown == 0 && got.rr.sid == 0 && got.rr.imported_at == 1700000000LL);
        assert(strcmp(text_of(&got), text) == 0);

        /* An older program reads what it knows. */
        dsd_rr_provenance old;
        assert(read_before(text, strlen(text), &old) == 0 && strcmp(old.kind, k_kinds[i]) == 0 && old.sid == 0
               && old.partial_enc_as_de == 0 && old.imported_at == 1700000000LL);
    }
    /* The largest one there can be has room. */
    dsd_import_record most;
    char fill[2100];
    DSD_MEMSET(&most, 0, sizeof most);
    DSD_MEMSET(fill, '1', sizeof fill);
    DSD_SNPRINTF(most.rr.kind, sizeof most.rr.kind, "targets");
    DSD_SNPRINTF(most.rr.site_ids, sizeof most.rr.site_ids, "%.*s", 2047, fill);
    DSD_SNPRINTF(most.rr.system_name, sizeof most.rr.system_name, "%.*s", 127, fill);
    DSD_SNPRINTF(most.rr.site_label, sizeof most.rr.site_label, "%.*s", 95, fill);
    DSD_SNPRINTF(most.name, sizeof most.name, "%.*s", 255, fill);
    DSD_SNPRINTF(most.bundle, sizeof most.bundle, "%.*s", 63, fill);
    most.rr.imported_at = 0x7FFFFFFFFFFFFFFFLL;
    most.rr.recipe = (dsd_rr_recipe){1, DSD_RR_PROTO_P25, 0x7FFFFFFFFFFFFFFFLL, 1, 1, 1, 1};
    most.policy = 0x7FFFFFFF;
    most.counted = 1;
    most.usable = 0x7FFFFFFF;
    most.malformed = 0x7FFFFFFF;
    const dsd_import_record got = record_of(text_of(&most));
    assert(same_provenance(&got.rr, &most.rr) && strcmp(got.name, most.name) == 0 && got.policy == most.policy
           && strcmp(got.bundle, most.bundle) == 0 && got.malformed == most.malformed);
    char small[600];
    assert(dsd_import_record_text(&most, small, sizeof small) == -1 && small[0] == '\0');
}

static void
case_policies(void) {
    static const struct {
        const char* keys;
        int policy;
        int bit;
        const char* written; /* of the policy; NULL: no key */
    } k_policies[] = {
        {"", 2, 0, NULL}, /* no answer: as the terminal program, which wrote it, takes it */
        {"partial_enc_as_de = 0\n", 2, 0, NULL},
        {"partial_enc_as_de = 1\n", 3, 1, NULL},
        {"partial_enc_as_de = 0\nencryption_policy = 1\n", 1, 0, "\nencryption_policy = 1\n"},
        {"encryption_policy = 1\npartial_enc_as_de = 1\n", 1, 0, "\nencryption_policy = 1\n"},
        {"partial_enc_as_de = 1\nencryption_policy = 2\n", 2, 0, NULL},
        {"encryption_policy = 3\n", 3, 1, NULL},
        {"partial_enc_as_de = 1\nencryption_policy = 0\n", 3, 1, NULL},
        {"partial_enc_as_de = 1\nencryption_policy = 9\n", 9, 1, "\nencryption_policy = 9\n"},
    };

    for (size_t i = 0; i < sizeof k_policies / sizeof k_policies[0]; i++) {
        char text[256];
        DSD_SNPRINTF(text, sizeof text, "kind = group\nsid = 7\n%s", k_policies[i].keys);
        dsd_import_record got = record_of(text);
        assert(got.policy == k_policies[i].policy && got.rr.partial_enc_as_de == k_policies[i].bit);
        const char* written = text_of(&got);
        const char* key = strstr(written, "\nencryption_policy = ");
        const size_t len = k_policies[i].written != NULL ? strlen(k_policies[i].written) : 0U;
        assert((key != NULL) == (len > 0U) && (key == NULL || strncmp(key, k_policies[i].written, len) == 0));
        assert(strstr(written, k_policies[i].bit ? "partial_enc_as_de = 1\n" : "partial_enc_as_de = 0\n") != NULL);
        dsd_rr_provenance old;
        assert(read_before(written, strlen(written), &old) == 0 && old.partial_enc_as_de == k_policies[i].bit);
        /* What the policy says goes before the bit; without one the bit says it. */
        got.rr.partial_enc_as_de = !k_policies[i].bit;
        got.policy = 2;
        assert(strstr(text_of(&got), "partial_enc_as_de = 0\n") != NULL);
        got.policy = 0;
        assert((strstr(text_of(&got), "partial_enc_as_de = 1\n") != NULL) == !k_policies[i].bit);
    }
}

/* @p count ids of five digits, and @p more. */
static void
ids(int count, const char* more, char* out, size_t size) {
    size_t len = 0;
    for (int i = 0; i < count; i++) {
        len += (size_t)DSD_SNPRINTF(out + len, size - len, "%s%d", i == 0 ? "" : ",", 10000 + i);
        assert(len < size);
    }
    set_text(out + len, size - len, more);
}

static void
case_sites(void) {
    static const struct {
        const char* more;
        int count;
        int fits;
    } k_lists[] = {
        {"", 341, 1},    {",1", 341, 1}, /* 2047 */
        {",12", 341, 0},                 /* cut it would end in ",1", and pass for a complete list of others */
        {"", 342, 0},    {"", 600, 0},
    };

    for (size_t i = 0; i < sizeof k_lists / sizeof k_lists[0]; i++) {
        for (int chan = 0; chan < 2; chan++) {
            char list[8192];
            char text[8400];
            ids(k_lists[i].count, k_lists[i].more, list, sizeof list);
            const char* kind = chan ? "chan" : "group";
            const char* kept = k_lists[i].fits ? list : "";
            DSD_SNPRINTF(text, sizeof text, "kind = %s\nsid = 7\nsite_ids = %s\nsystem_name = after\n", kind, list);
            const dsd_import_record got = record_of(text);
            assert(strcmp(got.rr.site_ids, kept) == 0 && got.sites_left_out == !k_lists[i].fits);
            assert(strcmp(got.rr.system_name, "after") == 0 && got.unknown == 0);
            dsd_rr_provenance today;
            assert(read_today(text, strlen(text), &today) == 0 && strcmp(today.site_ids, kept) == 0
                   && strcmp(today.system_name, "after") == 0);

            dsd_import_record made;
            char out[DSD_IMPORT_RECORD_TEXT_MAX];
            DSD_MEMSET(&made, 0, sizeof made);
            set_text(made.rr.kind, sizeof made.rr.kind, kind);
            made.rr.sid = 7;
            assert(dsd_import_record_set_sites(&made, list) == (k_lists[i].fits || !chan ? 0 : -1));
            assert(strcmp(made.rr.site_ids, kept) == 0 && made.sites_left_out == !k_lists[i].fits);
            /* A map without its sites is not written; a talkgroup list says nothing about them. */
            const int rc = dsd_import_record_text(&made, out, sizeof out);
            assert(rc == (k_lists[i].fits || !chan ? 0 : -1));
            assert(rc != 0 || (strstr(out, "\nsite_ids") != NULL) == k_lists[i].fits);
            assert(rc != 0 || record_of(out).sites_left_out == !k_lists[i].fits);
            assert(dsd_import_record_set_sites(&made, "1,2") == 0 && !made.sites_left_out);
        }
    }
    /* The user's own map never had any. */
    dsd_import_record own = record_of("kind = chan\nsid = 0\n");
    assert(own.sites_left_out && strstr(text_of(&own), "site_ids") == NULL);
}

/* A letter of @p n bytes. */
static const char*
letter(size_t n) {
    static const char* const k_letters[] = {"", "a", "\xC3\xAB", "\xE5\x8C\x97", "\xF0\x9F\x93\xBB"};
    return k_letters[n];
}

static void
case_long_texts(void) {
    static const struct {
        const char* key;
        size_t max;
    } k_texts[] = {{"system_name", 127}, {"site_label", 95}, {"name", 255}};

    for (size_t i = 0; i < sizeof k_texts / sizeof k_texts[0]; i++) {
        for (size_t n = 1; n <= 4U; n++) {
            for (size_t lead = 0; lead < n; lead++) {
                char value[1200] = "";
                char text[1300];
                size_t len = 0;
                while (len < lead) {
                    value[len++] = 'x';
                }
                while (len < 1000U) {
                    set_text(value + len, sizeof value - len, letter(n));
                    len += n;
                }
                DSD_SNPRINTF(text, sizeof text, "kind = group\n%s = %s\nsid = 9\n", k_texts[i].key, value);
                const dsd_import_record got = record_of(text);
                const char* kept = i == 0U ? got.rr.system_name : i == 1U ? got.rr.site_label : got.name;
                const size_t whole = lead + ((k_texts[i].max - lead) / n) * n;
                assert(strlen(kept) == whole && strncmp(kept, value, whole) == 0 && got.rr.sid == 9);
            }
        }
    }
    dsd_import_record record;
    char bytes[300];
    DSD_MEMSET(&record, 0, sizeof record);
    DSD_MEMSET(bytes, 0x80, sizeof bytes); /* no UTF-8 */
    bytes[299] = '\0';
    dsd_import_record_set_name(&record, bytes);
    assert(record.name[0] == '\0');
    DSD_MEMSET(bytes, 'a', 255U);
    dsd_import_record_set_name(&record, bytes);
    assert(strlen(record.name) == 255U);
    bytes[100] = '\x80';
    dsd_import_record_set_name(&record, bytes);
    assert(strlen(record.name) == 100U);
    bytes[200] = '\0'; /* one that fits is taken as it is */
    dsd_import_record_set_name(&record, bytes);
    assert(strcmp(record.name, bytes) == 0);
    dsd_import_record_set_name(&record, "short");
    assert(strcmp(record.name, "short") == 0);
    /* Blanks at the ends are gone before it is cut, and those that the cut leaves there too. */
    char wide[600];
    DSD_SNPRINTF(wide, sizeof wide, "%255s\t Metro  ", "");
    dsd_import_record_set_name(&record, wide);
    assert(strcmp(record.name, "Metro") == 0);
    DSD_SNPRINTF(wide, sizeof wide, "Metro%300sWest", "");
    dsd_import_record_set_name(&record, wide);
    assert(strcmp(record.name, "Metro") == 0);
    dsd_import_record_set_name(&record, " \n ");
    assert(record.name[0] == '\0');
}

static void
case_not_understood(void) {
    static const char* const k_texts[] = {
        "",
        COMMENT,
        "sid = 7\n",
        "kind =\nsid = 7\n",
        "kind = newer\n",
        "kind = Group\n",
        "kind = targetsX\n", /* cut it would be one that is known */
        "kind = group\nsid = x\n",
        "kind = group\nsid = -1\n",
        "kind = group\nsid = 99999999999\n",
        "kind = group\npartial_enc_as_de = 2\n",
        "kind = group\nimported_at = yesterday\n",
        "kind = group\nencryption_policy = keep\n",
        "kind = group\nencryption_policy = -1\n",
        "kind = group\nencryption_policy =\n",
        "kind = group\nbundle = ../x\n",
        "kind = group\nbundle = b1\nsid = 7\n",
        "kind = group\nbundle = b1.\n",
        "kind = group\nbundle = b1.RR\n",
        "kind = group\nbundle = nul\n",
        "kind = group\nbundle = COM1.x\n",
        "kind = group\nbundle = a/b\n",
        "kind = group\nbundle = .x\n",
        "kind = group\nbundle = a b\n",
        "kind = group\nbundle =\n",
        "kind = group\nbundle = Zo\xC3\xAB\n",
        "kind = group\nbundle = 1234567890123456789012345678901234567890123456789012345678901234\n",
    };
    for (size_t i = 0; i < sizeof k_texts / sizeof k_texts[0]; i++) {
        dsd_import_record got;
        DSD_MEMSET(&got, 0x55, sizeof got);
        if (read_text(k_texts[i], &got) != -1) {
            DSD_FPRINTF(stderr, "understood: %s\n", k_texts[i]);
            assert(0);
        }
        assert(got.rr.kind[0] == '\0' && got.rr.sid == 0 && got.name[0] == '\0' && got.bundle[0] == '\0');
        /* Today's reader says what it always said, but for a kind that it cut. */
        dsd_rr_provenance today;
        dsd_rr_provenance old;
        DSD_MEMSET(&today, 0, sizeof today);
        const int rc = read_today(k_texts[i], strlen(k_texts[i]), &today);
        assert(rc == read_before(k_texts[i], strlen(k_texts[i]), &old));
        assert(rc != 0 || same_provenance(&today, &old) || strcmp(old.kind, "targets") == 0);
        assert(strcmp(today.kind, "targets") != 0);
    }
}

static void
case_unknown_keys(void) {
    const char* text = "kind = group\nsid = 7\ncolour = blue\nsite_ids = 1\nShown = 3\nprotocol = newer\n"
                       "tune_hz = 851000000\njust words\n";
    const dsd_import_record got = record_of(text);
    assert(got.unknown == 3 && got.rr.sid == 7 && strcmp(got.rr.site_ids, "1") == 0 && !got.rr.recipe.present);
    const char* written = text_of(&got);
    assert(strstr(written, "blue") == NULL && strstr(written, "Shown") == NULL && strstr(written, "protocol") == NULL);
    assert(record_of(written).unknown == 0);
}

/* A line that does not fit in the reader is one line, and nothing of it is taken for another. */
static void
case_long_lines(void) {
    static char text[300000];
    dsd_import_record got;
    /* An older program breaks it after 2078 bytes, and takes the rest for the next line. */
    DSD_MEMSET(text, ' ', sizeof text);
    DSD_MEMCPY(text, "kind = group\nsid = 7\nnotes = ", 29U);
    DSD_MEMCPY(text + 13 + 8 + 2078 + 1, "sid = 5\nsystem_name = after\n", 29U);
    assert(read_text(text, &got) == 0 && got.rr.sid == 7 && strcmp(got.rr.system_name, "after") == 0
           && got.unknown == 1);
    dsd_rr_provenance today;
    assert(read_today(text, strlen(text), &today) == 0 && today.sid == 7);
    assert(read_before(text, strlen(text), &today) == 0 && today.sid == 5);

    /* A number is not cut either. */
    DSD_MEMSET(text, '0', 4000U);
    DSD_MEMCPY(text, "kind = group\nsid = ", 19U);
    DSD_MEMCPY(text + 3990, "9\n", 3U);
    assert(read_text(text, &got) == -1 && read_today(text, strlen(text), &today) == -1);

    /* A list that was cut with its line is not one, though what is left would fit. */
    char list[8192];
    for (int chan = 0; chan < 2; chan++) {
        ids(342, "", list, sizeof list);
        DSD_SNPRINTF(text, sizeof text, "kind = %s\nsid = 7\nsite_ids = %40s%s\n", chan ? "chan" : "group", "", list);
        assert(read_text(text, &got) == 0 && got.sites_left_out && got.rr.site_ids[0] == '\0');
        assert(read_today(text, strlen(text), &today) == 0 && today.site_ids[0] == '\0');
    }

    /* A NUL ends no value: a list would pass for a shorter one. */
    static const char k_nul[] = "kind = chan\nsid = 7\nsite_ids = 1,2\0,3\nsystem_name = after\n";
    assert(read_bytes(k_nul, sizeof k_nul - 1U, &got) == 0 && got.rr.site_ids[0] == '\0' && got.sites_left_out
           && strcmp(got.rr.system_name, "after") == 0);
    /* What a power cut makes of a file, and one that is far too long for a record. */
    DSD_MEMSET(text, 0, sizeof text);
    assert(read_bytes(text, 200U, &got) == -1);
    DSD_MEMSET(text, '\n', sizeof text);
    DSD_MEMCPY(text, "kind = group\n", 13U);
    assert(read_bytes(text, 262144U, &got) == 0 && read_bytes(text, 262145U, &got) == -1);
}

static void
case_rows(void) {
    static const struct {
        const char* rows;
        int counted;
        int usable;
        int malformed;
    } k_rows[] = {
        {"120 3", 1, 120, 3}, {"0 0", 1, 0, 0},     {"120", 0, 0, 0},
        {"", 0, 0, 0},        {"120 3 7", 0, 0, 0}, {"many 3", 0, 0, 0},
        {"-1 3", 0, 0, 0},    {"3 -1", 0, 0, 0},    {"99999999999 1", 0, 0, 0},
    };

    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        char text[128];
        DSD_SNPRINTF(text, sizeof text, "kind = group\nrows = %s\nsid = 7\n", k_rows[i].rows);
        const dsd_import_record got = record_of(text); /* an import all the same */
        assert(got.rr.sid == 7 && got.counted == k_rows[i].counted);
        assert(!got.counted || (got.usable == k_rows[i].usable && got.malformed == k_rows[i].malformed));
        assert((strstr(text_of(&got), "\nrows = ") != NULL) == k_rows[i].counted);
    }
    /* The last one counts, damaged or not. */
    assert(!record_of("kind = group\nrows = 120 3\nrows = damaged\n").counted);
    assert(record_of("kind = group\nrows = damaged\nrows = 120 3\n").counted);
}

/* What the writer refuses: it would be lost, or not be understood afterwards. */
static void
case_not_written(void) {
    for (int i = 0; i <= 14; i++) {
        dsd_import_record record = record_of("kind = chan\nsid = 7\nsite_ids = 1\nrows = 1 0\n");
        char out[DSD_IMPORT_RECORD_TEXT_MAX] = "x";
        switch (i) {
            case 0: break;
            case 1: record.rr.kind[0] = '\0'; break;
            case 2: set_text(record.rr.kind, sizeof record.rr.kind, "newer"); break;
            case 3: record.rr.sid = -1; break;
            case 4: record.policy = -1; break;
            case 5: record.usable = -1; break;
            case 6: record.malformed = -1; break;
            case 7: set_text(record.bundle, sizeof record.bundle, "b1"); break; /* beside a system id */
            case 8:
                record.rr.sid = 0;
                set_text(record.bundle, sizeof record.bundle, "b/1");
                break;
            case 9: record.sites_left_out = 1; break;
            case 10: record.rr.imported_at = -1; break;
            case 11:
                record.rr.sid = 0;
                set_text(record.bundle, sizeof record.bundle, "b1.rr");
                break;
            case 14:
                record.rr.recipe =
                    (dsd_rr_recipe){.present = 1, .protocol = DSD_RR_PROTO_UNSUPPORTED, .tune_hz = 851000000};
                break;
            default: /* it would not be read again, or without the recipe */
                record.rr.recipe = (dsd_rr_recipe){.present = 1, .protocol = DSD_RR_PROTO_P25, .tune_hz = 12 - i};
                break;
        }
        const int rc = dsd_import_record_text(&record, out, sizeof out);
        assert(rc == (i == 0 ? 0 : -1) && (out[0] == '\0') == (i != 0));
    }
}

/* A record that somebody opened in an editor. */
static void
case_line_ends(void) {
    const dsd_import_record got = record_of("\xEF\xBB\xBF# comment\r\n\r\n  kind\t=  group \r\nimported_at=7\r\nname = "
                                            "my list\r\nbundle = b1\r\nrows = 1 2");
    assert(strcmp(got.rr.kind, "group") == 0 && got.rr.imported_at == 7 && strcmp(got.name, "my list") == 0
           && strcmp(got.bundle, "b1") == 0 && got.counted && got.malformed == 2);
}

/* ---- main ---- */

static const struct {
    const char* name;
    void (*run)(void);
} k_cases[] = {
    {"same_bytes", case_same_bytes},
    {"round_trip", case_round_trip},
    {"policies", case_policies},
    {"sites", case_sites},
    {"long_texts", case_long_texts},
    {"not_understood", case_not_understood},
    {"unknown_keys", case_unknown_keys},
    {"long_lines", case_long_lines},
    {"rows", case_rows},
    {"not_written", case_not_written},
    {"line_ends", case_line_ends},
};

int
main(int argc, char** argv) {
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) == 0) {
            assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_import_record") != NULL);
            k_cases[i].run();
            assert(dsd_remove_tree(g_dir) == 0);
            return 0;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}
