// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * RUNTIME_START_POLICY: what a start takes of a config file (dsd_runtime_bootstrap_as()). A typed one what its command
 * line and DSD_NEO_CONFIG say, a listed config its own file whole or nothing, a start from the shared library nothing.
 * And config_entries(), the list of configs to start from. Every file is in a folder of the test's own, HOME too.
 */

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/config_files.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <string>
#include <vector>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

namespace {

void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __FILE__, __LINE__, #condition)

/* ---- Files ---- */

std::string g_dir;
std::string g_log;

void
keep_log(dsd_neo_log_level_t /*level*/, const char* text, void* /*ctx*/) {
    g_log += text;
}

/* How often the log has @p text. */
int
times_logged(const std::string& text) {
    int count = 0;
    for (std::size_t at = g_log.find(text); at != std::string::npos; at = g_log.find(text, at + 1)) {
        ++count;
    }
    return count;
}

std::string
at(const std::string& name) {
    char path[DSD_TEST_PATH_MAX] = {};
    CHECK(dsd_test_path_join(path, sizeof path, g_dir.c_str(), name.c_str()) == 0);
    return path;
}

void
put(const std::string& path, const std::string& text) {
    FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
}

void
take(const std::string& path) {
    CHECK(dsd_remove_file(path.c_str()) == 0);
}

void
name_config(const std::string& path) {
    CHECK((path.empty() ? dsd_test_unsetenv("DSD_NEO_CONFIG") : dsd_test_setenv("DSD_NEO_CONFIG", path.c_str(), 1))
          == 0);
}

/* A config that sets much of what a start from elsewhere must not have. */
const char kMuch[] = "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\nrtl_gain = 31\nrtl_ppm = -3\nrtl_sql = -55\n"
                     "auto_ppm = true\n[output]\nbackend = \"null\"\n[mode]\ndecode = \"dmr\"\n"
                     "[trunking]\nenabled = true\ntune_enc_calls = false\n[radioreference]\nusername = \"tester\"\n"
                     "[recording]\nrdio_system_id = 77\n[analog]\nnfm_bandwidth_hz = 11000\n"
                     "[profile.car]\ninput.rtl_gain = 7\n";

/* ---- A start ---- */

struct Session {
    dsd_opts* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    int rc = -1;
    int exit_code = -1;

    Session() {
        CHECK(opts != nullptr && state != nullptr);
        initOpts(opts);
        initState(state);
    }

    ~Session() {
        freeState(state);
        std::free(state);
        freeOpts(opts);
        std::free(opts);
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    void
    start(const dsd_start_policy* policy, std::vector<std::string> args) {
        args.insert(args.begin(), "dsd-neo");
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (std::string& arg : args) {
            argv.push_back(&arg[0]);
        }
        argv.push_back(nullptr);
        g_log.clear();
        rc = dsd_runtime_bootstrap_as(policy, static_cast<int>(args.size()), argv.data(), opts, state, nullptr,
                                      &exit_code);
        opts->symbol_out_file_creation_time = 0; /* the second it began in */
    }

    bool
    refused_with(const std::string& text) const {
        return rc == DSD_BOOTSTRAP_ERROR && exit_code == 1 && g_log.find(text) != std::string::npos;
    }

    bool
    never_saves() const {
        return state->config_autosave_enabled == 0 && state->config_autosave_off_session == 1;
    }
};

const dsd_start_policy kTyped = {DSD_START_TYPED, nullptr, nullptr};
const dsd_start_policy kLibrary = {DSD_START_LIBRARY, nullptr, nullptr};

/* What a program adds by itself. */
std::vector<std::string>
program_args() {
    return {"--frontend", "none", "-o", "null"};
}

std::vector<std::string>
system_args() {
    return {"--frontend", "none", "-i", "rtl:0:451.0125M:20:0:48", "-o", "null", "-fs"};
}

/* Byte for byte: both blocks were zeroed before their start. */
bool
same_options(const Session& a, const Session& b) {
    const auto* one = reinterpret_cast<const unsigned char*>(a.opts);
    const auto* other = reinterpret_cast<const unsigned char*>(b.opts);
    return std::equal(one, one + sizeof(dsd_opts), other);
}

/* A typed start is as it was: DSD_NEO_CONFIG or --config is loaded and is what the session saves into. */
void
check_typed() {
    const std::string config = at("typed.ini");
    put(config, kMuch);
    name_config(config);
    Session named;
    named.start(nullptr, {"-N"});
    CHECK(named.rc == DSD_BOOTSTRAP_CONTINUE && named.opts->rtlsdr_ppm_error == 0 && named.opts->trunk_enable == 1);
    CHECK(named.opts->rdio_system_id == 77 && named.state->config_autosave_enabled == 1);
    CHECK(named.state->config_autosave_path == config && named.state->config_autosave_off_session == 0);
    name_config("");
    Session given;
    given.start(&kTyped, {"--config", config, "-N"});
    CHECK(given.rc == DSD_BOOTSTRAP_CONTINUE && same_options(named, given));
    CHECK(given.state->config_autosave_enabled == 1 && given.state->config_autosave_path == config);
    Session shortcut;
    shortcut.start(&kTyped, {config});
    CHECK(shortcut.rc == DSD_BOOTSTRAP_CONTINUE && shortcut.opts->rdio_system_id == 77);

    /* The public function is the same thing. */
    Session plain;
    std::string words[] = {"dsd-neo", "--config", config, "-N"};
    char* argv[] = {&words[0][0], &words[1][0], &words[2][0], &words[3][0], nullptr};
    CHECK(dsd_runtime_bootstrap(4, argv, plain.opts, plain.state, nullptr, nullptr) == DSD_BOOTSTRAP_CONTINUE);
    plain.opts->symbol_out_file_creation_time = 0;
    CHECK(same_options(given, plain) && plain.state->config_autosave_enabled == 1);

    /* One that is not there does not stop it, and the session would make it. */
    Session missing;
    missing.start(&kTyped, {"--config", at("none.ini"), "-N"});
    CHECK(missing.rc == DSD_BOOTSTRAP_CONTINUE && missing.state->config_autosave_enabled == 1);
    take(config);
}

std::string
text_of(const std::string& path) {
    std::string text(8192, '\0');
    FILE* const fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    CHECK(fp != nullptr);
    text.resize(std::fread(&text[0], 1, text.size(), fp));
    CHECK(std::fclose(fp) == 0);
    return text;
}

/* What the menu's saves do in @p session: every file that is there stays as it is, @p path among them, however it is
   named, and the default one away. A new file is written, once. */
void
check_saves(const Session& session, const std::string& path) {
    const std::string usual = dsd_user_config_default_path();
    const std::string elsewhere = at("saved.ini");
    std::vector<std::string> kept = {usual};
    if (!path.empty()) {
        CHECK(dsd_test_setenv("START_POLICY_FOLDER", g_dir.c_str(), 1) == 0);
        kept.insert(kept.end(), {path, "$START_POLICY_FOLDER" + path.substr(g_dir.size())});
    }
    const std::string before = path.empty() ? "" : text_of(path);
    for (const std::string& name : kept) {
        for (const int adopt : {0, 1}) {
            CHECK(dsd_app_config_save(name.c_str(), session.opts, session.state, adopt) == DSD_APP_CONFIG_SAVE_KEPT);
        }
    }
    CHECK(dsd_path_exists_nofollow(usual.c_str()) == 0 && (path.empty() || text_of(path) == before));
    CHECK(dsd_app_config_save(elsewhere.c_str(), session.opts, session.state, 0) == 0);
    const std::string first = text_of(elsewhere);
    CHECK(dsd_app_config_save(elsewhere.c_str(), session.opts, session.state, 0) == DSD_APP_CONFIG_SAVE_KEPT);
    CHECK(text_of(elsewhere) == first);
    /* Where nobody can tell what is there, nothing is written. */
    const std::string untold = std::string("~/") + std::string(3000, 'x');
    CHECK(dsd_app_config_save(untold.c_str(), session.opts, session.state, 0) == DSD_APP_CONFIG_SAVE_KEPT);
    take(elsewhere);
}

/* Nothing of any config is in a start from the library, wherever one is, and whatever another session before it had. */
void
check_library() {
    Session bare;
    bare.start(&kLibrary, system_args());
    CHECK(bare.rc == DSD_BOOTSTRAP_CONTINUE && bare.never_saves() && bare.state->config_autosave_path[0] == '\0');
    check_saves(bare, "");

    const std::string named = at("named.ini");
    put(named, kMuch);
    put(dsd_user_config_default_path(), kMuch);
    name_config(named);
    const dsd_start_policy listed = {DSD_START_LISTED_CONFIG, named.c_str(), "car"};
    Session before;
    before.start(&listed, program_args());
    CHECK(before.rc == DSD_BOOTSTRAP_CONTINUE && before.opts->rdio_system_id == 77);
    Session beside;
    beside.start(&kLibrary, system_args());
    CHECK(beside.rc == DSD_BOOTSTRAP_CONTINUE && same_options(bare, beside));
    CHECK(beside.never_saves() && beside.state->config_autosave_path[0] == '\0');
    const char* const kept = std::getenv("DSD_NEO_CONFIG");
    CHECK(kept != nullptr && named == kept);

    /* The same arguments, typed, have it: so there was something to keep out. */
    Session typed;
    typed.start(&kTyped, system_args());
    CHECK(typed.rc == DSD_BOOTSTRAP_CONTINUE && !same_options(bare, typed) && typed.opts->rdio_system_id == 77);
    CHECK(typed.state->config_autosave_off_session == 0 && typed.state->config_autosave_enabled == 1);

    /* A name that is too long for a typed start is nobody's here. */
    name_config(std::string(1500, 'x'));
    Session too_long;
    too_long.start(&kLibrary, system_args());
    CHECK(too_long.rc == DSD_BOOTSTRAP_CONTINUE && same_options(bare, too_long));
    name_config("");
    take(named);
    take(dsd_user_config_default_path());
}

/* The options that name a config, look at one or ask, in a start that nobody typed. */
void
check_own_options() {
    const std::string config = at("own.ini");
    put(config, kMuch);
    const dsd_start_policy listed = {DSD_START_LISTED_CONFIG, config.c_str(), nullptr};
    const std::vector<std::vector<std::string>> own = {
        {"--config"},        {"--config", config},       {"--profile", "car"},    {"--no-config"},
        {"--strict-config"}, {"--print-config"},         {"--validate-config"},   {"--validate-config", config},
        {"--list-profiles"}, {"--dump-config-template"}, {"--interactive-setup"},
    };
    for (const dsd_start_policy& policy : {kLibrary, listed}) {
        for (const std::vector<std::string>& options : own) {
            std::vector<std::string> args = system_args();
            args.insert(args.end(), options.begin(), options.end());
            Session session;
            session.start(&policy, args);
            CHECK(session.refused_with(options[0] + " is for a command line only"));
            CHECK(session.never_saves() && session.opts->rdio_system_id != 77);
        }
        /* As the value of another option it is none. */
        std::vector<std::string> args = program_args();
        args.insert(args.end(), {"--rdio-api-key", "--print-config"});
        Session value;
        value.start(&policy, args);
        CHECK(value.rc == DSD_BOOTSTRAP_CONTINUE);
        Session file;
        file.start(&policy, {config});
        CHECK(file.rc == DSD_BOOTSTRAP_ERROR);
    }
    take(config);
}

/* A listed config is there with all of it, and the session does not save into it. */
void
check_listed() {
    const std::string config = at("lis\xC3\xA9.ini");
    const std::string other = at("other.ini");
    put(config, kMuch);
    put(other, "[recording]\nrdio_system_id = 5\n");
    name_config(other);
    dsd_start_policy listed = {DSD_START_LISTED_CONFIG, config.c_str(), nullptr};
    Session plain;
    plain.start(&listed, program_args());
    CHECK(plain.rc == DSD_BOOTSTRAP_CONTINUE && plain.never_saves() && plain.opts->rdio_system_id == 77);
    CHECK(plain.state->config_autosave_path == config);
    CHECK(std::strstr(plain.opts->audio_in_dev, ":31:") != nullptr);
    /* The program's own options leave its trunking alone; a typed line with them does not. */
    CHECK(plain.opts->trunk_enable == 1 && std::strcmp(plain.opts->audio_out_dev, "null") == 0);
    std::vector<std::string> args = program_args();
    args.insert(args.end(), {"--config", config});
    Session typed;
    typed.start(&kTyped, args);
    CHECK(typed.rc == DSD_BOOTSTRAP_CONTINUE && typed.opts->trunk_enable == 0);
    typed.opts->trunk_enable = 1;
    CHECK(same_options(plain, typed));

    check_saves(plain, config);
    /* A typed session writes both, as it is asked. */
    const std::string usual = dsd_user_config_default_path();
    CHECK(dsd_app_config_save(config.c_str(), typed.opts, typed.state, 0) == 0 && text_of(config) != kMuch);
    CHECK(dsd_app_config_save(usual.c_str(), typed.opts, typed.state, 0) == 0);
    take(usual);
    put(config, kMuch);

    listed.config_profile = "car";
    Session profile;
    profile.start(&listed, program_args());
    CHECK(profile.rc == DSD_BOOTSTRAP_CONTINUE && profile.never_saves());
    CHECK(std::strstr(profile.opts->audio_in_dev, ":7:") != nullptr && profile.opts->trunk_enable == 1);

    /* The next start on the same state is typed: it saves again. */
    profile.start(&kTyped, {"--config", config, "-N"});
    CHECK(profile.rc == DSD_BOOTSTRAP_CONTINUE && profile.state->config_autosave_enabled == 1);
    CHECK(profile.state->config_autosave_off_session == 0 && profile.state->config_start_kind == 0);
    name_config("");
    take(config);
    take(other);
}

/* What a listed config refuses a start for, and what the list says of it. */
void
check_refused() {
    const std::string config = at("bad.ini");
    const std::string input = "[recording]\nrdio_system_id = 77\n[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n";

    const struct {
        const char* why;
        std::string text;
    } cases[] = {
        {"a file that it includes cannot be used", "include = \"none.ini\"\n" + input},
        {"its version is not 1", "version = 2\n" + input},
        {"an if_ key in it needs source", input + "if_hz = 12000\n"},
        {"a text in it is too long or cannot be used",
         "[recording]\nrdio_system_id = 77\n[input]\nsource = \"rtltcp\"\nrtltcp_host = \"" + std::string(300, 'h')
             + "\"\n"},
    };

    const dsd_start_policy listed = {DSD_START_LISTED_CONFIG, config.c_str(), nullptr};
    name_config(config);
    const auto check = [&listed](const char* why) {
        Session session;
        session.start(&listed, program_args());
        CHECK(session.refused_with(std::string("Config not loaded (") + why) && session.never_saves());
        CHECK(session.opts->rdio_system_id != 77 && std::strncmp(session.opts->audio_in_dev, "rtl", 3) != 0);
        const std::vector<dsd_session::ConfigEntry> entries = dsd_session::config_entries();
        CHECK(entries.size() == 1 && entries[0].refusal.find(why) == 0 && entries[0].profile.empty());
    };
    for (const auto& c : cases) {
        put(config, c.text);
        check(c.why);
    }
    take(config);
    check("the file is not there");
    CHECK(dsd_path_exists_nofollow(config.c_str()) == 0); /* and none is made */
    CHECK(dsd_mkdir(config.c_str(), 0700) == 0);
    check("the file cannot be opened");
    CHECK(dsd_rmdir(config.c_str()) == 0);

    put(config, input);
    Session sound;
    sound.start(&listed, program_args()); /* so that there was something to keep out above */
    CHECK(sound.rc == DSD_BOOTSTRAP_CONTINUE && sound.opts->rdio_system_id == 77);
    CHECK(std::strncmp(sound.opts->audio_in_dev, "rtl", 3) == 0);
    for (const char* profile : {"none", "an-odd-name]"}) {
        const dsd_start_policy missing = {DSD_START_LISTED_CONFIG, config.c_str(), profile};
        Session session;
        session.start(&missing, program_args());
        CHECK(session.refused_with("it has no such profile"));
    }
    for (const std::string& path : {std::string(), std::string(1500, 'x')}) {
        const dsd_start_policy odd = {DSD_START_LISTED_CONFIG, path.c_str(), nullptr};
        Session session;
        session.start(&odd, program_args());
        CHECK(session.rc == DSD_BOOTSTRAP_ERROR && session.exit_code == 1 && session.never_saves());
    }
    const dsd_start_policy nothing = {DSD_START_LISTED_CONFIG, nullptr, nullptr};
    Session session;
    session.start(&nothing, program_args());
    CHECK(session.rc == DSD_BOOTSTRAP_ERROR);
    name_config("");
    take(config);
}

/* ---- The list ---- */

std::string
shown(const std::vector<dsd_session::ConfigEntry>& entries) {
    std::string out;
    for (const dsd_session::ConfigEntry& entry : entries) {
        out += '[' + entry.profile + ' ' + std::to_string(static_cast<int>(entry.source)) + ' '
               + std::to_string(static_cast<int>(entry.mode)) + ' ' + entry.refusal + ']';
    }
    return out;
}

std::string
of(const char* profile, dsdneoUserInputSource source, dsdneoUserDecodeMode mode) {
    return std::string("[") + profile + ' ' + std::to_string(static_cast<int>(source)) + ' '
           + std::to_string(static_cast<int>(mode)) + " ]";
}

void
check_entries() {
    const std::string usual = dsd_user_config_default_path();
    CHECK(dsd_session::config_entries().empty()); /* no file */
    put(usual, "[recording]\nrdio_system_id = 5\n[profile.quiet]\nrecording.rdio_system_id = 6\n");
    CHECK(dsd_session::config_entries().empty()); /* one that starts nothing */
    put(usual, "[recording]\nrdio_system_id = 5\n[profile.quiet]\nrecording.rdio_system_id = 6\n"
               "[profile.Base]\ninput.source = \"rtl\"\ninput.rtl_freq = \"145M\"\n[profile.talk]\nmode.decode = "
               "\"dmr\"\n[profile.BASE]\n"
               "mode.decode = \"nxdn48\"\n");
    std::vector<dsd_session::ConfigEntry> entries = dsd_session::config_entries();
    CHECK(shown(entries)
          == of("Base", DSDCFG_INPUT_RTL, DSDCFG_MODE_NXDN48) + of("talk", DSDCFG_INPUT_UNSET, DSDCFG_MODE_DMR));
    CHECK(entries[0].path == usual);

    /* The named file goes before the usual one. */
    const std::string named = at("named.ini");
    put(named, "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"192.0.2.1\"\n[output]\nbackend = \"pulse\"\n"
               "[profile.car]\nmode.decode = \"dmr\"\noutput.backend = \"null\"\n");
    name_config(named);
    entries = dsd_session::config_entries();
    CHECK(shown(entries)
          == of("", DSDCFG_INPUT_RTLTCP, DSDCFG_MODE_UNSET) + of("car", DSDCFG_INPUT_RTLTCP, DSDCFG_MODE_DMR));
    CHECK(entries[1].path == named && !entries[0].silent && entries[1].silent);
    const dsd_start_policy listed = {DSD_START_LISTED_CONFIG, entries[1].path.c_str(), entries[1].profile.c_str()};
    Session session;
    session.start(&listed, program_args());
    CHECK(session.rc == DSD_BOOTSTRAP_CONTINUE && session.opts->frame_dmr == 1);

    /* An input without what it takes to open one is none. */
    put(named, "[input]\nsource = \"rtltcp\"\n[profile.car]\nmode.decode = \"dmr\"\n");
    CHECK(shown(dsd_session::config_entries()) == of("car", DSDCFG_INPUT_UNSET, DSDCFG_MODE_DMR));

    /* What is wrong in the file is logged once, however often it is read, and so is what one profile has alone; the next
       list says it again. */
    put(named, "[analog]\nnfm_bandwidth_hz = \"wide\"\n[profile.a]\nmode.decode = \"dmr\"\n[profile.b]\nmode.decode = "
               "\"dmr\"\n[profile.c]\nanalog.nfm_bandwidth_hz = \"narrow\"\nmode.decode = \"dmr\"\n");
    for (int i = 0; i < 2; ++i) {
        g_log.clear();
        CHECK(dsd_session::config_entries().size() == 3);
        CHECK(times_logged("\"wide\"") == 1 && times_logged("\"narrow\"") == 1);
    }

    /* Paths are expanded as the next start does, not as this session has set something, which stays for it. */
    put(named, "include = \"$START_POLICY_PART.ini\"\n");
    put(at("next.ini"), "[mode]\ndecode = \"dmr\"\n");
    CHECK(dsd_test_setenv("START_POLICY_PART", "next", 1) == 0);
    CHECK(dsd_env_set(DSD_ENV_LAYER_SESSION, "START_POLICY_PART", "now") == 0);
    CHECK(shown(dsd_session::config_entries()) == of("", DSDCFG_INPUT_UNSET, DSDCFG_MODE_DMR));
    char expanded[64] = {};
    CHECK(dsd_config_expand_path("$START_POLICY_PART", expanded, sizeof expanded) == 0);
    CHECK(std::strcmp(expanded, "now") == 0);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    take(at("next.ini"));

    /* More profiles than any list has room for at first, with the longest names. */
    std::string many = "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n";
    for (int i = 0; i < 300; ++i) {
        std::string name = std::to_string(i);
        name.insert(0, 55 - name.size(), 'p');
        many += "[profile." + name + "]\ninput.rtl_gain = 5\n";
    }
    put(named, many);
    entries = dsd_session::config_entries();
    CHECK(entries.size() == 301 && entries[300].profile.size() == 55 && entries[300].profile.substr(52) == "299");

    /* A path that no session has room for is said, not cut. */
    const std::string stem = at("");
    std::string long_path = stem;
    while (long_path.size() < 1100) {
        long_path += "./";
    }
    name_config(long_path + "named.ini");
    entries = dsd_session::config_entries();
    CHECK(entries.size() == 1 && entries[0].refusal == "its path is too long");
    CHECK(entries[0].path == long_path + "named.ini");
    name_config(long_path + "none.ini"); /* the start says that first, too */
    CHECK(dsd_session::config_entries()[0].refusal == "its path is too long");
    name_config("");
    take(named);
    take(usual);
}

} // namespace

int
main() {
    char dir[DSD_TEST_PATH_MAX] = {};
    CHECK(dsd_test_mkdtemp(dir, sizeof dir, "dsd_neo_start_policy") != nullptr);
    g_dir = dir;
    CHECK(dsd_test_isolate_env(dir) == 0); /* before anything asks where the user's config is */
    const std::string folder = dsd_user_config_default_path();
    CHECK(folder.compare(0, g_dir.size(), g_dir) == 0);
    const std::string home = folder.substr(0, folder.find_last_of("/\\"));
    CHECK(dsd_mkdir(home.c_str(), 0700) == 0);
    dsd_neo_log_set_tap(keep_log, nullptr);
    check_typed();
    check_library();
    check_own_options();
    check_listed();
    check_refused();
    check_entries();
    dsd_neo_log_set_tap(nullptr, nullptr);
    CHECK(dsd_rmdir(home.c_str()) == 0 && dsd_test_rmdir(dir) == 0);
    return 0;
}
