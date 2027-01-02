// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The decryption profiles of APP_CONTROL_STORED_RECORD (test_app_control_stored_record.cpp). */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <new>
#include <string>
#include <vector>

#include "../test_support/test_support.h"
#include "stored_record_checks.h"
#include "text_rules.h"

namespace {

/* Whether the system has too little memory to say whether a file can be read. */
bool g_no_memory = false;

} // namespace

/* What stored_profile.cpp asks in this program instead of dsd_path_is_readable_file(): the build renames the call. */
extern "C" int dsd_test_path_is_readable_file(const char* path);

extern "C" int
dsd_test_path_is_readable_file(const char* path) {
    if (g_no_memory) {
        errno = ENOMEM;
        return -1;
    }
    return dsd_path_is_readable_file(path);
}

namespace stored_record_checks {

namespace {

using dsd_library::LiveProfile;
using dsd_library::ProfileRefusal;
using dsd_library::Row;
using dsd_library::Store;
using dsd_library::Text;
using dsd_session::SystemInput;

std::vector<Row>
profiles(const std::string& records) {
    const std::string text = "[" + records + "]";
    const dsd_library::StoredRows rows = dsd_library::split_rows(Store::Profiles, text.data(), text.size(), "");
    CHECK(rows.state == dsd_library::StoredRows::State::Whole);
    return rows.rows;
}

/* A profile "one" with @p record and, when it was saved, @p compiled in it. */
std::string
profile(const std::string& record, const std::string& compiled) {
    return R"({"uid":"one","runtimeRef":"ref-one",)" + record + R"("compiled":{"decryptionProfileRef":"ref-one")"
           + compiled + "}}";
}

/* What a use of a profile gives, with each file it asked for. The files in @p gone are none. */
struct Use {
    ProfileRefusal refusal = ProfileRefusal::None;
    SystemInput system;
    LiveProfile live;
    std::vector<Text> asked;
};

Use
use(const std::string& records, const Text& uid = u"one", const std::vector<Text>& gone = {},
    const SystemInput& system = SystemInput()) {
    Use out;
    out.system = system;
    out.live.source = -7;
    const auto readable = [&](const Text& path) {
        out.asked.push_back(path);
        return std::find(gone.begin(), gone.end(), path) == gone.end();
    };
    out.refusal = dsd_library::use_profile(profiles(records), uid, &out.system, &out.live, readable);
    /* A start gets the same without asking for more. */
    SystemInput start = system;
    CHECK(dsd_library::use_profile(profiles(records), uid, &start, nullptr, readable) == out.refusal);
    CHECK(start.key_type == out.system.key_type && start.key_value == out.system.key_value);
    CHECK(start.profile.reference == out.system.profile.reference);
    return out;
}

/* A system with keys of its own. */
SystemInput
own_keys() {
    SystemInput system;
    system.name = u"Site A";
    system.key_type = u"basic";
    system.key_value = u"12";
    system.key_csv = u"own.csv";
    system.key_csv_hex = true;
    system.force_key = {true, 2};
    return system;
}

/* Refused: nothing was put anywhere. */
void
check_refused(const std::string& records, ProfileRefusal refusal, const Text& uid = u"one",
              const std::vector<Text>& gone = {}) {
    const Use refused = use(records, uid, gone, own_keys());
    CHECK(refused.refusal == refusal);
    CHECK(refused.system.key_type == u"basic" && refused.system.key_value == u"12");
    CHECK(refused.system.key_csv == u"own.csv" && refused.system.force_key.value == 2);
    CHECK(refused.system.profile.reference.empty() && refused.system.profile.mode.empty());
    CHECK(refused.live.source == -7 && !refused.live.vendor && !refused.live.force.valid);
}

/* Every field that a profile saved by the window has. */
void
check_fields() {
    const Use all = use(profile(R"("mode":"automatic",)",
                                R"(,"encKeyType":"","encKeyValue":"","encForceKey":0,"keyCsvPath":"",)"
                                R"("keysHexCsvPath":"a.hex.csv","keysDecCsvPath":"a.dec.csv",)"
                                R"("dmrTgKeyCsvPath":"a.map.csv","dmrTgKeyClear":true,"decryptionForce":33,)"
                                R"("decryptionClearKeys":true,"decryptionSelectionMode":"automatic",)"
                                R"("decryptionProtocol":"dmr","decryptionLegacy":true)"),
                        u"one", {}, own_keys());
    CHECK(all.refusal == ProfileRefusal::None);
    CHECK(all.system.name == u"Site A");
    CHECK(all.system.key_type.empty() && all.system.key_value.empty() && all.system.key_csv.empty());
    CHECK(all.system.key_csv_hex); /* the format of the system's own key file, left out of the profile */
    CHECK(all.system.force_key.valid && all.system.force_key.value == 0);
    CHECK(all.system.profile.keys_hex_csv == u"a.hex.csv" && all.system.profile.keys_dec_csv == u"a.dec.csv");
    CHECK(all.system.profile.dmr_tg_key_csv == u"a.map.csv" && all.system.profile.dmr_tg_key_clear);
    CHECK(all.system.profile.clear_keys && all.system.profile.legacy);
    CHECK(all.system.profile.force.valid && all.system.profile.force.value == 33);
    CHECK(all.system.profile.protocol == u"dmr" && all.system.profile.mode == u"automatic");
    CHECK(all.system.profile.reference == u"ref-one" && all.system.profile.vendor_args.empty());
    CHECK(all.live.source == DSD_APP_KEY_SOURCE_COLLECTION && !all.live.vendor);
    CHECK(all.live.force.valid && all.live.force.value == 33);
    CHECK(all.asked
          == std::vector<Text>({u"a.hex.csv", u"a.dec.csv", u"a.map.csv", u"a.hex.csv", u"a.dec.csv",
                                u"a.map.csv"})); /* once live, once in a start */
}

/* What a profile leaves out stays as it was; null is a value, and reads as none. */
void
check_left_out() {
    const Use least = use(profile("", ""), u"one", {}, own_keys());
    CHECK(least.system.key_type == u"basic" && least.system.key_value == u"12" && least.system.key_csv == u"own.csv");
    CHECK(least.system.force_key.value == 2 && !least.system.profile.force.valid && least.asked.empty());
    CHECK(least.live.source == DSD_APP_KEY_SOURCE_NONE);
    const Use nulls = use(profile("", R"(,"encKeyType":null,"encKeyValue":null,"encForceKey":null,"keyCsvPath":null,)"
                                      R"("keysHexCsvPath":null,"decryptionLegacy":null,"decryptionVendorArgs":null)"),
                          u"one", {}, own_keys());
    CHECK(nulls.system.key_type.empty() && nulls.system.key_value.empty() && nulls.system.key_csv.empty());
    CHECK(use(profile("", R"(,"keyCsvHex":null)"), u"one", {}, own_keys()).system.key_csv_hex == false);
    CHECK(use(profile("", R"(,"keyCsvHex":false,"keyCsvPath":"a.csv")"), u"one", {}, own_keys()).system.key_csv_hex
          == false);
    CHECK(use(profile("", R"(,"keyCsvHex":true)")).system.key_csv_hex);
    CHECK(!nulls.system.force_key.valid && !nulls.system.profile.legacy && nulls.asked.empty());
}

/* The key that is typed goes to the decoder as it reads one, by the kind that was saved with it. */
void
check_direct_keys() {
    const auto key = [](const std::string& type, const std::string& value, const std::string& mode = "direct") {
        return use(profile(R"("mode":")" + mode + R"(","directValue":)" + value + ",",
                           R"(,"encKeyValue":"","encKeyType":")" + type
                               + R"(","decryptionSelectionMode":"direct","decryptionProtocol":"mixed")"));
    };
    for (const char* const type : {"hex", "rc4", "m17Scrambler", "m17Aes"}) {
        const Use hex = key(type, R"(" 0x0a0A-0b:0B\u00a00c0C\n")");
        CHECK(hex.system.key_value == u"0A0A0B0B0C0C");
        CHECK(hex.live.source == DSD_APP_KEY_SOURCE_DIRECT);
    }
    for (const char* const type : {"basic", "scrambler"}) {
        CHECK(key(type, R"(" 0012 ")").system.key_value == u"0012");
        CHECK(key(type, R"("0x1-2")").system.key_value == u"0x1-2");
        CHECK(key(type, "12").system.key_value == u"12");
    }
    CHECK(key("hex", "null").system.key_value.empty());
    /* The record's own mode says whether it has a typed key. */
    CHECK(key("hex", R"("0A0A")", "automatic").system.key_value.empty());
    /* Without a kind it is read as one of none, whatever kind the system's own key has. */
    SystemInput own = own_keys();
    own.key_type = u"hex";
    const Use untyped = use(profile(R"("mode":"direct","directValue":" 0A 0A ",)", ""), u"one", {}, own);
    CHECK(untyped.system.key_type == u"hex" && untyped.system.key_value == u"0A 0A");
    CHECK(untyped.live.source == DSD_APP_KEY_SOURCE_NONE);
}

void
check_vendor() {
    const Use vendor =
        use(profile(R"("mode":"vendor",)", R"(,"decryptionSelectionMode":"vendor","encKeyType":"",)"
                                           R"("decryptionVendorArgs":["-5","0A0A0A0A0B0B0B0B 0C0C0C0C0D0D0D0D"])"));
    CHECK(vendor.refusal == ProfileRefusal::None && vendor.live.vendor);
    CHECK(vendor.system.profile.mode == u"vendor");
    /* It is one as well when only its arguments or only the record say so. */
    CHECK(use(profile("", R"(,"decryptionVendorArgs":["-5","0A"])")).live.vendor);
    CHECK(use(profile(R"("mode":"vendor",)", "")).live.vendor && !use(profile("", "")).live.vendor);
    CHECK(vendor.system.profile.vendor_args == std::vector<Text>({u"-5", u"0A0A0A0A0B0B0B0B 0C0C0C0C0D0D0D0D"}));
    /* It takes the place of another profile's. */
    SystemInput before;
    before.profile.vendor_args = {u"-9", u"12"};
    CHECK(use(profile("", R"(,"decryptionVendorArgs":[7,null])"), u"one", {}, before).system.profile.vendor_args
          == std::vector<Text>({u"7", u""}));
    CHECK(use(profile("", ""), u"one", {}, before).system.profile.vendor_args == before.profile.vendor_args);
}

void
check_forcing() {
    const auto force = [](const std::string& value) { return use(profile("", R"(,"decryptionForce":)" + value)); };
    for (const int value : {0, 1, 32, 255}) {
        const Use forced = force(std::to_string(value));
        CHECK(forced.live.force.valid && forced.live.force.value == value);
        CHECK(forced.system.profile.force.valid && forced.system.profile.force.value == value);
    }
    CHECK(!force("-1").live.force.valid && force("-1").system.profile.force.value == -1);
    CHECK(!use(profile("", "")).live.force.valid);
    /* One that is no number ends a forcing of a running session, and a start has none. */
    for (const char* const value : {"null", "\"x\"", "[1]", "4294967297"}) {
        CHECK(force(value).live.force.valid && force(value).live.force.value == 0);
        CHECK(!force(value).system.profile.force.valid);
    }
}

void
check_refusals() {
    const std::string usable = profile("", R"(,"keysHexCsvPath":"a.csv","dmrTgKeyCsvPath":"b.csv")");
    const std::string other = R"({"uid":"two","runtimeRef":"ref-two","compiled":{"decryptionProfileRef":"ref-two"}})";
    check_refused("", ProfileRefusal::Missing);
    check_refused(other, ProfileRefusal::Missing);
    /* A row without an id is none that an empty id finds. */
    check_refused(R"({"runtimeRef":"r","compiled":{"decryptionProfileRef":"r"}})", ProfileRefusal::Missing, Text());
    check_refused(R"({"uid":"a b","runtimeRef":"r","compiled":{"decryptionProfileRef":"r"}})", ProfileRefusal::Missing,
                  u"a b");
    CHECK(use(R"({"uid":5,"runtimeRef":6,"compiled":{"decryptionProfileRef":7}})", u"5").system.profile.reference
          == u"7");

    for (const char* const compiled : {"null", "[]", "\"x\"", "{}", R"([{"decryptionProfileRef":"r"}])"}) {
        check_refused(std::string(R"({"uid":"one","runtimeRef":"r","compiled":)") + compiled + "}",
                      ProfileRefusal::SaveAgain);
    }
    check_refused(R"({"uid":"one","runtimeRef":"r"})", ProfileRefusal::SaveAgain);
    for (const std::string bad : {"\"\"", "null", "\"-r\"", "\"a b\"", R"("r\u0000")", "[\"r\"]"}) {
        check_refused(R"({"uid":"one","runtimeRef":)" + bad + R"(,"compiled":{"decryptionProfileRef":"r"}})",
                      ProfileRefusal::SaveAgain);
        check_refused(R"({"uid":"one","runtimeRef":"r","compiled":{"decryptionProfileRef":)" + bad + "}}",
                      ProfileRefusal::SaveAgain);
    }
    check_refused(R"({"uid":"one","runtimeRef":")" + std::string(64, 'r')
                      + R"(","compiled":{"decryptionProfileRef":"r"}})",
                  ProfileRefusal::SaveAgain);

    CHECK(use(usable).refusal == ProfileRefusal::None);
    check_refused(usable, ProfileRefusal::KeyFile, u"one", {u"a.csv"});
    check_refused(usable, ProfileRefusal::KeyFile, u"one", {u"b.csv"});
    check_refused(profile("", R"(,"keysDecCsvPath":"c.csv")"), ProfileRefusal::KeyFile, u"one", {u"c.csv"});

    /* The first that holds, and a vendor's keystream is for the caller to refuse after all of them. */
    const std::string both = R"({"uid":"one","runtimeRef":"","compiled":{"decryptionProfileRef":"r",)"
                             R"("keysHexCsvPath":"a.csv"}})";
    check_refused(both, ProfileRefusal::SaveAgain, u"one", {u"a.csv"});
    CHECK(use(both).asked.empty());
    check_refused(profile("", R"(,"decryptionSelectionMode":"vendor","keysHexCsvPath":"a.csv")"),
                  ProfileRefusal::KeyFile, u"one", {u"a.csv"});

    /* Of two with one id the first counts, usable or not. */
    const std::string unusable = R"({"uid":"one"})";
    check_refused(unusable + "," + usable, ProfileRefusal::SaveAgain);
    CHECK(use(usable + "," + unusable).refusal == ProfileRefusal::None);
    CHECK(use(other + "," + usable, u"two").system.profile.reference == u"ref-two");
}

/* The one question that is asked of the file system. */
void
check_readable_file() {
    char folder[DSD_TEST_PATH_MAX];
    CHECK(dsd_test_mkdtemp(folder, sizeof folder, "stored_profile") != nullptr);
    const std::string path = std::string(folder) + "/keys.csv";
    const Text name = dsd_session::from_c_text(path);
    CHECK(!dsd_library::is_readable_file(name));
    std::FILE* const file = dsd_fopen_private(path.c_str(), "wb");
    const bool written = file != nullptr && std::fclose(file) == 0;
    CHECK(written);
    CHECK(dsd_library::is_readable_file(name));
    CHECK(!dsd_library::is_readable_file(dsd_session::from_c_text(folder)));
    CHECK(!dsd_library::is_readable_file(name + Text(1, u'\0')));
    CHECK(!dsd_library::is_readable_file(Text()));
    /* Half of a surrogate pair is in no file's name, and leaving it out would ask about another file. */
    CHECK(!dsd_library::is_readable_file(name + Text(1, char16_t{0xD800})));
    CHECK(!dsd_library::is_readable_file(Text(1, char16_t{0xDC00}) + name));

    /* It is what use_profile() asks when nobody says otherwise. Too little memory to tell is no refusal. */
    const std::vector<Row> rows = profiles(profile("", R"(,"keysHexCsvPath":"/nonexistent/keys.csv")"));
    SystemInput system;
    CHECK(dsd_library::use_profile(rows, u"one", &system) == ProfileRefusal::KeyFile);
    g_no_memory = true;
    bool thrown = false;
    try {
        (void)dsd_library::use_profile(rows, u"one", &system);
    } catch (const std::bad_alloc&) {
        thrown = true;
    }
    g_no_memory = false;
    CHECK(thrown && system.profile.reference.empty());
    CHECK(dsd_remove_file(path.c_str()) == 0 && dsd_test_rmdir(folder) == 0);
}

} // namespace

void
check_profiles() {
    check_fields();
    check_left_out();
    check_direct_keys();
    check_vendor();
    check_forcing();
    check_refusals();
    check_readable_file();
}

} // namespace stored_record_checks
