// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What a start of a scan list does beyond the session plan, without Qt. The window's own tests hold the same functions
   to what its starts have always made (UI_QT_SCAN_LIST_ROUNDTRIP, UI_QT_SCAN_START_KNOWN). */

#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "stored_record_checks.h"
#include "test_support.h"
#include "text_rules.h"

namespace {

using dsd_library::ScanFileTargets;
using dsd_session::AnalogScanTarget;
using dsd_session::entry_decryption;
using dsd_session::EntryDecryption;
using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::Text;

std::string g_folder;

std::string
words(const Message& message) {
    return dsd_session::c_text(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

std::string
write(const std::string& name, const std::string& text) {
    const std::string path = g_folder + "/" + name;
    FILE* const file = dsd_fopen_private(path.c_str(), "wb");
    CHECK(file != nullptr && std::fwrite(text.data(), 1, text.size(), file) == text.size());
    CHECK(std::fclose(file) == 0);
    return path;
}

const char kHead[] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n";
const char kMap[] = "ChannelNumber(dec),frequency(Hz)\n1,851012500\n";

void
test_names() {
    CHECK(dsd_session::scan_list_file_stem(u"County", 1) == u"County");
    CHECK(dsd_session::scan_list_file_stem(u" a/b:c$HOME. ", 1) == u"a_b_c_HOME");
    CHECK(dsd_session::scan_list_file_stem(u"con .x", 1) == u"con_ .x");
    CHECK(dsd_session::scan_list_file_stem(u"LPT\u00B2", 1) == u"LPT\u00B2_");
    CHECK(dsd_session::scan_list_file_stem(u"COM10", 1) == u"COM10");
    CHECK(dsd_session::scan_list_file_stem(u"~x", 1) == u"_x"
          && dsd_session::scan_list_file_stem(u" .. ", 7) == u"list 7");
    CHECK(dsd_session::scan_list_id_valid(u"a_B-9") && dsd_session::scan_list_id_valid(Text(63, u'x')));
    CHECK(!dsd_session::scan_list_id_valid(u"") && !dsd_session::scan_list_id_valid(Text(64, u'x')));
    CHECK(!dsd_session::scan_list_id_valid(u"../x") && !dsd_session::scan_list_id_valid(u"x\n"));
}

void
test_paths() {
    using dsd_library::path_seen_from;
    CHECK(path_seen_from("/c/sessions/1", "/c/imports/g.csv") == "../../imports/g.csv");
    CHECK(path_seen_from("/c/./a/../sessions/", "/c//sessions/g.csv") == "g.csv");
    CHECK(path_seen_from("/c/ab", "/c/a/g.csv") == "../a/g.csv");
    CHECK(path_seen_from("/", "/g.csv") == "g.csv" && path_seen_from("/a", "/a") == ".");
#ifdef _WIN32
    CHECK(path_seen_from("C:\\cfg\\Sessions/1", "c:/CFG/imports\\g.csv") == "../../imports/g.csv");
    CHECK(path_seen_from("C:/", "C:/g.csv") == "g.csv"
          && path_seen_from("C:/cfg", "D:/imports/g.csv") == "D:/imports/g.csv");
    /* ".." does not leave a share. */
    CHECK(path_seen_from("//server/one/s", "//SERVER/One/maps/g.csv") == "../maps/g.csv");
    CHECK(path_seen_from("//server/one/s", "//server/two/g.csv") == "//server/two/g.csv");
    CHECK(path_seen_from("//server/one", "\\\\other\\one\\g.csv") == "//other/one/g.csv");
    CHECK(path_seen_from("C:/cfg/s", "\\\\server\\one\\g.csv") == "//server/one/g.csv");
    CHECK(path_seen_from("//server/one/s", "C:/g.csv") == "C:/g.csv" && path_seen_from("/s", "C:/g.csv") == "C:/g.csv");
#else
    CHECK(path_seen_from("/c/a", "/C/a\\b") == "../../C/a\\b" && path_seen_from("/s", "//t/g.csv") == "../t/g.csv");
#endif
}

void
test_a_file_of_targets() {
    const std::string path =
        write("targets.csv", std::string(kHead) + "p,p25-conventional,851000000,,,,,\n"
                                 + "t,tetra-dmo-conventional,433400000,,,,,\na,am-conventional,118100000,,,,,\n"
                                 + "n,nfm-conventional,155500000,,,,,--nfm-bandwidth-hz 12500\n");
    ScanFileTargets targets;
    CHECK(dsd_library::read_scan_file(dsd_session::from_c_text(path), &targets).id == MessageId::None);
    CHECK((targets.hz == std::vector<std::uint32_t>{851000000U, 433400000U, 118100000U, 155500000U}) && targets.tetra);
    CHECK(targets.analog.size() == 2 && targets.analog[0].label == u"Target a" && targets.analog[0].width_hz == 0
          && targets.analog[0].kind == DSD_ANALOG_DEMOD_AM && targets.analog[1].width_hz == 12500);
    CHECK(words(dsd_session::airspy_target_error(u"airspy", targets.hz)).empty());
    targets.hz.push_back(10500000U);
    CHECK(words(dsd_session::airspy_target_error(u"usb", targets.hz)).empty());
    CHECK(words(dsd_session::airspy_target_error(u"airspy", targets.hz))
              .find("A target at 10.500000 MHz is outside the 24 to 1700 MHz an Airspy tunes.")
          == 0);

    const Message broken =
        dsd_library::read_scan_file(dsd_session::from_c_text(write("broken.csv", "no,targets\n")), &targets);
    CHECK(broken.id == MessageId::ReaderSaid && !broken.args.at(0).empty() && targets.hz.empty() && !targets.tetra);
    CHECK(dsd_library::read_scan_file(dsd_session::from_c_text(g_folder + "/none.csv"), &targets).id
          != MessageId::None);
}

void
test_a_width_that_the_rate_cannot_filter() {
    dsd_session::TunerInput tuner;
    tuner.source = u"usb";
    tuner.bandwidth_khz = {true, 8};
    dsd_session::StartPrefs prefs;
    const AnalogScanTarget wide_one = {u"Tower", DSD_ANALOG_DEMOD_FM, 16000};
    const AnalogScanTarget open = {u"Any", DSD_ANALOG_DEMOD_FM, 0};
    const auto warning = [&](const std::vector<AnalogScanTarget>& targets, bool tetra = false) {
        return words(dsd_session::analog_rate_warning(tuner, tetra, prefs, targets));
    };
    CHECK(warning({open}).empty());
    const std::string one = warning({open, wide_one});
    CHECK(one.find("Skipped at every visit at this bandwidth: Tower: ") == 0 && one.back() == '.');
    const std::string more = warning({wide_one, wide_one, wide_one});
    CHECK(more.substr(more.size() - 14) == " (and 2 more)." && more.find("Tower: ") != std::string::npos);
    prefs.extra_args = u"--nfm-bandwidth-hz 16000";
    CHECK(warning({open}).find("bandwidth: Any: ") != std::string::npos);
    tuner.bandwidth_khz = {true, -1};
    CHECK(warning({open, wide_one}).empty() && warning({wide_one}, true).empty());
}

/* The copy is called after the list and names the same files from where it is. */
void
test_a_copy() {
    CHECK(dsd_mkdir((g_folder + "/imports").c_str(), 0700) == 0
          && dsd_mkdir((g_folder + "/session").c_str(), 0700) == 0);
    (void)write("imports/map.csv", kMap);
    const std::string source = write("imports/t.csv", std::string(kHead) + "p,p25-trunk,851000000,map.csv,,,,\n");
    const std::string copy = g_folder + "/session/County.csv";
    CHECK(dsd_library::copy_scan_file(dsd_session::from_c_text(source), dsd_session::from_c_text(copy)).empty());
    FILE* const file = dsd_fopen_existing_regular_file(copy.c_str(), "rb");
    CHECK(file != nullptr);
    std::string text(4096, '\0');
    text.resize(std::fread(&text[0], 1, text.size(), file));
    CHECK(std::fclose(file) == 0 && text.find("../imports/map.csv") != std::string::npos);

    CHECK(dsd_remove_file((g_folder + "/imports/map.csv").c_str()) == 0);
    CHECK(!dsd_library::copy_scan_file(dsd_session::from_c_text(source), dsd_session::from_c_text(copy)).empty());
    CHECK(!dsd_library::copy_scan_file(dsd_session::from_c_text(g_folder + "/none.csv"), dsd_session::from_c_text(copy))
               .empty());
}

const char* const kElsewhere = "a file that it names is another one seen from there";

void
make_folders(const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        std::string path = g_folder;
        path.append("/").append(name);
        CHECK(dsd_mkdir(path.c_str(), 0700) == 0);
    }
}

std::string
copied(const std::string& source, const std::string& copy) {
    return dsd_library::copy_scan_file(dsd_session::from_c_text(source), dsd_session::from_c_text(copy));
}

/* A copy whose text leads to another file is no copy, though that file is a good one too: here the folder of the copy
   is reached through a link. */
void
test_a_copy_through_a_link() {
#ifndef _WIN32
    make_folders({"data", "data/imports", "disk", "disk/imports", "disk/runs", "disk/runs/u"});
    (void)write("data/imports/map.csv", kMap);
    (void)write("disk/imports/map.csv", kMap);
    const std::string source = write("data/imports/t.csv", std::string(kHead) + "p,p25-trunk,851000000,map.csv,,,,\n");
    const std::string copy = g_folder + "/data/runs/u/County.csv";
    CHECK(symlink((g_folder + "/disk/runs").c_str(), (g_folder + "/data/runs").c_str()) == 0);
    CHECK(copied(source, copy) == kElsewhere);
    /* The same file by another name. */
    CHECK(dsd_remove_file((g_folder + "/disk/imports/map.csv").c_str()) == 0
          && link((g_folder + "/data/imports/map.csv").c_str(), (g_folder + "/disk/imports/map.csv").c_str()) == 0);
    CHECK(copied(source, copy).empty());
    CHECK(dsd_remove_file((g_folder + "/data/runs").c_str()) == 0);
#endif
}

/* The same for a list that is named from the current folder on. That one is set by a name in ASCII: chdir() takes no
   UTF-8 on Windows. */
void
test_a_copy_of_a_relative_list() {
    const std::string usual = g_folder;
    char folder[1024];
    char before[4096];
    CHECK(dsd_test_mkdtemp(folder, sizeof folder, "dsdneo_scan_start") != nullptr);
    g_folder = folder;
    make_folders({"maps", "here", "here/maps", "here/out"});
    (void)write("maps/map.csv", kMap);
    (void)write("here/maps/map.csv", kMap);
    (void)write("here/maps/t.csv", std::string(kHead) + "p,p25-trunk,851000000,map.csv,,,,\n");
    CHECK(dsd_test_getcwd(before, sizeof before) != nullptr && dsd_test_chdir((g_folder + "/here").c_str()) == 0);
    CHECK(copied("maps/t.csv", "out/County.csv").empty());
    CHECK(copied("maps/t.csv", "../here/out/County.csv") == kElsewhere);
    CHECK(!copied("maps/t.csv", g_folder + "/here/out/County.csv").empty());
    CHECK(dsd_test_chdir(before) == 0 && dsd_remove_tree(folder) == 0);
    g_folder = usual;
}

void
test_files_that_a_list_names() {
    const Text there = dsd_session::from_c_text(write("there.csv", "id,mode,name\n1,A,One\n"));
    const Text gone = dsd_session::from_c_text(g_folder + "/gone.csv");
    CHECK(dsd_library::scan_side_files_error({}).id == MessageId::None);
    CHECK(dsd_library::scan_side_files_error({there}).id == MessageId::None);
    CHECK(dsd_library::scan_side_files_error({there, gone}).id == MessageId::ScanSideFile);
    CHECK(dsd_library::scan_side_files_error({dsd_session::from_c_text(g_folder)}).id == MessageId::ScanSideFile);
    CHECK(dsd_library::scan_fallback_error({}, {}).id == MessageId::None);
    CHECK(dsd_library::scan_fallback_error(there, {}).id == MessageId::None);
    CHECK(dsd_library::scan_fallback_error(there, gone).id == MessageId::ScanFallbackFiles);
    CHECK(dsd_library::scan_fallback_error(gone, {}).id == MessageId::ScanFallbackFiles);
}

void
test_what_an_entry_decrypts_with() {
    const auto of = [](const char16_t* mode, const char16_t* protocol) {
        return entry_decryption(mode, dsd_session::scan_protocol_by_id(protocol));
    };
    CHECK(of(u"inherit", u"p25") == EntryDecryption::AsSaved && of(u"profile", u"dmr") == EntryDecryption::OwnProfile);
    CHECK(of(u"none", u"nxdn") == EntryDecryption::NoKeys && of(u"", u"p25") == EntryDecryption::Unknown);
    /* M17 has the session's keys alone, and a saved system with some is asked, so that it can be refused. */
    CHECK(of(u"profile", u"m17") == EntryDecryption::AsSaved && of(u"what", u"m17") == EntryDecryption::AsSaved);
    CHECK(of(u"inherit", u"nfm") == EntryDecryption::Nothing && of(u"profile", u"nfm") == EntryDecryption::Nothing);
    CHECK(entry_decryption(u"profile", nullptr) == EntryDecryption::OwnProfile);
}

} // namespace

int
main() {
    char folder[1024];
    CHECK(dsd_test_mkdtemp(folder, sizeof folder, "dsdneo_sc\xC3\xA4n_start") != nullptr);
    g_folder = folder;
    test_names();
    test_paths();
    test_a_file_of_targets();
    test_a_width_that_the_rate_cannot_filter();
    test_a_copy();
    test_a_copy_through_a_link();
    test_a_copy_of_a_relative_list();
    test_files_that_a_list_names();
    test_what_an_entry_decrypts_with();
    CHECK(dsd_remove_tree(folder) == 0);
    return 0;
}
