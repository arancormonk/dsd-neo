// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* An import of the terminal becomes a saved system: once, on the receiver of this session or of config.ini. */

#include <cerrno>
#include <cstdlib>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_pairs.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <memory>
#include <string>
#include <vector>

#include "dsd-neo/app_control/library.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "start_plan.h"
#include "stored_record_checks.h"
#include "test_env.h"

namespace library_checks {

namespace {

/* The half @p kind of the import @p stem, as the wizard puts it in place. */
std::string
put_half(const std::string& stem, const std::string& kind, const std::string& recipe) {
    const std::string path = import_file(stem + " " + kind + ".csv");
    put_text(path, kind == "chan" ? "ch,freq\n1,851012500\n" : "DEC,Mode,Name\n1,D,A\n");
    put_text(path + ".rr",
             "kind = " + kind
                 + "\nsid = 7\nsite_ids = 41\npartial_enc_as_de = 1\nsystem_name = County\nsite_label = Site A\n"
                 + recipe);
    return path;
}

const char kRecipe[] = "protocol = p25\ntune_hz = 851012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 0\n";

/* What was put in at @p path: the marks that the change gives for it. */
dsd_app_import_seen
seen_at(const char* path) {
    dsd_app_import_entry entry = {};
    (void)dsd_app_import_read(path, &entry);
    return entry.seen;
}

dsd_app_library_pair_result
pair(const std::string& stem, const std::string& recipe = kRecipe) {
    dsd_app_library_pair_result out = {};
    DSD_SNPRINTF(out.group_path, sizeof out.group_path, "%s", put_half(stem, "group", recipe).c_str());
    DSD_SNPRINTF(out.chan_path, sizeof out.chan_path, "%s", put_half(stem, "chan", recipe).c_str());
    out.group_seen = seen_at(out.group_path);
    out.chan_seen = seen_at(out.chan_path);
    return out;
}

/* The record of an import of the system @p sid at its site @p site_ids. */
dsd_import_record
record_of(const char* kind, int sid, const char* site_ids, const char* label, int tune_hz) {
    dsd_import_record out = {};
    DSD_SNPRINTF(out.rr.kind, sizeof out.rr.kind, "%s", kind);
    DSD_SNPRINTF(out.rr.system_name, sizeof out.rr.system_name, "%s", "County");
    DSD_SNPRINTF(out.rr.site_label, sizeof out.rr.site_label, "%s", label);
    out.rr.sid = sid;
    out.rr.recipe = {1, DSD_RR_PROTO_TETRA, tune_hz, 1, 0, 0, 0};
    CHECK(dsd_import_record_set_sites(&out, site_ids) == 0);
    return out;
}

const char kChanged[] = "Not in your systems: its files changed meanwhile.";

std::string
saved_as(const dsd_app_library_pair_result& installed,
         const dsd_import_record& record = record_of("group", 7, "41", "Site A", 851012500),
         const dsdneoUserConfig* session = nullptr, int bias_tee = 0) {
    char text[256];
    const int changed = dsd_app_library_pair_save_system(&installed, &record, session, bias_tee, text, sizeof text);
    CHECK((changed == 1) == (std::string(text) == kChanged) && (changed == 0 || changed == 1));
    return text;
}

/* What a session that was started with @p input, as [input] of a config has it, would save as its config. */
std::unique_ptr<dsdneoUserConfig>
session_on(const std::string& input) {
    std::unique_ptr<dsdneoUserConfig> session(new dsdneoUserConfig());
    const std::string file = at("session.ini");
    put_text(file, "[input]\n" + input);
    dsd_user_config_init(session.get());
    CHECK(dsd_user_config_load(file.c_str(), session.get()) == 0 && dsd_remove_file(file.c_str()) == 0);
    return session;
}

/* The same of a running session, on a host whose name is longer than a config can have it. */
std::unique_ptr<dsdneoUserConfig>
session_with_long_host() {
    auto* const opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    auto* const state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    CHECK(opts != nullptr && state != nullptr);
    initOpts(opts);
    initState(state);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "rtltcp:%s:1234", std::string(200, 'h').c_str());
    std::unique_ptr<dsdneoUserConfig> session(new dsdneoUserConfig());
    dsd_snapshot_opts_to_user_config_as_run(opts, state, session.get());
    CHECK(session->input_source == DSDCFG_INPUT_RTLTCP && session->rtltcp_host[0] == '\0');
    freeState(state);
    std::free(state);
    freeOpts(opts);
    std::free(opts);
    return session;
}

/* The arguments that the one saved system starts with, a space after each. */
std::string
arguments() {
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok && library.rows(Store::Systems).size() == 1);
    dsd_library::StartPlan plan;
    std::vector<dsd_session::Text> args;
    CHECK(dsd_library::plan_start(library, library.rows(Store::Systems).front(), &plan).id
          == dsd_session::MessageId::None);
    CHECK(dsd_library::plan_arguments(plan, &args).id == dsd_session::MessageId::None);
    std::string out;
    for (const dsd_session::Text& arg : args) {
        out += narrow(arg) + " ";
    }
    return out;
}

/* The saved systems, each with its receiver. */
std::string
systems() {
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    std::string out;
    for (const Row& row : library.rows(Store::Systems)) {
        const dsd_library::StoredSystem system = dsd_library::read_system(row.fields);
        out += narrow(system.source) + "," + narrow(system.host) + "," + std::to_string(system.gain_db) + ","
               + narrow(system.freq_mhz) + (system.channel_csv.empty() ? "" : ",map")
               + (system.group_csv.empty() ? ";" : ",list;");
    }
    return out;
}

void
end_library_without_config() {
    CHECK(dsd_rmdir(at("dsd-neo").c_str()) == 0);
}

/* Nothing of config.ini is left for who cleans up. */
void
end_library() {
    CHECK(dsd_remove_file(dsd_user_config_default_path()) == 0);
    CHECK(dsd_rmdir(at("dsd-neo").c_str()) == 0);
}

void
start_library() {
    CHECK(dsd_test_isolate_env(library_folder_config()) == 0); /* config.ini is looked for in there */
    CHECK(dsd_mkdir(at("dsd-neo").c_str(), 0700) == 0);
    make_library();
    dsd_app_library_request request = {};
    const std::string config = library_folder_config();
    request.config_dir = config.c_str();
    request.program = "terminal program";
    request.may_make = [](void* /*user*/, dsd_app_lists_obstacle* /*obstacle*/) {};
    CHECK(dsd_app_library_start(&request).lists == DSD_APP_LISTS_LIBRARY);
}

} // namespace

int
import_saved() {
    const std::string name = "Saved as \"County \xE2\x80\x94 Site A\".";
    const dsd_app_library_pair_result early = pair("Early");
    CHECK(saved_as(early).empty()); /* without a library nothing is saved, and nothing is said */
    start_library();
    const dsd_app_library_pair_result first = pair("A");
    CHECK(saved_as(first) == name && systems() == "usb,,-1,851.0125,map,list;");
    /* An import that went over it, and one half of it that is in a system: that one has the new files. */
    CHECK(saved_as(pair("A")).empty());
    dsd_app_library_pair_result half = pair("B");
    half.chan_path[0] = '\0';
    CHECK(saved_as(half) == name);
    CHECK(saved_as(pair("B")).empty());
    CHECK(systems() == "usb,,-1,851.0125,map,list;usb,,-1,851.0125,list;");
    dsd_app_library_pair_result nothing = pair("C");
    nothing.outcome = DSD_APP_LIBRARY_PAIR_NOT_NOW;
    CHECK(saved_as(nothing).empty());

    /* Why not. */
    CHECK(saved_as(pair("D", "")) == "Not in your systems: RadioReference does not say how to receive it.");
    CHECK(saved_as(pair("$SITE"))
          == "Not in your systems: this folder's name cannot be kept."); /* which a start expands */
    put_text(dsd_user_config_default_path(), "[input]\nsource = \"rtl\"\nrtl_device = 2\n");
    CHECK(saved_as(pair("E")) == "Not in your systems: config.ini names the receiver by its number.");
    const dsd_app_library_pair_result other = pair("F");
    put_text(store_file(Store::Systems), "{");
    CHECK(saved_as(other) == "Not in your systems: your lists cannot be read whole now.");
    CHECK(text_at(store_file(Store::Systems)) == "{");
    /* Nor when it is gone, or was: the system can be one of those that were lost. */
    CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
    CHECK(saved_as(other) == "Not in your systems: your lists cannot be read whole now.");
    CHECK(!is_there(store_file(Store::Systems)));
    put_text(store_file(Store::Systems), "[]");
    put_text(loss_note_file(), R"({"id":"1","lost":[{"id":"2","store":"systems","why":"gone"}]})");
    CHECK(saved_as(other) == "Not in your systems: your lists cannot be read whole now.");
    CHECK(text_at(store_file(Store::Systems)) == "[]" && dsd_remove_file(loss_note_file().c_str()) == 0);
    put_text(dsd_user_config_default_path(),
             "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"192.0.2.9\"\nrtl_gain = 12\n");
    CHECK(saved_as(other) == name && systems() == "rtltcp,192.0.2.9,12,851.0125,map,list;");
    end_library();
    return 0;
}

/* A session that was started with an input has its import on that, whatever config.ini names. */
int
import_saved_on_input() {
    start_library();
    put_text(dsd_user_config_default_path(),
             "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"192.0.2.9\"\nrtl_gain = 12\n");
    const std::string name = "Saved as \"County \xE2\x80\x94 Site A\".";
    const dsd_import_record record = record_of("group", 7, "41", "Site A", 851012500);
    const auto saved_with = [&](const char* stem, const std::string& input) {
        put_stores("", "", "");
        return saved_as(pair(stem), record, session_on(input).get());
    };
    CHECK(saved_with("A", "source = \"rtltcp\"\nrtltcp_host = \"192.0.2.20\"\nrtl_gain = 30\n") == name);
    CHECK(systems() == "rtltcp,192.0.2.20,30,851.0125,map,list;");
    CHECK(saved_with("B", "source = \"rtl\"\nrtl_device = 0\nrtl_gain = 22\n") == name);
    CHECK(systems() == "usb,,22,851.0125,map,list;");
    CHECK(saved_with("C", "source = \"rtl\"\nrtl_device = 1\n")
          == "Not in your systems: this session names its receiver by the number.");
    CHECK(saved_with("D", "source = \"soapy\"\nsoapy_args = \"driver=none\"\n")
          == "Not in your systems: a SoapySDR receiver cannot be kept there.");
    put_stores("", "", "");
    CHECK(saved_as(pair("F"), record, session_with_long_host().get())
          == "Not in your systems: the host name of this receiver is too long to keep.");
    CHECK(systems().empty());
    /* One that runs on no radio says nothing of one. */
    CHECK(saved_with("E", "source = \"tcp\"\ntcp_host = \"192.0.2.30\"\ntcp_port = 7355\n") == name);
    CHECK(systems() == "rtltcp,192.0.2.9,12,851.0125,map,list;");
    end_library();
    return 0;
}

/* The power for the antenna is saved as the session has it, on or off, and not as it is set for all systems. */
int
import_saved_antenna_power() {
    start_library();
    const dsd_import_record record = record_of("group", 7, "41", "Site A", 851012500);
    const std::string inputs[] = {"source = \"rtl\"\nrtl_serial = \"00000002\"\n",
                                  "source = \"rtltcp\"\nrtltcp_host = \"192.0.2.20\"\n"};
    for (const char* const for_all : {R"({"tuner/biasTee":true})", R"({"tuner/biasTee":false})", "{}"}) {
        put_text(store_file(Store::Settings), for_all);
        for (const std::string& input : inputs) {
            for (const int is_on : {0, 1}) {
                put_stores("", "", "");
                CHECK(saved_as(pair("A"), record, session_on(input).get(), is_on).find("Saved as") == 0);
                CHECK((arguments().find(":bias ") != std::string::npos) == (is_on == 1));
            }
        }
        for (const bool is_on : {false, true}) {
            put_stores("", "", "");
            const std::string input =
                std::string("source = \"airspy\"\nairspy_bias_tee = ") + (is_on ? "true\n" : "false\n");
            /* What is said of an RTL-SDR is none of its business. */
            CHECK(saved_as(pair("A"), record, session_on(input).get(), is_on ? 0 : 1).find("Saved as") == 0);
            const std::string args = arguments();
            CHECK(args.find(":bias ") == std::string::npos);
            CHECK(args.find(is_on ? "--airspy-bias-tee 1 " : "--airspy-bias-tee 0 ") != std::string::npos);
        }
    }
    /* Without a receiver of the session nothing says that it is on. */
    put_stores("", "", "");
    CHECK(saved_as(pair("A"), record, nullptr, 1).find("Saved as") == 0);
    CHECK(arguments().find("bias") == std::string::npos);
    end_library_without_config();
    return 0;
}

/* An option for all systems that chooses the receiver would have another one get what is saved for this one. */
int
import_saved_receiver_options() {
    start_library();
    const dsd_import_record record = record_of("group", 7, "41", "Site A", 851012500);
    const std::string airspy = "source = \"airspy\"\nairspy_serial = \"1111111111111111\"\nairspy_bias_tee = true\n";
    const std::string rtl = "source = \"rtl\"\nrtl_serial = \"00000002\"\n";
    const std::string refused = "Not in your systems: the extra options for all systems choose the receiver.";
    const auto saved_with = [&](const std::string& input, const char* options) {
        put_stores("", "", "");
        put_text(store_file(Store::Settings), std::string(R"({"decode/extraArgs":")") + options + "\"}");
        return saved_as(pair("A"), record, session_on(input).get());
    };
    CHECK(saved_with(airspy, "--airspy-serial 2222222222222222") == refused && systems().empty());
    CHECK(saved_with(rtl, "-i rtl:1") == refused && systems().empty());
    /* Nor on the receiver that config.ini names. */
    put_text(dsd_user_config_default_path(), "[input]\n" + airspy);
    CHECK(
        saved_with("source = \"tcp\"\ntcp_host = \"192.0.2.30\"\ntcp_port = 7355\n", "--airspy-serial=2222222222222222")
        == refused);
    CHECK(systems().empty());
    CHECK(saved_with(rtl, "--airspy-serial 2222222222222222").find("Saved as") == 0);
    CHECK(saved_with(airspy, "-v 1").find("Saved as") == 0);
    CHECK(arguments().find("--airspy-serial 1111111111111111 ") != std::string::npos);
    /* While they cannot be read nobody knows: broken, or with more in them than is read. */
    for (const std::string& unread :
         {std::string("{"), "{\"a\":" + std::string(40, '[') + std::string(40, ']') + "}"}) {
        put_stores("", "", "");
        put_text(store_file(Store::Settings), unread);
        CHECK(saved_as(pair("A"), record, session_on(airspy).get())
              == "Not in your systems: your lists cannot be read whole now.");
        CHECK(systems().empty());
    }
    end_library();
    return 0;
}

/* A file that is another one by now is not saved as what was chosen, however it got there. */
int
import_saved_as_installed() {
    start_library();
    for (const bool is_record : {false, true}) {
        const dsd_app_library_pair_result installed = pair("A");
        const std::string other = installed.chan_path + std::string(is_record ? ".rr" : "");
        const std::string text = text_at(other);
        put_text(other, is_record ? "kind = hologram\n" : text + "\n"); /* nor is it said what is wrong with that one */
        CHECK(saved_as(installed) == kChanged && systems().empty());
        /* Right before it goes in. */
        const dsd_app_library_pair_result again = pair("A");
        std::string said = "(none)";
        (void)change_while(
            [&]() {
                said = saved_as(again);
                return Saved();
            },
            [&]() { put_text(other, text + "\n\n"); });
        CHECK(said == kChanged && systems().empty());
    }
    /* Nobody knows whether it went in: that is all that is said. */
    put_stores(system_with(R"("name":"Old","sourceType":"usb","freqMhz":"450.5")"), "", "");
    bool renaming = false;
    std::string said;
    {
        const dsd_app_library_pair_result installed = pair("B");
        const Steps steps([&renaming](FileStep step, int /*number*/) {
            renaming = renaming || step == FileStep::Replace;
            errno = EIO;
            return renaming ? StepFate::Fail : StepFate::Go;
        });
        said = saved_as(installed);
    }
    CHECK(said == "It may be saved. Look under Systems first." && said.size() <= 58);
    end_library_without_config();
    return 0;
}

/* An import with one file is known again by its bytes, and one without any by its system. */
int
import_saved_alone() {
    make_library();
    share();
    const dsd_import_record group = record_of("group", 7, "41", "Site A", 420012500);
    const dsd_import_record chan = record_of("chan", 7, "41", "Site A", 420012500);
    const auto install = [&group, &chan](const std::string& text) {
        dsd_app_library_pair wanted = {};
        wanted.stem = "County - Site A";
        wanted.may_replace = 1;
        wanted.protocol = DSD_RR_PROTO_TETRA;
        wanted.group = {text.c_str(), text.size(), &group};
        wanted.chan = {nullptr, 0, &chan};
        dsd_app_library_pair_result out;
        dsd_app_library_pair_install(&wanted, &out);
        CHECK(out.outcome == DSD_APP_LIBRARY_PAIR_DONE && out.chan_path[0] == '\0');
        return out;
    };
    /* A program on its old lists has two files then, as ever. */
    const dsd_app_library_pair_result before = install("DEC,Mode,Name\n3,D,C\n");
    CHECK(std::string(install("DEC,Mode,Name\n3,D,C\n").group_path) != before.group_path);
    start_library();
    const std::string name = "Saved as \"County \xE2\x80\x94 Site A\".";
    const dsd_app_library_pair_result first = install("DEC,Mode,Name\n1,D,A\n");
    CHECK(saved_as(first, group) == name && systems() == "usb,,-1,420.0125,list;");
    const dsd_app_library_pair_result again = install("DEC,Mode,Name\n1,D,A\n");
    CHECK(std::string(again.group_path) == first.group_path && saved_as(again, group).empty());
    CHECK(systems() == "usb,,-1,420.0125,list;");
    const dsd_app_library_pair_result other = install("DEC,Mode,Name\n2,D,B\n");
    CHECK(std::string(other.group_path) != first.group_path && saved_as(other, group) == name);

    const dsd_app_library_pair_result nothing = {};
    const dsd_import_record bare = record_of("group", 8, "42", "Site B", 421000000);
    CHECK(saved_as(nothing, bare) == "Saved as \"County \xE2\x80\x94 Site B\".");
    const std::string three = "usb,,-1,420.0125,list;usb,,-1,420.0125,list;usb,,-1,421;";
    CHECK(systems() == three && saved_as(nothing, bare).empty() && systems() == three);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    CHECK(library.rows(Store::Systems).back().fields.count(u"groupCsvPath") == 0);
    CHECK(saved_as(nothing, record_of("group", 8, "43", "Site C", 422000000)).find("Saved as") == 0);
    end_library_without_config();
    return 0;
}

/* The receiver is that of the saved system which this session was started from, as long as it runs. */
int
import_saved_in_session() {
    start_library();
    put_text(dsd_user_config_default_path(), "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"192.0.2.9\"\n");
    put_stores(system_with(R"("name":"Now","sourceType":"rtltcp","host":"192.0.2.1","port":1234,"gainDb":31,)"
                           R"("freqMhz":"450.5","decodeFlag":"-fs","extraArgs":"-v 1",)"
                           R"("radioSettings":{"squelch":"-55","decodeFlag":"-fs"})"),
               "", "");
    auto* const opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    auto* const state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    CHECK(opts != nullptr && state != nullptr);
    initOpts(opts);
    initState(state);
    {
        dsd_library::LibrarySession session;
        int rc = 0;
        int exit_rc = 0;
        CHECK(session.prepare(dsd_library::ChosenSystem{kMark, wide(kSystem)}, {{"--frontend", "none"}, ""}).id
              == dsd_session::MessageId::None);
        CHECK(session.bootstrap(opts, state, &rc, &exit_rc).id == dsd_session::MessageId::None
              && rc == DSD_BOOTSTRAP_CONTINUE);
        CHECK(dsd_library::running_receiver().empty());
        session.opened();
        CHECK(!dsd_library::running_receiver().empty());
        CHECK(saved_as(pair("A")).find("Saved as") == 0);
        CHECK(systems() == "rtltcp,192.0.2.1,31,450.5;rtltcp,192.0.2.1,31,851.0125,map,list;");
        /* Its squelch goes along, and nothing else of what was set while listening. */
        Library library(kPatientMs);
        CHECK(library.load() == Status::Ok);
        const dsd_library::Json& radio = library.rows(Store::Systems).back().fields.at(u"radioSettings");
        CHECK(std::string(radio.begin(), radio.end()) == R"({"squelch":"-55"})");
        /* As it was when the session began, whatever became of the record since. */
        put_stores(
            system_with(R"("name":"Now","sourceType":"rtltcp","host":"192.0.2.3","port":1234,"freqMhz":"450.5")"), "",
            "");
        CHECK(saved_as(pair("C")).find("Saved as") == 0);
        CHECK(systems() == "rtltcp,192.0.2.3,-1,450.5;rtltcp,192.0.2.1,31,851.0125,map,list;");
        put_stores("", "", "");
        CHECK(saved_as(pair("D")).find("Saved as") == 0 && systems() == "rtltcp,192.0.2.1,31,851.0125,map,list;");
        session.end();
    }
    CHECK(dsd_library::running_receiver().empty());
    CHECK(saved_as(pair("B")).find("Saved as") == 0);
    CHECK(systems().find("rtltcp,192.0.2.9,-1,851.0125,map,list;") != std::string::npos);
    end_library();
    freeState(state);
    std::free(state);
    freeOpts(opts);
    std::free(opts);
    return 0;
}

} // namespace library_checks
