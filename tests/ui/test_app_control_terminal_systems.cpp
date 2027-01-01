// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * APP_CONTROL_TERMINAL_SYSTEMS: the terminal's RadioReference imports as saved systems (terminal_systems.h). What each
 * field of a record is made from, what each kind of config.ini gives, why an import stays a file, and that a start of
 * the system runs what "Use this system" runs in the terminal on the same import and the same config.ini.
 *
 * Imports are real files beside their records, listed as the programs list them. All names, ids and frequencies are
 * made up.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "commands_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_folder.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "terminal_systems.h"
#include "test_env.h"
#include "text_rules.h"
#include "withheld_file.h"

/* Where this program can replace operator new. Not with MSVC, and not under the thread sanitizer, which with Clang
   links operators of its own into the program. */
#if defined(_MSC_VER) || defined(__SANITIZE_THREAD__)
#define REPLACES_NEW 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REPLACES_NEW 0
#endif
#endif
#ifndef REPLACES_NEW
#define REPLACES_NEW 1
#endif

namespace {

/* What is looked for in memory that is given back, as bytes and as UTF-16; nothing while the first is empty. */
std::string g_secret;
std::u16string g_secret_units;
int g_secret_freed;

} // namespace

#if REPLACES_NEW
namespace {

/* Before each block, how large it is; as much as keeps a block aligned. */
constexpr std::size_t kHeader = 32;

void
look_and_free(void* storage) {
    if (storage == nullptr) {
        return;
    }
    char* const block = static_cast<char*>(storage) - kHeader;
    std::size_t size = 0;
    DSD_MEMCPY(&size, block, sizeof size);
    if (!g_secret.empty()) {
        const char* const begin = static_cast<const char*>(storage);
        const char* const end = begin + size;
        const char* const units = reinterpret_cast<const char*>(g_secret_units.data());
        const bool found = std::search(begin, end, g_secret.begin(), g_secret.end()) != end
                           || std::search(begin, end, units, units + g_secret_units.size() * sizeof(char16_t)) != end;
        g_secret_freed += found ? 1 : 0;
    }
    std::free(block);
}

} // namespace

/* Never inlined: seen from a caller, free() for what some other operator new gave would look like a mistake. */
#define REPLACED_OPERATOR __attribute__((noinline))

REPLACED_OPERATOR void*
operator new(std::size_t size) {
    char* const block = static_cast<char*>(std::calloc(1, size + kHeader));
    if (block == nullptr) {
        throw std::bad_alloc();
    }
    DSD_MEMCPY(block, &size, sizeof size);
    return block + kHeader;
}

REPLACED_OPERATOR void
operator delete(void* storage) noexcept {
    look_and_free(storage);
}

REPLACED_OPERATOR void
operator delete(void* storage, std::size_t /*size*/) noexcept {
    look_and_free(storage);
}
#endif

using dsd_library::Fields;
using dsd_library::Row;
using dsd_library::StaysFile;
using dsd_library::terminal_systems;
using dsd_library::TerminalSystems;
using dsd_library::Text;

namespace {

/* ---- The files ---- */

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

/* @p name in the folder that the programs share. */
std::string
in_dir(const std::string& name) {
    return std::string(library_folder_config()) + SEP + name;
}

std::string
import_path(const std::string& name) {
    return in_dir("imports" SEP + name);
}

void
write_file(const std::string& path, const std::string& text) {
    FILE* fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr);
    CHECK(std::fwrite(text.data(), 1, text.size(), fp) == text.size());
    CHECK(std::fclose(fp) == 0);
}

void
put_import(const std::string& name, const std::string& text, const std::string& record) {
    write_file(import_path(name), text);
    write_file(import_path(name) + ".rr", record);
}

/* Everything in `imports` goes, which says that nobody has a file of it open: that is an error on Windows. */
int
remove_one(const char* name, void* /*user*/) {
    CHECK(dsd_remove_file(import_path(name).c_str()) == 0);
    return 0;
}

void
clear_imports() {
    library_folder_empty(import_path("sub").c_str());
    CHECK(dsd_dir_list(import_path("").c_str(), remove_one, nullptr) == 0);
}

/* The file of the default path, or none. */
void
set_config(const std::string& text) {
    write_file(dsd_user_config_default_path(), text);
}

void
remove_config() {
    CHECK(dsd_remove_file(dsd_user_config_default_path()) == 0);
}

struct Listed {
    dsd_app_import_list list = {};

    Listed() { CHECK(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_READ); }

    ~Listed() { dsd_app_import_list_free(&list); }

    Listed(const Listed&) = delete;
    Listed& operator=(const Listed&) = delete;
};

TerminalSystems
converted() {
    const Listed imports;
    return terminal_systems(imports.list);
}

std::string
text_in(const Fields& fields, const char16_t* key) {
    return dsd_session::c_text(text_of(value_in(fields, key)));
}

bool
has(const Fields& fields, const char16_t* key) {
    return fields.count(key) != 0;
}

std::size_t
all_staying(const TerminalSystems& all) {
    std::size_t count = 0;
    for (const std::size_t some : all.staying) {
        count += some;
    }
    return count;
}

/* ---- Plans as an import makes them ---- */

struct PlanFree {
    void
    operator()(dsd_rr_import_plan* plan) const {
        dsd_rr_import_plan_free(plan);
        delete plan;
    }
};

using Plan = std::unique_ptr<dsd_rr_import_plan, PlanFree>;

struct Shape {
    const char* name;
    dsd_rr_protocol protocol;
    int sites;
    int simulcast;
    int esk;
    /* 0: no talkgroup list. */
    int policy;
};

/* Each site has a control or output frequency and a second one with a channel number. */
Plan
plan_of(const Shape& shape) {
    dsd_rr_system_info info;
    DSD_MEMSET(&info, 0, sizeof info);
    DSD_SNPRINTF(info.name, sizeof info.name, "%s", shape.name);
    info.protocol = shape.protocol;
    info.supported = 1;
    info.conventional = dsd_rr_protocol_is_conventional(shape.protocol);
    info.trunked = dsd_rr_protocol_is_trunked(shape.protocol);

    const std::size_t count = static_cast<std::size_t>(shape.sites);
    std::vector<std::array<dsd_rr_site_freq, 2>> freqs(count);
    std::vector<dsd_rr_site> sites(count);
    std::vector<std::size_t> selected(count);
    for (std::size_t i = 0; i < count; ++i) {
        DSD_MEMSET(freqs[i].data(), 0, sizeof freqs[i]);
        DSD_MEMSET(&sites[i], 0, sizeof sites[i]);
        for (std::size_t k = 0; k < 2; ++k) {
            freqs[i][k].freq_hz = 451012500LL + static_cast<long long>(i) * 100000 + static_cast<long long>(k) * 25000;
            freqs[i][k].lcn = static_cast<int>(k) + 1;
            DSD_SNPRINTF(freqs[i][k].ch_id, sizeof freqs[i][k].ch_id, "%d", static_cast<int>(k) + 1);
            freqs[i][k].is_control = k == 0 ? 1 : 0;
        }
        sites[i].site_db_id = 4100 + static_cast<int>(i);
        sites[i].site_number = static_cast<int>(i) + 1;
        DSD_SNPRINTF(sites[i].descr, sizeof sites[i].descr, "Site %c", static_cast<char>('A' + i));
        sites[i].freqs = freqs[i].data();
        sites[i].freq_count = 2;
        selected[i] = i;
    }

    std::array<dsd_rr_talkgroup, 3> groups;
    DSD_MEMSET(groups.data(), 0, sizeof groups);
    for (std::size_t i = 0; i < groups.size(); ++i) { /* clear, partly and fully encrypted */
        groups[i].tg_dec = 101U + static_cast<unsigned>(i);
        groups[i].tg_dec_valid = 1;
        groups[i].enc = static_cast<int>(i);
        DSD_SNPRINTF(groups[i].alpha_tag, sizeof groups[i].alpha_tag, "Group %d", static_cast<int>(i));
        DSD_SNPRINTF(groups[i].mode, sizeof groups[i].mode, "D");
    }

    dsd_rr_import_options options = {shape.simulcast, shape.esk, shape.policy == DSD_RR_TG_EXCLUDE_FULL ? 0 : 1,
                                     static_cast<dsd_rr_encrypted_tg_policy>(shape.policy)};
    Plan plan(new dsd_rr_import_plan());
    CHECK(dsd_rr_import_plan_build(&info, sites.data(), sites.size(), selected.data(), selected.size(), groups.data(),
                                   shape.policy != 0 ? groups.size() : 0U, &options, plan.get())
          == 0);
    if (plan->ok == 0) {
        DSD_FPRINTF(stderr, "%s: %s\n", shape.name, plan->blocked_reason);
    }
    CHECK(plan->ok != 0);
    return plan;
}

/* Puts the files of @p plan in, as the terminal's import does. */
void
put_plan(const Shape& shape, const dsd_rr_import_plan& plan, int sid) {
    const std::string stem = std::string(shape.name) + " - " + plan.site_label;
    for (const char* kind : {"group", "chan"}) {
        const bool chan = std::strcmp(kind, "chan") == 0;
        const char* text = chan ? plan.chan_csv_text : plan.group_csv_text;
        if (text == nullptr) {
            continue;
        }
        dsd_import_record record;
        DSD_MEMSET(&record, 0, sizeof record);
        DSD_SNPRINTF(record.rr.kind, sizeof record.rr.kind, "%s", kind);
        record.rr.sid = sid;
        record.policy = shape.policy;
        DSD_SNPRINTF(record.rr.system_name, sizeof record.rr.system_name, "%s", shape.name);
        DSD_SNPRINTF(record.rr.site_label, sizeof record.rr.site_label, "%s", plan.site_label);
        dsd_rr_recipe_from_plan(&plan, &record.rr.recipe);
        CHECK(dsd_import_record_set_sites(&record, plan.site_ids) == 0);
        std::array<char, DSD_IMPORT_RECORD_TEXT_MAX> out = {};
        CHECK(dsd_import_record_text(&record, out.data(), out.size()) == 0);
        put_import(stem + ' ' + kind + ".csv", std::string(text, chan ? plan.chan_csv_len : plan.group_csv_len),
                   out.data());
    }
}

/* ---- A session ---- */

struct Session {
    dsd_opts* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));

    Session() {
        CHECK(opts != nullptr && state != nullptr);
        initOpts(opts);
        initState(state);
    }

    ~Session() {
        freeState(state);
        std::free(state);
        std::free(opts);
    }

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};

/* What opening the input makes of the spec, without a receiver. */
void
open_input(Session* session) {
    dsd_opts* const opts = session->opts;
    if (dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev) != 0) {
        CHECK(dsd_normalize_airspy_input_spec(opts) >= 0);
    } else {
        CHECK(dsd_rtl_input_spec_apply(opts) == 1);
    }
    opts->audio_in_type = AUDIO_IN_RTL;
}

/* The terminal with its config.ini, after "Use this system" on @p import (rr_browse_prepare() of rr_panel.c).
   @return The frequency it asks the receiver for. */
std::uint32_t
use_in_terminal(const dsd_app_import_entry* group, const dsd_app_import_entry* chan, Session* session) {
    const std::unique_ptr<dsdneoUserConfig> config(new dsdneoUserConfig());
    CHECK(dsd_user_config_load(dsd_user_config_default_path(), config.get()) == 0);
    dsd_apply_user_config_to_opts(config.get(), session->opts, session->state);
    open_input(session);
    const int sound = session->opts->audio_out_type;
    session->opts->audio_out_type = 9; /* no sound card is opened for the new mode */

    const Plan plan(new dsd_rr_import_plan());
    const dsd_app_import_entry* const any = group != nullptr ? group : chan;
    dsd_app_rr_apply_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    CHECK(dsd_rr_recipe_to_plan(&any->record.rr.recipe, any->record.rr.partial_enc_as_de, plan.get()) == 0);
    CHECK(dsd_app_rr_fill_apply_payload(plan.get(), chan != nullptr ? chan->path : nullptr,
                                        group != nullptr ? group->path : nullptr, &payload)
          == 0);
    dsd_app_frontend_runtime_start(session->opts, session->state);
    CHECK(dsd_app_command_set_rr_apply(&payload) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    CHECK(dsd_app_drain_cmds(session->opts, session->state) == 1);
    session->opts->audio_out_type = sound;
    return payload.tune_hz;
}

/* The decoder with the arguments of a start of the system @p row. */
void
start_system(const Row& row, const dsd_session::StartPrefs& prefs, Session* session) {
    const dsd_session::StartArgs start = build_start(system_input(read_system(row.fields)), prefs);
    CHECK(start.refusal.error == dsd_session::SessionArgsError::None);
    std::vector<std::string> args{"dsd-neo"};
    std::transform(start.args.begin(), start.args.end(), std::back_inserter(args), dsd_session::c_text);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    std::transform(args.begin(), args.end(), std::back_inserter(argv), [](std::string& arg) { return &arg[0]; });
    argv.push_back(nullptr);
    CHECK(dsd_parse_args(static_cast<int>(args.size()), argv.data(), session->opts, session->state, nullptr, nullptr)
          == DSD_PARSE_CONTINUE);
    open_input(session);
}

/* ---- Where the two may differ ---- */

enum class When { Always, Simulcast, AutomaticSquelch };

struct Named {
    const char* name;
    std::size_t at;
    std::size_t size;
    When when;
    int seen;
};

#define NAMED(field, when) {#field, offsetof(dsd_opts, field), sizeof(dsd_opts::field), when, 0}

/* Every other byte of the options is the same. */
Named g_named[] = {
    /* The spec's text; what it says is in the options that opening it sets. The receiver is not moved here, for there
       is none: the frequency is compared with what the terminal asks of it. */
    NAMED(audio_in_dev, When::Always),
    NAMED(rtlsdr_center_freq, When::Always),
    /* That the command line said something. */
    NAMED(trunk_cli_seen, When::Always),
    NAMED(input_cli_seen, When::Always),
    NAMED(rtl_squelch_cli_set, When::Always),
    /* Who chose the bandwidth: a start always states one, though it is the app's. */
    NAMED(rtl_dsp_bw_source, When::Always),
    /* A record has no place for the volume, nor for the level beneath an automatic squelch. */
    NAMED(rtl_volume_multiplier, When::Always),
    NAMED(rtl_squelch_level, When::AutomaticSquelch),
    /* A mode sets the layout of its sound at a start, and leaves it alone in a session. */
    NAMED(pulse_digi_out_channels, When::Always),
    /* The flag of P25 simulcast, "-mq", sets the modulation and leaves every decoder on; the terminal turns on those of
       P25 and DMR alone. */
    NAMED(frame_dstar, When::Simulcast),
    NAMED(frame_x2tdma, When::Simulcast),
    NAMED(frame_nxdn48, When::Simulcast),
    NAMED(frame_nxdn96, When::Simulcast),
    NAMED(frame_provoice, When::Simulcast),
    NAMED(frame_dpmr, When::Simulcast),
    NAMED(frame_ysf, When::Simulcast),
    NAMED(frame_m17, When::Simulcast),
    NAMED(output_name, When::Simulcast),
};

#undef NAMED

/* The bytes after the serial of an Airspy that belong to no field. */
bool
is_padding(std::size_t at) {
    return at >= offsetof(dsd_opts, airspy) + sizeof(dsd_airspy_config::serial)
           && at < offsetof(dsd_opts, airspy) + offsetof(dsd_airspy_config, sample_rate);
}

bool
may_differ(std::size_t at, When also) {
    for (Named& named : g_named) {
        if (at >= named.at && at < named.at + named.size && (named.when == When::Always || named.when == also)) {
            named.seen = 1;
            return true;
        }
    }
    return is_padding(at);
}

/* Whether the two differ at @p at only in how the path of a map or a list is written: a record has '/' also where the
   terminal writes '\\'. */
bool
is_separator(std::size_t at, unsigned char a, unsigned char b) {
#ifdef _WIN32
    const bool chan = at >= offsetof(dsd_opts, chan_in_file)
                      && at < offsetof(dsd_opts, chan_in_file) + sizeof(dsd_opts::chan_in_file);
    const bool group = at >= offsetof(dsd_opts, group_in_file)
                       && at < offsetof(dsd_opts, group_in_file) + sizeof(dsd_opts::group_in_file);
    return (chan || group) && a == '\\' && b == '/';
#else
    (void)at;
    (void)a;
    (void)b;
    return false;
#endif
}

void
check_options(const char* what, const Session& terminal, const Session& system, bool simulcast) {
    const auto* const a = reinterpret_cast<const unsigned char*>(terminal.opts);
    const auto* const b = reinterpret_cast<const unsigned char*>(system.opts);
    const bool automatic = dsd_squelch_mode_is_dynamic(terminal.opts->rtl_squelch_mode) != 0;
    for (std::size_t i = 0; i < sizeof(dsd_opts); ++i) {
        if (a[i] != b[i] && !is_separator(i, a[i], b[i]) && !(simulcast && may_differ(i, When::Simulcast))
            && !(automatic && may_differ(i, When::AutomaticSquelch)) && !may_differ(i, When::Always)) {
            DSD_FPRINTF(stderr, "%s: the options differ at byte %zu: %u and %u\n", what, i, a[i], b[i]);
            std::abort();
        }
    }
}

template <typename T, std::size_t N>
bool
same_array(const T (&a)[N], const T (&b)[N]) {
    return std::equal(std::begin(a), std::end(a), std::begin(b));
}

/* What the decoder starts from besides: the modulation, the EDACS variant, both files. */
void
check_state(const dsd_state* a, const dsd_state* b, std::size_t groups) {
    CHECK(a->rf_mod == b->rf_mod && a->ea_mode == b->ea_mode && a->esk_mask == b->esk_mask);
    CHECK(a->lcn_freq_count == b->lcn_freq_count && same_array(a->trunk_lcn_freq, b->trunk_lcn_freq));
    CHECK(a->trunk_chan_map_used_count == b->trunk_chan_map_used_count);
    CHECK(same_array(a->trunk_chan_map, b->trunk_chan_map));
    CHECK(dsd_tg_policy_entry_count(a) == groups && dsd_tg_policy_entry_count(b) == groups);
    for (std::size_t i = 0; i < groups; ++i) {
        dsd_tg_policy_entry x;
        dsd_tg_policy_entry y;
        DSD_MEMSET(&x, 0, sizeof x);
        DSD_MEMSET(&y, 0, sizeof y);
        CHECK(dsd_tg_policy_entry_at(a, i, &x) == 1 && dsd_tg_policy_entry_at(b, i, &y) == 1);
        CHECK(x.id_start == y.id_start && x.id_end == y.id_end && std::strcmp(x.mode, y.mode) == 0
              && std::strcmp(x.name, y.name) == 0 && x.audio == y.audio && x.record == y.record);
    }
}

/* ---- The cases ---- */

const char kP25[] = "protocol = p25\ntune_hz = 851012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 0\n";

std::string
record(const char* kind, int sid, const char* site_ids, const char* system, const char* label, const char* recipe) {
    return std::string("kind = ") + kind + "\nsid = " + std::to_string(sid) + "\nsite_ids = " + site_ids
           + "\npartial_enc_as_de = 1\nsystem_name = " + system + "\nsite_label = " + label + "\n" + recipe;
}

/* The fields of a record that @p keys names and that it has, as they are stored. */
std::string
stored(const Fields& fields, const std::vector<const char16_t*>& keys) {
    std::string out;
    for (const char16_t* key : keys) {
        const auto field = fields.find(key);
        if (field != fields.end()) {
            out += dsd_session::c_text(key) + '=' + std::string(field->second.begin(), field->second.end()) + ' ';
        }
    }
    return out;
}

void
check_text(const std::string& what, const std::string& got, const std::string& want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s:\n got  %s\n want %s\n", what.c_str(), got.c_str(), want.c_str());
        std::abort();
    }
}

/* The path of @p entry as a record has it: with '/' on every system, as the window writes and compares it. */
std::string
stored_path(const dsd_app_import_entry& entry) {
    std::string out = entry.path;
#ifdef _WIN32
    CHECK(out.find('\\') != std::string::npos);
    std::replace(out.begin(), out.end(), '\\', '/');
#endif
    return out;
}

/* The one system that the imports make, and nothing stays a file. */
Fields
only_system() {
    const TerminalSystems all = converted();
    CHECK(all.systems.size() == 1 && all_staying(all) == 0);
    CHECK(all.systems[0].uid.empty() && all.systems[0].mark.empty());
    return all.systems[0].fields;
}

/* The pair "Metro", site "North", with these names and sites. */
void
put_pair(const char* sites_group, const char* sites_chan, const char* system, const char* label) {
    clear_imports();
    put_import("Metro - North group.csv", "DEC,Mode,Name\n", record("group", 7, sites_group, system, label, kP25));
    put_import("Metro - North chan.csv", "ch,freq\n", record("chan", 7, sites_chan, system, label, kP25));
}

/* Each field of a record, from the import. */
void
check_fields() {
    put_pair("41", "41", "Metro", "N\xC3\xB6rth");
    const Fields whole = only_system();
    std::string all;
    for (const auto& field : whole) {
        all += dsd_session::c_text(field.first) + ' ';
    }
    check_text("the fields", all,
               "addedBy chanCsvPath decodeFlag freqMhz groupCsvPath name rrSid rrSiteId siteName sourceType trunking ");
    check_text("a pair",
               stored(whole, {u"name", u"freqMhz", u"decodeFlag", u"trunking", u"rrSid", u"rrSiteId", u"siteName",
                              u"addedBy", u"sourceType"}),
               "name=\"Metro \xE2\x80\x94 N\xC3\xB6rth\" freqMhz=\"851.0125\" decodeFlag=\"-ft -^\" trunking=true "
               "rrSid=7 rrSiteId=41 "
               "siteName=\"N\xC3\xB6rth\" addedBy=\"terminal\" sourceType=\"usb\" ");
    {
        const Listed imports;
        CHECK(imports.list.count == 2);
        check_text("the channel map", text_in(whole, u"chanCsvPath"), stored_path(imports.list.entries[0]));
        check_text("the talkgroup list", text_in(whole, u"groupCsvPath"), stored_path(imports.list.entries[1]));
    }
    CHECK(read_system(whole).is_site());
    CHECK(saved_row_error(system_input(read_system(whole)), dsd_session::StartPrefs()).id
          == dsd_session::MessageId::None);

    /* The site, only with exactly one id, which both files have. */
    const struct {
        const char* group;
        const char* chan;
        bool site;
    } sites[] = {{"41", "41", true},  {"41,42", "41,42", false}, {"0", "0", false},    {"", "", false},
                 {"41", "42", false}, {"41", "", false},         {"41,", "41", false}, {"x", "x", false}};

    for (const auto& s : sites) {
        put_pair(s.group, s.chan, "Metro", "North");
        const Fields fields = only_system();
        CHECK(has(fields, u"rrSiteId") == s.site && has(fields, u"siteName") == s.site);
        check_text(s.group, stored(fields, {u"name", u"rrSid"}), "name=\"Metro \xE2\x80\x94 North\" rrSid=7 ");
    }

    put_pair("41", "41", "Metro", "");
    check_text("no label", stored(only_system(), {u"name", u"siteName"}), "name=\"Metro\" siteName=\"\" ");
    put_pair("41", "41", "", "North");
    check_text("no name", stored(only_system(), {u"name"}), "name=\"Metro - North chan.csv \xE2\x80\x94 North\" ");

    /* One file alone, and one that is no half of a pair. */
    const char* const files[][2] = {
        {"Metro group.csv", "group"}, {"Metro chan.csv", "chan"}, {"\xC3\x96st.csv", "group"}};
    for (const auto& file : files) {
        clear_imports();
        put_import(file[0], "x\n", record(file[1], 7, "41", "Metro", "North", kP25));
        const Fields fields = only_system();
        CHECK(has(fields, u"chanCsvPath") == (std::strcmp(file[1], "chan") == 0));
        CHECK(has(fields, u"groupCsvPath") != has(fields, u"chanCsvPath") && has(fields, u"rrSiteId"));
    }

    /* What only one half of a pair says counts for both. */
    clear_imports();
    put_import("Metro group.csv", "x\n", record("group", 7, "41", "Metro", "North", kP25));
    put_import("Metro chan.csv", "x\n", record("chan", 7, "41", "", "", ""));
    check_text("one half", stored(only_system(), {u"name", u"freqMhz"}),
               "name=\"Metro \xE2\x80\x94 North\" freqMhz=\"851.0125\" ");
}

/* An import that is no system is counted, once, by why. */
void
check_staying() {
    clear_imports();
    const std::string newer = "protocol = hologram\ntune_hz = 851012500\ntrunking = 1\n";
    const std::string too_high = "protocol = p25\ntune_hz = 4294967296\ntrunking = 1\n";
    put_import("Good group.csv", "x\n", record("group", 7, "41", "Good", "", kP25));
    put_import("Files group.csv", "x\n", record("group", 7, "41", "Files", "", ""));
    put_import("Files chan.csv", "x\n", record("chan", 7, "41", "Files", "", ""));
    put_import("Newer group.csv", "x\n", record("group", 7, "41", "Newer", "", newer.c_str()));
    put_import("High group.csv", "x\n", record("group", 7, "41", "High", "", too_high.c_str()));
    put_import("Own.csv", "x\n", record("group", 0, "", "", "", ""));
    put_import("Names.csv", "x\n", "kind = src\nsid = 0\n");
    put_import("Bad.csv", "x\n", "kind = hologram\n");
    write_file(import_path("Gone group.csv.rr"), record("group", 7, "41", "Gone", "", kP25));
    const TerminalSystems all = converted();
    CHECK(all.systems.size() == 1 && all_staying(all) == 6);
    CHECK(all.staying_for(StaysFile::NoRecipe) == 3 && all.staying_for(StaysFile::OtherKind) == 2
          && all.staying_for(StaysFile::Unreadable) == 1);

    /* The receiver is asked about what would be a system, and about nothing else. */
    set_config("[input]\nsource = \"rtl\"\nrtl_device = 1\n");
    const TerminalSystems without = converted();
    CHECK(without.systems.empty() && all_staying(without) == 7);
    CHECK(without.staying_for(StaysFile::ReceiverNumber) == 1);
    remove_config();

    /* A text would hold another path than this. */
    dsd_app_import_entry entry;
    DSD_MEMSET(&entry, 0, sizeof entry);
    entry.record.rr.sid = 7;
    entry.record.rr.recipe = {1, DSD_RR_PROTO_P25, 851012500LL, 1, 0, 0, 0};
    DSD_SNPRINTF(entry.record.rr.kind, sizeof entry.record.rr.kind, "group");
    DSD_SNPRINTF(entry.path, sizeof entry.path, "/imports/\xFF group.csv");
    const TerminalSystems other = terminal_systems({&entry, 1, 0});
    CHECK(other.systems.empty() && other.staying_for(StaysFile::PathNoText) == 1);

    clear_imports();
    const TerminalSystems none = converted();
    CHECK(none.systems.empty() && all_staying(none) == 0);
}

struct ConfigCase {
    const char* what;
    std::string config;
    /* The receiver's fields, or for none why. */
    std::string fields;
    StaysFile why;
};

const StaysFile kNoReason = StaysFile::OtherKind;

void
check_config(const ConfigCase& c) {
    const TerminalSystems all = converted();
    CHECK(!all.config_unread); /* what is wrong here is so in itself */
    if (c.fields.empty()) {
        if (!all.systems.empty() || all.staying_for(c.why) != 1 || all_staying(all) != 1) {
            DSD_FPRINTF(stderr, "%s: %zu systems\n", c.what, all.systems.size());
            std::abort();
        }
        return;
    }
    CHECK(all.systems.size() == 1);
    check_text(c.what,
               stored(all.systems[0].fields, {u"sourceType", u"rtlSerial", u"host", u"port", u"airspy", u"gainDb",
                                              u"ppm", u"bandwidthKhz", u"radioSettings"}),
               c.fields);
}

/* Each kind of config.ini, one import. */
void
check_receivers() {
    const std::string rtl = "[input]\nsource = \"rtl\"\n";
    const std::string usb = "sourceType=\"usb\" ";
    const std::string first = usb + "rtlSerial=\"\" ";
    const std::string airspy =
        "\"gain_mode\":\"manual\",\"linearity_gain\":\"10\",\"lna_agc\":\"1\",\"lna_gain\":\"1\","
        "\"mixer_agc\":\"0\",\"mixer_gain\":\"5\",\"sample_rate\":\"3000000\","
        "\"sensitivity_gain\":\"10\"";
    const auto squelch = [&first](const char* text) { return first + "radioSettings={\"squelch\":\"" + text + "\"} "; };
    const std::string long_host(200, 'h');
    write_file(in_dir("dsd-neo" SEP "base.ini"), rtl + "rtl_serial = \"FROMBASE\"\n");

    const ConfigCase cases[] = {
        {"empty", "", usb, kNoReason},
        {"no radio", "[input]\nsource = \"pulse\"\nrtl_device = 2\nrtl_gain = 20\nrtl_sql = -50\n", usb, kNoReason},
        {"audio by TCP", "[input]\nsource = \"tcp\"\ntcp_host = \"rig.test\"\n", usb, kNoReason},
        {"no source", "[input]\nrtl_device = 2\nrtl_gain = 20\n", usb, kNoReason},
        {"no device", rtl, first, kNoReason},
        {"index 0", rtl + "rtl_device = 0\n", first, kNoReason},
        {"index 2", rtl + "rtl_device = 2\n", "", StaysFile::ReceiverNumber},
        {"a serial", rtl + "rtl_serial = \"TEST RIG\"\n", usb + "rtlSerial=\"TEST RIG\" ", kNoReason},
        {"a serial of digits and an index", rtl + "rtl_serial = \"0001\"\nrtl_device = 2\n",
         usb + "rtlSerial=\"0001\" ", kNoReason},
        {"a refused serial", rtl + "rtl_serial = \"a:b\"\n", "", StaysFile::ReceiverSerial},
        {"rtl_tcp", "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"rig.test\"\nrtltcp_port = 1299\n",
         "sourceType=\"rtltcp\" host=\"rig.test\" port=1299 ", kNoReason},
        {"rtl_tcp without a port", "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"192.0.2.7\"\n",
         "sourceType=\"rtltcp\" host=\"192.0.2.7\" port=1234 ", kNoReason},
        {"rtl_tcp without a host", "[input]\nsource = \"rtltcp\"\nrtl_gain = 20\n", "", StaysFile::CannotStart},
        {"rtl_tcp with a port that is none",
         "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"rig.test\"\nrtltcp_port = 65536\n", "", StaysFile::CannotStart},
        {"an Airspy",
         "[input]\nsource = \"airspy\"\nairspy_serial = \"0123456789abcdef\"\nairspy_gain_mode = \"manual\"\n"
         "airspy_lna_agc = true\nairspy_vga_gain = 7\nairspy_sample_rate = 3000000\nairspy_bias_tee = on\n",
         "sourceType=\"airspy\" airspy={\"bias_tee\":\"1\"," + airspy
             + ",\"serial\":\"0123456789abcdef\",\"vga_gain\":\"7\"} ",
         kNoReason},
        {"the first Airspy",
         "[input]\nsource = \"airspy\"\nairspy_gain_mode = \"manual\"\nairspy_lna_agc = true\n"
         "airspy_sample_rate = 3000000\n",
         "sourceType=\"airspy\" airspy={\"bias_tee\":\"0\"," + airspy + ",\"vga_gain\":\"5\"} ", kNoReason},
        {"a refused Airspy", "[input]\nsource = \"airspy\"\nairspy_serial = \"77\"\n", "", StaysFile::ReceiverSerial},
        {"a refused Airspy that is not used", rtl + "airspy_serial = \"77\"\n", first, kNoReason},
        {"SoapySDR", "[input]\nsource = \"soapy\"\nsoapy_args = \"driver=test\"\n", "", StaysFile::ReceiverSoapy},

        {"tuning", rtl + "rtl_gain = 31\nrtl_ppm = -3\nrtl_bw_khz = 24\nrtl_sql = -55\nrtl_volume = 3\n",
         first + "gainDb=31 ppm=\"-3\" bandwidthKhz=24 radioSettings={\"squelch\":\"-55\"} ", kNoReason},
        {"tuning of 0", rtl + "rtl_gain = 0\nrtl_ppm = 0\nrtl_sql = 0\n",
         first + "gainDb=0 ppm=\"0\" radioSettings={\"squelch\":\"off\"} ", kNoReason},
        {"automatic gain", rtl + "rtl_gain = -4\n", first + "gainDb=0 ", kNoReason},
        {"more gain than there is", rtl + "rtl_gain = 60\n", first + "gainDb=49 ", kNoReason},
        {"auto", rtl + "rtl_sql_mode = \"auto\"\nrtl_sql = -70\n", squelch("auto+10"), kNoReason},
        {"noise", rtl + "rtl_sql_mode = \"noise\"\nrtl_sql_margin_db = 14\n", squelch("noise+14"), kNoReason},
        {"too wide a margin", rtl + "rtl_sql_mode = \"auto\"\nrtl_sql_margin_db = 99\n", "", StaysFile::CannotStart},
        {"too wide a margin on an Airspy",
         "[input]\nsource = \"airspy\"\nairspy_gain_mode = \"manual\"\nairspy_lna_agc = true\n"
         "airspy_sample_rate = 3000000\nrtl_sql_mode = \"auto\"\nrtl_sql_margin_db = 99\nrtl_bw_khz = 20\n",
         "sourceType=\"airspy\" airspy={\"bias_tee\":\"0\"," + airspy
             + ",\"vga_gain\":\"5\"} bandwidthKhz=48 radioSettings={\"squelch\":\"auto+30\"} ",
         kNoReason},
        {"a bandwidth that is none", rtl + "rtl_bw_khz = 20\n", first + "bandwidthKhz=48 ", kNoReason},

        {"an include", "include = \"base.ini\"\n[input]\nrtl_gain = 20\n", usb + "rtlSerial=\"FROMBASE\" gainDb=20 ",
         kNoReason},
        {"a missing include", "include = \"none.ini\"\n" + rtl, "", StaysFile::ConfigNotRead},
        {"another version", "version = 2\n" + rtl, "", StaysFile::ConfigNotRead},
        {"a value that refuses the file", "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"" + long_host + "\"\n", "",
         StaysFile::ConfigNotRead},
        {"what no start takes", rtl + "if_hz = 12000\n", "", StaysFile::ConfigNotRead},
        {"a profile", rtl + "[profile.car]\ninput.source = \"airspy\"\n", first, kNoReason},
    };

    put_pair("41", "41", "Metro", "North");
    check_config({"no file", "", usb, kNoReason});
    for (const ConfigCase& c : cases) {
        set_config(c.config);
        check_config(c);
    }
    remove_config();
    CHECK(dsd_mkdir(dsd_user_config_default_path(), 0700) == 0);
    check_config({"a folder in its place", "", "", StaysFile::ConfigNotRead});
    CHECK(dsd_rmdir(dsd_user_config_default_path()) == 0);

    /* What may be read another time: the file, and one that it includes. */
    set_config("include = \"base.ini\"\n");
    for (const std::string& path : {std::string(dsd_user_config_default_path()), in_dir("dsd-neo" SEP "base.ini")}) {
        if (dsd_test_withhold(path.c_str()) != 0) {
            const TerminalSystems all = converted();
            dsd_test_give_back();
            CHECK(all.config_unread && all.systems.empty() && all.settings.empty());
            CHECK(all.staying_for(StaysFile::ConfigNotRead) == 1);
        }
    }
    remove_config();

    /* Not the one that a start can be given. */
    const std::string other = in_dir("dsd-neo" SEP "base.ini");
    CHECK(dsd_test_setenv("DSD_NEO_CONFIG", other.c_str(), 1) == 0);
    check_config({"another file", "", usb, kNoReason});
    CHECK(dsd_test_unsetenv("DSD_NEO_CONFIG") == 0);
    CHECK(dsd_remove_file(other.c_str()) == 0);
}

std::string g_log;

void
keep_log(dsd_neo_log_level_t /*level*/, const char* text, void* /*ctx*/) {
    g_log += text;
}

/* Three settings come apart from the systems, when they are stated, and are said nowhere. */
void
check_settings() {
    const std::string account = "[radioreference]\nusername = \"tester\"\napp_key = \"made-up-key-of-the-test\"\n";
    const std::vector<const char16_t*> keys = {u"decode/autoPpm", u"rr/username", u"rr/appKey"};
    const std::string told = "rr/username=\"tester\" rr/appKey=\"made-up-key-of-the-test\" ";
    put_pair("41", "41", "Metro", "North");
    g_log.clear();
    dsd_neo_log_set_tap(keep_log, nullptr);

    set_config("[input]\nsource = \"rtl\"\nauto_ppm = true\n" + account);
    g_secret_freed = 0;
    g_secret_units = u"made-up-key-of-the-test";
    g_secret = "made-up-key-of-the-test";
    const TerminalSystems all = converted();
    g_secret.clear();
    CHECK(g_secret_freed == 0);
    check_text("all three", stored(all.settings, keys), "decode/autoPpm=true " + told);
    CHECK(all.settings.size() == 3 && all.systems.size() == 1);
    const dsd_library::StoredSettings read = read_settings(all.settings);
    CHECK(read.auto_ppm && read.rr_username == u"tester" && read.rr_app_key == u"made-up-key-of-the-test");
    for (const auto& field : all.systems[0].fields) {
        CHECK(std::string(field.second.begin(), field.second.end()).find("made-up") == std::string::npos);
    }

    set_config("[input]\nsource = \"rtl\"\nauto_ppm = false\n");
    check_text("off", stored(converted().settings, keys), "decode/autoPpm=false ");
    set_config("[input]\nsource = \"soapy\"\n" + account);
    check_text("without a receiver", stored(converted().settings, keys), told);
    set_config("");
    CHECK(converted().settings.empty());
    set_config("include = \"none.ini\"\n" + account);
    CHECK(converted().settings.empty()); /* what is missing could say something else */
    remove_config();
    CHECK(converted().settings.empty());

    dsd_neo_log_set_tap(nullptr, nullptr);
    CHECK(g_log.find("made-up-key") == std::string::npos && g_log.find("tester") == std::string::npos);
}

/* The app's own settings, which a record leaves open, as the terminal starts. */
dsd_session::StartPrefs
terminal_prefs(const TerminalSystems& all) {
    const Session fresh;
    dsd_session::StartPrefs prefs;
    prefs.gain_db = fresh.opts->rtl_gain_value;
    prefs.ppm = fresh.opts->rtlsdr_ppm_error;
    prefs.bandwidth_khz = fresh.opts->rtl_dsp_bw_khz;
    prefs.skip_encrypted = fresh.opts->trunk_tune_enc_calls == 0;
    prefs.hangtime_sec = fresh.opts->trunk_hangtime;
    prefs.squelch_default = u"off";
    prefs.auto_ppm = read_settings(all.settings).auto_ppm;
    return prefs;
}

void
check_start(const Shape& shape, const std::string& config) {
    const Plan plan = plan_of(shape);
    clear_imports();
    set_config(config);
    put_plan(shape, *plan, 7);
    const Listed imports;
    const TerminalSystems all = terminal_systems(imports.list);
    CHECK(all.systems.size() == 1 && all_staying(all) == 0);
    const dsd_app_import_entry* group = nullptr;
    const dsd_app_import_entry* chan = nullptr;
    for (std::size_t i = 0; i < imports.list.count; ++i) {
        const dsd_app_import_entry* const entry = &imports.list.entries[i];
        (std::strcmp(entry->record.rr.kind, "chan") == 0 ? chan : group) = entry;
    }
    CHECK((group != nullptr) == (shape.policy != 0) && (chan != nullptr) == (plan->chan_csv_text != nullptr));

    Session terminal;
    Session system;
    const std::uint32_t asked_for = use_in_terminal(group, chan, &terminal);
    start_system(all.systems[0], terminal_prefs(all), &system);
    /* The second in which each began. */
    system.opts->symbol_out_file_creation_time = terminal.opts->symbol_out_file_creation_time;
    const bool simulcast = std::strncmp(plan->decode_flag, "-mq", 3) == 0;
    check_options(shape.name, terminal, system, simulcast);
    check_state(terminal.state, system.state, group != nullptr ? 3 : 0);
    CHECK(asked_for != 0U && system.opts->rtlsdr_center_freq == asked_for);
}

/* What a start would refuse is no system. */
void
check_refused_starts() {
    const std::string rtl = "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n";
    const std::string airspy = "[input]\nsource = \"airspy\"\n";
    const Shape tetra = {"TETRA", DSD_RR_PROTO_TETRA, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL};
    clear_imports();
    put_plan(tetra, *plan_of(tetra), 7);
    set_config(rtl + "rtl_bw_khz = 24\n");
    check_config({"TETRA at 24 kHz", "", "", StaysFile::CannotStart});
    set_config(airspy + "rtl_bw_khz = 48\n");
    check_config({"TETRA at 48 kHz on an Airspy", "", "", StaysFile::CannotStart});
    set_config(rtl);
    check_config({"TETRA at no stated bandwidth", "", "sourceType=\"usb\" rtlSerial=\"\" ", kNoReason});

    clear_imports();
    put_import("High group.csv", "x\n",
               record("group", 7, "41", "High", "", "protocol = p25\ntune_hz = 1800000000\ntrunking = 1\n"));
    set_config(airspy);
    check_config({"above an Airspy's range", "", "", StaysFile::CannotStart});
    set_config(rtl);
    check_config({"the same on an RTL-SDR", "", "sourceType=\"usb\" rtlSerial=\"\" ", kNoReason});
    remove_config();
}

/* A start of a system is "Use this system" in the terminal: each kind of system on each receiver, with each answer on
   encrypted talkgroups. */
void
check_starts() {
    const std::string configs[] = {
        "[input]\nsource = \"rtl\"\nrtl_freq = \"145M\"\n",
        "[input]\nsource = \"rtl\"\nrtl_serial = \"TESTRIG1\"\nrtl_freq = \"145M\"\nrtl_gain = 31\nrtl_ppm = -3\n"
        "rtl_sql = -55\nrtl_volume = 3\nauto_ppm = true\n",
        "[input]\nsource = \"rtltcp\"\nrtltcp_host = \"rig.test\"\nrtltcp_port = 1299\nrtl_freq = \"145M\"\n"
        "rtl_gain = 0\nrtl_sql_mode = \"auto\"\nrtl_sql = -70\nrtl_sql_margin_db = 12\n",
        "[input]\nsource = \"airspy\"\nairspy_serial = \"0123456789ABCDEF\"\nairspy_gain_mode = \"manual\"\n"
        "airspy_vga_gain = 7\nairspy_bias_tee = true\nrtl_freq = \"145M\"\nrtl_sql_mode = \"noise\"\n",
    };
    const Shape shapes[] = {
        {"P25", DSD_RR_PROTO_P25, 1, 0, 0, DSD_RR_TG_KEEP_ENABLED},
        {"P25 partly", DSD_RR_PROTO_P25, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"P25 none", DSD_RR_PROTO_P25, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL},
        {"P25 simulcast", DSD_RR_PROTO_P25, 1, 1, 0, 0},
        {"Con+", DSD_RR_PROTO_DMR_CONPLUS, 1, 0, 0, DSD_RR_TG_KEEP_ENABLED},
        {"Cap+", DSD_RR_PROTO_DMR_CAPPLUS, 1, 1, 0, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL},
        {"Tier III", DSD_RR_PROTO_DMR_TIER3, 1, 0, 0, 0},
        {"XPT", DSD_RR_PROTO_DMR_XPT, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"NXDN48", DSD_RR_PROTO_NXDN48, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"NXDN96", DSD_RR_PROTO_NXDN96, 1, 0, 0, 0},
        {"EDACS", DSD_RR_PROTO_EDACS_STD, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"EDACS ESK", DSD_RR_PROTO_EDACS_STD, 1, 0, 1, DSD_RR_TG_EXCLUDE_FULL},
        {"EDACS EA", DSD_RR_PROTO_EDACS_EA, 1, 0, 0, DSD_RR_TG_KEEP_ENABLED},
        {"EDACS EA ESK", DSD_RR_PROTO_EDACS_EA, 1, 0, 1, DSD_RR_TG_EXCLUDE_FULL},
        {"One repeater", DSD_RR_PROTO_P25_CONV, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"Repeaters", DSD_RR_PROTO_P25_CONV, 3, 0, 0, DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL},
        {"Simulcast repeaters", DSD_RR_PROTO_P25_CONV, 3, 1, 0, 0},
        {"DMR repeaters", DSD_RR_PROTO_DMR_CONV, 2, 0, 0, DSD_RR_TG_KEEP_ENABLED},
        {"NXDN48 repeaters", DSD_RR_PROTO_NXDN48_CONV, 2, 0, 0, 0},
        {"NXDN96 repeater", DSD_RR_PROTO_NXDN96_CONV, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
        {"TETRA", DSD_RR_PROTO_TETRA, 1, 0, 0, DSD_RR_TG_EXCLUDE_FULL},
    };
    for (const std::string& config : configs) {
        for (const Shape& shape : shapes) {
            /* TETRA runs at 72 kHz alone, and the terminal does not use such a system at another bandwidth. */
            check_start(shape, config + "rtl_bw_khz = " + (shape.protocol == DSD_RR_PROTO_TETRA ? "72\n" : "24\n"));
        }
        check_start(shapes[0], config);
        check_start(shapes[0], config + "rtl_bw_khz = 20\n"); /* which no radio has */
    }
    for (const Named& named : g_named) {
        if (named.seen == 0) {
            DSD_FPRINTF(stderr, "%s never differs\n", named.name);
            std::abort();
        }
    }
    remove_config();
}

/* Four hundred sites of one system. */
void
check_many() {
    constexpr int kSites = 400;
    clear_imports();
    for (int i = 0; i < kSites; ++i) {
        const std::string label = "Site " + std::to_string(i);
        const std::string site = std::to_string(4100 + i);
        for (const char* kind : {"group", "chan"}) {
            put_import("Metro - " + label + ' ' + kind + ".csv", "x\n",
                       record(kind, 7, site.c_str(), "Metro", label.c_str(), kP25));
        }
    }
    const Listed imports;
    const std::uint64_t start = dsd_realtime_mono_ms();
    const TerminalSystems all = terminal_systems(imports.list);
    const std::uint64_t took = dsd_realtime_mono_ms() - start;
    CHECK(all.systems.size() == static_cast<std::size_t>(kSites) && all_staying(all) == 0);
    DSD_FPRINTF(stderr, "%d systems in %d ms\n", kSites, static_cast<int>(took));
    CHECK(took < 10000U);
    clear_imports();
}

int
run() {
    library_folder_make("dsd_neo_terminal_systems");
    CHECK(dsd_test_isolate_env(library_folder_config()) == 0); /* config.ini is looked for in there */
    if (library_folder_has_locks() == 0) {
        library_folder_wipe();
        return library_folder_not_checked("terminal_systems: this file system has no locks");
    }
    CHECK(dsd_managed_share(library_folder_config(), "terminal program") == DSD_MANAGED_SHARED);
    CHECK(dsd_mkdir(in_dir("dsd-neo").c_str(), 0700) == 0);
    check_fields();
    check_staying();
    check_receivers();
    check_settings();
    check_refused_starts();
    check_starts();
    check_many();
    CHECK(dsd_rmdir(in_dir("dsd-neo").c_str()) == 0);
    library_folder_wipe();
    return 0;
}

} // namespace

int
main() {
    return run();
}
