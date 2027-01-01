// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A session on a system of the library or on a config, up to the decoder's own bootstrap, and everything given back. */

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

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_checks.h"
#include "library_folder.h"
#include "stored_record_checks.h"
#include "test_env.h"

namespace library_checks {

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
    put_text(store_file(Store::Settings), "{}");
    put_text(store_file(Store::Profiles), "{");
    CHECK(with(sound + R"("decryptionProfileUid":"p")") == unreadable);
    put_text(store_file(Store::Systems), "{");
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

} // namespace library_checks
