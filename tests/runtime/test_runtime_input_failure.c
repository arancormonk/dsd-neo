// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #578: the session's input failure latch counts its writes (dsd_input_failure_generation()), so a caller can
 * tell whether anything wrote the latch between two reads even when the write repeats the failure latched, which a
 * compare of the values cannot. Every accepted write counts, a clear included, a read does not, and reports that device
 * threads make at the same time are each counted. Issue #647: beside it, the committed receiver ending, which only a
 * clear takes back. Issue #1027: a failure a failed open reported is the one a later successful open takes back; any
 * other failure holds until the session's reset against every later write, which is refused and does not count; the
 * receiver's ending is published with its failure in one write; a rollback puts a failure back only over the write it
 * undoes.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/input_failure.h>
#include <stdio.h>

static int
expect_uint(const char* label, unsigned int got, unsigned int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %u want %u\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_latch(const char* label, int kind, int code, int open_failure) {
    dsd_input_failure_record record;
    dsd_input_failure_get_record(&record);
    if (record.kind != kind || record.native_code != code || record.open_failure != open_failure) {
        DSD_FPRINTF(stderr, "%s: got kind %d code %d open %d, want kind %d code %d open %d\n", label, record.kind,
                    record.native_code, record.open_failure, kind, code, open_failure);
        return 1;
    }
    dsd_input_failure plain;
    dsd_input_failure_get(&plain);
    return expect_uint(label, (unsigned int)(plain.kind == kind && plain.native_code == code), 1U);
}

static int
test_every_accepted_write_counts(void) {
    int rc = 0;
    dsd_input_failure_clear();
    const unsigned int start = dsd_input_failure_generation();
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -7);
    rc |= expect_uint("an open report counts", dsd_input_failure_generation(), start + 1U);
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -7);
    rc |= expect_uint("an open report of the failure latched counts", dsd_input_failure_generation(), start + 2U);
    rc |= expect_latch("the latch holds the open report", DSD_INPUT_FAILURE_DEVICE, -7, 1);
    rc |= expect_uint("a read does not count", dsd_input_failure_generation(), start + 2U);
    dsd_input_failure_record record;
    dsd_input_failure_get_record(&record);
    rc |= expect_uint("the record carries the write count", record.generation, start + 2U);
    dsd_input_failure_clear();
    rc |= expect_uint("a clear counts", dsd_input_failure_generation(), start + 3U);
    dsd_input_failure_clear();
    rc |= expect_uint("a clear of a clear latch counts", dsd_input_failure_generation(), start + 4U);
    dsd_input_failure_open_succeeded();
    rc |=
        expect_uint("a successful open over a clear latch writes nothing", dsd_input_failure_generation(), start + 4U);
    dsd_input_failure_report(DSD_INPUT_FAILURE_NONE, 0);
    rc |= expect_uint("a report of NONE over a clear latch counts", dsd_input_failure_generation(), start + 5U);
    dsd_input_failure_report(DSD_INPUT_FAILURE_FILE, 5);
    rc |= expect_uint("a non-open report counts", dsd_input_failure_generation(), start + 6U);
    rc |= expect_latch("the latch holds the non-open report", DSD_INPUT_FAILURE_FILE, 5, 0);
    dsd_input_failure_clear();
    return rc;
}

static int
test_successful_open_clears_only_an_open_failure(void) {
    int rc = 0;
    dsd_input_failure_clear();
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_REFUSED, 111);
    const unsigned int generation = dsd_input_failure_generation();
    dsd_input_failure_open_succeeded();
    rc |= expect_latch("a successful open clears an open failure", DSD_INPUT_FAILURE_NONE, 0, 0);
    rc |= expect_uint("the clear counts", dsd_input_failure_generation(), generation + 1U);
    /* An ordinary report over an open failure replaces it, and is no open's to take back. */
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
    dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -19);
    const unsigned int held = dsd_input_failure_generation();
    dsd_input_failure_open_succeeded();
    rc |= expect_latch("a successful open keeps a non-open failure", DSD_INPUT_FAILURE_DEVICE, -19, 0);
    rc |= expect_uint("the refused clear does not count", dsd_input_failure_generation(), held);
    dsd_input_failure_clear();
    return rc;
}

/* A non-open failure, then an open that fails and one that succeeds (a switch, and the switch back): the failure that
   ended or failed the run survives both, for FILE (a replay that could not be read), DEVICE (a receiver) and
   CONFIGURATION (a restored rate that cannot run the analog filter). */
static int
test_non_open_failure_survives_a_failed_then_successful_open(void) {
    int rc = 0;

    const struct {
        const char* label;
        dsd_input_failure_kind kind;
        int code;
    } cases[] = {
        {"FILE", DSD_INPUT_FAILURE_FILE, -5},
        {"DEVICE", DSD_INPUT_FAILURE_DEVICE, -19},
        {"CONFIGURATION", DSD_INPUT_FAILURE_CONFIGURATION, 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        dsd_input_failure_clear();
        dsd_input_failure_report(cases[i].kind, cases[i].code);
        const unsigned int generation = dsd_input_failure_generation();
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
        rc |= expect_latch(cases[i].label, cases[i].kind, cases[i].code, 0);
        dsd_input_failure_open_succeeded();
        rc |= expect_latch(cases[i].label, cases[i].kind, cases[i].code, 0);
        dsd_input_failure_report(DSD_INPUT_FAILURE_NONE, 0);
        rc |= expect_latch(cases[i].label, cases[i].kind, cases[i].code, 0);
        dsd_input_failure_report(DSD_INPUT_FAILURE_NETWORK, 104);
        rc |= expect_latch(cases[i].label, cases[i].kind, cases[i].code, 0);
        rc |= expect_uint(cases[i].label, dsd_input_failure_generation(), generation);
    }
    dsd_input_failure_clear();
    rc |= expect_latch("the session's reset clears it", DSD_INPUT_FAILURE_NONE, 0, 0);
    return rc;
}

static int
test_receiver_ending_is_one_write_until_clear(void) {
    int rc = 0;
    dsd_input_failure_clear();
    rc |= expect_uint("a clear session has no receiver ending", (unsigned int)dsd_input_failure_receiver_ended(), 0U);
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -1);
    rc |=
        expect_uint("a report alone commits no receiver ending", (unsigned int)dsd_input_failure_receiver_ended(), 0U);
    const unsigned int generation = dsd_input_failure_generation();
    dsd_input_failure_report_receiver_end(DSD_INPUT_FAILURE_DEVICE, -19);
    rc |= expect_uint("the ending holds", (unsigned int)dsd_input_failure_receiver_ended(), 1U);
    rc |= expect_latch("the ending's failure replaces an open failure", DSD_INPUT_FAILURE_DEVICE, -19, 0);
    rc |= expect_uint("the ending is one write", dsd_input_failure_generation(), generation + 1U);
    /* Nothing written after it takes it back: a restore, a report, an open. */
    dsd_input_failure_report(DSD_INPUT_FAILURE_NONE, 0);
    dsd_input_failure_open_succeeded();
    dsd_input_failure_record none = {DSD_INPUT_FAILURE_NONE, 0, 0, 0U};
    rc |= expect_uint("a restore over it is refused",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(generation + 1U, &none, 1, NULL), 0U);
    rc |= expect_uint("later writes keep the ending", (unsigned int)dsd_input_failure_receiver_ended(), 1U);
    rc |= expect_latch("later writes keep its failure", DSD_INPUT_FAILURE_DEVICE, -19, 0);
    rc |= expect_uint("and do not count", dsd_input_failure_generation(), generation + 1U);
    dsd_input_failure_clear();
    rc |= expect_uint("a clear takes the ending back", (unsigned int)dsd_input_failure_receiver_ended(), 0U);
    rc |= expect_uint("the clear counts", dsd_input_failure_generation(), generation + 2U);

    /* A non-open failure before it keeps its kind and code; the ending is committed all the same. */
    dsd_input_failure_report(DSD_INPUT_FAILURE_DEVICE, -12);
    const unsigned int held = dsd_input_failure_generation();
    dsd_input_failure_report_receiver_end(DSD_INPUT_FAILURE_DEVICE, -19);
    rc |= expect_uint("the ending is committed over a non-open failure",
                      (unsigned int)dsd_input_failure_receiver_ended(), 1U);
    rc |= expect_latch("the non-open failure keeps its code", DSD_INPUT_FAILURE_DEVICE, -12, 0);
    rc |= expect_uint("the refused write does not count", dsd_input_failure_generation(), held);
    dsd_input_failure_clear();
    return rc;
}

static int
test_restore_writes_only_over_the_write_it_undoes(void) {
    int rc = 0;
    dsd_input_failure_clear();
    const dsd_input_failure_record before = {DSD_INPUT_FAILURE_REFUSED, 111, 1, 0U};
    /* The change's own write, then the restore of the failure from before it. */
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -5);
    dsd_input_failure_record change;
    dsd_input_failure_get_record(&change);
    unsigned int after = 0U;
    rc |= expect_uint("a restore on its generation writes",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(change.generation, &before, 0, &after), 1U);
    rc |= expect_latch("the restore puts the record back", DSD_INPUT_FAILURE_REFUSED, 111, 1);
    rc |= expect_uint("the restore counts, and says the count", after, change.generation + 1U);
    rc |= expect_uint("the count read agrees", dsd_input_failure_generation(), after);

    /* A write since the generation the restore saved wins, a same-valued one included. */
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_REFUSED, 111);
    const dsd_input_failure_record none = {DSD_INPUT_FAILURE_NONE, 0, 0, 0U};
    rc |= expect_uint("a stale restore is refused",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(after, &none, 0, &after), 0U);
    rc |= expect_latch("a stale restore changes nothing", DSD_INPUT_FAILURE_REFUSED, 111, 1);
    rc |= expect_uint("a stale restore does not count", after, dsd_input_failure_generation());

    /* also_over_clear: a latch an open cleared since takes the restore, one holding an open failure does not. */
    const unsigned int stale = after;
    dsd_input_failure_open_succeeded();
    rc |= expect_uint("a restore over a cleared latch writes",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(stale, &before, 1, NULL), 1U);
    rc |= expect_latch("over a cleared latch", DSD_INPUT_FAILURE_REFUSED, 111, 1);
    dsd_input_failure_report_open(DSD_INPUT_FAILURE_TIMEOUT, 110);
    rc |= expect_uint("a restore over a newer open failure is refused",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(stale, &none, 1, NULL), 0U);
    rc |= expect_latch("the newer open failure stays", DSD_INPUT_FAILURE_TIMEOUT, 110, 1);

    /* Never over a non-open failure, even on its own generation. */
    dsd_input_failure_report(DSD_INPUT_FAILURE_FILE, -5);
    const unsigned int file_generation = dsd_input_failure_generation();
    rc |= expect_uint("a restore over a non-open failure is refused",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(file_generation, &none, 1, &after), 0U);
    rc |= expect_latch("the non-open failure stays", DSD_INPUT_FAILURE_FILE, -5, 0);
    rc |= expect_uint("the refused restore does not count", after, file_generation);
    rc |= expect_uint("a NULL record is refused",
                      (unsigned int)dsd_input_failure_restore_if_unchanged(file_generation, NULL, 1, NULL), 0U);
    dsd_input_failure_clear();
    return rc;
}

enum { k_reporters = 4, k_reports = 5000 };

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    reporter_thread(void* arg) {
    (void)arg;
    for (int i = 0; i < k_reports; ++i) {
        dsd_input_failure_report_open(DSD_INPUT_FAILURE_DEVICE, -1);
    }
    DSD_THREAD_RETURN;
}

static int
test_concurrent_reports_each_count(void) {
    dsd_input_failure_clear();
    const unsigned int start = dsd_input_failure_generation();
    dsd_thread_t threads[k_reporters];
    int started = 0;
    int rc = 0;
    for (; started < k_reporters; ++started) {
        if (dsd_thread_create(&threads[started], reporter_thread, NULL) != 0) {
            rc = 1;
            break;
        }
    }
    for (int i = 0; i < started; ++i) {
        if (dsd_thread_join(threads[i]) != 0) {
            rc = 1;
        }
    }
    if (rc != 0) {
        DSD_FPRINTF(stderr, "reporter threads: create or join failed\n");
        return rc;
    }
    rc |= expect_uint("concurrent reports each count", dsd_input_failure_generation(),
                      start + (unsigned int)(k_reporters * k_reports));
    dsd_input_failure_clear();
    return rc;
}

int
main(void) {
    int rc = test_every_accepted_write_counts();
    rc |= test_successful_open_clears_only_an_open_failure();
    rc |= test_non_open_failure_survives_a_failed_then_successful_open();
    rc |= test_receiver_ending_is_one_write_until_clear();
    rc |= test_restore_writes_only_over_the_write_it_undoes();
    rc |= test_concurrent_reports_each_count();
    return rc;
}
