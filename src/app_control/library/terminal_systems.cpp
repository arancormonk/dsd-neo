// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "terminal_systems.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <dsd-neo/runtime/squelch.h>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using dsd_session::from_c_text;

/* A config holds the RadioReference key. */
struct WipeConfig {
    void
    operator()(dsdneoUserConfig* config) const {
        DSD_SECURE_ZERO(config, sizeof *config);
        delete config;
    }
};

using ConfigPtr = std::unique_ptr<dsdneoUserConfig, WipeConfig>;

/* ---- config.ini ---- */

struct Receiver {
    bool usable = false;
    /* Why not. */
    StaysFile why = StaysFile::ConfigNotRead;
    Fields fields;
};

Receiver
no_receiver(StaysFile why) {
    Receiver out;
    out.why = why;
    return out;
}

Receiver
receiver_with(Fields fields) {
    Receiver out;
    out.usable = true;
    out.fields = std::move(fields);
    return out;
}

Json
c_json(const std::string& text) {
    return text_json(from_c_text(text));
}

/* Overwrites a text that is not to stay in freed memory. */
template <typename String>
class Erased {
  public:
    explicit Erased(String* text) : m_text(text) {}

    ~Erased() {
        if (!m_text->empty()) {
            DSD_SECURE_ZERO(&(*m_text)[0], m_text->size() * sizeof((*m_text)[0]));
        }
    }

    Erased(const Erased&) = delete;
    Erased& operator=(const Erased&) = delete;

  private:
    String* m_text;
};

/* c_json() that leaves no copy behind. Neither text grows, so that none is left where one was. */
Json
secret_json(const char* secret) {
    std::string bytes(secret);
    const Erased<std::string> bytes_erased(&bytes);
    Text units = from_c_text(bytes);
    const Erased<Text> units_erased(&units);
    return text_json(units);
}

Fields
airspy_fields(const dsd_airspy_config& airspy) {
    static const char* const kModes[] = {"sensitivity", "linearity", "manual"};
    /* In the order of kAirspyKeys. */
    const std::array<std::string, dsd_session::kAirspyKeyCount> values = {
        {airspy.serial, std::to_string(airspy.sample_rate), kModes[airspy.gain_mode],
         std::to_string(airspy.sensitivity_gain), std::to_string(airspy.linearity_gain),
         std::to_string(airspy.lna_gain), std::to_string(airspy.mixer_gain), std::to_string(airspy.vga_gain),
         std::to_string(airspy.lna_agc), std::to_string(airspy.mixer_agc), std::to_string(airspy.bias_tee)}};
    Fields out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!values[i].empty()) { /* without a serial it is the first one */
            out[from_c_text(dsd_session::kAirspyKeys[i])] = c_json(values[i]);
        }
    }
    return out;
}

/* The squelch as --squelch takes it. A margin out of range is moved into it for an Airspy alone: the spec of an RTL-SDR
   has it as it is, and is refused with it. */
std::string
squelch_text(const dsdneoUserConfig& config) {
    if (dsd_squelch_mode_is_dynamic(config.rtl_sql_mode) == 0) {
        return config.rtl_sql == 0 ? "off" : std::to_string(config.rtl_sql);
    }
    int margin = config.rtl_sql_margin_db > 0 ? config.rtl_sql_margin_db : DSD_SQUELCH_MARGIN_DEFAULT_DB;
    if (config.input_source == DSDCFG_INPUT_AIRSPY) {
        margin = dsd_squelch_setting_dynamic(config.rtl_sql_mode, margin).margin_db;
    }
    return (config.rtl_sql_mode == DSD_SQUELCH_MODE_NOISE ? "noise+" : "auto+") + std::to_string(margin);
}

/* What is stated for whichever radio it is. */
void
add_tuning(const dsdneoUserConfig& config, Fields* fields) {
    if (dsd_user_config_rtl_gain_is_set(&config) != 0) {
        /* One below 0 is automatic, as 0 is; -1 would be the app's. */
        (*fields)[u"gainDb"] = whole_json(std::min(std::max(config.rtl_gain, 0), 49));
    }
    if (config.rtl_ppm_is_set != 0) {
        (*fields)[u"ppm"] = c_json(std::to_string(config.rtl_ppm));
    }
    if (config.rtl_bw_khz != 0) {
        /* One that no radio has runs as the default in the terminal; a start on an Airspy would take the nearest. */
        (*fields)[u"bandwidthKhz"] = whole_json(dsd_analog_rtl_dsp_bw_or_default(config.rtl_bw_khz));
    }
    if (config.rtl_sql_is_set != 0) {
        (*fields)[u"radioSettings"] = object_json({{u"squelch", c_json(squelch_text(config))}});
    }
}

/* The RTL-SDR of a config without a serial has its index, 0 also where none is stated: the one a saved system without a
   serial opens. */
Receiver
rtl_receiver(const dsdneoUserConfig& config) {
    if (config.rtl_serial_invalid != 0) {
        return no_receiver(StaysFile::ReceiverSerial);
    }
    if (config.rtl_serial[0] == '\0' && config.rtl_device > 0) {
        return no_receiver(StaysFile::ReceiverNumber);
    }
    return receiver_with({{u"sourceType", text_json(u"usb")}, {u"rtlSerial", c_json(config.rtl_serial)}});
}

/* The radio of @p config, without its tuning. */
Receiver
radio_of(const dsdneoUserConfig& config) {
    switch (config.input_source) {
        case DSDCFG_INPUT_RTL: return rtl_receiver(config);
        case DSDCFG_INPUT_RTLTCP:
            return receiver_with({{u"sourceType", text_json(u"rtltcp")},
                                  {u"host", c_json(config.rtltcp_host)},
                                  {u"port", whole_json(config.rtltcp_port != 0 ? config.rtltcp_port : 1234)}});
        case DSDCFG_INPUT_AIRSPY:
            if (config.airspy_invalid != 0) {
                return no_receiver(StaysFile::ReceiverSerial);
            }
            return receiver_with(
                {{u"sourceType", text_json(u"airspy")}, {u"airspy", object_json(airspy_fields(config.airspy))}});
        default: return no_receiver(StaysFile::ReceiverSoapy);
    }
}

Receiver
receiver_of(const dsdneoUserConfig& config) {
    if (!names_radio(config)) {
        return receiver_with({{u"sourceType", text_json(u"usb")}});
    }
    Receiver out = radio_of(config);
    add_tuning(config, &out.fields);
    return out;
}

Fields
settings_of(const dsdneoUserConfig& config) {
    Fields out;
    if (dsd_user_config_auto_ppm_is_set(&config) != 0) {
        out[u"decode/autoPpm"] = flag_json(config.rtl_auto_ppm != 0);
    }
    if (config.rr_username[0] != '\0') {
        out[u"rr/username"] = c_json(config.rr_username);
    }
    if (config.rr_app_key[0] != '\0') {
        out[u"rr/appKey"] = secret_json(config.rr_app_key);
    }
    return out;
}

/* What config.ini says: the receiver, and in @p all the rest. No file says that nothing is stated. */
Receiver
read_config(TerminalSystems* all) {
    const ConfigPtr config(new dsdneoUserConfig());
    dsd_user_config_init(config.get());
    const char* const path = dsd_user_config_default_path();
    const int hushed = dsd_neo_log_hush(1); /* a start with this config says what is wrong in it */
    const int rc = path != nullptr ? dsd_user_config_load(path, config.get()) : DSD_USER_CONFIG_NOT_FOUND;
    (void)dsd_neo_log_hush(hushed);
    all->config_unread = rc == DSD_USER_CONFIG_READ_ERROR || config->includes_unopened != 0
                         || (rc == DSD_USER_CONFIG_OPEN_FAILED && dsd_path_may_open_later(path) != 0);
    if ((rc != 0 && rc != DSD_USER_CONFIG_NOT_FOUND) || config->includes_left_out != 0
        || dsd_user_config_if_keys_refused_key(config.get()) != nullptr) { /* no start takes such a config */
        return no_receiver(StaysFile::ConfigNotRead);
    }
    all->settings = settings_of(*config);
    return receiver_of(*config);
}

/* ---- The imports ---- */

/* The files of one import, the second null for one that stands alone. */
struct Import {
    const dsd_app_import_entry* first = nullptr;
    const dsd_app_import_entry* second = nullptr;
};

/* The first of the two values of @p member that says something, as the terminal's browser takes it. */
template <std::size_t N>
std::string
either(const Import& import, char (dsd_rr_provenance::*member)[N]) {
    const std::string text = import.first->record.rr.*member;
    return text.empty() && import.second != nullptr ? import.second->record.rr.*member : text;
}

/* The one site that @p entry was made for, 0 for none or several: a list of them is no number. */
int
site_of(const dsd_app_import_entry& entry) {
    int site = 0;
    const char* const ids = entry.record.rr.site_ids;
    const bool one = dsd_rr_site_ids_complete(ids, nullptr) != 0
                     && dsd_parse_int_strict(ids, 10, 1, std::numeric_limits<int>::max(), &site) == 0;
    return one ? site : 0;
}

/* Puts the path of @p entry into @p fields, with '/' on every system as the window writes it, which compares paths by
   their text; false when a text cannot hold it, or a start would open another one. */
bool
add_file(const dsd_app_import_entry& entry, Fields* fields) {
    std::string path = entry.path;
    if (path.empty()) {
        return true; /* an import that has none, as of a system without talkgroups */
    }
#ifdef _WIN32
    std::replace(path.begin(), path.end(), '\\', '/');
#endif
    const Text text = from_c_text(path);
    (*fields)[std::string(entry.record.rr.kind) == "chan" ? u"chanCsvPath" : u"groupCsvPath"] = text_json(text);
    char opened[DSD_APP_IMPORT_PATH_MAX];
    return dsd_session::c_text(text) == path && dsd_path_expand_user(path.c_str(), opened, sizeof opened) == 0
           && path == opened;
}

/* The name as the window gives it, and the site, which only an import of exactly one has: with it a system stands on
   one card with the other sites. */
void
add_names(const Import& import, Fields* fields) {
    const std::string system = either(import, &dsd_rr_provenance::system_name);
    const Text label = from_c_text(either(import, &dsd_rr_provenance::site_label));
    const Text name = from_c_text(!system.empty() ? system : dsd_app_import_shown_name(import.first));
    (*fields)[u"name"] = text_json(label.empty() ? name : name + u" \u2014 " + label);
    (*fields)[u"rrSid"] = whole_json(import.first->record.rr.sid);
    const int site = site_of(*import.first);
    if (site != 0 && (import.second == nullptr || site_of(*import.second) == site)) {
        (*fields)[u"rrSiteId"] = whole_json(site);
        (*fields)[u"siteName"] = text_json(label);
    }
}

bool
is_from_radioreference(const dsd_rr_provenance& rr) {
    const std::string kind = rr.kind;
    return rr.sid > 0 && (kind == "group" || kind == "chan");
}

/* What the record of @p import says of the way to receive the system, in @p fields; false when that cannot be used. */
bool
add_recipe(const Import& import, Fields* fields) {
    const dsd_rr_provenance& rr = import.first->record.rr;
    const dsd_rr_recipe& recipe =
        rr.recipe.present == 0 && import.second != nullptr ? import.second->record.rr.recipe : rr.recipe;
    const std::unique_ptr<dsd_rr_import_plan> plan(new dsd_rr_import_plan());
    if (dsd_rr_recipe_to_plan(&recipe, rr.partial_enc_as_de, plan.get()) != 0 || plan->tune_hz <= 0
        || plan->tune_hz > static_cast<long long>(std::numeric_limits<std::uint32_t>::max())) {
        return false;
    }
    (*fields)[u"freqMhz"] = c_json(plan->freq_mhz);
    (*fields)[u"decodeFlag"] = c_json(plan->decode_flag);
    (*fields)[u"trunking"] = flag_json(plan->trunking != 0);
    return true;
}

/* Whether a start would refuse the record, on its own receiver and with the app's settings as they come. */
bool
cannot_start(const Fields& fields) {
    return saved_row_error(system_input(read_system(fields)), dsd_session::StartPrefs()).id
           != dsd_session::MessageId::None;
}

/* Makes the record of @p import in @p row, or says in @p why there is none. */
bool
make_system(const Import& import, const Receiver& receiver, Row* row, StaysFile* why) {
    if (import.first->state != DSD_APP_IMPORT_VALID) {
        *why = StaysFile::Unreadable;
        return false;
    }
    if (!is_from_radioreference(import.first->record.rr)) {
        *why = StaysFile::OtherKind;
        return false;
    }
    Fields draft = receiver.fields;
    if (!add_recipe(import, &draft)) {
        *why = StaysFile::NoRecipe;
        return false;
    }
    if (!add_file(*import.first, &draft) || (import.second != nullptr && !add_file(*import.second, &draft))) {
        *why = StaysFile::PathNoText;
        return false;
    }
    if (!receiver.usable) {
        *why = receiver.why;
        return false;
    }
    add_names(import, &draft);
    draft[u"addedBy"] = text_json(u"terminal");
    if (cannot_start(draft)) {
        *why = StaysFile::CannotStart;
        return false;
    }
    row->fields = std::move(draft);
    return true;
}

} // namespace

Fields
receiver_in(const Fields& fields) {
    static const char16_t* const kKeys[] = {u"sourceType", u"rtlSerial", u"host",         u"port",   u"airspy",
                                            u"gainDb",     u"ppm",       u"bandwidthKhz", u"biasTee"};
    Fields out;
    const Text kind = read_system(fields).source;
    if (kind != u"usb" && kind != u"rtltcp" && kind != u"airspy") {
        return out;
    }
    for (const char16_t* const key : kKeys) {
        const auto field = fields.find(key);
        if (field != fields.end()) {
            out[key] = field->second;
        }
    }
    const auto radio = fields.find(u"radioSettings");
    if (radio != fields.end()) {
        const Fields settings = members_of(radio->second);
        const auto squelch = settings.find(u"squelch");
        if (squelch != settings.end()) { /* the rest of them is about the signal of that one system */
            out[u"radioSettings"] = object_json({*squelch});
        }
    }
    return out;
}

bool
system_of_import(const dsd_app_import_entry& first, const dsd_app_import_entry* second, const Fields* receiver,
                 Row* row, StaysFile* why) {
    TerminalSystems rest;
    Import import;
    import.first = &first;
    import.second = second;
    return make_system(import, receiver != nullptr ? receiver_with(*receiver) : read_config(&rest), row, why);
}

bool
system_of_import(const dsd_app_import_entry& first, const dsd_app_import_entry* second, const dsdneoUserConfig& session,
                 bool bias_tee, Row* row, StaysFile* why) {
    Import import;
    import.first = &first;
    import.second = second;
    Receiver receiver = receiver_of(session);
    if (session.input_source != DSDCFG_INPUT_AIRSPY) { /* that one has its own among its settings */
        receiver.fields[u"biasTee"] = whole_json(bias_tee ? 1 : 0);
    }
    return make_system(import, receiver, row, why);
}

bool
names_radio(const dsdneoUserConfig& config) {
    const dsdneoUserInputSource input = config.has_input != 0 ? config.input_source : DSDCFG_INPUT_UNSET;
    return input == DSDCFG_INPUT_RTL || input == DSDCFG_INPUT_RTLTCP || input == DSDCFG_INPUT_AIRSPY
           || input == DSDCFG_INPUT_SOAPY;
}

TerminalSystems
terminal_systems(const dsd_app_import_list& imports) {
    TerminalSystems out;
    const Receiver receiver = read_config(&out);
    std::vector<std::size_t> other(imports.count);
    dsd_app_import_pairs(imports.entries, imports.count, other.data());
    for (std::size_t i = 0; i < imports.count; ++i) {
        if (other[i] < i) {
            continue; /* it came with the first file of its pair */
        }
        Import import;
        import.first = &imports.entries[i];
        import.second = other[i] > i ? &imports.entries[other[i]] : nullptr;
        Row row;
        StaysFile why = StaysFile::Unreadable;
        if (make_system(import, receiver, &row, &why)) {
            out.systems.push_back(std::move(row));
        } else {
            ++out.staying[static_cast<std::size_t>(why)];
            if (why != StaysFile::OtherKind) {
                out.left.push_back({dsd_app_import_shown_name(import.first), why});
            }
        }
    }
    return out;
}

} // namespace dsd_library
