// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/setup_system.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "library_made.h"
#include "start_plan.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using dsd_session::from_c_text;

/* ---- Options of their own ---- */

struct FreeOpts {
    void
    operator()(dsd_opts* opts) const {
        DSD_SECURE_ZERO(opts, sizeof *opts); /* the API's token */
        std::free(opts);
    }
};

struct FreeState {
    void
    operator()(dsd_state* state) const {
        freeState(state);
        std::free(state);
    }
};

using OptsPtr = std::unique_ptr<dsd_opts, FreeOpts>;
using StatePtr = std::unique_ptr<dsd_state, FreeState>;

/* Zero-filled, the bytes between the fields too, as every program makes them. */
OptsPtr
new_opts() {
    OptsPtr opts(static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts))));
    if (opts == nullptr) {
        throw std::bad_alloc();
    }
    return opts;
}

/* @p opts with its input spec read into the fields that the spec sets. */
OptsPtr
read_spec(const dsd_opts& opts) {
    OptsPtr out = new_opts();
    DSD_MEMCPY(out.get(), &opts, sizeof opts);
    (void)dsd_rtl_input_spec_apply(out.get());
    return out;
}

/* ---- The record ---- */

struct Mode {
    dsdneoUserDecodeMode mode;
    const char16_t* flag;
};

/* The decode flag that gives each mode of the setup. */
constexpr Mode kModes[] = {{DSDCFG_MODE_AUTO, u""},        {DSDCFG_MODE_P25P1, u"-f1"},  {DSDCFG_MODE_P25P2, u"-f2"},
                           {DSDCFG_MODE_DMR, u"-fs"},      {DSDCFG_MODE_NXDN48, u"-fi"}, {DSDCFG_MODE_NXDN96, u"-fn"},
                           {DSDCFG_MODE_X2TDMA, u"-fx"},   {DSDCFG_MODE_YSF, u"-fy"},    {DSDCFG_MODE_DSTAR, u"-fd"},
                           {DSDCFG_MODE_EDACS_PV, u"-fh"}, {DSDCFG_MODE_DPMR, u"-fm"},   {DSDCFG_MODE_M17, u"-fz"},
                           {DSDCFG_MODE_TDMA, u"-ft"},     {DSDCFG_MODE_ANALOG, u"-fA"}, {DSDCFG_MODE_AM, u"-fM"},
                           {DSDCFG_MODE_TETRA, u"-fT"}};

/* @p hz in MHz, without zeros at its end. */
std::string
megahertz(std::uint32_t hz) {
    std::string rest = std::to_string(1000000U + hz % 1000000U).substr(1);
    rest.erase(std::max<std::size_t>(rest.find_last_not_of('0') + 1, 1));
    return std::to_string(hz / 1000000U) + '.' + rest;
}

/* As what the decoder reads the file @p path, when that is no PCM: ".bin", ".raw", ".sym" or ".rrc". */
std::string
read_as(const std::string& path) {
    const bool is_other =
        dsd_opts_audio_in_dev_is_symbol_capture(path.c_str()) != 0 || dsd_audio_path_is_rrc(path.c_str()) != 0;
    return is_other ? path.substr(path.rfind('.'), 4) : "";
}

/* @p path as another session finds it, whose working folder or drive can be another one, by the one spelling of each file
   (has_system() compares texts), with '/' on every system, as the records have it. Empty when that cannot be told, or would be opened as another file: by a '~' or a '$' in it, or, since the kind
   of an input is read from the whole of its path, by a name that was not in @p path. */
std::string
lasting_path(const char* path) {
    char whole[DSD_PATH_USER_READ_MAX];
    std::string out = dsd_path_canonical(path, whole, sizeof whole) == 0 ? whole : "";
#ifdef _WIN32
    std::replace(out.begin(), out.end(), '\\', '/');
#endif
    const bool is_same =
        dsd_path_expand_user(out.c_str(), whole, sizeof whole) == 0 && out == whole && read_as(out) == read_as(path);
    return is_same ? out : "";
}

/* The same for the field @p path of @p size bytes, which stays when it is empty. Nothing of the old path is left behind
   the new one: the fields are compared as bytes. */
bool
make_lasting(char* path, std::size_t size) {
    if (path[0] == '\0') {
        return true;
    }
    const std::string lasting = lasting_path(path);
    if (lasting.empty() || lasting.size() >= size) {
        return false;
    }
    DSD_MEMSET(path, 0, size);
    DSD_SNPRINTF(path, size, "%s", lasting.c_str());
    return true;
}

void
add_radio(const dsd_opts& opts, Fields* fields) {
    if (dsd_opts_audio_in_dev_is_rtltcp_spec(opts.audio_in_dev)) {
        (*fields)[u"sourceType"] = text_json(u"rtltcp");
        (*fields)[u"host"] = text_json(from_c_text(opts.rtltcp_hostname));
        (*fields)[u"port"] = whole_json(opts.rtltcp_portno);
    } else {
        (*fields)[u"sourceType"] = text_json(u"usb");
        (*fields)[u"rtlSerial"] = text_json(from_c_text(opts.rtl_dev_serial));
    }
    (*fields)[u"freqMhz"] = text_json(from_c_text(megahertz(opts.rtlsdr_center_freq)));
    (*fields)[u"gainDb"] = whole_json(std::min(std::max(opts.rtl_gain_value, 0), 49));
    (*fields)[u"ppm"] = text_json(from_c_text(std::to_string(opts.rtlsdr_ppm_error)));
    (*fields)[u"bandwidthKhz"] = whole_json(opts.rtl_dsp_bw_khz);
}

/* The host and the port of @p spec, "tcp:host:port" or "udp:address:port". */
void
add_endpoint(const std::string& spec, Fields* fields) {
    const std::size_t host = spec.find(':') + 1;
    const std::size_t port = spec.rfind(':');
    (*fields)[u"sourceType"] = text_json(from_c_text(spec.substr(0, host - 1)));
    (*fields)[u"host"] = text_json(from_c_text(port > host ? spec.substr(host, port - host) : std::string()));
    int number = 0; /* which no start takes */
    (void)dsd_parse_int_strict(spec.c_str() + port + 1, 10, 1, 65535, &number);
    (*fields)[u"port"] = whole_json(number);
}

/* Whether the setup named a file: what is no spec of an input is one. */
bool
is_file(const dsd_opts& opts) {
    const char* const input = opts.audio_in_dev;
    return !dsd_opts_audio_in_dev_is_pulse_spec(input) && !dsd_opts_audio_in_dev_is_radio_spec(input)
           && !dsd_opts_audio_in_dev_is_tcp_spec(input) && !dsd_opts_audio_in_dev_is_udp_spec(input);
}

/* What the options of the setup, @p opts with its spec read, are as a record. Whether that starts as they do is seen
   then. */
Fields
record_of(const dsd_opts& opts) {
    Fields fields;
    const char* const input = opts.audio_in_dev;
    if (dsd_opts_audio_in_dev_is_rtl_spec(input) || dsd_opts_audio_in_dev_is_rtltcp_spec(input)) {
        add_radio(opts, &fields);
    } else if (dsd_opts_audio_in_dev_is_tcp_spec(input) || dsd_opts_audio_in_dev_is_udp_spec(input)) {
        add_endpoint(input, &fields);
    } else {
        fields[u"sourceType"] = text_json(u"file");
        fields[u"filePath"] = text_json(from_c_text(input));
    }
    const dsdneoUserDecodeMode mode = dsd_infer_decode_mode_preset_exact(&opts);
    const auto* const row =
        std::find_if(std::begin(kModes), std::end(kModes), [mode](const Mode& one) { return one.mode == mode; });
    fields[u"decodeFlag"] = text_json(row != std::end(kModes) ? row->flag : u"");
    if (mode == DSDCFG_MODE_ANALOG || mode == DSDCFG_MODE_AM) {
        /* An analog channel without one of its own runs on that for all systems. */
        fields[u"radioSettings"] = object_json({{u"squelch", text_json(u"off")}});
    }
    fields[u"trunking"] = flag_json(opts.trunk_enable != 0);
    if (opts.chan_in_file[0] != '\0') {
        fields[u"chanCsvPath"] = text_json(from_c_text(opts.chan_in_file));
    }
    if (opts.group_in_file[0] != '\0') {
        fields[u"groupCsvPath"] = text_json(from_c_text(opts.group_in_file));
    }
    fields[u"addedBy"] = text_json(u"terminal");
    return fields;
}

/* "DMR 450.5 MHz", "DMR 192.0.2.1:7355", "DMR a.wav" */
Text
name_of(const Fields& fields, dsdneoUserDecodeMode mode) {
    const StoredSettings settings;
    const SystemLook look = look_of(read_system(fields), &settings);
    const Text where = look.hz != 0U ? from_c_text(megahertz(look.hz)) + u" MHz" : look.which;
    return from_c_text(dsd_decode_mode_display_name(mode)) + u' ' + where;
}

/* ---- The comparison ---- */

/* A field of the options, and what the user calls it when it cannot be kept; null for one that does not count. */
struct Option {
    std::size_t at;
    std::size_t size;
    const char* words;
};

#define OPTION(field, words) {offsetof(dsd_opts, field), sizeof(dsd_opts::field), words}

/* Whatever is not here counts, and has no words of its own: a new option is a difference until it has a line. */
constexpr Option kOptions[] = {
    /* What an analog channel gets that has no squelch of its own. The record of one has: "off". */
    OPTION(squelch_default_mode, nullptr), OPTION(squelch_default_margin_db, nullptr),
    /* Each start says for itself where its sound goes, and which front end it has. */
    OPTION(audio_out_dev, nullptr), OPTION(frontend_kind, nullptr),
    /* The API is the program's, not a system's. */
    OPTION(api_port, nullptr), OPTION(api_bindaddr, nullptr), OPTION(api_token, nullptr),
    /* Whether an option was typed: a config is held against that, and a saved start has none. */
    OPTION(input_cli_seen, nullptr), OPTION(trunk_cli_seen, nullptr), OPTION(rtl_dsp_bw_source, nullptr),
    OPTION(rtl_squelch_cli_set, nullptr), OPTION(squelch_default_state, nullptr),
    /* Automatic ppm is for all systems: no question is about it, and the answered ppm is where it begins. */
    OPTION(rtl_auto_ppm, nullptr),
    /* When the options were made. */
    OPTION(symbol_out_file_creation_time, nullptr),
    /* What the user would miss. */
    OPTION(rtl_gain_value, "a gain above 49"), OPTION(rtl_dev_index, "a receiver by its number"),
    OPTION(rtl_squelch_level, "a squelch level"), OPTION(rtl_volume_multiplier, "the monitor gain"),
    OPTION(use_rigctl, "following calls on TCP audio"),
    OPTION(trunk_use_allow_list, "a list of the only talkgroups to follow"),
    OPTION(wav_sample_rate, "a sample rate other than 48000"), OPTION(pulse_digi_out_channels, "X2-TDMA")};

#undef OPTION

/* The setup's answer for somebody who does not care. A saved start has a gain of its own there. */
constexpr int kSetupMonitorGain = 1;

/* What @p settings give a start, but for what the setup does not ask: that is as its own session has it. */
dsd_session::StartPrefs
prefs_of(const StoredSettings& settings, const dsd_opts& opts) {
    dsd_session::StartPrefs prefs = start_prefs(settings);
    prefs.auto_ppm = false; /* which does not count, and would set the environment */
    prefs.skip_encrypted = opts.trunk_tune_enc_calls == 0;
    prefs.persist_lockouts = opts.persist_tg_lockouts != 0;
    prefs.hangtime_sec = static_cast<double>(opts.trunk_hangtime);
    return prefs;
}

/* While it lives this thread's log says nothing: the decoder's parser tells what it reads, and that was told. */
struct Hush {
    const int before = dsd_neo_log_hush(1);

    Hush() = default;

    ~Hush() { (void)dsd_neo_log_hush(before); }

    Hush(const Hush&) = delete;
    Hush& operator=(const Hush&) = delete;
};

/* Whether the decoder reads @p args into @p opts and @p state, with what the environment gives every start. Nothing else
   changes: none of @p args sets the environment of this program (compare()). */
bool
parse(const std::vector<Text>& args, dsd_opts* opts, dsd_state* state) {
    std::vector<std::string> texts = {"dsd-neo"};
    std::transform(args.begin(), args.end(), std::back_inserter(texts), dsd_session::c_text);
    std::vector<char*> argv;
    std::transform(texts.begin(), texts.end(), std::back_inserter(argv), [](std::string& text) { return &text[0]; });
    argv.push_back(nullptr);
    int count = 0;
    int exit_rc = 0;
    const Hush hush;
    initOpts(opts);
    initState(state);
    const bool read = state->init_failed == 0
                      && dsd_parse_args(static_cast<int>(texts.size()), argv.data(), opts, state, &count, &exit_rc)
                             == DSD_PARSE_CONTINUE;
    dsd_apply_environment_to_start(dsd_neo_get_config(), opts, state);
    return read;
}

/* What of the decoder's state the options of a mode set. */
bool
same_state(const dsd_state& a, const dsd_state& b) {
    return a.ea_mode == b.ea_mode && a.esk_mask == b.esk_mask && a.rf_mod == b.rf_mod && a.dmr_stereo == b.dmr_stereo
           && a.symbol_timing_symbol_rate_hz == b.symbol_timing_symbol_rate_hz
           && dsd_state_symbol_timing_rate(&a) == dsd_state_symbol_timing_rate(&b);
}

/* What of an input no record has a field for; empty for the others. */
std::string
unknown_input(const dsd_opts& opts) {
    const char* const input = opts.audio_in_dev;
    if (dsd_opts_audio_in_dev_is_pulse_spec(input)) {
        return "the sound card";
    }
    if (input[0] == '-'
        || dsd_opts_audio_in_dev_is_m17udp_spec(input)) { /* what is piped in, and M17 over the network */
        return "this input";
    }
    if (dsd_opts_audio_in_dev_is_udp_spec(input) && std::strncmp(input, "udp:0.0.0.0:", 12) != 0) {
        return "UDP on one address alone";
    }
    return dsd_opts_audio_in_dev_is_rtltcp_spec(input) && std::count(input, input + std::strlen(input), ':') < 3
               ? "rtl_tcp without a frequency"
               : "";
}

/* What a start of @p system with @p prefs does otherwise than the setup left it; empty for nothing. */
std::string
compare_with(const dsd_session::SystemInput& system, const dsd_session::StartPrefs& prefs, const dsd_opts& setup,
             const dsd_state& state) {
    const dsd_session::StartArgs line = dsd_session::build_start(system, prefs);
    const OptsPtr opts = new_opts();
    const StatePtr spare(static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state))));
    if (spare == nullptr) {
        throw std::bad_alloc();
    }
    if (line.refusal.error == dsd_session::SessionArgsError::TetraRate) {
        return "TETRA at this DSP bandwidth";
    }
    if (line.refusal.error != dsd_session::SessionArgsError::None || !parse(line.args, opts.get(), spare.get())) {
        return "what was set";
    }
    const std::string other = setup_difference(setup, *read_spec(*opts));
    return other.empty() && !same_state(state, *spare) ? "this mode" : other;
}

/* The same with @p settings, and whether it is for them. Options for all systems are not read: they can be any, and some
   set the environment, which is the setup's own session's here. */
std::string
compare(const Fields& fields, const StoredSettings& settings, const dsd_opts& setup, const dsd_state& state) {
    const dsd_session::SystemInput system = system_input(read_system(fields));
    dsd_session::StartPrefs prefs = prefs_of(settings, setup);
    const bool has_options = !dsd_session::trim(prefs.extra_args).empty();
    if (!has_options && compare_with(system, prefs, setup, state).empty()) {
        return "";
    }
    std::string alone = compare_with(system, prefs_of(StoredSettings(), setup), setup, state);
    if (!alone.empty()) {
        return alone;
    }
    prefs.app_receiver = dsd_session::AppReceiver();
    return !has_options && compare_with(system, prefs, setup, state).empty()
               ? "the receiver, since one is set for all systems,"
               : "what was set, since other options are set for all systems,";
}

/* @p settings without what the window keeps there for itself and what was told of the library: no start reads that, it can
   change at any time, and the RadioReference key is among it. */
Fields
start_settings(Fields settings) {
    static const Text kOthers[] = {u"explore/", u"listen/", u"rr/", u"search/"};
    for (auto field = settings.begin(); field != settings.end();) {
        const bool is_other = std::any_of(std::begin(kOthers), std::end(kOthers), [&field](const Text& group) {
            return field->first.compare(0, group.size(), group) == 0;
        });
        field = is_other || is_of_making(field->first) ? settings.erase(field) : std::next(field);
    }
    return settings;
}

/* The files of @p fields, as they are. */
std::vector<PickedFile>
files_of(const Fields& fields) {
    std::vector<PickedFile> out;
    for (const char16_t* const key : {u"chanCsvPath", u"groupCsvPath", u"filePath"}) {
        const auto field = fields.find(key);
        if (field != fields.end()) {
            out.push_back(pick_file(text_of(value_of(field->second)), key));
        }
    }
    return out;
}

} // namespace

std::string
setup_difference(const dsd_opts& setup, const dsd_opts& saved) {
    const OptsPtr a = new_opts();
    DSD_MEMCPY(a.get(), &setup, sizeof setup);
    auto* const left = reinterpret_cast<unsigned char*>(a.get());
    const auto* const right = reinterpret_cast<const unsigned char*>(&saved);
    const auto is_same = [&setup, &saved](int (*is_radio)(const char* spec)) {
        return is_radio(setup.audio_in_dev) != 0 && is_radio(saved.audio_in_dev) != 0;
    };
    if (is_same(dsd_opts_audio_in_dev_is_rtl_spec) || is_same(dsd_opts_audio_in_dev_is_rtltcp_spec)) {
        /* What is in the two specs is held against one another, however it is written. */
        DSD_MEMCPY(a->audio_in_dev, saved.audio_in_dev, sizeof a->audio_in_dev);
    }
    if (!dsd_opts_audio_in_dev_is_radio_spec(setup.audio_in_dev)) { /* a decode flag sets it, and no radio runs at it */
        a->rtl_dsp_bw_khz = saved.rtl_dsp_bw_khz;
    }
    /* As the decoder begins, which nothing is below. An analog start says "off" instead, which is 0. */
    const double open_squelch = dB_to_pwr(DSD_SQUELCH_STARTUP_DB) * 1.001;
    if (a->rtl_squelch_level <= open_squelch && saved.rtl_squelch_level <= open_squelch) {
        a->rtl_squelch_level = saved.rtl_squelch_level;
    }
    if (a->rtl_volume_multiplier == kSetupMonitorGain) {
        a->rtl_volume_multiplier = saved.rtl_volume_multiplier;
    }
    std::string words;
    for (const Option& option : kOptions) {
        if (std::equal(left + option.at, left + option.at + option.size, right + option.at)) {
            continue;
        }
        if (option.words != nullptr && words.empty()) {
            words = option.words;
        }
        DSD_MEMCPY(left + option.at, right + option.at, option.size);
    }
    return words.empty() && std::memcmp(left, right, sizeof(dsd_opts)) != 0 ? "what was set" : words;
}

bool
takes_systems(const Library& library) {
    return library.is_complete(Store::Systems) && library.is_complete(Store::Settings);
}

SetupSystem
system_of_setup(const Library& library, const dsd_opts& opts, const dsd_state& state) {
    SetupSystem out;
    out.obstacle = unknown_input(opts);
    if (!out.obstacle.empty()) {
        return out;
    }
    const OptsPtr setup = read_spec(opts);
    if (!make_lasting(setup->chan_in_file, sizeof setup->chan_in_file)
        || !make_lasting(setup->group_in_file, sizeof setup->group_in_file)
        || (is_file(opts) && !make_lasting(setup->audio_in_dev, sizeof setup->audio_in_dev))) {
        out.obstacle = "this path";
        return out;
    }
    out.settings.fields = start_settings(library.rows(Store::Settings).front().fields);
    const StoredSettings settings = read_settings(out.settings.fields);
    out.row.fields = record_of(*setup);
    out.obstacle = compare(out.row.fields, settings, *setup, state);
    if (out.obstacle.empty()) {
        out.files = files_of(out.row.fields);
        out.name = name_of(out.row.fields, dsd_infer_decode_mode_preset_exact(setup.get()));
    }
    return out;
}

bool
has_system(const Library& library, const Fields& fields) {
    const std::vector<Row>& systems = library.rows(Store::Systems);
    return std::any_of(systems.begin(), systems.end(), [&fields](const Row& row) {
        const std::vector<Text> others = differing_fields(Store::Systems, row.fields, fields);
        return std::all_of(others.begin(), others.end(),
                           [](const Text& key) { return key == u"name" || key == u"lastHeard" || key == u"addedBy"; });
    });
}

Saved
add_new_system(Library* library, const Row& row, const std::vector<PickedFile>& files, const Library::Check& is_new) {
    bool is_whole = true;
    Saved saved = library->add(
        Store::Systems, {row}, files,
        [&is_new, &is_whole](const Library& now) {
            is_whole = now.is_complete(Store::Systems);
            return is_whole && is_new(now);
        },
        nullptr);
    if (!is_whole && saved.status == Status::Clash) {
        saved = Saved();
        saved.status = Status::CannotRead;
    }
    return saved;
}

std::string
not_saved_text(const std::string& not_saved, const Saved& saved) {
    const dsd_session::Message message = library_said(saved);
    const std::string why =
        shown_text(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
    return saved.status == Status::MaybeSaved ? why : not_saved + ' ' + why;
}

Saved
save_setup(Library* library, const std::string& mark, const SetupSystem& system, const Text& name, bool* is_there) {
    Row row;
    row.mark = mark;
    row.fields = system.row.fields;
    row.fields[u"name"] = text_json(name);
    *is_there = false;
    return add_new_system(library, row, system.files, [&system, is_there](const Library& now) {
        *is_there = has_system(now, system.row.fields);
        return !*is_there && takes_systems(now)
               && differing_fields(Store::Settings, start_settings(now.rows(Store::Settings).front().fields),
                                   system.settings.fields)
                      .empty();
    });
}

} // namespace dsd_library
