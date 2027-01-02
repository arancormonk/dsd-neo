// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A session on a system of the library or on a config, up to the decoder's own bootstrap, and everything given back. */

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_session.h>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/squelch.h>
#include <functional>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_checks.h"
#include "library_folder.h"
#include "stored_record_checks.h"
#include "test_env.h"
#include "test_support.h"

namespace library_checks {

using dsd_library::ChosenScanList;
using dsd_library::ChosenSystem;
using dsd_library::LibrarySession;
using dsd_library::SessionHost;
using dsd_session::Message;
using dsd_session::MessageId;

namespace {

/* Made up. Nothing may ever say it. */
constexpr const char* kKey = "1122334455";

/* A system with a key of its own, and two channels. */
const char kWhole[] = R"("name":"County","sourceType":"usb","freqMhz":"451.0125","decodeFlag":"-fs","gainDb":31,)"
                      R"("encKeyType":"hex","encKeyValue":"1122334455",)"
                      R"("dmrChannels":[{"lpcn":1,"hz":451000000},{"lpcn":2,"hz":0}])";

std::string g_log;

void
keep_log(dsd_neo_log_level_t /*level*/, const char* text, void* /*ctx*/) {
    /* Nothing is allocated here: session_memory() lets that fail. */
    CHECK(g_log.size() + std::strlen(text) < g_log.capacity());
    g_log += text;
}

std::string
words(const Message& message) {
    return narrow(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

std::string
recordings() {
    return in_temporary("recordings");
}

SessionHost
host() {
    return {{"--frontend", "none", "-o", "null"}, recordings()};
}

ChosenSystem
chosen(const std::string& uid = kSystem) {
    return {kMark, wide(uid)};
}

/* A decoder's options and state, and what its bootstrap said. */
struct Decoder {
    dsd_opts* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    int rc = -1;
    int exit_rc = -1;

    Decoder() {
        CHECK(opts != nullptr && state != nullptr);
        initOpts(opts);
        initState(state);
    }

    ~Decoder() {
        freeState(state);
        std::free(state);
        freeOpts(opts);
        std::free(opts);
    }

    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    std::string
    started_by(LibrarySession* session) {
        return words(session->bootstrap(opts, state, &rc, &exit_rc));
    }

    bool
    was_not_asked() const {
        return rc == DSD_BOOTSTRAP_ERROR && exit_rc == 1 && opts->audio_in_dev[0] != 'r';
    }
};

/* The folders with files made for a start that are there, whichever slot this program has. */
std::vector<std::string>
made_folders() {
    std::vector<std::string> out;
    for (const char* const slot : {"01", "02", "03"}) {
        for (const char* const number : {"1", "2", "3"}) {
            const std::string folder = at(std::string("library.sessions/") + slot + "/" + number);
            if (is_there(folder)) {
                out.push_back(folder);
            }
        }
    }
    return out;
}

bool
somebody_uses() {
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
    const bool used = dsd_managed_anybody_uses() != 0;
    dsd_file_lock_release(lock);
    return used;
}

std::string
recording_folder(const std::string& name = "County") {
    return recordings() + "/" + name + " (0a0b0c0d)";
}

/* What one who asks for the recording folder @p folder is told. */
dsd_app_recording_answer
asked_for_folder(const std::string& folder) {
    dsd_app_recording_hold* hold = nullptr;
    const dsd_app_recording_answer answer = dsd_app_recording_folder_hold(folder.c_str(), &hold);
    dsd_app_recording_hold_release(&hold);
    return answer;
}

/* Whether the recording folder of the system @p name is there and somebody holds it. */
bool
is_held(const std::string& name = "County") {
    return is_there(recording_folder(name)) && asked_for_folder(recording_folder(name)) == DSD_APP_RECORDING_BUSY;
}

/* All that a start takes is given back. */
void
check_all_back() {
    CHECK(!somebody_uses() && made_folders().empty() && !is_held() && !is_held("n"));
}

/* A library with the system @p more, and a config that a start from it must not see. */
void
begin(const std::string& more, const std::string& profiles = "") {
    CHECK(dsd_test_isolate_env(library_folder_marks()) == 0);
    g_log.reserve(std::size_t{1} << 23);
    dsd_neo_log_set_tap(keep_log, nullptr);
    make_library();
    put_stores(system_with(more), "", profiles);
    put_text(store_file(Store::Settings), R"({"tuner/ppm":4,"decode/hangtimeSec":3.5})");
    put_text(in_temporary("old.json"),
             "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n[recording]\nrdio_system_id = 77\n");
    CHECK(dsd_test_setenv("DSD_NEO_CONFIG", in_temporary("old.json").c_str(), 1) == 0);
}

int
finish() {
    CHECK(g_log.find(kKey) == std::string::npos);
    (void)dsd_remove_tree(recordings().c_str());
    return 0;
}

/* What would start another one while @p session runs is refused, by it and by others. */
void
check_others_refused(LibrarySession* session) {
    const std::string failed = "It cannot start now. The log says why.";
    Decoder second;
    dsd_session::ConfigEntry config;
    config.path = in_temporary("old.json");
    CHECK(second.started_by(session) == failed && second.was_not_asked());
    CHECK(words(session->prepare(chosen(), host())) == failed && words(session->prepare(config, host())) == failed);
    {
        LibrarySession other(kPatientMs);
        CHECK(words(other.prepare(chosen(), host())) == failed);
        CHECK(other.prepare(config, host()).id == MessageId::None);
        CHECK(second.started_by(&other) == failed && second.was_not_asked());
        CHECK(other.prepare(config, host()).id == MessageId::None);
    }
}

} // namespace

/* From the list to a decoder that has all of the system and nothing of a config, and back. */
int
session_started() {
    begin(kWhole);
    share();
    Library library(kPatientMs);
    {
        LibrarySession session(kPatientMs);
        CHECK(session.prepare(chosen(), host()).id == MessageId::None);
        CHECK(somebody_uses() && is_held() && made_folders().size() == 1);
        const std::string channels = made_folders().front() + "/dmr-channels-" + kSystem + ".csv";
        CHECK(text_at(channels) == "lpcn,frequency_hz\n1,451000000\n2,0\n");

        Decoder decoder;
        CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
        const dsd_opts& opts = *decoder.opts;
        CHECK(std::string(opts.audio_in_dev).compare(0, 20, "rtl:0:451.0125M:31:4") == 0);
        CHECK(std::string(opts.audio_out_dev) == "null" && opts.trunk_hangtime > 3.4F && opts.trunk_hangtime < 3.6F);
        CHECK(text_at(opts.dmr_chan_overrides_file) == text_at(channels));
        CHECK(std::string(opts.wav_out_dir) == recording_folder() && opts.rdio_system_id != 77);
        CHECK(decoder.state->config_start_kind == DSD_START_LIBRARY && decoder.state->K1 != 0U);

        check_others_refused(&session);
        CHECK(is_there(channels) && is_held());

        session.opened();
        CHECK(library.load() == Status::Ok);
        const dsd_library::StoredSettings settings = read_settings(library.rows(Store::Settings).front().fields);
        CHECK(settings.last_started_kind == u"saved" && settings.last_started_uid == wide(kSystem));
        CHECK(read_system(library.find(Store::Systems, wide(kSystem))->fields).last_heard > 1000000);

        /* What cannot be noted does not end it. */
        put_text(at("library/mark"), kOtherMark);
        session.opened();
        CHECK(g_log.find("could not be noted") != std::string::npos);
        CHECK(is_there(channels) && is_held());
        put_text(at("library/mark"), kMark);

        session.end();
        check_all_back();
        Decoder second;
        CHECK(!second.started_by(&session).empty() && second.was_not_asked());
        /* Again with the same one, which its destructor ends. */
        CHECK(session.prepare(chosen(), host()).id == MessageId::None && somebody_uses());
    }
    check_all_back();
    return finish();
}

/* What a system leaves open is the shared settings', each in its place. */
int
session_settings() {
    begin(R"("name":"County","sourceType":"usb","freqMhz":"451.0125","decodeFlag":"-fs")");
    share();
    const std::string settings =
        R"({"decode/autoPpm":true,"decode/extraArgs":"-v 1","decode/hangtimeSec":4.5,"decode/persistTgLockouts":false,)"
        R"("decode/relaxedCrc":true,"decode/skipEncrypted":false,"radio/squelch":"auto+7",)"
        R"("recording/analogMaxGapMs":700,"recording/analogPrerollMs":90,"recording/recordCalls":true,)"
        R"("recording/recordUnknownOnly":true,"tuner/bandwidthKhz":24,"tuner/biasTee":true,"tuner/gainDb":17,)"
        R"("tuner/ppm":4)";
    put_text(store_file(Store::Settings), settings + "}");
    LibrarySession session(kPatientMs);
    Decoder decoder;
    CHECK(session.prepare(chosen(), host()).id == MessageId::None && decoder.started_by(&session).empty());
    CHECK(decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    session.end();
    const dsd_opts& opts = *decoder.opts;
    CHECK(std::string(opts.audio_in_dev) == "rtl:0:451.0125M:17:4:24:0:2:bias");
    CHECK(opts.rtl_auto_ppm == 1 && opts.use_pbf == 1 && opts.use_hpf == 0 && opts.trunk_hangtime > 4.4F
          && opts.trunk_hangtime < 4.6F);
    CHECK(opts.persist_tg_lockouts == 0 && opts.trunk_tune_enc_calls == 1 && dsd_opts_relaxed_crc(&opts) != 0);
    CHECK(opts.record_unknown_only == 1 && opts.analog_record_max_gap_ms == 700 && opts.analog_record_preroll_ms == 90);
    const dsd_squelch_setting squelch = dsd_squelch_analog_default_setting(&opts);
    CHECK(squelch.mode == DSD_SQUELCH_MODE_AUTO && squelch.margin_db == 7);

    /* The receiver that all starts use. */
    put_text(store_file(Store::Settings),
             settings + R"(,"receiver/choice":"{\"kind\":\"rtltcp\",\"host\":\"192.0.2.7\",\"port\":1234}"})");
    Decoder other;
    CHECK(session.prepare(chosen(), host()).id == MessageId::None && other.started_by(&session).empty());
    CHECK(other.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(std::string(other.opts->audio_in_dev).find("rtltcp:192.0.2.7:1234:451.0125M:") == 0);
    session.end();
    check_all_back();
    return finish();
}

/* Each refusal has its sentence, and nothing was made or stays taken. */
int
session_refused() {
    begin(kWhole, profile("p", "p25") + "," + R"({"label":"old","uid":"old"})");
    const Peer peer;
    share();
    LibrarySession session(kPatientMs);
    const auto refused = [&](const ChosenSystem& which) {
        const std::string said = words(session.prepare(which, host()));
        CHECK(!said.empty() && !somebody_uses() && made_folders().empty() && !is_there(recordings()));
        Decoder decoder;
        CHECK(!decoder.started_by(&session).empty() && decoder.was_not_asked());
        return said;
    };
    const auto with = [&](const std::string& more) {
        put_text(store_file(Store::Systems), "[" + system_with(more) + "]");
        return refused(chosen());
    };
    CHECK(refused(chosen(kSecond)) == "This was removed meanwhile.");
    CHECK(refused({kOtherMark, wide(kSystem)}) == "Your lists were replaced. Nothing was changed. Choose again.");
    CHECK(with(R"("sourceType":"usb","decodeFlag":"-fs")").find("requency") != std::string::npos);

    const std::string sound = R"("name":"n","sourceType":"usb","freqMhz":"451.0125","decodeFlag":"-fs",)";
    CHECK(with(sound + R"("extraArgs":"--list-profiles")").find("The program sets the display") == 0);
    const std::string structure = with(sound + R"("extraArgs":"--no-such-option")");
    /* Which field, and the decoder's reason. What to do then is the frontend's to say. */
    CHECK(structure.find("?n? has Extra decoder arguments the decoder refuses") == 0);
    CHECK(structure.find("Retry") == std::string::npos);
    CHECK(with(sound + R"("rrSid":1,"rrSiteId":2,"avoidSite":true)").find(" is avoided. Remove the avoid in its site")
          != std::string::npos);
    CHECK(with(sound + R"("decryptionProfileUid":"none")")
          == "The decryption profile is missing. Select another profile.");
    CHECK(with(sound + R"("decryptionProfileUid":"old")") == "Open this decryption profile and save it again.");
    CHECK(with(sound + R"("decryptionProfileUid":"p")") == words({MessageId::ProfileProtocol, {}}));
    /* The receiver is looked at before the profile, as in the window. */
    const std::string receiver =
        R"("sourceType":"rtltcp","host":"a b","port":1234,"freqMhz":"451.0125","decodeFlag":"-fs",)";
    CHECK(with(receiver + R"("decryptionProfileUid":"none")") == with(receiver + R"("gainDb":1)"));
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"-o null"})");
    CHECK(with(sound + R"("gainDb":1)").find("The program sets the display") == 0);

    const std::string unreadable = "It cannot start: your lists cannot be read now. The log says why.";
    put_text(store_file(Store::Settings), "{");
    CHECK(refused(chosen()) == unreadable);
    CHECK(g_log.find("the settings cannot be read whole") != std::string::npos);
    const auto lose = [](Store store) { CHECK(dsd_remove_file(store_file(store).c_str()) == 0); };
    lose(Store::Settings); /* one that is gone is no empty one */
    CHECK(refused(chosen()) == unreadable);
    put_text(store_file(Store::Settings), "{}");
    put_text(store_file(Store::Profiles), "{");
    CHECK(with(sound + R"("decryptionProfileUid":"p")") == unreadable);
    lose(Store::Profiles);
    CHECK(with(sound + R"("decryptionProfileUid":"p")") == unreadable);
    put_text(store_file(Store::Systems), "{");
    CHECK(refused(chosen()) == unreadable);
    lose(Store::Systems);
    CHECK(refused(chosen()) == unreadable);

    /* Somebody saves for longer than a start waits. */
    peer.hold_lock();
    CHECK(words(session.prepare(chosen(), host())).find("It cannot start now: your files are ") == 0);
    peer.let_go();
    check_all_back();
    return finish();
}

/* What another program changes between the two steps. */
int
session_changed() {
    begin(kWhole);
    const Peer peer;
    share();
    LibrarySession session(kPatientMs);
    const auto after = [&](const std::function<void()>& change) {
        CHECK(session.prepare(chosen(), host()).id == MessageId::None && is_held() && made_folders().size() == 1);
        change();
        Decoder decoder;
        const std::string said = decoder.started_by(&session);
        if (!said.empty()) {
            CHECK(decoder.was_not_asked());
            check_all_back();
        } else {
            CHECK(decoder.rc == DSD_BOOTSTRAP_CONTINUE);
            session.end();
        }
        return said;
    };
    const std::string changed = "It was changed meanwhile. Start it again.";
    CHECK(after([&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"lastHeard":7})") == Status::Ok); }).empty());
    CHECK(after([&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"gainDb":3})") == Status::Ok); }) == changed);
    CHECK(after([&]() { CHECK(peer.save(Store::Settings, "", R"({"tuner/ppm":9})") == Status::Ok); }) == changed);
    /* The system is as it was, but its store is not whole any more. */
    const std::string systems = text_at(store_file(Store::Systems));
    CHECK(after([&]() { put_text(store_file(Store::Systems), systems.substr(0, systems.size() - 1) + ",null]"); })
          == "It cannot start: your lists cannot be read now. The log says why.");
    put_text(store_file(Store::Systems), systems);
    CHECK(after([&]() { put_text(at("library/mark"), kOtherMark); }).find("Your lists were replaced.") == 0);
    put_text(at("library/mark"), kMark);
    CHECK(after([&]() { CHECK(peer.remove(Store::Systems, kSystem) == Status::Ok); }) == changed);
    return finish();
}

/* A profile is part of what a start is made from. */
int
session_profile() {
    const std::string system = R"("name":"n","sourceType":"usb","freqMhz":"851.0125","decodeFlag":"-ft",)"
                               R"("decryptionProfileUid":"p")";
    begin(system, profile("p", "p25"));
    const Peer peer;
    share();
    LibrarySession session(kPatientMs);
    Decoder decoder;
    CHECK(session.prepare(chosen(), host()).id == MessageId::None);
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(std::string(decoder.state->key_profile_ref) == "r1");
    session.end();
    CHECK(session.prepare(chosen(), host()).id == MessageId::None && is_held("n"));
    CHECK(peer.save(Store::Profiles, "p", R"({"runtimeRef":"r9"})") == Status::Ok);
    CHECK(decoder.started_by(&session) == "It was changed meanwhile. Start it again.");
    check_all_back();
    return finish();
}

/* Without a place for recordings or for the channels it starts all the same, and with an option that needs one not. */
int
session_without_folders() {
    begin(kWhole);
    share();
    LibrarySession session(kPatientMs);
    SessionHost none = host();
    none.recording_root.clear();
    Decoder decoder;
    CHECK(session.prepare(chosen(), none).id == MessageId::None && !is_there(recordings()));
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(decoder.opts->wav_out_dir[0] == '\0'
          || std::string(decoder.opts->wav_out_dir).find("County") == std::string::npos);
    session.end();
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"-P"})");
    CHECK(words(session.prepare(chosen(), none)) == words({MessageId::CallRecordingNoStorage, {}}));
    check_all_back();

    CHECK(session.prepare(chosen(), host()).id == MessageId::None && is_held());
    session.end();
    /* One whose path the decoder cannot hold is none, and nobody keeps it. */
    put_text(store_file(Store::Settings), "{}");
    SessionHost deep = host();
    for (const char letter : {'x', 'y', 'z'}) {
        deep.recording_root += "/" + std::string(180, letter);
    }
    Decoder shallow;
    CHECK(session.prepare(chosen(), deep).id == MessageId::None && shallow.started_by(&session).empty());
    CHECK(shallow.rc == DSD_BOOTSTRAP_CONTINUE && shallow.opts->wav_journal_file[0] == '\0');
    const std::string made = deep.recording_root + "/County (0a0b0c0d)";
    CHECK(!is_there(made) || asked_for_folder(made) == DSD_APP_RECORDING_LOCKED);
    CHECK(dsd_remove_tree((recordings() + "/" + std::string(180, 'x')).c_str()) == 0);
    session.end();

    Decoder without;
    library_folder_private_answer(-1);
    CHECK(session.prepare(chosen(), host()).id == MessageId::None);
    library_folder_private_answer(0);
    CHECK(g_log.find("it starts without them") != std::string::npos);
    CHECK(without.started_by(&session).empty() && without.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(without.opts->dmr_chan_overrides_file[0] == '\0');
    session.end();
    check_all_back();
    return finish();
}

namespace {

/* A start with everything in a folder called @p name. @return Whether there can be one. */
bool
start_in(const char* name, const std::function<void(const dsd_opts& opts)>& check) {
    const std::string outer = library_folder_marks();
    const std::string inner = outer + "/" + name;
    if (dsd_mkdir(inner.c_str(), 0700) != 0) {
        return false;
    }
    library_folder_in(inner.c_str());
    CHECK(dsd_mkdir(library_folder_config(), 0700) == 0 && dsd_mkdir(at("library").c_str(), 0700) == 0);
    begin(kWhole);
    share();
    {
        LibrarySession session(kPatientMs);
        Decoder decoder;
        CHECK(session.prepare(chosen(), host()).id == MessageId::None);
        CHECK(g_log.find("the decoder cannot open its path as it is") != std::string::npos);
        CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
        CHECK(decoder.opts->dmr_chan_overrides_file[0] == '\0');
        check(*decoder.opts);
    }
    check_all_back();
    (void)finish();
    library_folder_leave();
    library_folder_in(outer.c_str());
    (void)dsd_remove_tree(inner.c_str());
    CHECK(!is_there(inner));
    return true;
}

} // namespace

/* Where a path reads otherwise for the decoder, it is not handed the file, rather than another one. */
int
session_path_expands() {
    CHECK(start_in("$NOT_THERE", [](const dsd_opts& /*opts*/) {}));
    return 0;
}

/* Nor a file or a folder whose path is another one as an argument. */
int
session_path_bytes() {
#ifdef _WIN32
    const bool there = false; /* a name has letters there, whatever bytes it was given in */
#else
    const bool there = start_in("\xFF", [](const dsd_opts& opts) {
        CHECK(opts.wav_journal_file[0] == '\0' && !is_held());
        CHECK(g_log.find("cannot take the path of the recording folder as it is") != std::string::npos);
    });
#endif
    return there ? 0 : library_folder_not_checked("a path that is no UTF-8: there can be none here");
}

/* What the decoder's own bootstrap refuses is its to say, and everything is given back then too. */
int
session_bootstrap_fails() {
    begin(std::string(kWhole) + R"(,"chanCsvPath":"/no/such/map.csv")");
    share();
    LibrarySession session(kPatientMs);
    Decoder decoder;
    CHECK(session.prepare(chosen(), host()).id == MessageId::None && somebody_uses());
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_ERROR && decoder.exit_rc != 0);
    check_all_back();
    CHECK(!decoder.started_by(&session).empty());
    return finish();
}

/* A config from the list: its own start, and no library. */
int
session_config() {
    begin(kWhole);
    share();
    const std::string systems = text_at(store_file(Store::Systems));
    const std::string settings = text_at(store_file(Store::Settings));
    dsd_session::ConfigEntry config;
    config.path = in_temporary("maker"); /* the environment names another one */
    put_text(config.path, "[mode]\ndecode = \"dmr\"\n[recording]\nrdio_system_id = 78\n");
    LibrarySession session(kPatientMs);
    Decoder decoder;
    CHECK(session.prepare(config, host()).id == MessageId::None && !somebody_uses());
    put_text(config.path, "[mode]\ndecode = \"dmr\"\n[recording]\nrdio_system_id = 79\n"); /* as it is when it starts */
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(decoder.opts->rdio_system_id == 79 && std::string(decoder.opts->audio_out_dev) == "null");
    CHECK(decoder.state->config_start_kind == DSD_START_LISTED_CONFIG && !is_there(recordings()));
    session.opened();
    session.end();
    CHECK(text_at(store_file(Store::Systems)) == systems && text_at(store_file(Store::Settings)) == settings);

    config.profile = "none";
    Decoder refused;
    CHECK(session.prepare(config, host()).id == MessageId::None);
    CHECK(refused.started_by(&session).empty() && refused.rc == DSD_BOOTSTRAP_ERROR && refused.exit_rc == 1);
    check_all_back();
    return finish();
}

/* With too little memory at any point it is prepared whole or refused, and nothing stays. */
int
session_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: this build has its own");
    }
    begin(kWhole);
    share();
    LibrarySession session(kPatientMs);
    int refusals = 0;
    bool failed = true;
    for (long nth = 0; failed; nth += 7) {
        Message said;
        const ChosenSystem which = chosen();
        const SessionHost program = host();
        failed = short_of_memory(nth, [&]() { said = session.prepare(which, program); });
        CHECK(failed || said.id == MessageId::None);
        CHECK((said.id == MessageId::None) == somebody_uses());
        if (said.id != MessageId::None) {
            ++refusals;
            check_all_back(); /* before anybody ends it */
        }
        session.end();
        check_all_back();
    }
    CHECK(refusals > 10);
    return finish();
}

namespace {

constexpr const char* kList = "list-1";
constexpr const char* kTargetsRecord = "kind = targets\nsid = 0\n";

ChosenScanList
chosen_list(const std::string& uid = kList) {
    return {kMark, wide(uid)};
}

/* The scan list kList with the members @p more. */
std::string
list_with(const std::string& more) {
    return std::string(R"({"uid":")") + kList + R"(","name":"All: north","sourceType":"usb",)" + more + "}";
}

/* One target on the system kSystem, and one on a frequency with the profile "p". */
const char kTwoTargets[] =
    R"("entries":[{"uid":"a","kind":"system","systemUid":"0a0b0c0d-0000-4000-8000-000000000001"},)"
    R"({"uid":"b","kind":"freq","protocol":"p25","freqMhz":"851.0125","decryptionMode":"profile",)"
    R"("decryptionProfileUid":"p"},)"
    R"({"uid":"c","kind":"system","systemUid":"nobody","enabled":false}])";

void
begin_scan(const std::string& list) {
    begin(kWhole, profile("p", "p25") + "," + profile("q", "p25"));
    put_text(store_file(Store::ScanLists), "[" + list_with(list) + "]");
}

std::string
targets_file() {
    return made_folders().empty() ? std::string() : made_folders().front() + "/All_ north.csv";
}

/* Nothing of a start from the list is left, neither protected, nor made, nor held. */
void
check_list_back() {
    check_all_back();
    CHECK(asked_for_folder(recordings() + "/All_ north (list-1)") != DSD_APP_RECORDING_BUSY);
}

bool
list_is_held() {
    dsd_app_recording_hold* hold = nullptr;
    const std::string folder = recordings() + "/All_ north (list-1)";
    const dsd_app_recording_answer answer = dsd_app_recording_folder_hold(folder.c_str(), &hold);
    dsd_app_recording_hold_release(&hold);
    return is_there(folder) && answer == DSD_APP_RECORDING_BUSY;
}

} // namespace

/* From the list to a decoder that scans its targets, and back. */
int
session_scan() {
    begin_scan(std::string(kTwoTargets) + R"(,"defaultDwellMs":900,"voiceOnly":true)");
    share();
    Library library(kPatientMs);
    LibrarySession session(kPatientMs);
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    const std::string targets = text_at(targets_file());
    CHECK(targets.find("a,dmr-conventional,451012500,") != std::string::npos);
    CHECK(targets.find(std::string("-H ") + kKey) != std::string::npos);
    CHECK(targets.find("b,p25-conventional,851012500,") != std::string::npos);
    CHECK(targets.find("--key-profile-ref r1") != std::string::npos && targets.find("nobody") == std::string::npos);
    CHECK(somebody_uses() && list_is_held());

    Decoder decoder;
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    const dsd_opts& opts = *decoder.opts;
    CHECK(opts.trunk_scan_list_count == 1 && text_at(opts.trunk_scan_lists[0].path) == targets);
    CHECK(std::string(opts.audio_in_dev).compare(0, 20, "rtl:0:451.0125M:30:4") == 0);
    CHECK(std::string(opts.audio_out_dev) == "null" && opts.trunk_scan_idle_dwell_ms == 900);
    CHECK(std::string(opts.wav_out_dir) == recordings() + "/All_ north (list-1)");
    CHECK(words(session.prepare(chosen_list(), host())) == "It cannot start now. The log says why.");

    session.opened();
    CHECK(library.load() == Status::Ok);
    const dsd_library::StoredSettings settings = read_settings(library.rows(Store::Settings).front().fields);
    CHECK(settings.last_started_kind == u"scan" && settings.last_started_uid == wide(kList));
    CHECK(dsd_library::read_scan_list(library.find(Store::ScanLists, wide(kList))->fields).last_heard > 1000000);
    CHECK(read_system(library.find(Store::Systems, wide(kSystem))->fields).last_heard == 0);
    CHECK(read_system(dsd_library::running_receiver()).source == u"usb"); /* an import of this session is on it, too */
    session.end();
    CHECK(dsd_library::running_receiver().empty());
    check_list_back();

    /* The receiver that all starts use. */
    put_text(store_file(Store::Settings),
             R"({"receiver/choice":"{\"kind\":\"rtltcp\",\"host\":\"192.0.2.7\",\"port\":1234}"})");
    Decoder other;
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None && other.started_by(&session).empty());
    CHECK(std::string(other.opts->audio_in_dev).find("rtltcp:192.0.2.7:1234:451.0125M:") == 0);
    session.end();
    return finish();
}

/* An imported file is scanned under the name of the list, or from itself. */
int
session_scan_file() {
    begin_scan("");
    const std::string head = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";
    put_text(import_file("map.csv"), "ChannelNumber(dec),frequency(Hz)\n1,851012500\n");
    const std::string targets = import_file("t.csv");
    put_text(targets, head + "x,p25-trunk,851000000,map.csv,,,\n");
    put_text(targets + ".rr", kTargetsRecord);
    const auto list = [&](const std::string& path, const std::string& more = "") {
        put_text(store_file(Store::ScanLists),
                 "[" + list_with(R"("targetSource":"csv","targetsCsvPath":")" + path + "\"" + more) + "]");
    };
    std::string spelled = targets;
    for (std::size_t i = spelled.find('\\'); i != std::string::npos; i = spelled.find('\\', i)) {
        spelled[i] = '/';
    }
    list(spelled);
    share();
    LibrarySession session(kPatientMs);
    Decoder decoder;
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    CHECK(text_at(targets_file()).find("../../imports/map.csv") != std::string::npos);
    CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(text_at(decoder.opts->trunk_scan_lists[0].path) == text_at(targets_file()));
    session.end();
    check_all_back();

    /* No folder for the copy: the imported file itself, and that is said. */
    library_folder_private_answer(-1);
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    library_folder_private_answer(0);
    CHECK(g_log.find("runs from its imported file") != std::string::npos);
    Decoder itself;
    CHECK(itself.started_by(&session).empty() && itself.rc == DSD_BOOTSTRAP_CONTINUE);
    CHECK(text_at(itself.opts->trunk_scan_lists[0].path) == text_at(targets));
    session.end();

    const auto refused = [&]() {
        const std::string said = words(session.prepare(chosen_list(), host()));
        check_list_back();
        return said;
    };
    const std::string unavailable =
        "The selected target CSV is unavailable. Import it again or select another imported target CSV.";
    list("");
    CHECK(refused() == "Choose a target CSV for this list: import one, or select one you imported before.");
    list(spelled + ".none");
    CHECK(refused() == unavailable);
    list(spelled, R"(,"srcCsvPath":"/no/such/names.csv")");
    CHECK(refused() == "The list's fallback talkgroup or source-alias CSV is missing or invalid.");
    list(spelled);
    /* It is an import of targets by its record alone. */
    put_text(targets + ".rr", "kind = group\nsid = 0\n");
    CHECK(refused() == unavailable);
    put_text(targets + ".rr", "what\n");
    CHECK(refused() == "t.csv cannot be read.");
    CHECK(dsd_remove_file((targets + ".rr").c_str()) == 0);
    CHECK(refused() == unavailable);
    put_text(targets + ".rr", kTargetsRecord);

    /* What will be skipped is told of a scan that starts, not of one that is refused. */
    put_text(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                      "x,nfm-conventional,155000000,,,,,--nfm-bandwidth-hz 12500\n");
    list(spelled, R"(,"bandwidthKhz":8)");
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"-o null"})");
    g_log.clear();
    CHECK(refused().find("The program sets the display") == 0 && g_log.find("Skipped") == std::string::npos);
    put_text(store_file(Store::Settings), "{}");
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    CHECK(g_log.find("Scan list: Skipped at every visit at this bandwidth: Target x") != std::string::npos);
    session.end();

    list(spelled);
    put_text(targets, head + "x,p25-trunk,10000000,map.csv,,,\n");
    put_text(store_file(Store::Settings), R"({"receiver/choice":"{\"kind\":\"airspy\"}"})");
    CHECK(refused().find("A target at 10.000000 MHz is outside the 24 to 1700 MHz an Airspy tunes.") == 0);
    put_text(targets, "no targets\n");
    const std::string said = refused();
    CHECK(!said.empty() && said.find("rejected") == std::string::npos && said != unavailable);
    return finish();
}

/* The files that the decoder opens after its bootstrap stay protected, and no other. */
int
session_scan_used() {
    begin_scan("");
    const auto quoted = [](const std::string& name) { return "\"" + name + "\""; };
    for (const char* const name : {"g.csv", "k.csv", "h.csv", "inner.csv", "other.csv", "listed.csv"}) {
        put_text(import_file(name), "1,2\n");
    }
    put_text(import_file("map.csv"), "channel,frequency_hz,name,mode,options\n1,851012500,One,p25,-k inner.csv\n");
    const auto path = [](const std::string& name) {
        std::string spelled = import_file(name);
        std::replace(spelled.begin(), spelled.end(), '\\', '/');
        return spelled;
    };
    put_text(
        store_file(Store::Systems),
        "["
            + system_with(R"("name":"County","sourceType":"usb","freqMhz":"851.5","decodeFlag":"-ft","trunking":true,)"
                          R"("chanCsvPath":)"
                          + quoted(path("map.csv")) + R"(,"groupCsvPath":)" + quoted(path("g.csv"))
                          + R"(,"decryptionProfileUid":"p")")
            + "]");
    std::string files = profile("p", "p25");
    const std::string compiled = R"("compiled":{)";
    files.insert(files.find(compiled) + compiled.size(), R"("keysHexCsvPath":)" + quoted(path("h.csv")) + ",");
    put_text(store_file(Store::Profiles), "[" + files + "]");
    put_text(store_file(Store::ScanLists),
             "[" + list_with(std::string(R"("entries":[{"uid":"a","kind":"system","systemUid":")") + kSystem + R"("}])")
                 + "]");
    share();
    LibrarySession session(kPatientMs);
    const auto used = [](const std::string& what) {
        const char* const name = what.c_str();
        dsd_file_lock* lock = nullptr;
        CHECK(dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
        const bool answer = dsd_managed_in_use(&name, 1) != 0;
        dsd_file_lock_release(lock);
        return answer;
    };
    const auto starts = [&](const std::vector<std::string>& names) {
        Decoder decoder;
        CHECK(words(session.prepare(chosen_list(), host())).empty() && used(import_file("other.csv")));
        CHECK(decoder.started_by(&session).empty() && decoder.rc == DSD_BOOTSTRAP_CONTINUE);
        for (const std::string& name : names) {
            CHECK(used(import_file(name)));
        }
        CHECK(!used(import_file("other.csv")) && !used(std::string(DSD_MANAGED_PROFILE) + "r9"));
    };
    starts({"map.csv", "inner.csv", "g.csv", "h.csv"});
    CHECK(used(std::string(DSD_MANAGED_PROFILE) + "r1"));
    session.end();
    check_list_back();

    put_text(import_file("t.csv"), "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                                   "x,p25-trunk,851000000,map.csv,,,,-k k.csv\n");
    put_text(import_file("t.csv") + ".rr", kTargetsRecord);
    put_text(store_file(Store::ScanLists),
             "[" + list_with(R"("targetSource":"csv","targetsCsvPath":)" + quoted(path("t.csv"))) + "]");
    starts({"map.csv", "inner.csv", "k.csv"});
    CHECK(!used(import_file("g.csv")));
    session.end();
    return finish();
}

/* A file that a record names from the current folder on is the one that the decoder opens, or nothing starts. */
int
session_scan_meant() {
    begin_scan("");
    const std::string head =
        R"("name":"County","sourceType":"usb","decodeFlag":"-ft","trunking":true,"freqMhz":"851.5",)";
    const std::string here = in_temporary("here");
    const std::string literal = here + "/$DSD_TEST_DRAFT";
    for (const std::string& folder : {here, here + "/real", here + "/real/deep", literal}) {
        CHECK(dsd_mkdir(folder.c_str(), 0700) == 0);
    }
    CHECK(dsd_test_unsetenv("DSD_TEST_DRAFT") == 0);
    for (const std::string& file : {here + "/k.csv", here + "/real/k.csv", literal + "/k.csv"}) {
        put_text(file, "1,1122334455\n");
    }
    const std::string map = "channel,frequency_hz\n1,851012500\n";
    put_text(here + "/map.csv", map);
    /* The profile "p" with the key file @p file, on the system and on a frequency. */
    const auto with_profile = [&](const std::string& file) {
        std::string text = profile("p", "p25");
        const std::string compiled = R"("compiled":{)";
        text.insert(text.find(compiled) + compiled.size(), R"("keysHexCsvPath":")" + file + R"(",)");
        put_text(store_file(Store::Profiles), "[" + text + "]");
    };
    const auto with_system = [&](const std::string& more) {
        put_text(store_file(Store::Systems), "[" + system_with(head + more) + "]");
    };
    const std::string on_system =
        std::string(R"("entries":[{"uid":"a","kind":"system","systemUid":")") + kSystem + R"("}])";
    const std::string on_frequency = R"("entries":[{"uid":"b","kind":"freq","protocol":"p25","freqMhz":"851.0125",)"
                                     R"("decryptionMode":"profile","decryptionProfileUid":"p"}])";
    char before[4096];
    CHECK(dsd_test_getcwd(before, sizeof before) != nullptr);
    share();
    {
        LibrarySession session(kPatientMs);
        const auto said = [&](const std::string& list) {
            put_text(store_file(Store::ScanLists), "[" + list_with(list) + "]");
            const Message message = session.prepare(chosen_list(), host());
            const std::string targets = message.id == MessageId::None ? text_at(targets_file()) : "";
            session.end();
            check_list_back();
            return message.id == MessageId::None ? targets : words(message);
        };
        const std::string unusable =
            "County cannot be scanned: A CSV file is missing or unreadable. Select an existing imported CSV.";

        CHECK(dsd_test_chdir(here.c_str()) == 0);
        with_profile("k.csv");
        with_system(R"("decryptionProfileUid":"p","chanCsvPath":"map.csv")");
        for (const std::string& list : {on_system, on_frequency}) {
            const std::string targets = said(list);
            CHECK(targets.find("/here/k.csv\"") != std::string::npos && targets.find("\"k.csv") == std::string::npos);
        }

        /* A map that is there, and that nobody can look into. */
        put_text("map.csv", map + '\0' + "\n");
        CHECK(said(on_system).find("County cannot be scanned: Scan list rejected: ") == 0);
        put_text("map.csv", map);

        /* The reader refuses a target: which one is told. */
        const std::string wrong = said(R"("entries":[{"uid":"x","kind":"system","systemUid":"no","enabled":false},)"
                                       R"({"uid":"b","kind":"freq","protocol":"p25","freqMhz":"851.0125"},)"
                                       R"({"uid":"a","kind":"freq","protocol":"dmr","freqMhz":"452.5",)"
                                       R"("modulation":"cqpsk"}])");
        CHECK(wrong.find("452.5 MHz cannot be scanned: Scan list rejected: row 3 ") == 0);

        /* The decoder expands what the folder is called. */
        CHECK(dsd_test_chdir(literal.c_str()) == 0);
        with_system(R"("decryptionProfileUid":"p")");
        CHECK(said(on_system) == unusable);
        CHECK(said(on_frequency).find("851.0125 MHz cannot be scanned: A CSV file is missing") == 0);
        with_system(R"("groupCsvPath":"k.csv")");
        CHECK(said(on_system) == unusable);
        with_system("\"gainDb\":1");
        CHECK(said(on_system + R"(,"groupCsvPath":"k.csv")")
              == "A CSV file is missing or unreadable. Select an existing imported CSV.");

#ifndef _WIN32
        /* Before ".." stands a link. */
        CHECK(symlink((here + "/real/deep").c_str(), (here + "/link").c_str()) == 0);
        CHECK(dsd_test_chdir(here.c_str()) == 0);
        with_profile("link/../k.csv");
        with_system(R"("decryptionProfileUid":"p")");
        CHECK(said(on_system) == unusable);
        with_profile("real/../k.csv");
        CHECK(said(on_system).find("/here/k.csv\"") != std::string::npos);
#endif

        /* Half a character in a path of an imported list, without which it would be a file that is there. */
        CHECK(dsd_test_chdir(here.c_str()) == 0);
        const std::string targets = import_file("t.csv");
        put_text(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                          "x,p25-conventional,851000000,,,,\n");
        put_text(targets + ".rr", kTargetsRecord);
        put_text("g.csv", "id,mode,name\n1,A,One\n");
        std::string spelled = targets;
        std::replace(spelled.begin(), spelled.end(), '\\', '/');
        const std::string imported = R"("targetSource":"csv","targetsCsvPath":")" + spelled + "\"";
        CHECK(said(imported + R"(,"groupCsvPath":"g.csv")").find("x,p25-conventional") != std::string::npos);
        CHECK(said(imported + R"(,"groupCsvPath":"g\ud800.csv")")
              == "A CSV file is missing or unreadable. Select an existing imported CSV.");
        CHECK(dsd_test_chdir(before) == 0);
    }
#ifndef _WIN32
    CHECK(dsd_remove_file((here + "/link").c_str()) == 0);
#endif
    CHECK(dsd_remove_tree(here.c_str()) == 0);
    return finish();
}

/* Each refusal has its sentence, and nothing was made or stays taken. */
int
session_scan_refused() {
    begin_scan(kTwoTargets);
    share();
    LibrarySession session(kPatientMs);
    const auto refused = [&](const ChosenScanList& which) {
        const std::string said = words(session.prepare(which, host()));
        CHECK(!said.empty() && !is_there(recordings()));
        check_list_back();
        return said;
    };
    const auto with = [&](const std::string& more) {
        put_text(store_file(Store::ScanLists), "[" + list_with(more) + "]");
        return refused(chosen_list());
    };
    const std::string system = std::string(R"({"uid":"a","kind":"system","systemUid":")") + kSystem + R"(")";
    CHECK(refused(chosen_list("list-2")) == "This was removed meanwhile.");
    CHECK(refused({kOtherMark, wide(kList)}) == "Your lists were replaced. Nothing was changed. Choose again.");
    CHECK(with(std::string(kTwoTargets) + R"(,"isDraft":true)")
          == "This scan list is a draft. Edit and save it before listening.");
    CHECK(with(R"("entries":[{"uid":"a","kind":"system","systemUid":"gone"}])")
          == "Entry number 1 cannot be scanned: A saved system in this list no longer exists.");
    CHECK(with(R"("entries":[)" + system + R"(,"decryptionMode":"profile","decryptionProfileUid":"none"}])")
          == "County cannot be scanned: The decryption profile is missing. Select another profile.");
    CHECK(with(R"("entries":[{"uid":"b","kind":"freq","protocol":"p25","freqMhz":"851.0125","decryptionMode":"what"}])")
          == "851.0125 MHz cannot be scanned: Choose an inherited profile, a selected profile, or no keys for this "
             "entry.");
    CHECK(with(R"("entries":[)" + system + R"(,"dwellMs":7}])")
          == "County cannot be scanned: Dwell and hold must be 250..600000 ms, or 0 to inherit.");
    CHECK(with(R"("entries":[])") == "Enable at least one scan-list entry.");
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"-o null"})");
    CHECK(with(kTwoTargets).find("The program sets the display") == 0);
    put_text(store_file(Store::Settings), "{}");

    /* An avoided system is scanned like any other. */
    put_text(store_file(Store::Systems),
             "[" + system_with(std::string(kWhole) + R"(,"rrSid":1,"rrSiteId":2,"avoidSite":true)") + "]");
    put_text(store_file(Store::ScanLists), "[" + list_with(kTwoTargets) + "]");
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    session.end();

    /* Without a file of its targets there is nothing to scan. */
    (void)dsd_remove_tree(recordings().c_str());
    library_folder_private_answer(-1);
    CHECK(refused(chosen_list()) == "Cannot save the scan-list CSV.");
    library_folder_private_answer(0);

    /* A store that the list needs cannot be read whole; one that it does not need is not asked. */
    const std::string unreadable = "It cannot start: your lists cannot be read now. The log says why.";
    const std::string alone = R"("entries":[{"uid":"b","kind":"freq","protocol":"p25","freqMhz":"851.0125"}])";
    const auto lose = [](Store store) { CHECK(dsd_remove_file(store_file(store).c_str()) == 0); };
    put_text(store_file(Store::Profiles), "{");
    CHECK(refused(chosen_list()) == unreadable);
    lose(Store::Profiles); /* one that is gone is no empty one */
    CHECK(refused(chosen_list()) == unreadable);
    put_text(store_file(Store::Systems), "{");
    put_text(store_file(Store::ScanLists), "[" + list_with(alone) + "]");
    CHECK(session.prepare(chosen_list(), host()).id == MessageId::None);
    session.end();
    (void)dsd_remove_tree(recordings().c_str());
    put_text(store_file(Store::ScanLists), "[" + list_with(kTwoTargets) + "]");
    put_text(store_file(Store::Profiles), "[" + profile("p", "p25") + "]");
    CHECK(refused(chosen_list()) == unreadable);
    lose(Store::Systems);
    CHECK(refused(chosen_list()) == unreadable);
    put_text(store_file(Store::ScanLists), "{");
    CHECK(refused(chosen_list()) == unreadable);
    lose(Store::ScanLists);
    CHECK(refused(chosen_list()) == unreadable);
    return finish();
}

/* What another program changes of all that the list is made from, before it starts. */
int
session_scan_changed() {
    /* As the window saves one: with the field of the targets that it does not use. */
    begin_scan(std::string(kTwoTargets) + R"(,"targetSource":"entries","targetsCsvPath":"")");
    const Peer peer;
    share();
    LibrarySession session(kPatientMs);
    const auto after = [&](Store store, const char* uid, const char* draft) {
        CHECK(session.prepare(chosen_list(), host()).id == MessageId::None && list_is_held());
        CHECK(peer.save(store, uid, draft) == Status::Ok);
        Decoder decoder;
        const std::string said = decoder.started_by(&session);
        CHECK(said.empty() == (decoder.rc == DSD_BOOTSTRAP_CONTINUE));
        if (!said.empty()) {
            check_list_back(); /* before anybody ends it */
        }
        session.end();
        check_list_back();
        return said;
    };
    const std::string changed = "It was changed meanwhile. Start it again.";
    CHECK(after(Store::ScanLists, kList, R"({"lastHeard":7})").empty());
    CHECK(after(Store::ScanLists, kList, R"({"voiceOnly":true})") == changed);
    CHECK(after(Store::Systems, kSystem, R"({"gainDb":3})") == changed);
    CHECK(after(Store::Profiles, "p", R"({"runtimeRef":"r9"})") == changed);
    CHECK(after(Store::Profiles, "q", R"({"runtimeRef":"r8"})").empty());
    CHECK(after(Store::Settings, "", R"({"tuner/ppm":9})") == changed);
    return finish();
}

/* With too little memory at any point it is prepared whole or refused, and nothing stays. */
int
session_scan_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: this build has its own");
    }
    begin_scan(kTwoTargets);
    share();
    LibrarySession session(kPatientMs);
    int refusals = 0;
    bool failed = true;
    for (long nth = 0; failed; nth += 11) {
        Message said;
        const ChosenScanList which = chosen_list();
        const SessionHost program = host();
        failed = short_of_memory(nth, [&]() { said = session.prepare(which, program); });
        CHECK(failed || said.id == MessageId::None);
        CHECK((said.id == MessageId::None) == somebody_uses());
        if (said.id != MessageId::None) {
            ++refusals;
            check_list_back(); /* before anybody ends it */
        }
        session.end();
        check_list_back();
    }
    CHECK(refusals > 10);
    return finish();
}

} // namespace library_checks
