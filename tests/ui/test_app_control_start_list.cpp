// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What can be started, as one list, and how one of it is asked for. */

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <string>
#include <vector>

#include "dsd-neo/app_control/session_input.h"
#include "dsd-neo/app_control/session_message.h"
#include "library_checks.h"
#include "library_folder.h"
#include "stored_record_checks.h"
#include "test_env.h"

namespace library_checks {

using dsd_library::entries_named;
using dsd_library::shown_text;
using dsd_library::start_list;
using dsd_library::StartEntry;
using dsd_library::StartList;

namespace {

/* An entry in one line. */
std::string
line(const StartEntry& entry) {
    return narrow(full_id(entry)) + "|" + narrow(entry.name) + "|" + narrow(entry.mode) + "|" + std::to_string(entry.hz)
           + "|" + narrow(entry.receiver) + "|" + std::to_string(entry.last_heard) + "|" + narrow(entry.obstacle);
}

std::string
record(const char* digit, const std::string& more) {
    return std::string(R"({"uid":"0a0b0c0d-0000-4000-8000-00000000000)") + digit + "\"," + more + "}";
}

constexpr const char* kUid = "0a0b0c0d-0000-4000-8000-00000000000";

/* A sentence of a start at the end of a line. */
std::string
sentence(dsd_session::MessageId id) {
    const std::string text = narrow(dsd_session::message_text(dsd_session::message_source(id), {}));
    return text.substr(0, text.size() - 1);
}

} // namespace

int
listed() {
    CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
    make_library();
    put_stores(
        record(
            "1",
            R"("name":"A","sourceType":"usb","freqMhz":"851.0125","decodeFlag":"-ft","trunking":true,"lastHeard":-1)")
            + "," + record("2", R"("name":"B","sourceType":"usb","decodeFlag":"-fT","lastHeard":7)") + ","
            + record("3", R"("name":"C","sourceType":"file","filePath":"/a.wav","freqMhz":"1","lastHeard":9)") + ","
            + record("4", R"("name":"D","sourceType":"airspy","freqMhz":"120","decodeFlag":"-fM -X",)"
                          R"("rrSid":1,"rrSiteId":2,"avoidSite":true)"),
        record(
            "5",
            R"("name":"E","sourceType":"usb","entries":[{"kind":"freq","protocol":"dmr","freqMhz":"450"}],"lastHeard":8)")
            + "," + record("6", R"("name":"F","isDraft":true)"),
        "");
    share();
    Library library(kPatientMs);
    StartList list = start_list(&library);
    CHECK(list.status == Status::Ok && list.whole && list.mark == kMark && list.entries.size() == 6);
    CHECK(line(list.entries[0]) == std::string("system:") + kUid + "3|C|Auto|0|file|9|");
    CHECK(line(list.entries[1]) == std::string("scan:") + kUid + "5|E|scan list|0||8|");
    CHECK(line(list.entries[2]) == std::string("system:") + kUid + "2|B|TETRA|0|USB|7|no frequency");
    CHECK(line(list.entries[3]) == std::string("system:") + kUid + "1|A|P25 trunked|851012500|USB|-1|");
    CHECK(line(list.entries[4])
          == std::string("system:") + kUid + "4|D|custom|120000000|Airspy|0|avoided in its site list");
    CHECK(line(list.entries[5]) == std::string("scan:") + kUid + "6|F|scan list|0||0|draft");

    /* On the receiver that all starts use, and with a config and its profiles after them. */
    put_text(store_file(Store::Settings),
             R"({"receiver/choice":"{\"kind\":\"rtltcp\",\"host\":\"192.0.2.7\",\"port\":1234}"})");
    const std::string config = in_temporary("old.json");
    put_text(config, "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n[mode]\ndecode = "
                     "\"tdma\"\n[profile.Car]\nmode.decode = \"dmr\"\n");
    CHECK(dsd_test_setenv("DSD_NEO_CONFIG", config.c_str(), 1) == 0);
    list = start_list(&library);
    CHECK(list.entries.size() == 8 && narrow(list.entries[3].receiver) == "RTL-TCP");
    CHECK(narrow(list.entries[0].receiver) == "file");
    CHECK(line(list.entries[6]) == "config:config.ini|old.json|P25 and DMR|0|USB|0|");
    CHECK(line(list.entries[7]) == "config:config.ini:Car|old.json:Car|DMR|0|USB|0|");
    CHECK(list.entries[7].config_path == config && list.entries[7].config_profile == "Car");

    /* Each profile has an id of its own, which is shown whole, and is found by that and by its name. */
    put_text(config, "[profile.a\tb]\nmode.decode = \"dmr\"\n[profile.a\\tb]\nmode.decode = \"ysf\"\n"
                     "[profile.\xE9]\nmode.decode = \"dmr\"\n[profile.\xEA]\nmode.decode = \"ysf\"\n"
                     "[profile.a\\x09b]\nmode.decode = \"m17\"\n[profile.\xC3\xA9]\nmode.decode = \"m17\"\n");
    list = start_list(&library);
    CHECK(list.entries.size() == 12);
    const char* const ids[] = {"a\\x09b", "a\\tb", "\\xE9", "\\xEA", "a\\x5Cx09b", "\xC3\xA9"};
    for (std::size_t i = 0; i < 6; ++i) {
        const StartEntry& entry = list.entries[6 + i];
        CHECK(dsd_library::shown_text(entry.id) == std::string("config.ini:") + ids[i]);
        CHECK(dsd_library::entries_named(list.entries, dsd_library::text_from_utf8(dsd_library::shown_text(entry.id)))
              == std::vector<std::size_t>({6 + i}));
    }
    const auto named = [&list](const char* name) {
        return dsd_library::entries_named(list.entries, dsd_library::text_from_utf8(name));
    };
    CHECK(named("config.ini:a\tb") == std::vector<std::size_t>({6}));
    CHECK(named("config.ini:\xE9") == std::vector<std::size_t>({8, 9})); /* no text tells them apart */
    put_text(config, "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n[mode]\ndecode = "
                     "\"tdma\"\n[profile.Car]\nmode.decode = \"dmr\"\n");

    /* While the settings cannot be read nobody knows on what a system runs. */
    put_text(store_file(Store::Settings), "{");
    list = start_list(&library);
    CHECK(list.entries.size() == 8 && narrow(list.entries[3].receiver) == "unknown"
          && narrow(list.entries[2].obstacle) == "your lists cannot be read whole");
    /* One that is too large is not read at all, and has no row. */
    put_text(store_file(Store::Settings), std::string(std::size_t{17} << 20, ' '));
    list = start_list(&library);
    CHECK(list.entries.size() == 8 && narrow(list.entries[3].receiver) == "unknown");
    /* Nor while they are gone. */
    CHECK(dsd_remove_file(store_file(Store::Settings).c_str()) == 0);
    list = start_list(&library);
    CHECK(list.entries.size() == 8 && narrow(list.entries[3].receiver) == "unknown"
          && narrow(list.entries[2].obstacle) == "your lists cannot be read whole");
    put_text(store_file(Store::Settings), "{}");

    /* What is damaged is missing and said; without a library there are the configs. */
    put_text(store_file(Store::ScanLists), "[1]");
    list = start_list(&library);
    CHECK(list.status == Status::Ok && !list.whole && list.entries.size() == 6);
    CHECK(dsd_remove_file(store_file(Store::ScanLists).c_str()) == 0);
    list = start_list(&library);
    CHECK(list.status == Status::Ok && !list.whole && list.entries.size() == 6);
    put_text(at("library/mark"), "");
    list = start_list(&library);
    CHECK(list.status == Status::CannotRead && !list.whole && list.entries.size() == 2);
    return 0;
}

/* What stands at the end of the line is what the start says first. */
int
obstacles() {
    CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
    make_library();
    share();
    Library library(kPatientMs);
    const auto obstacle = [&library](const std::string& system) {
        put_stores("{\"uid\":\"" + std::string(kSystem) + "\"," + system + "}", "", "");
        const StartList list = start_list(&library);
        CHECK(list.entries.size() == 1);
        return narrow(list.entries[0].obstacle);
    };
    CHECK(obstacle(R"("sourceType":"usb","freqMhz":"450")").empty());
    CHECK(obstacle(R"("sourceType":"usb")") == "no frequency");
    CHECK(obstacle(R"("sourceType":"usb","extraArgs":"-i tcp")") == "no frequency");
    const std::string typed = obstacle(R"("sourceType":"usb","freqMhz":"45x")");
    CHECK(!typed.empty() && typed != "no frequency" && typed.back() != '.');
    const std::string port = obstacle(R"("sourceType":"rtltcp","host":"192.0.2.1","port":0)");
    CHECK(!port.empty() && port == obstacle(R"("sourceType":"rtltcp","host":"192.0.2.1","port":0,"freqMhz":"450")"));
    CHECK(obstacle(R"("sourceType":"usb","freqMhz":"450","extraArgs":"-N")").find("The program sets the display") == 0);
    /* In the order of a start: its profile before its options, which the decoder's own words are for. */
    const std::string profiled = R"("sourceType":"usb","freqMhz":"450","decryptionProfileUid":"missing")";
    CHECK(obstacle(profiled) == sentence(dsd_session::MessageId::ProfileMissing));
    CHECK(obstacle(profiled + R"(,"extraArgs":"-N")") == sentence(dsd_session::MessageId::ProfileMissing));
    CHECK(obstacle(R"("name":"Town","sourceType":"usb","freqMhz":"450","decodeFlag":"-f")").find("decode")
          != std::string::npos);
    /* What cannot be read comes before all that one record says. */
    const std::string row = "{\"uid\":\"" + std::string(kSystem) + R"(","sourceType":"usb"})";
    put_stores(row + ",null", "", "");
    StartList list = start_list(&library);
    CHECK(list.entries.size() == 1 && narrow(list.entries[0].obstacle) == "your lists cannot be read whole");
    put_stores(row, "", "");
    put_text(store_file(Store::ScanLists), "[1]"); /* which no system needs */
    CHECK(narrow(start_list(&library).entries[0].obstacle) == "no frequency");
    put_text(store_file(Store::Settings), "{");
    CHECK(narrow(start_list(&library).entries[0].obstacle) == "your lists cannot be read whole");
    return 0;
}

/* So it is for a scan list, with the entry that it is about. */
int
scan_obstacles() {
    CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
    make_library();
    share();
    Library library(kPatientMs);
    const std::string system = "{\"uid\":\"" + std::string(kSystem) + R"(","name":"Town","sourceType":"usb",)";
    const auto obstacle = [&library](const std::string& systems, const std::string& list) {
        put_stores(systems, R"({"uid":"list","name":"Night","lastHeard":1,"sourceType":"usb")" + list + "}", "");
        const StartList all = start_list(&library);
        CHECK(!all.entries.empty() && all.entries[0].kind == dsd_library::StartKind::ScanList);
        return narrow(all.entries[0].obstacle);
    };
    const std::string on_system =
        R"(,"entries":[{"uid":"a","kind":"system","systemUid":")" + std::string(kSystem) + "\"}]";
    const std::string on_frequency = R"(,"entries":[{"uid":"a","kind":"freq","protocol":"dmr","freqMhz":"450")";
    CHECK(obstacle(system + R"("freqMhz":"450","decodeFlag":"-fs"})", on_system).empty());
    CHECK(obstacle("", on_system).find("cannot be scanned: ") != std::string::npos);
    CHECK(obstacle("", on_frequency + R"(,"decryptionMode":"profile","decryptionProfileUid":"gone"}])")
          == "450 MHz cannot be scanned: " + sentence(dsd_session::MessageId::ProfileMissing));
    CHECK(obstacle("", "") == sentence(dsd_session::MessageId::ScanListEmpty));
    /* What its arguments are refused for, and what cannot be read: only what it uses. */
    CHECK(!obstacle("", on_frequency + R"(}],"ppm":"x")").empty());
    CHECK(obstacle("null", on_system) == "your lists cannot be read whole");
    CHECK(obstacle("null", on_frequency + "}]").empty());
    return 0;
}

/* How one system looks, whatever decides it. */
int
looks() {
    const auto look = [](const std::string& system, const std::string& settings) {
        const dsd_library::StoredSettings all = dsd_library::read_settings(fields(settings));
        const dsd_library::SystemLook one = dsd_library::look_of(dsd_library::read_system(fields(system)), &all);
        return narrow(one.mode) + "|" + narrow(one.receiver) + "|" + std::to_string(one.hz) + "|" + narrow(one.which)
               + (one.trunked ? "|trunked" : "");
    };
    const std::string usb = R"("sourceType":"usb","rtlSerial":"7","freqMhz":"450.5")";
    CHECK(look("{" + usb + R"(,"decodeFlag":"-mq"})", "{}") == "P25 LSM|USB|450500000|7");
    CHECK(look("{" + usb + R"(,"decodeFlag":"-mq -v 1"})", "{}") == "custom|USB|450500000|7");
    CHECK(look("{" + usb + R"(,"decodeFlag":"-fs","radioSettings":{"decodeFlag":"-fM"}})", "{}")
          == "AM|USB|450500000|7");
    CHECK(look("{" + usb + R"(,"extraArgs":"-fs"})", "{}") == "custom|USB|450500000|7");
    CHECK(look("{" + usb + "}", R"({"decode/extraArgs":"-fs"})") == "custom|USB|450500000|7");
    CHECK(look("{" + usb + R"(,"extraArgs":"-i tcp"})", "{}") == "Auto|options|0|");
    CHECK(look("{" + usb + "}", R"({"receiver/choice":"{"})") == "Auto|unknown|0|");
    CHECK(look(R"({"sourceType":"airspy","freqMhz":"x"})", "{}") == "Auto|Airspy|0|");
    CHECK(look(R"({"sourceType":"udp","port":7355})", "{}") == "Auto|UDP|0|7355");
    CHECK(look(R"({"sourceType":"tcp","host":" 192.0.2.1 ","port":7355})", "{}") == "Auto|TCP|0|192.0.2.1:7355");
    CHECK(look(R"({"sourceType":"file","filePath":"C:\\x\\a.wav"})", "{}") == "Auto|file|0|a.wav");
    CHECK(look(R"({"sourceType":"file","filePath":"http://192.0.2.1/a.wav?key=/secret"})", "{}") == "Auto|file|0|");
    CHECK(look(R"({"sourceType":"file","filePath":"https://me:secret@192.0.2.1?a=b"})", "{}") == "Auto|file|0|");
    /* The last of -T and -Y counts, and those for all systems come last. */
    CHECK(look("{" + usb + R"(,"trunking":true})", "{}") == "Auto|USB|450500000|7|trunked");
    CHECK(look("{" + usb + R"(,"trunking":true,"extraArgs":"-Y"})", "{}") == "Auto|USB|450500000|7");
    CHECK(look("{" + usb + R"(,"extraArgs":"-Y"})", R"({"decode/extraArgs":"-T"})") == "Auto|USB|450500000|7|trunked");
    CHECK(look("{" + usb + R"(,"decodeFlag":"-ft -T"})", "{}") == "custom|USB|450500000|7|trunked");
    CHECK(look("{" + usb + R"(,"decodeFlag":"-fs -Y","trunking":true})", "{}") == "custom|USB|450500000|7|trunked");
    CHECK(look(R"({"sourceType":"file","filePath":"//me:secret@192.0.2.1?a=b"})", "{}") == "Auto|file|0|");
    /* What no start takes can be anything. */
    for (const char* const odd : {R"("sourceType":"usb","rtlSerial":"my:secret","freqMhz":"450")",
                                  R"("sourceType":"airspy","airspy":{"serial":"secret"},"freqMhz":"450")",
                                  R"("sourceType":"rtltcp","host":"me:secret@192.0.2.1","port":1,"freqMhz":"450")"}) {
        CHECK(look("{" + std::string(odd) + "}", "{}") == "Auto|unknown|0|");
    }
    CHECK(look(R"({"sourceType":"airspy","freqMhz":"450","extraArgs":"--airspy-serial 1"})", "{}")
          == "Auto|options|0|");
    CHECK(look(R"({"sourceType":"usb","freqMhz":"450","extraArgs":"--airspy-serial 1"})", "{}")
          == "Auto|USB|450000000|");
    CHECK(look("{" + usb + R"(,"decodeFlag":"  -mq "})", "{}") == "P25 LSM|USB|450500000|7");
    CHECK(narrow(dsd_library::look_of(dsd_library::read_system(fields("{" + usb + "}")), nullptr).receiver)
          == "unknown");

    const auto ago = [](std::int64_t seconds) { return dsd_library::heard_ago(2000000000 - seconds, 2000000000); };
    CHECK(dsd_library::heard_ago(INT64_MIN, 5) == "never" && dsd_library::heard_ago(INT64_MAX, 5) == "just now");
    CHECK(dsd_library::heard_ago(0, 5) == "never" && ago(-90) == "just now" && ago(59) == "just now");
    CHECK(ago(60) == "1 min ago" && ago(3599) == "59 min ago" && ago(3600) == "1 hour ago");
    CHECK(ago(86399) == "23 hours ago" && ago(86400) == "1 day ago" && ago(5097600) == "59 days ago");
    CHECK(ago(5184000) == "2 months ago" && ago(62207999) == "23 months ago" && ago(62208000) == "1 year ago");
    CHECK(ago(63072000) == "2 years ago");
    return 0;
}

/* An id before a name, the name as it is written before one in another case. */
int
asked_for() {
    std::vector<StartEntry> entries(5);
    entries[0].id = u"1";
    entries[0].name = u"County";
    entries[1].id = u"2";
    entries[1].name = u"COUNTY";
    entries[2].id = u"1";
    entries[2].kind = dsd_library::StartKind::ScanList;
    entries[2].name = u"2";
    entries[3].id = u"config.ini";
    entries[3].kind = dsd_library::StartKind::Config;
    entries[3].name = u"config.ini";
    entries[4].id = u"5";
    entries[4].name = u"config.ini";
    const auto asked = [&entries](const Text& name) {
        std::string out;
        for (const std::size_t place : entries_named(entries, name)) {
            out += std::to_string(place);
        }
        return out;
    };
    CHECK(asked(u"County") == "0" && asked(u"COUNTY") == "1" && asked(u"county") == "01");
    CHECK(asked(u"1") == "02" && asked(u"system:1") == "0" && asked(u"scan:1") == "2" && asked(u"2") == "1");
    CHECK(asked(u"config.ini") == "3" && asked(u"CONFIG.ini") == "34" && asked(u"system:5") == "4");
    /* Not by the name of a file, which can be that of a system. */
    entries[3].name = u"County";
    CHECK(asked(u"County") == "0" && asked(u"config.ini") == "3" && asked(u"config:config.ini") == "3");
    entries[3].name = u"config.ini";
    CHECK(asked(u"").empty() && asked(u"Count").empty() && asked(u"system:").empty());
    CHECK(entries_with(entries, u"oun") == std::vector<std::size_t>({0, 1}));

    CHECK(shown_text(u"a\tb\nc\rd\u001B[2J\u009Be\u202Ef")
          == "a\\tb\\nc\xEF\xBF\xBD"
             "d\xEF\xBF\xBD[2J\xEF\xBF\xBD"
             "e\xEF\xBF\xBD"
             "f");
    CHECK(shown_text(Text(1, char16_t{0xD800})) == "\xEF\xBF\xBD");
    return 0;
}

/* What tells a system from another one of its name, as the window does it: its own receiver, and who made it. */
int
told_apart() {
    CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
    make_library();
    share();
    Library library(kPatientMs);
    const auto apart = [&library](const std::vector<std::string>& systems) {
        std::string store;
        for (std::size_t i = 0; i < systems.size(); ++i) {
            store += (i == 0 ? "" : ",") + record(std::to_string(i).c_str(), R"("freqMhz":"450",)" + systems[i]);
        }
        put_stores(store, "", "");
        std::string out;
        for (const StartEntry& entry : start_list(&library).entries) {
            out += narrow(entry.apart) + "|";
        }
        return out;
    };
    const std::string usb = R"("name":"County","sourceType":"usb")";
    const std::string terminal = usb + R"(,"addedBy":"terminal")";
    const std::string server = R"("name":"County","sourceType":"rtltcp","host":"192.0.2.1","port":1234)";
    CHECK(apart({terminal, R"("name":"Town","sourceType":"usb")"}) == "||");
    CHECK(apart({usb, terminal}) == "|from the terminal|");
    CHECK(apart({usb, server}) == "USB|RTL-TCP 192.0.2.1:1234|");
    CHECK(apart({usb + R"(,"rtlSerial":"7")", terminal}) == "USB 7|USB|");
    CHECK(apart({usb, terminal, server}) == "USB|USB, from the terminal|RTL-TCP 192.0.2.1:1234|");
    /* Nothing tells these apart, so nothing is said. */
    CHECK(apart({usb, usb}) == "||" && apart({terminal, terminal}) == "||");
    /* A receiver for all systems runs both, and what each has of its own still tells them apart. */
    put_text(store_file(Store::Settings), R"({"receiver/choice":"{\"kind\":\"usb\",\"rtlSerial\":\"9\"}"})");
    CHECK(apart({usb, server}) == "USB|RTL-TCP 192.0.2.1:1234|");
    /* A name is asked for in any case of its letters, and an address and an Airspy's serial are written in any. */
    CHECK(apart({usb, R"("name":"COUNTY","sourceType":"udp","port":7355)"}) == "USB|UDP 7355|");
    const auto at_host = [](const std::string& host) {
        return R"("name":"County","sourceType":"rtltcp","port":1234,"host":")" + host + "\"";
    };
    const std::string made = R"(,"addedBy":"terminal")";
    CHECK(apart({at_host("Radio.Example"), at_host("radio.example") + made}) == "|from the terminal|");
    const std::string airspy = R"("name":"County","sourceType":"airspy","airspy":{"serial":"00000000000000)";
    CHECK(apart({airspy + "AB\"}", airspy + "ab\"}" + made}) == "|from the terminal|");
    CHECK(apart({usb, at_host("Radio.Example"), at_host("radio.example")})
          == "USB|RTL-TCP Radio.Example:1234|RTL-TCP Radio.Example:1234|");
    /* Two that are called the same are two, and that tells nothing. */
    const auto at_path = [](const std::string& path) {
        return R"("name":"County","sourceType":"file","filePath":")" + path + "\"";
    };
    CHECK(apart({at_path("/a/a.wav"), at_path("/b/a.wav") + made}) == "|from the terminal|");
    CHECK(apart({at_path("/a/a.wav"), at_path("/b/b.wav?key=secret")}) == "a.wav|b.wav|");
    /* What no start takes, and a path that can be an address, can have a name and a password. */
    for (const std::string& hidden : {std::string(R"("name":"County","sourceType":"usb","rtlSerial":"my:secret")"),
                                      at_host("me:secret@192.0.2.1"), at_path(" //me:secret@192.0.2.1"),
                                      at_path("https://me:secret@192.0.2.1?a=b"), at_path("/a//me:secret@192.0.2.1")}) {
        CHECK(apart({usb, hidden}) == "USB|not known|");
    }
    return 0;
}

} // namespace library_checks
