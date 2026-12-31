// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What stored_record.h makes of stored text, by fixed examples and without Qt: the files, the rule for values of
 * another type, and the saved systems. UI_QT_STORED_RECORD holds the same to the window.
 */

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <numeric>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "stored_record_checks.h"

namespace {

using namespace stored_record_checks;
using dsd_library::FieldRule;
using dsd_library::Fields;
using dsd_library::Json;
using dsd_library::Store;
using dsd_library::StoredRows;
using dsd_library::StoredSystem;
using dsd_library::Text;
using dsd_session::DmrChannel;

using Keys = std::vector<Text>;

StoredSystem
stored(const std::string& text) {
    return dsd_library::read_system(fields(text));
}

StoredRows
split(Store store, const std::string& text) {
    return dsd_library::split_rows(store, text.data(), text.size(), "0a0b");
}

/* @p text written again. */
std::string
again(const std::string& text) {
    const StoredRows rows = split(Store::Systems, text);
    CHECK(rows.state == StoredRows::State::Whole);
    return text_of(dsd_library::join_rows(Store::Systems, rows.rows));
}

void
check_files() {
    using State = StoredRows::State;
    CHECK(again("\xEF\xBB\xBF [ {\"b\" : 1 , \"a\" : [ 2 , { } , null ] } , { } ] \n")
          == "[{\"a\":[2,{},null],\"b\":1},{}]");
    CHECK(again("[{\"a\":1,\"\\u0061\":2}]") == "[{\"a\":2}]");
    CHECK(again("[]") == "[]");
    CHECK(text_of(dsd_library::join_rows(Store::Settings, {})) == "{}");

    CHECK(split(Store::Systems, "").state == State::Damaged);
    CHECK(split(Store::Systems, "{}").state == State::Damaged);
    CHECK(split(Store::Settings, "[]").state == State::Damaged);
    CHECK(split(Store::Systems, "[{\"a\":\"\\x\"}]").state == State::Damaged);
    CHECK(split(Store::Systems, "[{\"a\":\"\t\"}]").state == State::Damaged);
    const StoredRows mixed = split(Store::Systems, "[1,{\"a\":1},[],{\"b\":2}]");
    CHECK(mixed.state == State::Damaged);
    CHECK(mixed.rows.size() == 2);
    CHECK(split(Store::Systems, std::string(33, '[') + std::string(33, ']')).state == State::CannotRead);
    CHECK(split(Store::Systems, "[{\"a\":\"" + std::string(16U << 20, 'x') + "\"}]").state == State::CannotRead);

    // Texts: one spelling for each, control characters and halves of a surrogate pair escaped.
    CHECK(again(R"([{"a":"\/\u0041\u00e9\ud83d\ude00\ud800\udc00x\ude00\"\\\b\f\n\r\t\u0000\u001f"}])")
          == "[{\"a\":\"/A\xC3\xA9\xF0\x9F\x98\x80\xF0\x90\x80\x80x\\ude00\\\"\\\\\\b\\f\\n\\r\\t\\u0000\\u001f\"}]");
    CHECK(again("[{\"a\":\"\xF0\x9F\x98\x80\"}]") == "[{\"a\":\"\xF0\x9F\x98\x80\"}]");
    CHECK(again(R"([{"\ud800":1,"a":"\ud83dx"}])") == R"([{"a":"\ud83dx","\ud800":1}])");
    // A byte order mark at the start of a text without an escape goes.
    CHECK(again("[{\"a\":\"\xEF\xBB\xBFx\",\"b\":\"y\xEF\xBB\xBF\",\"\xEF\xBB\xBF\":1}]")
          == "[{\"\":1,\"a\":\"x\",\"b\":\"y\xEF\xBB\xBF\"}]");
    CHECK(again("[{\"a\":\"\\ufeffx\"}]") == "[{\"a\":\"\xEF\xBB\xBFx\"}]");
    CHECK(stored("{\"name\":\"\\ufeffx\"}").name == Text({0xFEFF, u'x'}));

    // Numbers: whole ones in digits, the others in the shorter notation, one beyond a double as it is.
    CHECK(
        again(
            "[{\"a\":[1.0,1e3,-0,0.0,9007199254740993,9223372036854775807,9223372036854775808,-9223372036854775808]}]")
        == "[{\"a\":[1,1000,0,0,9007199254740993,9223372036854775807,9223372036854776000,-9223372036854775808]}]");
    CHECK(again("[{\"a\":[0.10,1.5e0,0.0001,0.00012,0.001,1e-5,-1.5E-7,1e19,1.2e19,1e+20,12345678901234567890,0."
                "30000000000000004,1.25e100]}]")
          == "[{\"a\":[0.1,1.5,1e-04,0.00012,0.001,1e-05,-1.5e-07,1e+19,1.2e+19,1e+20,12345678901234567000,0."
             "30000000000000004,1.25e+100]}]");
    CHECK(again("[{\"a\":[1e-310,-5e-324,2.2250738585072011e-308]}]")
          == "[{\"a\":[1e-310,-5e-324,2.225073858507201e-308]}]");
    CHECK(again("[{\"a\":[1e400,-1e-400,0e5]}]") == "[{\"a\":[1e400,-1e-400,0]}]");
}

/* A record can grow past what a file may hold. */
void
check_sizes() {
    // "1e18" is written with 19 digits.
    std::string grows = "[{\"zNew\":[1";
    for (int i = 0; i < 840000; ++i) {
        grows += ",1e18";
    }
    grows += "]}]";
    CHECK(grows.size() < (16U << 20));
    const StoredRows rows = split(Store::Systems, grows);
    CHECK(rows.state == StoredRows::State::CannotRead);
    CHECK(rows.rows.empty());
    // What is in memory already is read whatever its size and depth.
    const std::string large = R"({"new":")" + std::string(17U << 20, 'x') + R"(","squelch":"off"})";
    const std::string deep = R"({"new":)" + std::string(40, '[') + std::string(40, ']') + R"(,"squelch":"off"})";
    for (const std::string& radio : {large, deep}) {
        Fields before = fields(R"({"decodeFlag":"-f1"})");
        before[u"radioSettings"] = Json(radio.begin(), radio.end());
        const Fields draft = fields(R"({"decodeFlag":"-ft"})");
        Fields row = before;
        row[u"decodeFlag"] = draft.at(u"decodeFlag");
        dsd_library::settle(Store::Systems, before, draft, &row);
        CHECK(row.at(u"radioSettings") == before.at(u"radioSettings"));
        CHECK(dsd_library::read_system(row).radio.squelch.text == u"off");
    }
}

void
check_ids() {
    const auto uid = [](Store store, const std::string& value) {
        const StoredRows rows = split(store, "[{\"uid\":" + value + "}]");
        CHECK(rows.rows.size() == 1);
        CHECK(rows.rows[0].mark == "0a0b");
        return rows.rows[0].uid;
    };
    const Text uuid = u"0a0b0c0d-0000-4000-8000-00000000000f";
    CHECK(uid(Store::Systems, "\"{0A0B0C0D-0000-4000-8000-00000000000F}\"") == uuid);
    CHECK(uid(Store::Systems, "\"0a0b0c0d-0000-4000-8000-00000000000f and more\"") == uuid);
    for (const char* none : {"\"0a0b0c0d-0000-4000-8000-00000000000\"", "\"0a0b0c0d00004000800000000000000f0000\"",
                             "\"00000000-0000-0000-0000-000000000000\"", "\"0a0b0c0d-0000-4000-8000-00000000000g\"",
                             "\"\"", "5", "null"}) {
        CHECK(uid(Store::Systems, none).empty());
    }
    CHECK(uid(Store::ScanLists, "\"List One\"") == u"List One");
    CHECK(uid(Store::ScanLists, "5") == u"5");
    CHECK(uid(Store::ScanLists, "null").empty());
    CHECK(uid(Store::Profiles, "\"Profile_1-a\"") == u"Profile_1-a");
    CHECK(uid(Store::Profiles, "\"a b\"").empty());
    CHECK(uid(Store::Profiles, "\"" + std::string(64, 'a') + "\"").empty());
    CHECK(split(Store::Systems, "[{}]").rows[0].uid.empty());
    CHECK(split(Store::Settings, "{\"uid\":\"a\"}").rows[0].uid.empty());
}

/* A value that is not of its field's type. */
void
check_other_types() {
    // A text field.
    const auto name = [](const std::string& value) { return stored("{\"name\":" + value + "}").name; };
    CHECK(name("\"a\\u0000\\ud800\"") == Text({u'a', 0, 0xD800}));
    CHECK(name("12") == u"12");
    CHECK(name("12.0") == u"12");
    CHECK(name("-1.5") == u"-1.5");
    CHECK(name("1e20") == u"1e+20");
    CHECK(name("true") == u"true");
    CHECK(name("false") == u"false");
    CHECK(name("null").empty());
    CHECK(name("[1]").empty());
    CHECK(name("{\"a\":1}").empty());
    CHECK(name("1e400").empty());

    // A number field, whose default is -1.
    const auto number = [](const std::string& value) {
        return stored("{\"bandwidthKhz\":" + value + "}").bandwidth_khz;
    };
    CHECK(number("2.5") == 3);
    CHECK(number("-2.5") == -3);
    CHECK(number("0.49") == 0);
    CHECK(number("\" 12 \"") == 12);
    CHECK(number("\"-12\"") == -12);
    CHECK(number("true") == 1);
    CHECK(number("false") == 0);
    CHECK(number("2147483647") == 2147483647);
    CHECK(number("2147483648") == -1);
    CHECK(number("4294967297") == -1);
    CHECK(number("-2147483648") == -2147483647 - 1);
    CHECK(number("-2147483649") == -1);
    for (const char* none :
         {"null", "[5]", "{}", "\"\"", "\"5.0\"", "\"1e3\"", "\"x\"", "1e20", "-1e300", "\"4294967297\""}) {
        CHECK(number(none) == -1);
    }

    // A yes/no field.
    const auto flag = [](const std::string& value) { return stored("{\"trunking\":" + value + "}").trunking; };
    for (const char* yes : {"true", "1", "-1", "0.5", "-0.6", "1e20", "\"1\"", "\"no\"", "\"off\"", "\" \""}) {
        CHECK(flag(yes));
    }
    for (const char* no :
         {"false", "0", "0.4", "-0.4", "\"\"", "\"0\"", "\"false\"", "\"FALSE\"", "null", "[1]", "{\"a\":1}"}) {
        CHECK(!flag(no));
    }

    // A time.
    const auto heard = [](const std::string& value) { return stored("{\"lastHeard\":" + value + "}").last_heard; };
    CHECK(heard("1700000000000") == 1700000000000);
    CHECK(heard("\"1700000000000\"") == 1700000000000);
    CHECK(heard("1.5") == 2);
    CHECK(heard("1e20") == 0);
    CHECK(heard("\"9223372036854775808\"") == 0);
    CHECK(heard("9223372036854775807") == INT64_MAX);
}

void
check_receiver_fields() {
    const StoredSystem none = stored("{}");
    CHECK(none.source.empty());
    CHECK(none.port == 0);
    CHECK(none.bias_tee == -1);
    CHECK(none.gain_db == -1);
    CHECK(none.bandwidth_khz == -1);
    CHECK(none.remember_talkgroups);
    CHECK(!none.trunking);
    CHECK(none.force_key == 0);
    CHECK(text_of(none.place) == "{}");

    const auto port = [](const std::string& value) { return stored("{\"port\":" + value + "}").port; };
    CHECK(port("1234") == 1234);
    CHECK(port("\"001234\"") == 1234);
    CHECK(port("\" 7355 \"") == 7355);
    CHECK(port("1234.0") == 1234);
    CHECK(port("70000") == 70000);
    CHECK(port("-5") == -5);
    for (const char* value : {"true", "1234.6", "\"+5\"", "\"\"", "\"12x\"", "null", "4294968530", "\"99999999999\""}) {
        CHECK(port(value) == 0);
    }
    const auto valid = [](const std::string& value) {
        return dsd_library::system_input(stored("{\"port\":" + value + "}")).tuner.port.valid;
    };
    CHECK(valid("1"));
    CHECK(valid("65535"));
    CHECK(!valid("0"));
    CHECK(!valid("65536"));
    CHECK(!valid("-1"));

    // An old store's false is a switch nobody touched; 0 is off.
    const auto tee = [](const std::string& value) { return stored("{\"biasTee\":" + value + "}").bias_tee; };
    CHECK(tee("false") == -1);
    CHECK(tee("true") == 1);
    CHECK(tee("0") == 0);
    CHECK(tee("1") == 1);
    CHECK(tee("\"0\"") == 0);
    CHECK(tee("2") == -1);
    CHECK(tee("-2") == -1);
    CHECK(tee("null") == -1);
    CHECK(tee("\"x\"") == -1);
    const auto gain = [](const std::string& value) { return stored("{\"gainDb\":" + value + "}").gain_db; };
    CHECK(gain("0") == 0);
    CHECK(gain("49") == 49);
    CHECK(gain("50") == 49);
    CHECK(gain("-7") == -1);
    CHECK(gain("\"x\"") == -1);

    const dsd_session::AirspyInput airspy =
        stored(R"({"airspy":{"serial":12,"gain_mode":" Manual ","lna_agc":true,"vga_gain":null,"new":1}})").airspy;
    CHECK(airspy.settings[0].present);
    CHECK(airspy.settings[0].text == u"12");
    CHECK(!airspy.serial_is_text);
    CHECK(airspy.settings[2].text == u" Manual ");
    CHECK(airspy.gain_mode == u"manual");
    CHECK(airspy.settings[8].text == u"true");
    CHECK(airspy.settings[7].present);
    CHECK(airspy.settings[7].text.empty());
    CHECK(!airspy.settings[1].present);
    CHECK(stored(R"({"airspy":{"serial":""}})").airspy.serial_is_text);
    CHECK(!stored(R"({"airspy":["serial"]})").airspy.settings[0].present);
}

void
check_mode_and_key_fields() {
    CHECK(stored(R"({"decodeFlag":"-f1 -mq"})").decode_flag == u"-mq");
    CHECK(stored(R"({"decodeFlag":"-f1  -mq"})").decode_flag == u"-f1  -mq");
    const dsd_session::RadioInput radio = stored(R"({"radioSettings":{"modulation":2,"squelch":null,"new":1}})").radio;
    CHECK(radio.given);
    CHECK(radio.is_map);
    CHECK(radio.unknown_key);
    CHECK(!radio.decode_flag.present);
    CHECK(radio.modulation.text == u"2");
    CHECK(radio.modulation_number == 2);
    CHECK(radio.squelch.present);
    CHECK(radio.squelch.text.empty());
    const dsd_session::RadioInput no_radio = stored(R"({"radioSettings":[1]})").radio;
    CHECK(no_radio.is_map);
    CHECK(!no_radio.unknown_key);
    CHECK(!no_radio.modulation.present);
    CHECK(no_radio.modulation_number == 0);

    const auto type = [](const std::string& value) { return stored("{" + value + "}").key_type; };
    CHECK(type(R"("encKeyType":0)").empty());
    CHECK(type(R"("encKeyType":0,"encKeyValue":"")").empty());
    CHECK(type(R"("encKeyType":0,"encKeyValue":"12")") == u"basic");
    CHECK(type(R"("encKeyType":false,"encKeyValue":"12")") == u"basic");
    CHECK(type(R"("encKeyType":1)") == u"hex");
    CHECK(type(R"("encKeyType":2)") == u"rc4");
    CHECK(type(R"("encKeyType":3)") == u"scrambler");
    CHECK(type(R"("encKeyType":4)") == u"4");
    CHECK(type(R"("encKeyType":-1)") == u"-1");
    CHECK(type(R"("encKeyType":"0")") == u"0");
    CHECK(stored(R"({"encForceKey":"x"})").force_key == 0);
    CHECK(stored(R"({"encForceKey":2})").force_key == 2);
    CHECK(stored(R"({"encKeyValue":12})").key_value == u"12");
}

void
check_site_fields() {
    const std::string site = R"("rrSid":101,"rrSiteId":11)";
    const auto at = [&site](const std::string& position) { return stored("{" + site + "," + position + "}"); };
    const StoredSystem whole = at(
        R"("siteLat":"40.5","siteLon":-75,"hasSitePos":true,"siteName":"Site A","avoidSite":true,"rrSiteFreqsHz":[3e8,200000,300000000])");
    CHECK(whole.is_site());
    CHECK(whole.has_site_pos);
    CHECK(whole.site_lat > 40.4);
    CHECK(whole.site_lat < 40.6);
    CHECK(whole.site_lon < -74.9);
    CHECK(whole.site_name == u"Site A");
    CHECK(whole.avoid_site);
    CHECK(whole.site_freqs_hz == std::vector<std::int64_t>({200000, 300000000}));
    for (const char* none :
         {R"("siteLat":0,"siteLon":0,"hasSitePos":true)", R"("siteLat":91,"siteLon":0,"hasSitePos":true)",
          R"("siteLat":1,"siteLon":-181,"hasSitePos":true)", R"("siteLat":1,"hasSitePos":true)",
          R"("siteLon":1,"hasSitePos":true)", R"("siteLat":"x","siteLon":1,"hasSitePos":true)",
          R"("siteLat":1,"siteLon":null,"hasSitePos":true)", R"("siteLat":1,"siteLon":1)"}) {
        CHECK(!at(none).has_site_pos);
    }
    CHECK(at(R"("siteLat":"x","siteLon":5)").site_lon > 4.9);
    CHECK(at(R"("siteLat":true)").site_lat > 0.9);
    for (const char* none :
         {"[99999]", "[2147483648]", "[200000.5]", "[\"200000\"]", "[200000,true]", "200000", "[]"}) {
        CHECK(at(std::string("\"rrSiteFreqsHz\":") + none).site_freqs_hz.empty());
    }
    // Without a site its fields are left over from an older edit. The place is not one of them.
    const StoredSystem orphan = stored(
        R"({"rrSid":101,"siteLat":1,"siteLon":2,"hasSitePos":true,"siteName":"Site A","avoidSite":true,"rrSiteFreqsHz":[200000],"place":{"candidateStates":[1]}})");
    CHECK(!orphan.is_site());
    CHECK(!orphan.has_site_pos);
    CHECK(orphan.site_name.empty());
    CHECK(!orphan.avoid_site);
    CHECK(orphan.site_freqs_hz.empty());
    CHECK(!(orphan.site_lat > 0.0));
    CHECK(!(orphan.site_lon > 0.0));
    CHECK(text_of(orphan.place) == R"({"candidateStates":[1],"counties":[],"states":[]})");

    const auto place = [](const std::string& value) { return text_of(stored("{\"place\":" + value + "}").place); };
    CHECK(
        place(
            R"({"counties":[{"ctid":5},{"ctid":5,"name":"One","stid":3},{"ctid":5,"name":"Two"},{"ctid":6,"name":""}],"states":[{"stid":3,"x":1}],"new":1})")
        == R"({"candidateStates":[],"counties":[{"ctid":5,"name":"One","stid":3},{"ctid":6}],"states":[{"stid":3}]})");
    CHECK(place(R"({"candidateStates":[4,4,5]})") == R"({"candidateStates":[4,5],"counties":[],"states":[]})");
    const std::string long_name(129, 'x');
    for (const std::string& none :
         {std::string("null"), std::string("[]"), std::string(R"({"states":[]})"), std::string(R"({"states":[5]})"),
          std::string(R"({"states":[{"stid":0}]})"), std::string(R"({"states":[{"stid":"1"}]})"),
          std::string(R"({"states":[{"stid":1.5}]})"), std::string(R"({"states":[{"stid":1,"name":5}]})"),
          std::string(R"({"states":{"stid":1}})"), std::string(R"({"counties":[{"ctid":1,"stid":0}]})"),
          std::string(R"({"counties":[{"stid":1}]})"), std::string(R"({"candidateStates":[1,true]})"),
          std::string(R"({"states":[{"stid":1}],"candidateStates":5})"),
          R"({"states":[{"stid":1,"name":")" + long_name + "\"}]}"}) {
        CHECK(place(none) == "{}");
    }
    std::string many;
    for (int i = 1; i <= 65; ++i) {
        many += (i > 1 ? "," : "") + std::to_string(i);
    }
    CHECK(place("{\"candidateStates\":[" + many + "]}") == "{}");
}

void
check_dmr_channels() {
    const auto csv = [](const std::string& value) {
        const std::vector<DmrChannel> channels = stored("{\"dmrChannels\":" + value + "}").dmr_channels;
        return std::accumulate(channels.begin(), channels.end(), std::string(),
                               [](const std::string& text, const DmrChannel& channel) {
                                   return text + std::to_string(channel.lpcn) + "=" + std::to_string(channel.hz) + ";";
                               });
    };
    CHECK(csv(R"([{"lpcn":7,"hz":452000000},{"lpcn":2,"hz":0},{"lpcn":7,"hz":0},{"lpcn":1.0,"hz":100000}])")
          == "1=100000;2=0;7=452000000;");
    CHECK(
        csv(R"([{"lpcn":0,"hz":0},{"lpcn":4095,"hz":0},{"lpcn":1,"hz":99999},{"lpcn":1,"hz":2147483648},{"lpcn":"1","hz":0},{"lpcn":1,"hz":true},{"lpcn":1},5])")
            .empty());
    CHECK(csv(R"({"lpcn":1,"hz":0})").empty());
    std::string many;
    for (int i = 300; i >= 1; --i) {
        many += (i < 300 ? "," : "") + ("{\"hz\":0,\"lpcn\":" + std::to_string(i)) + "}";
    }
    const StoredSystem full = stored("{\"dmrChannels\":[" + many + "]}");
    CHECK(full.dmr_channels.size() == 256);
    CHECK(full.dmr_channels.front().lpcn == 45);
    CHECK(full.dmr_channels.back().lpcn == 300);
}

void
check_comparing() {
    const Store store = Store::Systems;
    CHECK(differing(store, "{}", "{}").empty());
    // The same whichever record comes first.
    CHECK(differing(store, R"({"zB":1})", R"({"zA":1})") == Keys({u"zA", u"zB"}));
    CHECK(differing(store, R"({"zA":1})", R"({"zB":1})") == Keys({u"zA", u"zB"}));
    // The same value in another spelling, of another type, or left out where that is the default.
    CHECK(
        differing(store,
                  R"({"port":1234,"trunking":true,"gainDb":49,"decodeFlag":"-mq","ppm":"3","airspy":{},"biasTee":-1})",
                  R"({"port":"001234","trunking":1,"gainDb":60,"decodeFlag":"-f1 -mq","ppm":3.0,"name":""})")
            .empty());
    CHECK(differing(store, R"({"encKeyType":0})", R"({"encKeyConfigured":true,"uid":"x"})").empty());
    // A field that hangs on another differs with it.
    CHECK(differing(store, R"({"encKeyType":0})", R"({"encKeyType":0,"encKeyValue":"12"})")
          == Keys({u"encKeyType", u"encKeyValue"}));
    CHECK(differing(store, R"({"rrSid":1,"rrSiteId":1,"siteName":"Site A"})", R"({"rrSid":1,"siteName":"Site A"})")
          == Keys({u"rrSiteId", u"siteName"}));
    CHECK(differing(store, R"({"biasTee":false})", R"({"biasTee":0})") == Keys({u"biasTee"}));
    CHECK(differing(store, R"({"airspy":{"serial":12}})", R"({"airspy":{"serial":"12"}})") == Keys({u"airspy"}));
    CHECK(differing(store, R"({"radioSettings":{"squelch":""}})", R"({"radioSettings":{}})")
          == Keys({u"radioSettings"}));
    CHECK(differing(store, R"({"dmrChannels":[{"lpcn":1,"hz":0}]})", R"({"dmrChannels":[{"lpcn":1,"hz":200000}]})")
          == Keys({u"dmrChannels"}));
    CHECK(differing(store, R"({"siteLat":1,"rrSid":1,"rrSiteId":1})", R"({"siteLat":1.0000001,"rrSid":1,"rrSiteId":1})")
          == Keys({u"siteLat"}));
    // What nobody knows is compared by its text: at the top, and in the three objects.
    CHECK(differing(store, R"({"zNew":1})", "{}") == Keys({u"zNew"}));
    CHECK(differing(store, R"({"zNew":1,"a":[2]})", R"({"zNew":"1","a":[2]})") == Keys({u"zNew"}));
    for (const char* key : {"airspy", "radioSettings", "place"}) {
        const std::string name = key;
        CHECK(differing(store, "{\"" + name + "\":{\"new\":1}}", "{\"" + name + "\":{\"new\":2}}")
              == Keys({Text(name.begin(), name.end())}));
    }

    check_each_field(store, R"({"rrSid":1,"rrSiteId":2,"siteLat":1,"siteLon":2,"encKeyType":"hex"})",
                     {{"name", "\"a\""},
                      {"sourceType", "\"usb\""},
                      {"host", "\"a\""},
                      {"port", "1"},
                      {"filePath", "\"a\""},
                      {"airspy", "{\"vga_gain\":\"1\"}"},
                      {"rtlSerial", "\"a\""},
                      {"biasTee", "1"},
                      {"ppm", "\"1\""},
                      {"freqMhz", "\"1\""},
                      {"decodeFlag", "\"-fs\""},
                      {"radioSettings", "{\"modulation\":\"1\"}"},
                      {"trunking", "true"},
                      {"gainDb", "1"},
                      {"bandwidthKhz", "48"},
                      {"hangtime", "\"1\""},
                      {"extraArgs", "\"a\""},
                      {"chanCsvPath", "\"a\""},
                      {"groupCsvPath", "\"a\""},
                      {"p25BandplanCsvPath", "\"a\""},
                      {"srcCsvPath", "\"a\""},
                      {"dmrChannels", "[{\"hz\":0,\"lpcn\":1}]"},
                      {"encKeyType", "\"rc4\""},
                      {"encKeyValue", "\"1\""},
                      {"encForceKey", "1"},
                      {"decryptionProfileUid", "\"a\""},
                      {"keyCsvPath", "\"a\""},
                      {"keyCsvHex", "true"},
                      {"rrSid", "3"},
                      {"rrSiteId", "3"},
                      {"siteName", "\"a\""},
                      {"siteLat", "3"},
                      {"siteLon", "3"},
                      {"hasSitePos", "true"},
                      {"rrSiteFreqsHz", "[200000]"},
                      {"avoidSite", "true"},
                      {"place", "{\"candidateStates\":[1]}"},
                      {"rememberTalkgroups", "false"},
                      {"lastHeard", "1"}});

    CHECK(differing(Store::Profiles, R"({"uid":"a","label":"One","keys":[1]})",
                    R"({"uid":"b","label":"Two","keys":[1.5]})")
          == Keys({u"label", u"keys"}));
}

void
check_rules() {
    const auto clash = [](Store store, const Text& a, const Text& b) {
        const bool out = dsd_library::fields_clash(store, a, b);
        CHECK(dsd_library::fields_clash(store, b, a) == out);
        return out;
    };
    const Store systems = Store::Systems;
    CHECK(clash(systems, u"name", u"name"));
    CHECK(!clash(systems, u"name", u"ppm"));
    CHECK(clash(systems, u"zNew", u"zNew"));
    CHECK(!clash(systems, u"zNew", u"other"));
    CHECK(clash(systems, u"host", u"port"));
    CHECK(clash(systems, u"biasTee", u"filePath"));
    CHECK(clash(systems, u"decodeFlag", u"radioSettings"));
    CHECK(clash(systems, u"radioSettings", u"encKeyValue"));
    CHECK(clash(systems, u"decodeFlag", u"decryptionProfileUid"));
    CHECK(!clash(systems, u"radioSettings", u"rrSid"));
    // What one program chooses can be wrong for the receiver or the mode that the other one chooses.
    for (const char16_t* key : {u"freqMhz", u"decodeFlag", u"radioSettings", u"bandwidthKhz", u"extraArgs"}) {
        CHECK(clash(systems, key, u"sourceType"));
    }
    CHECK(clash(systems, u"bandwidthKhz", u"decodeFlag"));
    CHECK(clash(systems, u"extraArgs", u"radioSettings"));
    CHECK(!clash(systems, u"bandwidthKhz", u"freqMhz"));
    CHECK(!clash(systems, u"extraArgs", u"name"));
    for (const char16_t* key : {u"freqMhz", u"decodeFlag", u"chanCsvPath", u"groupCsvPath", u"keyCsvPath", u"keyCsvHex",
                                u"p25BandplanCsvPath", u"srcCsvPath"}) {
        for (const char16_t* site : {u"rrSid", u"rrSiteId", u"siteName", u"siteLat", u"siteLon", u"hasSitePos",
                                     u"place", u"rrSiteFreqsHz", u"avoidSite"}) {
            CHECK(clash(systems, key, site));
            CHECK(clash(systems, site, u"rrSid"));
        }
    }
    CHECK(!clash(systems, u"freqMhz", u"chanCsvPath"));
    CHECK(!clash(systems, u"encKeyValue", u"rrSid"));
    CHECK(!clash(systems, u"gainDb", u"biasTee"));
    CHECK(clash(Store::Profiles, u"keys", u"protocol"));
    CHECK(!clash(Store::Profiles, u"label", u"keys"));

    const auto shown = [](Store store, const Text& key) { return dsd_library::field_rule(store, key).may_show; };
    for (const char16_t* key : {u"name", u"freqMhz", u"sourceType", u"port", u"hangtime", u"gainDb", u"biasTee",
                                u"trunking", u"keyCsvHex", u"siteName", u"avoidSite", u"rememberTalkgroups"}) {
        CHECK(shown(systems, key));
    }
    for (const char16_t* key : {u"encKeyType", u"encKeyValue", u"encForceKey", u"decryptionProfileUid", u"extraArgs",
                                u"airspy", u"radioSettings", u"zNew", u"uid", u"siteLat", u"place"}) {
        CHECK(!shown(systems, key));
    }
    // What can hold an option, a password or the query of an address.
    for (const char16_t* key : {u"decodeFlag", u"host", u"filePath", u"chanCsvPath", u"groupCsvPath", u"keyCsvPath",
                                u"p25BandplanCsvPath", u"srcCsvPath"}) {
        CHECK(!shown(systems, key));
    }
    CHECK(shown(Store::Profiles, u"label"));
    CHECK(!shown(Store::Profiles, u"directValue"));
    CHECK(!shown(Store::Profiles, u"keys"));
}

void
check_saving() {
    const auto save = [](const std::string& record, const std::string& draft) {
        return saved(Store::Systems, record, draft);
    };
    CHECK(save(R"({"name":"One","zNew":1})", R"({"name":"Two"})") == R"({"name":"Two","zNew":1})");
    CHECK(save("{}", R"({"name":"Two","encKeyConfigured":false,"encKeyType":"hex"})")
          == R"({"encKeyConfigured":true,"encKeyType":"hex","name":"Two"})");
    CHECK(save(R"({"uid":"a"})", R"({"uid":"b","ppm":"1"})") == R"({"ppm":"1","uid":"a"})");
    // Another mode without radio settings of its own.
    const std::string radio =
        R"({"decodeFlag":"-f1","radioSettings":{"decodeFlag":"-fs","modulation":"1","new":1,"squelch":"off"}})";
    CHECK(save(radio, R"({"decodeFlag":"-ft"})")
          == R"({"decodeFlag":"-ft","radioSettings":{"new":1,"squelch":"off"}})");
    CHECK(save(radio, R"({"decodeFlag":"-f1"})") == radio);
    CHECK(save(radio, R"({"decodeFlag":"-ft","radioSettings":{"modulation":"2"}})")
          == R"({"decodeFlag":"-ft","radioSettings":{"modulation":"2"}})");
    // A start refuses a radio setting nobody knows: it stays while they are left alone, and goes with new ones.
    CHECK(save(radio, R"({"ppm":"1"})").find(R"("new":1)") != std::string::npos);
    CHECK(save(R"({"radioSettings":{"new":1}})", R"({"radioSettings":{}})") == R"({"radioSettings":{}})");
    // Elsewhere it stays, whatever clears the ones that are known.
    for (const char* empty : {"{}", "null", "5"}) {
        CHECK(save(R"({"airspy":{"new":1,"serial":""}})", std::string("{\"airspy\":") + empty + "}")
              == R"({"airspy":{"new":1}})");
        CHECK(save(R"({"place":{"new":1,"states":[]}})", std::string("{\"place\":") + empty + "}")
              == R"({"place":{"new":1}})");
    }
    CHECK(save(R"({"airspy":{"serial":""}})", R"({"airspy":null})") == R"({"airspy":null})");
    // A key kind stored as a number keeps its meaning.
    CHECK(save(R"({"encKeyType":0})", R"({"encKeyValue":"12"})") == R"({"encKeyType":"","encKeyValue":"12"})");
    CHECK(save(R"({"encKeyType":0,"encKeyValue":"12"})", R"({"encKeyValue":""})")
          == R"({"encKeyType":"basic","encKeyValue":""})");
    CHECK(save(R"({"encKeyType":2,"encKeyConfigured":false})", R"({"encKeyType":""})")
          == R"({"encKeyConfigured":false,"encKeyType":""})");
    // The fields of a site that is none go; those that are not there do not come.
    CHECK(
        save(R"({"rrSid":1,"rrSiteId":2,"siteName":"Site A","siteLat":1.5,"avoidSite":true,"rrSiteFreqsHz":[200000]})",
             R"({"rrSid":0})")
        == R"({"avoidSite":false,"rrSid":0,"rrSiteFreqsHz":[],"rrSiteId":2,"siteLat":0,"siteName":""})");
    CHECK(save(R"({"siteName":"Site A","siteLon":3})", R"({"rrSid":1,"rrSiteId":2,"siteLon":4})")
          == R"({"rrSid":1,"rrSiteId":2,"siteLat":0,"siteLon":4,"siteName":""})");
    CHECK(save(R"({"rrSid":1,"rrSiteId":2,"siteLon":5})", R"({"hasSitePos":true})")
          == R"({"hasSitePos":true,"rrSid":1,"rrSiteId":2,"siteLat":0,"siteLon":5})");
    CHECK(save(R"({"rrSid":1,"rrSiteId":2,"siteLat":1,"siteLon":5,"hasSitePos":true})", R"({"siteLat":200})")
          == R"({"hasSitePos":false,"rrSid":1,"rrSiteId":2,"siteLat":200,"siteLon":5})");
    // A new record has both halves of a position or none.
    CHECK(save("{}", R"({"rrSid":1,"rrSiteId":2,"hasSitePos":true,"siteLat":40})")
          == R"({"hasSitePos":false,"rrSid":1,"rrSiteId":2,"siteLat":40})");
    CHECK(save("{}", R"({"rrSid":1,"rrSiteId":2,"hasSitePos":true,"siteLon":40})")
          == R"({"hasSitePos":false,"rrSid":1,"rrSiteId":2,"siteLon":40})");
    Fields added = fields(R"({"rrSid":1,"rrSiteId":2,"hasSitePos":true,"siteLat":40})");
    dsd_library::settle(Store::Systems, Fields(), added, &added);
    CHECK(object(added) == R"({"hasSitePos":false,"rrSid":1,"rrSiteId":2,"siteLat":40})");
    CHECK(saved(Store::Profiles, R"({"uid":"a","keys":[1]})", R"({"uid":"b","keys":[]})")
          == R"({"keys":[],"uid":"a"})");
}

/* Storage is overwritten before it is freed, and a text that no scan has seen does no harm. */
void
check_storage() {
    static_assert(std::is_same<Json::allocator_type, dsd_library::WipingAllocator<char>>::value, "a value is wiped");
    CHECK(!(dsd_library::WipingAllocator<char>() != dsd_library::WipingAllocator<char16_t>()));
    char secret[] = "0A0A0B0B0C0C";
    dsd_library::wipe_storage(secret, sizeof secret);
    CHECK(std::all_of(std::begin(secret), std::end(secret), [](char c) { return c == '\0'; }));
    for (const std::string& bad : {std::string(), std::string("\""), std::string("\"\\\""), std::string("\"\\u12\""),
                                   std::string("\"\xF0\x9F\""), std::string("-"), std::string("x"), std::string("[")}) {
        Fields broken;
        broken[u"name"] = Json(bad.begin(), bad.end());
        broken[u"place"] = Json(bad.begin(), bad.end());
        CHECK(text_of(dsd_library::read_system(broken).place) == "{}");
    }
}

/* The old form of a mode is the same one, whichever side has it. */
void
check_site_rule() {
    const auto ends = [](const std::string& was, const std::string& draft) {
        const Fields opened = fields(R"({"decodeFlag":")" + was + R"(","freqMhz":"851.0125","rrSid":7,"rrSiteId":1})");
        return dsd_library::tuning_change_ends_site(opened, fields(R"({"decodeFlag":")" + draft + "\"}"));
    };
    CHECK(!ends("-f1 -mq", "-mq") && !ends("-mq", "-f1 -mq") && !ends("-f1 -mq", "-f1 -mq"));
    CHECK(ends("-f1", "-mq") && ends("-mq", "-f1"));
}

} // namespace

int
main() {
    check_files();
    check_sizes();
    check_ids();
    check_other_types();
    check_receiver_fields();
    check_mode_and_key_fields();
    check_site_fields();
    check_site_rule();
    check_dmr_channels();
    check_comparing();
    check_rules();
    check_saving();
    check_storage();
    check_memory();
    check_scan_lists();
    check_settings();
    check_profiles();
    return 0;
}
