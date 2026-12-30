// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_STORED_RECORD with too little memory: each allocation fails once, and no text reads as empty for it.
 *
 * The scan's own allocations fail by the hook of json.c, which this program compiles itself. The others fail by the
 * operator new below, but not with MSVC: its debug containers allocate where they may not throw. */

#include <cstdlib>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/json.h>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "stored_record_checks.h"

/* Where this program can replace operator new. Not with MSVC, and not under the thread sanitizer, which with Clang links
   operators of its own into the program. */
#if defined(_MSC_VER) || defined(__SANITIZE_THREAD__)
#define REPLACES_NEW 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REPLACES_NEW 0
#endif
#endif
#ifndef REPLACES_NEW
#define REPLACES_NEW 1
#endif

namespace {

#if REPLACES_NEW
/* How many more allocations succeed; -1 for all. */
long g_successful = -1;

void
fail_new_after(long successful) {
    g_successful = successful;
}
#endif

} // namespace

#if REPLACES_NEW
/* Never inlined: seen from a caller, free() for what some other operator new gave would look like a mistake. */
#define REPLACED_OPERATOR __attribute__((noinline))

REPLACED_OPERATOR void*
operator new(std::size_t size) {
    void* const storage = g_successful == 0 ? nullptr : std::malloc(size > 0 ? size : 1);
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    if (g_successful > 0) {
        --g_successful;
    }
    return storage;
}

REPLACED_OPERATOR void
operator delete(void* storage) noexcept {
    std::free(storage);
}

REPLACED_OPERATOR void
operator delete(void* storage, std::size_t /*size*/) noexcept {
    std::free(storage);
}
#endif

namespace stored_record_checks {

namespace {

using dsd_library::Fields;
using dsd_library::Store;
using dsd_library::StoredRows;

/* Runs @p work with the first allocation failing, then the second and so on, until it needs no more than succeed.
   @p failed is asked after each that did not finish. */
template <typename Work, typename Failed>
void
with_each_failure(void (*fail_after)(long), const Work& work, const Failed& failed) {
    long successful = 0;
    bool done = false;
    while (!done) {
        fail_after(successful);
        try {
            done = work();
        } catch (const std::bad_alloc&) {
            done = false;
        }
        fail_after(-1);
        if (!done) {
            failed();
        }
        ++successful;
    }
    CHECK(successful > 1); /* something did fail */
}

void
check_with(void (*fail_after)(long)) {
    const std::string text =
        R"([{"name":"a name of some length","place":{"candidateStates":[1]},"zNew":[1.5,{"a":"b"}]},{}])";
    StoredRows rows;
    with_each_failure(
        fail_after,
        [&] {
            rows = dsd_library::split_rows(Store::Systems, text.data(), text.size(), "0a0b");
            return rows.state != StoredRows::State::CannotRead;
        },
        [&] { CHECK(rows.state == StoredRows::State::CannotRead && rows.rows.empty()); });
    CHECK(rows.state == StoredRows::State::Whole);
    CHECK(rows.rows.size() == 2);

    // A record that is being saved is the one it was, or settled.
    const Fields before =
        fields(R"({"airspy":{"new":1,"serial":""},"decodeFlag":"-f1","radioSettings":{"squelch":"off"}})");
    const Fields draft = fields(R"({"airspy":{"lna_gain":"1"},"decodeFlag":"-ft"})");
    Fields row = before;
    for (const auto& field : draft) {
        row[field.first] = field.second;
    }
    const Fields unsettled = row;
    with_each_failure(
        fail_after,
        [&] {
            dsd_library::settle(Store::Systems, before, draft, &row);
            return true;
        },
        [&] { CHECK(row == unsettled); });
    CHECK(object(row) == R"({"airspy":{"lna_gain":"1","new":1},"decodeFlag":"-ft","radioSettings":{"squelch":"off"}})");

    // Two records that differ inside an object alone never pass for the same.
    const Fields other =
        fields(R"({"airspy":{"new":2,"serial":""},"decodeFlag":"-f1","radioSettings":{"squelch":"off"}})");
    std::vector<dsd_library::Text> found;
    with_each_failure(
        fail_after,
        [&] {
            found = dsd_library::differing_fields(Store::Systems, before, other);
            return true;
        },
        [&] { CHECK(found.empty()); });
    CHECK(found == std::vector<dsd_library::Text>({u"airspy"}));

    // A profile is put into a system whole or not at all, and never refused for it.
    dsd_library::Row profile;
    profile.uid = u"one";
    profile.fields = fields(
        R"({"mode":"direct","directValue":"0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D","runtimeRef":"a-reference-of-some-length",)"
        R"("compiled":{"decryptionProfileRef":"a-reference-of-some-length","encKeyType":"hex",)"
        R"("decryptionSelectionMode":"direct","keysHexCsvPath":"a/path/of/some/length.csv",)"
        R"("decryptionVendorArgs":["a vendor argument of some length"]}})");
    dsd_session::SystemInput system;
    system.key_type = u"basic";
    system.key_value = u"12";
    dsd_library::LiveProfile live;
    dsd_library::ProfileRefusal refusal = dsd_library::ProfileRefusal::None;
    with_each_failure(
        fail_after,
        [&] {
            refusal = dsd_library::use_profile({profile}, u"one", &system, &live,
                                               [](const dsd_library::Text& path) { return !path.empty(); });
            return true;
        },
        [&] {
            CHECK(refusal == dsd_library::ProfileRefusal::None && live.source == 0);
            CHECK(system.key_type == u"basic" && system.key_value == u"12" && system.profile.vendor_args.empty());
        });
    CHECK(refusal == dsd_library::ProfileRefusal::None && live.source != 0);
    CHECK(system.key_type == u"hex" && system.profile.vendor_args.size() == 1);
}

#if REPLACES_NEW
/* How many allocations @p work makes. */
template <typename Work>
long
allocations_of(const Work& work) {
    constexpr long kMany = 1000000;
    fail_new_after(kMany);
    work();
    const long left = g_successful;
    fail_new_after(-1);
    return kMany - left;
}

/* The entries of a list that runs from a file cost nothing. */
void
check_unused_entries() {
    std::string entries = "{\"uid\":\"a\"}";
    const auto list = [&entries] {
        return fields("{\"targetSource\":\"csv\",\"targetsCsvPath\":\"t\",\"entries\":[" + entries + "]}");
    };
    const Fields one = list();
    for (int i = 0; i < 1000; ++i) {
        entries += ",{}";
    }
    const Fields many = list();
    const auto read = [](const Fields& record) {
        return allocations_of([&record] { CHECK(dsd_library::read_scan_list(record).entries.empty()); });
    };
    (void)read(one); /* the first makes the tables */
    CHECK(read(many) == read(one));
    const auto settle = [](const Fields& record) {
        Fields row = record;
        return allocations_of([&] { dsd_library::settle(Store::ScanLists, record, Fields(), &row); });
    };
    CHECK(settle(many) == settle(one));
    /* Nor do those of a list that is emptied. */
    const Fields empty = fields(R"({"entries":[]})");
    const auto clear = [&empty](const Fields& record) {
        Fields before = record;
        before[u"targetSource"] = fields(R"({"v":"entries"})").at(u"v");
        Fields row = before;
        row[u"entries"] = empty.at(u"entries");
        return allocations_of([&] { dsd_library::settle(Store::ScanLists, before, empty, &row); });
    };
    CHECK(clear(many) == clear(one));
}
#endif

} // namespace

void
check_memory() {
    check_with(&dsd_json_test_alloc_fail_after);
#if REPLACES_NEW
    check_with(&fail_new_after);
    check_unused_entries();
#endif
}

} // namespace stored_record_checks
