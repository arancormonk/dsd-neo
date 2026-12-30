// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The scan lists and the settings of APP_CONTROL_STORED_RECORD (test_app_control_stored_record.cpp). */

#include <cmath>
#include <cstddef>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "stored_record_checks.h"

namespace stored_record_checks {

namespace {

using dsd_library::Fields;
using dsd_library::Store;
using dsd_library::StoredNumber;
using dsd_library::StoredPin;
using dsd_library::StoredScanEntry;
using dsd_library::StoredScanList;
using dsd_library::StoredSettings;
using dsd_library::Text;

using Keys = std::vector<Text>;

StoredScanList
list(const std::string& text) {
    return dsd_library::read_scan_list(fields(text));
}

StoredSettings
settings(const std::string& text) {
    return dsd_library::read_settings(fields(text));
}

/* The settings with @p key alone. */
StoredSettings
setting(const std::string& key, const std::string& value) {
    return settings("{\"" + key + "\":" + value + "}");
}

/* @p text as the JSON text that holds it. */
std::string
quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        out += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
    }
    return out + '"';
}

bool
is(const StoredNumber& number, bool valid, int value, const Text& text) {
    return number.number.valid == valid && number.number.value == value && number.text == text;
}

void
check_list_fields() {
    const StoredScanList none = list("{}");
    CHECK(none.source == u"usb");
    CHECK(none.source_is_text);
    CHECK(none.port.valid);
    CHECK(none.port.number == 1234);
    CHECK(is(none.gain_db, true, -1, u"-1"));
    CHECK(is(none.bandwidth_khz, true, -1, u"-1"));
    CHECK(is(none.dwell_ms, true, 0, u"0"));
    CHECK(none.bias_text == u"-1");
    CHECK(none.bias_tee.number.value == -1);
    CHECK(!none.bias_tee.is_bool);
    CHECK(none.target_source == u"entries");
    CHECK(none.entries.empty());
    CHECK(!none.is_draft);
    CHECK(none.last_heard == 0);

    // What a check reads by its text and a start by its number.
    const auto gain = [](const std::string& value) { return list("{\"gainDb\":" + value + "}").gain_db; };
    CHECK(is(gain("5"), true, 5, u"5"));
    CHECK(is(gain("\"5\""), true, 5, u"5"));
    CHECK(is(gain("5.4"), true, 5, u"5.4"));
    CHECK(is(gain("null"), false, 0, u""));
    CHECK(is(gain("\"5.0\""), false, 0, u"5.0"));
    CHECK(is(gain("true"), true, 1, u"true"));
    const StoredScanList old = list(R"({"biasTee":true,"sourceType":5})");
    CHECK(old.bias_tee.is_bool);
    CHECK(old.bias_tee.on);
    CHECK(old.bias_tee.number.value == 1);
    CHECK(old.bias_text == u"true");
    CHECK(old.source == u"5");
    CHECK(!old.source_is_text);

    // Whether the port rule takes a value, and the number it is written with.
    const auto port = [](const std::string& value) { return list("{\"port\":" + value + "}").port; };
    CHECK(port("\"001234\"").valid);
    CHECK(port("\"001234\"").number == 1234);
    CHECK(port("\"\\u00a01234\"").valid);
    CHECK(port("\"\\u00a01234\"").number == 0);
    CHECK(!port("1234.6").valid);
    CHECK(port("1234.6").number == 1235);
    CHECK(!port("true").valid);
    CHECK(port("true").number == 1);
    CHECK(!port("65536").valid);
    CHECK(port("65536").number == 65536);
    CHECK(!port("null").valid);
    CHECK(port("null").number == 0);
    CHECK(!port("\"0\"").valid);
    CHECK(!port("\"+5\"").valid);
    CHECK(port("\"+5\"").number == 5);
    CHECK(!port("\"\"").valid);

    const dsd_session::ScanListInput input = dsd_library::scan_list_input(list(
        R"({"host":"h","rtlSerial":"r","ppm":"1","groupCsvPath":"g","srcCsvPath":"s","voiceOnly":1,"skipSilent":"x","defaultDwellMs":500,"defaultHoldMs":"600"})"));
    CHECK(input.tuner.host == u"h");
    CHECK(input.tuner.rtl_serial == u"r");
    CHECK(input.tuner.ppm == u"1");
    CHECK(input.group_csv == u"g");
    CHECK(input.source_csv == u"s");
    CHECK(input.voice_only);
    CHECK(input.skip_silent);
    CHECK(input.dwell_ms.value == 500);
    CHECK(input.hold_text == u"600");
}

void
check_targets() {
    const std::string both = R"("targetsCsvPath":"/tmp/t.csv","entries":[{"uid":"a"}])";
    const StoredScanList csv = list("{\"targetSource\":\"csv\"," + both + "}");
    CHECK(csv.targets_csv == u"/tmp/t.csv");
    CHECK(csv.entries.empty());
    const StoredScanList own = list("{" + both + "}");
    CHECK(own.targets_csv.empty());
    CHECK(own.entries.size() == 1);
    CHECK(list("{\"targetSource\":null," + both + "}").target_source.empty());

    const std::vector<StoredScanEntry> entries =
        list(
            R"({"entries":[{"uid":7,"kind":"system","systemUid":"s","name":"n","protocol":"p25","freqMhz":851.5,"enabled":0,"dwellMs":"500","holdMs":5.4,"gainDb":true,"modulation":"c4fm","decryptionMode":null,"decryptionProfileUid":"p","new":1},{},5]})")
            .entries;
    CHECK(entries.size() == 3);
    const StoredScanEntry& first = entries[0];
    CHECK(first.uid == u"7");
    CHECK(first.kind == u"system");
    CHECK(first.system_uid == u"s");
    CHECK(first.name == u"n");
    CHECK(first.protocol == u"p25");
    CHECK(first.freq_mhz == u"851.5");
    CHECK(!first.enabled);
    CHECK(first.dwell_ms.valid);
    CHECK(first.dwell_ms.value == 500);
    CHECK(!first.hold_ms.valid);
    CHECK(!first.gain_db.valid);
    CHECK(first.modulation == u"c4fm");
    CHECK(first.decryption_mode.empty());
    CHECK(first.profile_uid == u"p");
    CHECK(object(first.unknown) == R"({"new":1})");
    for (std::size_t i = 1; i < entries.size(); ++i) {
        const StoredScanEntry& entry = entries[i];
        CHECK(entry.uid.empty());
        CHECK(entry.kind == u"freq");
        CHECK(entry.enabled);
        CHECK(entry.dwell_ms.value == 0);
        CHECK(entry.gain_db.value == -1);
        CHECK(entry.decryption_mode == u"inherit");
        CHECK(entry.unknown.empty());
    }
    CHECK(list(R"({"entries":"abc"})").entries.empty());
    CHECK(list(R"({"entries":{"a":1}})").entries.empty());
}

void
check_list_comparing() {
    const Store store = Store::ScanLists;
    CHECK(
        differing(store, "{}",
                  R"({"port":"1234","gainDb":"-1","sourceType":"usb","targetSource":"entries","entries":[],"uid":"x"})")
            .empty());
    CHECK(differing(store, R"({"gainDb":5})", R"({"gainDb":5.4})") == Keys({u"gainDb"}));
    CHECK(differing(store, R"({"biasTee":true})", R"({"biasTee":"true"})") == Keys({u"biasTee"}));
    CHECK(differing(store, R"({"biasTee":0.9})", R"({"biasTee":"0.9"})") == Keys({u"biasTee"}));
    CHECK(differing(store, R"({"sourceType":5})", R"({"sourceType":"5"})") == Keys({u"sourceType"}));
    CHECK(differing(store, R"({"port":1235})", R"({"port":1234.6})") == Keys({u"port"}));
    CHECK(differing(store, R"({"airspy":{"new":1}})", R"({"airspy":{}})") == Keys({u"airspy"}));
    // Entries: in their order, by what they mean, with what nobody knows. Those of a list that runs from a file are none.
    CHECK(differing(store, R"({"entries":[{"uid":"a","dwellMs":0}]})", R"({"entries":[{"uid":"a","enabled":1}]})")
              .empty());
    CHECK(differing(store, R"({"entries":[{"uid":"a"},{"uid":"b"}]})", R"({"entries":[{"uid":"b"},{"uid":"a"}]})")
          == Keys({u"entries"}));
    CHECK(differing(store, R"({"entries":[{"uid":"a","new":1}]})", R"({"entries":[{"uid":"a"}]})")
          == Keys({u"entries"}));
    CHECK(differing(store, R"({"targetSource":"csv","entries":[{"uid":"a"}]})", R"({"targetSource":"csv"})").empty());
    // What is no list is no entry either.
    CHECK(differing(store, R"({"targetSource":"csv","entries":{"new":1}})", R"({"targetSource":"csv"})").empty());
    CHECK(differing(store, R"({"entries":{"new":1}})", R"({"entries":{"new":2}})").empty());
    CHECK(differing(store, R"({"targetSource":"csv","targetsCsvPath":"t"})", R"({"targetsCsvPath":"t"})")
          == Keys({u"targetSource", u"targetsCsvPath"}));

    check_each_field(store, "{}",
                     {{"name", "\"a\""},
                      {"sourceType", "\"tcp\""},
                      {"host", "\"a\""},
                      {"port", "1"},
                      {"airspy", "{\"serial\":\"\"}"},
                      {"rtlSerial", "\"a\""},
                      {"biasTee", "1"},
                      {"ppm", "\"1\""},
                      {"gainDb", "1"},
                      {"bandwidthKhz", "48"},
                      {"voiceOnly", "true"},
                      {"skipSilent", "true"},
                      {"defaultDwellMs", "1"},
                      {"defaultHoldMs", "1"},
                      {"groupCsvPath", "\"a\""},
                      {"srcCsvPath", "\"a\""},
                      {"lastHeard", "1"},
                      {"isDraft", "true"},
                      {"targetSource", "\"csv\""},
                      {"entries", "[{}]"}});
    check_each_field(store, R"({"targetSource":"csv"})", {{"targetsCsvPath", "\"a\""}});
    for (const char* member : {"uid", "kind", "systemUid", "name", "protocol", "freqMhz", "enabled", "dwellMs",
                               "holdMs", "gainDb", "modulation", "decryptionMode", "decryptionProfileUid"}) {
        CHECK(differing(store, R"({"entries":[{}]})", std::string(R"({"entries":[{")") + member + "\":false}]}")
              == Keys({u"entries"}));
    }

    CHECK(dsd_library::fields_clash(store, u"entries", u"targetsCsvPath"));
    CHECK(dsd_library::fields_clash(store, u"isDraft", u"targetSource"));
    CHECK(dsd_library::fields_clash(store, u"ppm", u"sourceType"));
    CHECK(!dsd_library::fields_clash(store, u"name", u"entries"));
    CHECK(!dsd_library::field_rule(store, u"entries").may_show);
    for (const char16_t* key : {u"host", u"groupCsvPath", u"srcCsvPath", u"targetsCsvPath"}) {
        CHECK(!dsd_library::field_rule(store, key).may_show); /* it can hold a password or the query of an address */
    }
    CHECK(dsd_library::field_rule(store, u"voiceOnly").may_show);
}

void
check_list_saving() {
    const auto save = [](const std::string& record, const std::string& draft) {
        return saved(Store::ScanLists, record, draft);
    };
    CHECK(
        save(R"({"entries":[{"uid":"a"}],"targetSource":"csv","targetsCsvPath":"t"})", R"({"targetSource":"entries"})")
        == R"({"entries":[],"targetSource":"entries","targetsCsvPath":""})");
    CHECK(save(R"({"entries":[{"uid":"a"}],"targetsCsvPath":"t"})", R"({"targetSource":"csv"})")
          == R"({"entries":[],"targetSource":"csv","targetsCsvPath":""})");
    CHECK(save(R"({"entries":[{"uid":"a"}]})", R"({"targetSource":"csv","targetsCsvPath":"t"})")
          == R"({"entries":[],"targetSource":"csv","targetsCsvPath":"t"})");
    CHECK(save("{}", R"({"entries":[{"uid":"a"}]})") == R"({"entries":[{"uid":"a"}],"targetsCsvPath":""})");
    // What nobody knows goes along with its entry, by the uid.
    CHECK(
        save(R"({"entries":[{"new":1,"uid":"a"},{"new":2,"uid":"b"},{"new":3}]})", R"({"entries":[{"uid":"b"},{},7]})")
        == R"({"entries":[{"new":2,"uid":"b"},{},7],"targetsCsvPath":""})");
    CHECK(save(R"({"entries":[{"new":1,"uid":"a"}]})", R"({"entries":5})") == R"({"entries":5,"targetsCsvPath":""})");
    // A second new entry of that uid is another target.
    CHECK(save(R"({"entries":[{"new":1,"uid":"a"},{"new":2,"uid":"a"}]})",
               R"({"entries":[{"uid":"a"},{"uid":"a"},{"new":3,"uid":"a"}]})")
          == R"({"entries":[{"new":1,"uid":"a"},{"uid":"a"},{"new":3,"uid":"a"}],"targetsCsvPath":""})");
    // Entries that did not run, because the targets came from a file, are gone with all they held.
    CHECK(save(R"({"entries":[{"new":1,"uid":"a"}],"targetSource":"csv"})",
               R"({"entries":[{"uid":"a"}],"targetSource":"entries"})")
          == R"({"entries":[{"uid":"a"}],"targetSource":"entries","targetsCsvPath":""})");
    CHECK(save(R"({"airspy":{"new":1,"serial":""},"targetsCsvPath":""})", R"({"airspy":null})")
          == R"({"airspy":{"new":1},"targetsCsvPath":""})");
}

void
check_plain_settings() {
    const StoredSettings none = settings("{}");
    const auto quiet = [](const std::string& value) { return setting("radio/squelch", value).squelch; };
    CHECK(none.skip_encrypted);
    CHECK(none.persist_lockouts);
    CHECK(!none.auto_ppm);
    CHECK(none.gain_db == 30);
    CHECK(none.bandwidth_khz == 48);
    CHECK(quiet("null") == u"noise+10");
    CHECK(none.recording_limit_mb == 1000);
    CHECK(none.analog_max_gap_ms == 200);
    CHECK(none.analog_preroll_ms == 200);
    CHECK(none.explore.port == 1234);
    CHECK(none.pinned.empty());
    CHECK(!none.receiver.damaged);
    CHECK(none.hangtime_sec > 1.99);
    CHECK(none.hangtime_sec < 2.01);
    CHECK(text_of(none.search_ranges) == "[]");

    // "off" is no answer, and so the default.
    const auto skip = [](const std::string& value) { return setting("decode/skipEncrypted", value).skip_encrypted; };
    const auto crc = [](const std::string& value) { return setting("decode/relaxedCrc", value).relaxed_crc; };
    CHECK(skip("\"off\""));
    CHECK(!crc("\"off\""));
    CHECK(!skip("\" FALSE \""));
    CHECK(!skip("0"));
    CHECK(crc("\"True\""));
    CHECK(crc("1.0"));
    CHECK(skip("2"));
    CHECK(!crc("2"));
    CHECK(skip("null"));
    CHECK(!crc("\"yes\""));
    CHECK(skip("0.4"));

    const auto seconds = [](const std::string& value) {
        return std::lround(setting("decode/hangtimeSec", value).hangtime_sec * 10.0);
    };
    CHECK(seconds("0") == 0);
    CHECK(seconds("\"2.5\"") == 25);
    CHECK(seconds("1.26") == 13);
    CHECK(seconds("-1") == 0);
    CHECK(seconds("99") == 300);
    CHECK(seconds("\"x\"") == 20);
    CHECK(seconds("null") == 20);
    CHECK(seconds("\"inf\"") == 20);
    const auto gain = [](const std::string& value) { return setting("tuner/gainDb", value).gain_db; };
    CHECK(gain("0") == 0);
    CHECK(gain("-5") == 0);
    CHECK(gain("99") == 49);
    CHECK(gain("\"x\"") == 30);
    CHECK(setting("tuner/ppm", "\"-3\"").ppm == -3);
    CHECK(setting("tuner/bandwidthKhz", "null").bandwidth_khz == 48);
    CHECK(quiet("\"off\"") == u"off");
    CHECK(quiet("\"auto+2\"") == u"noise+10");
    CHECK(setting("recording/limitMb", "0").recording_limit_mb == 0);
    CHECK(setting("recording/limitMb", "300").recording_limit_mb == 1000);
    CHECK(setting("recording/analogMaxGapMs", "10000").analog_max_gap_ms == 10000);
    CHECK(setting("recording/analogMaxGapMs", "10001").analog_max_gap_ms == 200);
    CHECK(setting("recording/analogPrerollMs", "1000").analog_preroll_ms == 1000);
    CHECK(setting("recording/analogPrerollMs", "-1").analog_preroll_ms == 200);

    const StoredSettings tuners = settings(
        R"({"explore/sourceType":"udp","explore/host":"h","explore/port":0,"explore/freqMhz":851.5,"search/sourceType":"rtltcp","search/port":"7355"})");
    CHECK(tuners.explore.source.empty());
    CHECK(tuners.explore.host == u"h");
    CHECK(tuners.explore.port == 1234);
    CHECK(tuners.explore_freq_mhz == u"851.5");
    CHECK(tuners.search.source == u"rtltcp");
    CHECK(tuners.search.port == 7355);
}

void
check_lists_in_settings() {
    const auto companions = [](const std::string& value) {
        return setting("listen/lastStartedCompanions", value).last_started_companions;
    };
    CHECK(companions(R"(["a","",null,5])") == Keys({u"a", u"5"}));
    CHECK(companions("\"a\"") == Keys({u"a"}));
    CHECK(companions("5").empty());
    CHECK(companions("\"\"").empty());
    CHECK(companions("{\"a\":1}").empty());

    const auto pins = [](const std::string& value) {
        const std::vector<StoredPin> pinned = setting("listen/pinned", value).pinned;
        return std::accumulate(pinned.begin(), pinned.end(), Text(), [](const Text& text, const StoredPin& pin) {
            return text + pin.kind + u":" + pin.uid + u" ";
        });
    };
    CHECK(
        pins(quoted(
            R"([{"kind":"scan","uid":"a"},{"kind":"explore","uid":"x"},{"kind":"search"},{"kind":"scan","uid":"a"}])"))
        == u"scan:a explore: search: ");
    CHECK(
        pins(quoted(
            R"([{"kind":"site","uid":"{0A0B0C0D-0000-4000-8000-00000000000F}"},{"kind":"system","uid":"a"},{"kind":"other"},7])"))
        == u"site:0a0b0c0d-0000-4000-8000-00000000000f ");
    CHECK(pins(quoted(R"([{"kind":"scan","uid":""},{"kind":"scan","uid":5},{"kind":"scan","uid":")"
                      + std::string(129, 'a') + "\"}]"))
              .empty());
    CHECK(pins(R"([{"kind":"search"}])").empty());
    CHECK(pins(quoted("{}")).empty());
    CHECK(pins("\"\"").empty());
    // A number no double can hold spoils the whole text, a very small one does not.
    CHECK(pins(quoted(R"([{"kind":"search"},{"kind":"explore","new":[1e400]}])")).empty());
    CHECK(pins(quoted(R"([{"kind":"search"},1e-310,{"kind":"explore","new":1e-310}])")) == u"search: explore: ");
    std::string many;
    for (int i = 0; i < 8; ++i) {
        many += (i > 0 ? "," : "") + (R"({"kind":"scan","uid":")" + std::to_string(i)) + "\"}";
    }
    CHECK(setting("listen/pinned", quoted("[" + many + "]")).pinned.size() == 6);
}

/* The companions of a scan do not follow another session, be it the next or a later one. */
void
check_last_started_saving() {
    const auto save = [](const std::string& record, const std::string& draft) {
        return saved(Store::Settings, record, draft);
    };
    const std::string scan =
        R"({"listen/lastStartedCompanions":["b"],"listen/lastStartedKind":"scan","listen/lastStartedUid":"a"})";
    const std::string none =
        R"({"listen/lastStartedCompanions":[],"listen/lastStartedKind":"saved","listen/lastStartedUid":"s"})";
    CHECK(save(scan, R"({"listen/lastStartedKind":"saved","listen/lastStartedUid":"s"})") == none);
    CHECK(save(scan, R"({"listen/lastStartedUid":"c"})")
          == R"({"listen/lastStartedCompanions":[],"listen/lastStartedKind":"scan","listen/lastStartedUid":"c"})");
    CHECK(save(none, R"({"listen/lastStartedKind":"scan","listen/lastStartedUid":"c"})")
          == R"({"listen/lastStartedCompanions":[],"listen/lastStartedKind":"scan","listen/lastStartedUid":"c"})");
    CHECK(save(scan, R"({"listen/lastStartedCompanions":["d"],"listen/lastStartedUid":"c"})")
          == R"({"listen/lastStartedCompanions":["d"],"listen/lastStartedKind":"scan","listen/lastStartedUid":"c"})");
    CHECK(save(scan, R"({"listen/lastStartedUid":"a"})") == scan);
    CHECK(save("{}", R"({"listen/lastStartedUid":"a"})") == R"({"listen/lastStartedUid":"a"})");
}

void
check_receiver() {
    const auto receiver = [](const std::string& value) { return setting("receiver/choice", quoted(value)).receiver; };
    CHECK(!receiver(R"({"kind":""})").damaged);
    CHECK(receiver(R"({"kind":""})").kind.empty());
    const auto usb = receiver(R"({"kind":"usb","rtlSerial":"0001","host":"h","port":7355})");
    CHECK(!usb.damaged);
    CHECK(usb.kind == u"usb");
    CHECK(usb.rtl_serial == u"0001");
    CHECK(usb.host == u"h");
    CHECK(usb.port == 7355);
    CHECK(receiver(R"({"kind":"rtltcp","host":" h "})").host == u"h");
    CHECK(!receiver(R"({"kind":"rtltcp","host":" h "})").damaged);
    const auto airspy = receiver(
        R"({"kind":"airspy","airspy":{"serial":"","lna_agc":"On","gain_mode":"MANUAL","sample_rate":"auto"}})");
    CHECK(!airspy.damaged);
    CHECK(airspy.airspy.serial_is_text);
    CHECK(airspy.airspy.settings[8].text == u"1");
    CHECK(airspy.airspy.settings[2].text == u"manual");
    CHECK(airspy.airspy.settings[1].text == u"0");
    CHECK(!airspy.airspy.settings[3].present);
    // Damaged: stored, but no text, no object, without a kind, or with a field that breaks its rule. The rest is kept.
    for (const char* damaged :
         {"", "[]", "{}", R"({"host":"h"})", R"({"kind":"soapy"})", R"({"kind":5})", R"({"kind":"usb","rtlSerial":5})",
          R"({"kind":"usb","rtlSerial":"a:b"})", R"({"kind":"rtltcp"})", R"({"kind":"rtltcp","host":"a b"})",
          R"({"kind":"usb","port":"1234"})", R"({"kind":"usb","port":0})", R"({"kind":"usb","port":65536})",
          R"({"kind":"airspy","airspy":[]})", R"({"kind":"airspy","airspy":{"lna_gain":5}})",
          R"({"kind":"airspy","airspy":{"serial":"xyz"}})", R"({"kind":"airspy","airspy":{"lna_gain":"x"}})",
          R"({"kind":"usb","new":1e400})", R"({"kind":"usb","new":[{"a":-1e-400}]})"}) {
        CHECK(receiver(damaged).damaged);
    }
    CHECK(receiver(R"({"kind":"usb","rtlSerial":"0001","port":0})").rtl_serial == u"0001");
    CHECK(setting("receiver/choice", R"({"kind":"usb"})").receiver.damaged);
    CHECK(setting("receiver/choice", "null").receiver.damaged);
}

/* A new app receiver keeps what is stored for the other kinds. */
void
check_receiver_saving() {
    const auto save = [](const std::string& stored, const std::string& draft) {
        const Fields before = fields(stored.empty() ? "{}" : "{\"receiver/choice\":" + quoted(stored) + "}");
        const Fields edit = fields("{\"receiver/choice\":" + quoted(draft) + "}");
        Fields row = edit;
        dsd_library::settle(Store::Settings, before, edit, &row);
        const std::string text = text_of(row.at(u"receiver/choice"));
        std::string out;
        for (std::size_t i = 1; i + 1 < text.size(); ++i) {
            if (text[i] != '\\' || text[i - 1] == '\\') {
                out += text[i];
            }
        }
        return out;
    };
    const std::string all =
        R"({"airspy":{"lna_gain":"1"},"host":"h","kind":"rtltcp","new":1,"port":7355,"rtlSerial":"0001"})";
    CHECK(save(all, R"({"kind":"usb","rtlSerial":"0002"})")
          == R"({"airspy":{"lna_gain":"1"},"host":"h","kind":"usb","port":7355,"rtlSerial":"0002"})");
    CHECK(save(all, R"({"kind":""})")
          == R"({"airspy":{"lna_gain":"1"},"host":"h","kind":"","port":7355,"rtlSerial":"0001"})");
    CHECK(save(all, R"({"kind":"rtltcp","host":" g ","port":1})")
          == R"({"airspy":{"lna_gain":"1"},"host":"g","kind":"rtltcp","port":1,"rtlSerial":"0001"})");
    CHECK(save(all, R"({"airspy":{"gain_mode":"MANUAL"},"kind":"airspy"})")
          == R"({"airspy":{"gain_mode":"manual"},"host":"h","kind":"airspy","port":7355,"rtlSerial":"0001"})");
    // A stored field that breaks its rule is not carried along, and a damaged new choice stays as it is.
    CHECK(save(R"({"host":"a b","kind":"soapy","port":7355})", R"({"kind":"usb"})")
          == R"({"kind":"usb","port":7355,"rtlSerial":""})");
    CHECK(save("", R"({"kind":"usb"})") == R"({"kind":"usb","rtlSerial":""})");
    CHECK(save(all, R"({"kind":"rtltcp"})") == R"({"kind":"rtltcp"})");
    // Another setting leaves the choice alone.
    CHECK(saved(Store::Settings, R"({"receiver/choice":"{\"kind\":\"usb\"}"})", R"({"tuner/ppm":1})")
          == R"({"receiver/choice":"{\"kind\":\"usb\"}","tuner/ppm":1})");
}

} // namespace

void
check_scan_lists() {
    check_list_fields();
    check_targets();
    check_list_comparing();
    check_list_saving();
}

void
check_settings() {
    check_plain_settings();
    check_lists_in_settings();
    check_receiver();
    check_receiver_saving();
    check_last_started_saving();

    const Store store = Store::Settings;
    CHECK(
        differing(
            store, "{}",
            R"({"tuner/gainDb":30,"listen/pinned":"","decode/skipEncrypted":"off","receiver/choice":"{\"kind\":\"\"}"})")
            .empty());
    check_each_field(store, "{}",
                     {{"listen/lastStartedKind", "\"scan\""},
                      {"listen/lastStartedUid", "\"a\""},
                      {"listen/lastStartedCompanions", "[\"a\"]"},
                      {"listen/pinned", "\"[{\\\"kind\\\":\\\"search\\\"}]\""},
                      {"decode/skipEncrypted", "false"},
                      {"decode/persistTgLockouts", "false"},
                      {"decode/hangtimeSec", "1"},
                      {"decode/autoPpm", "true"},
                      {"decode/relaxedCrc", "true"},
                      {"decode/extraArgs", "\"a\""},
                      {"tuner/gainDb", "1"},
                      {"tuner/ppm", "1"},
                      {"tuner/bandwidthKhz", "24"},
                      {"tuner/biasTee", "true"},
                      {"radio/squelch", "\"off\""},
                      {"receiver/choice", "\"{\\\"kind\\\":\\\"usb\\\"}\""},
                      {"rr/username", "\"a\""},
                      {"rr/appKey", "\"0A0A0B0B\""},
                      {"explore/sourceType", "\"usb\""},
                      {"explore/host", "\"a\""},
                      {"explore/port", "1"},
                      {"explore/freqMhz", "\"1\""},
                      {"search/sourceType", "\"airspy\""},
                      {"search/host", "\"a\""},
                      {"search/port", "1"},
                      {"search/ranges", "[1]"},
                      {"recording/recordCalls", "true"},
                      {"recording/recordUnknownOnly", "true"},
                      {"recording/limitMb", "250"},
                      {"recording/analogMaxGapMs", "500"},
                      {"recording/analogPrerollMs", "500"}});
    for (const char* choice : {R"({"kind":"","rtlSerial":"1"})", R"({"kind":"","host":"h"})", R"({"kind":"","port":1})",
                               R"({"kind":"","airspy":{"lna_gain":"1"}})"}) {
        CHECK(differing(store, "{}", "{\"receiver/choice\":" + quoted(choice) + "}") == Keys({u"receiver/choice"}));
    }
    CHECK(differing(store, "{\"listen/pinned\":" + quoted(R"([{"kind":"scan","uid":"a"}])") + "}",
                    "{\"listen/pinned\":" + quoted(R"([{"kind":"scan","uid":"b"}])") + "}")
          == Keys({u"listen/pinned"}));
    CHECK(differing(store, "{}", R"({"receiver/choice":""})") == Keys({u"receiver/choice"}));
    CHECK(differing(store, R"({"search/ranges":[{"name":"a"}]})", R"({"search/ranges":[{"name":"b"}],"new":1})")
          == Keys({u"search/ranges", u"new"}));
    CHECK(dsd_library::fields_clash(store, u"explore/host", u"explore/port"));
    CHECK(dsd_library::fields_clash(store, u"search/host", u"search/port"));
    CHECK(!dsd_library::fields_clash(store, u"explore/host", u"search/host"));
    CHECK(!dsd_library::fields_clash(store, u"search/ranges", u"search/host"));
    CHECK(dsd_library::fields_clash(store, u"receiver/choice", u"tuner/biasTee"));
    CHECK(dsd_library::fields_clash(store, u"tuner/ppm", u"tuner/biasTee"));
    CHECK(!dsd_library::fields_clash(store, u"tuner/gainDb", u"tuner/ppm"));
    // What was last started is one session: a list with the companions of another was never started.
    CHECK(dsd_library::fields_clash(store, u"listen/lastStartedUid", u"listen/lastStartedCompanions"));
    CHECK(dsd_library::fields_clash(store, u"listen/lastStartedKind", u"listen/lastStartedUid"));
    CHECK(!dsd_library::fields_clash(store, u"listen/lastStartedUid", u"listen/pinned"));
    for (const char16_t* key : {u"rr/appKey", u"rr/username", u"decode/extraArgs", u"receiver/choice", u"listen/pinned",
                                u"explore/host", u"search/host"}) {
        CHECK(!dsd_library::field_rule(store, key).may_show);
    }
    CHECK(dsd_library::field_rule(store, u"decode/skipEncrypted").may_show);
    CHECK(dsd_library::field_rule(store, u"explore/port").may_show);
    CHECK(saved(store, R"({"tuner/ppm":1})", R"({"tuner/ppm":2,"new":1})") == R"({"new":1,"tuner/ppm":2})");
}

} // namespace stored_record_checks
