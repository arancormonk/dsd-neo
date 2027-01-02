// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the setup's questions came to, as a saved system: kept only where a start of it gives the same options. */

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/setup_system.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dsd-neo/app_control/session_input.h"
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_checks.h"
#include "library_folder.h"
#include "stored_record_checks.h"
#include "test_env.h"
#include "test_support.h"
#include "text_rules.h"

namespace library_checks {

using dsd_library::SetupSystem;

namespace {

/* The library that the answers are for, with @p settings for all systems. */
Library&
library_with(const std::string& settings) {
    static std::unique_ptr<Library> library;
    if (library == nullptr) {
        CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
        make_library();
        put_stores("", "", "");
        share();
        library.reset(new Library(kPatientMs));
    }
    put_text(store_file(Store::Settings), settings);
    CHECK(library->load() == Status::Ok && dsd_library::takes_systems(*library));
    return *library;
}

/* Options and state as the setup leaves them. */
class Setup {
  public:
    Setup(const std::string& input, dsdneoUserDecodeMode mode)
        : m_opts(static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)))),
          m_state(static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)))) {
        CHECK(m_opts != nullptr && m_state != nullptr);
        initOpts(m_opts);
        initState(m_state);
        char program[] = "dsd-neo"; /* the setup comes after the command line was read */
        char* argv[] = {program, nullptr};
        int count = 0;
        int exit_rc = 0;
        CHECK(dsd_parse_args(1, argv, m_opts, m_state, &count, &exit_rc) == DSD_PARSE_CONTINUE);
        DSD_SNPRINTF(m_opts->audio_in_dev, sizeof m_opts->audio_in_dev, "%s", input.c_str());
        CHECK(dsd_apply_decode_mode_preset(mode, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, m_opts, m_state) == 0);
        (void)dsd_decode_mode_set_start_symbol_timing(mode, m_opts, m_state);
        dsd_neo_config_init();
        dsd_apply_environment_to_start(dsd_neo_get_config(), m_opts, m_state);
    }

    ~Setup() {
        freeState(m_state);
        std::free(m_state);
        std::free(m_opts);
    }

    Setup(const Setup&) = delete;
    Setup& operator=(const Setup&) = delete;

    dsd_opts&
    opts() {
        return *m_opts;
    }

    dsd_state&
    state() {
        return *m_state;
    }

    SetupSystem
    system(const std::string& settings = "{}") const {
        return dsd_library::system_of_setup(library_with(settings), *m_opts, *m_state);
    }

  private:
    dsd_opts* m_opts;
    dsd_state* m_state;
};

const char* const kRadio = "rtl:0:450500000:22:0:48:0:1";
const char* const kWideRadio = "rtl:0:450500000:22:0:72:0:1";

std::string
text_in(const SetupSystem& system, const char16_t* key) {
    const auto field = system.row.fields.find(key);
    return field == system.row.fields.end() ? "(none)" : std::string(field->second.begin(), field->second.end());
}

/* What of @p change is no part of a saved system. */
std::string
obstacle_of(const std::function<void(dsd_opts*)>& change, const char* input = kRadio,
            dsdneoUserDecodeMode mode = DSDCFG_MODE_DMR) {
    Setup setup(input, mode);
    change(&setup.opts());
    return setup.system().obstacle;
}

std::string
obstacle_of_input(const char* input) {
    return obstacle_of([](dsd_opts* /*opts*/) {}, input);
}

/* A mode sets some of the decoder's state too. */
std::string
obstacle_of_state(const std::function<void(dsd_state*)>& change) {
    Setup setup(kRadio, DSDCFG_MODE_EDACS_PV);
    change(&setup.state());
    return setup.system().obstacle;
}

int g_logged;

} // namespace

/* Every mode of the setup but one, on each input that takes it. */
int
setup_kept() {
    static const dsdneoUserDecodeMode kModes[] = {
        DSDCFG_MODE_AUTO,   DSDCFG_MODE_P25P1,    DSDCFG_MODE_P25P2,  DSDCFG_MODE_DMR,
        DSDCFG_MODE_NXDN48, DSDCFG_MODE_YSF,      DSDCFG_MODE_NXDN96, DSDCFG_MODE_X2TDMA,
        DSDCFG_MODE_DPMR,   DSDCFG_MODE_EDACS_PV, DSDCFG_MODE_DSTAR,  DSDCFG_MODE_M17,
        DSDCFG_MODE_TDMA,   DSDCFG_MODE_AM,       DSDCFG_MODE_ANALOG, DSDCFG_MODE_TETRA};
    for (const dsdneoUserDecodeMode mode : kModes) {
        for (const char* const input : {mode == DSDCFG_MODE_TETRA ? kWideRadio : kRadio,
                                        "rtltcp:192.0.2.1:1234:851.0125M:0:-3:72:0:2", "udp:0.0.0.0:7355"}) {
            if ((mode == DSDCFG_MODE_AM || mode == DSDCFG_MODE_TETRA) && input[0] == 'u') {
                continue; /* AM and TETRA take a radio alone */
            }
            const SetupSystem system = Setup(input, mode).system();
            if (system.obstacle != (mode == DSDCFG_MODE_X2TDMA ? "X2-TDMA" : "")) {
                DSD_FPRINTF(stderr, "%s on %s: %s\n", dsd_decode_mode_display_name(mode), input,
                            system.obstacle.c_str());
                return 1;
            }
        }
    }

    return 0;
}

/* What the record has, and its name. */
int
setup_record() {
    SetupSystem system = Setup("rtl:serial=0042:450.5M:22:-1:24:0:1", DSDCFG_MODE_DMR).system();
    CHECK(narrow(system.name) == "DMR 450.5 MHz" && system.files.empty());
    CHECK(text_in(system, u"sourceType") == "\"usb\"" && text_in(system, u"rtlSerial") == "\"0042\"");
    CHECK(text_in(system, u"freqMhz") == "\"450.5\"" && text_in(system, u"decodeFlag") == "\"-fs\"");
    CHECK(text_in(system, u"gainDb") == "22" && text_in(system, u"bandwidthKhz") == "24");
    system = Setup("rtltcp:192.0.2.1:1234:851012500:0:0:48:0:1", DSDCFG_MODE_ANALOG).system();
    CHECK(text_in(system, u"host") == "\"192.0.2.1\"" && text_in(system, u"port") == "1234");
    CHECK(text_in(system, u"freqMhz") == "\"851.0125\"" && text_in(system, u"radioSettings") == R"({"squelch":"off"})");
    system = Setup("tcp:192.0.2.1:7355", DSDCFG_MODE_P25P1).system();
    CHECK(system.obstacle.empty() && narrow(system.name) == "P25 Phase 1 192.0.2.1:7355");

    /* Following calls, with its lists, which are found from another folder too. */
    Setup trunked(kRadio, DSDCFG_MODE_P25P1);
    const std::string map = at("map.csv");
    put_text(map, "ChannelNumber(dec),frequency(Hz)\n1,451000000\n");
    trunked.opts().trunk_enable = 1;
    DSD_SNPRINTF(trunked.opts().chan_in_file, sizeof trunked.opts().chan_in_file, "%s", map.c_str());
    system = trunked.system();
    CHECK(system.obstacle.empty() && system.files.size() == 1 && text_in(system, u"trunking") == "true");
    CHECK(text_in(system, u"chanCsvPath").find("map.csv") != std::string::npos);
    return 0;
}

int
setup_not_kept() {
    CHECK(obstacle_of_state([](dsd_state* /*state*/) {}).empty());
    CHECK(obstacle_of_state([](dsd_state* state) { state->ea_mode ^= 1; }) == "this mode");
    CHECK(obstacle_of_state([](dsd_state* state) { state->rf_mod ^= 1; }) == "this mode");
    /* The start is read by the decoder's own parser, which tells what it reads: not a second time. */
    dsd_neo_log_set_tap([](dsd_neo_log_level_t /*level*/, const char* /*text*/, void* /*ctx*/) { ++g_logged; },
                        nullptr);
    Setup told(kRadio, DSDCFG_MODE_DMR);
    g_logged = 0;
    CHECK(told.system().obstacle.empty() && g_logged == 0);
    LOG_INFO("NOTICE: The log goes on.\n");
    CHECK(g_logged == 1);
    CHECK(obstacle_of_input("pulse") == "the sound card");
    CHECK(obstacle_of_input("-") == "this input" && obstacle_of_input("m17udp:127.0.0.1:17000") == "this input");
    CHECK(obstacle_of_input("udp:127.0.0.1:7355") == "UDP on one address alone");
    CHECK(obstacle_of_input("rtltcp:192.0.2.1:1234") == "rtl_tcp without a frequency");
    CHECK(obstacle_of_input("rtl:1:450500000:22:0:48:0:1") == "a receiver by its number");
    CHECK(obstacle_of_input("rtl:0:450500000:50:0:48:0:1") == "a gain above 49");
    CHECK(obstacle_of_input("rtl:0:450500000:22:0:48:-50:1") == "a squelch level");
    CHECK(obstacle_of_input("rtl:0:450500000:22:0:48:0:3") == "the monitor gain");
    CHECK(obstacle_of_input("no such file.wav") == "this path");
    CHECK(Setup(kRadio, DSDCFG_MODE_TETRA).system().obstacle == "TETRA at this DSP bandwidth");
    CHECK(obstacle_of([](dsd_opts* opts) { opts->trunk_use_allow_list = 1; })
          == "a list of the only talkgroups to follow");
    CHECK(obstacle_of([](dsd_opts* opts) { opts->use_rigctl = 1; }, "tcp:192.0.2.1:7355")
          == "following calls on TCP audio");
    (void)library_with("{}");
    const std::string audio = at("a.wav");
    put_text(audio, "");
    CHECK(obstacle_of_input(audio.c_str()).empty());
    CHECK(obstacle_of([](dsd_opts* opts) { dsd_opts_apply_input_sample_rate(opts, 96000); }, audio.c_str())
          == "a sample rate other than 48000");
    /* What is set for all systems is no difference, and neither is what the program decides. */
    CHECK(obstacle_of([](dsd_opts* opts) {
              opts->trunk_tune_enc_calls = 0;
              opts->trunk_hangtime = 7.5F;
              opts->persist_tg_lockouts = 1;
              opts->frontend_kind = DSD_FRONTEND_TERMINAL;
              DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "null");
          }).empty());
    /* One that nobody named. */
    CHECK(obstacle_of([](dsd_opts* opts) { opts->trunk_tune_data_calls ^= 1; }) == "what was set");
    return 0;
}

/* Whatever is not in the list of what does not count is a difference, a new option too: every byte of the options is
   changed once, here and there. */
int
setup_differences() {
    struct Part {
        std::size_t at;
        std::size_t size;
    };

#define PART(field)                                                                                                    \
    { offsetof(dsd_opts, field), sizeof(dsd_opts::field) }
    static const Part kNoDifference[] = {PART(audio_out_dev),
                                         PART(frontend_kind),
                                         PART(api_port),
                                         PART(api_bindaddr),
                                         PART(api_token),
                                         PART(input_cli_seen),
                                         PART(trunk_cli_seen),
                                         PART(rtl_dsp_bw_source),
                                         PART(rtl_squelch_cli_set),
                                         PART(squelch_default_state),
                                         PART(squelch_default_mode),
                                         PART(squelch_default_margin_db),
                                         PART(rtl_auto_ppm),
                                         PART(symbol_out_file_creation_time)};
    static const Part kInput = PART(audio_in_dev);
    static const Part kBandwidth = PART(rtl_dsp_bw_khz);
    static const Part kMonitor = PART(rtl_volume_multiplier);
#undef PART
    const auto is_in = [](const Part& part, std::size_t at) { return at >= part.at && at < part.at + part.size; };
    for (const bool radio : {false, true}) {
        Setup setup(radio ? kRadio : "a.wav", DSDCFG_MODE_DMR);
        Setup saved(radio ? kRadio : "a.wav", DSDCFG_MODE_DMR);
        setup.opts().rtl_volume_multiplier = saved.opts().rtl_volume_multiplier = 2;
        setup.opts().rtl_squelch_level = saved.opts().rtl_squelch_level = 0.5;
        CHECK(dsd_library::setup_difference(setup.opts(), saved.opts()).empty());
        auto* const bytes = reinterpret_cast<unsigned char*>(&saved.opts());
        const auto check = [&](std::size_t at) {
            bytes[at] ^= 1U;
            const bool counts = std::none_of(std::begin(kNoDifference), std::end(kNoDifference),
                                             [&](const Part& part) { return is_in(part, at); })
                                && !(radio ? is_in(kInput, at) && at >= kInput.at + 4 : is_in(kBandwidth, at));
            if (dsd_library::setup_difference(setup.opts(), saved.opts()).empty() == counts) {
                DSD_FPRINTF(stderr, "the byte at %zu of the options\n", at);
                std::abort();
            }
            bytes[at] ^= 1U;
        };
        for (std::size_t at = radio ? 0 : 7; at < sizeof(dsd_opts); at += 29) {
            check(at);
        }
        for (const Part& part : kNoDifference) {
            check(part.at);
            check(part.at + part.size - 1);
        }
        check(kMonitor.at);
        /* The setup's own answer for somebody who does not care. */
        setup.opts().rtl_volume_multiplier = 1;
        CHECK(dsd_library::setup_difference(setup.opts(), saved.opts()).empty());
    }
    /* All that two radios have in common is not enough. */
    Setup usb("rtl:0:450500000", DSDCFG_MODE_DMR);
    Setup server("rtltcp:127.0.0.1:1234:450500000", DSDCFG_MODE_DMR);
    CHECK(dsd_library::setup_difference(usb.opts(), server.opts()) == "what was set");
    return 0;
}

int
setup_saved() {
    const SetupSystem system = Setup(kRadio, DSDCFG_MODE_DMR).system();
    Library& library = library_with("{}");
    bool is_there = true;
    const auto save = [&library, &is_there](const SetupSystem& one, const Text& name) {
        return dsd_library::save_setup(&library, library.mark(), one, name, &is_there);
    };
    CHECK(library.load() == Status::Ok && !dsd_library::has_system(library, system.row.fields));
    Saved saved = save(system, u"Mine");
    CHECK(saved.status == Status::Ok && !is_there);
    CHECK(library.load() == Status::Ok && library.rows(Store::Systems).size() == 1);
    const Row& row = library.rows(Store::Systems).front();
    CHECK(narrow(dsd_library::read_system(row.fields).name) == "Mine" && !row.uid.empty());
    /* Once is enough, whatever it is called there and since when. */
    CHECK(dsd_library::has_system(library, system.row.fields));
    saved = save(system, u"Another");
    CHECK(saved.status == Status::Clash && is_there);
    CHECK(library.load() == Status::Ok && library.rows(Store::Systems).size() == 1);
    /* One that differs is another one. */
    const SetupSystem other = Setup("rtl:0:450525000:22:0:48:0:1", DSDCFG_MODE_DMR).system();
    CHECK(!dsd_library::has_system(library, other.row.fields));
    CHECK(dsd_library::save_setup(&library, kOtherMark, other, u"B", &is_there).status == Status::OtherLibrary);

    /* Nobody asked for this save, so it mends nothing: a list that is damaged stays as it is, when it is seen before the
       question and when it comes to that after it. */
    const std::string damaged = R"([{"uid":"0a0b0c0d-0000-4000-8000-000000000001","name":"A"},null])";
    const Saved late =
        change_while([&]() { return save(other, u"B"); }, [&]() { put_text(store_file(Store::Systems), damaged); });
    CHECK(late.status == Status::CannotRead && text_at(store_file(Store::Systems)) == damaged);
    CHECK(library.load() == Status::Ok && !dsd_library::takes_systems(library));
    CHECK(save(other, u"B").status == Status::CannotRead);
    CHECK(text_at(store_file(Store::Systems)) == damaged && files_named("saved_systems") == 1);
    CHECK(dsd_library::not_saved_text("Not saved in your list.", late)
          == "Not saved in your list. Your lists cannot be read now. Nothing was changed.");
    /* Nor is one begun where it is gone, nor added to while something is noted as lost, whenever that comes. */
    const auto is_refused = [&](const std::function<void()>& meanwhile) {
        put_text(store_file(Store::Systems), "[]");
        CHECK(library.load() == Status::Ok && dsd_library::takes_systems(library));
        CHECK(change_while([&]() { return save(other, u"B"); }, meanwhile).status == Status::CannotRead);
        CHECK(library.load() == Status::Ok && !dsd_library::takes_systems(library));
        CHECK(save(other, u"B").status == Status::CannotRead);
    };
    is_refused([]() { CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0); });
    CHECK(!library_checks::is_there(store_file(Store::Systems)));
    is_refused(
        []() { put_text(loss_note_file(), R"({"id":"1","lost":[{"id":"2","store":"systems","why":"gone"}]})"); });
    CHECK(text_at(store_file(Store::Systems)) == "[]" && dsd_remove_file(loss_note_file().c_str()) == 0);
    /* Of one that may be saved nobody says that it is not. */
    Saved unknown;
    unknown.status = Status::MaybeSaved;
    CHECK(dsd_library::not_saved_text("Not saved in your list.", unknown).find("The system reported an error") == 0);
    return 0;
}

/* It was compared with the shared settings as they were then. With others it would start otherwise: it is not saved. */
int
setup_saved_as_compared() {
    Library& library = library_with(R"({"decode/hangtimeSec":9,"listen/lastStartedUid":"a","rr/appKey":"made-up"})");
    CHECK(dsd_library::takes_systems(library));
    const SetupSystem system =
        Setup("rtl:0:451000000:22:0:48:0:1", DSDCFG_MODE_DMR)
            .system(R"({"decode/hangtimeSec":9,"listen/lastStartedUid":"a","rr/appKey":"made-up"})");
    CHECK(system.obstacle.empty() && system.settings.fields.count(u"decode/hangtimeSec") == 1);
    CHECK(system.settings.fields.count(u"rr/appKey") == 0);
    bool is_there = true;
    const std::string systems = text_at(store_file(Store::Systems));
    const auto save_while = [&](const std::string& settings) {
        return change_while(
            [&]() { return dsd_library::save_setup(&library, library.mark(), system, u"C", &is_there); },
            [&]() { put_text(store_file(Store::Settings), settings); });
    };
    for (const char* const settings :
         {R"({"decode/hangtimeSec":9,"receiver/choice":"{\"kind\":\"usb\",\"rtlSerial\":\"0042\"}"})",
          R"({"decode/hangtimeSec":9,"decode/extraArgs":"-v 1"})"}) {
        const Saved saved = save_while(settings);
        CHECK(saved.status == Status::Clash && !is_there && text_at(store_file(Store::Systems)) == systems);
        CHECK(dsd_library::not_saved_text("Not saved in your list.", saved).find("Your lists have changed meanwhile.")
              != std::string::npos);
        put_text(store_file(Store::Settings), R"({"decode/hangtimeSec":9})");
        CHECK(library.load() == Status::Ok);
    }
    CHECK(save_while("[").status == Status::CannotRead && text_at(store_file(Store::Systems)) == systems);
    put_text(store_file(Store::Settings), R"({"decode/hangtimeSec":9})");
    CHECK(library.load() == Status::Ok);
    /* What no start reads can be another by then, as when the window has started something. */
    CHECK(save_while(R"({"decode/hangtimeSec":9,"listen/lastStartedUid":"b","explore/freqMhz":"1"})").status
          == Status::Ok);
    return 0;
}

/* A start has what is set for all systems, and the environment, whoever makes it. */
int
setup_for_all_systems() {
    const auto with = [](const std::string& settings, const char* input = kRadio,
                         dsdneoUserDecodeMode mode = DSDCFG_MODE_DMR) {
        return Setup(input, mode).system(settings).obstacle;
    };
    const std::string receiver = "the receiver, since one is set for all systems,";
    const std::string options = "what was set, since other options are set for all systems,";
    const std::string server = R"({"receiver/choice":"{\"kind\":\"rtltcp\",\"host\":\"192.0.2.7\",\"port\":1234}"})";
    CHECK(with(server) == receiver && with("{\"receiver/choice\":\"{\"}") == receiver);
    CHECK(with(server, "rtltcp:192.0.2.7:1234:450500000:22:0:48:0:1").empty()); /* the very one */
    CHECK(with(server, "udp:0.0.0.0:7355").empty());                            /* no radio */
    CHECK(with(server, kRadio, DSDCFG_MODE_X2TDMA) == "X2-TDMA");               /* which it would be without, too */
    for (const char* const one :
         {"\"decode/extraArgs\":\"-v 1\"", "\"decode/relaxedCrc\":true", "\"tuner/biasTee\":true"}) {
        const std::string got = with("{" + std::string(one) + "}");
        if (got != options) {
            DSD_FPRINTF(stderr, "%s: %s\n", one, got.c_str());
            return 1;
        }
    }
    /* What a record says for itself, and what is no question of the setup. */
    CHECK(with(R"({"tuner/gainDb":3,"tuner/ppm":9,"tuner/bandwidthKhz":24,"radio/squelch":"auto+12"})").empty());
    CHECK(with(R"({"radio/squelch":"auto+12"})", kRadio, DSDCFG_MODE_ANALOG).empty());
    CHECK(with(R"({"decode/hangtimeSec":9,"decode/skipEncrypted":false,"decode/persistTgLockouts":false})").empty());
    CHECK(with(R"({"recording/recordCalls":true})").empty());
    /* Automatic ppm begins at the answered one. The comparison leaves the environment of this session alone. */
    CHECK(with(R"({"decode/autoPpm":true})").empty() && with(R"({"decode/autoPpm":true})", "udp:0.0.0.0:7355").empty());
    dsd_neo_config_init();
    CHECK(dsd_neo_get_config()->auto_ppm_is_set == 0);

    CHECK(dsd_test_setenv("DSD_NEO_IQ_BALANCE", "1", 1) == 0);
    Setup balanced(kRadio, DSDCFG_MODE_DMR);
    CHECK(balanced.opts().rtl_iq_balance == 1 && balanced.system().obstacle.empty());
    CHECK(dsd_test_unsetenv("DSD_NEO_IQ_BALANCE") == 0);
    return 0;
}

/* Files are found from another folder too, and by one spelling. */
int
setup_paths() {
    (void)library_with("{}");
    const std::string folder = in_temporary("x.raw");
    CHECK(dsd_mkdir(folder.c_str(), 0700) == 0 && dsd_mkdir((folder + "/sub").c_str(), 0700) == 0);
    char before[DSD_TEST_PATH_MAX];
    CHECK(dsd_test_getcwd(before, sizeof before) != nullptr && dsd_test_chdir(folder.c_str()) == 0);
#ifdef _WIN32
    const std::vector<std::string> names = {"a.wav", "plain"};
#else
    const std::vector<std::string> names = {"a.wav", "capture-12:34.wav", "plain", "a$b.wav"};
#endif
    std::vector<std::string> files;
    for (const std::string& name : names) {
        files.push_back(folder);
        files.back().append("/").append(name);
        put_text(files.back(), "");
    }
    const auto path_of = [](const std::string& input) {
        const SetupSystem system = Setup(input, DSDCFG_MODE_DMR).system();
        return system.obstacle.empty() ? dsd_session::c_text(dsd_library::read_system(system.row.fields).file_path)
                                       : system.obstacle;
    };
    const std::string whole = path_of("a.wav");
    CHECK(whole.size() > 6 && dsd_path_is_absolute(whole.c_str()) != 0 && whole.find('\\') == std::string::npos);
    CHECK(whole.substr(whole.size() - 6) == "/a.wav" && path_of("sub/../a.wav") == whole);
    std::string longer = "a.wav"; /* than what it comes to, of which nothing is left then */
    for (int i = 0; i < 60; ++i) {
        longer.insert(0, "sub/../");
    }
    CHECK(longer.size() > whole.size() && path_of(longer) == whole);
    /* A whole path is no other file than a short one. */
    CHECK(path_of(folder + "/sub/../a.wav") == whole);
    CHECK(path_of(folder + "/sub/gone.wav") == "this path");
    /* A file of symbols by the name of its folder, which was not in the answer. */
    CHECK(path_of("plain") == "this path");
    CHECK(path_of("b.wav") == "this path");
#ifdef _WIN32
    CHECK(path_of("sub\\..\\a.wav") == whole);
    CHECK(whole[1] == ':' && path_of(whole.substr(2)) == whole); /* on the drive of this session */
    std::string typed = whole;
    std::replace(typed.begin(), typed.end(), '/', '\\');
    CHECK(path_of(typed) == whole);
#else
    const std::string colon = path_of("capture-12:34.wav");
    CHECK(colon == whole.substr(0, whole.size() - 5) + "capture-12:34.wav");
    CHECK(path_of("a$b.wav") == "this path"); /* a start would look for the variable */
#endif
    for (const std::string& file : files) {
        CHECK(dsd_remove_file(file.c_str()) == 0);
    }
    CHECK(dsd_test_chdir(before) == 0);
    CHECK(dsd_rmdir((folder + "/sub").c_str()) == 0 && dsd_rmdir(folder.c_str()) == 0);
    return 0;
}

} // namespace library_checks
